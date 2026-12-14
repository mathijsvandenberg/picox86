/*
 * i8086.h - portable 8086/8088 CPU core for picox86.
 *
 * Rules this core follows:
 *   - Plain C11, no Pico SDK includes: it builds and is tested on a PC first.
 *   - i8086_step() executes exactly ONE complete instruction, prefixes included.
 *   - All memory and I/O go through an i8086_bus_t supplied by the machine.
 *   - Interrupts (INT n, exceptions, hardware IRQs) go through the real IVT.
 *   - No printing, sleeping or halting in here: errors are return codes.
 */
#ifndef I8086_H
#define I8086_H

#include <stdint.h>

/* Placement of the code that runs for every instruction. A platform can
 * name a section for it in I8086_HOT_SECTION: the Pico firmware puts it in
 * RAM, as code running from flash waits on the flash cache. The machine
 * (machine/) uses the same macro for its per-instruction paths. */
#ifdef I8086_HOT_SECTION
#define I8086_HOT __attribute__((section(I8086_HOT_SECTION)))
#else
#define I8086_HOT
#endif

/* Register numbers in x86 encoding order (ModR/M reg/rm fields, op & 7). */
enum { REG_AX, REG_CX, REG_DX, REG_BX, REG_SP, REG_BP, REG_SI, REG_DI };
/* 8-bit registers use the same numbers: AL CL DL BL AH CH DH BH. */
enum { SEG_ES, SEG_CS, SEG_SS, SEG_DS };

/* FLAGS bits */
#define F_CF 0x0001u
#define F_PF 0x0004u
#define F_AF 0x0010u
#define F_ZF 0x0040u
#define F_SF 0x0080u
#define F_TF 0x0100u
#define F_IF 0x0200u
#define F_DF 0x0400u
#define F_OF 0x0800u
#define F_FIXED_ONE 0xF002u /* bits that always read as 1 on an 8086/8088 */
#define F_WRITABLE  0x0FD5u /* bits software can change */

/*
 * The bus. Guest memory is 1 MB split into 256 pages of 4 KB. A non-NULL
 * page pointer is the fast path (plain RAM/ROM in host memory). A NULL page
 * sends the access to the slow-path callback: memory-mapped devices, a PSRAM
 * cache, or (for wr[] of a ROM page) simply dropping the write.
 */
#define I8086_PAGE_SHIFT 12
#define I8086_PAGE_SIZE  (1u << I8086_PAGE_SHIFT)
#define I8086_PAGES      (0x100000u >> I8086_PAGE_SHIFT)

typedef struct i8086_bus {
    uint8_t *rd[I8086_PAGES];
    uint8_t *wr[I8086_PAGES];
    void    *ctx;
    uint8_t (*mem_rd_slow)(void *ctx, uint32_t addr);
    void    (*mem_wr_slow)(void *ctx, uint32_t addr, uint8_t v);
    uint8_t (*io_rd)(void *ctx, uint16_t port);
    void    (*io_wr)(void *ctx, uint16_t port, uint8_t v);
} i8086_bus_t;

/* CPU models. The 80186 adds PUSHA/POPA, BOUND, PUSH imm, IMUL imm, INS/OUTS,
 * shifts by imm8 and ENTER/LEAVE (opcodes the 8088 treats as aliases), masks
 * shift counts to 5 bits, and raises INT 6 on undefined opcodes. */
enum { I8086_MODEL_8088, I8086_MODEL_80186 };

typedef struct i8086 {
    uint16_t r[8];        /* AX CX DX BX SP BP SI DI */
    uint16_t s[4];        /* ES CS SS DS */
    uint16_t ip;
    uint16_t flags;
    i8086_bus_t *bus;

    uint8_t  model;       /* I8086_MODEL_xx; i8086_init() picks the 8088 */
    uint8_t  halted;      /* HLT executed; cleared when an interrupt is taken */
    uint8_t  irq_pending; /* set by the machine; lets long REP loops yield */
    uint8_t  irq_shadow;  /* 1 after MOV/POP sreg and STI: no IRQ before the next instruction */
    uint8_t  last_op;     /* opcode of the last instruction (after prefixes) */
    uint8_t  last_modrm;  /* ModR/M byte of the last instruction, if it had one */
    uint32_t bus_count;   /* bus accesses in the current instruction (timing estimate) */
} i8086_t;

/* i8086_step() result codes (non-negative values are clock cycles). */
#define I8086_UNIMPLEMENTED (-1)

void i8086_init(i8086_t *c, i8086_bus_t *bus);
void i8086_reset(i8086_t *c);                 /* CS:IP = FFFF:0000 */

/* Execute one instruction. Returns approximate 8088 clock cycles, or
 * I8086_UNIMPLEMENTED (IP is then left on the instruction's first byte). */
int i8086_step(i8086_t *c);

/* Push FLAGS/CS/IP, clear IF/TF and jump through IVT entry n. Used for
 * INT n, exceptions and (by the machine) hardware interrupts. */
void i8086_interrupt(i8086_t *c, uint8_t n);

/* May the machine deliver a maskable hardware interrupt right now? */
static inline int i8086_irq_allowed(const i8086_t *c)
{
    return (c->flags & F_IF) && !c->irq_shadow;
}

#endif
