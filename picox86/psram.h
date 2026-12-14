/*
 * psram.h - the picox86 board's 8 MB PSRAM (AP Memory APS6404L), in SPI
 * mode through PIO: CS GP7, SCK GP5, SIO0 (MOSI) GP6, SIO1 (MISO) GP8;
 * SIO2 GP9 and SIO3 GP4 are held high.
 */
#ifndef PICOX86_PSRAM_H
#define PICOX86_PSRAM_H

#include <stdbool.h>
#include <stdint.h>

/* Reset the chip, check its ID, find the fastest clock its data survives.
 * scratch: 8 KB of RAM for the test, free again afterwards. Returns true if
 * the PSRAM is there and works; psram_status() says what was found either
 * way, as one line of text. */
bool psram_init(uint8_t *scratch);
const char *psram_status(void);

void psram_read(uint32_t addr, uint8_t *buf, uint32_t len);
void psram_write(uint32_t addr, const uint8_t *buf, uint32_t len);

#endif
