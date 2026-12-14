/*
 * psram.c - the picox86 board's PSRAM: AP Memory APS6404L-3SQR, 8 MB, used
 * in SPI mode (see psram.h for the pins, psram.pio for the bit timing).
 *
 * Its data pins are not on consecutive GPIOs (SIO0-3 = GP6, 8, 9, 4), which
 * a PIO quad transfer would want; SPI needs only SIO0 and SIO1. A quad mode
 * that shuffles the bits is the next step if paging turns out to wait on
 * this too much.
 *
 * The chip refreshes itself only while CS is high and allows CS low for at
 * most 8 us (tCEM), so transfers go in bursts sized to the clock, and no
 * burst crosses a 1 KB page (its linear burst wraps there at speed).
 *
 * psram_init() resets the chip, checks its ID (MF 0D, KGD 5D) and tries
 * clock dividers from fast to slow with a data test; it keeps the fastest
 * one whose next slower step passes too.
 */
#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "hardware/pio.h"
#include "hardware/clocks.h"
#include "psram.h"
#include "psram.pio.h"

#define PIN_SIO3      4
#define PIN_SCK       5
#define PIN_SIO0      6
#define PIN_CS        7
#define PIN_SIO1      8
#define PIN_SIO2      9
#define PIN_FLASH_CS  1                 /* the board's SPI flash: kept deselected */

#define CMD_FAST_READ 0x0B              /* + address + 8 wait clocks */
#define CMD_WRITE     0x02
#define CMD_READ_ID   0x9F
#define CMD_RESET_EN  0x66
#define CMD_RESET     0x99
#define MF_ID         0x0D              /* AP Memory */
#define KGD_PASS      0x5D              /* known good die */

#define SIZE          (8u << 20)
#define PAGE          1024u
#define TCEM_NS       8000u

static const uint8_t divs[] = {1, 2, 3, 4, 6};    /* SCK = clk_sys / 4 / div */

static PIO pio = pio1;
static uint sm, prog;
static unsigned burst;                  /* data bytes per CS-low at this clock */
static char status[128];

/* One transaction, CS low throughout: nhdr header bytes, then n data bytes
 * out (from out, or zeros) and in (to in, or dropped), full duplex. */
static void __not_in_flash_func(xfer)(const uint8_t *hdr, unsigned nhdr, const uint8_t *out,
                                      uint8_t *in, unsigned n)
{
    io_rw_32 *txf = &pio->txf[sm];
    const io_ro_32 *rxf = &pio->rxf[sm];
    unsigned total = nhdr + n, tx = 0, rx = 0;

    gpio_put(PIN_CS, 0);
    while (rx < total) {
        if (tx < total && !pio_sm_is_tx_fifo_full(pio, sm)) {
            uint8_t b = tx < nhdr ? hdr[tx] : out ? out[tx - nhdr] : 0;
            *txf = (uint32_t)b << 24;
            tx++;
        }
        if (!pio_sm_is_rx_fifo_empty(pio, sm)) {
            uint8_t b = (uint8_t)*rxf;
            if (rx >= nhdr && in)
                in[rx - nhdr] = b;
            rx++;
        }
    }
    gpio_put(PIN_CS, 1);
}

static void command(uint8_t cmd)
{
    xfer(&cmd, 1, NULL, NULL, 0);
}

void __not_in_flash_func(psram_read)(uint32_t addr, uint8_t *buf, uint32_t len)
{
    while (len) {
        uint32_t n = PAGE - (addr & (PAGE - 1));
        uint8_t hdr[5] = {CMD_FAST_READ, (uint8_t)(addr >> 16), (uint8_t)(addr >> 8), (uint8_t)addr, 0};
        if (n > burst)
            n = burst;
        if (n > len)
            n = len;
        xfer(hdr, 5, NULL, buf, n);
        addr += n;
        buf += n;
        len -= n;
    }
}

void __not_in_flash_func(psram_write)(uint32_t addr, const uint8_t *buf, uint32_t len)
{
    while (len) {
        uint32_t n = PAGE - (addr & (PAGE - 1));
        uint8_t hdr[4] = {CMD_WRITE, (uint8_t)(addr >> 16), (uint8_t)(addr >> 8), (uint8_t)addr};
        if (n > burst)
            n = burst;
        if (n > len)
            n = len;
        xfer(hdr, 4, buf, NULL, n);
        addr += n;
        buf += n;
        len -= n;
    }
}

static unsigned sck_khz(unsigned div)
{
    return clock_get_hz(clk_sys) / 4000u / div;
}

static void set_div(unsigned div)
{
    unsigned khz = sck_khz(div);
    pio_sm_set_enabled(pio, sm, false);
    pio_sm_set_clkdiv_int_frac(pio, sm, (uint16_t)div, 0);
    pio_sm_clear_fifos(pio, sm);
    pio_sm_restart(pio, sm);
    pio_sm_clkdiv_restart(pio, sm);
    pio_sm_exec(pio, sm, pio_encode_jmp(prog));
    pio_sm_set_enabled(pio, sm, true);
    burst = khz * (TCEM_NS / 1000u) / 8000u;      /* bytes in tCEM ... */
    burst = burst > 6 + 4 ? burst - 6 : 4;        /* ... less command, address, wait */
    if (burst > 64)
        burst = 64;
}

/* "1:- 2:ok 3:ok ..." for the status line */
static void pass_map(char *s, size_t n, const uint8_t *pass)
{
    unsigned i;
    size_t len = 0;
    for (i = 0; i < sizeof divs && len + 8 < n; i++)
        len += (size_t)snprintf(s + len, n - len, "%s%u:%s", i ? " " : "", divs[i], pass[i] ? "ok" : "-");
}

static void read_id(uint8_t id[2])
{
    uint8_t hdr[4] = {CMD_READ_ID, 0, 0, 0};
    xfer(hdr, 4, NULL, id, 2);
}

/* Write and read back a pattern at a few places, across 1 KB pages, and a
 * byte at each power of two (every address line). */
#define TEST_LEN 2048u

static bool data_ok(uint8_t *out, uint8_t *in)
{
    static const uint32_t at[] = {0x000000, 0x0003D0, 0x12345C, 0x400200, SIZE - TEST_LEN};
    unsigned t, i;
    uint32_t a;

    for (t = 0; t < sizeof at / sizeof at[0]; t++) {
        for (i = 0; i < TEST_LEN; i++)
            out[i] = (uint8_t)(i * 37u + t * 91u + (i >> 8));
        psram_write(at[t], out, TEST_LEN);
        psram_read(at[t], in, TEST_LEN);
        if (memcmp(in, out, TEST_LEN))
            return false;
    }
    for (a = 4; a < SIZE; a <<= 1) {
        uint8_t v = (uint8_t)(a >> 2 ^ 0xA5);
        psram_write(a, &v, 1);
    }
    for (a = 4; a < SIZE; a <<= 1) {
        uint8_t v;
        psram_read(a, &v, 1);
        if (v != (uint8_t)(a >> 2 ^ 0xA5))
            return false;
    }
    return true;
}

bool psram_init(uint8_t *scratch)
{
    pio_sm_config c;
    uint8_t id[2] = {0, 0}, pass[sizeof divs] = {0};
    unsigned i, best = sizeof divs;
    uint64_t t0;
    char map[48];

    gpio_init(PIN_CS);
    gpio_put(PIN_CS, 1);
    gpio_set_dir(PIN_CS, GPIO_OUT);
    gpio_init(PIN_SIO2);
    gpio_put(PIN_SIO2, 1);
    gpio_set_dir(PIN_SIO2, GPIO_OUT);
    gpio_init(PIN_SIO3);
    gpio_put(PIN_SIO3, 1);
    gpio_set_dir(PIN_SIO3, GPIO_OUT);
    gpio_init(PIN_FLASH_CS);
    gpio_put(PIN_FLASH_CS, 1);
    gpio_set_dir(PIN_FLASH_CS, GPIO_OUT);

    prog = pio_add_program(pio, &psram_spi_program);
    sm = (uint)pio_claim_unused_sm(pio, true);
    c = psram_spi_program_get_default_config(prog);
    sm_config_set_out_pins(&c, PIN_SIO0, 1);
    sm_config_set_in_pins(&c, PIN_SIO1);
    sm_config_set_sideset_pins(&c, PIN_SCK);
    sm_config_set_out_shift(&c, false, true, 8);   /* MSB first, autopull bytes */
    sm_config_set_in_shift(&c, false, true, 8);    /* MSB first, autopush bytes */
    pio_gpio_init(pio, PIN_SCK);
    pio_gpio_init(pio, PIN_SIO0);
    pio_gpio_init(pio, PIN_SIO1);
    gpio_set_slew_rate(PIN_SCK, GPIO_SLEW_RATE_FAST);
    gpio_set_slew_rate(PIN_SIO0, GPIO_SLEW_RATE_FAST);
    gpio_set_drive_strength(PIN_SCK, GPIO_DRIVE_STRENGTH_8MA);
    gpio_set_drive_strength(PIN_SIO0, GPIO_DRIVE_STRENGTH_8MA);
    pio_sm_set_consecutive_pindirs(pio, sm, PIN_SCK, 1, true);
    pio_sm_set_consecutive_pindirs(pio, sm, PIN_SIO0, 1, true);
    pio_sm_set_consecutive_pindirs(pio, sm, PIN_SIO1, 1, false);
    hw_set_bits(&pio->input_sync_bypass, 1u << PIN_SIO1);  /* sampled late anyway */
    pio_sm_init(pio, sm, prog, &c);

    sleep_us(200);                      /* tPU: 150 us after power-up */
    set_div(divs[sizeof divs - 1]);
    command(CMD_RESET_EN);
    command(CMD_RESET);
    sleep_us(10);
    read_id(id);
    if (id[0] != MF_ID || id[1] != KGD_PASS) {
        snprintf(status, sizeof status, "PSRAM: not found (ID %02X %02X, want %02X %02X)",
                 id[0], id[1], MF_ID, KGD_PASS);
        return false;
    }
    for (i = 0; i < sizeof divs; i++) {
        set_div(divs[i]);
        read_id(id);
        pass[i] = id[0] == MF_ID && id[1] == KGD_PASS && data_ok(scratch, scratch + TEST_LEN);
    }
    for (i = 0; i < sizeof divs; i++)
        if (pass[i] && (i + 1 == sizeof divs || pass[i + 1])) {
            best = i;
            break;
        }
    pass_map(map, sizeof map, pass);
    if (best == sizeof divs) {
        snprintf(status, sizeof status, "PSRAM: found, but no clock passes twice in a row (div %s)", map);
        return false;
    }
    set_div(divs[best]);
    {
        unsigned us, khz = sck_khz(divs[best]);
        t0 = time_us_64();
        psram_read(0, scratch, 4096);
        us = (unsigned)(time_us_64() - t0);
        snprintf(status, sizeof status, "PSRAM: 8 MB APS6404L, SPI at %u.%u MHz, %u KB/s (div %s)",
                 khz / 1000u, khz / 100u % 10u, (unsigned)(4096000u / (us ? us : 1)), map);
    }
    return true;
}

const char *psram_status(void)
{
    return status[0] ? status : "PSRAM: not tried";
}
