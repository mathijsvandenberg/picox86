/*
 * paging.c - the PC's RAM in a backing store, through a cache of 4 KB
 * frames of host memory (pc_use_paging). On the Pico the store is the
 * board's PSRAM: the PC gets 640 KB while the Pico keeps its own RAM for
 * the screen, the EGA planes and the BIOS.
 *
 * A resident page is mapped straight into the CPU's page table, so the
 * instruction loop runs at full speed on it; only a page that is not mapped
 * reaches the slow path, and comes here. Replacement is the clock algorithm:
 * the hand clears a page's reference bit and unmaps it (it stays resident),
 * and a page still unreferenced when the hand comes round again is evicted.
 * An access to a resident but unmapped page is a soft fault: map it again,
 * mark it referenced. A page is mapped read-only until its first write, so
 * only pages that were written go back to the store.
 */
#include <string.h>
#include "devices.h"

#define FRAME 4096u

static I8086_HOT unsigned victim(pc_t *pc)
{
    pc_paging_t *g = &pc->paging;

    for (;;) {
        unsigned f = g->hand, page;
        if (++g->hand >= g->nframes)
            g->hand = 0;
        page = g->page_of[f];
        if (!page--)
            return f;                   /* free */
        if (g->ref[f]) {                /* second chance */
            g->ref[f] = 0;
            pc->bus.rd[page] = pc->bus.wr[page] = NULL;
            continue;
        }
        if (g->dirty[f]) {
            if (pc->host.ram_write)
                pc->host.ram_write(pc->host.ctx, page * FRAME, g->frames + f * FRAME, FRAME);
            g->stored[page] = 1;
            g->dirty[f] = 0;
            g->writebacks++;
        }
        pc->bus.rd[page] = pc->bus.wr[page] = NULL;
        g->frame_of[page] = 0;
        g->page_of[f] = 0;
        return f;
    }
}

/* Map page p (which must be below pc->ram_size) and return its frame. */
I8086_HOT uint8_t *paging_map(pc_t *pc, unsigned p, int write)
{
    pc_paging_t *g = &pc->paging;
    unsigned f = g->frame_of[p];
    uint8_t *mem;

    if (f) {                            /* resident: a soft fault */
        f--;
        g->soft++;
    } else {
        f = victim(pc);
        mem = g->frames + f * FRAME;
        if (g->stored[p] && pc->host.ram_read)
            pc->host.ram_read(pc->host.ctx, p * FRAME, mem, FRAME);
        else
            memset(mem, 0, FRAME);      /* never written back: nothing to fetch */
        g->frame_of[p] = (uint8_t)(f + 1);
        g->page_of[f] = (uint8_t)(p + 1);
        g->dirty[f] = 0;
        g->faults++;
    }
    mem = g->frames + f * FRAME;
    g->ref[f] = 1;
    if (write)
        g->dirty[f] = 1;
    pc->bus.rd[p] = mem;
    pc->bus.wr[p] = g->dirty[f] ? mem : NULL;   /* first write faults: marks it dirty */
    return mem;
}

void pc_use_paging(pc_t *pc, uint8_t *frames, unsigned nframes)
{
    pc_paging_t *g = &pc->paging;
    unsigned p;

    memset(g, 0, sizeof *g);
    if (nframes > PC_MAX_FRAMES)
        nframes = PC_MAX_FRAMES;
    g->frames = frames;
    g->nframes = (uint16_t)nframes;
    for (p = 0; p < (pc->ram_size >> 12); p++)
        pc->bus.rd[p] = pc->bus.wr[p] = NULL;
}
