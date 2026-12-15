/*
 * pc.c - the PC/XT machine: memory map, I/O decoding, the run loop, and the
 * small chips (8259 PIC, 8237 DMA, 8255 PPI + keyboard, CGA registers).
 * The 8253 timer is in pit.c, the 765 floppy controller in fdc.c.
 */
#include <string.h>
#include "devices.h"

#define NEVER          UINT64_MAX
#define IRQ_ACK_CLKS   61u     /* 8088 interrupt acknowledge + vector fetch */
#define KBD_BYTE_CLKS  4000u   /* ~1 ms between scancodes, like a real XT keyboard */
#define KBD_RESET_CLKS 4000u   /* keyboard answers a reset with AA after ~1 ms */
#define CGA_LINE_CLKS  304u    /* 912 dots at 14.318 MHz = 304 CPU clocks */
#define CGA_FRAME_CLKS (262u * CGA_LINE_CLKS)

/* ---- memory ------------------------------------------------------------------ */

/* Pages without a host pointer: paged RAM that is not mapped, the EGA
 * window, the BIOS's partial pages. */
static I8086_HOT uint8_t mem_rd_slow(void *ctx, uint32_t a)
{
    pc_t *pc = ctx;
    uint32_t base = 0x100000u - pc->bios_size;
    if (a < pc->ram_size && pc->paging.frames)
        return paging_map(pc, a >> 12, 0)[a & 0xFFFu];
    if ((a >> 16) == 0xA && pc_ega_graphics(pc))
        return ega_mem_read(pc, a & 0xFFFFu);
    return a >= base ? pc->bios[a - base] : 0xFF;   /* open bus */
}

static I8086_HOT void mem_wr_slow(void *ctx, uint32_t a, uint8_t v)
{
    pc_t *pc = ctx;
    if (a < pc->ram_size && pc->paging.frames)
        paging_map(pc, a >> 12, 1)[a & 0xFFFu] = v;
    else if ((a >> 16) == 0xA && pc_ega_graphics(pc))
        ega_mem_write(pc, a & 0xFFFFu, v);
    /* else ROM or nothing there */
}

uint8_t pc_mem_rd(pc_t *pc, uint32_t a)
{
    const uint8_t *p;
    a &= 0xFFFFFu;
    p = pc->bus.rd[a >> I8086_PAGE_SHIFT];
    return p ? p[a & (I8086_PAGE_SIZE - 1)] : mem_rd_slow(pc, a);
}

void pc_mem_wr(pc_t *pc, uint32_t a, uint8_t v)
{
    uint8_t *p;
    a &= 0xFFFFFu;
    p = pc->bus.wr[a >> I8086_PAGE_SHIFT];
    if (p)
        p[a & (I8086_PAGE_SIZE - 1)] = v;
    else
        mem_wr_slow(pc, a, v);
}

static void map_memory(pc_t *pc)
{
    uint32_t a, base = 0x100000u - pc->bios_size;
    unsigned p;

    for (p = 0; p < I8086_PAGES; p++)
        pc->bus.rd[p] = pc->bus.wr[p] = NULL;
    for (a = 0; pc->ram && a + I8086_PAGE_SIZE <= pc->ram_size; a += I8086_PAGE_SIZE)
        pc->bus.rd[a >> I8086_PAGE_SHIFT] = pc->bus.wr[a >> I8086_PAGE_SHIFT] = pc->ram + a;
    for (p = 0xB8; p <= 0xBF; p++) /* 16 KB of CGA RAM, mirrored at BC000 */
        pc->bus.rd[p] = pc->bus.wr[p] = pc->vram + ((p - 0xB8) & 3) * I8086_PAGE_SIZE;
    for (a = base; a < 0x100000u; a += I8086_PAGE_SIZE)
        if ((a & (I8086_PAGE_SIZE - 1)) == 0) /* whole pages only; the rest via mem_rd_slow */
            pc->bus.rd[a >> I8086_PAGE_SHIFT] = (uint8_t *)(uintptr_t)(pc->bios + (a - base));
}

void pc_bios_writable(pc_t *pc)
{
    uint32_t a, base = 0x100000u - pc->bios_size;
    for (a = base; a < 0x100000u; a += I8086_PAGE_SIZE)
        if ((a & (I8086_PAGE_SIZE - 1)) == 0)
            pc->bus.wr[a >> I8086_PAGE_SHIFT] = pc->bus.rd[a >> I8086_PAGE_SHIFT];
}

/* ---- 8259A PIC ------------------------------------------------------------------ */

/* Highest-priority unmasked request not blocked by one in service, or -1. */
static I8086_HOT int pic_next(const pc_pic_t *p)
{
    uint8_t req = (uint8_t)(p->irr & ~p->imr);
    int i;

    if (!req || p->icw_step)
        return -1;
    for (i = 0; i < 8; i++) {
        if (p->isr & (1u << i))
            return -1;
        if (req & (1u << i))
            return i;
    }
    return -1;
}

static I8086_HOT void pic_update(pc_t *pc)
{
    pc->cpu.irq_pending = pic_next(&pc->pic) >= 0;
}

I8086_HOT void pic_request(pc_t *pc, int irq)
{
    pc->pic.irr |= (uint8_t)(1u << irq);
    pic_update(pc);
}

static I8086_HOT uint8_t pic_ack(pc_t *pc)
{
    int i = pic_next(&pc->pic);
    pc->pic.irr &= (uint8_t)~(1u << i);
    if (!pc->pic.auto_eoi)
        pc->pic.isr |= (uint8_t)(1u << i);
    pic_update(pc);
    return (uint8_t)(pc->pic.vector + i);
}

static I8086_HOT void pic_write(pc_t *pc, uint16_t port, uint8_t v)
{
    pc_pic_t *p = &pc->pic;

    if (!(port & 1)) {
        if (v & 0x10) {                 /* ICW1: start initialisation */
            p->icw1 = v;
            p->icw_step = 1;
            p->imr = p->isr = p->irr = 0;
            p->read_isr = 0;
            p->auto_eoi = 0;
        } else if (v & 0x08) {          /* OCW3 */
            if (v & 0x02)
                p->read_isr = v & 1;
        } else {                        /* OCW2 */
            switch (v >> 5) {
            case 1: case 5:             /* non-specific EOI */
                p->isr &= (uint8_t)(p->isr - 1);
                break;
            case 3: case 7:             /* specific EOI */
                p->isr &= (uint8_t)~(1u << (v & 7));
                break;
            default:
                break;
            }
        }
    } else {
        switch (p->icw_step) {
        case 1:                         /* ICW2: vector base */
            p->vector = v & 0xF8;
            p->icw_step = (p->icw1 & 2) ? ((p->icw1 & 1) ? 3 : 0) : 2;
            break;
        case 2:                         /* ICW3: cascading, not used on the XT */
            p->icw_step = (p->icw1 & 1) ? 3 : 0;
            break;
        case 3:                         /* ICW4 */
            p->auto_eoi = (v >> 1) & 1;
            p->icw_step = 0;
            break;
        default:                        /* OCW1: interrupt mask */
            p->imr = v;
            break;
        }
    }
    pic_update(pc);
}

static I8086_HOT uint8_t pic_read(pc_t *pc, uint16_t port)
{
    if (port & 1)
        return pc->pic.imr;
    return pc->pic.read_isr ? pc->pic.isr : pc->pic.irr;
}

/* ---- 8237 DMA ---------------------------------------------------------------- */

static uint8_t dma_read(pc_t *pc, uint16_t port)
{
    pc_dma_t *d = &pc->dma;
    uint8_t v;

    if (port < 8) {
        uint16_t r = (port & 1) ? d->count[port >> 1] : d->addr[port >> 1];
        v = d->flipflop ? (uint8_t)(r >> 8) : (uint8_t)r;
        d->flipflop ^= 1;
        return v;
    }
    switch (port) {
    case 0x08:                          /* status; reading clears the TC bits */
        pit_sync(pc);                   /* bring the DRAM refresh count up to date */
        v = d->status;
        d->status &= 0xF0;
        return v;
    case 0x0D:
        return d->temp;
    default:
        return 0xFF;
    }
}

static void dma_write(pc_t *pc, uint16_t port, uint8_t v)
{
    pc_dma_t *d = &pc->dma;

    if (port < 8) {
        int ch = port >> 1;
        uint16_t *base = (port & 1) ? &d->base_count[ch] : &d->base_addr[ch];
        uint16_t *cur = (port & 1) ? &d->count[ch] : &d->addr[ch];
        *base = d->flipflop ? (uint16_t)((*base & 0x00FF) | (v << 8))
                            : (uint16_t)((*base & 0xFF00) | v);
        *cur = *base;
        d->flipflop ^= 1;
        return;
    }
    switch (port) {
    case 0x08: d->cmd = v; break;
    case 0x0A:
        if (v & 4)
            d->mask |= (uint8_t)(1u << (v & 3));
        else
            d->mask &= (uint8_t)~(1u << (v & 3));
        break;
    case 0x0B: d->mode[v & 3] = v; break;
    case 0x0C: d->flipflop = 0; break;
    case 0x0D:                          /* master clear */
        d->cmd = d->status = d->temp = d->flipflop = 0;
        d->mask = 0x0F;
        break;
    case 0x0E: d->mask = 0; break;
    case 0x0F: d->mask = v & 0x0F; break;
    default: break;                     /* 09: request register, unused */
    }
}

/* DRAM refresh: counter 1 of the PIT triggers one transfer on channel 0 per
 * period. Only the terminal-count status bit is visible to software. */
I8086_HOT void dma_refresh(pc_t *pc, uint32_t n)
{
    pc_dma_t *d = &pc->dma;
    uint32_t left = (uint32_t)d->count[0] + 1u;

    if ((d->mask & 1) || (d->cmd & 4))
        return;
    if (n < left) {
        d->count[0] = (uint16_t)(d->count[0] - n);
        return;
    }
    n -= left;
    d->status |= 1;
    if (d->mode[0] & 0x10) /* auto-initialise */
        d->count[0] = (uint16_t)(d->base_count[0] - n % ((uint32_t)d->base_count[0] + 1u));
    else
        d->mask |= 1;
}

/* Move up to len bytes between a device buffer and memory on channel ch, in
 * the direction the channel's mode says. Returns the bytes moved; *tc is set
 * when the count ran out (the device must then stop). */
unsigned dma_transfer(pc_t *pc, int ch, uint8_t *buf, unsigned len, int *tc)
{
    pc_dma_t *d = &pc->dma;
    unsigned i, type = (d->mode[ch] >> 2) & 3;
    int dec = (d->mode[ch] & 0x20) != 0;

    *tc = 0;
    if ((d->mask & (1u << ch)) || (d->cmd & 4))
        return 0;
    for (i = 0; i < len; i++) {
        uint32_t a = ((uint32_t)d->page[ch] << 16) | d->addr[ch];
        if (type == 1)
            pc_mem_wr(pc, a, buf[i]);   /* device -> memory */
        else if (type == 2)
            buf[i] = pc_mem_rd(pc, a);  /* memory -> device */
        d->addr[ch] = (uint16_t)(dec ? d->addr[ch] - 1 : d->addr[ch] + 1);
        if (d->count[ch]-- == 0) {
            d->status |= (uint8_t)(1u << ch);
            *tc = 1;
            if (d->mode[ch] & 0x10) {
                d->addr[ch] = d->base_addr[ch];
                d->count[ch] = d->base_count[ch];
            } else {
                d->mask |= (uint8_t)(1u << ch);
            }
            return i + 1;
        }
    }
    return len;
}

/* ---- 8255 PPI and keyboard ----------------------------------------------------- */

static I8086_HOT int kbd_can_send(const pc_t *pc)
{
    const pc_kbd_t *k = &pc->kbd;
    return k->qhead != k->qtail && !k->full && (k->portb & 0x40) && !(k->portb & 0x80);
}

static I8086_HOT void kbd_push(pc_t *pc, uint8_t code)
{
    pc_kbd_t *k = &pc->kbd;
    uint8_t next = (uint8_t)((k->qtail + 1) % sizeof k->q);
    if (next != k->qhead) {
        k->q[k->qtail] = code;
        k->qtail = next;
    }
}

void pc_key(pc_t *pc, uint8_t scancode)
{
    kbd_push(pc, scancode);
    pc_schedule(pc);
}

int pc_key_room(const pc_t *pc)
{
    const pc_kbd_t *k = &pc->kbd;
    unsigned used = (unsigned)(k->qtail - k->qhead) % sizeof k->q;
    return (int)(sizeof k->q - 1 - used);
}

static I8086_HOT void kbd_deliver(pc_t *pc)
{
    pc_kbd_t *k = &pc->kbd;
    if (kbd_can_send(pc) && pc->cycles >= k->next) {
        k->data = k->q[k->qhead];
        k->qhead = (uint8_t)((k->qhead + 1) % sizeof k->q);
        k->full = 1;
        k->next = pc->cycles + KBD_BYTE_CLKS;
        pic_request(pc, 1);
    }
}

I8086_HOT void pc_speaker_update(pc_t *pc)
{
    const pc_pit_ch_t *c = &pc->pit.ch[2];
    unsigned f = 0;
    if (!pc->host.speaker)
        return;
    if ((pc->kbd.portb & 3) == 3 && c->armed && c->mode == 3)
        f = (PC_CPU_HZ / PC_CLKS_PER_TICK) / c->reload;
    pc->host.speaker(pc->host.ctx, f);
}

static I8086_HOT void ppi_write_b(pc_t *pc, uint8_t v)
{
    pc_kbd_t *k = &pc->kbd;
    uint8_t old = k->portb;

    k->portb = v;
    if ((old ^ v) & 1)
        pit_gate(pc, 2, v & 1);
    if ((v & 0x40) && !(old & 0x40)) {  /* keyboard clock released: reset done */
        k->qhead = k->qtail = 0;
        k->full = 0;
        kbd_push(pc, 0xAA);
        k->next = pc->cycles + KBD_RESET_CLKS;
    }
    if (v & 0x80) {                     /* clear keyboard: acknowledges the byte */
        k->full = 0;
        k->data = 0;
    }
    if ((old ^ v) & 3)
        pc_speaker_update(pc);
    pc_schedule(pc);
}

/* Port 62h: DIP switches (low or high nibble by port 61h bit 3) and status. */
static I8086_HOT uint8_t ppi_read_c(pc_t *pc)
{
    uint8_t sw = (pc->kbd.portb & 0x08) ? (uint8_t)(pc->switches >> 4) : pc->switches;
    pit_sync(pc);
    return (uint8_t)((sw & 0x0F) | (pc->pit.ch[2].out ? 0x20 : 0));
}

/* ---- CGA --------------------------------------------------------------------- */

static I8086_HOT uint8_t cga_status(const pc_t *pc)
{
    uint32_t pos = (uint32_t)(pc->cycles % CGA_FRAME_CLKS);
    uint32_t line = pos / CGA_LINE_CLKS, x = pos % CGA_LINE_CLKS;
    uint8_t s = 0;
    if (line >= 200 || x >= 213) /* 640 of 912 dots are displayed */
        s |= 1;
    if (line >= 224 && line < 240)
        s |= 8;
    return s;
}

int pc_cga_columns(const pc_t *pc)
{
    if (pc->cga.mode & 2)
        return 0;
    return (pc->cga.mode & 1) ? 80 : 40;
}

uint16_t pc_cga_start(const pc_t *pc)
{
    return (uint16_t)(((pc->cga.reg[12] << 8) | pc->cga.reg[13]) & 0x1FFF);
}

int pc_cga_cursor(const pc_t *pc, uint16_t *offset)
{
    uint64_t frame = pc->cycles / CGA_FRAME_CLKS;
    *offset = (uint16_t)(((pc->cga.reg[14] << 8) | pc->cga.reg[15]) & 0x3FFF);
    if ((pc->cga.reg[10] & 0x60) == 0x20)  /* cursor disabled */
        return 0;
    return (frame >> 3) & 1;               /* blinks every 8 frames */
}

/* ---- I/O decoding ---------------------------------------------------------------- */

static I8086_HOT uint8_t io_rd(void *ctx, uint16_t port)
{
    pc_t *pc = ctx;

    if (port < 0x10)
        return dma_read(pc, port);
    if (port >= 0x3D0 && port <= 0x3D7) {   /* 6845: index/data, mirrored */
        if (!(port & 1))
            return 0xFF;
        return (pc->cga.index >= 14 && pc->cga.index < 18) ? pc->cga.reg[pc->cga.index] : 0x00;
    }
    switch (port) {
    case 0x20: case 0x21: return pic_read(pc, port);
    case 0x40: case 0x41: case 0x42: case 0x43: return pit_read(pc, port);
    case 0x60: return pc->kbd.data;
    case 0x61: return pc->kbd.portb;
    case 0x62: return ppi_read_c(pc);
    case 0x3DA:
        pc->ega.ac_flip = 0;            /* the EGA attribute flip-flop: index next */
        return cga_status(pc);
    case 0x3F4: case 0x3F5: case 0x3F6: return fdc_read(pc, port);
    default:
        if (port >= 0x3C0 && port <= 0x3CF && pc->ega.planes)
            return ega_io_read(pc, port);
        return 0xFF;
    }
}

static I8086_HOT void io_wr(void *ctx, uint16_t port, uint8_t v)
{
    pc_t *pc = ctx;

    if (port < 0x10) {
        dma_write(pc, port, v);
        return;
    }
    if (port >= 0x3D0 && port <= 0x3D7) {
        if (!(port & 1))
            pc->cga.index = v & 0x1F;
        else
            pc->cga.reg[pc->cga.index] = v;
        return;
    }
    switch (port) {
    case 0x20: case 0x21: pic_write(pc, port, v); break;
    case 0x40: case 0x41: case 0x42: case 0x43: pit_write(pc, port, v); break;
    case 0x61: ppi_write_b(pc, v); break;
    case 0x80:
        if (pc->host.post_code)
            pc->host.post_code(pc->host.ctx, v);
        break;
    case 0x81: pc->dma.page[2] = v & 0x0F; break;
    case 0x82: pc->dma.page[3] = v & 0x0F; break;
    case 0x83: pc->dma.page[1] = pc->dma.page[0] = v & 0x0F; break; /* XT: shared by 0 and 1 */
    case 0x87: pc->dma.page[0] = v & 0x0F; break;
    case 0xA0: pc->nmi_mask = v & 0x80; break;
    case 0x3D8: pc->cga.mode = v; break;
    case 0x3D9: pc->cga.color = v; break;
    case 0x3F2: case 0x3F5: case 0x3F6: fdc_write(pc, port, v); break;
    default:
        if (port >= 0x3C0 && port <= 0x3CF && pc->ega.planes)
            ega_io_write(pc, port, v);
        break;
    }
}

/* ---- scheduling and the run loop ------------------------------------------------ */

static void clock_cpu(pc_t *pc, uint32_t hz)
{
    pc->cpu_hz = hz;
    pc->clk_step = (uint32_t)(((uint64_t)PC_CPU_HZ << 16) / hz);
    pc->clk_frac = 0;
}

void pc_set_cpu_hz(pc_t *pc, uint32_t hz)
{
    if (hz == 0)
        hz = PC_CPU_HZ;
    if (hz < 1000000u)
        hz = 1000000u;
    pc->turbo_hz = hz;
    if (!(pc->slow_post && pc->posting))
        clock_cpu(pc, hz);
}

/* The CPU reached the boot sector, or the BIOS self-test entry: where the
 * BIOS's reset vector (a JMP FAR 16 bytes from its end) goes, which a warm
 * boot also jumps to. F000:E05B, an XT BIOS's usual entry, if there is none. */
static void post_watch(pc_t *pc)
{
    const uint8_t *rv = pc->bios_size >= 16 ? pc->bios + pc->bios_size - 16 : NULL;

    pc->posting = !pc->posting;
    if (pc->posting) {
        pc->watch_cs = 0x0000;
        pc->watch_ip = 0x7C00;
    } else if (rv && rv[0] == 0xEA) {
        pc->watch_ip = (uint16_t)(rv[1] | rv[2] << 8);
        pc->watch_cs = (uint16_t)(rv[3] | rv[4] << 8);
    } else {
        pc->watch_cs = 0xF000;
        pc->watch_ip = 0xE05B;
    }
    clock_cpu(pc, pc->slow_post && pc->posting ? PC_CPU_HZ : pc->turbo_hz);
}

/* n CPU clocks as emulated time. At 4.77 MHz the step is exactly 1.0. */
static inline I8086_HOT uint32_t cpu_time(pc_t *pc, uint32_t n)
{
    uint64_t t = (uint64_t)n * pc->clk_step + pc->clk_frac;
    pc->cpu_clocks += n;
    pc->clk_frac = (uint32_t)t & 0xFFFFu;
    return (uint32_t)(t >> 16);
}

I8086_HOT void pc_schedule(pc_t *pc)
{
    uint64_t t = pit_next_event(pc);
    if (kbd_can_send(pc)) {
        uint64_t k = pc->kbd.next > pc->cycles ? pc->kbd.next : pc->cycles;
        if (k < t)
            t = k;
    }
    if (pc->fdc.busy && pc->fdc.done_at < t)
        t = pc->fdc.done_at;
    pc->next_event = t;
}

static I8086_HOT void pc_sync(pc_t *pc)
{
    pit_sync(pc);
    kbd_deliver(pc);
    if (pc->fdc.busy && pc->cycles >= pc->fdc.done_at)
        fdc_complete(pc);
    pc_schedule(pc);
}

I8086_HOT uint32_t pc_run(pc_t *pc, uint32_t clocks)
{
    uint64_t start = pc->cycles, end = start + clocks;

    while (pc->cycles < end && !pc->error) {
        if (pc->cycles >= pc->next_event)
            pc_sync(pc);
        if (pc->cpu.irq_pending && i8086_irq_allowed(&pc->cpu)) {
            i8086_interrupt(&pc->cpu, pic_ack(pc));
            pc->cycles += cpu_time(pc, IRQ_ACK_CLKS);
            continue;
        }
        if (pc->cpu.halted) {           /* nothing to do until the next event */
            uint64_t t = pc->next_event < end ? pc->next_event : end;
            pc->idle += t - pc->cycles;
            pc->cycles = t;
            continue;
        }
        if (pc->cpu.ip == pc->watch_ip && pc->cpu.s[SEG_CS] == pc->watch_cs)
            post_watch(pc);
        if (pc->host.trace)
            pc->host.trace(pc->host.ctx, pc);
        {
            int n = i8086_step(&pc->cpu);
            if (n < 0) {
                pc->error = n;
                break;
            }
            pc->cycles += cpu_time(pc, (uint32_t)n);
        }
    }
    return (uint32_t)(pc->cycles - start);
}

/* ---- setup ------------------------------------------------------------------- */

void pc_reset(pc_t *pc)
{
    i8086_reset(&pc->cpu);
    memset(&pc->pic, 0, sizeof pc->pic);
    pc->pic.imr = 0xFF;
    memset(&pc->dma, 0, sizeof pc->dma);
    pc->dma.mask = 0x0F;
    memset(&pc->kbd, 0, sizeof pc->kbd);
    memset(&pc->cga, 0, sizeof pc->cga);
    pc->cga.reg[0x13] = 0x14;           /* EGA offset: mode 0Dh's 40 bytes, as the
                                           Gertie board's CRTC powers up */
    pc->nmi_mask = 0;
    pc->error = 0;
    pit_reset(pc);
    fdc_reset(pc);
    ega_reset(pc);
    pic_update(pc);
    pc_schedule(pc);
    pc->posting = 0;                    /* the CPU starts in the self-test */
    post_watch(pc);
}

void pc_init(pc_t *pc, const pc_host_t *host, uint8_t *ram, uint32_t ram_size,
             const uint8_t *bios, uint32_t bios_size, int cpu_model)
{
    memset(pc, 0, sizeof *pc);
    if (host)
        pc->host = *host;
    pc->ram = ram;
    pc->ram_size = ram_size > 0xA0000u ? 0xA0000u : ram_size;
    pc->bios = bios;
    pc->bios_size = bios_size > 0x10000u ? 0x10000u : bios_size;
    /* SW1: 2 floppy drives, CGA 80x25, all RAM banks, no FPU, IPL floppy present */
    pc->switches = 0x6D;
    pc->bus.ctx = pc;
    pc->bus.mem_rd_slow = mem_rd_slow;
    pc->bus.mem_wr_slow = mem_wr_slow;
    pc->bus.io_rd = io_rd;
    pc->bus.io_wr = io_wr;
    map_memory(pc);
    pc->slow_post = 1;
    pc->turbo_hz = PC_CPU_HZ;
    i8086_init(&pc->cpu, &pc->bus);
    pc->cpu.model = (uint8_t)cpu_model;
    pc_reset(pc);
}
