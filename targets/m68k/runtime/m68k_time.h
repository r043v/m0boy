/* 68000 instruction times, from the MC68000 user's manual (section 8):
 * m68k_cycles() is everything an opcode costs that the opcode alone
 * decides, effective-address times included.  What depends on data adds to
 * it where it is known: a branch taken or not (m68k_branch_*), a DBcc
 * outcome, Scc true, a shift by a register count, MOVEM's register count,
 * MULU/MULS bits and DIVU/DIVS steps (m68k_mul/div_cycles).
 *
 * Pure C, no state: the interpreter (m68k_interp.h) charges these at run
 * time and the 68000 -> C emitter (recompiler/src/cpu/m68k) folds
 * the same values into generated code, so both count the same cycles. */
#ifndef M0BOY_M68K_TIME_H
#define M0BOY_M68K_TIME_H
#include <stdint.h>

/* Effective-address calculation and operand fetch (table 8-1); `lng` for
 * a long operand.  Modes 7.0-7.4: abs.w, abs.l, d16(PC), d8(PC,Xn), #imm. */
static inline unsigned m68k_ea(unsigned mode, unsigned reg, int lng) {
    static const uint8_t t[12] = {0, 0, 4, 4, 6, 8, 10, 8, 12, 8, 10, 4};
    const unsigned i = mode < 7u ? mode : 7u + reg;
    if (i > 11u) return 0;
    return t[i] + (lng && i >= 2u ? 4u : 0u);
}
/* The destination half of MOVE: no predecrement penalty. */
static inline unsigned m68k_move_dst(unsigned mode, unsigned reg, int lng) {
    if (mode <= 1u) return 0;
    return (mode == 4u ? 4u : m68k_ea(mode, reg, 0)) + (lng ? 4u : 0u);
}
/* Control addressing (JMP/JSR/LEA/PEA/MOVEM): index 0 (An) .. 6 d8(PC,Xn). */
static inline int m68k_control(unsigned mode, unsigned reg) {
    if (mode == 2u) return 0;
    if (mode == 5u) return 1;
    if (mode == 6u) return 2;
    if (mode == 7u && reg <= 3u) return 3 + (int)reg;
    return -1;
}
static inline int m68k_is_imm(unsigned mode, unsigned reg) { return mode == 7u && reg == 4u; }

/* Whether the MC68000 has an instruction behind `op` (M68000 Programmer's
 * Reference Manual: the encodings and the addressing categories of each).
 * The rest, ILLEGAL ($4AFC) and lines A and F included, is an exception:
 * 68010 and 68020 additions too. */
static inline int m68k_legal(uint16_t op) {
    /* Sets of effective addresses, a bit per index: modes 0..6, then 7.0..7.4. */
    enum { ANY = 0xfff, DATA = 0xffd, ALTERABLE = 0x1ff, DATA_ALT = 0x1fd, MEMORY_ALT = 0x1fc,
           CONTROL = 0x7e4, MOVEM_TO_MEMORY = 0x1f4, MOVEM_TO_REGISTERS = 0x7ec };
    const unsigned top = op >> 12, mode = (op >> 3) & 7u, reg = op & 7u, size = (op >> 6) & 3u, opmode = (op >> 6) & 7u;
    const unsigned index = mode < 7u ? mode : 7u + reg;
    const unsigned ea = index < 12u ? 1u << index : 0u;     /* 0: no such address */
    switch (top) {
    case 0:
        if (op & 0x0100u) return mode == 1u || (ea & (size ? DATA_ALT : DATA));       /* MOVEP; bit Dn */
        if ((op & 0x0f00u) == 0x0800u) return ea & (size ? DATA_ALT : DATA & ~0x800); /* bit #n */
        if ((op & 0x0e00u) == 0x0e00u || size == 3u) return 0;
        if ((op & 0x00bfu) == 0x003cu) {                                              /* ORI/ANDI/EORI to CCR/SR */
            const unsigned kind = (op >> 9) & 7u;
            return kind == 0u || kind == 1u || kind == 5u;
        }
        return ea & DATA_ALT;
    case 1: case 2: case 3: {
        const unsigned dmode = opmode, dreg = (op >> 9) & 7u;
        if (!(ea & (top == 1u ? ANY & ~2 : ANY))) return 0;
        if (dmode == 1u) return top != 1u;
        return dmode < 7u || dreg < 2u;
    }
    case 4:
        if (op & 0x0100u) return opmode == 6u ? ea & DATA : opmode == 7u ? ea & CONTROL : 0;   /* CHK, LEA */
        switch ((op >> 8) & 15u) {
        case 0: return ea & DATA_ALT;                                   /* NEGX, MOVE from SR */
        case 2: return size != 3u && (ea & DATA_ALT);                   /* CLR */
        case 4: case 6: return ea & (size == 3u ? DATA : DATA_ALT);     /* NEG, NOT, MOVE to CCR/SR */
        case 8:
            if (size == 0u) return ea & DATA_ALT;                       /* NBCD */
            if (mode == 0u) return 1;                                   /* SWAP, EXT */
            return ea & (size == 1u ? CONTROL : MOVEM_TO_MEMORY);       /* PEA, MOVEM */
        case 10: return ea & DATA_ALT;                                  /* TST, TAS */
        case 12: return size >= 2u && (ea & MOVEM_TO_REGISTERS);
        case 14:
            if (size >= 2u) return ea & CONTROL;                        /* JSR, JMP */
            if (size == 0u) return 0;
            if (mode <= 5u) return 1;                                   /* TRAP, LINK, UNLK, MOVE USP */
            return op >= 0x4e70u && op <= 0x4e77u && op != 0x4e74u;
        default: return 0;
        }
    case 5:
        if (size == 3u) return mode == 1u || (ea & DATA_ALT);           /* DBcc, Scc */
        return ea & (size == 0u ? DATA_ALT : ALTERABLE);
    case 6: return 1;
    case 7: return !(op & 0x0100u);
    case 8: case 12:
        if (size == 3u) return ea & DATA;                               /* DIV, MUL */
        if (opmode < 4u) return ea & DATA;
        if (mode <= 1u)                                                 /* SBCD/ABCD, EXG */
            return opmode == 4u || (top == 12u && (opmode == 5u || (opmode == 6u && mode == 1u)));
        return ea & MEMORY_ALT;
    case 9: case 11: case 13:
        if (size == 3u) return ea & ANY;                                /* SUBA, CMPA, ADDA */
        if (opmode < 4u) return ea & (size == 0u ? ANY & ~2 : ANY);
        if (mode == 1u) return 1;                                       /* SUBX/ADDX -(An), CMPM */
        return mode == 0u || (ea & MEMORY_ALT);                         /* SUBX/ADDX Dn, EOR Dn, the rest */
    case 14:
        return size != 3u || (!(op & 0x0800u) && (ea & MEMORY_ALT));
    default: return 0;
    }
}

/* The supervisor's instructions: in user mode each is a privilege violation (vector 8).  MOVE from SR is not
 * one on the MC68000. */
static inline int m68k_privileged(uint16_t op) {
    return (op & 0xf1ffu) == 0x007cu                       /* ORI/ANDI/EORI to SR */
        || (op & 0xffc0u) == 0x46c0u                       /* MOVE to SR */
        || op == 0x4e70u || op == 0x4e72u || op == 0x4e73u /* RESET, STOP, RTE */
        || (op & 0xfff0u) == 0x4e60u;                      /* MOVE USP */
}

static inline unsigned m68k_cycles(uint16_t op) {
    const unsigned top = op >> 12, mode = (op >> 3) & 7u, reg = op & 7u;
    const unsigned size = (op >> 6) & 3u, lng = size == 2u;
    switch (top) {
    case 1: case 2: case 3: {
        const int l = top == 2u;
        return 4u + m68k_ea(mode, reg, l) + m68k_move_dst((op >> 6) & 7u, (op >> 9) & 7u, l);
    }
    case 7: return 4;
    case 6: {
        const unsigned cc = (op >> 8) & 15u;
        if (cc == 0u) return 10;
        if (cc == 1u) return 18;
        return (op & 255u) ? 8u : 12u;          /* not taken; taken: m68k_branch_taken */
    }
    case 5:
        if (size == 3u) {
            if (mode == 1u) return 12;            /* DBcc with cc true */
            return mode == 0u ? 4u : 8u + m68k_ea(mode, reg, 0);   /* Scc false (Dn) */
        }
        if (mode == 1u) return 8;                 /* ADDQ/SUBQ to An (word too: whole register; Starscream charges 4 for word) */
        if (mode == 0u) return lng ? 8u : 4u;
        return (lng ? 12u : 8u) + m68k_ea(mode, reg, lng);
    case 0: {
        if ((op & 0x0100u) || (op & 0x0f00u) == 0x0800u) {
            if ((op & 0x0138u) == 0x0108u) return (op & 0x0040u) ? 24u : 16u;   /* MOVEP: long = bit 6 */
            const unsigned kind = (op >> 6) & 3u, dynamic = !!(op & 0x0100u);
            if (mode == 0u) {
                unsigned cycles = kind == 2u ? 8u : 6u;
#ifdef M68K_FIXED_BIT_TIME
                /* Neo Geo reference uses the documented fixed Dn timings. */
                if (kind) cycles += 2;
#endif
                return cycles + (dynamic ? 0u : 4u);
            }
            if (dynamic && !kind && m68k_is_imm(mode, reg)) return 10u;   /* BTST Dn,#imm */
            return (kind == 0u ? 4u : 8u) + (dynamic ? 0u : 4u) + m68k_ea(mode, reg, 0);
        }
        if ((op & 0x00ffu) == 0x003cu || (op & 0x00ffu) == 0x007cu) return 20;   /* to CCR/SR */
        const unsigned kind = (op >> 9) & 7u;
        if (kind == 6u)                              /* CMPI */
            return mode == 0u ? (lng ? 14u : 8u) : (lng ? 12u : 8u) + m68k_ea(mode, reg, lng);
        if (mode == 0u) return lng ? 16u : 8u;
        return (lng ? 20u : 12u) + m68k_ea(mode, reg, lng);
    }
    case 4: {
        switch (op) {
        case 0x4e70: return 132;                     /* RESET */
        case 0x4e71: return 4;
        case 0x4e72: return 4;                       /* STOP */
        case 0x4e73: return 20;                      /* RTE */
        case 0x4e75: return 16;
        case 0x4e76: return 4;                       /* TRAPV not taken */
        case 0x4e77: return 20;                      /* RTR */
        default: break;
        }
        if ((op & 0xfff0u) == 0x4e40u) return 34;    /* TRAP */
        if ((op & 0xfff8u) == 0x4e50u) return 16;    /* LINK */
        if ((op & 0xfff8u) == 0x4e58u) return 12;    /* UNLK */
        if ((op & 0xfff0u) == 0x4e60u) return 4;     /* MOVE USP */
        const int ctl = m68k_control(mode, reg);
        if ((op & 0xffc0u) == 0x4e80u) { static const uint8_t t[7] = {16, 18, 22, 18, 20, 18, 22}; return ctl < 0 ? 4u : t[ctl]; }
        if ((op & 0xffc0u) == 0x4ec0u) { static const uint8_t t[7] = {8, 10, 14, 10, 12, 10, 14}; return ctl < 0 ? 4u : t[ctl]; }
        if ((op & 0xf1c0u) == 0x41c0u) { static const uint8_t t[7] = {4, 8, 12, 8, 12, 8, 12}; return ctl < 0 ? 4u : t[ctl]; }
        if ((op & 0xf1c0u) == 0x4180u) return 10u + m68k_ea(mode, reg, 0);    /* CHK */
        if ((op & 0xfff8u) == 0x4840u) return 4;     /* SWAP */
        if ((op & 0xffc0u) == 0x4840u) { static const uint8_t t[7] = {12, 16, 20, 16, 20, 16, 20}; return ctl < 0 ? 4u : t[ctl]; }
        if ((op & 0xffb8u) == 0x4880u) return 4;     /* EXT */
        if ((op & 0xfb80u) == 0x4880u) {             /* MOVEM: + 4 or 8 per register */
            static const uint8_t t[7] = {0, 4, 6, 4, 8, 4, 6};
            if (mode == 3u || mode == 4u) return (op & 0x0400u) ? 12u : 8u;
            return ((op & 0x0400u) ? 12u : 8u) + (ctl < 0 ? 0u : t[ctl]);
        }
        if ((op & 0xffc0u) == 0x40c0u) return mode == 0u ? 6u : 8u + m68k_ea(mode, reg, 0);   /* from SR */
        if ((op & 0xffc0u) == 0x44c0u || (op & 0xffc0u) == 0x46c0u) return 12u + m68k_ea(mode, reg, 0);
        if ((op & 0xffc0u) == 0x4800u) return mode == 0u ? 6u : 8u + m68k_ea(mode, reg, 0);   /* NBCD */
        if ((op & 0xffc0u) == 0x4ac0u) return mode == 0u ? 4u : 10u + m68k_ea(mode, reg, 0);  /* TAS */
        if ((op & 0xff00u) == 0x4a00u) return 4u + m68k_ea(mode, reg, lng);                 /* TST */
        /* NEGX, CLR, NEG, NOT */
        if (mode == 0u) return lng ? 6u : 4u;
        return (lng ? 12u : 8u) + m68k_ea(mode, reg, lng);
    }
    case 8: case 9: case 11: case 12: case 13: {
        const unsigned opmode = (op >> 6) & 7u;
        const int l = opmode == 2u || opmode == 6u || opmode == 7u;
        if ((top == 9u || top == 11u || top == 13u) && (opmode == 3u || opmode == 7u)) {
            if (top == 11u) return 6u + m68k_ea(mode, reg, opmode == 7u);    /* CMPA */
            if (opmode == 3u) return 8u + m68k_ea(mode, reg, 0);             /* ADDA.W/SUBA.W */
            return (mode <= 1u || m68k_is_imm(mode, reg) ? 8u : 6u) + m68k_ea(mode, reg, 1);
        }
        if ((top == 8u || top == 12u) && (opmode == 3u || opmode == 7u))
            return (top == 12u ? 38u : 0u) + m68k_ea(mode, reg, 0);          /* MUL / DIV: + data */
        if ((top == 8u || top == 12u) && opmode == 4u && mode <= 1u) return mode ? 18u : 6u;  /* ABCD/SBCD */
        if (top == 12u && (op & 0x0130u) == 0x0100u && (opmode == 5u || opmode == 6u)) return 6;  /* EXG */
        if ((top == 9u || top == 13u) && opmode >= 4u && mode <= 1u)            /* ADDX/SUBX */
            return mode ? (l ? 30u : 18u) : (l ? 8u : 4u);
        if (top == 11u && opmode >= 4u && mode == 1u) return l ? 20u : 12u;    /* CMPM */
        if (top == 11u && opmode >= 4u)                                          /* EOR */
            return mode == 0u ? (l ? 8u : 4u) : (l ? 12u : 8u) + m68k_ea(mode, reg, l);
        if (top == 11u) return (l ? 6u : 4u) + m68k_ea(mode, reg, l);        /* CMP */
        if (opmode <= 2u)                                                        /* <ea>,Dn */
            return (l ? (mode <= 1u || m68k_is_imm(mode, reg) ? 8u : 6u) : 4u) + m68k_ea(mode, reg, l);
        return (l ? 12u : 8u) + m68k_ea(mode, reg, l);                       /* Dn,<ea> */
    }
    case 14:
        if (size == 3u) return 8u + m68k_ea(mode, reg, 0);                   /* memory, one bit */
        if (op & 0x0020u) return lng ? 8u : 6u;                                 /* + 2 per count */
        return (lng ? 8u : 6u) + 2u * ((((op >> 9) & 7u) - 1u) & 7u) + 2u;
    default:
        return 34;                                   /* line A/F exceptions, as any illegal one */
    }
}

/* Only the opcode, immediate extensions and first word of the EA read
 * precede the exception. Undo the normal instruction cost already charged. */
static inline unsigned m68k_operand_fault_extra(uint16_t op, unsigned size) {
    const unsigned immediate = (op >> 12) == 0u ? (size == 4u ? 8u : 4u) : 0u;
    return 54u + immediate + m68k_ea((op >> 3) & 7u, op & 7u, 0) - m68k_cycles(op);
}

/* Bcc taken instead of not: .b 10 rather than 8, .w 10 rather than 12. */
static inline int m68k_branch_taken(uint16_t op) { return (op & 255u) ? 2 : -2; }
/* DBcc with cc false: -2 when it loops (10), +2 when the count expires (14). */
enum { M68K_DBCC_LOOP = -2, M68K_DBCC_EXPIRED = 2, M68K_SCC_TRUE_DN = 2 };
/* Extra clocks on top of the shared 38-cycle base: the MC68000 multiplies in
 * microcode, 2 clocks per step of the algorithm.  MULU steps on each 1 bit of
 * the source; MULS (Booth) on each 01/10 pair of the 17-bit source<<1. */
static inline unsigned m68k_mulu_cycles(uint16_t src) {
    unsigned n = 0;
    for (; src; src &= (uint16_t)(src - 1u)) ++n;
    return 2u * n;
}
static inline unsigned m68k_muls_cycles(uint16_t src) {
    unsigned n = 0, x = (unsigned)src << 1;
    for (unsigned i = 0; i < 16u; ++i, x >>= 1) n += ((x ^ (x >> 1)) & 1u);
    return 2u * n;
}
/* DIVU/DIVS steps (Jorge Cwik's derivation of the microcode); overflow
 * included, divide by zero excluded (a trap). */
static inline unsigned m68k_divu_cycles(uint32_t dividend, uint16_t divisor) {
    if ((dividend >> 16) >= divisor) return 10;
    unsigned mcycles = 38;
    const uint32_t hdivisor = (uint32_t)divisor << 16;
    for (int i = 0; i < 15; ++i) {
        const uint32_t temp = dividend;
        dividend <<= 1;
        if (temp & 0x80000000u) dividend -= hdivisor;
        else {
            mcycles += 2;
            if (dividend >= hdivisor) { dividend -= hdivisor; --mcycles; }
        }
    }
    return mcycles * 2u;
}
static inline unsigned m68k_divs_cycles(int32_t dividend, int16_t divisor) {
    unsigned mcycles = 6;
    if (dividend < 0) ++mcycles;
    const uint32_t ad = dividend < 0 ? 0u - (uint32_t)dividend : (uint32_t)dividend;
    const uint32_t ads = divisor < 0 ? (uint32_t)(-(int32_t)divisor) : (uint32_t)divisor;
    if ((ad >> 16) >= ads) return (mcycles + 2u) * 2u;
    uint32_t aquot = ad / ads;
    mcycles += 55;
    if (divisor >= 0) { if (dividend >= 0) --mcycles; else ++mcycles; }
    for (int i = 0; i < 15; ++i) { if (!(aquot & 0x8000u)) ++mcycles; aquot <<= 1; }
    return mcycles * 2u;
}

/* Share the absolute test and short Bcc decoder with the static analyser.
 * The caller decides whether the branch closes a loop on stable RAM. */
typedef struct { uint32_t address, target; unsigned width; } M68kIdleTest;
static inline unsigned m68k_idle_test(const uint8_t *rom, uint32_t size, uint32_t pc, M68kIdleTest *test) {
    if ((pc & 1u) || pc > size || size - pc < 10u) return 0;
    const uint16_t op = (uint16_t)(rom[pc] << 8 | rom[pc + 1u]);
    const unsigned mode = (op >> 3) & 7u, reg = op & 7u, sz = (op >> 6) & 3u;
    if (mode != 7u || reg > 1u) return 0;
    unsigned len, at;
    if ((op & 0xff00u) == 0x4a00u && sz != 3u) { len = 2; at = pc + 2u; }
    else if ((op & 0xfffeu) == 0x0838u) { len = 4; at = pc + 4u; }
    else if ((op & 0xff00u) == 0x0c00u && sz != 3u) { len = sz == 2u ? 6u : 4u; at = pc + len; }
    else return 0;
    if (size - at < 6u) return 0;
    uint32_t addr;
    if (reg == 0u) { addr = (uint32_t)(int32_t)(int16_t)(rom[at] << 8 | rom[at + 1u]); len += 2u; }
    else { addr = (uint32_t)rom[at] << 24 | (uint32_t)rom[at + 1u] << 16 | (uint32_t)rom[at + 2u] << 8 | rom[at + 3u]; len += 4u; }
    const uint32_t b = pc + len;
    if (b + 2u > size) return 0;
    const uint16_t bop = (uint16_t)(rom[b] << 8 | rom[b + 1u]);
    if ((bop & 0xf000u) != 0x6000u || ((bop >> 8) & 15u) < 2u || !(bop & 255u)) return 0;
    test->target = b + 2u + (uint32_t)(int32_t)(int8_t)bop;
    test->address = addr & 0xffffffu;
    test->width = (op >> 8) == 8u ? 1u : 1u << sz;
    return len;
}

/* Interrupts can only change the watched RAM between slices. */
static inline unsigned m68k_idle_loop(const uint8_t *rom, uint32_t size, uint32_t ram, uint32_t pc) {
    M68kIdleTest test;
    const unsigned len = m68k_idle_test(rom, size, pc, &test);
    return len && test.address >= ram && test.target == pc ? len : 0u;
}

#endif
