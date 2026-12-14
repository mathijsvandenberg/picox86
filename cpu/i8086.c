/*
 * i8086.c - portable 8086/8088 CPU core. See i8086.h for the ground rules.
 *
 * Status: the complete 8088 instruction set, checked against every test in
 * SingleStepTests/8088 v2 (host/sst_runner). Undocumented behaviour is
 * included where the suite tests it: SALC, SETMO, opcode aliases, REP
 * negating IMUL/IDIV, the -127..127 IDIV range, multi-bit shift flags.
 *
 * I8086_MODEL_80186 adds the 186 instructions (checked against the 80286
 * real-mode suite, see tests/fetch_186.py), masks shift counts to 5 bits,
 * drops the REP-negates quirk and raises INT 6 on 0F, 63-67, F1, FE/7 and
 * FF/7, as listed in Intel's 80C186 manuals. Divide errors still return past
 * the DIV, as on the 8086.
 *
 * TODO: cycle-exact timing (step() returns an estimate) and the prefetch queue.
 */
#include <string.h>
#include "i8086.h"

enum { ALU_ADD, ALU_OR, ALU_ADC, ALU_SBB, ALU_AND, ALU_SUB, ALU_XOR, ALU_CMP };
enum { REG_AL, REG_CL, REG_DL, REG_BL, REG_AH, REG_CH, REG_DH, REG_BH };

/* Prefix state of the instruction being executed: on the stack, never leaks. */
typedef struct {
    int      seg;       /* segment override (SEG_xx) or -1 */
    uint8_t  rep;       /* 0, 0xF2 (REPNE) or 0xF3 (REP/REPE) */
    uint16_t start_ip;  /* IP of the first prefix byte: REP resumes here */
} insn_t;

/* A decoded ModR/M operand. */
typedef struct {
    uint8_t  is_reg;    /* mod == 3: the operand is register rm */
    uint8_t  reg;       /* reg field (bits 5:3): a register or a sub-opcode */
    uint8_t  rm;        /* rm field (bits 2:0) */
    uint16_t seg;       /* memory operand: segment value */
    uint16_t off;       /* memory operand: effective address */
} modrm_t;

#define CASE4(b)  case (b): case (b) + 1: case (b) + 2: case (b) + 3
#define CASE8(b)  CASE4(b): CASE4((b) + 4)
#define CASE16(b) CASE8(b): CASE8((b) + 8)

/* ---- bus ------------------------------------------------------------------ */

static inline I8086_HOT uint32_t lin(uint16_t seg, uint16_t off)
{
    return (((uint32_t)seg << 4) + off) & 0xFFFFFu;
}

static inline I8086_HOT uint8_t mem_rd8(i8086_t *c, uint32_t a)
{
    const uint8_t *p = c->bus->rd[a >> I8086_PAGE_SHIFT];
    c->bus_count++;
    return p ? p[a & (I8086_PAGE_SIZE - 1)] : c->bus->mem_rd_slow(c->bus->ctx, a);
}

static inline I8086_HOT void mem_wr8(i8086_t *c, uint32_t a, uint8_t v)
{
    uint8_t *p = c->bus->wr[a >> I8086_PAGE_SHIFT];
    c->bus_count++;
    if (p)
        p[a & (I8086_PAGE_SIZE - 1)] = v;
    else
        c->bus->mem_wr_slow(c->bus->ctx, a, v);
}

static inline I8086_HOT uint8_t rd8(i8086_t *c, uint16_t seg, uint16_t off)
{
    return mem_rd8(c, lin(seg, off));
}

static inline I8086_HOT void wr8(i8086_t *c, uint16_t seg, uint16_t off, uint8_t v)
{
    mem_wr8(c, lin(seg, off), v);
}

/* Word accesses wrap inside the segment: a word at offset FFFF takes its
 * high byte from offset 0000 of the same segment, as on a real 8086. */
static inline I8086_HOT uint16_t rd16(i8086_t *c, uint16_t seg, uint16_t off)
{
    uint16_t lo = rd8(c, seg, off);
    return (uint16_t)(lo | (rd8(c, seg, (uint16_t)(off + 1)) << 8));
}

static inline I8086_HOT void wr16(i8086_t *c, uint16_t seg, uint16_t off, uint16_t v)
{
    wr8(c, seg, off, (uint8_t)v);
    wr8(c, seg, (uint16_t)(off + 1), (uint8_t)(v >> 8));
}

static inline I8086_HOT uint16_t mrd(i8086_t *c, uint16_t seg, uint16_t off, int w)
{
    return w ? rd16(c, seg, off) : rd8(c, seg, off);
}

static inline I8086_HOT void mwr(i8086_t *c, uint16_t seg, uint16_t off, int w, uint16_t v)
{
    if (w)
        wr16(c, seg, off, v);
    else
        wr8(c, seg, off, (uint8_t)v);
}

/* 16-bit I/O is two byte cycles on the 8088's 8-bit bus. */
static inline I8086_HOT uint16_t io_in(i8086_t *c, uint16_t port, int w)
{
    uint16_t v;
    c->bus_count++;
    v = c->bus->io_rd(c->bus->ctx, port);
    if (w) {
        c->bus_count++;
        v = (uint16_t)(v | (c->bus->io_rd(c->bus->ctx, (uint16_t)(port + 1)) << 8));
    }
    return v;
}

static inline I8086_HOT void io_out(i8086_t *c, uint16_t port, int w, uint16_t v)
{
    c->bus_count++;
    c->bus->io_wr(c->bus->ctx, port, (uint8_t)v);
    if (w) {
        c->bus_count++;
        c->bus->io_wr(c->bus->ctx, (uint16_t)(port + 1), (uint8_t)(v >> 8));
    }
}

static inline I8086_HOT uint8_t fetch8(i8086_t *c)
{
    uint8_t v = rd8(c, c->s[SEG_CS], c->ip);
    c->ip++;
    return v;
}

static inline I8086_HOT uint16_t fetch16(i8086_t *c)
{
    uint16_t lo = fetch8(c);   /* two statements: the low byte is always read first */
    return (uint16_t)(lo | (fetch8(c) << 8));
}

/* ---- registers, stack ----------------------------------------------------- */

static inline I8086_HOT uint16_t get_reg(const i8086_t *c, int i, int w)
{
    if (w)
        return c->r[i];
    return (i < 4) ? (uint8_t)c->r[i] : (uint8_t)(c->r[i - 4] >> 8);
}

static inline I8086_HOT void set_reg(i8086_t *c, int i, int w, uint16_t v)
{
    if (w)
        c->r[i] = v;
    else if (i < 4)
        c->r[i] = (uint16_t)((c->r[i] & 0xFF00u) | (v & 0xFFu));
    else
        c->r[i - 4] = (uint16_t)((c->r[i - 4] & 0x00FFu) | ((v & 0xFFu) << 8));
}

static inline I8086_HOT uint16_t data_seg(const i8086_t *c, const insn_t *in)
{
    return c->s[in->seg >= 0 ? in->seg : SEG_DS];
}

static inline I8086_HOT void push16(i8086_t *c, uint16_t v)
{
    c->r[REG_SP] = (uint16_t)(c->r[REG_SP] - 2);
    wr16(c, c->s[SEG_SS], c->r[REG_SP], v);
}

static inline I8086_HOT uint16_t pop16(i8086_t *c)
{
    uint16_t v = rd16(c, c->s[SEG_SS], c->r[REG_SP]);
    c->r[REG_SP] = (uint16_t)(c->r[REG_SP] + 2);
    return v;
}

static inline I8086_HOT void set_flag(i8086_t *c, unsigned bit, int on)
{
    c->flags = (uint16_t)(on ? (c->flags | bit) : (c->flags & ~bit));
}

static inline I8086_HOT uint16_t flags_image(const i8086_t *c)
{
    return (uint16_t)((c->flags & F_WRITABLE) | F_FIXED_ONE);
}

/* ---- ModR/M --------------------------------------------------------------- */

static I8086_HOT modrm_t decode_modrm(i8086_t *c, const insn_t *in)
{
    modrm_t m;
    uint8_t b = fetch8(c);
    uint8_t mod = (uint8_t)(b >> 6);
    uint16_t ea;
    int def_seg = SEG_DS;

    c->last_modrm = b;
    m.reg = (uint8_t)((b >> 3) & 7);
    m.rm = (uint8_t)(b & 7);
    m.is_reg = (mod == 3);
    m.seg = 0;
    m.off = 0;
    if (m.is_reg)
        return m;

    switch (m.rm) {
    case 0:  ea = (uint16_t)(c->r[REG_BX] + c->r[REG_SI]); break;
    case 1:  ea = (uint16_t)(c->r[REG_BX] + c->r[REG_DI]); break;
    case 2:  ea = (uint16_t)(c->r[REG_BP] + c->r[REG_SI]); def_seg = SEG_SS; break;
    case 3:  ea = (uint16_t)(c->r[REG_BP] + c->r[REG_DI]); def_seg = SEG_SS; break;
    case 4:  ea = c->r[REG_SI]; break;
    case 5:  ea = c->r[REG_DI]; break;
    case 6:  ea = c->r[REG_BP]; def_seg = SEG_SS; break;  /* mod 00: direct, below */
    default: ea = c->r[REG_BX]; break;
    }
    if (mod == 0 && m.rm == 6) {
        ea = fetch16(c);
        def_seg = SEG_DS;
    } else if (mod == 1) {
        ea = (uint16_t)(ea + (int8_t)fetch8(c));
    } else if (mod == 2) {
        ea = (uint16_t)(ea + fetch16(c));
    }
    m.off = ea;
    m.seg = c->s[in->seg >= 0 ? in->seg : def_seg];
    return m;
}

static inline I8086_HOT uint16_t rm_rd(i8086_t *c, const modrm_t *m, int w)
{
    return m->is_reg ? get_reg(c, m->rm, w) : mrd(c, m->seg, m->off, w);
}

static inline I8086_HOT void rm_wr(i8086_t *c, const modrm_t *m, int w, uint16_t v)
{
    if (m->is_reg)
        set_reg(c, m->rm, w, v);
    else
        mwr(c, m->seg, m->off, w, v);
}

/* Second word of a memory operand: the segment half of a far pointer. */
static inline I8086_HOT uint16_t rm_rd_hi(i8086_t *c, const modrm_t *m)
{
    return rd16(c, m->seg, (uint16_t)(m->off + 2));
}

/* ---- ALU ------------------------------------------------------------------ */

static inline I8086_HOT int parity_even(unsigned v)
{
    v = (v ^ (v >> 4)) & 0xFu;
    return !((0x6996u >> v) & 1u);
}

static I8086_HOT void set_szp(i8086_t *c, unsigned res, int w)
{
    unsigned f = c->flags & ~(F_SF | F_ZF | F_PF);
    res &= w ? 0xFFFFu : 0xFFu;
    if (res == 0)
        f |= F_ZF;
    if (res & (w ? 0x8000u : 0x80u))
        f |= F_SF;
    if (parity_even(res & 0xFFu))
        f |= F_PF;
    c->flags = (uint16_t)f;
}

/* One function for all eight ALU operations, so the flags live in one place. */
static I8086_HOT uint16_t alu(i8086_t *c, int op, unsigned a, unsigned b, int w)
{
    unsigned mask = w ? 0xFFFFu : 0xFFu;
    unsigned sign = w ? 0x8000u : 0x80u;
    unsigned cin = 0, res;
    unsigned f = c->flags & ~(F_CF | F_PF | F_AF | F_ZF | F_SF | F_OF);

    a &= mask;
    b &= mask;
    switch (op) {
    case ALU_ADC:
        cin = c->flags & F_CF;
        /* fall through */
    case ALU_ADD:
        res = a + b + cin;
        if (res > mask)
            f |= F_CF;
        if ((a ^ res) & (b ^ res) & sign)
            f |= F_OF;
        if ((a ^ b ^ res) & 0x10u)
            f |= F_AF;
        break;
    case ALU_SBB:
        cin = c->flags & F_CF;
        /* fall through */
    case ALU_SUB:
    case ALU_CMP:
        res = a - b - cin;
        if (b + cin > a)
            f |= F_CF;
        if ((a ^ b) & (a ^ res) & sign)
            f |= F_OF;
        if ((a ^ b ^ res) & 0x10u)
            f |= F_AF;
        break;
    case ALU_OR:  res = a | b; break;
    case ALU_AND: res = a & b; break;
    default:      res = a ^ b; break;
    }
    c->flags = (uint16_t)f;
    set_szp(c, res, w);
    return (uint16_t)(res & mask);
}

/* INC/DEC: ADD/SUB 1 that leaves CF alone. */
static I8086_HOT uint16_t incdec(i8086_t *c, uint16_t v, int dec, int w)
{
    unsigned cf = c->flags & F_CF;
    uint16_t r = alu(c, dec ? ALU_SUB : ALU_ADD, v, 1, w);
    c->flags = (uint16_t)((c->flags & ~F_CF) | cf);
    return r;
}

/* Condition codes 0-15, as in Jcc (70-7F). Odd codes are the negation. */
static I8086_HOT int cond(const i8086_t *c, int cc)
{
    unsigned f = c->flags;
    int lt = !(f & F_SF) != !(f & F_OF);
    int r;

    switch (cc >> 1) {
    case 0:  r = (f & F_OF) != 0; break;          /* JO  / JNO */
    case 1:  r = (f & F_CF) != 0; break;          /* JB  / JAE */
    case 2:  r = (f & F_ZF) != 0; break;          /* JZ  / JNZ */
    case 3:  r = (f & (F_CF | F_ZF)) != 0; break; /* JBE / JA  */
    case 4:  r = (f & F_SF) != 0; break;          /* JS  / JNS */
    case 5:  r = (f & F_PF) != 0; break;          /* JP  / JNP */
    case 6:  r = lt; break;                       /* JL  / JGE */
    default: r = lt || (f & F_ZF); break;         /* JLE / JG  */
    }
    return r ^ (cc & 1);
}

/* ---- interrupts ----------------------------------------------------------- */

I8086_HOT void i8086_interrupt(i8086_t *c, uint8_t n)
{
    push16(c, flags_image(c));
    push16(c, c->s[SEG_CS]);
    push16(c, c->ip);
    c->flags = (uint16_t)(c->flags & ~(F_IF | F_TF));
    c->ip = rd16(c, 0, (uint16_t)(n * 4));
    c->s[SEG_CS] = rd16(c, 0, (uint16_t)(n * 4 + 2));
    c->halted = 0;
}

/* 186 exceptions that point back at the instruction (prefixes included). */
static I8086_HOT int fault(i8086_t *c, const insn_t *in, uint8_t n)
{
    c->ip = in->start_ip;
    i8086_interrupt(c, n);
    return 0;
}

/* 186: undefined opcode. */
static I8086_HOT int ud(i8086_t *c, const insn_t *in)
{
    return fault(c, in, 6);
}

/* ---- instruction groups --------------------------------------------------- */

/* 00-3F, forms 0-5: Eb,Gb  Ev,Gv  Gb,Eb  Gv,Ev  AL,Ib  AX,Iv */
static I8086_HOT int op_alu(i8086_t *c, const insn_t *in, int aop, int form)
{
    int w = form & 1;
    uint16_t res;

    if (form >= 4) {
        uint16_t imm = w ? fetch16(c) : fetch8(c);
        res = alu(c, aop, get_reg(c, REG_AX, w), imm, w);
        if (aop != ALU_CMP)
            set_reg(c, REG_AX, w, res);
    } else {
        modrm_t m = decode_modrm(c, in);
        uint16_t rmv = rm_rd(c, &m, w);
        uint16_t regv = get_reg(c, m.reg, w);
        if (form & 2) {
            res = alu(c, aop, regv, rmv, w);
            if (aop != ALU_CMP)
                set_reg(c, m.reg, w, res);
        } else {
            res = alu(c, aop, rmv, regv, w);
            if (aop != ALU_CMP)
                rm_wr(c, &m, w, res);
        }
    }
    return 0;
}

/* A4-A7, AA-AF, and on the 186 6C-6F (INS/OUTS).
 * With REP the whole loop runs in this step, unless the machine
 * raises irq_pending: then IP goes back to the prefix so the IRQ can be taken
 * and the instruction resumes afterwards, as on real hardware. */
static I8086_HOT int op_string(i8086_t *c, const insn_t *in, uint8_t op)
{
    int w = op & 1;
    uint16_t d = (uint16_t)((c->flags & F_DF) ? -(1 + w) : (1 + w));
    uint16_t src = data_seg(c, in);   /* DS:SI can be overridden, ES:DI cannot */
    int is_cmp = (op & 0xF6) == 0xA6; /* CMPS A6/A7, SCAS AE/AF */

    if (in->rep && c->r[REG_CX] == 0)
        return 0;
    for (;;) {
        switch (op & 0xFE) {
        case 0xA4: /* MOVS */
            mwr(c, c->s[SEG_ES], c->r[REG_DI], w, mrd(c, src, c->r[REG_SI], w));
            c->r[REG_SI] = (uint16_t)(c->r[REG_SI] + d);
            c->r[REG_DI] = (uint16_t)(c->r[REG_DI] + d);
            break;
        case 0xA6: { /* CMPS */
            uint16_t a = mrd(c, src, c->r[REG_SI], w);
            uint16_t b = mrd(c, c->s[SEG_ES], c->r[REG_DI], w);
            alu(c, ALU_CMP, a, b, w);
            c->r[REG_SI] = (uint16_t)(c->r[REG_SI] + d);
            c->r[REG_DI] = (uint16_t)(c->r[REG_DI] + d);
            break;
        }
        case 0xAA: /* STOS */
            mwr(c, c->s[SEG_ES], c->r[REG_DI], w, get_reg(c, REG_AX, w));
            c->r[REG_DI] = (uint16_t)(c->r[REG_DI] + d);
            break;
        case 0xAC: /* LODS */
            set_reg(c, REG_AX, w, mrd(c, src, c->r[REG_SI], w));
            c->r[REG_SI] = (uint16_t)(c->r[REG_SI] + d);
            break;
        case 0x6C: /* INS (186) */
            mwr(c, c->s[SEG_ES], c->r[REG_DI], w, io_in(c, c->r[REG_DX], w));
            c->r[REG_DI] = (uint16_t)(c->r[REG_DI] + d);
            break;
        case 0x6E: /* OUTS (186) */
            io_out(c, c->r[REG_DX], w, mrd(c, src, c->r[REG_SI], w));
            c->r[REG_SI] = (uint16_t)(c->r[REG_SI] + d);
            break;
        default:   /* AE: SCAS */
            alu(c, ALU_CMP, get_reg(c, REG_AX, w), mrd(c, c->s[SEG_ES], c->r[REG_DI], w), w);
            c->r[REG_DI] = (uint16_t)(c->r[REG_DI] + d);
            break;
        }
        if (!in->rep)
            return 0;
        if (--c->r[REG_CX] == 0)
            return 0;
        if (is_cmp && (in->rep == 0xF3) != ((c->flags & F_ZF) != 0))
            return 0;   /* REPE stops on ZF=0, REPNE on ZF=1 */
        if (c->irq_pending) {
            c->ip = in->start_ip;
            return 0;
        }
    }
}

/* D0-D3: ROL ROR RCL RCR SHL SHR SETMO SAR, by 1 or by CL; on the 186 also
 * C0/C1: by imm8. The 8088 microcode shifts one bit per iteration and updates
 * the flags each time, so looping here gives the real CPU's flags for every
 * count, including the officially undefined OF of multi-bit shifts. The 8086
 * does not mask the count, so CL = 200 really loops 200 times; the 186 masks
 * it to 5 bits. */
static I8086_HOT int op_shift(i8086_t *c, const insn_t *in, uint8_t op)
{
    int w = op & 1;
    modrm_t m = decode_modrm(c, in);
    unsigned v = rm_rd(c, &m, w);
    unsigned count = (op < 0xD0) ? fetch8(c) : (op & 2) ? (c->r[REG_CX] & 0xFFu) : 1u;
    unsigned msb = w ? 0x8000u : 0x80u;
    unsigned mask = w ? 0xFFFFu : 0xFFu;
    unsigned f = c->flags;

    if (c->model >= I8086_MODEL_80186)
        count &= 0x1Fu;
    if (count == 0)
        return 0;
    while (count--) {
        unsigned old = v, cf, of;
        switch (m.reg) {
        case 0: /* ROL */
            cf = (old & msb) != 0;
            v = ((old << 1) | cf) & mask;
            of = ((v & msb) != 0) ^ cf;
            break;
        case 1: /* ROR */
            cf = old & 1u;
            v = (old >> 1) | (cf ? msb : 0u);
            of = ((v ^ (v << 1)) & msb) != 0;
            break;
        case 2: /* RCL */
            cf = (old & msb) != 0;
            v = ((old << 1) | (f & F_CF)) & mask;
            of = ((v & msb) != 0) ^ cf;
            break;
        case 3: /* RCR */
            cf = old & 1u;
            v = (old >> 1) | ((f & F_CF) ? msb : 0u);
            of = ((v ^ (v << 1)) & msb) != 0;
            break;
        case 4: /* SHL */
            cf = (old & msb) != 0;
            v = (old << 1) & mask;
            of = ((v & msb) != 0) ^ cf;
            break;
        case 5: /* SHR */
            cf = old & 1u;
            v = old >> 1;
            of = (old & msb) != 0;
            break;
        case 6: /* undocumented. 8088: SETMO, operand = all ones. 186: SHL,
                 * as on the 286 (the reference the 186 mode is tested with) */
            if (c->model >= I8086_MODEL_80186) {
                cf = (old & msb) != 0;
                v = (old << 1) & mask;
                of = ((v & msb) != 0) ^ cf;
            } else {
                cf = 0;
                v = mask;
                of = 0;
            }
            break;
        default: /* SAR */
            cf = old & 1u;
            v = (old >> 1) | (old & msb);
            of = 0;
            break;
        }
        f = (f & ~(F_CF | F_OF)) | cf | (of ? F_OF : 0u);
    }
    c->flags = (uint16_t)f;
    if (m.reg >= 4) { /* shifts also set SF ZF PF; rotates leave them alone */
        c->flags = (uint16_t)(c->flags & ~F_AF);
        set_szp(c, v, w);
    }
    rm_wr(c, &m, w, (uint16_t)v);
    return 0;
}

/* Divide error: INT 0. On the 8088 the pushed IP points past the DIV. */
static I8086_HOT int div_error(i8086_t *c)
{
    i8086_interrupt(c, 0);
    return 0;
}

/*
 * CORD, the 8086 microcode's division loop, step by step. Programs can see
 * the flags it leaves behind (the divide-error interrupt pushes them), so it
 * is modelled at microcode level rather than with C's '/'. Algorithm from
 * Ken Shirriff's reverse engineering of the 8086 divide microcode, as also
 * modelled by the MartyPC emulator that recorded SingleStepTests.
 *
 * Divides tmpa:tmpc (two n-bit halves) by tmpb. Returns -1 on overflow
 * (tmpa >= tmpb, which includes a zero divisor). Otherwise returns 0 with
 * *quot = the quotient's ones' complement (as the microcode keeps it),
 * *rem = remainder, *carry = top bit of *quot (POSTIDIV's overflow test).
 */
static I8086_HOT int cord(i8086_t *c, unsigned tmpa, unsigned tmpb, unsigned tmpc, int w,
                unsigned *quot, unsigned *rem, int *carry)
{
    unsigned mask = w ? 0xFFFFu : 0xFFu, msb = w ? 0x8000u : 0x80u;
    int n = w ? 16 : 8;
    int cy;

    alu(c, ALU_SUB, tmpa, tmpb, w); /* SUBT: compare, flags written */
    cy = (c->flags & F_CF) != 0;
    if (!cy)
        return -1;
    while (n--) {
        int out = (tmpc & msb) != 0; /* RCL tmpc, then RCL tmpa */
        tmpc = ((tmpc << 1) | (unsigned)cy) & mask;
        cy = out;
        out = (tmpa & msb) != 0;
        tmpa = ((tmpa << 1) | (unsigned)cy) & mask;
        cy = out;
        if (cy) { /* a 1 shifted out: subtract without comparing */
            cy = 0;
            tmpa = (tmpa - tmpb) & mask;
        } else {  /* compare (flags written), subtract if no borrow */
            alu(c, ALU_SUB, tmpa, tmpb, w);
            cy = (c->flags & F_CF) != 0;
            if (!cy)
                tmpa = (tmpa - tmpb) & mask;
        }
    }
    tmpc = ((tmpc << 1) | (unsigned)cy) & mask; /* RCL tmpc */
    cy = (tmpc & msb) != 0;                     /* RCL tmpc, result discarded */
    set_flag(c, F_CF, cy);
    *quot = tmpc;
    *rem = tmpa;
    *carry = cy;
    return 0;
}

/* F6/F7 reg 4-7. Quirks of the 8086 microcode that software can observe:
 *  - a REP prefix negates the result of IMUL and the quotient of IDIV
 *    (8088 model only);
 *  - IDIV can only produce quotients -127..127 (-32767..32767): the most
 *    negative value raises a divide error, unlike on the 286 and later. */
static I8086_HOT int op_muldiv(i8086_t *c, const insn_t *in, int op, int w, uint16_t src)
{
    int negate = in->rep != 0 && c->model == I8086_MODEL_8088;

    switch (op) {
    case 4: { /* MUL */
        uint32_t r = w ? (uint32_t)c->r[REG_AX] * src
                       : (uint32_t)(c->r[REG_AX] & 0xFFu) * src;
        uint32_t hi = w ? r >> 16 : (r >> 8) & 0xFFu;
        if (w)
            c->r[REG_DX] = (uint16_t)(r >> 16);
        c->r[REG_AX] = (uint16_t)r;
        set_flag(c, F_CF | F_OF, hi != 0);
        return 0;
    }
    case 5: { /* IMUL */
        int32_t r = w ? (int32_t)(int16_t)c->r[REG_AX] * (int16_t)src
                      : (int32_t)(int8_t)c->r[REG_AX] * (int8_t)src;
        int fits;
        if (negate)
            r = -r;
        fits = w ? (r == (int16_t)r) : (r == (int8_t)r);
        if (w)
            c->r[REG_DX] = (uint16_t)((uint32_t)r >> 16);
        c->r[REG_AX] = (uint16_t)r;
        set_flag(c, F_CF | F_OF, !fits);
        return 0;
    }
    default: { /* DIV (6), IDIV (7): dividend DX:AX or AH:AL */
        unsigned mask = w ? 0xFFFFu : 0xFFu, msb = w ? 0x8000u : 0x80u;
        unsigned hi = w ? c->r[REG_DX] : (unsigned)(c->r[REG_AX] >> 8);
        unsigned lo = w ? c->r[REG_AX] : (unsigned)(c->r[REG_AX] & 0xFFu);
        unsigned orig_hi = hi, div = src, quot, rem;
        int carry;

        if (op == 7) { /* PREIDIV: divide magnitudes; F1 (negate) tracks the sign */
            if (hi & msb) {
                hi = (lo ? ~hi : 0u - hi) & mask;
                lo = (0u - lo) & mask;
                negate = !negate;
            }
            if (div & msb) {
                div = (0u - div) & mask;
                negate = !negate;
            }
        }
        if (cord(c, hi, div, lo, w, &quot, &rem, &carry))
            return div_error(c);
        if (op == 7) { /* POSTIDIV */
            if (!carry)
                return div_error(c); /* quotient >= 0x80 / 0x8000 */
            if (orig_hi & msb)
                rem = (0u - rem) & mask; /* remainder takes the dividend's sign */
            quot = negate ? (quot + 1u) & mask : ~quot & mask;
            set_flag(c, F_CF | F_OF, 0);
        } else {
            quot = ~quot & mask;
        }
        if (w) {
            c->r[REG_AX] = (uint16_t)quot;
            c->r[REG_DX] = (uint16_t)rem;
        } else {
            c->r[REG_AX] = (uint16_t)(quot | rem << 8);
        }
        return 0;
    }
    }
}

/* F6/F7: TEST NOT NEG MUL IMUL DIV IDIV */
static I8086_HOT int op_grp3(i8086_t *c, const insn_t *in, int w)
{
    modrm_t m = decode_modrm(c, in);
    uint16_t v = rm_rd(c, &m, w);

    switch (m.reg) {
    case 0:
    case 1: /* TEST (reg 1 is an 8086 alias) */
        alu(c, ALU_AND, v, w ? fetch16(c) : fetch8(c), w);
        return 0;
    case 2: /* NOT: no flags */
        rm_wr(c, &m, w, (uint16_t)~v);
        return 0;
    case 3: /* NEG: 0 - v, CF = (v != 0) */
        rm_wr(c, &m, w, alu(c, ALU_SUB, 0, v, w));
        return 0;
    default:
        return op_muldiv(c, in, m.reg, w, v);
    }
}

/* 27 2F 37 3F: DAA DAS AAA AAS. */
static I8086_HOT int op_bcd(i8086_t *c, uint8_t op)
{
    unsigned al = c->r[REG_AX] & 0xFFu, old_al = al;
    unsigned old_cf = c->flags & F_CF, old_af = c->flags & F_AF;
    int low_fix = (al & 0x0Fu) > 9 || old_af;

    if (op == 0x27 || op == 0x2F) { /* DAA / DAS */
        /* On the 8086 the high-digit test is AL > 9F when AF was set, else AL > 99. */
        int high_fix = old_al > (old_af ? 0x9Fu : 0x99u) || old_cf;
        int sub = op == 0x2F;
        if (low_fix)
            al = sub ? al - 0x06u : al + 0x06u;
        if (high_fix)
            al = sub ? al - 0x60u : al + 0x60u;
        set_flag(c, F_AF, low_fix);
        set_flag(c, F_CF, high_fix);
        set_reg(c, REG_AL, 0, (uint16_t)al);
        set_szp(c, al, 0);
    } else { /* AAA / AAS: the 8086 adjusts AL and AH separately (no carry from AL into AH) */
        unsigned ah = c->r[REG_AX] >> 8;
        if (low_fix) {
            al = op == 0x37 ? al + 6u : al - 6u;
            ah = op == 0x37 ? ah + 1u : ah - 1u;
        }
        set_flag(c, F_AF | F_CF, low_fix);
        c->r[REG_AX] = (uint16_t)(((ah & 0xFFu) << 8) | (al & 0x0Fu));
    }
    return 0;
}

/* FE: INC/DEC Eb.  FF: INC DEC CALL CALLF JMP JMPF PUSH Ev.
 * FE /2-/7 are undefined and not covered by the test suite; they run here as
 * the FF forms with a byte operand (high byte FF), which is unverified. */
static I8086_HOT int op_grp45(i8086_t *c, const insn_t *in, int w)
{
    modrm_t m = decode_modrm(c, in);
    uint16_t v, seg;

    if (m.reg < 2) {
        rm_wr(c, &m, w, incdec(c, rm_rd(c, &m, w), m.reg, w));
        return 0;
    }
    if (m.reg == 7 && c->model >= I8086_MODEL_80186)
        return ud(c, in);
    switch (m.reg) {
    case 2: /* CALL near indirect */
        v = w ? rm_rd(c, &m, 1) : (uint16_t)(0xFF00u | rm_rd(c, &m, 0));
        push16(c, c->ip);
        c->ip = v;
        return 0;
    case 3: /* CALL far indirect */
        v = w ? rm_rd(c, &m, 1) : (uint16_t)(0xFF00u | rm_rd(c, &m, 0));
        seg = rm_rd_hi(c, &m);
        push16(c, c->s[SEG_CS]);
        push16(c, c->ip);
        c->ip = v;
        c->s[SEG_CS] = seg;
        return 0;
    case 4: /* JMP near indirect */
        c->ip = w ? rm_rd(c, &m, 1) : (uint16_t)(0xFF00u | rm_rd(c, &m, 0));
        return 0;
    case 5: /* JMP far indirect */
        v = w ? rm_rd(c, &m, 1) : (uint16_t)(0xFF00u | rm_rd(c, &m, 0));
        c->s[SEG_CS] = rm_rd_hi(c, &m);
        c->ip = v;
        return 0;
    default: /* 6 PUSH, 7 alias. PUSH SP pushes the already-decremented SP. */
        c->r[REG_SP] = (uint16_t)(c->r[REG_SP] - 2);
        v = w ? rm_rd(c, &m, 1) : (uint16_t)(0xFF00u | rm_rd(c, &m, 0));
        wr16(c, c->s[SEG_SS], c->r[REG_SP], v);
        return 0;
    }
}

/* 186: 60-6F. PUSHA POPA BOUND (63-67 undefined) PUSH IMUL PUSH IMUL INS OUTS */
static I8086_HOT int op_186(i8086_t *c, const insn_t *in, uint8_t op)
{
    modrm_t m;
    int i;

    switch (op) {
    case 0x60: { /* PUSHA: SP is stored as it was before the first push */
        uint16_t sp = c->r[REG_SP];
        for (i = REG_AX; i <= REG_DI; i++)
            push16(c, i == REG_SP ? sp : c->r[i]);
        return 0;
    }
    case 0x61: /* POPA: the stored SP is skipped */
        for (i = REG_DI; i >= REG_AX; i--) {
            uint16_t v = pop16(c);
            if (i != REG_SP)
                c->r[i] = v;
        }
        return 0;
    case 0x62: { /* BOUND Gv, Md: INT 5 unless lower <= index <= upper (signed) */
        int16_t idx, lo, hi;
        m = decode_modrm(c, in);
        if (m.is_reg)
            return ud(c, in);
        idx = (int16_t)c->r[m.reg];
        lo = (int16_t)rm_rd(c, &m, 1);
        hi = (int16_t)rm_rd_hi(c, &m);
        if (idx < lo || idx > hi)
            return fault(c, in, 5);
        return 0;
    }
    case 0x68: /* PUSH imm16 */
        push16(c, fetch16(c));
        return 0;
    case 0x6A: /* PUSH imm8, sign-extended */
        push16(c, (uint16_t)(int8_t)fetch8(c));
        return 0;
    case 0x69: case 0x6B: { /* IMUL Gv, Ev, imm16 / imm8 (sign-extended) */
        int32_t r;
        int16_t a, b;
        m = decode_modrm(c, in);
        a = (int16_t)rm_rd(c, &m, 1);
        b = op == 0x69 ? (int16_t)fetch16(c) : (int16_t)(int8_t)fetch8(c);
        r = (int32_t)a * b;
        c->r[m.reg] = (uint16_t)r;
        set_flag(c, F_CF | F_OF, r != (int16_t)r);
        return 0;
    }
    case 0x6C: case 0x6D: case 0x6E: case 0x6F: /* INS / OUTS */
        return op_string(c, in, op);
    default: /* 63-67 */
        return ud(c, in);
    }
}

/* 186: C8 ENTER imm16, imm8. Builds a stack frame; levels above 0 copy the
 * enclosing frame pointers (the level is taken mod 32). */
static I8086_HOT int op_enter(i8086_t *c)
{
    uint16_t size = fetch16(c);
    unsigned level = fetch8(c) & 0x1Fu;
    uint16_t frame;

    push16(c, c->r[REG_BP]);
    frame = c->r[REG_SP];
    if (level) {
        while (--level) {
            c->r[REG_BP] = (uint16_t)(c->r[REG_BP] - 2);
            push16(c, rd16(c, c->s[SEG_SS], c->r[REG_BP]));
        }
        push16(c, frame);
    }
    c->r[REG_BP] = frame;
    c->r[REG_SP] = (uint16_t)(c->r[REG_SP] - size);
    return 0;
}

/* ---- dispatch ------------------------------------------------------------- */

static I8086_HOT int execute(i8086_t *c, const insn_t *in, uint8_t op)
{
    modrm_t m;
    uint16_t a, b, v;
    int w = op & 1;

    if (op < 0x40 && (op & 7) < 6)
        return op_alu(c, in, op >> 3, op & 7);

    switch (op) {
    case 0x06: case 0x0E: case 0x16: case 0x1E: /* PUSH sreg */
        push16(c, c->s[(op >> 3) & 3]);
        return 0;
    case 0x0F: /* POP CS on the 8086; undefined on the 186 */
        if (c->model >= I8086_MODEL_80186)
            return ud(c, in);
        /* fall through */
    case 0x07: case 0x17: case 0x1F: /* POP sreg */
        c->s[(op >> 3) & 3] = pop16(c);
        c->irq_shadow = 1;
        return 0;

    CASE16(0x40): /* INC/DEC r16 */
        c->r[op & 7] = incdec(c, c->r[op & 7], op & 8, 1);
        return 0;
    CASE8(0x50): /* PUSH r16. PUSH SP pushes the already-decremented SP. */
        c->r[REG_SP] = (uint16_t)(c->r[REG_SP] - 2);
        wr16(c, c->s[SEG_SS], c->r[REG_SP], c->r[op & 7]);
        return 0;
    CASE8(0x58): /* POP r16 */
        v = pop16(c);
        c->r[op & 7] = v;
        return 0;

    CASE16(0x60): /* 186 instructions; on the 8086 aliases of 70-7F */
        if (c->model >= I8086_MODEL_80186)
            return op_186(c, in, op);
        return execute(c, in, (uint8_t)(op + 0x10));
    CASE16(0x70): { /* Jcc rel8 */
        int8_t d = (int8_t)fetch8(c);
        if (cond(c, op & 15))
            c->ip = (uint16_t)(c->ip + d);
        return 0;
    }

    case 0x80: case 0x81: case 0x82: case 0x83: /* group 1: ALU Eb/Ev, imm */
        m = decode_modrm(c, in);
        a = rm_rd(c, &m, w);
        if (op == 0x81)
            b = fetch16(c);
        else if (op == 0x83)
            b = (uint16_t)(int8_t)fetch8(c);
        else
            b = fetch8(c);
        v = alu(c, m.reg, a, b, w);
        if (m.reg != ALU_CMP)
            rm_wr(c, &m, w, v);
        return 0;
    case 0x84: case 0x85: /* TEST */
        m = decode_modrm(c, in);
        alu(c, ALU_AND, rm_rd(c, &m, w), get_reg(c, m.reg, w), w);
        return 0;
    case 0x86: case 0x87: /* XCHG */
        m = decode_modrm(c, in);
        a = rm_rd(c, &m, w);
        rm_wr(c, &m, w, get_reg(c, m.reg, w));
        set_reg(c, m.reg, w, a);
        return 0;
    case 0x88: case 0x89: /* MOV Eb/Ev, reg */
        m = decode_modrm(c, in);
        rm_wr(c, &m, w, get_reg(c, m.reg, w));
        return 0;
    case 0x8A: case 0x8B: /* MOV reg, Eb/Ev */
        m = decode_modrm(c, in);
        set_reg(c, m.reg, w, rm_rd(c, &m, w));
        return 0;
    case 0x8C: /* MOV Ew, sreg (reg 4-7 alias 0-3 on 8086) */
        m = decode_modrm(c, in);
        rm_wr(c, &m, 1, c->s[m.reg & 3]);
        return 0;
    case 0x8D: /* LEA (the register form is undefined) */
        m = decode_modrm(c, in);
        if (!m.is_reg)
            c->r[m.reg] = m.off;
        return 0;
    case 0x8E: /* MOV sreg, Ew */
        m = decode_modrm(c, in);
        c->s[m.reg & 3] = rm_rd(c, &m, 1);
        c->irq_shadow = 1;
        return 0;
    case 0x8F: /* POP Ev */
        m = decode_modrm(c, in);
        v = pop16(c);
        rm_wr(c, &m, 1, v);
        return 0;

    CASE8(0x90): /* XCHG AX, r16 (90 = NOP) */
        v = c->r[REG_AX];
        c->r[REG_AX] = c->r[op & 7];
        c->r[op & 7] = v;
        return 0;
    case 0x98: /* CBW */
        c->r[REG_AX] = (uint16_t)(int8_t)(uint8_t)c->r[REG_AX];
        return 0;
    case 0x99: /* CWD */
        c->r[REG_DX] = (c->r[REG_AX] & 0x8000u) ? 0xFFFFu : 0u;
        return 0;
    case 0x9A: /* CALL far ptr16:16 */
        a = fetch16(c);
        b = fetch16(c);
        push16(c, c->s[SEG_CS]);
        push16(c, c->ip);
        c->ip = a;
        c->s[SEG_CS] = b;
        return 0;
    case 0x9B: /* WAIT: no FPU to wait for */
        return 0;
    case 0x9C: /* PUSHF */
        push16(c, flags_image(c));
        return 0;
    case 0x9D: /* POPF */
        c->flags = (uint16_t)((pop16(c) & F_WRITABLE) | F_FIXED_ONE);
        return 0;
    case 0x9E: /* SAHF */
        c->flags = (uint16_t)((c->flags & 0xFF00u) | (get_reg(c, REG_AH, 0) & 0xD5u) | 0x02u);
        return 0;
    case 0x9F: /* LAHF */
        set_reg(c, REG_AH, 0, (uint16_t)(flags_image(c) & 0xFFu));
        return 0;

    case 0xA0: case 0xA1: /* MOV AL/AX, [moffs] */
        a = fetch16(c);
        set_reg(c, REG_AX, w, mrd(c, data_seg(c, in), a, w));
        return 0;
    case 0xA2: case 0xA3: /* MOV [moffs], AL/AX */
        a = fetch16(c);
        mwr(c, data_seg(c, in), a, w, get_reg(c, REG_AX, w));
        return 0;
    case 0xA4: case 0xA5: case 0xA6: case 0xA7:
    case 0xAA: case 0xAB: case 0xAC: case 0xAD: case 0xAE: case 0xAF:
        return op_string(c, in, op);
    case 0xA8: case 0xA9: /* TEST AL/AX, imm */
        b = w ? fetch16(c) : fetch8(c);
        alu(c, ALU_AND, get_reg(c, REG_AX, w), b, w);
        return 0;
    CASE8(0xB0): /* MOV r8, imm8 */
        set_reg(c, op & 7, 0, fetch8(c));
        return 0;
    CASE8(0xB8): /* MOV r16, imm16 */
        c->r[op & 7] = fetch16(c);
        return 0;

    case 0xC0: case 0xC1: /* 186: shift Eb/Ev, imm8. 8086: aliases of C2/C3 */
        if (c->model >= I8086_MODEL_80186)
            return op_shift(c, in, op);
        return execute(c, in, (uint8_t)(op + 2));
    case 0xC2: /* RET imm16 */
        a = fetch16(c);
        c->ip = pop16(c);
        c->r[REG_SP] = (uint16_t)(c->r[REG_SP] + a);
        return 0;
    case 0xC3: /* RET */
        c->ip = pop16(c);
        return 0;
    case 0xC4: case 0xC5: /* LES / LDS (the register form is undefined) */
        m = decode_modrm(c, in);
        a = rm_rd(c, &m, 1);
        c->s[op == 0xC4 ? SEG_ES : SEG_DS] = rm_rd_hi(c, &m);
        c->r[m.reg] = a;
        return 0;
    case 0xC6: case 0xC7: /* MOV Eb/Ev, imm */
        m = decode_modrm(c, in);
        v = w ? fetch16(c) : fetch8(c);
        rm_wr(c, &m, w, v);
        return 0;
    case 0xC8: case 0xC9: /* 186: ENTER / LEAVE. 8086: aliases of CA/CB */
        if (c->model < I8086_MODEL_80186)
            return execute(c, in, (uint8_t)(op + 2));
        if (op == 0xC8)
            return op_enter(c);
        c->r[REG_SP] = c->r[REG_BP]; /* LEAVE */
        c->r[REG_BP] = pop16(c);
        return 0;
    case 0xCA: /* RETF imm16 */
        a = fetch16(c);
        c->ip = pop16(c);
        c->s[SEG_CS] = pop16(c);
        c->r[REG_SP] = (uint16_t)(c->r[REG_SP] + a);
        return 0;
    case 0xCB: /* RETF */
        c->ip = pop16(c);
        c->s[SEG_CS] = pop16(c);
        return 0;
    case 0xCC: /* INT3 */
        i8086_interrupt(c, 3);
        return 0;
    case 0xCD: /* INT imm8 */
        i8086_interrupt(c, fetch8(c));
        return 0;
    case 0xCE: /* INTO */
        if (c->flags & F_OF)
            i8086_interrupt(c, 4);
        return 0;
    case 0xCF: /* IRET */
        c->ip = pop16(c);
        c->s[SEG_CS] = pop16(c);
        c->flags = (uint16_t)((pop16(c) & F_WRITABLE) | F_FIXED_ONE);
        return 0;

    case 0xD0: case 0xD1: case 0xD2: case 0xD3: /* shifts and rotates */
        return op_shift(c, in, op);
    case 0xD4: { /* AAM imm8: AH = AL / base, AL = AL % base, via CORD */
        unsigned quot, rem;
        int carry;
        b = fetch8(c);
        if (cord(c, 0, b, get_reg(c, REG_AL, 0), 0, &quot, &rem, &carry))
            return div_error(c); /* base 0: flags are those of 0 - 0 */
        c->r[REG_AX] = (uint16_t)(((~quot & 0xFFu) << 8) | rem);
        set_flag(c, F_CF | F_AF | F_OF, 0);
        set_szp(c, rem, 0);
        return 0;
    }
    case 0xD5: /* AAD imm8: AL = AL + AH * base, AH = 0 */
        b = fetch8(c);
        a = (uint16_t)((get_reg(c, REG_AL, 0) + get_reg(c, REG_AH, 0) * b) & 0xFFu);
        c->r[REG_AX] = a;
        set_szp(c, a, 0);
        return 0;
    case 0xD6: /* SALC (undocumented): AL = CF ? FF : 00 */
        set_reg(c, REG_AL, 0, (c->flags & F_CF) ? 0xFFu : 0u);
        return 0;
    case 0xD7: /* XLAT */
        set_reg(c, REG_AL, 0, rd8(c, data_seg(c, in),
                                  (uint16_t)(c->r[REG_BX] + get_reg(c, REG_AL, 0))));
        return 0;
    CASE8(0xD8): /* ESC: no FPU attached, just consume the operand */
        decode_modrm(c, in);
        return 0;

    case 0xE0: case 0xE1: case 0xE2: { /* LOOPNE LOOPE LOOP */
        int8_t d = (int8_t)fetch8(c);
        int zf = (c->flags & F_ZF) != 0;
        c->r[REG_CX]--;
        if (c->r[REG_CX] != 0 && (op == 0xE2 || zf == (op == 0xE1)))
            c->ip = (uint16_t)(c->ip + d);
        return 0;
    }
    case 0xE3: { /* JCXZ */
        int8_t d = (int8_t)fetch8(c);
        if (c->r[REG_CX] == 0)
            c->ip = (uint16_t)(c->ip + d);
        return 0;
    }
    case 0xE4: case 0xE5: /* IN AL/AX, imm8 */
        a = fetch8(c);
        set_reg(c, REG_AX, w, io_in(c, a, w));
        return 0;
    case 0xE6: case 0xE7: /* OUT imm8, AL/AX */
        a = fetch8(c);
        io_out(c, a, w, c->r[REG_AX]);
        return 0;
    case 0xE8: /* CALL rel16 */
        a = fetch16(c);
        push16(c, c->ip);
        c->ip = (uint16_t)(c->ip + a);
        return 0;
    case 0xE9: /* JMP rel16 */
        a = fetch16(c);
        c->ip = (uint16_t)(c->ip + a);
        return 0;
    case 0xEA: /* JMP far ptr16:16 */
        a = fetch16(c);
        b = fetch16(c);
        c->ip = a;
        c->s[SEG_CS] = b;
        return 0;
    case 0xEB: { /* JMP rel8 */
        int8_t d = (int8_t)fetch8(c);
        c->ip = (uint16_t)(c->ip + d);
        return 0;
    }
    case 0xEC: case 0xED: /* IN AL/AX, DX */
        set_reg(c, REG_AX, w, io_in(c, c->r[REG_DX], w));
        return 0;
    case 0xEE: case 0xEF: /* OUT DX, AL/AX */
        io_out(c, c->r[REG_DX], w, c->r[REG_AX]);
        return 0;

    case 0xF1: /* only reaches here on the 186 (an alias of LOCK on the 8086) */
        return ud(c, in);
    case 0xF4: /* HLT: the machine wakes us with an interrupt */
        c->halted = 1;
        return 0;
    case 0xF5: set_flag(c, F_CF, !(c->flags & F_CF)); return 0; /* CMC */
    case 0xF6: case 0xF7: return op_grp3(c, in, w);
    case 0xF8: set_flag(c, F_CF, 0); return 0;                  /* CLC */
    case 0xF9: set_flag(c, F_CF, 1); return 0;                  /* STC */
    case 0xFA: set_flag(c, F_IF, 0); return 0;                  /* CLI */
    case 0xFB: set_flag(c, F_IF, 1); c->irq_shadow = 1; return 0; /* STI */
    case 0xFC: set_flag(c, F_DF, 0); return 0;                  /* CLD */
    case 0xFD: set_flag(c, F_DF, 1); return 0;                  /* STD */
    case 0xFE: case 0xFF: return op_grp45(c, in, w);

    case 0x27: case 0x2F: case 0x37: case 0x3F: /* DAA DAS AAA AAS */
        return op_bcd(c, op);

    default: /* not reached: every opcode is handled above */
        return I8086_UNIMPLEMENTED;
    }
}

/* ---- public API ----------------------------------------------------------- */

void i8086_init(i8086_t *c, i8086_bus_t *bus)
{
    memset(c, 0, sizeof *c);
    c->bus = bus;
    i8086_reset(c);
}

void i8086_reset(i8086_t *c)
{
    memset(c->r, 0, sizeof c->r);
    memset(c->s, 0, sizeof c->s);
    c->s[SEG_CS] = 0xFFFF;
    c->ip = 0;
    c->flags = F_FIXED_ONE;
    c->halted = 0;
    c->irq_shadow = 0;
}

I8086_HOT int i8086_step(i8086_t *c)
{
    insn_t in;
    uint8_t op;
    int r;
    unsigned trap = c->flags & F_TF;

    c->bus_count = 0;
    c->irq_shadow = 0;
    if (c->halted)
        return 4; /* idle until the machine delivers an interrupt */

    /* Prefixes belong to the instruction: collect them here, in one step. */
    in.seg = -1;
    in.rep = 0;
    in.start_ip = c->ip;
    for (;;) {
        op = fetch8(c);
        if ((op & 0xE7u) == 0x26u)      /* 26 2E 36 3E */
            in.seg = (op >> 3) & 3;
        else if ((op & 0xFEu) == 0xF2u) /* F2 REPNE, F3 REP/REPE */
            in.rep = op;
        else if (op != 0xF0u && (op != 0xF1u || c->model != I8086_MODEL_8088))
            break;                      /* F0 LOCK (and F1 on the 8086): ignored */
    }
    c->last_op = op;

    r = execute(c, &in, op);
    if (r < 0) {
        c->ip = in.start_ip;
        return r;
    }
    if (trap)
        i8086_interrupt(c, 1); /* single-step */
    /* The 8088 is bus-bound: ~4 clocks per bus access is a usable estimate
     * until per-instruction timings are added. */
    return (int)(4 * c->bus_count + 2);
}
