/*
 * term.h - a serial terminal as the PC's keyboard, and the text screen as
 * UTF-8. Used by the Pico firmware (USB serial / UART) and by host/pcemu.
 *
 * Keyboard: what a VT100/xterm-style terminal sends (PuTTY, minicom, screen,
 * Windows Terminal) is turned into XT scancodes for a US keyboard: printable
 * ASCII, Ctrl+letter, Enter/Backspace/Tab/Esc, arrows, Home/End/PgUp/PgDn,
 * Insert/Delete, F1-F12, and Alt+key (sent by terminals as Esc + key).
 */
#ifndef PC_TERM_H
#define PC_TERM_H

#include <stdint.h>
#include "pc.h"

#define PC_SHIFT 1u
#define PC_CTRL  2u
#define PC_ALT   4u

/* Scancodes pc_type() queues at most for one key: modifiers, make, break. */
#define PC_TYPE_MAX 8

typedef struct {
    uint8_t  state;            /* escape sequence parser state */
    uint8_t  nparam;
    uint16_t param[2];
    uint8_t  last_cr;          /* swallow the LF of a CR LF pair */
} pc_term_t;

/* Type one key: press the modifiers (PC_SHIFT|PC_CTRL|PC_ALT), press and
 * release `scancode`, release the modifiers. Queues up to PC_TYPE_MAX codes. */
void pc_type(pc_t *pc, uint8_t scancode, unsigned mods);

/* The key for an ASCII character: scancode | mods << 8, or 0 if none. */
unsigned pc_ascii_key(unsigned ch);

/* Feed one byte from the terminal; types the keys it completes. Call only
 * while pc_key_room(pc) >= PC_TYPE_MAX. */
void pc_term_input(pc_t *pc, pc_term_t *t, uint8_t ch);

/* Call when nothing arrived for ~30 ms: a lone Esc byte was the Esc key, not
 * the start of an escape sequence. */
void pc_term_idle(pc_t *pc, pc_term_t *t);

/* Code page 437 to Unicode. */
extern const uint16_t pc_cp437[256];

/* Print the CGA text screen as UTF-8: one call of out() per row, trailing
 * spaces trimmed, each row ending in `eol`. In a graphics mode prints one
 * line saying so. */
void pc_term_dump(const pc_t *pc, void (*out)(void *ctx, const char *s), void *ctx,
                  const char *eol);

#endif
