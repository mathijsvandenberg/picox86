/*
 * pcemu.c - runs the portable PC/XT (machine/) on a PC, for development.
 *
 *   pcemu --bios ROM [--fda IMG] [--fdb IMG] [options]
 *
 * Options:
 *   --cpu 8088|186    CPU model (default 8088)
 *   --ram KB          conventional memory, 64-640 (default 640)
 *   --write           save floppy writes back to the image files on exit
 *   --headless SECS   run SECS of emulated time as fast as possible, print the
 *                     text screen, exit (also the only mode off Windows)
 *   --keys TEXT       type TEXT on the emulated keyboard; \n Enter, \e Esc,
 *                     \t Tab, \b Backspace, \\ backslash, \wN; wait N seconds
 *   --keys-at SECS    emulated time to start typing (default 0)
 *   --turbo           interactive: run as fast as possible, not at 4.77 MHz
 *   --post            print POST codes (port 80h)
 *   --trace           on a CPU error, print the last 32 instruction addresses
 *   --break SEG:OFF   stop when CS:IP reaches SEG:OFF (implies --trace)
 *
 * Interactive mode (Windows console): the CGA text screen is drawn in the
 * console, keys go to the emulated keyboard, F12 quits.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pc.h"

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

static void post_code(void *ctx, uint8_t code)
{
    if (((host_t *)ctx)->post)
        fprintf(stderr, "POST %02X\n", code);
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

/* ---- typing: ASCII to XT scancodes (US layout) ------------------------------------ */

static uint16_t ascii_scan[128]; /* scancode, | 0x100 if Shift is needed */

static void init_ascii_scan(void)
{
    static const struct { const char *lo, *hi; uint8_t first; } rows[] = {
        {"1234567890-=", "!@#$%^&*()_+", 0x02},
        {"qwertyuiop[]", "QWERTYUIOP{}", 0x10},
        {"asdfghjkl;'`", "ASDFGHJKL:\"~", 0x1E},
        {"\\zxcvbnm,./", "|ZXCVBNM<>?", 0x2B},
    };
    unsigned r, i;
    for (r = 0; r < sizeof rows / sizeof rows[0]; r++)
        for (i = 0; rows[r].lo[i]; i++) {
            ascii_scan[(unsigned char)rows[r].lo[i]] = (uint16_t)(rows[r].first + i);
            ascii_scan[(unsigned char)rows[r].hi[i]] = (uint16_t)(0x100 | (rows[r].first + i));
        }
    ascii_scan[' '] = 0x39;
    ascii_scan['\n'] = ascii_scan['\r'] = 0x1C;
    ascii_scan['\t'] = 0x0F;
    ascii_scan['\b'] = 0x0E;
    ascii_scan[0x1B] = 0x01;
}

/* Feed the next character of *keys when the keyboard has drained. */
static void type_keys(pc_t *pc, const char **keys)
{
    static uint64_t wait_until;
    const char *k = *keys;
    unsigned ch;
    uint16_t sc;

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
    sc = ch < 128 ? ascii_scan[ch] : 0;
    if (!sc)
        return;
    if (sc & 0x100)
        pc_key(pc, 0x2A);              /* left Shift down */
    pc_key(pc, (uint8_t)sc);
    pc_key(pc, (uint8_t)(sc | 0x80));
    if (sc & 0x100)
        pc_key(pc, 0xAA);              /* left Shift up */
}

/* ---- screen ---------------------------------------------------------------- */

static const uint16_t cp437[256] = {
    0x0020, 0x263A, 0x263B, 0x2665, 0x2666, 0x2663, 0x2660, 0x2022, 0x25D8, 0x25CB, 0x25D9, 0x2642, 0x2640, 0x266A, 0x266B, 0x263C,
    0x25BA, 0x25C4, 0x2195, 0x203C, 0x00B6, 0x00A7, 0x25AC, 0x21A8, 0x2191, 0x2193, 0x2192, 0x2190, 0x221F, 0x2194, 0x25B2, 0x25BC,
    0x0020, 0x0021, 0x0022, 0x0023, 0x0024, 0x0025, 0x0026, 0x0027, 0x0028, 0x0029, 0x002A, 0x002B, 0x002C, 0x002D, 0x002E, 0x002F,
    0x0030, 0x0031, 0x0032, 0x0033, 0x0034, 0x0035, 0x0036, 0x0037, 0x0038, 0x0039, 0x003A, 0x003B, 0x003C, 0x003D, 0x003E, 0x003F,
    0x0040, 0x0041, 0x0042, 0x0043, 0x0044, 0x0045, 0x0046, 0x0047, 0x0048, 0x0049, 0x004A, 0x004B, 0x004C, 0x004D, 0x004E, 0x004F,
    0x0050, 0x0051, 0x0052, 0x0053, 0x0054, 0x0055, 0x0056, 0x0057, 0x0058, 0x0059, 0x005A, 0x005B, 0x005C, 0x005D, 0x005E, 0x005F,
    0x0060, 0x0061, 0x0062, 0x0063, 0x0064, 0x0065, 0x0066, 0x0067, 0x0068, 0x0069, 0x006A, 0x006B, 0x006C, 0x006D, 0x006E, 0x006F,
    0x0070, 0x0071, 0x0072, 0x0073, 0x0074, 0x0075, 0x0076, 0x0077, 0x0078, 0x0079, 0x007A, 0x007B, 0x007C, 0x007D, 0x007E, 0x2302,
    0x00C7, 0x00FC, 0x00E9, 0x00E2, 0x00E4, 0x00E0, 0x00E5, 0x00E7, 0x00EA, 0x00EB, 0x00E8, 0x00EF, 0x00EE, 0x00EC, 0x00C4, 0x00C5,
    0x00C9, 0x00E6, 0x00C6, 0x00F4, 0x00F6, 0x00F2, 0x00FB, 0x00F9, 0x00FF, 0x00D6, 0x00DC, 0x00A2, 0x00A3, 0x00A5, 0x20A7, 0x0192,
    0x00E1, 0x00ED, 0x00F3, 0x00FA, 0x00F1, 0x00D1, 0x00AA, 0x00BA, 0x00BF, 0x2310, 0x00AC, 0x00BD, 0x00BC, 0x00A1, 0x00AB, 0x00BB,
    0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556, 0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510,
    0x2514, 0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F, 0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256C, 0x2567,
    0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B, 0x256A, 0x2518, 0x250C, 0x2588, 0x2584, 0x258C, 0x2590, 0x2580,
    0x03B1, 0x00DF, 0x0393, 0x03C0, 0x03A3, 0x03C3, 0x00B5, 0x03C4, 0x03A6, 0x0398, 0x03A9, 0x03B4, 0x221E, 0x03C6, 0x03B5, 0x2229,
    0x2261, 0x00B1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00F7, 0x2248, 0x00B0, 0x2219, 0x00B7, 0x221A, 0x207F, 0x00B2, 0x25A0, 0x00A0,
};

static void put_utf8(FILE *f, unsigned u)
{
    if (u < 0x80) {
        fputc((int)u, f);
    } else if (u < 0x800) {
        fputc((int)(0xC0 | (u >> 6)), f);
        fputc((int)(0x80 | (u & 0x3F)), f);
    } else {
        fputc((int)(0xE0 | (u >> 12)), f);
        fputc((int)(0x80 | ((u >> 6) & 0x3F)), f);
        fputc((int)(0x80 | (u & 0x3F)), f);
    }
}

/* Print the text screen as UTF-8, trailing blanks trimmed. */
static void dump_screen(const pc_t *pc, FILE *f)
{
    int cols = pc_cga_columns(pc), x, y;
    uint16_t start = pc_cga_start(pc);

    if (!cols) {
        fprintf(f, "(CGA is in a graphics mode)\n");
        return;
    }
    for (y = 0; y < 25; y++) {
        int last = -1;
        for (x = 0; x < cols; x++) {
            uint8_t ch = pc->vram[((start + y * cols + x) * 2) & 0x3FFF];
            if (ch != 0 && ch != 0x20 && ch != 0xFF)
                last = x;
        }
        for (x = 0; x <= last; x++)
            put_utf8(f, cp437[pc->vram[((start + y * cols + x) * 2) & 0x3FFF]]);
        fputc('\n', f);
    }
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
                c->Char.UnicodeChar = (WCHAR)cp437[pc->vram[off]];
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
            "usage: pcemu --bios ROM [--fda IMG] [--fdb IMG] [--cpu 8088|186] [--ram KB]\n"
            "             [--write] [--headless SECS] [--keys TEXT] [--keys-at SECS]\n"
            "             [--turbo] [--post] [--trace]\n");
    exit(2);
}

int main(int argc, char **argv)
{
    static pc_t pc;
    static host_t host;
    static uint8_t ram[640 * 1024];
    const char *bios_path = NULL, *keys = NULL;
    double headless = -1, keys_at = 0;
    int i, model = I8086_MODEL_8088, turbo = 0, write_back = 0, rc = 0;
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
        else if (!strcmp(a, "--headless") && v) { headless = atof(v); i++; }
        else if (!strcmp(a, "--keys") && v) { keys = v; i++; }
        else if (!strcmp(a, "--keys-at") && v) { keys_at = atof(v); i++; }
        else if (!strcmp(a, "--turbo")) turbo = 1;
        else if (!strcmp(a, "--write")) write_back = 1;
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
    if (!bios_path || ram_kb < 64 || ram_kb > 640)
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
    if (host.trace)
        hc.trace = trace;
    pc_init(&pc, &hc, ram, ram_kb * 1024u & ~0xFFFu, bios, bios_size, model);
    for (i = 0; i < PC_FLOPPIES; i++) {
        image_t *im = &host.fd[i];
        if (!im->path)
            continue;
        im->data = load_file(im->path, &im->size);
        if (!im->data || pc_insert_floppy(&pc, i, im->size, 0)) {
            fprintf(stderr, "%s: cannot load, or not a floppy image size\n", im->path);
            return 2;
        }
    }
    init_ascii_scan();

#ifdef _WIN32
    if (headless < 0) {
        run_interactive(&pc, turbo, &keys, keys_at);
    } else
#endif
    {
        uint64_t end = (uint64_t)(headless < 0 ? 10.0 : headless) * PC_CPU_HZ;
        (void)turbo;
        while (pc.cycles < end && !pc.error) {
            if ((double)pc.cycles / PC_CPU_HZ >= keys_at)
                type_keys(&pc, &keys);
            pc_run(&pc, PC_CPU_HZ / 100);
        }
        dump_screen(&pc, stdout);
        printf("-- %.2f s emulated, CS:IP %04X:%04X\n", (double)pc.cycles / PC_CPU_HZ,
               pc.cpu.s[SEG_CS], pc.cpu.ip);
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
