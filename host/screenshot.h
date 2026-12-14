/*
 * screenshot.h - the Pico's DVI picture, computed on a PC.
 *
 * Runs picox86/cga_render.c (the code core 1 runs on the Pico) with a C
 * model of its TMDS font encoder, and turns the result into RGB pixels.
 */
#ifndef SCREENSHOT_H
#define SCREENSHOT_H

#include <stdint.h>
#include "pc.h"
#include "cga_render.h"

#define SHOT_W 640
#define SHOT_H 480

/* Set up a renderer as the firmware does, with the VGA font. */
void shot_init(cga_render_t *r);

/* Render one frame into rgb (SHOT_W * SHOT_H * 3 bytes, R G B). */
void shot_frame(cga_render_t *r, const pc_t *pc, uint8_t *rgb);

/* Write rgb as a PNG file. Returns 0 on success. */
int shot_write_png(const char *path, const uint8_t *rgb, int w, int h);

/* The font the firmware uses: 256 characters x 16 rows, bit 0 = left. */
const uint8_t *shot_font(void);

#endif
