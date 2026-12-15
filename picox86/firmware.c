/*
 * firmware.c - picox86 on the Raspberry Pi Pico (RP2040) and Pico 2 (RP2350).
 *
 * Core 0 runs the PC/XT of machine/ in real time, paced against the
 * microsecond timer, with the CPU at 4.77, 8, 10 or 16 MHz or as fast as
 * the chip manages ("max"); the timer chip always keeps a real XT's rate,
 * and the BIOS self-test runs at 4.77 (see pc_set_cpu_hz).
 * The instruction loop and a copy of the BIOS are in RAM, as code and data
 * read from flash wait on its cache. Core 1 draws its CGA as 640x480 DVI
 * (cga_render.c on PicoDVI's libdvi). The BIOS and a floppy image are built
 * into the firmware (blobs.S), so the whole PC is one UF2 file.
 *
 * Keyboard: type in a serial terminal on USB (with PICOX86_STDIO_UART also
 * on UART0: GPIO 0 TX, GPIO 1 RX, 115200 baud). Ctrl-] followed by a letter
 * talks to the firmware instead of the PC: d dumps the text screen, r resets
 * the PC, t steps the CPU clock (4.77, 8, 10, 16 MHz, max), s reports speed
 * and memory.
 *
 * GertieBoardLoader: the second USB serial port speaks the Gertie board's
 * floppy link (link.h). With the loader serving on it at power-on or Ctrl-] r,
 * the PC takes its BIOS and drive A: from the loader, as the Gertie board
 * does; otherwise the BIOS and floppy built into the firmware.
 *
 * The LED lights while the floppy motor runs. Build options: see
 * CMakeLists.txt (PICOX86_*).
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include "pico/stdlib.h"
#include "pico/multicore.h"
#include "hardware/clocks.h"
#include "hardware/vreg.h"
#include "hardware/sync.h"
#include "hardware/pwm.h"
#include "hardware/flash.h"
#include "hardware/structs/bus_ctrl.h"

#include "dvi.h"
#include "dvi_serialiser.h"
#include "common_dvi_pin_configs.h"

#include "tusb.h"
#include "pc.h"
#include "term.h"
#include "cga_render.h"
#include "link.h"
#include "psram.h"

#define _IMG_ASSET_SECTION ".rodata"   /* keep the font source in flash */
#include "VGA_ROM_F16.h"

#ifndef PICOX86_CPU_MODEL
#define PICOX86_CPU_MODEL I8086_MODEL_80186
#endif
#ifndef PICOX86_SPEAKER_PIN
#define PICOX86_SPEAKER_PIN -1
#endif
#ifndef PICOX86_FLOPPY_WRITES
#define PICOX86_FLOPPY_WRITES 0
#endif
#ifndef PICOX86_CPU_KHZ
#define PICOX86_CPU_KHZ 0                   /* CPU clock at power-on, 0 = max */
#endif

#define VREG_VSEL     VREG_VOLTAGE_1_20     /* 252 MHz wants a little more */
#define DVI_TIMING    dvi_timing_640x480p_60hz
#define SLICE_CLKS    (PC_CPU_HZ / 1000)    /* run the PC in 1 ms slices */
#define MAX_BEHIND_US 100000                /* then give up catching up */
#define HEAP_RESERVE  (4 * 1024)            /* left free after the PC's RAM */
#define ESC_IDLE_US   30000                 /* a lone Esc after this long */
#define METER_US      20000                 /* max speed: measure over this much work */
#define MENU_KEY      0x1D                  /* Ctrl-] */
#define LINK_WAIT_US  4000000               /* power-on: wait this long for the loader */
#define MOUNT_WAIT_US 1500000               /* ... unless USB has no host at all */
#define LINK_SECTOR_US 1000000              /* one sector over the link */
#define BIOS_SPACE    0x10000               /* the loader's BIOS: 64 KB on cylinder FF */
#define MIN_LEFT      (128u * 1024u)        /* RAM or paging frames an EGA must leave */

/* blobs.S */
extern const uint8_t picox86_bios[], picox86_bios_end[];
extern const uint8_t picox86_floppy[], picox86_floppy_end[];

/* The TMDS words for two pixels at each level of tmds_encode_font_2bpp's
 * palette (its LUT entries with background = foreground). */
static const uint32_t tmds_levels[4] = {0x7f103, 0x73d30, 0xb3e30, 0xbf203};

static struct dvi_inst dvi0;
static cga_render_t render;
static pc_t pc;
static pc_term_t term;

static uint32_t ram_kb;
static uint32_t floppy_size;
static uint8_t last_post;

static uint8_t *pool;                       /* the PC's RAM, its BIOS at the end */
static uint32_t pool_size;
static uint32_t bios_size;
static int bios_linked, floppy_linked;      /* from GertieBoardLoader, not built in */
static bool psram_ok;                       /* the PC's RAM is in the PSRAM, paged */
static unsigned nframes;                    /* ... through this many 4 KB frames */
static uint32_t ega_bytes;                  /* the EGA's planes, 0 = no EGA */
static uint64_t pace_t0, pace_c0;           /* real-time pacing: start of the count */

static void boot(int power_on);

/* The CPU clocks Ctrl-] t steps through, in kHz; 0 = as fast as this chip
 * keeps up with in real time. */
static const uint32_t speeds_khz[] = {4773, 8000, 10000, 16000, 0};
static uint32_t speed_khz = PICOX86_CPU_KHZ;
static struct {
    uint64_t clocks, us;                    /* CPU clocks run, time it took */
} meter;

/* ---- core 1: the screen ------------------------------------------------------ */

static void __not_in_flash_func(core1_main)(void)
{
    dvi_register_irqs_this_core(&dvi0, DMA_IRQ_0);
    dvi_start(&dvi0);
    for (;;) {
        unsigned y;
        cga_render_frame(&render, &pc);
        for (y = 0; y < CGA_LINES; y++) {
            uint32_t *tmds;
            queue_remove_blocking_u32(&dvi0.q_tmds_free, &tmds);
            cga_render_line(&render, y, tmds);
            queue_add_blocking_u32(&dvi0.q_tmds_valid, &tmds);
        }
    }
}

/* ---- the PC's peripherals ------------------------------------------------------ */

/* Drive A: from GertieBoardLoader. The controller turned the C/H/R it was
 * asked for into lba with the drive's geometry; turn it back, exactly, as the
 * loader serves by C/H/R like the Gertie board's controller asks. */
static void lba_chs(uint32_t lba, uint8_t *c, uint8_t *h, uint8_t *r)
{
    const pc_fdd_t *dr = &pc.fdc.fdd[0];
    *c = (uint8_t)(lba / ((uint32_t)dr->heads * dr->spt));
    *h = (uint8_t)(lba / dr->spt % dr->heads);
    *r = (uint8_t)(lba % dr->spt + 1u);
}

static int disk_read(void *ctx, int drive, uint32_t lba, uint8_t *buf, unsigned count)
{
    (void)ctx;
    if (drive != 0)
        return -1;
    if (floppy_linked) {
        for (; count; count--, lba++, buf += 512) {
            uint8_t c, h, r;
            lba_chs(lba, &c, &h, &r);
            if (link_read(c, h, r, buf, LINK_SECTOR_US))
                return -1;
        }
        return 0;
    }
    if (lba >= floppy_size / 512u || count > floppy_size / 512u - lba)
        return -1;
    memcpy(buf, picox86_floppy + lba * 512u, count * 512u);
    return 0;
}

static int link_disk_write(uint32_t lba, const uint8_t *buf, unsigned count)
{
    for (; count; count--, lba++, buf += 512) {
        uint8_t c, h, r;
        lba_chs(lba, &c, &h, &r);
        if (link_write(c, h, r, buf, LINK_SECTOR_US))
            return -1;
    }
    return 0;
}

#if PICOX86_FLOPPY_WRITES
/* Writes go straight to the image in flash: read-modify-write of each 4 KB
 * flash sector. Interrupts are off on this core meanwhile; core 1 keeps
 * running, as it only uses RAM. */
static int disk_write(void *ctx, int drive, uint32_t lba, const uint8_t *buf, unsigned count)
{
    static uint8_t sector[FLASH_SECTOR_SIZE];
    uint32_t img = (uint32_t)(picox86_floppy - (const uint8_t *)XIP_BASE);
    uint32_t from = lba * 512u, to = from + count * 512u;
    (void)ctx;

    if (drive == 0 && floppy_linked)
        return link_disk_write(lba, buf, count);
    if (drive != 0 || lba >= floppy_size / 512u || count > floppy_size / 512u - lba)
        return -1;
    while (from < to) {
        uint32_t fs = (img + from) & ~(uint32_t)(FLASH_SECTOR_SIZE - 1);
        uint32_t in = img + from - fs;               /* offset in the flash sector */
        uint32_t n = FLASH_SECTOR_SIZE - in;
        const uint8_t *cur = (const uint8_t *)XIP_BASE + fs;
        if (n > to - from)
            n = to - from;
        if (memcmp(cur + in, buf, n)) {
            uint32_t ints;
            memcpy(sector, cur, FLASH_SECTOR_SIZE);
            memcpy(sector + in, buf, n);
            ints = save_and_disable_interrupts();
            flash_range_erase(fs, FLASH_SECTOR_SIZE);
            flash_range_program(fs, sector, FLASH_SECTOR_SIZE);
            restore_interrupts(ints);
        }
        from += n;
        buf += n;
    }
    return 0;
}
#else
static int disk_write(void *ctx, int drive, uint32_t lba, const uint8_t *buf, unsigned count)
{
    (void)ctx;
    if (drive == 0 && floppy_linked)
        return link_disk_write(lba, buf, count);
    return -1;   /* the built-in disk is inserted write-protected */
}
#endif

/* Paged RAM: the PSRAM holds the PC's 640 KB. */
static void ram_read(void *ctx, uint32_t addr, uint8_t *buf, uint32_t len)
{
    (void)ctx;
    psram_read(addr, buf, len);
}

static void ram_write(void *ctx, uint32_t addr, const uint8_t *buf, uint32_t len)
{
    (void)ctx;
    psram_write(addr, buf, len);
}

/* Port 3F6: the Gertie BIOS's POST messages, framed, straight down the link. */
static void link_out(void *ctx, uint8_t b)
{
    (void)ctx;
    link_byte(b);
}

static void speaker(void *ctx, unsigned freq_hz)
{
#if PICOX86_SPEAKER_PIN >= 0
    uint slice = pwm_gpio_to_slice_num(PICOX86_SPEAKER_PIN);
    (void)ctx;
    if (freq_hz < 20 || freq_hz > 20000) {
        pwm_set_gpio_level(PICOX86_SPEAKER_PIN, 0);
        return;
    }
    /* the counter runs at 1 MHz (see main), so wrap = period in us */
    pwm_set_wrap(slice, 1000000u / freq_hz - 1);
    pwm_set_gpio_level(PICOX86_SPEAKER_PIN, 500000u / freq_hz);
#else
    (void)ctx; (void)freq_hz;
#endif
}

static void post_code(void *ctx, uint8_t code)
{
    (void)ctx;
    last_post = code;
}

/* ---- console ------------------------------------------------------------------- */

static void print_line(void *ctx, const char *s)
{
    (void)ctx;
    printf("%s", s);   /* not fputs: newlib's stdout would malloc a buffer */
}

/* Write a message on the bottom text row, so it is seen without a terminal. */
static void show_message(const char *msg)
{
    unsigned i, off = (unsigned)(pc_cga_start(&pc) + 24u * 80u) * 2u;
    for (i = 0; i < 80; i++) {
        pc.vram[(off + 2 * i) & 0x3FFF] = (uint8_t)(*msg ? *msg++ : ' ');
        pc.vram[(off + 2 * i + 1) & 0x3FFF] = 0x4F;   /* white on red */
    }
}

static struct {
    uint64_t t, cycles, busy;
} rep;

/* Max speed: set the CPU clock to what this chip just managed, less 10% for
 * the rest of the loop and interrupts, so the PC keeps real time. */
static void meter_add(uint64_t clocks, uint64_t us)
{
    meter.clocks += clocks;
    meter.us += us;
    if (meter.us < METER_US)
        return;
    pc_set_cpu_hz(&pc, (uint32_t)(meter.clocks * 1000000u / meter.us * 9u / 10u));
    meter.clocks = meter.us = 0;
}

static void set_speed(uint32_t khz)
{
    speed_khz = khz;
    meter.clocks = meter.us = 0;
    pc_set_cpu_hz(&pc, khz ? (khz == 4773 ? PC_CPU_HZ : khz * 1000u) : PC_CPU_HZ);
}

static void print_mhz(uint32_t hz)
{
    printf("%lu.%02lu MHz", (unsigned long)(hz / 1000000u), (unsigned long)(hz / 10000u % 100u));
}

static void report(void)
{
    uint64_t now = time_us_64(), dt = now - rep.t;
    uint64_t real = (pc.cycles - rep.cycles) * 1000000u / PC_CPU_HZ;   /* emulated us */
    if (dt == 0)
        dt = 1;
    printf("picox86: %lu KB RAM, %s at ", (unsigned long)ram_kb,
           PICOX86_CPU_MODEL == I8086_MODEL_80186 ? "80186" : "8088");
    print_mhz(pc.cpu_hz);
    printf("%s, %u%% of real time, core 0 busy %u%%, POST %02X\n",
           pc.cpu_hz != pc.turbo_hz ? " (BIOS self-test)" : speed_khz ? "" : " (max)",
           (unsigned)(real * 100u / dt), (unsigned)(rep.busy * 100u / dt), last_post);
    printf("picox86: %s\n", psram_status());
    if (psram_ok)
        printf("picox86: RAM paged through %u frames: %lu page-ins, %lu page-outs, %lu remaps\n",
               nframes, (unsigned long)pc.paging.faults, (unsigned long)pc.paging.writebacks,
               (unsigned long)pc.paging.soft);
    printf("picox86: BIOS %lu KB %s, A: %lu KB %s; GertieBoardLoader %s\n",
           (unsigned long)(bios_size / 1024u), bios_linked ? "from GertieBoardLoader" : "built in",
           (unsigned long)(floppy_size / 1024u), floppy_linked ? "from GertieBoardLoader" : "built in",
           link_attached() ? "attached" : "not attached");
    rep.t = now;
    rep.cycles = pc.cycles;
    rep.busy = 0;
}

static void command(int c)
{
    switch (c) {
    case 'd': case 'D':
        pc_term_dump(&pc, print_line, NULL, "\r\n");
        break;
    case 'r': case 'R':
        printf("picox86: reset\n");
        boot(0);
        break;
    case 't': case 'T': {
        unsigned i, n = sizeof speeds_khz / sizeof speeds_khz[0];
        for (i = 0; i < n - 1 && speeds_khz[i] != speed_khz; i++)
            ;
        set_speed(speeds_khz[(i + 1) % n]);
        if (speed_khz) {
            printf("picox86: CPU clock ");
            print_mhz(pc.turbo_hz);
            printf("%s\n", pc.cpu_hz != pc.turbo_hz ? " once the BIOS self-test is done" : "");
        } else {
            printf("picox86: CPU clock max (Ctrl-] s shows it)\n");
        }
        break;
    }
    case 's': case 'S':
        report();
        break;
    default:
        printf("picox86: Ctrl-] then d = dump screen, r = reset (fetches the BIOS again), "
               "t = CPU clock, s = speed\n");
        break;
    }
}

/* Feed what the terminal sent to the keyboard, as far as it has room. */
static void poll_input(void)
{
    static uint64_t last_rx;
    static int menu;
    int n;

    link_poll();                        /* USB runs from here: no background task */
    for (n = 0; n < 16 && pc_key_room(&pc) >= PC_TYPE_MAX; n++) {
        int c = getchar_timeout_us(0);
        if (c < 0)
            break;
        last_rx = time_us_64();
        if (menu) {
            menu = 0;
            command(c);
        } else if (c == MENU_KEY) {
            menu = 1;
        } else {
            pc_term_input(&pc, &term, (uint8_t)c);
        }
    }
    if (time_us_64() - last_rx > ESC_IDLE_US && pc_key_room(&pc) >= PC_TYPE_MAX)
        pc_term_idle(&pc, &term);
}

/* ---- startup ------------------------------------------------------------------- */

/* All the heap that is left, less a reserve: the PC's RAM with its BIOS at
 * the end. Nothing needs the heap after this. */
static uint8_t *alloc_pool(uint32_t *size)
{
    extern char __HeapLimit;
    char *brk = sbrk(0);
    uint32_t free = (uint32_t)(&__HeapLimit - brk), want;
    uint8_t *p = NULL;

    want = free > HEAP_RESERVE ? (free - HEAP_RESERVE) & ~(uint32_t)0xFFF : 0;
    if (want > 640u * 1024u + BIOS_SPACE)
        want = 640u * 1024u + BIOS_SPACE;
    while (want >= 2u * BIOS_SPACE && !(p = malloc(want)))
        want -= 4096u;
    *size = p ? want : 0;
    return p;
}

/* A text line on the screen before the PC owns it. */
static void screen_line(int row, const char *msg)
{
    unsigned i;
    pc.cga.mode = 0x29;                 /* 80x25 text, video on */
    for (i = 0; i < 80; i++) {
        pc.vram[(row * 80 + i) * 2] = (uint8_t)(*msg ? *msg++ : ' ');
        pc.vram[(row * 80 + i) * 2 + 1] = 0x07;
    }
}

/* Where the ROM is in the loader's 64 KB BIOS space. A Gertie board image
 * (such as bios/picox86_bios.64k) fills the whole F segment, the ROM at its
 * top and FF (or 00) below it; a plain ROM file sits at the start,
 * zero-padded, and goes at the top of the F segment in whole 4 KB pages.
 * Either way the ROM must end in a reset vector (EA = JMP FAR, 16 bytes from
 * the end). Only the ROM itself takes RAM. */
static int find_rom(uint8_t *img, uint32_t *off, uint32_t *size)
{
    uint32_t first = 0, last = BIOS_SPACE;

    if (img[BIOS_SPACE - 16] == 0xEA) {             /* F-segment image */
        uint8_t fill = img[0];
        while (first < BIOS_SPACE - 16 && img[first] == fill)
            first++;
        *off = first & ~(uint32_t)0xFFF;
        *size = BIOS_SPACE - *off;
        return 0;
    }
    while (last && !img[last - 1])
        last--;
    last = (last + 0x7FFu) & ~(uint32_t)0x7FF;      /* ROMs come in 2 KB steps; may end in 00 */
    if (last == 0 || img[last - 16] != 0xEA)
        return -1;
    *size = (last + 0xFFFu) & ~(uint32_t)0xFFF;     /* pad in front: the end stays the end */
    *off = BIOS_SPACE - *size;
    memmove(img + *off + (*size - last), img, last);
    memset(img + *off, 0xFF, *size - last);
    return 0;
}

/* Start (or restart) the PC: BIOS and drive A: from GertieBoardLoader if it
 * is serving on the link, else the ones built in. Like the Gertie board,
 * a request the loader does not answer means "use your own". */
static void boot(int power_on)
{
    pc_host_t host;
    uint32_t off = 0, size = 0, ram_size, r, top;
    uint8_t boot_sector[512];
    char msg[160];

    if (power_on) {                     /* the loader needs a moment to open the port */
        uint64_t t0 = time_us_64();
        screen_line(0, "picox86: waiting for GertieBoardLoader on the second USB serial port...");
        while (!link_attached() && time_us_64() - t0 < LINK_WAIT_US &&
               (tud_mounted() || time_us_64() - t0 < MOUNT_WAIT_US))
            link_poll();
    }

    bios_linked = 0;
    if (link_attached()) {
        for (r = 1; r <= BIOS_SPACE / 512u; r++)
            if (link_read(LINK_BIOS_CYL, 0, (uint8_t)r, pool + (r - 1) * 512u, LINK_SECTOR_US))
                break;
        if (r > BIOS_SPACE / 512u && find_rom(pool, &off, &size) == 0)
            bios_linked = 1;
        else if (r > BIOS_SPACE / 512u)
            link_message("picox86: the loader's BIOS image has no reset vector; using the built-in BIOS");
    }
    if (bios_linked) {
        memmove(pool + pool_size - size, pool + off, size);
    } else {
        size = (uint32_t)(picox86_bios_end - picox86_bios);
        memcpy(pool + pool_size - size, picox86_bios, size);   /* runs from RAM */
    }
    bios_size = size;

    /* The pool, top down: the BIOS, the EGA planes, then the PC's RAM - or,
     * with the PSRAM holding the RAM, the frames it is paged through. The
     * EGA has 256 KB with the PSRAM, as on the Gertie board, else 64 KB:
     * enough for mode 0Dh. */
    top = pool_size - size;
    ega_bytes = psram_ok ? 256u * 1024u : 64u * 1024u;
    while (ega_bytes && top < ega_bytes + MIN_LEFT)
        ega_bytes = ega_bytes > 64u * 1024u ? 64u * 1024u : 0;  /* a Pico: smaller, or none */
    top -= ega_bytes;
    if (psram_ok) {
        nframes = top / 4096u > PC_MAX_FRAMES ? PC_MAX_FRAMES : top / 4096u;
        ram_size = 640u * 1024u;
    } else {
        nframes = 0;
        ram_size = top & ~(uint32_t)0x3FFF;                 /* the BIOS counts 16 KB steps */
        if (ram_size > 640u * 1024u)
            ram_size = 640u * 1024u;
    }
    ram_kb = ram_size / 1024u;

    memset(&host, 0, sizeof host);
    host.disk_read = disk_read;
    host.disk_write = disk_write;
    host.speaker = speaker;
    host.post_code = post_code;
    host.link_out = link_out;
    host.ram_read = ram_read;
    host.ram_write = ram_write;
    pc_init(&pc, &host, psram_ok ? NULL : pool, ram_size, pool + pool_size - size, size,
            PICOX86_CPU_MODEL);
    if (psram_ok)
        pc_use_paging(&pc, pool, nframes);
    pc_bios_writable(&pc);              /* the BIOS keeps variables in its own segment */
    if (ega_bytes)
        pc_attach_ega(&pc, (uint32_t *)(void *)(pool + top), ega_bytes / 4u);
    set_speed(speed_khz);

    /* Drive A: the loader's image, sized by its boot sector like the Gertie
     * BIOS does; else the built-in one. */
    floppy_linked = 0;
    if (link_attached() && link_read(0, 0, 1, boot_sector, LINK_SECTOR_US) == 0) {
        uint32_t total = (uint32_t)boot_sector[19] | (uint32_t)boot_sector[20] << 8;
        floppy_size = (boot_sector[11] | boot_sector[12] << 8) == 512 ? total * 512u : 0;
        if (pc_insert_floppy(&pc, 0, floppy_size, 0)) {
            floppy_size = 1474560;      /* no usable BPB: the widest XT-era geometry */
            pc_insert_floppy(&pc, 0, floppy_size, 0);
        }
        floppy_linked = 1;
    } else {
        floppy_size = (uint32_t)(picox86_floppy_end - picox86_floppy);
        if (floppy_size && pc_insert_floppy(&pc, 0, floppy_size, !PICOX86_FLOPPY_WRITES))
            floppy_size = 0;
    }

    snprintf(msg, sizeof msg, "picox86: %lu KB RAM%s, EGA %lu KB, BIOS %lu KB %s, A: %lu KB %s",
             (unsigned long)ram_kb, psram_ok ? " in PSRAM" : "", (unsigned long)(ega_bytes / 1024u),
             (unsigned long)(size / 1024u), bios_linked ? "from the loader" : "built in",
             (unsigned long)(floppy_size / 1024u), floppy_linked ? "from the loader" : "built in");
    printf("%s; Ctrl-] ? for commands\n%s\n", msg, psram_status());
    link_message(msg);
    link_message(psram_status());
    rep.t = pace_t0 = time_us_64();
    rep.cycles = pace_c0 = 0;
}

int main(void)
{
    vreg_set_voltage(VREG_VSEL);
    sleep_ms(10);
    set_sys_clock_khz(DVI_TIMING.bit_clk_khz, true);
    tusb_init();                        /* the firmware owns TinyUSB (usb_descriptors.c); */
    stdio_init_all();                   /* the SDK's USB stdio expects it running */

#ifdef PICO_DEFAULT_LED_PIN
    gpio_init(PICO_DEFAULT_LED_PIN);
    gpio_set_dir(PICO_DEFAULT_LED_PIN, GPIO_OUT);
#endif
#if PICOX86_SPEAKER_PIN >= 0
    gpio_set_function(PICOX86_SPEAKER_PIN, GPIO_FUNC_PWM);
    pwm_set_clkdiv(pwm_gpio_to_slice_num(PICOX86_SPEAKER_PIN),
                   (float)clock_get_hz(clk_sys) / 1000000.0f);
    pwm_set_gpio_level(PICOX86_SPEAKER_PIN, 0);
    pwm_set_enabled(pwm_gpio_to_slice_num(PICOX86_SPEAKER_PIN), true);
#endif

    dvi0.timing = &DVI_TIMING;
    dvi0.ser_cfg = DVI_DEFAULT_SERIAL_CONFIG;
    dvi_init(&dvi0, next_striped_spin_lock_num(), next_striped_spin_lock_num());
    cga_render_init(&render, (const uint8_t *)VGA_ROM_F16, tmds_levels);

    hw_set_bits(&bus_ctrl_hw->priority, BUSCTRL_BUS_PRIORITY_PROC1_BITS);
    multicore_launch_core1(core1_main);

    pool = alloc_pool(&pool_size);
    if (!pool) {
        screen_line(0, "picox86: not enough RAM");
        for (;;)
            link_poll();
    }
    psram_ok = psram_init(pool);        /* tests in the pool, before the PC owns it */
    boot(1);

    for (;;) {
        uint64_t start = time_us_64(), clocks = pc.cpu_clocks, ran, now, due;

        poll_input();
        ran = time_us_64();
        pc_run(&pc, SLICE_CLKS);
        now = time_us_64();
        rep.busy += now - start;
        if (!speed_khz)
            meter_add(pc.cpu_clocks - clocks, now - ran);
#ifdef PICO_DEFAULT_LED_PIN
        gpio_put(PICO_DEFAULT_LED_PIN, (pc.fdc.dor & 0x30) != 0);   /* motor A or B */
#endif
        if (pc.error) {
            char msg[80];
            snprintf(msg, sizeof msg, "picox86: CPU stopped at %04X:%04X (unimplemented instruction)",
                     pc.cpu.s[SEG_CS], pc.cpu.ip);
            printf("%s; Ctrl-] r resets\n", msg);
            show_message(msg);
            while (pc.error) {          /* wait for a reset from the terminal */
                poll_input();
                sleep_ms(10);
            }
            pace_t0 = time_us_64();
            pace_c0 = pc.cycles;
            continue;
        }
        /* Real time: wait until the wall clock catches up with the PC. */
        due = pace_t0 + (pc.cycles - pace_c0) * 1000000u / PC_CPU_HZ;
        if (time_us_64() > due + MAX_BEHIND_US) {   /* too slow: let PC time slip */
            pace_t0 = time_us_64();
            pace_c0 = pc.cycles;
        } else {
            busy_wait_until(from_us_since_boot(due));
        }
    }
}
