/*
 * ega_test.c - checks the EGA (machine/ega.c) and its picture
 * (picox86/cga_render.c, the code core 1 runs) on a PC.
 *
 * Drives the registers through the machine's I/O ports and the A0000 window
 * as software does, checks the planes and the bytes read back, then renders
 * frames and compares pixels with what an EGA shows.
 *
 *   ega_test [DIR]   also writes DIR/ega_<what>.png to look at
 */
#include <stdio.h>
#include <string.h>
#include "screenshot.h"

static pc_t pc;
static uint8_t ram[64 * 1024], bios[8192];
static uint32_t planes[65536];
static uint8_t rgb[SHOT_W * SHOT_H * 3];
static cga_render_t r;
static int failures;
static const char *png_dir;

static void check(int ok, const char *what)
{
    if (!ok) {
        printf("FAIL: %s\n", what);
        failures++;
    }
}

static void out(uint16_t port, uint8_t v) { pc.bus.io_wr(pc.bus.ctx, port, v); }
static uint8_t in(uint16_t port) { return pc.bus.io_rd(pc.bus.ctx, port); }
static void seq(uint8_t i, uint8_t v) { out(0x3C4, i); out(0x3C5, v); }
static void gc(uint8_t i, uint8_t v) { out(0x3CE, i); out(0x3CF, v); }
static void crtc(uint8_t i, uint8_t v) { out(0x3D4, i); out(0x3D5, v); }
static void ac(uint8_t i, uint8_t v) { (void)in(0x3DA); out(0x3C0, i); out(0x3C0, v); out(0x3C0, 0x20); }
static void wr(uint32_t a, uint8_t v) { pc.bus.mem_wr_slow(pc.bus.ctx, 0xA0000u + a, v); }
static uint8_t rd(uint32_t a) { return pc.bus.mem_rd_slow(pc.bus.ctx, 0xA0000u + a); }

/* Mode 0Dh as the Gertie BIOS sets it, everything else at its defaults. */
static void mode_0d(void)
{
    unsigned i;
    memset(planes, 0, sizeof planes);
    seq(1, 0x0B);
    seq(2, 0x0F);
    for (i = 0; i < 6; i++)
        gc((uint8_t)i, 0);
    gc(7, 0x0F);
    gc(8, 0xFF);
    gc(6, 0x05);
    crtc(0x0C, 0);
    crtc(0x0D, 0);
    crtc(0x13, 0x14);
    ac(0x11, 0);
    ac(0x13, 0);
}

static uint32_t pixel(int x, int y)
{
    const uint8_t *p = rgb + (y * SHOT_W + x) * 3;
    return (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
}

/* The default palette's colours (rgbRGB, primary 2/3 + secondary 1/3). */
static uint32_t ega_rgb(unsigned c)
{
    static const uint32_t pal[16] = {
        0x000000, 0x0000AA, 0x00AA00, 0x00AAAA, 0xAA0000, 0xAA00AA, 0xAA5500, 0xAAAAAA,
        0x555555, 0x5555FF, 0x55FF55, 0x55FFFF, 0xFF5555, 0xFF55FF, 0xFFFF55, 0xFFFFFF,
    };
    return pal[c & 15];
}

static void expect_px(const char *what, int x, int y, uint32_t want)
{
    uint32_t got = pixel(x, y);
    if (got != want) {
        if (failures < 30)
            printf("FAIL %s: pixel (%d,%d) is %06X, expected %06X\n", what, x, y, got, want);
        failures++;
    }
}

static void render(const char *png)
{
    shot_frame(&r, &pc, rgb);
    if (png_dir && png) {
        char path[512];
        snprintf(path, sizeof path, "%s/ega_%s.png", png_dir, png);
        if (shot_write_png(path, rgb, SHOT_W, SHOT_H))
            printf("cannot write %s\n", path);
    }
}

/* EGA pixel (x, y) of a 320x200 mode on the 640x480 screen: doubled. */
static void expect_320(const char *what, int x, int y, unsigned colour)
{
    expect_px(what, 2 * x, CGA_TOP + 2 * y, ega_rgb(colour));
    expect_px(what, 2 * x + 1, CGA_TOP + 2 * y + 1, ega_rgb(colour));
}

/* Colour c at pixel x of row y (stride bytes per row) with write mode 2. */
static void put(unsigned stride, int x, int y, unsigned c)
{
    gc(5, 2);
    gc(8, (uint8_t)(0x80 >> (x & 7)));
    (void)rd((uint32_t)(y * stride + x / 8));       /* load the latches */
    wr((uint32_t)(y * stride + x / 8), (uint8_t)c);
    gc(8, 0xFF);
    gc(5, 0);
}

static void test_write_modes(void)
{
    mode_0d();

    wr(0, 0xA5);                                    /* mode 0: all planes */
    check(planes[0] == 0xA5A5A5A5u, "write mode 0 reaches all four planes");

    seq(2, 0x05);                                   /* map mask: planes 0 and 2 */
    wr(1, 0x3C);
    check(planes[1] == 0x003C003Cu, "the map mask selects planes");
    seq(2, 0x0F);

    gc(1, 0x03);                                    /* set/reset on planes 0, 1 */
    gc(0, 0x01);                                    /* ... plane 0 set, plane 1 clear */
    wr(2, 0x0F);
    check(planes[2] == 0x0F0F00FFu, "set/reset replaces the data on enabled planes");
    gc(1, 0);

    planes[3] = 0xFFFF0000u;                        /* rotate, then XOR with the latches */
    (void)rd(3);
    gc(3, 0x18 | 4);                                /* XOR, rotate right 4 */
    wr(3, 0x12);                                    /* rotated: 0x21 */
    check(planes[3] == 0xDEDE2121u, "rotate and the XOR function use the latches");
    gc(3, 0);

    planes[4] = 0x11223344u;                        /* bit mask: the rest from the latches */
    (void)rd(4);
    gc(8, 0x0F);
    wr(4, 0xFF);
    check(planes[4] == 0x1F2F3F4Fu, "masked bits come from the latches");
    gc(8, 0xFF);

    planes[5] = 0xCAFEBABEu;                        /* mode 1: a latch copy */
    (void)rd(5);
    gc(5, 1);
    wr(6, 0x00);
    gc(5, 0);
    check(planes[6] == 0xCAFEBABEu, "write mode 1 copies all four latches");

    planes[7] = 0;                                  /* mode 2: a colour per pixel */
    (void)rd(7);
    gc(5, 2);
    gc(8, 0xF0);
    wr(7, 0x06);                                    /* brown: planes 1 and 2 */
    gc(8, 0xFF);
    gc(5, 0);
    check(planes[7] == 0x00F0F000u, "write mode 2 sets the planes of a colour under the mask");
}

static void test_read_modes(void)
{
    mode_0d();
    planes[10] = 0x44332211u;
    gc(4, 2);
    check(rd(10) == 0x33, "read mode 0 returns the selected plane");
    gc(4, 0);

    planes[11] = 0x00FF0F00u;                       /* pixels: 0xF0 colour 4, 0x0F colour 6 */
    gc(5, 0x08);                                    /* read mode 1 */
    gc(2, 0x06);                                    /* compare: colour 6 */
    gc(7, 0x0F);
    check(rd(11) == 0x0F, "read mode 1 finds the pixels of a colour");
    gc(7, 0x04);                                    /* only plane 2 matters: 4 and 6 match */
    check(rd(11) == 0xFF, "colour don't care ignores planes");
    gc(5, 0);
    gc(7, 0x0F);
}

static void test_attribute_port(void)
{
    mode_0d();
    (void)in(0x3DA);
    out(0x3C0, 0x05);                               /* index */
    out(0x3C0, 0x2A);                               /* data */
    check(pc.ega.ac[5] == 0x2A, "3C0 takes an index, then data");
    out(0x3C0, 0x06);                               /* index again (flip-flop) */
    (void)in(0x3DA);                                /* reset: index next */
    out(0x3C0, 0x07);
    out(0x3C0, 0x15);
    check(pc.ega.ac[7] == 0x15 && pc.ega.ac[6] == 0x14, "reading 3DA resets the flip-flop");
    ac(5, 0x05);
    ac(7, 0x07);
}

static void test_picture(void)
{
    int c;

    mode_0d();
    for (c = 0; c < 16; c++)                        /* 16 bars of 8 pixels on row 10 */
        for (int x = 0; x < 8; x++)
            put(40, c * 8 + x, 10, (unsigned)c);
    put(40, 319, 199, 14);
    render("bars");
    for (c = 0; c < 16; c++)
        expect_320("colour bars", c * 8 + 3, 10, (unsigned)c);
    expect_320("last pixel", 319, 199, 14);
    expect_320("background", 200, 50, 0);
    expect_px("border", 10, 10, 0);

    ac(0x11, 0x3F);                                 /* overscan: white */
    ac(6, 0x3F);                                    /* palette 6: white instead of brown */
    render("palette");
    expect_px("overscan border", 10, 10, 0xFFFFFF);
    expect_320("reprogrammed palette", 6 * 8 + 3, 10, 15);
    ac(6, 0x14);
    ac(0x11, 0);

    ac(0x12, 0x07);                                 /* plane 3 not displayed */
    render(NULL);
    expect_320("colour plane enable", 9 * 8 + 3, 10, 1);
    ac(0x12, 0x0F);

    ac(0x13, 3);                                    /* pel panning: 3 pixels left */
    render(NULL);
    expect_320("pel panning", 5 * 8 + 3 - 3, 10, 5);
    ac(0x13, 0);

    crtc(0x0D, 40);                                 /* start address one row on */
    render(NULL);
    expect_320("start address", 4 * 8 + 3, 9, 4);
    crtc(0x0D, 0);

    crtc(0x13, 0x28);                               /* 80-byte rows: row 10 shows at 5 */
    render(NULL);
    expect_320("offset register", 2 * 8 + 3, 5, 2);
    crtc(0x13, 0x14);

    seq(1, 0x01);                                   /* mode 0Eh: 640 pixels, not doubled */
    render("640");
    expect_px("640 wide", 2 * 8 + 3, CGA_TOP + 2 * 10, ega_rgb(2));
    expect_px("640 wide, next bar", 3 * 8, CGA_TOP + 2 * 10, ega_rgb(3));
    expect_px("640 wide, last bar", 15 * 8 + 7, CGA_TOP + 2 * 10, ega_rgb(15));
    seq(1, 0x0B);

    gc(6, 0x0E);                                    /* back to text: the CGA again */
    render(NULL);
    check(r.kind != 4, "text mode leaves the EGA picture");
}

int main(int argc, char **argv)
{
    png_dir = argc > 1 ? argv[1] : NULL;
    memset(bios, 0xF4, sizeof bios);
    pc_init(&pc, NULL, ram, sizeof ram, bios, sizeof bios, I8086_MODEL_8088);
    pc_attach_ega(&pc, planes, 65536);
    shot_init(&r);

    check(!pc_ega_graphics(&pc), "no EGA window until mode 0Dh maps it");
    test_write_modes();
    test_read_modes();
    test_attribute_port();
    test_picture();
    if (!failures)
        printf("all EGA checks ok\n");
    return failures != 0;
}
