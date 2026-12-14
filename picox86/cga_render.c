/*
 * cga_render.c - draws the CGA of machine/ as 640x480 DVI scanlines.
 * See cga_render.h.
 *
 * Every scanline is 80 cells of 8 pixels. tmds_encode_font_2bpp (from the
 * PicoDVI colour terminal) encodes one lane of such a line from a row of
 * character codes, a glyph table for the line and a 2-colour palette per
 * cell (fg | bg << 2, 2 bits each, per lane). Text maps onto it directly.
 * 40-column text and 640x200 graphics pass their pixels as the "characters"
 * with an identity glyph table. 320x200 has 4 colours per 8 pixels, so it is
 * written as TMDS words directly: a doubled pixel is one word holding the
 * same level twice, and each such word is DC balanced on its own.
 *
 * Code that runs per frame or per scanline avoids switch (a libgcc helper on
 * the RP2040), division and library calls, so that core 1 never touches
 * flash. Its tables are placed in RAM explicitly.
 */
#include "cga_render.h"

#ifdef PICOX86_FIRMWARE
#include "pico.h"
#define RAM_FUNC(f) __not_in_flash_func(f)
#define RAM_DATA    __not_in_flash("cga_render") /* else GCC may make it const */
#else
#define RAM_FUNC(f) f
#define RAM_DATA
#endif

enum { K_BLANK, K_TEXT, K_GFX320, K_GFX640, K_EGA };

/* CGA colour -> RGB222: red in bits 5:4, green 3:2, blue 1:0 (lanes 2, 1, 0) */
static uint8_t RAM_DATA rgb222[16] = {
    0x00, 0x02, 0x08, 0x0A, 0x20, 0x22, 0x24, 0x2A,   /* black .. light grey (6: brown) */
    0x15, 0x17, 0x1D, 0x1F, 0x35, 0x37, 0x3D, 0x3F,   /* dark grey .. white */
};

/* 320x200 palettes: colours 1-3. 0: green/red/brown, 1: cyan/magenta/grey,
 * 2: cyan/red/grey (mode 5, the "black and white" bit set). */
static uint8_t RAM_DATA palettes[3][3] = {{2, 4, 6}, {3, 5, 7}, {3, 4, 7}};

/* One cell's colours for all three lanes: lane n in bits 4n+3..4n. */
static unsigned RAM_FUNC(cell_colours)(unsigned fg, unsigned bg)
{
    unsigned f = rgb222[fg & 15], b = rgb222[bg & 15], v = 0, lane;
    for (lane = 0; lane < 3; lane++)
        v |= (((f >> (2 * lane)) & 3) | (((b >> (2 * lane)) & 3) << 2)) << (4 * lane);
    return v;
}

/* EGA colour rgbRGB (primary 2/3, secondary 1/3) -> level 0-3 of a lane. */
static unsigned RAM_FUNC(ega_level)(unsigned c, unsigned lane)
{
    return (((c >> lane) & 1) << 1) | ((c >> (lane + 3)) & 1);
}

static void RAM_FUNC(fill_cells)(uint32_t row[3][10], unsigned v)
{
    unsigned lane, i;
    for (lane = 0; lane < 3; lane++) {
        uint32_t w = ((v >> (4 * lane)) & 15) * 0x11111111u;
        for (i = 0; i < 10; i++)
            row[lane][i] = w;
    }
}

void cga_render_init(cga_render_t *r, const uint8_t *font, const uint32_t level[4])
{
    unsigned c, l, b;

    for (c = 0; c < 256; c++) {
        unsigned rv = 0;
        for (l = 0; l < 16; l++)
            r->font[l][c] = font[c * 16 + l];
        for (b = 0; b < 8; b++)
            rv |= ((c >> b) & 1u) << (7 - b);
        r->ident[c] = (uint8_t)c;
        r->rev[c] = (uint8_t)rv;
    }
    for (c = 0; c < 16; c++) {
        unsigned w = 0;
        for (b = 0; b < 4; b++)
            if (c & (1u << b))
                w |= 3u << (2 * b);
        r->wide[c] = (uint8_t)w;
    }
    for (c = 0; c < 80; c++)
        r->zero[c] = 0;
    for (c = 0; c < 4; c++)
        r->level[c] = level[c];
    for (c = 0; c < 256; c++) {            /* pixel j of a plane byte is bit 7-j */
        uint32_t n = 0;
        for (b = 0; b < 8; b++)
            if (c & (0x80u >> b))
                n |= 1u << (4 * b);
        r->spread[c] = n;
    }
    r->vram = 0;
    r->planes = 0;
    r->frame = 0;
    r->kind = K_BLANK;
    r->cursor_on = 0;
    fill_cells(r->border, 0);
}

static void RAM_FUNC(frame_gfx320)(cga_render_t *r, unsigned mode, unsigned color)
{
    unsigned pal = (mode & 4) ? 2 : (color & 0x20) ? 1 : 0;
    unsigned bright = (color & 0x10) ? 8 : 0, lane, n;
    unsigned c4[4];

    c4[0] = color & 15;                    /* pixel value 0: the background */
    c4[1] = palettes[pal][0] | bright;
    c4[2] = palettes[pal][1] | bright;
    c4[3] = palettes[pal][2] | bright;
    for (lane = 0; lane < 3; lane++)
        for (n = 0; n < 16; n++) {         /* n = two pixels, left one in bits 3:2 */
            r->gfx[lane][n][0] = r->level[(rgb222[c4[n >> 2]] >> (2 * lane)) & 3];
            r->gfx[lane][n][1] = r->level[(rgb222[c4[n & 3]] >> (2 * lane)) & 3];
        }
}

static void RAM_FUNC(frame_text)(cga_render_t *r, const pc_cga_t *g, const uint8_t *vram)
{
    unsigned cols = (g->mode & 1) ? 80 : 40;
    unsigned blink = g->mode & 0x20, off_phase = (r->frame >> 4) & 1;
    unsigned a, row, col, off = r->start;

    r->cols = (uint8_t)cols;
    for (a = 0; a < 256; a++) {
        unsigned fg = a & 15, bg = a >> 4;
        if (blink) {                       /* bit 7 blinks instead of brightening */
            bg &= 7;
            if ((a & 0x80) && off_phase)
                fg = bg;
        }
        r->attr[a] = (uint16_t)cell_colours(fg, bg);
    }

    for (row = 0; row < 25; row++) {
        uint8_t *ch = r->chars[row];
        uint32_t (*cells)[10] = r->colour[row];
        uint32_t w0 = 0, w1 = 0, w2 = 0;
        for (col = 0; col < cols; col++, off++) {
            unsigned o = (off << 1) & 0x3FFF, v = r->attr[vram[o + 1]], sh;
            ch[col] = vram[o];
            if (cols == 80) {              /* 8 cells of 4 bits per word */
                sh = (col & 7) * 4;
                w0 |= (v & 15) << sh;
                w1 |= ((v >> 4) & 15) << sh;
                w2 |= ((v >> 8) & 15) << sh;
                if ((col & 7) == 7) {
                    cells[0][col >> 3] = w0;
                    cells[1][col >> 3] = w1;
                    cells[2][col >> 3] = w2;
                    w0 = w1 = w2 = 0;
                }
            } else {                       /* each character is two cells */
                sh = (col & 3) * 8;
                w0 |= (v & 15) * 0x11u << sh;
                w1 |= ((v >> 4) & 15) * 0x11u << sh;
                w2 |= ((v >> 8) & 15) * 0x11u << sh;
                if ((col & 3) == 3) {
                    cells[0][col >> 2] = w0;
                    cells[1][col >> 2] = w1;
                    cells[2][col >> 2] = w2;
                    w0 = w1 = w2 = 0;
                }
            }
        }
    }

    /* The cursor: CRTC registers 10/11 give its first and last line of an
     * 8-line character (wrapping round if first > last); the 16-line font
     * doubles them. It blinks every 8 frames, like the 6845's. */
    if ((g->reg[10] & 0x60) != 0x20 && ((r->frame >> 3) & 1)) {
        unsigned cur = ((unsigned)(g->reg[14] << 8) | g->reg[15]) & 0x3FFF;
        unsigned rel = (cur - r->start) & 0x3FFF, crow = 0;
        unsigned s = g->reg[10] & 0x1F, e = g->reg[11] & 0x1F, mask = 0, l;
        while (rel >= cols && crow < 25) {
            rel -= cols;
            crow++;
        }
        for (l = 0; l < 8; l++)
            if (s <= e ? (l >= s && l <= e) : (l >= s || l <= e))
                mask |= 3u << (2 * l);
        if (crow < 25 && mask) {
            r->cursor_on = 1;
            r->cursor_row = (uint8_t)crow;
            r->cursor_col = (uint8_t)rel;
            r->cursor_mask = (uint16_t)mask;
        }
    }
}

/* EGA graphics: this frame's palette (through the plane enable mask), the
 * overscan border, and where the picture starts. */
static void RAM_FUNC(frame_ega)(cga_render_t *r, const pc_t *pc)
{
    const pc_ega_t *e = &pc->ega;
    unsigned c, lane, border = 0, enable = e->ac[0x12] & 15;

    r->planes = e->planes;
    r->ega_mask = e->mask;
    r->ega_start = (uint16_t)(((unsigned)pc->cga.reg[12] << 8) | pc->cga.reg[13]);
    r->ega_stride = (uint16_t)(pc->cga.reg[0x13] * 2u);
    r->ega_pel = e->ac[0x13] & 7;
    /* 640 pixels only when set up as mode 0Eh (8-dot clock, not halved):
     * software written for the Gertie board sets mode 0Dh without SEQ 1 */
    r->ega_wide = (e->seq[1] & 0x09) == 0x01;
    for (c = 0; c < 16; c++) {
        unsigned col = e->ac[c & enable] & 0x3F;
        for (lane = 0; lane < 3; lane++) {
            uint32_t w = r->level[ega_level(col, lane)];
            r->ega_word[lane][c] = w;
            r->ega_lo[lane][c] = w & 0x3FFu;
            r->ega_hi[lane][c] = w & (0x3FFu << 10);
        }
    }
    for (lane = 0; lane < 3; lane++) {
        unsigned l = ega_level(e->ac[0x11] & 0x3F, lane);
        border |= (l | l << 2) << (4 * lane);
    }
    fill_cells(r->border, border);
}

/* One EGA line: the four planes' bytes to colour indices, then TMDS words. */
static void RAM_FUNC(line_ega)(cga_render_t *r, unsigned ys, uint32_t *tmds)
{
    uint32_t *o0 = tmds, *o1 = tmds + CGA_WORDS, *o2 = tmds + 2 * CGA_WORDS;
    const uint32_t *planes = r->planes;
    unsigned base = r->ega_start + ys * r->ega_stride, mask = r->ega_mask;
    unsigned bytes = r->ega_wide ? 81 : 41, c, x;
    uint8_t *px = r->px;

    for (c = 0; c < bytes; c++) {
        uint32_t w = planes[(base + c) & mask];
        uint32_t n = r->spread[w & 0xFF] | r->spread[(w >> 8) & 0xFF] << 1 |
                     r->spread[(w >> 16) & 0xFF] << 2 | r->spread[w >> 24] << 3;
        px[0] = n & 15;         px[1] = (n >> 4) & 15;
        px[2] = (n >> 8) & 15;  px[3] = (n >> 12) & 15;
        px[4] = (n >> 16) & 15; px[5] = (n >> 20) & 15;
        px[6] = (n >> 24) & 15; px[7] = n >> 28;
        px += 8;
    }
    px = r->px + r->ega_pel;
    if (!r->ega_wide) {
        for (x = 0; x < 320; x++) {        /* each pixel doubled: one word */
            unsigned i = px[x];
            o0[x] = r->ega_word[0][i];
            o1[x] = r->ega_word[1][i];
            o2[x] = r->ega_word[2][i];
        }
    } else {
        for (x = 0; x < 320; x++) {        /* two pixels to a word */
            unsigned a = px[2 * x], b = px[2 * x + 1];
            o0[x] = r->ega_lo[0][a] | r->ega_hi[0][b];
            o1[x] = r->ega_lo[1][a] | r->ega_hi[1][b];
            o2[x] = r->ega_lo[2][a] | r->ega_hi[2][b];
        }
    }
}

void RAM_FUNC(cga_render_frame)(cga_render_t *r, const pc_t *pc)
{
    const pc_cga_t *g = &pc->cga;
    unsigned mode = g->mode, color = g->color;

    r->frame++;
    r->vram = pc->vram;
    r->start = (uint16_t)((((unsigned)g->reg[12] << 8) | g->reg[13]) & 0x3FFF);
    r->cursor_on = 0;
    if (pc->ega.planes && (pc->ega.gc[6] & 1) && (pc->ega.gc[6] & 0x0C) == 0x04) {
        r->kind = K_EGA;                   /* EGA graphics at A0000 (pc_ega_graphics) */
        frame_ega(r, pc);
    } else if (!(mode & 8)) {              /* video disabled */
        r->kind = K_BLANK;
        fill_cells(r->border, 0);
    } else if ((mode & 2) && (mode & 0x10)) {
        r->kind = K_GFX640;                /* colour register = foreground */
        fill_cells(r->mono, cell_colours(color & 15, 0));
        fill_cells(r->border, 0);
    } else if (mode & 2) {
        r->kind = K_GFX320;
        frame_gfx320(r, mode, color);
        fill_cells(r->border, cell_colours(color & 15, color & 15));
    } else {
        r->kind = K_TEXT;
        frame_text(r, g, pc->vram);
        fill_cells(r->border, cell_colours(color & 15, color & 15));
    }
}

/* 320x200: four TMDS words per byte (4 pixels, each doubled) and lane. */
static void RAM_FUNC(line_gfx320)(const cga_render_t *r, const uint8_t *src_bank,
                                  unsigned base, uint32_t *tmds)
{
    uint32_t *o0 = tmds, *o1 = tmds + CGA_WORDS, *o2 = tmds + 2 * CGA_WORDS;
    unsigned c;
    for (c = 0; c < 80; c++) {
        unsigned b = src_bank[(base + c) & 0x1FFF], hi = b >> 4, lo = b & 15;
        o0[0] = r->gfx[0][hi][0]; o0[1] = r->gfx[0][hi][1];
        o0[2] = r->gfx[0][lo][0]; o0[3] = r->gfx[0][lo][1];
        o1[0] = r->gfx[1][hi][0]; o1[1] = r->gfx[1][hi][1];
        o1[2] = r->gfx[1][lo][0]; o1[3] = r->gfx[1][lo][1];
        o2[0] = r->gfx[2][hi][0]; o2[1] = r->gfx[2][hi][1];
        o2[2] = r->gfx[2][lo][0]; o2[3] = r->gfx[2][lo][1];
        o0 += 4;
        o1 += 4;
        o2 += 4;
    }
}

void RAM_FUNC(cga_render_line)(cga_render_t *r, unsigned y, uint32_t *tmds)
{
    const uint8_t *chars = r->zero, *font = r->ident;
    const uint32_t *colour = &r->border[0][0];
    unsigned lane;

    if (y >= CGA_TOP && y < CGA_TOP + 400 && r->kind != K_BLANK) {
        unsigned v = y - CGA_TOP;
        if (r->kind == K_TEXT) {
            unsigned row = v >> 4, l = v & 15, c;
            int cur = r->cursor_on && row == r->cursor_row && ((r->cursor_mask >> l) & 1);
            colour = &r->colour[row][0][0];
            if (r->cols == 80) {
                chars = r->chars[row];
                font = r->font[l];
                if (cur) {                 /* the cursor is a full block in the fg colour */
                    for (c = 0; c < 80; c++)
                        r->line[c] = chars[c];
                    r->line[r->cursor_col] = 0xDB;
                    chars = r->line;
                }
            } else {                       /* glyph pixels doubled into two cells */
                const uint8_t *glyphs = r->font[l], *src = r->chars[row];
                for (c = 0; c < 40; c++) {
                    unsigned px = glyphs[src[c]];
                    if (cur && c == r->cursor_col)
                        px = 0xFF;
                    r->line[2 * c] = r->wide[px & 15];
                    r->line[2 * c + 1] = r->wide[px >> 4];
                }
                chars = r->line;
            }
        } else {
            /* graphics: line ys of 200; even lines at 0000, odd at 2000 */
            unsigned ys = v >> 1, c;
            if (r->kind == K_EGA) {
                line_ega(r, ys, tmds);
                return;
            }
            unsigned base = ((unsigned)r->start << 1) + (ys >> 1) * 80;
            const uint8_t *bank = r->vram + ((ys & 1) << 13);
            if (r->kind == K_GFX320) {
                line_gfx320(r, bank, base, tmds);
                return;
            }
            for (c = 0; c < 80; c++)       /* 640x200: bit 7 is the left pixel */
                r->line[c] = r->rev[bank[(base + c) & 0x1FFF]];
            chars = r->line;
            colour = &r->mono[0][0];
        }
    }
    for (lane = 0; lane < 3; lane++)
        tmds_encode_font_2bpp(chars, colour + lane * 10, tmds + lane * CGA_WORDS, 640, font);
}
