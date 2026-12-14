/*
 * term_test.c - checks machine/term.c: terminal bytes in, XT scancodes out.
 */
#include <stdio.h>
#include <string.h>
#include "term.h"

static pc_t pc;
static uint8_t ram[64 * 1024], bios[8192];
static int failures;

/* Feed `in` (then an idle period if `idle`), compare the queued scancodes. */
static void check(const char *name, const char *in, size_t n, int idle, const char *want)
{
    pc_term_t t;
    char got[256] = "";
    size_t i;

    memset(&t, 0, sizeof t);
    pc.kbd.qhead = pc.kbd.qtail = 0;
    for (i = 0; i < n; i++)
        pc_term_input(&pc, &t, (uint8_t)in[i]);
    if (idle)
        pc_term_idle(&pc, &t);
    while (pc.kbd.qhead != pc.kbd.qtail) {
        char hex[4];
        snprintf(hex, sizeof hex, "%s%02X", got[0] ? " " : "", pc.kbd.q[pc.kbd.qhead]);
        strcat(got, hex);
        pc.kbd.qhead = (uint8_t)((pc.kbd.qhead + 1) % sizeof pc.kbd.q);
    }
    if (strcmp(got, want)) {
        printf("FAIL %s: got [%s], expected [%s]\n", name, got, want);
        failures++;
    }
}

#define CHECK(name, in, idle, want) check(name, in, sizeof in - 1, idle, want)

int main(void)
{
    pc_init(&pc, NULL, ram, sizeof ram, bios, sizeof bios, I8086_MODEL_8088);

    CHECK("letter", "a", 0, "1E 9E");
    CHECK("capital", "A", 0, "2A 1E 9E AA");
    CHECK("symbol", "!", 0, "2A 02 82 AA");
    CHECK("space and digits", " 0", 0, "39 B9 0B 8B");
    CHECK("CR", "\r", 0, "1C 9C");
    CHECK("CR LF is one Enter", "\r\n", 0, "1C 9C");
    CHECK("LF alone", "\n", 0, "1C 9C");
    CHECK("DEL is Backspace", "\x7f", 0, "0E 8E");
    CHECK("Tab", "\t", 0, "0F 8F");
    CHECK("Ctrl+C", "\x03", 0, "1D 2E AE 9D");
    CHECK("Esc alone", "\x1b", 1, "01 81");
    CHECK("Esc Esc", "\x1b\x1b", 1, "01 81 01 81");
    CHECK("Alt+x", "\x1bx", 0, "38 2D AD B8");
    CHECK("up", "\x1b[A", 0, "48 C8");
    CHECK("left (SS3)", "\x1bOD", 0, "4B CB");
    CHECK("Ctrl+right", "\x1b[1;5C", 0, "1D 4D CD 9D");
    CHECK("Shift+up", "\x1b[1;2A", 0, "2A 48 C8 AA");
    CHECK("Home", "\x1b[H", 0, "47 C7");
    CHECK("End (VT)", "\x1b[4~", 0, "4F CF");
    CHECK("Insert", "\x1b[2~", 0, "52 D2");
    CHECK("Delete", "\x1b[3~", 0, "53 D3");
    CHECK("PgUp PgDn", "\x1b[5~\x1b[6~", 0, "49 C9 51 D1");
    CHECK("F1 (SS3)", "\x1bOP", 0, "3B BB");
    CHECK("F1 (PuTTY)", "\x1b[11~", 0, "3B BB");
    CHECK("F5", "\x1b[15~", 0, "3F BF");
    CHECK("F10", "\x1b[21~", 0, "44 C4");
    CHECK("F12", "\x1b[24~", 0, "58 D8");
    CHECK("F3 (Linux)", "\x1b[[C", 0, "3D BD");
    CHECK("Shift+Tab", "\x1b[Z", 0, "2A 0F 8F AA");
    CHECK("unknown sequence ignored", "\x1b[99~x", 0, "2D AD");
    CHECK("text after a sequence", "\x1b[Bok", 0, "50 D0 18 98 25 A5");

    if (pc_key_room(&pc) != 63) {
        printf("FAIL pc_key_room: %d with an empty queue\n", pc_key_room(&pc));
        failures++;
    }
    if (failures) {
        printf("term_test: %d failure(s)\n", failures);
        return 1;
    }
    printf("term_test: all sequences ok\n");
    return 0;
}
