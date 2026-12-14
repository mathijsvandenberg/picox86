/*
 * term.c - a serial terminal as the PC's keyboard, and the text screen as
 * UTF-8. See term.h.
 */
#include <string.h>
#include "term.h"

/* XT scancodes */
enum {
    SC_ESC = 0x01, SC_BKSP = 0x0E, SC_TAB = 0x0F, SC_ENTER = 0x1C, SC_CTRL = 0x1D,
    SC_LSHIFT = 0x2A, SC_ALT = 0x38, SC_F1 = 0x3B, SC_HOME = 0x47, SC_UP = 0x48,
    SC_PGUP = 0x49, SC_LEFT = 0x4B, SC_RIGHT = 0x4D, SC_END = 0x4F, SC_DOWN = 0x50,
    SC_PGDN = 0x51, SC_INS = 0x52, SC_DEL = 0x53, SC_F11 = 0x57, SC_F12 = 0x58
};

enum { ST_IDLE, ST_ESC, ST_CSI, ST_SS3, ST_LINUX_F };

void pc_type(pc_t *pc, uint8_t scancode, unsigned mods)
{
    if (mods & PC_CTRL)
        pc_key(pc, SC_CTRL);
    if (mods & PC_ALT)
        pc_key(pc, SC_ALT);
    if (mods & PC_SHIFT)
        pc_key(pc, SC_LSHIFT);
    pc_key(pc, scancode);
    pc_key(pc, (uint8_t)(scancode | 0x80));
    if (mods & PC_SHIFT)
        pc_key(pc, SC_LSHIFT | 0x80);
    if (mods & PC_ALT)
        pc_key(pc, SC_ALT | 0x80);
    if (mods & PC_CTRL)
        pc_key(pc, SC_CTRL | 0x80);
}

/* US layout, by keyboard row: unshifted, shifted, scancode of the first key */
static const struct { const char *lo, *hi; uint8_t first; } rows[] = {
    {"1234567890-=", "!@#$%^&*()_+", 0x02},
    {"qwertyuiop[]", "QWERTYUIOP{}", 0x10},
    {"asdfghjkl;'`", "ASDFGHJKL:\"~", 0x1E},
    {"\\zxcvbnm,./", "|ZXCVBNM<>?", 0x2B},
};

unsigned pc_ascii_key(unsigned ch)
{
    unsigned r;
    switch (ch) {
    case ' ':  return 0x39;
    case '\r':
    case '\n': return SC_ENTER;
    case '\t': return SC_TAB;
    case '\b':
    case 0x7F: return SC_BKSP;
    case 0x1B: return SC_ESC;
    case 0x00: return 0x03 | PC_CTRL << 8;  /* Ctrl+@ */
    case 0x1C: return 0x2B | PC_CTRL << 8;  /* Ctrl+\ */
    case 0x1D: return 0x1B | PC_CTRL << 8;  /* Ctrl+] */
    case 0x1E: return 0x07 | PC_CTRL << 8;  /* Ctrl+^ */
    case 0x1F: return 0x0C | PC_CTRL << 8;  /* Ctrl+_ */
    default: break;
    }
    if (ch >= 0x01 && ch <= 0x1A)          /* Ctrl+A .. Ctrl+Z */
        return pc_ascii_key(ch + 'a' - 1) | PC_CTRL << 8;
    if (ch < 0x20 || ch > 0x7E)
        return 0;
    for (r = 0; r < sizeof rows / sizeof rows[0]; r++) {
        const char *p = strchr(rows[r].lo, (int)ch);
        if (p)
            return (unsigned)(rows[r].first + (p - rows[r].lo));
        p = strchr(rows[r].hi, (int)ch);
        if (p)
            return (unsigned)(rows[r].first + (p - rows[r].hi)) | PC_SHIFT << 8;
    }
    return 0;
}

static void type_ascii(pc_t *pc, unsigned ch, unsigned mods)
{
    unsigned k = pc_ascii_key(ch);
    if (k)
        pc_type(pc, (uint8_t)k, (k >> 8) | mods);
}

/* xterm modifier parameter: 1 + (Shift 1 | Alt 2 | Ctrl 4) */
static unsigned csi_mods(const pc_term_t *t)
{
    unsigned m = t->nparam >= 2 && t->param[1] > 1 ? t->param[1] - 1u : 0;
    return (m & 1 ? PC_SHIFT : 0) | (m & 2 ? PC_ALT : 0) | (m & 4 ? PC_CTRL : 0);
}

/* Final byte of ESC [ ... or ESC O ...: the key, or 0. */
static uint8_t final_key(const pc_term_t *t, uint8_t ch)
{
    switch (ch) {
    case 'A': return SC_UP;
    case 'B': return SC_DOWN;
    case 'C': return SC_RIGHT;
    case 'D': return SC_LEFT;
    case 'H': return SC_HOME;
    case 'F': return SC_END;
    case 'P': return SC_F1;
    case 'Q': return SC_F1 + 1;
    case 'R': return SC_F1 + 2;
    case 'S': return SC_F1 + 3;
    case '~':
        switch (t->param[0]) {
        case 1: case 7: return SC_HOME;
        case 2: return SC_INS;
        case 3: return SC_DEL;
        case 4: case 8: return SC_END;
        case 5: return SC_PGUP;
        case 6: return SC_PGDN;
        case 11: case 12: case 13: case 14: case 15:
            return (uint8_t)(SC_F1 + t->param[0] - 11);     /* F1-F5 */
        case 17: case 18: case 19: case 20: case 21:
            return (uint8_t)(SC_F1 + 5 + t->param[0] - 17); /* F6-F10 */
        case 23: return SC_F11;
        case 24: return SC_F12;
        default: return 0;
        }
    default:
        return 0;
    }
}

void pc_term_input(pc_t *pc, pc_term_t *t, uint8_t ch)
{
    int cr = ch == '\r';

    switch (t->state) {
    case ST_ESC:
        if (ch == '[') {
            t->state = ST_CSI;
            t->nparam = 0;
            t->param[0] = t->param[1] = 0;
            return;
        }
        if (ch == 'O') {
            t->state = ST_SS3;
            return;
        }
        if (ch == 0x1B) {                /* Esc Esc: the first was the key */
            pc_type(pc, SC_ESC, 0);
            return;
        }
        t->state = ST_IDLE;
        type_ascii(pc, ch, PC_ALT);      /* Esc + key = Alt+key */
        break;
    case ST_CSI:
        if (ch >= '0' && ch <= '9') {
            if (t->nparam == 0)
                t->nparam = 1;
            if (t->param[t->nparam - 1] < 1000)
                t->param[t->nparam - 1] = (uint16_t)(t->param[t->nparam - 1] * 10 + (ch - '0'));
            return;
        }
        if (ch == ';') {
            if (t->nparam == 0)
                t->nparam = 1;
            if (t->nparam < 2)
                t->nparam++;
            return;
        }
        if (ch == '[' && t->nparam == 0) {   /* Linux console F1-F5: ESC [ [ A-E */
            t->state = ST_LINUX_F;
            return;
        }
        t->state = ST_IDLE;
        if (ch == 'Z') {                     /* back tab */
            pc_type(pc, SC_TAB, PC_SHIFT);
        } else {
            uint8_t k = final_key(t, ch);
            if (k)
                pc_type(pc, k, csi_mods(t));
        }
        break;
    case ST_SS3: {
        uint8_t k = final_key(t, ch);
        t->state = ST_IDLE;
        t->nparam = 0;
        if (ch == 'M')
            k = SC_ENTER;                    /* keypad Enter */
        if (k && ch != '~')
            pc_type(pc, k, 0);
        break;
    }
    case ST_LINUX_F:
        t->state = ST_IDLE;
        if (ch >= 'A' && ch <= 'E')
            pc_type(pc, (uint8_t)(SC_F1 + (ch - 'A')), 0);
        break;
    default:
        if (ch == 0x1B) {
            t->state = ST_ESC;
        } else if (!(ch == '\n' && t->last_cr)) {
            type_ascii(pc, ch, 0);
        }
        break;
    }
    t->last_cr = (uint8_t)cr;
}

void pc_term_idle(pc_t *pc, pc_term_t *t)
{
    if (t->state == ST_ESC)
        pc_type(pc, SC_ESC, 0);
    t->state = ST_IDLE;
}

const uint16_t pc_cp437[256] = {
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

static char *put_utf8(char *p, unsigned u)
{
    if (u < 0x80) {
        *p++ = (char)u;
    } else if (u < 0x800) {
        *p++ = (char)(0xC0 | (u >> 6));
        *p++ = (char)(0x80 | (u & 0x3F));
    } else {
        *p++ = (char)(0xE0 | (u >> 12));
        *p++ = (char)(0x80 | ((u >> 6) & 0x3F));
        *p++ = (char)(0x80 | (u & 0x3F));
    }
    return p;
}

void pc_term_dump(const pc_t *pc, void (*out)(void *ctx, const char *s), void *ctx,
                  const char *eol)
{
    char line[80 * 3 + 8];
    int cols = pc_cga_columns(pc), x, y;
    uint16_t start = pc_cga_start(pc);

    if (!cols) {
        char *p = line;
        strcpy(p, "(CGA is in a graphics mode)");
        strncat(line, eol, 4);
        out(ctx, line);
        return;
    }
    for (y = 0; y < 25; y++) {
        char *p = line;
        int last = -1;
        for (x = 0; x < cols; x++) {
            uint8_t ch = pc->vram[((start + y * cols + x) * 2) & 0x3FFF];
            if (ch != 0 && ch != 0x20 && ch != 0xFF)
                last = x;
        }
        for (x = 0; x <= last; x++)
            p = put_utf8(p, pc_cp437[pc->vram[((start + y * cols + x) * 2) & 0x3FFF]]);
        *p = 0;
        strncat(line, eol, 4);
        out(ctx, line);
    }
}
