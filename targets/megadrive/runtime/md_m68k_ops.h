/* 68000 semantics shared by the interpreter (md_full_cpu.c) and the C the
 * recompiler generates (md_full_code.c): bus accesses with their RAM/ROM
 * fast paths, flags, shifts, BCD, the status register, exceptions.  Each
 * helper takes the operand size as a parameter; generated code passes a
 * constant and the compiler folds the rest away. */
#ifndef M0BOY_MD_M68K_OPS_H
#define M0BOY_MD_M68K_OPS_H
#include "md_full.h"
#include "md_m68k_time.h"
#include <stdlib.h>
#include <stdio.h>
#if defined(MD_PERF)
/* one counting of the emitted code per executed instruction (the
 * interpreter's md_full_execute already does m->instructions++): the
 * bench decompositions read instructions per frame on both paths */
#define MDSW(m) (++(m)->instructions)
#else
#define MDSW(m) ((void)0)
#endif
#ifdef MD_TRACE
#include "md_trace.h"
#define MD_T_RD(m, a, sz) do { if (md_trace.rd && !md_trace.quiet) md_trace.rd(md_trace.user, (m), (a), (sz)); } while (0)
#define MD_T_WR(m, a, sz, v) do { if (md_trace.wr) md_trace.wr(md_trace.user, (m), (a), (sz), (v)); } while (0)
#else
#define MD_T_RD(m, a, sz) ((void)0)
#define MD_T_WR(m, a, sz, v) ((void)0)
#endif

enum { MD_X = 16, MD_N = 8, MD_Z = 4, MD_V = 2, MD_C = 1, MD_S = 0x2000 };

static inline void md_spend(MdFull *m, unsigned cycles) { m->cycles += cycles; m->frame_cycles += cycles; }
static inline uint32_t md_mask(unsigned size) { return size == 1u ? 0xffu : size == 2u ? 0xffffu : 0xffffffffu; }
static inline uint32_t md_sign(unsigned size) { return size == 1u ? 0x80u : size == 2u ? 0x8000u : 0x80000000u; }
static inline uint32_t md_sext(uint32_t v, unsigned size) {
    return size == 1u ? (uint32_t)(int32_t)(int8_t)v : size == 2u ? (uint32_t)(int32_t)(int16_t)v : v;
}

/* ---- Bus: work RAM and ROM directly, the rest through md_full_bus.c -- */
static inline uint8_t md_rd8(MdFull *m, uint32_t a) {
    a &= 0xffffffu;
#ifdef MD_EXT_BUS
    if (m->ext_rd) {
        m->cycles += m->ext_rd_wait; m->frame_cycles += m->ext_rd_wait;
        if ((a >> 20) + 1u == m->win_ram_tag) return m->win_ram[a & 0xffffu];
        if (a - m->win_rom_lo < m->win_rom_len) return m->win_rom[a];
        return (uint8_t)m->ext_rd(m->ext_user, a, 1u);
    }
#endif
    MD_T_RD(m, a, 1u);
    if (m->sram_enable && a >= 0x200000u && a < 0x210000u) return m->sram[a & 0xffffu];
    if (a >= 0xff0000u) return m->ram[a & 0xffffu];
    if (a < md_rom_size) return md_rom[a];
    return md_full_read8(m, a);
}
static inline uint16_t md_rd16(MdFull *m, uint32_t a) {
    a &= 0xffffffu;
#ifdef MD_EXT_BUS
    if (m->ext_rd) {
        m->cycles += m->ext_rd_wait; m->frame_cycles += m->ext_rd_wait;
        if ((a >> 20) + 1u == m->win_ram_tag)
            return (uint16_t)(m->win_ram[a & 0xffffu] << 8 | m->win_ram[(a + 1u) & 0xffffu]);
        if (a - m->win_rom_lo < m->win_rom_len) return (uint16_t)(m->win_rom[a] << 8 | m->win_rom[a + 1u]);
        return (uint16_t)m->ext_rd(m->ext_user, a, 2u);
    }
#endif
    MD_T_RD(m, a, 2u);
    if (!(a & 1u)) {
        if (m->sram_enable && a >= 0x200000u && a < 0x20ffffu)
            return (uint16_t)(m->sram[a & 0xffffu] << 8 | m->sram[(a + 1u) & 0xffffu]);
        if (a >= 0xff0000u) return (uint16_t)(m->ram[a & 0xffffu] << 8 | m->ram[(a + 1u) & 0xffffu]);
        if (a + 1u < md_rom_size) return (uint16_t)(md_rom[a] << 8 | md_rom[a + 1u]);
    }
    return md_full_read16(m, a);
}
static inline uint32_t md_rd32(MdFull *m, uint32_t a) {
    const uint32_t hi = md_rd16(m, a);
    return hi << 16 | md_rd16(m, a + 2u);
}
static inline void md_wr8(MdFull *m, uint32_t a, uint8_t v) {
    a &= 0xffffffu;
#ifdef MD_EXT_BUS
    if (m->ext_wr) {
#ifdef MD_SOUND_NATIVE
        if (m->win_rom_w && a - m->win_rom_lo < m->win_rom_len) { m->win_rom_w[a] = v; return; }
#endif
        if ((a >> 20) + 1u == m->win_ram_tag) m->win_ram[a & 0xffffu] = v;
        else m->ext_wr(m->ext_user, a, 1u, v);
        return;
    }
#endif
    MD_T_WR(m, a, 1u, v);
    if (a >= 0xff0000u) m->ram[a & 0xffffu] = v;
    else md_full_write8(m, a, v);
}
static inline void md_wr16(MdFull *m, uint32_t a, uint16_t v) {
    a &= 0xffffffu;
#ifdef MD_EXT_BUS
    if (m->ext_wr) {
#ifdef MD_SOUND_NATIVE
        if (m->win_rom_w && a - m->win_rom_lo < m->win_rom_len) { m->win_rom_w[a] = (uint8_t)(v >> 8); m->win_rom_w[a + 1u] = (uint8_t)v; return; }
#endif
        if ((a >> 20) + 1u == m->win_ram_tag) {
            m->win_ram[a & 0xffffu] = (uint8_t)(v >> 8);
            m->win_ram[(a + 1u) & 0xffffu] = (uint8_t)v;
        } else m->ext_wr(m->ext_user, a, 2u, v);
        return;
    }
#endif
    MD_T_WR(m, a, 2u, v);
    if (a >= 0xff0000u && !(a & 1u)) { m->ram[a & 0xffffu] = (uint8_t)(v >> 8); m->ram[(a + 1u) & 0xffffu] = (uint8_t)v; }
    else md_full_write16(m, a, v);
}
static inline void md_wr32(MdFull *m, uint32_t a, uint32_t v) {
    md_wr16(m, a, (uint16_t)(v >> 16));
    if (!m->fault) md_wr16(m, a + 2u, (uint16_t)v);
}
static inline uint32_t md_rd(MdFull *m, uint32_t a, unsigned size) {
    return size == 1u ? md_rd8(m, a) : size == 2u ? md_rd16(m, a) : md_rd32(m, a);
}
static inline void md_wr(MdFull *m, uint32_t a, unsigned size, uint32_t v) {
    if (size == 1u) md_wr8(m, a, (uint8_t)v);
    else if (size == 2u) md_wr16(m, a, (uint16_t)v);
    else md_wr32(m, a, v);
}
/* Data register write of the low `size` bytes. */
static inline void md_setd(MdFull *m, unsigned r, uint32_t v, unsigned size) {
    m->d[r] = (m->d[r] & ~md_mask(size)) | (v & md_mask(size));
}

/* ---- Flags ------------------------------------------------------------ */
static inline void md_logic(MdFull *m, uint32_t v, unsigned size) {
    v &= md_mask(size);
    m->sr = (uint16_t)((m->sr & ~(MD_N | MD_Z | MD_V | MD_C)) | (v ? 0 : MD_Z) | (v & md_sign(size) ? MD_N : 0));
}
static inline uint32_t md_add(MdFull *m, uint32_t a, uint32_t b, unsigned size) {
    const uint32_t ms = md_mask(size), bit = md_sign(size);
    a &= ms; b &= ms;
    const uint32_t r = (a + b) & ms;
    const unsigned carry = (uint64_t)a + b > ms, overflow = (~(a ^ b) & (a ^ r) & bit) != 0;
    m->sr = (uint16_t)((m->sr & ~(MD_X | MD_N | MD_Z | MD_V | MD_C)) | (r ? 0 : MD_Z) | (r & bit ? MD_N : 0) |
                       (overflow ? MD_V : 0) | (carry ? MD_C | MD_X : 0));
    return r;
}
static inline uint32_t md_sub(MdFull *m, uint32_t a, uint32_t b, unsigned size) {
    const uint32_t ms = md_mask(size), bit = md_sign(size);
    a &= ms; b &= ms;
    const uint32_t r = (a - b) & ms;
    const unsigned borrow = b > a, overflow = ((a ^ b) & (a ^ r) & bit) != 0;
    m->sr = (uint16_t)((m->sr & ~(MD_X | MD_N | MD_Z | MD_V | MD_C)) | (r ? 0 : MD_Z) | (r & bit ? MD_N : 0) |
                       (overflow ? MD_V : 0) | (borrow ? MD_C | MD_X : 0));
    return r;
}
static inline void md_cmp(MdFull *m, uint32_t a, uint32_t b, unsigned size) {
    const uint16_t x = m->sr & MD_X;
    md_sub(m, a, b, size);
    m->sr = (uint16_t)((m->sr & ~MD_X) | x);
}
/* ADDX/SUBX/NEGX: X in, Z only ever cleared. */
static inline uint32_t md_addx(MdFull *m, uint32_t a, uint32_t b, unsigned size) {
    const uint32_t ms = md_mask(size), bit = md_sign(size), x = !!(m->sr & MD_X);
    a &= ms; b &= ms;
    const uint32_t r = (a + b + x) & ms;
    const unsigned carry = (uint64_t)a + b + x > ms, overflow = (~(a ^ b) & (a ^ r) & bit) != 0;
    m->sr = (uint16_t)((m->sr & ~(MD_X | MD_N | MD_V | MD_C) & (r ? ~MD_Z : 0xffffu)) | (r & bit ? MD_N : 0) |
                       (overflow ? MD_V : 0) | (carry ? MD_C | MD_X : 0));
    return r;
}
static inline uint32_t md_subx(MdFull *m, uint32_t a, uint32_t b, unsigned size) {
    const uint32_t ms = md_mask(size), bit = md_sign(size), x = !!(m->sr & MD_X);
    a &= ms; b &= ms;
    const uint32_t r = (a - b - x) & ms;
    const unsigned borrow = (uint64_t)b + x > a, overflow = ((a ^ b) & (a ^ r) & bit) != 0;
    m->sr = (uint16_t)((m->sr & ~(MD_X | MD_N | MD_V | MD_C) & (r ? ~MD_Z : 0xffffu)) | (r & bit ? MD_N : 0) |
                       (overflow ? MD_V : 0) | (borrow ? MD_C | MD_X : 0));
    return r;
}
/* BCD, the documented flags (N and V follow the result as most cores do). */
static inline uint8_t md_abcd(MdFull *m, uint8_t a, uint8_t b) {
    const unsigned x = !!(m->sr & MD_X);
    unsigned lo = (a & 15u) + (b & 15u) + x, r = (a & 0xf0u) + (b & 0xf0u);
    if (lo > 9u) lo += 6u;
    r += lo;
    const unsigned carry = r > 0x99u;
    if (carry) r += 0x60u;
    r &= 0xffu;
    m->sr = (uint16_t)((m->sr & ~(MD_X | MD_C | MD_N | MD_V) & (r ? ~MD_Z : 0xffffu)) | (carry ? MD_X | MD_C : 0) |
                       (r & 0x80u ? MD_N : 0));
    return (uint8_t)r;
}
static inline uint8_t md_sbcd(MdFull *m, uint8_t a, uint8_t b) {
    const unsigned x = !!(m->sr & MD_X);
    int lo = (int)(a & 15u) - (int)(b & 15u) - (int)x, r = (int)(a & 0xf0u) - (int)(b & 0xf0u);
    if (lo < 0) lo -= 6;
    r += lo;
    const unsigned borrow = r < 0;
    if (borrow) r -= 0x60;
    r &= 0xff;
    m->sr = (uint16_t)((m->sr & ~(MD_X | MD_C | MD_N | MD_V) & (r ? ~MD_Z : 0xffffu)) | (borrow ? MD_X | MD_C : 0) |
                       (r & 0x80 ? MD_N : 0));
    return (uint8_t)r;
}
static inline int md_cc(const MdFull *m, unsigned cc) {
    const unsigned sr = m->sr, n = !!(sr & MD_N), z = !!(sr & MD_Z), v = !!(sr & MD_V), c = !!(sr & MD_C);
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
static inline uint32_t md_shift(MdFull *m, unsigned type, int left, uint32_t v, unsigned count, unsigned size) {
    const uint32_t ms = md_mask(size), bit = md_sign(size);
    const unsigned bits = size * 8u;
    unsigned last = type == 2u ? !!(m->sr & MD_X) : 0u, overflow = 0, x = !!(m->sr & MD_X);
    v &= ms;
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
    uint16_t sr = (uint16_t)(m->sr & ~(MD_N | MD_Z | MD_V | MD_C));
    sr |= (v ? 0 : MD_Z) | (v & bit ? MD_N : 0) | (overflow ? MD_V : 0);
    if (type == 2u) sr = (uint16_t)((sr & ~MD_X) | (x ? MD_X | MD_C : 0));
    else if (count) {
        sr |= last ? MD_C : 0;
        if (type != 3u) sr = (uint16_t)((sr & ~MD_X) | (last ? MD_X : 0));
    }
    m->sr = sr;
    return v;
}

/* ---- Status register, stack, exceptions ------------------------------- */
/* Any change of SR ends the generated region: the dispatcher looks at the
 * interrupt mask again before the next instruction (the interpreter does
 * so after each one anyway). */
static inline void md_set_sr(MdFull *m, uint16_t v) {
    v &= 0xa71fu;
    if ((v ^ m->sr) & MD_S) { const uint32_t t = m->a[7]; m->a[7] = m->usp; m->usp = t; }
    m->sr = v;
    m->slice_limit = 0;
}
static inline void md_push16(MdFull *m, uint16_t v) { m->a[7] -= 2u; md_wr16(m, m->a[7], v); }
static inline void md_push32(MdFull *m, uint32_t v) { m->a[7] -= 4u; md_wr32(m, m->a[7], v); }
static inline uint16_t md_pop16(MdFull *m) { const uint16_t v = md_rd16(m, m->a[7]); m->a[7] += 2u; return v; }
static inline uint32_t md_pop32(MdFull *m) { const uint32_t v = md_rd32(m, m->a[7]); m->a[7] += 4u; return v; }
/* Exception: supervisor mode, PC and SR stacked, the vector loaded.  `pc`
 * is the address stacked (the next instruction for traps). */
static inline void md_exception(MdFull *m, unsigned vector, uint32_t pc) {
    const uint16_t old = m->sr;
    md_set_sr(m, (uint16_t)((old | MD_S) & ~0x8000u));
    md_push32(m, pc);
    md_push16(m, old);
    m->pc = md_rd32(m, vector * 4u);
}

/* ---- Multiply and divide (with their data-dependent time) ------------- */
/* Gens' Starscream core times DIVU/DIVS as constants (133 / 150 plus the effective address), overflow included. */
static inline int md_star_div(void) { static int f = -1; if (f < 0) { const char *e = getenv("DP_MD_STAR_DIV"); f = e == NULL ? 0 : (atoi(e) > 1 ? atoi(e) : 133); } return f; }   /* DP_MD_STAR_DIV=n: DIVU takes n cycles (default 133), DIVS n+17 */
/* Starscream's other fixed times that differ from the manual (opt-in, Gens compatibility):
 * BCHG/BCLR/BSET on Dn always pay the long-bit price (+2, no bit>=16 surcharge), CLR byte/word
 * to memory is 2 faster, CLR.L Dn 2 slower, TAS memory 4 slower, DBT 8, SUBQ.W #n,An 8. */
static inline int md_star_time(void) { static int f = -1; if (f < 0) f = getenv("DP_MD_STAR_TIME") != NULL; return f; }
/* md_bit_surcharge: BCHG/BCLR/BSET on Dn take 2 more cycles for bits 16-31 (interpreter and generated C). */
/* DP_MD_STAR_TIME=n (n > 1): class mask for ablation (1 BCHG/BCLR/BSET Dn, 2 CLR memory, 4 CLR.L Dn, 8 TAS memory, 16 DBT/SUBQ); 1 or any non-number keeps all. */
static inline unsigned md_star_time_mask(void) { static int f = -1; if (f < 0) { const char *e = getenv("DP_MD_STAR_TIME"); int v = e ? atoi(e) : 0; f = v > 1 ? v : 0x1f; } return (unsigned)f; }
static inline unsigned md_bit_surcharge(uint32_t bit) {
#ifdef MD_FIXED_REGISTER_BIT_TIMING
    (void)bit; return 0;
#else
    return (bit & 31u) >= 16u && !md_star_time() ? 2u : 0u;
#endif
}
static inline int md_star_addq(void) { static int f = -1; if (f < 0) { const char *e = getenv("DP_MD_STAR_ADDQ"); f = e == NULL ? 0 : (atoi(e) > 1 ? atoi(e) : 0x1fe); } return f; }   /* bit n set: ADDQ.W #n,An costs 4 (default all) */   /* ADDQ.W An: Starscream 4 (breaks Sonic 1843S at frame 168: Gens matches the hardware 8) */
static inline unsigned md_star_adjust(uint16_t op, unsigned c);
static inline unsigned md_star_adjust0(uint16_t op, unsigned c);
static inline unsigned md_star_adjust(uint16_t op, unsigned c) {   /* diagnostic: DP_MD_OPADJ=mask:val:delta (hex mask, hex val, decimal delta) */
    static int on = -1; static unsigned mk, vl; static int dl;
    if (on < 0) { const char *e = getenv("DP_MD_OPADJ"); on = 0; if (e && sscanf(e, "%x:%x:%d", &mk, &vl, &dl) == 3) on = 1; }
    c = md_star_adjust0(op, c);
    return (on && (op & mk) == vl) ? (unsigned)((int)c + dl) : c;
}
static inline unsigned md_star_adjust0(uint16_t op, unsigned c) {
    const unsigned top = op >> 12, mode = (op >> 3) & 7u, size = (op >> 6) & 3u;
    if (top == 0u && ((op & 0x0100u) || (op & 0x0f00u) == 0x0800u) && (op & 0x0138u) != 0x0108u)
        return (mode == 0u && size && (md_star_time_mask() & 1u)) ? c + 2u : c;
    if ((op & 0xff00u) == 0x4200u && size != 3u) {
        if (mode != 0u) {
            /* CLR.L (An) and CLR.L (xxx).W keep the manual time; every other CLR to memory is 2 faster
             * (measured against Gens on SoR 1845S: V-int overshoot and RAM dumps). */
            if (size == 2u && (mode == 2u || (mode == 7u && (op & 7u) == 0u))) return c;
            return (md_star_time_mask() & 2u) ? c - 2u : c;
        }
        return (size == 2u && (md_star_time_mask() & 4u)) ? c + 2u : c;
    }
    if ((op & 0xffc0u) == 0x4ac0u && mode != 0u) return (md_star_time_mask() & 8u) ? c + 4u : c;
    if (top == 5u && mode == 1u && ((md_star_addq() >> (((op >> 9) & 7u) ? ((op >> 9) & 7u) : 8u)) & 1) && (op & 0x0100u) == 0u && (size == 1u || size == 2u)) return 4u;   /* ADDQ.W/.L #n,An only (SUBQ stays 8): Starscream 4, manual 8 */
    if ((op & 0xf0f8u) == 0x50c8u && ((op >> 8) & 15u) == 0u) return (md_star_time_mask() & 16u) ? 8u : c;
    if ((op & 0xf1f8u) == 0x5148u) return (md_star_time_mask() & 16u) ? 8u : c;
    return c;
}
static inline void md_mulu(MdFull *m, unsigned reg, uint16_t src) {
    /* MAME's 68000 table charges a flat 54 clocks (38 + 16) for MULU/MULS;
     * the MC68000 charges 38 + 2n.  Recorder compatibility only. */
    md_spend(m, m->mul_fixed ? 16u : md_m68k_mulu_cycles(src));
    m->d[reg] = (uint32_t)(uint16_t)m->d[reg] * src;
    md_logic(m, m->d[reg], 4);
}
static inline void md_muls(MdFull *m, unsigned reg, uint16_t src) {
    md_spend(m, m->mul_fixed ? 16u : md_m68k_muls_cycles(src));
    m->d[reg] = (uint32_t)((int32_t)(int16_t)m->d[reg] * (int16_t)src);
    md_logic(m, m->d[reg], 4);
}
/* Returns 0 after a divide by zero (the exception is taken, `next` stacked). */
static inline int md_divu(MdFull *m, unsigned reg, uint16_t src, uint32_t next) {
    if (!src) { md_spend(m, 38); md_exception(m, 5, next); return 0; }
    const uint32_t dividend = m->d[reg];
    /* MAME's 68000 table fixes DIVU at 140 and DIVS at 158; the MC68000 varies
     * with the microcode.  mul_fixed (the MAME ALU profile) selects the table. */
    md_spend(m, m->mul_fixed ? 140u : md_star_div() ? (unsigned)md_star_div() : md_m68k_divu_cycles(dividend, src));
    const uint32_t q = dividend / src, r = dividend % src;
    if (q > 0xffffu) m->sr = (uint16_t)((m->sr & ~MD_C) | MD_V | MD_N);
    else { m->d[reg] = r << 16 | q; md_logic(m, q, 2); }
    return 1;
}
static inline int md_divs(MdFull *m, unsigned reg, uint16_t src, uint32_t next) {
    if (!src) { md_spend(m, 38); md_exception(m, 5, next); return 0; }
    const int32_t dividend = (int32_t)m->d[reg], divisor = (int16_t)src;
    md_spend(m, m->mul_fixed ? 158u : md_star_div() ? (unsigned)md_star_div() + 17u : md_m68k_divs_cycles(dividend, (int16_t)divisor));
    if (dividend == INT32_MIN && divisor == -1) { m->sr = (uint16_t)((m->sr & ~MD_C) | MD_V | MD_N); return 1; }
    const int32_t q = dividend / divisor, r = dividend % divisor;
    if (q < -32768 || q > 32767) m->sr = (uint16_t)((m->sr & ~MD_C) | MD_V | MD_N);
    else { m->d[reg] = (uint32_t)r << 16 | (uint16_t)q; md_logic(m, (uint32_t)q, 2); }
    return 1;
}

#endif
