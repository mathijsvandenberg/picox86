/*
 * clock_test.c - checks pc_set_cpu_hz(): a faster CPU does proportionally
 * more work per emulated second, while the 8253 timer (and so the BIOS
 * clock) keeps a real XT's rate.
 *
 * The machine runs a 4 KB test ROM instead of a BIOS: it programs the PIC
 * and timer 0 for a 1 kHz interrupt, counts the interrupts in its handler and
 * counts loop rounds in a busy loop.
 */
#include <stdio.h>
#include <string.h>
#include "pc.h"

static const uint8_t code[] = {      /* at FF00:0000 */
    0xFA,                            /* 00 cli */
    0x31, 0xC0,                      /* 01 xor ax,ax */
    0x8E, 0xD8,                      /* 03 mov ds,ax */
    0x8E, 0xD0,                      /* 05 mov ss,ax */
    0xBC, 0x00, 0x70,                /* 07 mov sp,7000h */
    0xC7, 0x06, 0x20, 0x00, 0x3F, 0x00, /* 0A mov word [0020h],003Fh  IRQ 0 -> handler */
    0xC7, 0x06, 0x22, 0x00, 0x00, 0xFF, /* 10 mov word [0022h],FF00h */
    0xB0, 0x13, 0xE6, 0x20,          /* 16 ICW1: edge, single, ICW4 */
    0xB0, 0x08, 0xE6, 0x21,          /* 1A ICW2: vectors 8-15 */
    0xB0, 0x09, 0xE6, 0x21,          /* 1E ICW4: 8086 mode */
    0xB0, 0xFE, 0xE6, 0x21,          /* 22 OCW1: only IRQ 0 */
    0xB0, 0x34, 0xE6, 0x43,          /* 26 timer 0: mode 2, low then high byte */
    0xB0, 0xA9, 0xE6, 0x40,          /* 2A divisor 1193 (04A9h): 1000 Hz */
    0xB0, 0x04, 0xE6, 0x40,          /* 2E */
    0xFB,                            /* 32 sti */
    0x83, 0x06, 0x00, 0x05, 0x01,    /* 33 add word [0500h],1 */
    0x83, 0x16, 0x02, 0x05, 0x00,    /* 38 adc word [0502h],0 */
    0xEB, 0xF4,                      /* 3D jmp 33h */
    0x50,                            /* 3F handler: push ax */
    0xFF, 0x06, 0x04, 0x05,          /* 40 inc word [0504h] */
    0xB0, 0x20, 0xE6, 0x20,          /* 44 EOI */
    0x58,                            /* 48 pop ax */
    0xCF,                            /* 49 iret */
};

typedef struct {
    uint32_t loops, ticks;
    uint64_t cpu_clocks, cycles;
} result_t;

static result_t run(uint32_t hz, double seconds)
{
    static pc_t pc;
    static uint8_t ram[64 * 1024];
    static uint8_t rom[4096];
    result_t r;

    memset(rom, 0xF4, sizeof rom);                     /* HLT */
    memcpy(rom, code, sizeof code);
    memcpy(rom + 0xFF0, "\xEA\x00\x00\x00\xFF", 5);    /* reset: jmp FF00:0000 */
    memset(ram, 0, sizeof ram);
    pc_init(&pc, NULL, ram, sizeof ram, rom, sizeof rom, I8086_MODEL_8088);
    pc.slow_post = 0;                                  /* no BIOS: no self-test */
    if (hz)
        pc_set_cpu_hz(&pc, hz);
    while (pc.cycles < (uint64_t)(seconds * PC_CPU_HZ) && !pc.error)
        pc_run(&pc, PC_CPU_HZ / 100);
    r.loops = ram[0x500] | ram[0x501] << 8 | (uint32_t)ram[0x502] << 16 | (uint32_t)ram[0x503] << 24;
    r.ticks = ram[0x504] | ram[0x505] << 8;
    r.cpu_clocks = pc.cpu_clocks;
    r.cycles = pc.cycles;
    if (pc.error)
        r.ticks = 0;
    return r;
}

static int fails;

static void check(int ok, const char *what)
{
    if (!ok) {
        printf("FAIL: %s\n", what);
        fails++;
    }
}

int main(void)
{
    result_t xt = run(0, 1.0), fast = run(16000000u, 1.0), slow = run(PC_CPU_HZ, 1.0);
    double want = 16000000.0 / PC_CPU_HZ;
    double work = (double)fast.loops / xt.loops, clocks = (double)fast.cpu_clocks / xt.cpu_clocks;

    printf("4.77 MHz: %u timer interrupts, %u loops; 16 MHz: %u interrupts, %u loops (x%.3f, clocks x%.3f)\n",
           xt.ticks, xt.loops, fast.ticks, fast.loops, work, clocks);
    check(xt.ticks >= 999 && xt.ticks <= 1001, "1000 timer interrupts per second at 4.77 MHz");
    check(fast.ticks + 1 >= xt.ticks && fast.ticks <= xt.ticks + 1, "the timer keeps its rate at 16 MHz");
    check(xt.cpu_clocks == xt.cycles, "at 4.77 MHz CPU clocks are emulated time, exactly");
    check(slow.loops == xt.loops && slow.cpu_clocks == xt.cpu_clocks, "pc_set_cpu_hz(PC_CPU_HZ) changes nothing");
    check(clocks > want * 0.99 && clocks < want * 1.01, "16 MHz runs 16/4.77 times the CPU clocks");
    /* the interrupt handler costs a fixed number of clocks, so the loop gains a bit more */
    check(work > want * 0.99 && work < want * 1.08, "16 MHz runs about 16/4.77 times the loops");
    if (!fails)
        printf("clock ok\n");
    return fails != 0;
}
