/*
 * fdc.c - NEC uPD765 floppy disk controller, as on the IBM PC/XT adapter:
 * DOR at 3F2h, main status at 3F4h, data at 3F5h, IRQ 6, DMA channel 2.
 *
 * The BIOS drives it exactly as it would drive real hardware, so its own
 * INT 13h floppy code, its POST seek test and DOS programs that talk to the
 * controller all work. Disk images are read through pc_host_t.
 *
 * Data moves by DMA, or in non-DMA mode (SPECIFY with ND = 1) through the
 * data register, as the Gertie board's BIOS and boot loader use it: the CPU
 * polls the main status register and reads or writes 3F5 byte by byte.
 * Port 3F6 passes bytes to pc_host_t.link_out (the Gertie board's debug
 * window into its floppy link).
 *
 * Simplifications: no data rates, gaps or timing beyond a short fixed delay
 * per command; the C/H/R of a command address the image directly; sectors are
 * always 512 bytes; no per-byte interrupts in non-DMA mode.
 */
#include <string.h>
#include "devices.h"

#define FDC_DELAY 1500u /* CPU clocks from a command to its interrupt */

enum { BUSY_NONE, BUSY_RESULT, BUSY_SEEK, BUSY_RESET };

/* Command length in bytes (command byte included), by the low 5 bits. */
static const uint8_t cmd_len[32] = {
    [0x02] = 9, [0x03] = 3, [0x04] = 2, [0x05] = 9, [0x06] = 9, [0x07] = 2,
    [0x08] = 1, [0x09] = 9, [0x0A] = 2, [0x0C] = 9, [0x0D] = 6, [0x0F] = 3,
    [0x11] = 9, [0x19] = 9, [0x1D] = 9,
};

static void finish(pc_t *pc, int kind)
{
    pc->fdc.busy = (uint8_t)kind;
    pc->fdc.done_at = pc->cycles + FDC_DELAY;
    pc_schedule(pc);
}

static void result(pc_fdc_t *f, int n)
{
    f->nres = (uint8_t)n;
    f->res_pos = 0;
    f->msr = n ? 0xD0 : 0x80;   /* RQM + DIO + busy while results are pending */
}

/* ---- non-DMA transfers ------------------------------------------------------- */

static void pio_end(pc_t *pc, uint8_t st0, uint8_t st1)
{
    pc_fdc_t *f = &pc->fdc;
    f->xfer = 0;
    f->res[0] = st0;
    f->res[1] = st1;
    f->res[2] = 0;
    f->res[3] = f->xc;
    f->res[4] = f->xh;
    f->res[5] = f->xr;
    f->res[6] = f->xn;
    f->msr = 0x10;                          /* executing */
    finish(pc, BUSY_RESULT);
}

/* Start the sector at xc/xh/xr: read it into sec[], or wait for its bytes. */
static void pio_sector(pc_t *pc)
{
    pc_fdc_t *f = &pc->fdc;
    pc_fdd_t *dr = &f->fdd[f->xd];
    unsigned head = (f->xst0 >> 2) & 1;

    if (f->xc >= dr->cyls || head >= dr->heads || f->xr < 1 || f->xr > dr->spt || f->xn != 2) {
        pio_end(pc, (uint8_t)(f->xst0 | 0x40), 0x04);   /* sector not found */
        return;
    }
    f->xpos = 0;
    if (f->xfer == 2) {
        f->msr = 0xB0;                      /* RQM, execution, busy: CPU -> FDC */
        return;
    }
    if (!pc->host.disk_read ||
        pc->host.disk_read(pc->host.ctx, f->xd,
                           ((uint32_t)f->xc * dr->heads + head) * dr->spt + (f->xr - 1u), f->sec, 1)) {
        pio_end(pc, (uint8_t)(f->xst0 | 0x40), 0x20);   /* data error */
        return;
    }
    f->msr = 0xF0;                          /* RQM, DIO, execution, busy: FDC -> CPU */
}

/* A whole sector went through: on to the next, or end at EOT. Without a
 * terminal count that ends the command abnormally with End of Cylinder, as
 * on a real 765. */
static void pio_next(pc_t *pc)
{
    pc_fdc_t *f = &pc->fdc;

    if (f->xr < f->xeot) {
        f->xr++;
    } else if (f->xmt && !(f->xst0 & 4)) {  /* multi-track: on to head 1 */
        f->xr = 1;
        f->xh = 1;
        f->xst0 |= 4;
    } else {
        f->xr = 1;
        f->xc++;
        pio_end(pc, (uint8_t)(f->xst0 | 0x40), 0x80);
        return;
    }
    pio_sector(pc);
}

static uint8_t pio_read(pc_t *pc)
{
    pc_fdc_t *f = &pc->fdc;
    uint8_t v = f->sec[f->xpos++];
    if (f->xpos >= sizeof f->sec)
        pio_next(pc);
    return v;
}

static void pio_write(pc_t *pc, uint8_t v)
{
    pc_fdc_t *f = &pc->fdc;
    pc_fdd_t *dr = &f->fdd[f->xd];
    unsigned head = (f->xst0 >> 2) & 1;

    f->sec[f->xpos++] = v;
    if (f->xpos < sizeof f->sec)
        return;
    if (!pc->host.disk_write ||
        pc->host.disk_write(pc->host.ctx, f->xd,
                            ((uint32_t)f->xc * dr->heads + head) * dr->spt + (f->xr - 1u), f->sec, 1)) {
        pio_end(pc, (uint8_t)(f->xst0 | 0x40), 0x20);
        return;
    }
    pio_next(pc);
}

/* ---- commands ------------------------------------------------------------------ */

/* READ DATA / WRITE DATA: multi-sector, ends at DMA terminal count (or, in
 * non-DMA mode, at EOT). */
static void read_write(pc_t *pc, int write)
{
    pc_fdc_t *f = &pc->fdc;
    int d = f->cmd[1] & 3, head = (f->cmd[1] >> 2) & 1, mt = (f->cmd[0] & 0x80) != 0;
    unsigned c = f->cmd[2], h = f->cmd[3], r = f->cmd[4], n = f->cmd[5], eot = f->cmd[6];
    uint8_t st0 = (uint8_t)(d | head << 2), st1 = 0, st2 = 0;
    pc_fdd_t *dr = d < PC_FLOPPIES ? &f->fdd[d] : NULL;
    uint8_t buf[512];

    if (!dr || !dr->present) {
        st0 |= 0x48;                        /* abnormal termination, not ready */
    } else if (!dr->media) {
        st0 |= 0x40;
        st1 |= 0x01;                        /* no disk: missing address mark */
    } else if (write && dr->wp) {
        st0 |= 0x40;
        st1 |= 0x02;                        /* not writable */
    } else if (f->nd) {                     /* non-DMA: the CPU moves the bytes */
        f->xfer = (uint8_t)(write ? 2 : 1);
        f->xd = (uint8_t)d;
        f->xmt = (uint8_t)mt;
        f->xc = (uint8_t)c;
        f->xh = (uint8_t)h;
        f->xr = (uint8_t)r;
        f->xn = (uint8_t)n;
        f->xeot = (uint8_t)eot;             /* exactly: the CPU counts the bytes */
        f->xst0 = st0;
        pio_sector(pc);
        return;
    } else {
        /* An XT BIOS's parameter table says 9 sectors per track; let the
         * multi-sector loop run to the real end of track of bigger media. */
        if (eot < dr->spt)
            eot = dr->spt;
        for (;;) {
            uint32_t lba;
            unsigned moved;
            int tc, err;

            if (c >= dr->cyls || (unsigned)head >= dr->heads || r < 1 || r > dr->spt || n != 2) {
                st0 |= 0x40;
                st1 |= 0x04;                /* sector not found */
                break;
            }
            lba = ((uint32_t)c * dr->heads + (uint32_t)head) * dr->spt + (r - 1);
            if (write) {
                memset(buf, 0, sizeof buf);
                moved = dma_transfer(pc, 2, buf, sizeof buf, &tc);
                err = pc->host.disk_write ? pc->host.disk_write(pc->host.ctx, d, lba, buf, 1) : -1;
            } else {
                err = pc->host.disk_read ? pc->host.disk_read(pc->host.ctx, d, lba, buf, 1) : -1;
                if (!err)
                    moved = dma_transfer(pc, 2, buf, sizeof buf, &tc);
                else
                    moved = 0, tc = 0;
            }
            if (err) {
                st0 |= 0x40;
                st1 |= 0x20;                /* data error */
                break;
            }
            if (!moved) {                   /* DMA channel masked: overrun */
                st0 |= 0x40;
                st1 |= 0x10;
                break;
            }
            if (r < eot) {
                r++;
            } else {                        /* end of track */
                r = 1;
                if (mt && head == 0) {
                    head = 1;
                    h = 1;
                } else {
                    c++;
                    if (!tc) {
                        st0 |= 0x40;
                        st1 |= 0x80;        /* end of cylinder */
                    }
                    break;
                }
            }
            if (tc)
                break;
        }
    }
    f->res[0] = st0;
    f->res[1] = st1;
    f->res[2] = st2;
    f->res[3] = (uint8_t)c;
    f->res[4] = (uint8_t)h;
    f->res[5] = (uint8_t)r;
    f->res[6] = (uint8_t)n;
    f->msr = 0x10;                          /* executing */
    finish(pc, BUSY_RESULT);
}

/* FORMAT TRACK: the DMA supplies C, H, R, N for each sector. */
static void format_track(pc_t *pc)
{
    pc_fdc_t *f = &pc->fdc;
    int d = f->cmd[1] & 3, head = (f->cmd[1] >> 2) & 1;
    unsigned sc = f->cmd[3], i;
    uint8_t st0 = (uint8_t)(d | head << 2), st1 = 0, id[4] = {0, 0, 0, 0}, buf[512];
    pc_fdd_t *dr = d < PC_FLOPPIES ? &f->fdd[d] : NULL;

    if (!dr || !dr->present) {
        st0 |= 0x48;
    } else if (!dr->media) {
        st0 |= 0x40;
        st1 |= 0x01;
    } else if (dr->wp) {
        st0 |= 0x40;
        st1 |= 0x02;
    } else {
        memset(buf, f->cmd[5], sizeof buf);
        for (i = 0; i < sc; i++) {
            int tc;
            if (dma_transfer(pc, 2, id, 4, &tc) < 4 && !tc)
                break;
            if (id[0] < dr->cyls && id[1] < dr->heads && id[2] >= 1 && id[2] <= dr->spt) {
                uint32_t lba = ((uint32_t)id[0] * dr->heads + id[1]) * dr->spt + (id[2] - 1u);
                if (pc->host.disk_write)
                    pc->host.disk_write(pc->host.ctx, d, lba, buf, 1);
            }
            if (tc)
                break;
        }
    }
    f->res[0] = st0;
    f->res[1] = st1;
    f->res[2] = 0;
    memcpy(&f->res[3], id, 4);
    f->msr = 0x10;
    finish(pc, BUSY_RESULT);
}

static void execute(pc_t *pc)
{
    pc_fdc_t *f = &pc->fdc;
    int d = f->cmd[1] & 3;
    pc_fdd_t *dr = d < PC_FLOPPIES ? &f->fdd[d] : NULL;

    switch (f->cmd[0] & 0x1F) {
    case 0x03: /* SPECIFY */
        f->nd = f->cmd[2] & 1;
        result(f, 0);
        break;
    case 0x04: /* SENSE DRIVE STATUS -> ST3 */
        f->res[0] = (uint8_t)(f->cmd[1] & 7);
        if (dr && dr->present) {
            f->res[0] |= 0x28;                         /* ready, two-sided */
            if (dr->cyl == 0) f->res[0] |= 0x10;      /* track 0 */
            if (dr->media && dr->wp) f->res[0] |= 0x40;
        }
        result(f, 1);
        break;
    case 0x07: /* RECALIBRATE */
    case 0x0F: /* SEEK */
        f->st0 = (uint8_t)(0x20 | (f->cmd[1] & 7));   /* seek end */
        if (dr && dr->present)
            dr->cyl = (f->cmd[0] & 0x1F) == 0x07 ? 0 : f->cmd[2];
        else
            f->st0 |= 0x50;                            /* abnormal, equipment check */
        f->msr = (uint8_t)(0x80 | (1u << d));         /* drive d seeking */
        finish(pc, BUSY_SEEK);
        break;
    case 0x08: /* SENSE INTERRUPT STATUS */
        if (f->reset_sense) {                          /* one per drive after a reset */
            int rd = 4 - f->reset_sense--;
            f->res[0] = (uint8_t)(0xC0 | rd);
            f->res[1] = rd < PC_FLOPPIES ? (uint8_t)f->fdd[rd].cyl : 0;
            result(f, 2);
        } else if (f->sense_pending) {
            f->sense_pending = 0;
            f->res[0] = f->st0;
            f->res[1] = (uint8_t)f->fdd[f->st0 & 1].cyl;
            result(f, 2);
        } else {
            f->res[0] = 0x80;                          /* invalid: nothing pending */
            result(f, 1);
        }
        break;
    case 0x05: case 0x09: /* WRITE DATA, WRITE DELETED DATA */
        read_write(pc, 1);
        break;
    case 0x06: case 0x0C: case 0x02: /* READ DATA, READ DELETED, READ TRACK */
        read_write(pc, 0);
        break;
    case 0x0A: /* READ ID */
        f->res[0] = (uint8_t)(f->cmd[1] & 7);
        f->res[1] = f->res[2] = 0;
        if (!dr || !dr->present || !dr->media) {
            f->res[0] |= 0x40;
            f->res[1] = 0x01;
        }
        f->res[3] = dr ? (uint8_t)dr->cyl : 0;
        f->res[4] = (uint8_t)((f->cmd[1] >> 2) & 1);
        f->res[5] = 1;
        f->res[6] = 2;
        f->msr = 0x10;
        finish(pc, BUSY_RESULT);
        break;
    case 0x0D: /* FORMAT TRACK */
        format_track(pc);
        break;
    default:   /* SCAN and anything unknown: invalid command */
        f->res[0] = 0x80;
        result(f, 1);
        break;
    }
}

void fdc_complete(pc_t *pc)
{
    pc_fdc_t *f = &pc->fdc;
    int kind = f->busy;

    f->busy = BUSY_NONE;
    switch (kind) {
    case BUSY_RESULT: result(f, 7); break;
    case BUSY_SEEK:   f->sense_pending = 1; f->msr = 0x80; break;
    case BUSY_RESET:  f->reset_sense = 4; f->msr = 0x80; break;
    default: return;
    }
    if (f->dor & 0x08)                  /* DMA/IRQ enable */
        pic_request(pc, 6);
}

uint8_t fdc_read(pc_t *pc, uint16_t port)
{
    pc_fdc_t *f = &pc->fdc;
    uint8_t v;

    if (port == 0x3F4)
        return f->msr;
    if (port == 0x3F6)
        return 0x00;                    /* link window: always room */
    if (f->xfer == 1)
        return pio_read(pc);
    if (!f->nres)
        return 0xFF;
    v = f->res[f->res_pos++];
    if (f->res_pos >= f->nres)
        result(f, 0);
    return v;
}

void fdc_write(pc_t *pc, uint16_t port, uint8_t v)
{
    pc_fdc_t *f = &pc->fdc;

    if (port == 0x3F2) {                /* digital output register */
        uint8_t old = f->dor;
        f->dor = v;
        if (!(v & 0x04)) {              /* reset asserted */
            f->msr = 0;
            f->ncmd = f->nres = f->xfer = 0;
            f->busy = BUSY_NONE;
            f->sense_pending = f->reset_sense = 0;
        } else if (!(old & 0x04)) {     /* reset released: interrupt follows */
            f->msr = 0x80;
            finish(pc, BUSY_RESET);
        }
        return;
    }
    if (port == 0x3F6) {
        if (pc->host.link_out)
            pc->host.link_out(pc->host.ctx, v);
        return;
    }
    if (f->xfer == 2 && (f->dor & 0x04)) {
        pio_write(pc, v);
        return;
    }
    if (!(f->dor & 0x04) || f->nres || f->busy == BUSY_RESULT || f->xfer)
        return;                         /* in reset, or not expecting a byte */
    if (f->ncmd == 0) {
        f->cmd_len = cmd_len[v & 0x1F];
        if (!f->cmd_len) {
            f->res[0] = 0x80;
            result(f, 1);
            return;
        }
    }
    f->cmd[f->ncmd++] = v;
    if (f->ncmd < f->cmd_len) {
        f->msr = 0x90;                  /* command phase: RQM + busy */
        return;
    }
    f->ncmd = 0;
    execute(pc);
}

void fdc_reset(pc_t *pc)
{
    pc_fdc_t *f = &pc->fdc;
    int i;
    f->dor = 0;
    f->msr = 0;
    f->ncmd = f->nres = f->res_pos = f->xfer = f->nd = 0;
    f->busy = BUSY_NONE;
    f->sense_pending = f->reset_sense = 0;
    for (i = 0; i < PC_FLOPPIES; i++) {
        f->fdd[i].cyl = 0;
        f->fdd[i].present = (uint8_t)(i <= (pc->switches >> 6)); /* drives per SW1 */
    }
}

int pc_insert_floppy(pc_t *pc, int drive, uint32_t bytes, int write_protected)
{
    static const struct { uint32_t kb; uint8_t cyls, heads, spt; } fmt[] = {
        {160, 40, 1, 8}, {180, 40, 1, 9}, {320, 40, 2, 8}, {360, 40, 2, 9},
        {720, 80, 2, 9}, {1200, 80, 2, 15}, {1440, 80, 2, 18}, {2880, 80, 2, 36},
    };
    pc_fdd_t *dr;
    unsigned i;

    if (drive < 0 || drive >= PC_FLOPPIES)
        return -1;
    dr = &pc->fdc.fdd[drive];
    dr->media = 0;
    if (!bytes)
        return 0;
    for (i = 0; i < sizeof fmt / sizeof fmt[0]; i++) {
        if (bytes == fmt[i].kb * 1024u) {
            dr->cyls = fmt[i].cyls;
            dr->heads = fmt[i].heads;
            dr->spt = fmt[i].spt;
            dr->wp = (uint8_t)(write_protected != 0);
            dr->media = 1;
            return 0;
        }
    }
    return -1;
}
