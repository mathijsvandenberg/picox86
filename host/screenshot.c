/*
 * screenshot.c - the Pico's DVI picture, computed on a PC. See screenshot.h.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "screenshot.h"

#ifdef _MSC_VER
#define __attribute__(x)          /* VGA_ROM_F16.h places the font with GCC syntax */
#endif
#include "VGA_ROM_F16.h"

/* The model's "TMDS symbol" is just the level (0-3) of a pixel: a word holds
 * two of them, first pixel in bits 9:0, like the real symbols. */
#define WORD2(l) ((uint32_t)(l) | (uint32_t)(l) << 10)

void tmds_encode_font_2bpp(const uint8_t *charbuf, const uint32_t *colourbuf,
                           uint32_t *tmdsbuf, unsigned n_pix, const uint8_t *font_line)
{
    unsigned i, x;
    for (i = 0; i < n_pix / 8; i++) {
        unsigned bits = font_line[charbuf[i]];
        unsigned cell = (colourbuf[i / 8] >> ((i % 8) * 4)) & 15;
        unsigned fg = cell & 3, bg = cell >> 2;
        for (x = 0; x < 8; x += 2) {
            unsigned a = (bits >> x) & 1 ? fg : bg, b = (bits >> (x + 1)) & 1 ? fg : bg;
            *tmdsbuf++ = (uint32_t)a | (uint32_t)b << 10;
        }
    }
}

const uint8_t *shot_font(void)
{
    return (const uint8_t *)VGA_ROM_F16;
}

void shot_init(cga_render_t *r)
{
    static const uint32_t levels[4] = {WORD2(0), WORD2(1), WORD2(2), WORD2(3)};
    cga_render_init(r, shot_font(), levels);
}

void shot_frame(cga_render_t *r, const pc_t *pc, uint8_t *rgb)
{
    static uint32_t tmds[3 * CGA_WORDS];
    unsigned y, i, lane;

    cga_render_frame(r, pc);
    for (y = 0; y < CGA_LINES; y++) {
        cga_render_line(r, y, tmds);
        for (i = 0; i < SHOT_W; i++) {
            uint8_t *px = rgb + (y * SHOT_W + i) * 3;
            for (lane = 0; lane < 3; lane++) {  /* lanes: blue, green, red */
                uint32_t w = tmds[lane * CGA_WORDS + i / 2];
                unsigned level = (w >> ((i & 1) * 10)) & 0x3FF;
                px[2 - lane] = (uint8_t)(level > 3 ? 0x80 : level * 0x55);
            }
        }
    }
}

/* ---- a minimal PNG writer (uncompressed deflate) ---------------------------- */

static uint32_t crc_table[256];

static uint32_t crc32_update(uint32_t c, const uint8_t *p, size_t n)
{
    if (!crc_table[1]) {
        uint32_t k, b;
        for (k = 0; k < 256; k++) {
            uint32_t v = k;
            for (b = 0; b < 8; b++)
                v = v & 1 ? 0xEDB88320u ^ (v >> 1) : v >> 1;
            crc_table[k] = v;
        }
    }
    while (n--)
        c = crc_table[(c ^ *p++) & 0xFF] ^ (c >> 8);
    return c;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}

static void chunk(FILE *f, const char *type, const uint8_t *data, uint32_t n)
{
    uint8_t hdr[8], crc[4];
    uint32_t c;
    put32(hdr, n);
    memcpy(hdr + 4, type, 4);
    c = crc32_update(0xFFFFFFFFu, hdr + 4, 4);
    c = crc32_update(c, data, n);
    put32(crc, ~c);
    fwrite(hdr, 1, 8, f);
    fwrite(data, 1, n, f);
    fwrite(crc, 1, 4, f);
}

int shot_write_png(const char *path, const uint8_t *rgb, int w, int h)
{
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    size_t row = (size_t)w * 3 + 1, raw_n = row * (size_t)h;
    size_t blocks = (raw_n + 65534) / 65535, z_n = 2 + raw_n + blocks * 5 + 4, i, pos = 0;
    uint8_t *raw = malloc(raw_n), *z = malloc(z_n), ihdr[13];
    uint32_t a = 1, b = 0;
    FILE *f;
    int y;

    if (!raw || !z) {
        free(raw);
        free(z);
        return -1;
    }
    for (y = 0; y < h; y++) {
        raw[row * (size_t)y] = 0;  /* filter: none */
        memcpy(raw + row * (size_t)y + 1, rgb + (size_t)y * (size_t)w * 3, (size_t)w * 3);
    }
    z[pos++] = 0x78;               /* zlib header, stored blocks */
    z[pos++] = 0x01;
    for (i = 0; i < raw_n; i += 65535) {
        size_t n = raw_n - i < 65535 ? raw_n - i : 65535;
        z[pos++] = (uint8_t)(i + n == raw_n);
        z[pos++] = (uint8_t)n;
        z[pos++] = (uint8_t)(n >> 8);
        z[pos++] = (uint8_t)~n;
        z[pos++] = (uint8_t)(~n >> 8);
        memcpy(z + pos, raw + i, n);
        pos += n;
    }
    for (i = 0; i < raw_n; i++) {  /* Adler-32 */
        a = (a + raw[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    put32(z + pos, b << 16 | a);
    pos += 4;

    put32(ihdr, (uint32_t)w);
    put32(ihdr + 4, (uint32_t)h);
    ihdr[8] = 8;                   /* bit depth */
    ihdr[9] = 2;                   /* RGB */
    ihdr[10] = ihdr[11] = ihdr[12] = 0;

    f = fopen(path, "wb");
    if (!f) {
        free(raw);
        free(z);
        return -1;
    }
    fwrite(sig, 1, 8, f);
    chunk(f, "IHDR", ihdr, 13);
    chunk(f, "IDAT", z, (uint32_t)pos);
    chunk(f, "IEND", NULL, 0);
    free(raw);
    free(z);
    return fclose(f) ? -1 : 0;
}
