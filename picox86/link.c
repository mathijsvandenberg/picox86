/*
 * link.c - the GertieBoardLoader link over the second USB serial port (see
 * link.h). Requests are synchronous: the caller waits for the answer, while
 * USB keeps running here.
 */
#include <string.h>
#include "pico/time.h"
#include "tusb.h"
#include "link.h"

#define ITF        1                    /* CDC instance 1: usb_descriptors.c */
#define PREAMBLE   0x33
#define CMD_READ   0x01
#define CMD_WRITE  0x02
#define CMD_DEBUG  0x03
#define WRITE_OK   0x06
#define QUIET_US   100000               /* after a failure: silence before going on */
#define DRAIN_US   1500000              /* ... waited for at most this long */
#define ROOM_WAIT_US 50000              /* link_byte: wait this long for buffer room */

void link_poll(void)
{
    tud_task();
    tud_cdc_n_write_flush(ITF);
}

bool link_attached(void)
{
    return tud_mounted() && tud_cdc_n_connected(ITF);
}

static int put(const uint8_t *p, uint32_t n, uint64_t deadline)
{
    while (n) {
        uint32_t k;
        if (!link_attached() || time_us_64() > deadline)
            return -1;
        k = tud_cdc_n_write(ITF, p, n);
        p += k;
        n -= k;
        link_poll();
    }
    return 0;
}

static int get(uint8_t *p, uint32_t n, uint64_t deadline)
{
    while (n) {
        uint32_t k;
        link_poll();
        if (!link_attached())
            return -1;
        k = tud_cdc_n_read(ITF, p, n);
        p += k;
        n -= k;
        if (n && time_us_64() > deadline)
            return -1;
    }
    return 0;
}

/* After a request went unanswered, an answer may still be on its way. Wait
 * for the line to go quiet and drop what came, so a late sector is never
 * taken as the answer to the next request. */
static void resync(void)
{
    uint64_t start = time_us_64(), last = start;
    tud_cdc_n_write_clear(ITF);
    while (time_us_64() - last < QUIET_US && time_us_64() - start < DRAIN_US) {
        link_poll();
        if (tud_cdc_n_available(ITF)) {
            tud_cdc_n_read_flush(ITF);
            last = time_us_64();
        }
    }
}

static int request(uint8_t cmd, uint8_t c, uint8_t h, uint8_t r, const uint8_t *out,
                   uint8_t *in, uint32_t nin, uint32_t timeout_us)
{
    uint8_t hdr[5] = {PREAMBLE, cmd, c, h, r};
    uint64_t deadline = time_us_64() + timeout_us;

    if (!link_attached())
        return -1;
    tud_cdc_n_read_flush(ITF);
    if (put(hdr, sizeof hdr, deadline) || (out && put(out, 512, deadline)) ||
        get(in, nin, deadline)) {
        resync();
        return -1;
    }
    return 0;
}

int link_read(uint8_t c, uint8_t h, uint8_t r, uint8_t *buf, uint32_t timeout_us)
{
    return request(CMD_READ, c, h, r, NULL, buf, 512, timeout_us);
}

int link_write(uint8_t c, uint8_t h, uint8_t r, const uint8_t *buf, uint32_t timeout_us)
{
    uint8_t ack = 0;
    if (request(CMD_WRITE, c, h, r, buf, &ack, 1, timeout_us))
        return -1;
    return ack == WRITE_OK ? 0 : -1;
}

/* A byte must not be dropped while the loader is reading: a frame shorter
 * than its length byte makes the loader read on into the next one (and a
 * text '3' is the preamble 33), so it loses track of every frame after it,
 * requests included. The Gertie BIOS sends its POST messages in bursts of a
 * few hundred bytes, more than the USB buffer holds: wait for room, as its
 * ser_byte waits on the Gertie board. Only a host that stopped reading makes
 * bytes go missing, and then without waiting again for each one. */
void link_byte(uint8_t b)
{
    static bool stalled;
    uint64_t deadline;

    if (!link_attached())
        return;                         /* nobody listening: dropped, like a wire */
    if (!tud_cdc_n_write_available(ITF)) {
        if (stalled)
            return;
        deadline = time_us_64() + ROOM_WAIT_US;
        do {
            link_poll();
            if (time_us_64() > deadline) {
                stalled = true;
                return;
            }
        } while (!tud_cdc_n_write_available(ITF));
    }
    stalled = false;
    tud_cdc_n_write_char(ITF, (char)b);
}

void link_message(const char *text)
{
    size_t n = strlen(text);
    uint8_t hdr[5] = {PREAMBLE, CMD_DEBUG, 0, 0, 0};
    if (!link_attached())
        return;
    if (n > 250)
        n = 250;
    hdr[2] = (uint8_t)n;
    if (put(hdr, sizeof hdr, time_us_64() + 100000) == 0)
        put((const uint8_t *)text, (uint32_t)n, time_us_64() + 100000);
    tud_cdc_n_write_flush(ITF);
}
