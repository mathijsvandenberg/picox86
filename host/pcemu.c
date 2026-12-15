/*
 * pcemu.c - runs the portable PC/XT (machine/) on a PC, for development.
 *
 *   pcemu [--bios ROM] [--fda IMG] [--fdb IMG] [options]
 *
 * Options:
 *   --bios ROM        BIOS image: a ROM, or a 64 KB F-segment image (.64k);
 *                     default picox86's, bios/picox86_bios.bin. The BIOS area
 *                     is writable, as on the Pico and the Gertie board (their
 *                     BIOS keeps variables in its own segment)
 *   --cpu 8088|186    CPU model (default 8088)
 *   --ram KB          conventional memory, 64-640 (default 640)
 *   --mhz N           CPU clock in MHz (default 4.77); the timer and the
 *                     rest of the machine keep a real XT's speed
 *   --write           save floppy writes back to the image files on exit
 *   --readonly        insert the floppies write-protected
 *   --ega             a 256 KB EGA beside the CGA, as on the Pico with its
 *                     PSRAM (the BIOS sets mode 0Dh; --png shows EGA)
 *   --paged N         keep the RAM in a backing store behind N 4 KB frames, as
 *                     the Pico does with its PSRAM; --post prints the faults
 *   --headless SECS   run SECS of emulated time as fast as possible, print the
 *                     text screen and how fast this PC ran the CPU, exit
 *                     (also the only mode off Windows)
 *   --keys TEXT       type TEXT on the emulated keyboard; \n Enter, \e Esc,
 *                     \t Tab, \b Backspace, \d Ctrl-Alt-Del, \\ backslash,
 *                     \wN; wait N seconds
 *   --keys-at SECS    emulated time to start typing (default 0)
 *   --turbo           interactive: run as fast as possible, not at 4.77 MHz
 *   --post            print POST codes (port 80h), and the BIOS's POST
 *                     messages (its link frames to the loader on port 3F6)
 *   --trace           on a CPU error, print the last 32 instruction addresses
 *   --break SEG:OFF   stop when CS:IP reaches SEG:OFF (implies --trace)
 *   --png FILE        headless: also save the screen as the Pico would show
 *                     it over DVI (picox86/cga_render.c), as a PNG
 *
 * Interactive mode (Windows console): the CGA text screen is drawn in the
 * console, keys go to the emulated keyboard, F12 quits.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "pc.h"
#include "term.h"
#include "screenshot.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

/* ---- disk images ------------------------------------------------------------ */

typedef struct {
    const char *path;
    uint8_t    *data;
    uint32_t    size;
    int         dirty;
} image_t;

typedef struct {
    image_t fd[PC_FLOPPIES];
    int     post;
    int     trace;
    uint32_t ring[32];
    unsigned ring_pos;
    uint32_t brk;          /* SEG:OFF, or 0 */
    int     hit;
} host_t;

static int disk_read(void *ctx, int drive, uint32_t lba, uint8_t *buf, unsigned count)
{
    image_t *im = &((host_t *)ctx)->fd[drive];
    uint64_t off = (uint64_t)lba * 512u;
    if (drive >= PC_FLOPPIES || !im->data || off + count * 512u > im->size)
        return -1;
    memcpy(buf, im->data + off, count * 512u);
    return 0;
}

static int disk_write(void *ctx, int drive, uint32_t lba, const uint8_t *buf, unsigned count)
{
    image_t *im = &((host_t *)ctx)->fd[drive];
    uint64_t off = (uint64_t)lba * 512u;
    if (drive >= PC_FLOPPIES || !im->data || off + count * 512u > im->size)
        return -1;
    memcpy(im->data + off, buf, count * 512u);
    im->dirty = 1;
    return 0;
}

/* --paged: the backing store, as the Pico's PSRAM */
static uint8_t backing[640 * 1024];

static void ram_read(void *ctx, uint32_t addr, uint8_t *buf, uint32_t len)
{
    (void)ctx;
    memcpy(buf, backing + addr, len);
}

static void ram_write(void *ctx, uint32_t addr, const uint8_t *buf, uint32_t len)
{
    (void)ctx;
    memcpy(backing + addr, buf, len);
}

static void post_code(void *ctx, uint8_t code)
{
    if (((host_t *)ctx)->post)
        fprintf(stderr, "POST %02X\n", code);
}

/* Port 3F6: the Gertie BIOS frames its POST messages for the floppy link,
 * 33 03 len 0 0 text. Print the text, and any byte outside a frame: the
 * loader would take a stray 33 (a text '3') for the start of a frame and
 * lose the real one after it. */
static void link_out(void *ctx, uint8_t b)
{
    static uint8_t frame[5 + 255];
    static unsigned n;
    host_t *h = ctx;

    if (n == 0 && b != 0x33) {
        if (h->post)
            fprintf(stderr, "LINK stray byte %02X ('%c') outside a frame\n", b,
                    b >= 0x20 && b < 0x7F ? b : '.');
        return;
    }
    frame[n++] = b;
    if (n == 2 && b != 0x03) {
        if (h->post)
            fprintf(stderr, "LINK frame type %02X is not a POST message\n", b);
        n = 0;
    } else if (n >= 5 && n == 5u + frame[2]) {
        if (h->post)
            fprintf(stderr, "BOARD %.*s\n", (int)frame[2], (const char *)frame + 5);
        n = 0;
    }
}

static void trace(void *ctx, const struct pc *pc)
{
    host_t *h = ctx;
    uint32_t a = ((uint32_t)pc->cpu.s[SEG_CS] << 16) | pc->cpu.ip;
    h->ring[h->ring_pos++ % 32] = a;
    if (a == h->brk && h->brk) {
        h->hit = 1;
        ((pc_t *)pc)->error = -2; /* stop pc_run() */
    }
}

static uint8_t *load_file(const char *path, uint32_t *size)
{
    FILE *f = fopen(path, "rb");
    uint8_t *data;
    long n;

    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    data = n > 0 ? malloc((size_t)n) : NULL;
    if (!data || fread(data, 1, (size_t)n, f) != (size_t)n) {
        free(data);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *size = (uint32_t)n;
    return data;
}

/* ---- typing --------------------------------------------------------------------- */

/* Feed the next character of *keys when the keyboard has drained. */
static void type_keys(pc_t *pc, const char **keys)
{
    static uint64_t wait_until;
    const char *k = *keys;
    unsigned ch, key;

    if (!k || !*k || pc->kbd.qhead != pc->kbd.qtail || pc->kbd.full || pc->cycles < wait_until)
        return;
    ch = (unsigned char)*k++;
    if (ch == '\\' && *k == 'w') {         /* \wN; : pause N emulated seconds */
        wait_until = pc->cycles + (uint64_t)strtoul(k + 1, (char **)&k, 10) * PC_CPU_HZ;
        if (*k == ';')
            k++;
        *keys = k;
        return;
    }
    if (ch == '\\' && *k == 'd') {         /* \d: Ctrl-Alt-Del */
        *keys = k + 1;
        pc_type(pc, 0x53, PC_CTRL | PC_ALT);
        return;
    }
    if (ch == '\\' && *k) {
        switch (*k++) {
        case 'n': ch = '\n'; break;
        case 'e': ch = 0x1B; break;
        case 't': ch = '\t'; break;
        case 'b': ch = '\b'; break;
        default:  ch = '\\'; break;
        }
    }
    *keys = k;
    key = pc_ascii_key(ch);
    if (key)
        pc_type(pc, (uint8_t)key, key >> 8);
}

/* ---- screen ---------------------------------------------------------------- */

static void print_row(void *ctx, const char *s)
{
    fputs(s, (FILE *)ctx);
}

/* Print the text screen as UTF-8, trailing blanks trimmed. */
static void dump_screen(const pc_t *pc, FILE *f)
{
    pc_term_dump(pc, print_row, f, "\n");
}

/* Save the picture the Pico would send over DVI. */
static int save_png(const pc_t *pc, const char *path)
{
    static cga_render_t r;
    static uint8_t rgb[SHOT_W * SHOT_H * 3];
    shot_init(&r);
    shot_frame(&r, pc, rgb);
    return shot_write_png(path, rgb, SHOT_W, SHOT_H);
}

#ifdef _WIN32
/* ---- interactive Windows console --------------------------------------------- */

static HANDLE con_out, con_in, con_old;
static DWORD con_in_mode;

static void con_open(void)
{
    CONSOLE_CURSOR_INFO ci = {25, TRUE};
    COORD size = {80, 25};
    SMALL_RECT win = {0, 0, 79, 24};

    con_old = GetStdHandle(STD_OUTPUT_HANDLE);
    con_in = GetStdHandle(STD_INPUT_HANDLE);
    con_out = CreateConsoleScreenBuffer(GENERIC_READ | GENERIC_WRITE, 0, NULL,
                                        CONSOLE_TEXTMODE_BUFFER, NULL);
    SetConsoleScreenBufferSize(con_out, size);
    SetConsoleWindowInfo(con_out, TRUE, &win);
    SetConsoleActiveScreenBuffer(con_out);
    SetConsoleCursorInfo(con_out, &ci);
    GetConsoleMode(con_in, &con_in_mode);
    SetConsoleMode(con_in, ENABLE_EXTENDED_FLAGS); /* raw keys: Ctrl+C goes to the PC */
}

static void con_close(void)
{
    SetConsoleMode(con_in, con_in_mode);
    SetConsoleActiveScreenBuffer(con_old);
    CloseHandle(con_out);
}

static void con_draw(const pc_t *pc)
{
    static CHAR_INFO cells[80 * 25];
    int cols = pc_cga_columns(pc), x, y;
    uint16_t start = pc_cga_start(pc), cur;
    COORD size = {80, 25}, origin = {0, 0};
    SMALL_RECT rect = {0, 0, 79, 24};
    CONSOLE_CURSOR_INFO ci;
    int show = pc_cga_cursor(pc, &cur);

    for (y = 0; y < 25; y++)
        for (x = 0; x < 80; x++) {
            CHAR_INFO *c = &cells[y * 80 + x];
            if (!cols || x >= cols || !(pc->cga.mode & 8)) {
                c->Char.UnicodeChar = L' ';
                c->Attributes = 0x07;
                continue;
            }
            {
                unsigned off = ((start + y * cols + x) * 2u) & 0x3FFFu;
                uint8_t a = pc->vram[off + 1];
                c->Char.UnicodeChar = (WCHAR)pc_cp437[pc->vram[off]];
                /* CGA and console attributes share the IRGB layout; the
                 * blink bit shows as a bright background */
                c->Attributes = a;
            }
        }
    WriteConsoleOutputW(con_out, cells, size, origin, &rect);
    ci.dwSize = 25;
    ci.bVisible = show && cols && cur >= start && cur < start + cols * 25;
    SetConsoleCursorInfo(con_out, &ci);
    if (ci.bVisible) {
        COORD p;
        p.X = (SHORT)((cur - start) % cols);
        p.Y = (SHORT)((cur - start) / cols);
        SetConsoleCursorPosition(con_out, p);
    }
}

/* Console key events carry set-1 scancodes already. Returns 1 to quit. */
static int con_keys(pc_t *pc)
{
    INPUT_RECORD ev[32];
    DWORD n = 0, i;

    if (!GetNumberOfConsoleInputEvents(con_in, &n) || !n)
        return 0;
    if (!ReadConsoleInputW(con_in, ev, 32, &n))
        return 0;
    for (i = 0; i < n; i++) {
        KEY_EVENT_RECORD *k = &ev[i].Event.KeyEvent;
        uint8_t sc;
        if (ev[i].EventType != KEY_EVENT)
            continue;
        if (k->wVirtualKeyCode == VK_F12)
            return 1;
        sc = (uint8_t)k->wVirtualScanCode;
        if (!sc || sc > 0x58)
            continue;
        /* XT keyboards have no E0 prefix: arrows etc. arrive as their keypad twins */
        if (k->bKeyDown) {
            WORD rep;
            for (rep = 0; rep < (k->wRepeatCount ? k->wRepeatCount : 1); rep++)
                pc_key(pc, sc);
        } else {
            pc_key(pc, (uint8_t)(sc | 0x80));
        }
    }
    return 0;
}

static double now_s(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER t;
    if (!f.QuadPart)
        QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart / (double)f.QuadPart;
}

static void run_interactive(pc_t *pc, int turbo, const char **keys, double keys_at)
{
    double t0 = now_s(), next_draw = 0;
    uint64_t c0 = pc->cycles;

    con_open();
    while (!pc->error) {
        double now = now_s() - t0;
        if (con_keys(pc))
            break;
        if ((double)pc->cycles / PC_CPU_HZ >= keys_at)
            type_keys(pc, keys);
        if (turbo || (double)(pc->cycles - c0) / PC_CPU_HZ < now)
            pc_run(pc, PC_CPU_HZ / 200);
        else
            Sleep(1);
        if (now >= next_draw) {
            con_draw(pc);
            next_draw = now + 1.0 / 30;
        }
    }
    con_close();
}
#endif

/* ---- main ---------------------------------------------------------------------- */

static void usage(void)
{
    fprintf(stderr,
            "usage: pcemu [--bios ROM] [--fda IMG] [--fdb IMG] [--cpu 8088|186] [--ram KB] [--mhz N] [--paged N]\n"
            "             [--write] [--readonly] [--ega] [--headless SECS] [--keys TEXT]\n"
            "             [--keys-at SECS] [--png FILE] [--turbo] [--post] [--trace]\n");
    exit(2);
}

int main(int argc, char **argv)
{
    static pc_t pc;
    static host_t host;
    static uint8_t ram[640 * 1024];
    const char *bios_path = PCEMU_BIOS, *keys = NULL, *png = NULL;
    double headless = -1, keys_at = 0, mhz = 0;
    static uint32_t ega_planes[65536];
    static uint8_t frames[PC_MAX_FRAMES * 4096];
    int i, model = I8086_MODEL_8088, turbo = 0, write_back = 0, readonly = 0, ega = 0, rc = 0;
    unsigned paged = 0;
    uint32_t ram_kb = 640, bios_size = 0;
    uint8_t *bios;
    pc_host_t hc;

    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--bios") && v) { bios_path = v; i++; }
        else if (!strcmp(a, "--fda") && v) { host.fd[0].path = v; i++; }
        else if (!strcmp(a, "--fdb") && v) { host.fd[1].path = v; i++; }
        else if (!strcmp(a, "--cpu") && v) { model = strstr(v, "186") || strstr(v, "188") ? I8086_MODEL_80186 : I8086_MODEL_8088; i++; }
        else if (!strcmp(a, "--ram") && v) { ram_kb = (uint32_t)atoi(v); i++; }
        else if (!strcmp(a, "--mhz") && v) { mhz = atof(v); i++; }
        else if (!strcmp(a, "--headless") && v) { headless = atof(v); i++; }
        else if (!strcmp(a, "--keys") && v) { keys = v; i++; }
        else if (!strcmp(a, "--keys-at") && v) { keys_at = atof(v); i++; }
        else if (!strcmp(a, "--turbo")) turbo = 1;
        else if (!strcmp(a, "--write")) write_back = 1;
        else if (!strcmp(a, "--readonly")) readonly = 1;
        else if (!strcmp(a, "--bios-rw")) ;      /* the BIOS is always writable now */
        else if (!strcmp(a, "--ega")) ega = 1;
        else if (!strcmp(a, "--paged") && v) { paged = (unsigned)atoi(v); i++; }
        else if (!strcmp(a, "--png") && v) { png = v; i++; }
        else if (!strcmp(a, "--post")) host.post = 1;
        else if (!strcmp(a, "--trace")) host.trace = 1;
        else if (!strcmp(a, "--break") && v) {
            unsigned seg = 0, off = 0;
            if (sscanf(v, "%x:%x", &seg, &off) != 2)
                usage();
            host.brk = (seg << 16) | off;
            host.trace = 1;
            i++;
        }
        else usage();
    }
    if (ram_kb < 64 || ram_kb > 640 || (mhz != 0 && (mhz < 1 || mhz > 1000)) ||
        (paged && (paged < 8 || paged > PC_MAX_FRAMES)))
        usage();
    bios = load_file(bios_path, &bios_size);
    if (!bios || bios_size > 65536) {
        fprintf(stderr, "%s: cannot load BIOS image\n", bios_path);
        return 2;
    }
    memset(&hc, 0, sizeof hc);
    hc.ctx = &host;
    hc.disk_read = disk_read;
    hc.disk_write = disk_write;
    hc.post_code = post_code;
    hc.link_out = link_out;
    hc.ram_read = ram_read;
    hc.ram_write = ram_write;
    if (host.trace)
        hc.trace = trace;
    pc_init(&pc, &hc, paged ? NULL : ram, ram_kb * 1024u & ~0xFFFu, bios, bios_size, model);
    if (paged)
        pc_use_paging(&pc, frames, paged);
    pc_set_cpu_hz(&pc, (uint32_t)(mhz * 1e6));
    pc_bios_writable(&pc);
    if (ega)
        pc_attach_ega(&pc, ega_planes, 65536);
    for (i = 0; i < PC_FLOPPIES; i++) {
        image_t *im = &host.fd[i];
        if (!im->path)
            continue;
        im->data = load_file(im->path, &im->size);
        if (!im->data || pc_insert_floppy(&pc, i, im->size, readonly)) {
            fprintf(stderr, "%s: cannot load, or not a floppy image size\n", im->path);
            return 2;
        }
    }

#ifdef _WIN32
    if (headless < 0) {
        run_interactive(&pc, turbo, &keys, keys_at);
    } else
#endif
    {
        uint64_t end = (uint64_t)(headless < 0 ? 10.0 : headless) * PC_CPU_HZ;
        clock_t t0 = clock();
        double wall, busy;
        (void)turbo;
        while (pc.cycles < end && !pc.error) {
            if ((double)pc.cycles / PC_CPU_HZ >= keys_at)
                type_keys(&pc, &keys);
            pc_run(&pc, PC_CPU_HZ / 100);
        }
        wall = (double)(clock() - t0) / CLOCKS_PER_SEC;
        dump_screen(&pc, stdout);
        if (png && save_png(&pc, png)) {
            fprintf(stderr, "%s: cannot write\n", png);
            rc = 1;
        }
        printf("-- %.2f s emulated, CS:IP %04X:%04X\n", (double)pc.cycles / PC_CPU_HZ,
               pc.cpu.s[SEG_CS], pc.cpu.ip);
        if (paged && host.post)
            fprintf(stderr, "PAGING %u frames: %lu page-ins, %lu page-outs, %lu remaps in %.0f s\n", paged,
                    (unsigned long)pc.paging.faults, (unsigned long)pc.paging.writebacks,
                    (unsigned long)pc.paging.soft, (double)pc.cycles / PC_CPU_HZ);
        if (ega && host.post) {         /* EGA state, for debugging its use */
            unsigned n, used = 0;
            for (n = 0; n < 65536; n++)
                used += ega_planes[n] != 0;
            fprintf(stderr, "EGA %s, %u offsets in use; GC", pc_ega_graphics(&pc) ? "graphics" : "off", used);
            for (n = 0; n < sizeof pc.ega.gc; n++)
                fprintf(stderr, " %02X", pc.ega.gc[n]);
            fprintf(stderr, "; SEQ");
            for (n = 0; n < sizeof pc.ega.seq; n++)
                fprintf(stderr, " %02X", pc.ega.seq[n]);
            fprintf(stderr, "; start %02X%02X offset %02X; AC", pc.cga.reg[12], pc.cga.reg[13], pc.cga.reg[0x13]);
            for (n = 0; n < sizeof pc.ega.ac; n++)
                fprintf(stderr, " %02X", pc.ega.ac[n]);
            fprintf(stderr, "\n");
        }
        /* CPU busy: the share of emulated time not spent halted */
        busy = pc.cycles ? 1.0 - (double)pc.idle / (double)pc.cycles : 0;
        printf("-- CPU %.2f MHz, busy %.0f%%; this PC ran it at %.0f MHz (%.2f s)\n",
               pc.cpu_hz / 1e6, 100 * busy, wall > 0 ? (double)pc.cpu_clocks / wall / 1e6 : 0, wall);
    }
    if (pc.error) {
        uint32_t a = ((uint32_t)pc.cpu.s[SEG_CS] << 4) + pc.cpu.ip;
        const i8086_t *c = &pc.cpu;
        fprintf(stderr, "CPU stopped (%s) at %04X:%04X:", host.hit ? "breakpoint" : "unimplemented instruction",
                pc.cpu.s[SEG_CS], pc.cpu.ip);
        for (i = 0; i < 6; i++)
            fprintf(stderr, " %02X", pc.bus.rd[((a + i) >> 12) & 0xFF] ?
                    pc.bus.rd[((a + i) >> 12) & 0xFF][(a + i) & 0xFFF] : 0xFF);
        fprintf(stderr, "\n  AX=%04X BX=%04X CX=%04X DX=%04X SP=%04X BP=%04X SI=%04X DI=%04X\n"
                        "  ES=%04X SS=%04X DS=%04X FL=%04X\n",
                c->r[REG_AX], c->r[REG_BX], c->r[REG_CX], c->r[REG_DX], c->r[REG_SP], c->r[REG_BP],
                c->r[REG_SI], c->r[REG_DI], c->s[SEG_ES], c->s[SEG_SS], c->s[SEG_DS], c->flags);
        if (host.trace)
            for (i = 0; i < 32; i++) {
                uint32_t r = host.ring[(host.ring_pos + i) % 32];
                fprintf(stderr, "  %04X:%04X\n", r >> 16, r & 0xFFFF);
            }
        rc = host.hit ? 0 : 1;
    }
    for (i = 0; i < PC_FLOPPIES; i++) {
        image_t *im = &host.fd[i];
        if (write_back && im->dirty) {
            FILE *f = fopen(im->path, "wb");
            if (!f || fwrite(im->data, 1, im->size, f) != im->size)
                fprintf(stderr, "%s: could not save\n", im->path);
            if (f)
                fclose(f);
        }
    }
    return rc;
}
