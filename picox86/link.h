/*
 * link.h - the GertieBoardLoader link on the picox86's second USB serial port.
 *
 * The same protocol the Gertie board's floppy controller speaks over its
 * FTDI cable (GertieBoardLoader's FloppyHost.cs, the board's fdc8272.vhd):
 *
 *   READ : board -> host  33 01 C H R           host -> board  512 bytes
 *   WRITE: board -> host  33 02 C H R + 512     host -> board  06
 *   DEBUG: board -> host  33 03 len 0 0 + text  (no answer)
 *
 * Cylinder FF is the host's BIOS image: R = 1..128 are its 64 KB.
 * "Attached" means the loader has the port open: it raises DTR.
 */
#ifndef PICOX86_LINK_H
#define PICOX86_LINK_H

#include <stdbool.h>
#include <stdint.h>

#define LINK_BIOS_CYL 0xFF

void link_poll(void);                   /* run USB; call often */
bool link_attached(void);

/* One 512-byte sector. 0 on success, -1 on no answer within the timeout. */
int  link_read(uint8_t c, uint8_t h, uint8_t r, uint8_t *buf, uint32_t timeout_us);
int  link_write(uint8_t c, uint8_t h, uint8_t r, const uint8_t *buf, uint32_t timeout_us);

void link_byte(uint8_t b);              /* raw, e.g. the Gertie BIOS's port 3F6 */
void link_message(const char *text);    /* a DEBUG frame: shown in the loader's log */

#endif
