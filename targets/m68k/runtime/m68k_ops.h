/* 68000 semantics shared by the interpreter (m68k_interp.h) and the C the
 * recompiler generates: flags, shifts, BCD, the status register, exceptions.
 * The machine's header comes first: it gives the bus (m68k_cpu.h).  Each
 * helper takes the operand size as a parameter; generated code passes a
 * constant and the compiler folds the rest away. */
#ifndef M0BOY_M68K_OPS_H
#define M0BOY_M68K_OPS_H
#include "m68k_time.h"
#include "m68k_trace.h"

#ifndef M68K_READ_WAIT
#define M68K_READ_WAIT(m) 0u
#endif
#ifndef M68K_OP_TIME
#define M68K_OP_TIME(op) m68k_cycles(op)
#endif
#ifndef M68K_MULU_TIME
#define M68K_MULU_TIME(m, src) m68k_mulu_cycles(src)
#endif
#ifndef M68K_MULS_TIME
#define M68K_MULS_TIME(m, src) m68k_muls_cycles(src)
#endif
#ifndef M68K_DIVU_TIME
#define M68K_DIVU_TIME(m, dividend, src) m68k_divu_cycles(dividend, src)
#endif
#ifndef M68K_DIVS_TIME
#define M68K_DIVS_TIME(m, dividend, src) m68k_divs_cycles(dividend, src)
#endif
#ifndef M68K_BIT_TIME
#ifdef M68K_FIXED_BIT_TIME
#define M68K_BIT_TIME(bit) ((void)(bit), 0u)
#else
#define M68K_BIT_TIME(bit) (((bit) & 31u) >= 16u ? 2u : 0u)
#endif
#endif

enum { M68K_X = 16, M68K_N = 8, M68K_Z = 4, M68K_V = 2, M68K_C = 1, M68K_S = 0x2000 };

static inline void m68k_spend(M68kMachine *m, unsigned cycles) { m->cycles += cycles; m->frame_cycles += cycles; }
static inline uint32_t m68k_mask(unsigned size) { return size == 1u ? 0xffu : size == 2u ? 0xffffu : 0xffffffffu; }
static inline uint32_t m68k_sign(unsigned size) { return size == 1u ? 0x80u : size == 2u ? 0x8000u : 0x80000000u; }
static inline uint32_t m68k_sext(uint32_t v, unsigned size) {
    return size == 1u ? (uint32_t)(int32_t)(int8_t)v : size == 2u ? (uint32_t)(int32_t)(int16_t)v : v;
}

/* ---- Bus: longs and the forms that take a size -------------------------- */
#ifndef M68K_BUS_LONG
static inline uint32_t m68k_rd32(M68kMachine *m, uint32_t a) {
    const uint32_t hi = m68k_rd16(m, a);
    return hi << 16 | m68k_rd16(m, a + 2u);
}
static inline void m68k_wr32(M68kMachine *m, uint32_t a, uint32_t v) {
    m68k_wr16(m, a, (uint16_t)(v >> 16));
    if (!m->fault) m68k_wr16(m, a + 2u, (uint16_t)v);
}
#endif
static inline uint32_t m68k_rd(M68kMachine *m, uint32_t a, unsigned size) {
    return size == 1u ? m68k_rd8(m, a) : size == 2u ? m68k_rd16(m, a) : m68k_rd32(m, a);
}
static inline void m68k_wr(M68kMachine *m, uint32_t a, unsigned size, uint32_t v) {
    if (size == 1u) m68k_wr8(m, a, (uint8_t)v);
    else if (size == 2u) m68k_wr16(m, a, (uint16_t)v);
    else m68k_wr32(m, a, v);
}
/* Data register write of the low `size` bytes. */
static inline void m68k_write_low(uint32_t *dst, uint32_t v, unsigned size) {
    *dst = (*dst & ~m68k_mask(size)) | (v & m68k_mask(size));
}
static inline void m68k_setd(M68kMachine *m, unsigned r, uint32_t v, unsigned size) {
    m68k_write_low(&m->d[r], v, size);
}

/* ---- Flags ------------------------------------------------------------ */
/* The _sr forms take the status register by address: a compiled region keeps it in a local, so the host compiler
 * drops the flags that nothing reads (they are only computed on the way out of the region). */
static inline void m68k_logic_sr(uint16_t *sr, uint32_t v, unsigned size) {
    v &= m68k_mask(size);
    *sr = (uint16_t)((*sr & ~(M68K_N | M68K_Z | M68K_V | M68K_C)) | (v ? 0 : M68K_Z) | (v & m68k_sign(size) ? M68K_N : 0));
}
static inline uint32_t m68k_add_sr(uint16_t *sr, uint32_t a, uint32_t b, unsigned size) {
    const uint32_t ms = m68k_mask(size), bit = m68k_sign(size);
    a &= ms; b &= ms;
    const uint32_t r = (a + b) & ms;
    const unsigned carry = (uint64_t)a + b > ms, overflow = (~(a ^ b) & (a ^ r) & bit) != 0;
    *sr = (uint16_t)((*sr & ~(M68K_X | M68K_N | M68K_Z | M68K_V | M68K_C)) | (r ? 0 : M68K_Z) | (r & bit ? M68K_N : 0) |
                       (overflow ? M68K_V : 0) | (carry ? M68K_C | M68K_X : 0));
    return r;
}
static inline uint32_t m68k_sub_sr(uint16_t *sr, uint32_t a, uint32_t b, unsigned size) {
    const uint32_t ms = m68k_mask(size), bit = m68k_sign(size);
    a &= ms; b &= ms;
    const uint32_t r = (a - b) & ms;
    const unsigned borrow = b > a, overflow = ((a ^ b) & (a ^ r) & bit) != 0;
    *sr = (uint16_t)((*sr & ~(M68K_X | M68K_N | M68K_Z | M68K_V | M68K_C)) | (r ? 0 : M68K_Z) | (r & bit ? M68K_N : 0) |
                       (overflow ? M68K_V : 0) | (borrow ? M68K_C | M68K_X : 0));
    return r;
}
static inline void m68k_cmp_sr(uint16_t *sr, uint32_t a, uint32_t b, unsigned size) {
    const uint16_t x = *sr & M68K_X;
    m68k_sub_sr(sr, a, b, size);
    *sr = (uint16_t)((*sr & ~M68K_X) | x);
}
/* ADDX/SUBX/NEGX: X in, Z only ever cleared. */
static inline uint32_t m68k_addx_sr(uint16_t *sr, uint32_t a, uint32_t b, unsigned size) {
    const uint32_t ms = m68k_mask(size), bit = m68k_sign(size), x = !!(*sr & M68K_X);
    a &= ms; b &= ms;
    const uint32_t r = (a + b + x) & ms;
    const unsigned carry = (uint64_t)a + b + x > ms, overflow = (~(a ^ b) & (a ^ r) & bit) != 0;
    *sr = (uint16_t)((*sr & ~(M68K_X | M68K_N | M68K_V | M68K_C) & (r ? ~M68K_Z : 0xffffu)) | (r & bit ? M68K_N : 0) |
                       (overflow ? M68K_V : 0) | (carry ? M68K_C | M68K_X : 0));
    return r;
}
static inline uint32_t m68k_subx_sr(uint16_t *sr, uint32_t a, uint32_t b, unsigned size) {
    const uint32_t ms = m68k_mask(size), bit = m68k_sign(size), x = !!(*sr & M68K_X);
    a &= ms; b &= ms;
    const uint32_t r = (a - b - x) & ms;
    const unsigned borrow = (uint64_t)b + x > a, overflow = ((a ^ b) & (a ^ r) & bit) != 0;
    *sr = (uint16_t)((*sr & ~(M68K_X | M68K_N | M68K_V | M68K_C) & (r ? ~M68K_Z : 0xffffu)) | (r & bit ? M68K_N : 0) |
                       (overflow ? M68K_V : 0) | (borrow ? M68K_C | M68K_X : 0));
    return r;
}
/* BCD, the documented flags (N and V follow the result as most cores do). */
static inline uint8_t m68k_abcd_sr(uint16_t *sr, uint8_t a, uint8_t b) {
    const unsigned x = !!(*sr & M68K_X);
    unsigned lo = (a & 15u) + (b & 15u) + x, r = (a & 0xf0u) + (b & 0xf0u);
    if (lo > 9u) lo += 6u;
    r += lo;
    const unsigned carry = r > 0x99u;
    if (carry) r += 0x60u;
    r &= 0xffu;
    *sr = (uint16_t)((*sr & ~(M68K_X | M68K_C | M68K_N | M68K_V) & (r ? ~M68K_Z : 0xffffu)) | (carry ? M68K_X | M68K_C : 0) |
                       (r & 0x80u ? M68K_N : 0));
    return (uint8_t)r;
}
static inline uint8_t m68k_sbcd_sr(uint16_t *sr, uint8_t a, uint8_t b) {
    const unsigned x = !!(*sr & M68K_X);
    int lo = (int)(a & 15u) - (int)(b & 15u) - (int)x, r = (int)(a & 0xf0u) - (int)(b & 0xf0u);
    if (lo < 0) lo -= 6;
    r += lo;
    const unsigned borrow = r < 0;
    if (borrow) r -= 0x60;
    r &= 0xff;
    *sr = (uint16_t)((*sr & ~(M68K_X | M68K_C | M68K_N | M68K_V) & (r ? ~M68K_Z : 0xffffu)) | (borrow ? M68K_X | M68K_C : 0) |
                       (r & 0x80 ? M68K_N : 0));
    return (uint8_t)r;
}
static inline int m68k_cc_sr(uint16_t sr, unsigned cc) {
    const unsigned n = !!(sr & M68K_N), z = !!(sr & M68K_Z), v = !!(sr & M68K_V), c = !!(sr & M68K_C);
    switch (cc & 15u) {
    case 0: return 1;
    case 1: return 0;
    case 2: return !c && !z;
    case 3: return c || z;
    case 4: return !c;
    case 5: return c;
    case 6: return !z;
    case 7: return z;
    case 8: return !v;
    case 9: return v;
    case 10: return !n;
    case 11: return n;
    case 12: return n == v;
    case 13: return n != v;
    case 14: return !z && n == v;
    default: return z || n != v;
    }
}
/* ASd/LSd/ROXd/ROd (type 0..3) by `count`; ASL sets V when the sign changes. */
static inline __attribute__((always_inline)) uint32_t m68k_shift_sr(uint16_t *sr, unsigned type, int left, uint32_t v, unsigned count, unsigned size) {
    const uint32_t ms = m68k_mask(size), bit = m68k_sign(size);
    const unsigned bits = size * 8u;
    unsigned last = type == 2u ? !!(*sr & M68K_X) : 0u, overflow = 0, x = !!(*sr & M68K_X);
    v &= ms;
    if (type != 2u && __builtin_constant_p(count) && count >= 1u && count <= 8u) {
        /* immediate counts: 1..8, never more than the operand's bits */
        if (type == 3u) {
            const unsigned k = count & (bits - 1u);
            if (k) v = (left ? v << k | v >> (bits - k) : v >> k | v << (bits - k)) & ms;
            last = left ? v & 1u : !!(v & bit);
        } else if (left) {
            last = v >> (bits - count) & 1u;
            if (type == 0u) {                       /* V: the bits that pass through the sign differ */
                const uint32_t top = count < bits ? ms & ~(ms >> (count + 1u)) : ms;
                overflow = count < bits ? (v & top) != 0 && (v & top) != top : v != 0;
            }
            v = (uint32_t)((uint64_t)v << count) & ms;
        } else {
            last = v >> (count - 1u) & 1u;
            v = type == 0u ? (uint32_t)((int32_t)m68k_sext(v, size) >> count) & ms : (uint32_t)((uint64_t)v >> count);
        }
    } else
    for (unsigned i = 0; i < count; ++i) {
        const unsigned out = left ? !!(v & bit) : (v & 1u);
        uint32_t next = left ? v << 1 : v >> 1;
        if (type == 0u && !left) next |= v & bit;
        if (type == 2u) { next |= left ? x : x << (bits - 1u); x = out; }
        if (type == 3u) next |= left ? out : (uint32_t)out << (bits - 1u);
        next &= ms;
        if (type == 0u && left && ((next ^ v) & bit)) overflow = 1;
        v = next;
        last = out;
    }
    uint16_t f = (uint16_t)(*sr & ~(M68K_N | M68K_Z | M68K_V | M68K_C));
    f |= (v ? 0 : M68K_Z) | (v & bit ? M68K_N : 0) | (overflow ? M68K_V : 0);
    if (type == 2u) f = (uint16_t)((f & ~M68K_X) | (x ? M68K_X | M68K_C : 0));
    else if (count) {
        f |= last ? M68K_C : 0;
        if (type != 3u) f = (uint16_t)((f & ~M68K_X) | (last ? M68K_X : 0));
    }
    *sr = f;
    return v;
}

/* The same on the machine's status register. */
static inline void m68k_logic(M68kMachine *m, uint32_t v, unsigned size) { m68k_logic_sr(&m->sr, v, size); }
static inline uint32_t m68k_add(M68kMachine *m, uint32_t a, uint32_t b, unsigned size) { return m68k_add_sr(&m->sr, a, b, size); }
static inline uint32_t m68k_sub(M68kMachine *m, uint32_t a, uint32_t b, unsigned size) { return m68k_sub_sr(&m->sr, a, b, size); }
static inline void m68k_cmp(M68kMachine *m, uint32_t a, uint32_t b, unsigned size) { m68k_cmp_sr(&m->sr, a, b, size); }
static inline uint32_t m68k_addx(M68kMachine *m, uint32_t a, uint32_t b, unsigned size) { return m68k_addx_sr(&m->sr, a, b, size); }
static inline uint32_t m68k_subx(M68kMachine *m, uint32_t a, uint32_t b, unsigned size) { return m68k_subx_sr(&m->sr, a, b, size); }
static inline uint8_t m68k_abcd(M68kMachine *m, uint8_t a, uint8_t b) { return m68k_abcd_sr(&m->sr, a, b); }
static inline uint8_t m68k_sbcd(M68kMachine *m, uint8_t a, uint8_t b) { return m68k_sbcd_sr(&m->sr, a, b); }
static inline int m68k_cc(const M68kMachine *m, unsigned cc) { return m68k_cc_sr(m->sr, cc); }
static inline uint32_t m68k_shift(M68kMachine *m, unsigned type, int left, uint32_t v, unsigned count, unsigned size) {
    return m68k_shift_sr(&m->sr, type, left, v, count, size);
}

/* ---- Status register, stack, exceptions ------------------------------- */
/* Any change of SR ends the generated region: the dispatcher looks at the
 * interrupt mask again before the next instruction (the interpreter does
 * so after each one anyway). */
static inline void m68k_set_sr(M68kMachine *m, uint16_t v) {
    v &= 0xa71fu;
    if ((v ^ m->sr) & M68K_S) { const uint32_t t = m->a[7]; m->a[7] = m->usp; m->usp = t; }
    m->sr = v;
    m->slice_limit = 0;
}
static inline void m68k_push16(M68kMachine *m, uint16_t v) { m->a[7] -= 2u; m68k_wr16(m, m->a[7], v); }
static inline void m68k_push32(M68kMachine *m, uint32_t v) { m->a[7] -= 4u; m68k_wr32(m, m->a[7], v); }
static inline uint16_t m68k_pop16(M68kMachine *m) { const uint16_t v = m68k_rd16(m, m->a[7]); m->a[7] += 2u; return v; }
static inline uint32_t m68k_pop32(M68kMachine *m) { const uint32_t v = m68k_rd32(m, m->a[7]); m->a[7] += 4u; return v; }
/* Exception: supervisor mode, PC and SR stacked, the vector loaded.  `pc`
 * is the address stacked (the next instruction for traps). */
static inline void m68k_exception(M68kMachine *m, unsigned vector, uint32_t pc) {
    const uint16_t old = m->sr;
    m68k_set_sr(m, (uint16_t)((old | M68K_S) & ~0x8000u));
    m68k_push32(m, pc);
    m68k_push16(m, old);
    m->pc = m68k_rd32(m, vector * 4u);
}

/* An interrupt taken between two instructions, autovectored.  Its reads beyond
 * the vector's two (refill of the prefetch queue, one discarded) wait too. */
static inline void m68k_interrupt(M68kMachine *m, unsigned level) {
    m68k_spend(m, 44);
    const uint16_t old = m->sr;
    m68k_set_sr(m, (uint16_t)(((old | M68K_S) & ~0x8000u & 0xf8ffu) | (level << 8)));
    m68k_push32(m, m->pc);
    m68k_push16(m, old);
    m->pc = m68k_rd32(m, (24u + level) * 4u);
    m68k_spend(m, 3u * M68K_READ_WAIT(m));
    m->stopped = 0;
}

/* ---- Multiply and divide (with their data-dependent time) ------------- */
/* BCHG/BCLR/BSET on Dn: what the bit number adds. */
static inline unsigned m68k_bit_surcharge(uint32_t bit) { return M68K_BIT_TIME(bit); }
static inline void m68k_mulu(M68kMachine *m, unsigned reg, uint16_t src) {
    m68k_spend(m, M68K_MULU_TIME(m, src));
    m->d[reg] = (uint32_t)(uint16_t)m->d[reg] * src;
    m68k_logic(m, m->d[reg], 4);
}
static inline void m68k_muls(M68kMachine *m, unsigned reg, uint16_t src) {
    m68k_spend(m, M68K_MULS_TIME(m, src));
    m->d[reg] = (uint32_t)((int32_t)(int16_t)m->d[reg] * (int16_t)src);
    m68k_logic(m, m->d[reg], 4);
}
/* Returns 0 after a divide by zero (the exception is taken, `next` stacked). */
static inline int m68k_divu(M68kMachine *m, unsigned reg, uint16_t src, uint32_t next) {
    if (!src) { m68k_spend(m, 38); m68k_exception(m, 5, next); return 0; }
    const uint32_t dividend = m->d[reg];
    m68k_spend(m, M68K_DIVU_TIME(m, dividend, src));
    const uint32_t q = dividend / src, r = dividend % src;
    if (q > 0xffffu) m->sr = (uint16_t)((m->sr & ~M68K_C) | M68K_V | M68K_N);
    else { m->d[reg] = r << 16 | q; m68k_logic(m, q, 2); }
    return 1;
}
static inline int m68k_divs(M68kMachine *m, unsigned reg, uint16_t src, uint32_t next) {
    if (!src) { m68k_spend(m, 38); m68k_exception(m, 5, next); return 0; }
    const int32_t dividend = (int32_t)m->d[reg], divisor = (int16_t)src;
    m68k_spend(m, M68K_DIVS_TIME(m, dividend, (int16_t)divisor));
    if (dividend == INT32_MIN && divisor == -1) { m->sr = (uint16_t)((m->sr & ~M68K_C) | M68K_V | M68K_N); return 1; }
    const int32_t q = dividend / divisor, r = dividend % divisor;
    if (q < -32768 || q > 32767) m->sr = (uint16_t)((m->sr & ~M68K_C) | M68K_V | M68K_N);
    else { m->d[reg] = (uint32_t)r << 16 | (uint16_t)q; m68k_logic(m, (uint32_t)q, 2); }
    return 1;
}

#endif
