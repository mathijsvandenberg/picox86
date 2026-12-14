/*
 * pit.c - Intel 8253 programmable interval timer.
 *
 * The counters are not ticked one by one: pit_sync() advances them by the
 * number of PIT ticks since the last sync, arithmetically. The machine syncs
 * before every PIT access and at pit_next_event(), the next rising edge of
 * counter 0 (IRQ 0), so timer interrupts arrive on the exact tick.
 *
 * Counter 0: IRQ 0 (BIOS clock).  Counter 1: DRAM refresh (DMA channel 0).
 * Counter 2: speaker and cassette, gated by port 61h bit 0.
 */
#include "devices.h"

#define NEVER UINT64_MAX

/* The value a read of the counter returns. Mode 3 counts down by 2. */
static I8086_HOT uint16_t readback(const pc_pit_ch_t *c)
{
    if (c->armed && c->mode == 3) {
        uint32_t half = (c->reload + 1) / 2;
        uint32_t p = c->count;
        return (uint16_t)(p < half ? c->reload - 2 * p : c->reload - 2 * (p - half));
    }
    return (uint16_t)c->count;
}

/* Advance one counter by t ticks; returns the number of rising output edges. */
static I8086_HOT uint32_t advance(pc_pit_ch_t *c, uint64_t t)
{
    uint64_t n = c->reload, e = 0;

    if (!c->armed || t == 0)
        return 0;
    switch (c->mode) {
    case 2: /* rate generator: N..1, out low while the count is 1 */
        if (!c->gate)
            return 0;
        if (t >= c->count) {
            e = 1 + (t - c->count) / n;
            c->count = (uint32_t)(n - (t - c->count) % n);
        } else {
            c->count -= (uint32_t)t;
        }
        c->out = c->count != 1;
        break;
    case 3: /* square wave: high for ceil(N/2) ticks, low for floor(N/2) */
        if (!c->gate)
            return 0;
        t += c->count;
        e = t / n;
        c->count = (uint32_t)(t % n);
        c->out = c->count < (n + 1) / 2;
        break;
    default: /* 0, 4: count down once (software start); 1, 5: same after a gate trigger */
        if ((c->mode == 0 || c->mode == 4) && !c->gate)
            return 0;
        if (!c->fired) {
            if (t < c->count) {
                c->count -= (uint32_t)t;
                return 0;
            }
            t -= c->count;
            c->count = 0x10000;
            c->fired = 1;
            c->out = 1;
            e = 1;
        }
        /* after terminal count the counter keeps wrapping */
        c->count = (uint32_t)((c->count - 1 - t % 0x10000 + 0x10000) % 0x10000) + 1;
        break;
    }
    return (uint32_t)e;
}

static I8086_HOT uint64_t ticks_to_edge(const pc_pit_ch_t *c)
{
    if (!c->armed || !c->gate)
        return NEVER;
    switch (c->mode) {
    case 2:  return c->count;
    case 3:  return c->reload - c->count;
    default: return c->fired ? NEVER : c->count;
    }
}

I8086_HOT void pit_sync(pc_t *pc)
{
    uint64_t ticks = (pc->cycles - pc->pit.synced) / PC_CLKS_PER_TICK;
    uint32_t e;

    if (!ticks)
        return;
    pc->pit.synced += ticks * PC_CLKS_PER_TICK;
    if (advance(&pc->pit.ch[0], ticks))
        pic_request(pc, 0);
    e = advance(&pc->pit.ch[1], ticks);
    if (e)
        dma_refresh(pc, e);
    advance(&pc->pit.ch[2], ticks);
}

I8086_HOT uint64_t pit_next_event(const pc_t *pc)
{
    uint64_t t = ticks_to_edge(&pc->pit.ch[0]);
    return t == NEVER ? NEVER : pc->pit.synced + t * PC_CLKS_PER_TICK;
}

static I8086_HOT void load(pc_t *pc, pc_pit_ch_t *c, uint32_t n)
{
    c->reload = n ? n : 0x10000;
    switch (c->mode) {
    case 2:
        if (!c->armed || c->count > c->reload)
            c->count = c->reload; /* a running counter picks N up at its next reload */
        c->out = 1;
        break;
    case 3:
        if (!c->armed || c->count >= c->reload)
            c->count = 0;
        break;
    case 1: case 5: /* wait for a gate trigger */
        c->count = c->reload;
        return;
    default: /* 0, 4 */
        c->count = c->reload;
        c->fired = 0;
        c->out = c->mode == 4;
        break;
    }
    c->armed = 1;
    if (c == &pc->pit.ch[2])
        pc_speaker_update(pc);
}

I8086_HOT uint8_t pit_read(pc_t *pc, uint16_t port)
{
    pc_pit_ch_t *c;
    uint16_t v;
    uint8_t b;

    if ((port & 3) == 3)
        return 0xFF;
    pit_sync(pc);
    c = &pc->pit.ch[port & 3];
    v = c->latched ? c->latch : readback(c);
    switch (c->rw) {
    case 1:  b = (uint8_t)v; c->latched = 0; break;
    case 2:  b = (uint8_t)(v >> 8); c->latched = 0; break;
    default:
        b = c->rd_hi ? (uint8_t)(v >> 8) : (uint8_t)v;
        if (c->rd_hi)
            c->latched = 0;
        c->rd_hi ^= 1;
        break;
    }
    return b;
}

I8086_HOT void pit_write(pc_t *pc, uint16_t port, uint8_t v)
{
    pc_pit_ch_t *c;

    pit_sync(pc);
    if ((port & 3) == 3) { /* control word */
        if ((v >> 6) == 3)
            return; /* 8254 read-back command: not on an 8253 */
        c = &pc->pit.ch[v >> 6];
        if (((v >> 4) & 3) == 0) { /* counter latch */
            if (!c->latched) {
                c->latch = readback(c);
                c->latched = 1;
            }
            return;
        }
        c->rw = (v >> 4) & 3;
        c->mode = (v >> 1) & 7;
        if (c->mode > 5)
            c->mode -= 4;
        c->armed = 0;
        c->fired = 0;
        c->latched = 0;
        c->rd_hi = 0;
        c->wr_hi = 0;
        c->out = c->mode != 0;
    } else {
        c = &pc->pit.ch[port & 3];
        switch (c->rw) {
        case 1: load(pc, c, v); break;
        case 2: load(pc, c, (uint32_t)v << 8); break;
        default:
            if (!c->wr_hi) {
                c->wr_lsb = v;
                c->wr_hi = 1;
                if (c->mode == 0)
                    c->armed = 0; /* mode 0 stops counting until the MSB arrives */
            } else {
                c->wr_hi = 0;
                load(pc, c, c->wr_lsb | (uint32_t)v << 8);
            }
            break;
        }
    }
    pc_schedule(pc);
}

I8086_HOT void pit_gate(pc_t *pc, int ch, int level)
{
    pc_pit_ch_t *c = &pc->pit.ch[ch];

    pit_sync(pc);
    if (level && !c->gate && c->reload) { /* rising edge */
        switch (c->mode) {
        case 1: c->count = c->reload; c->fired = 0; c->out = 0; c->armed = 1; break;
        case 5: c->count = c->reload; c->fired = 0; c->out = 1; c->armed = 1; break;
        case 2: c->count = c->reload; break;
        case 3: c->count = 0; break;
        default: break;
        }
    }
    if (!level && (c->mode == 2 || c->mode == 3))
        c->out = 1;
    c->gate = (uint8_t)level;
    pc_schedule(pc);
}

void pit_reset(pc_t *pc)
{
    int i;
    for (i = 0; i < 3; i++) {
        pc_pit_ch_t *c = &pc->pit.ch[i];
        c->reload = 0x10000;
        c->count = 0;
        c->mode = 0;
        c->rw = 3;
        c->armed = c->fired = c->latched = c->rd_hi = c->wr_hi = 0;
        c->out = 0;
        c->gate = i < 2; /* counter 2's gate is port 61h bit 0 */
    }
    pc->pit.synced = pc->cycles;
}
