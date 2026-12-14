/*
 * ega.c - an EGA's registers and bit planes beside the CGA, as on the
 * Gertie board: enough for mode 0Dh (320x200 in 16 of 64 colours) and 0Eh
 * (640x200). The CGA keeps drawing text at B8000.
 *
 * The planes are host memory given to pc_attach_ega(): one 32-bit word per
 * offset with plane n in byte n, so the four latches are one word and every
 * write mode is a few word operations. The CPU reaches them through the
 * A0000-AFFFF window while the Graphics Controller's Miscellaneous register
 * maps it there (graphics, memory map 01), the same test the Gertie board's
 * ega_regs makes. The picture is drawn by picox86/cga_render.c.
 *
 *   3C0      Attribute Controller: index/data on one port, the flip-flop
 *            reset by reading 3DA; palette 0-15, mode, overscan, plane
 *            enable, pel panning
 *   3C4/3C5  Sequencer: clocking mode (bit 3: 320 pixels), map mask
 *   3CE/3CF  Graphics Controller: set/reset, compare, rotate and function,
 *            read map, mode (write modes 0-2, read modes 0-1), bit mask
 *   3D4/3D5  CRTC (pc.c, shared with the CGA): start address, offset
 *
 * Not modelled: EGA text modes, odd/even and chain-4, 350-line modes, the
 * light pen. Registers read back as written, as on a VGA (an EGA's are
 * write-only, so software does not read them).
 */
#include <string.h>
#include "devices.h"

/* Bit n of the index -> byte n all ones: a 4-bit plane mask as a word mask. */
static const uint32_t expand[16] = {
    0x00000000, 0x000000FF, 0x0000FF00, 0x0000FFFF,
    0x00FF0000, 0x00FF00FF, 0x00FFFF00, 0x00FFFFFF,
    0xFF000000, 0xFF0000FF, 0xFF00FF00, 0xFF00FFFF,
    0xFFFF0000, 0xFFFF00FF, 0xFFFFFF00, 0xFFFFFFFF,
};

/* The palette the EGA BIOS loads (and the Gertie BIOS's ega_pal_def). */
static const uint8_t default_palette[16] = {
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x14, 0x07,
    0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F,
};

void ega_reset(pc_t *pc)
{
    pc_ega_t *e = &pc->ega;
    uint32_t *planes = e->planes, mask = e->mask;

    memset(e, 0, sizeof *e);
    e->planes = planes;
    e->mask = mask;
    e->seq[2] = 0x0F;                   /* all planes writable */
    e->gc[8] = 0xFF;                    /* no bits protected */
    e->gc[7] = 0x0F;
    memcpy(e->ac, default_palette, sizeof default_palette);
    e->ac[0x12] = 0x0F;                 /* all planes displayed */
}

void pc_attach_ega(pc_t *pc, uint32_t *planes, uint32_t bytes_per_plane)
{
    pc->ega.planes = planes;
    pc->ega.mask = bytes_per_plane - 1u;
    ega_reset(pc);
}

I8086_HOT int pc_ega_graphics(const pc_t *pc)
{
    const pc_ega_t *e = &pc->ega;
    return e->planes && (e->gc[6] & 1) && (e->gc[6] & 0x0C) == 0x04;
}

I8086_HOT uint8_t ega_mem_read(pc_t *pc, uint32_t off)
{
    pc_ega_t *e = &pc->ega;
    uint32_t l = e->latch = e->planes[off & e->mask];

    if (e->gc[5] & 0x08) {              /* read mode 1: colour compare */
        uint32_t m = ~(l ^ expand[e->gc[2] & 15]) | ~expand[e->gc[7] & 15];
        return (uint8_t)(m & (m >> 8) & (m >> 16) & (m >> 24));
    }
    return (uint8_t)(l >> (8 * (e->gc[4] & 3)));   /* read mode 0: one plane */
}

I8086_HOT void ega_mem_write(pc_t *pc, uint32_t off, uint8_t v)
{
    pc_ega_t *e = &pc->ega;
    uint32_t latch = e->latch, data, keep, *p = &e->planes[off & e->mask];
    unsigned mode = e->gc[5] & 3, func = (e->gc[3] >> 3) & 3;

    if (mode == 1) {                    /* the latches, all four planes at once */
        data = latch;
    } else {
        if (mode == 2) {                /* the byte's low 4 bits are a colour */
            data = expand[v & 15];
        } else {                        /* 0 (and 3, VGA only): rotate, set/reset */
            unsigned rot = e->gc[3] & 7;
            uint32_t esr = expand[e->gc[1] & 15];
            v = (uint8_t)((v >> rot) | (v << ((8 - rot) & 7)));
            data = ((uint32_t)v * 0x01010101u & ~esr) | (expand[e->gc[0] & 15] & esr);
        }
        if (func == 1)
            data &= latch;
        else if (func == 2)
            data |= latch;
        else if (func == 3)
            data ^= latch;
        keep = (uint32_t)(uint8_t)~e->gc[8] * 0x01010101u;   /* bit mask: from the latch */
        data = (data & ~keep) | (latch & keep);
    }
    keep = ~expand[e->seq[2] & 15];                       /* map mask */
    *p = (*p & keep) | (data & ~keep);
}

I8086_HOT uint8_t ega_io_read(pc_t *pc, uint16_t port)
{
    pc_ega_t *e = &pc->ega;
    switch (port) {
    case 0x3C0: return e->ac_index;
    case 0x3C1: return (e->ac_index & 0x1F) < sizeof e->ac ? e->ac[e->ac_index & 0x1F] : 0xFF;
    case 0x3C2: return 0x10;            /* input status 0: switch sense high */
    case 0x3C4: return e->seq_index;
    case 0x3C5: return e->seq_index < sizeof e->seq ? e->seq[e->seq_index] : 0xFF;
    case 0x3CE: return e->gc_index;
    case 0x3CF: return e->gc_index < sizeof e->gc ? e->gc[e->gc_index] : 0xFF;
    default:    return 0xFF;
    }
}

I8086_HOT void ega_io_write(pc_t *pc, uint16_t port, uint8_t v)
{
    pc_ega_t *e = &pc->ega;
    switch (port) {
    case 0x3C0:                         /* index and data alternate */
        if (!e->ac_flip) {
            e->ac_index = v & 0x3F;     /* bit 5: palette address source */
        } else if ((e->ac_index & 0x1F) < sizeof e->ac) {
            e->ac[e->ac_index & 0x1F] = v;
        }
        e->ac_flip ^= 1;
        break;
    case 0x3C2: e->misc = v; break;
    case 0x3C4: e->seq_index = v & 7; break;
    case 0x3C5:
        if (e->seq_index < sizeof e->seq)
            e->seq[e->seq_index] = v;
        break;
    case 0x3CE: e->gc_index = v & 15; break;
    case 0x3CF:
        if (e->gc_index < sizeof e->gc)
            e->gc[e->gc_index] = v;
        break;
    default: break;
    }
}
