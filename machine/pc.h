/*
 * pc.h - a portable IBM PC/XT built around cpu/i8086.
 *
 * The machine owns the chips of a 5160 motherboard plus a CGA and a floppy
 * controller, and runs them in emulated time (CPU clocks). It does no I/O of
 * its own: the platform supplies RAM, the BIOS image and disk access through
 * pc_host_t, feeds keys with pc_key(), and draws the screen from the CGA
 * state (pc->vram, pc->cga). The same code runs on a PC (host/pcemu.c) and on
 * the RP2040/RP2350.
 *
 * Time: pc->cycles counts clocks of a real XT's 4.77 MHz CPU, and every chip
 * is timed in those, so the 8253 always runs at 1.19 MHz. The emulated CPU
 * can be clocked faster (pc_set_cpu_hz, like a turbo XT): each instruction
 * then takes proportionally less of that time. Like many turbo XTs, the
 * BIOS self-test still runs at 4.77 MHz, because BIOSes time some hardware
 * checks with CPU loops (GLaBIOS's DMA check fails above ~15 MHz with 416 KB).
 * The self-test runs from the BIOS's reset entry to the boot sector at 7C00.
 *
 * Memory map:  00000-(RAM)   conventional RAM, supplied by the platform
 *              A0000-AFFFF   EGA bit planes, if attached and mapped there
 *              B8000-BFFFF   CGA 16 KB video RAM (mirrored at BC000)
 *              (1M - size)   BIOS, e.g. picox86's 24 KB at FA000 (bios/)
 *              anything else reads FF, writes are dropped
 */
#ifndef PC_H
#define PC_H

#include <stdint.h>
#include "i8086.h"

#define PC_CPU_HZ        4772727u /* 14.31818 MHz / 3 */
#define PC_CLKS_PER_TICK 4u       /* CPU clocks per PIT tick (1.193 MHz) */
#define PC_FLOPPIES      2

/* ---- platform services ---------------------------------------------------- */

struct pc;

typedef struct pc_host {
    void *ctx;
    /* Disk images. drive: 0-1 = floppy A-B. Transfer count 512-byte sectors
     * at a linear sector number. Return 0 on success. Required if a disk is
     * inserted. */
    int  (*disk_read)(void *ctx, int drive, uint32_t lba, uint8_t *buf, unsigned count);
    int  (*disk_write)(void *ctx, int drive, uint32_t lba, const uint8_t *buf, unsigned count);
    /* Optional: PC speaker. freq_hz = 0 means silent. */
    void (*speaker)(void *ctx, unsigned freq_hz);
    /* Optional: writes to port 80h (POST codes). */
    void (*post_code)(void *ctx, uint8_t code);
    /* Optional: bytes written to port 3F6. On the Gertie board that is a
     * window into the floppy controller's serial link to its host program,
     * and its BIOS writes whole, framed POST messages there. */
    void (*link_out)(void *ctx, uint8_t byte);
    /* Paged RAM (pc_use_paging): the store holding the PC's RAM, e.g. PSRAM.
     * addr and len are multiples of 4 KB. */
    void (*ram_read)(void *ctx, uint32_t addr, uint8_t *buf, uint32_t len);
    void (*ram_write)(void *ctx, uint32_t addr, const uint8_t *buf, uint32_t len);
    /* Optional, for debugging: called before every instruction. */
    void (*trace)(void *ctx, const struct pc *pc);
} pc_host_t;

/* ---- chips ------------------------------------------------------------- */

typedef struct {               /* 8259A interrupt controller */
    uint8_t irr, isr, imr;
    uint8_t icw1, vector, icw_step, auto_eoi, read_isr;
} pc_pic_t;

typedef struct {               /* one 8253 counter */
    uint32_t reload;           /* N, 1..65536 */
    uint32_t count;            /* modes 0,1,2,4,5: current count; mode 3: phase */
    uint16_t latch;
    uint8_t  mode, rw, armed, out, gate, fired;
    uint8_t  latched, rd_hi, wr_hi, wr_lsb;
} pc_pit_ch_t;

typedef struct {
    pc_pit_ch_t ch[3];
    uint64_t synced;           /* emulated time the counters are valid for */
} pc_pit_t;

typedef struct {               /* 8237 DMA controller + page registers */
    uint16_t base_addr[4], addr[4], base_count[4], count[4];
    uint8_t  mode[4], page[4];
    uint8_t  cmd, status, mask, temp, flipflop;
} pc_dma_t;

typedef struct {               /* 8255 PPI port B + XT keyboard interface */
    uint8_t  portb;            /* last write to port 61h */
    uint8_t  data;             /* scancode latch, port 60h */
    uint8_t  full;             /* latch holds a byte (IRQ 1 requested) */
    uint8_t  q[64];            /* scancodes waiting to be shifted in */
    uint8_t  qhead, qtail;
    uint64_t next;             /* earliest time for the next byte */
} pc_kbd_t;

typedef struct {               /* CGA: 6845 CRTC + mode/colour registers */
    uint8_t index, reg[32];    /* 0-17 the 6845's; up to 18h an EGA's CRTC */
    uint8_t mode, color;
} pc_cga_t;

typedef struct {               /* EGA beside the CGA (ega.c) */
    uint32_t *planes;          /* one word per offset, plane n in byte n; NULL: no EGA */
    uint32_t mask;             /* bytes per plane - 1 */
    uint32_t latch;            /* the four latches */
    uint8_t  seq_index, seq[5];
    uint8_t  gc_index, gc[9];
    uint8_t  ac_index, ac_flip, ac[0x14];
    uint8_t  misc;
} pc_ega_t;

typedef struct {               /* one floppy drive */
    uint8_t  present;          /* the drive exists (seeks work without a disk) */
    uint8_t  media, wp, heads, spt;
    uint16_t cyls, cyl;
} pc_fdd_t;

typedef struct {               /* NEC 765 floppy controller */
    uint8_t  dor, msr;
    uint8_t  cmd[9], ncmd, cmd_len;
    uint8_t  res[7], nres, res_pos;
    uint8_t  st0, sense_pending, reset_sense, busy;
    uint64_t done_at;          /* emulated time the current command completes */
    pc_fdd_t fdd[PC_FLOPPIES];
    /* Non-DMA mode (SPECIFY with ND = 1): the data of READ/WRITE DATA moves
     * through port 3F5, one sector buffered at a time. */
    uint8_t  nd;               /* non-DMA mode selected */
    uint8_t  xfer;             /* in its execution phase: 1 read, 2 write */
    uint8_t  xd, xmt, xc, xh, xr, xn, xeot, xst0;
    uint16_t xpos;             /* next byte of sec[] */
    uint8_t  sec[512];
} pc_fdc_t;

#define PC_MAX_FRAMES 255

typedef struct {               /* paged RAM (paging.c) */
    uint8_t *frames;           /* nframes x 4 KB of host memory */
    uint16_t nframes, hand;    /* hand: the clock's */
    uint8_t  frame_of[160];    /* PC page -> frame + 1, 0 = not resident */
    uint8_t  stored[160];      /* the page has been written to the store */
    uint8_t  page_of[PC_MAX_FRAMES];   /* frame -> PC page + 1, 0 = free */
    uint8_t  dirty[PC_MAX_FRAMES], ref[PC_MAX_FRAMES];
    uint32_t faults, soft, writebacks; /* page-ins, remaps, page-outs */
} pc_paging_t;

/* ---- the machine ---------------------------------------------------------- */

typedef struct pc {
    i8086_t     cpu;
    i8086_bus_t bus;
    pc_host_t   host;

    uint8_t    *ram;
    uint32_t    ram_size;
    const uint8_t *bios;
    uint32_t    bios_size;
    uint8_t     vram[16384];

    uint64_t    cycles;        /* emulated time since power-on, in 4.77 MHz clocks */
    uint64_t    next_event;    /* when a chip next needs attention */
    uint64_t    cpu_clocks;    /* clocks the CPU has executed (halted time excluded) */
    uint64_t    idle;          /* emulated time the CPU spent halted */
    uint32_t    cpu_hz;        /* the CPU's clock right now */
    uint32_t    turbo_hz;      /* its clock outside the BIOS self-test */
    uint32_t    clk_step;      /* time per CPU clock, 16.16 fixed point */
    uint32_t    clk_frac;      /* fraction of a time clock carried over */
    uint8_t     slow_post;     /* run the self-test at 4.77 MHz (default 1) */
    uint8_t     posting;       /* in the self-test: from F000:E05B to 0000:7C00 */
    uint16_t    watch_cs, watch_ip; /* the address that ends that state */
    uint8_t     switches;      /* SW1 DIP switches = BIOS equipment byte */
    uint8_t     nmi_mask;
    int         error;         /* set when the CPU hits an unimplemented opcode */

    pc_pic_t    pic;
    pc_pit_t    pit;
    pc_dma_t    dma;
    pc_kbd_t    kbd;
    pc_cga_t    cga;
    pc_ega_t    ega;
    pc_fdc_t    fdc;
    pc_paging_t paging;
} pc_t;

/* Set up the machine. ram_size: multiple of 4 KB, up to 640 KB. The BIOS
 * image is mapped so that it ends at FFFFF. cpu_model: I8086_MODEL_xx. */
void pc_init(pc_t *pc, const pc_host_t *host, uint8_t *ram, uint32_t ram_size,
             const uint8_t *bios, uint32_t bios_size, int cpu_model);
void pc_reset(pc_t *pc);

/* Make the BIOS area writable, as on the Gertie board, whose boot loader
 * copies the BIOS into RAM: its BIOS keeps variables in its own segment.
 * The bios buffer given to pc_init() must then be writable. */
void pc_bios_writable(pc_t *pc);

/* Floppy image in drive 0/1 of `bytes` total size (geometry is derived from
 * the size: 160K-1.44M). bytes = 0 ejects. Returns 0, or -1 for a size that
 * is not a known floppy format. */
int  pc_insert_floppy(pc_t *pc, int drive, uint32_t bytes, int write_protected);

/* Clock the CPU at hz (1 MHz and up; 0 = PC_CPU_HZ). The rest of the
 * machine keeps the speed of a real XT. Kept across pc_reset(). With
 * pc->slow_post set (the default) the BIOS self-test runs at 4.77 MHz: hz
 * takes effect when the boot sector starts at 0000:7C00, and the CPU drops
 * back to 4.77 when the BIOS restarts at its self-test entry F000:E05B
 * (reset, Ctrl-Alt-Del). pc->cpu_hz is the clock in use. */
void pc_set_cpu_hz(pc_t *pc, uint32_t hz);

/* Run at least `clocks` of emulated time (4.77 MHz clocks, whatever the CPU
 * clock). Returns the time actually run; stops early (returning less) if
 * pc->error gets set. */
uint32_t pc_run(pc_t *pc, uint32_t clocks);

/* Queue an XT (set 1) scancode: make code, or make | 0x80 for break. A full
 * queue drops it; pc_key_room() says how many more fit. */
void pc_key(pc_t *pc, uint8_t scancode);
int  pc_key_room(const pc_t *pc);

/* Keep the PC's RAM (pc_init's ram_size, with ram = NULL) in the host's
 * backing store (pc_host_t.ram_read/ram_write), through nframes 4 KB frames
 * of host memory used as a cache, paged on demand: the PC can have 640 KB
 * where the host has less. nframes: 8 to PC_MAX_FRAMES. Call after
 * pc_init(); pc_init() ends it. */
void pc_use_paging(pc_t *pc, uint8_t *frames, unsigned nframes);

/* Give the PC an EGA beside its CGA, as on the Gertie board: its registers
 * and planes (bytes_per_plane a power of two, 16-64 KB; 64 KB is a 256 KB
 * EGA). planes: 4 * bytes_per_plane bytes, one word per offset. The BIOS
 * must drive it (the Gertie BIOS's INT 10h does mode 0Dh). Kept across
 * pc_reset(). */
void pc_attach_ega(pc_t *pc, uint32_t *planes, uint32_t bytes_per_plane);

/* Is the EGA showing graphics from its planes (not the CGA)? */
int  pc_ega_graphics(const pc_t *pc);

/* CGA status, for renderers: text columns (40/80) or 0 in graphics modes,
 * start address of the visible page and cursor position (word offsets in
 * vram), cursor visible flag (blink phase included). */
int  pc_cga_columns(const pc_t *pc);
uint16_t pc_cga_start(const pc_t *pc);
int  pc_cga_cursor(const pc_t *pc, uint16_t *offset);

#endif
