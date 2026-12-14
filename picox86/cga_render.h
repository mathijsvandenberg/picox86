/*
 * cga_render.h - draws the CGA of machine/ as 640x480 DVI scanlines.
 *
 * Output: one scanline at a time, as TMDS symbols for the three DVI lanes
 * (blue, green, red), 320 words of two symbols each per lane, the layout
 * libdvi expects with DVI_SYMBOLS_PER_WORD = 2 and no vertical repeat. Each
 * lane has 4 levels (RGB222), which covers the 16 CGA colours exactly.
 *
 * Text modes use the 8x16 VGA font, so 25 rows fill 400 lines; graphics
 * lines are doubled to 400. The 40 lines above and below show the border.
 * Supported: 80x25 and 40x25 text (16 colours, blink, cursor), 320x200 in
 * 4 colours (both palettes, intensity, the mode 5 palette) and 640x200 mono;
 * with an EGA attached, its 320x200 and 640x200 16-colour modes (0Dh, 0Eh):
 * start address, offset (row stride), pel panning, plane enable and the
 * 16-of-64 palette, which RGB222 also covers exactly.
 *
 * On the Pico this runs on core 1 while core 0 may be writing flash, so all
 * of it lives in RAM and it calls nothing in flash (no division, no libc).
 */
#ifndef CGA_RENDER_H
#define CGA_RENDER_H

#include <stdint.h>
#include "pc.h"

#define CGA_LINES  480         /* scanlines per frame */
#define CGA_WORDS  320         /* TMDS words per lane per scanline */
#define CGA_TOP    40          /* first line of the 400-line picture */

typedef struct {
    uint8_t  font[16][256];    /* glyph row l of character c: font[l][c], bit 0 = left */
    uint8_t  ident[256];       /* "font" whose glyphs are the byte itself */
    uint8_t  rev[256];         /* bit reversal, for 640x200 pixels */
    uint8_t  wide[16];         /* 4 pixels doubled to 8, for 40 columns */
    uint8_t  zero[80];
    uint8_t  line[80];         /* scratch: the current scanline's glyph bytes */
    uint8_t  chars[25][80];    /* text: characters of each row */
    uint32_t colour[25][3][10];/* text: per row and lane, 80 cells of fg | bg << 2 */
    uint32_t border[3][10];    /* the border colour in every cell */
    uint32_t mono[3][10];      /* 640x200: foreground on black */
    uint32_t gfx[3][16][2];    /* 320x200: per lane, 2 pixels to 2 TMDS words */
    uint32_t level[4];         /* TMDS word for 2 pixels at level 0-3 */
    uint16_t attr[256];        /* this frame: attribute to 3 lane nibbles */
    const uint8_t *vram;       /* the machine's CGA memory */
    /* EGA */
    uint32_t spread[256];      /* a plane byte's 8 pixels: pixel j (bit 7-j) in nibble j */
    uint32_t ega_word[3][16];  /* 320 wide: per lane, colour index to a doubled pixel */
    uint32_t ega_lo[3][16];    /* 640 wide: per lane, as the word's first symbol */
    uint32_t ega_hi[3][16];    /*           ... and as its second */
    uint8_t  px[81 * 8];       /* scratch: one line's colour indices */
    const uint32_t *planes;
    uint32_t ega_mask;
    uint16_t ega_start, ega_stride;
    uint8_t  ega_pel, ega_wide;
    uint32_t frame;
    uint16_t start;            /* CRTC start address */
    uint16_t cursor_mask;      /* font lines the cursor covers */
    uint8_t  kind, cols;
    uint8_t  cursor_on, cursor_row, cursor_col;
} cga_render_t;

/* font: 256 characters of 16 bytes each, character-major, bit 0 = leftmost
 * pixel (as VGA_ROM_F16.h). level: the TMDS word (two symbols) for two
 * pixels at each of the 4 levels, see cga_render.c. */
void cga_render_init(cga_render_t *r, const uint8_t *font, const uint32_t level[4]);

/* Take this frame's picture from the CGA. Call before scanline 0. */
void cga_render_frame(cga_render_t *r, const pc_t *pc);

/* Encode scanline y (0-479) into tmds: lanes at tmds, +320, +640. */
void cga_render_line(cga_render_t *r, unsigned y, uint32_t *tmds);

/* The encoder: tmds_encode_font_2bpp.S on the Pico, a C model on a PC. */
void tmds_encode_font_2bpp(const uint8_t *charbuf, const uint32_t *colourbuf,
                           uint32_t *tmdsbuf, unsigned n_pix, const uint8_t *font_line);

#endif
