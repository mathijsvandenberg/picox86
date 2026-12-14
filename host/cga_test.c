/*
 * cga_test.c - checks picox86/cga_render.c (the Pico's screen) on a PC.
 *
 * Sets CGA registers and video memory directly, renders frames through the
 * same code core 1 runs, and compares pixels with what a CGA shows.
 *
 *   cga_test [DIR]   also writes DIR/cga_<mode>.png to look at
 */
#include <stdio.h>
#include <string.h>
#include "screenshot.h"

static pc_t pc;
static uint8_t ram[64 * 1024], bios[8192];
static uint8_t rgb[SHOT_W * SHOT_H * 3];
static cga_render_t r;
static int failures;
static const char *png_dir;

/* CGA colour as 8-bit RGB (levels 0, 55, AA, FF) */
static uint32_t cga_rgb(unsigned c)
{
    static const uint32_t pal[16] = {
        0x000000, 0x0000AA, 0x00AA00, 0x00AAAA, 0xAA0000, 0xAA00AA, 0xAA5500, 0xAAAAAA,
        0x555555, 0x5555FF, 0x55FF55, 0x55FFFF, 0xFF5555, 0xFF55FF, 0xFFFF55, 0xFFFFFF,
    };
    return pal[c & 15];
}

static uint32_t pixel(int x, int y)
{
    const uint8_t *p = rgb + (y * SHOT_W + x) * 3;
    return (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
}

static void expect(const char *what, int x, int y, uint32_t want)
{
    uint32_t got = pixel(x, y);
    if (got != want) {
        if (failures < 20)
            printf("FAIL %s: pixel (%d,%d) is %06X, expected %06X\n", what, x, y, got, want);
        failures++;
    }
}

static void setup(uint8_t mode, uint8_t color)
{
    memset(pc.vram, 0, sizeof pc.vram);
    memset(&pc.cga, 0, sizeof pc.cga);
    pc.cga.mode = mode;
    pc.cga.color = color;
    pc.cga.reg[10] = 0x20;                 /* cursor off unless a test sets it */
}

/* Render until frame (counted from 1) has the wanted cursor and blink phases. */
static void render(int cursor_on, int blink_off, const char *png)
{
    do
        shot_frame(&r, &pc, rgb);
    while ((int)((r.frame >> 3) & 1) != cursor_on || (int)((r.frame >> 4) & 1) != blink_off);
    if (png_dir && png) {
        char path[512];
        snprintf(path, sizeof path, "%s/cga_%s.png", png_dir, png);
        if (shot_write_png(path, rgb, SHOT_W, SHOT_H))
            printf("cannot write %s\n", path);
    }
}

/* Character ch with fg/bg drawn at text cell (col,row), cell width cw. */
static void expect_char(const char *what, int col, int row, int cw, uint8_t ch,
                        unsigned fg, unsigned bg)
{
    const uint8_t *font = shot_font();
    int l, x;
    for (l = 0; l < 16; l++)
        for (x = 0; x < 8; x++) {
            int on = (font[ch * 16 + l] >> x) & 1, s;
            for (s = 0; s < cw / 8; s++)
                expect(what, col * cw + x * (cw / 8) + s, CGA_TOP + row * 16 + l,
                       cga_rgb(on ? fg : bg));
        }
}

static void put(int cols, int col, int row, uint8_t ch, uint8_t attr)
{
    unsigned off = (unsigned)(row * cols + col) * 2;
    pc.vram[off] = ch;
    pc.vram[off + 1] = attr;
}

static void test_text80(void)
{
    setup(0x29, 0x01);                     /* 80x25, video on, blink; blue border */
    put(80, 0, 0, 'A', 0x1E);              /* yellow on blue */
    put(80, 79, 24, 0xC9, 0x4F);           /* white on red, a box corner */
    put(80, 5, 3, 'B', 0x8A);              /* blinking light green on black */
    put(80, 6, 3, 'C', 0x70);              /* black on grey */
    pc.cga.reg[10] = 6;                    /* underline cursor at row 2 col 1 */
    pc.cga.reg[11] = 7;
    pc.cga.reg[15] = 2 * 80 + 1;
    render(1, 0, "text80");
    expect_char("80x25 A", 0, 0, 8, 'A', 14, 1);
    expect_char("80x25 corner", 79, 24, 8, 0xC9, 15, 4);
    expect_char("80x25 blink on", 5, 3, 8, 'B', 10, 0);
    expect_char("80x25 C", 6, 3, 8, 'C', 0, 7);
    expect("border top", 0, 0, cga_rgb(1));
    expect("border bottom", 639, 479, cga_rgb(1));
    expect("cursor line 12", 8 + 3, CGA_TOP + 2 * 16 + 12, cga_rgb(0)); /* attr 00: invisible */
    put(80, 1, 2, ' ', 0x07);
    render(1, 0, NULL);
    expect("cursor line 11 off", 8 + 3, CGA_TOP + 2 * 16 + 11, cga_rgb(0));
    expect("cursor line 12 on", 8 + 3, CGA_TOP + 2 * 16 + 12, cga_rgb(7));
    expect("cursor line 15 on", 15, CGA_TOP + 2 * 16 + 15, cga_rgb(7));
    render(0, 0, NULL);
    expect("cursor blinks off", 8 + 3, CGA_TOP + 2 * 16 + 12, cga_rgb(0));
    render(1, 1, NULL);
    expect_char("80x25 blink off", 5, 3, 8, 'B', 0, 0);
    pc.cga.mode = 0x09;                    /* blink disabled: bit 7 = bright background */
    render(1, 1, NULL);
    expect_char("80x25 bright bg", 5, 3, 8, 'B', 10, 8);
}

static void test_text40(void)
{
    setup(0x28, 0x00);                     /* 40x25 */
    put(40, 0, 0, 'W', 0x2F);              /* white on green */
    put(40, 39, 24, 'z', 0x0E);
    pc.cga.reg[12] = 0;                    /* start address 40: page starts one row in */
    pc.cga.reg[13] = 40;
    put(40, 3, 1, 'Q', 0x0C);              /* = row 0, col 3 on screen */
    render(0, 0, "text40");
    expect_char("40x25 Q via start address", 3, 0, 16, 'Q', 12, 0);
    pc.cga.reg[13] = 0;
    render(0, 0, NULL);
    expect_char("40x25 W", 0, 0, 16, 'W', 15, 2);
    expect_char("40x25 z", 39, 24, 16, 'z', 14, 0);
}

static void test_gfx320(void)
{
    setup(0x0A, 0x20 | 0x01);              /* 320x200, palette 1, blue background */
    pc.vram[0] = 0x1B;                     /* pixels 0 1 2 3 */
    pc.vram[0x2000 + 79] = 0xC0;           /* line 1, last byte: pixel 3 then 0s */
    render(0, 0, "gfx320");
    expect("320 px0 bg", 0, CGA_TOP, cga_rgb(1));
    expect("320 px0 bg dbl", 1, CGA_TOP + 1, cga_rgb(1));
    expect("320 px1 cyan", 2, CGA_TOP, cga_rgb(3));
    expect("320 px1 cyan dbl", 3, CGA_TOP, cga_rgb(3));
    expect("320 px2 magenta", 4, CGA_TOP, cga_rgb(5));
    expect("320 px3 grey", 7, CGA_TOP, cga_rgb(7));
    expect("320 line 1 px 316", 632, CGA_TOP + 2, cga_rgb(7));
    expect("320 line 1 px 317", 634, CGA_TOP + 3, cga_rgb(1));
    expect("320 border", 5, 5, cga_rgb(1));
    pc.cga.color = 0x10;                   /* palette 0, bright */
    render(0, 0, NULL);
    expect("320 bright green", 2, CGA_TOP, cga_rgb(10));
    expect("320 bright red", 4, CGA_TOP, cga_rgb(12));
    expect("320 yellow", 6, CGA_TOP, cga_rgb(14));
    pc.cga.mode = 0x0E;                    /* mode 5 palette */
    render(0, 0, NULL);
    expect("320 mode 5 cyan", 2, CGA_TOP, cga_rgb(11));
    expect("320 mode 5 red", 4, CGA_TOP, cga_rgb(12));
    expect("320 mode 5 white", 6, CGA_TOP, cga_rgb(15));
}

static void test_gfx640(void)
{
    setup(0x1A, 0x0E);                     /* 640x200, yellow on black */
    pc.vram[0] = 0x81;                     /* pixels 0 and 7 */
    pc.vram[0x2000 + 80] = 0x01;           /* line 3, pixel 7 */
    render(0, 0, "gfx640");
    expect("640 px0", 0, CGA_TOP, cga_rgb(14));
    expect("640 px1", 1, CGA_TOP, cga_rgb(0));
    expect("640 px7", 7, CGA_TOP + 1, cga_rgb(14));
    expect("640 line 3 px7", 7, CGA_TOP + 6, cga_rgb(14));
    expect("640 line 3 px6", 6, CGA_TOP + 7, cga_rgb(0));
    expect("640 border", 0, 0, cga_rgb(0));
}

static void test_blank(void)
{
    setup(0x21, 0x04);                     /* video disabled */
    put(80, 0, 0, 0xDB, 0x0F);
    render(0, 0, NULL);
    expect("disabled", 3, CGA_TOP + 3, cga_rgb(0));
    expect("disabled border", 3, 3, cga_rgb(0));
}

int main(int argc, char **argv)
{
    png_dir = argc > 1 ? argv[1] : NULL;
    pc_init(&pc, NULL, ram, sizeof ram, bios, sizeof bios, I8086_MODEL_8088);
    shot_init(&r);
    test_text80();
    test_text40();
    test_gfx320();
    test_gfx640();
    test_blank();
    if (failures) {
        printf("cga_test: %d pixel(s) wrong\n", failures);
        return 1;
    }
    printf("cga_test: all modes ok\n");
    return 0;
}
