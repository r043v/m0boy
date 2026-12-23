#include <stdio.h>
#include <stdlib.h>
#include <stdlib.h>
/* 68000 reference interpreter and the line scheduler.  Times come from
 * md_m68k_time.h, semantics from md_m68k_ops.h: the recompiled C uses the
 * same two, so both count and do the same thing (run_hash must match). */
#include "md_m68k_ops.h"
#include "md_dbg.h"

typedef struct { unsigned kind, reg; uint32_t addr, imm; } Ea;

#ifdef MD_TRACE
MD_THREAD_LOCAL MdTrace md_trace;
#define MD_QUIET(x) (++md_trace.quiet, (x))
#define MD_UNQUIET() (--md_trace.quiet)
#define MD_FETCHED(n) (md_trace.fetched += (n))
#else
#define MD_QUIET(x) (x)
#define MD_UNQUIET() ((void)0)
#define MD_FETCHED(n) ((void)0)
#endif
#include "md_m68k_wait.h"

static uint16_t fetch16(MdFull *m) { const uint16_t v = MD_QUIET(md_rd16(m, m->pc)); MD_UNQUIET(); MD_FETCHED(2u); m->pc += 2u; return v; }
static uint32_t fetch32(MdFull *m) { const uint32_t v = MD_QUIET(md_rd32(m, m->pc)); MD_UNQUIET(); MD_FETCHED(4u); m->pc += 4u; return v; }
static uint32_t index_disp(MdFull *m, uint32_t base) {
    const uint16_t ext = fetch16(m);
    const unsigned reg = (ext >> 12) & 7u;
    int32_t index = (ext & 0x8000u) ? (int32_t)m->a[reg] : (int32_t)m->d[reg];
    if (!(ext & 0x0800u)) index = (int16_t)index;
    return base + (uint32_t)index + (uint32_t)(int32_t)(int8_t)ext;
}
/* Kinds 0..6 as the mode field, 7 absolute or PC-relative, 8 immediate. */
static Ea ea(MdFull *m, unsigned bits, unsigned size) {
    Ea e = {bits >> 3, bits & 7u, 0, 0};
    switch (e.kind) {
    case 0: case 1: break;
    case 2: e.addr = m->a[e.reg]; break;
    case 3: e.addr = m->a[e.reg]; m->a[e.reg] += size == 1u && e.reg == 7u ? 2u : size; break;
    case 4: m->a[e.reg] -= size == 1u && e.reg == 7u ? 2u : size; e.addr = m->a[e.reg]; break;
    case 5: e.addr = m->a[e.reg] + (uint32_t)(int32_t)(int16_t)fetch16(m); break;
    case 6: e.addr = index_disp(m, m->a[e.reg]); break;
    default:
        switch (e.reg) {
        case 0: e.addr = (uint32_t)(int32_t)(int16_t)fetch16(m); break;
        case 1: e.addr = fetch32(m); break;
        case 2: { const uint32_t pc = m->pc; e.addr = pc + (uint32_t)(int32_t)(int16_t)fetch16(m); break; }
        case 3: { const uint32_t pc = m->pc; e.addr = index_disp(m, pc); break; }
        case 4: e.kind = 8; e.imm = size == 4u ? fetch32(m) : size == 2u ? fetch16(m) : (fetch16(m) & 0xffu); break;
        default: m->fault = 2; break;
        }
    }
    return e;
}
static uint32_t ea_read(MdFull *m, Ea e, unsigned size) {
    if (e.kind == 0u) return m->d[e.reg] & md_mask(size);
    if (e.kind == 1u) return m->a[e.reg] & md_mask(size);
    if (e.kind == 8u) return e.imm & md_mask(size);
    return md_rd(m, e.addr, size);
}
static void ea_write(MdFull *m, Ea e, uint32_t v, unsigned size) {
    if (e.kind == 0u) md_setd(m, e.reg, v, size);
    else if (e.kind == 1u) m->a[e.reg] = md_sext(v, size);
    else if (e.kind == 8u) m->fault = 2;
    else md_wr(m, e.addr, size, v);
}
static uint32_t ea_address(MdFull *m, unsigned bits) {
    const Ea e = ea(m, bits, 4);
    if (e.kind <= 1u || e.kind == 8u) m->fault = 2;
    return e.addr;
}

/* Diagnostics of the environment (DP_MD_PCLOG, DP_MD_PCWATCH, DP_MD_PCFIRST): read once, then a single test per instruction.
 * md_diag starts at -1 (unknown): the first instruction settles it. */
static int md_diag = -1;
static __attribute__((noinline, cold)) void md_diag_trace(MdFull *m, uint32_t start) {
    static int pl = -2;
    if (pl == -2) pl = getenv("DP_MD_PCLOG") ? atoi(getenv("DP_MD_PCLOG")) : -1;
    static unsigned pw = 0;
    if (!pw) pw = getenv("DP_MD_PCWATCH") ? (unsigned)strtoul(getenv("DP_MD_PCWATCH"), NULL, 16) : 1u;
    static int pf = -1;
    static uint8_t *seen;
    if (pf < 0) { pf = getenv("DP_MD_PCFIRST") ? atoi(getenv("DP_MD_PCFIRST")) : 0; if (pf) seen = calloc(1, 1u << 23); }   /* first execution of each PC up to frame N */
    md_diag = pl >= 0 || pw > 1u || (pf && seen);
    if (pl >= 0 && m->frames == (unsigned)pl) fprintf(stderr, "PC %u %06x\n", (unsigned)m->frame_cycles, (unsigned)start);
    if (pw > 1u && start == pw) fprintf(stderr, "PW f=%u fc=%u\n", (unsigned)m->frames, (unsigned)m->frame_cycles);
    if (pf && seen && m->frames <= (unsigned)pf && start < (1u << 23) && !seen[start]) { seen[start] = 1; fprintf(stderr, "PF %u %u %06x\n", (unsigned)m->frames, (unsigned)m->frame_cycles, (unsigned)start); }
}

/* What an opcode costs by itself (md_m68k_cycles), for all 65536 opcodes: one load instead of the decode switch.
 * Built once; every thread would write the same bytes, and the flag is only set after the last one. */
static uint8_t md_cycle_table[65536];
static int md_cycle_ready;
static void md_cycle_build(void) {
    for (unsigned op = 0; op < 65536u; ++op) md_cycle_table[op] = (uint8_t)md_m68k_cycles((uint16_t)op);
    __atomic_store_n(&md_cycle_ready, 1, __ATOMIC_RELEASE);
}

#ifdef MD_EXT_BUS
#define MD_BRANCH_FLUSH_WAIT(m) ((m)->ext_rd_wait)
#else
#define MD_BRANCH_FLUSH_WAIT(m) 0u
#endif
#ifdef MD_EXT_BUS
#define MD_RTS_ADJUST(m) ((m)->ext_rd_wait ? (unsigned)-4 : 0u)
#else
#define MD_RTS_ADJUST(m) 0u
#endif

void md_full_execute(MdFull *m, uint16_t op) {
    const unsigned top = op >> 12, reg = (op >> 9) & 7u, bits = op & 63u, mode = (op >> 3) & 7u;
    const uint32_t start = m->fault_pc;
    unsigned size;
    m->last_opcode = op;
    m->insn_cycles = m->cycles;
    if (__builtin_expect(md_diag != 0, 0)) md_diag_trace(m, start);
    { if (__builtin_expect(!__atomic_load_n(&md_cycle_ready, __ATOMIC_ACQUIRE), 0)) md_cycle_build();
      unsigned cyc = md_star_time() ? md_star_adjust(op, md_m68k_cycles(op)) : md_cycle_table[op];
      if (m->mul_fixed && (op & 0xf1f8u) == 0x5048u) cyc = 4u;   /* MAME ALU profile: ADDQ.W #n,An costs 4, not the manual's 8 */
      md_spend(m, cyc); }
    ++m->instructions;
    switch (top) {
    case 1: case 2: case 3: {
        size = top == 1u ? 1u : top == 2u ? 4u : 2u;
        const uint32_t v = ea_read(m, ea(m, bits, size), size);
        const unsigned dmode = (op >> 6) & 7u;
        if (dmode == 1u) { m->a[reg] = md_sext(v, size); return; }
        ea_write(m, ea(m, dmode << 3 | reg, size), v, size);
        md_logic(m, v, size);
        return;
    }
    case 7:
        if (op & 0x0100u) break;
        m->d[reg] = (uint32_t)(int32_t)(int8_t)op;
        md_logic(m, m->d[reg], 4);
        return;
    case 6: {
        const unsigned cc = (op >> 8) & 15u;
        int32_t disp = (int8_t)op;
        if (!(op & 255u)) disp = (int16_t)fetch16(m);
        const uint32_t target = start + 2u + (uint32_t)disp;
        // a flow change with no extension word consumed (Bcc.b, BRA.b, BSR.b) discards the already prefetched next word:
        // one more bus read than the instruction's own words (its wait states; the 68000 manual's read counts)
        const unsigned flush = (op & 255u) ? MD_BRANCH_FLUSH_WAIT(m) : 0u;
        if (cc == 1u) { md_push32(m, m->pc); md_spend(m, flush); m->pc = target; return; }
        if (cc == 0u) { md_spend(m, flush); m->pc = target; return; }
        if (md_cc(m, cc)) { md_spend(m, (unsigned)(int)md_m68k_branch_taken(op) + flush); m->pc = target; }
        return;
    }
    case 5:
        if ((op & 0x00c0u) == 0x00c0u) {
            const unsigned cc = (op >> 8) & 15u;
            if (mode == 1u) {
                const int16_t disp = (int16_t)fetch16(m);
                if (md_cc(m, cc)) return;
                const uint16_t v = (uint16_t)(m->d[op & 7u] - 1u);
                md_setd(m, op & 7u, v, 2);
                if (v != 0xffffu) { md_spend(m, (unsigned)MD_DBCC_LOOP); m->pc = start + 2u + (uint32_t)(int32_t)disp; }
                else md_spend(m, MD_DBCC_EXPIRED);
                return;
            }
            const int t = md_cc(m, cc);
            if (t && mode == 0u) md_spend(m, MD_SCC_TRUE_DN);
            ea_write(m, ea(m, bits, 1), t ? 0xffu : 0u, 1);
            return;
        } else {
            size = 1u << ((op >> 6) & 3u);
            const uint32_t v = reg ? reg : 8u;
            if (mode == 1u) { m->a[op & 7u] += (op & 0x0100u) ? (uint32_t)-v : v; return; }
            const Ea dst = ea(m, bits, size);
            const uint32_t old = ea_read(m, dst, size);
            ea_write(m, dst, (op & 0x0100u) ? md_sub(m, old, v, size) : md_add(m, old, v, size), size);
            return;
        }
    case 0: {
        if ((op & 0x0138u) == 0x0108u) {                   /* MOVEP */
            const uint32_t at = m->a[op & 7u] + (uint32_t)(int32_t)(int16_t)fetch16(m);
            const unsigned n = (op & 0x0040u) ? 4u : 2u;
            if (op & 0x0080u)
                for (unsigned i = 0; i < n; ++i) md_wr8(m, at + 2u * i, (uint8_t)(m->d[reg] >> (8u * (n - 1u - i))));
            else {
                uint32_t v = 0;
                for (unsigned i = 0; i < n; ++i) v = v << 8 | md_rd8(m, at + 2u * i);
                md_setd(m, reg, v, n);
            }
            return;
        }
        if ((op & 0x0100u) || (op & 0x0f00u) == 0x0800u) {  /* BTST/BCHG/BCLR/BSET */
            unsigned bit = (op & 0x0100u) ? m->d[reg] : (fetch16(m) & 0xffu);
            const unsigned kind = (op >> 6) & 3u;
            size = mode == 0u ? 4u : 1u;
            const Ea dst = ea(m, bits, size);
            if (mode == 0u && kind) md_spend(m, md_bit_surcharge(bit));
            bit &= size == 4u ? 31u : 7u;
            const uint32_t old = ea_read(m, dst, size), b = 1u << bit;
            m->sr = (uint16_t)((m->sr & ~MD_Z) | (old & b ? 0 : MD_Z));
            if (kind) ea_write(m, dst, kind == 1u ? old ^ b : kind == 2u ? old & ~b : old | b, size);
            return;
        }
        if ((op & 0xffbfu) == 0x003cu || (op & 0xffbfu) == 0x023cu || (op & 0xffbfu) == 0x0a3cu) {
            const uint16_t v = fetch16(m);
            const unsigned k = (op >> 9) & 7u;
            if (op & 0x0040u) {                              /* to SR */
                md_set_sr(m, k == 0u ? m->sr | v : k == 1u ? m->sr & v : m->sr ^ v);
            } else {
                const uint16_t c = v & 0x1fu;
                m->sr = (uint16_t)(k == 0u ? m->sr | c : k == 1u ? m->sr & (0xffe0u | c) : m->sr ^ c);
            }
            return;
        }
        const unsigned k = (op >> 9) & 7u;
        size = (op >> 6) & 3u;
        if (size == 3u || k == 4u || k == 7u) break;
        size = 1u << size;
        const uint32_t imm = size == 4u ? fetch32(m) : (fetch16(m) & md_mask(size));
        const Ea dst = ea(m, bits, size);
        const uint32_t old = ea_read(m, dst, size);
        switch (k) {
        case 0: { const uint32_t r = old | imm; ea_write(m, dst, r, size); md_logic(m, r, size); break; }
        case 1: { const uint32_t r = old & imm; ea_write(m, dst, r, size); md_logic(m, r, size); break; }
        case 2: ea_write(m, dst, md_sub(m, old, imm, size), size); break;
        case 3: ea_write(m, dst, md_add(m, old, imm, size), size); break;
        case 5: { const uint32_t r = old ^ imm; ea_write(m, dst, r, size); md_logic(m, r, size); break; }
        default: md_cmp(m, old, imm, size); break;
        }
        return;
    }
    case 4: {
        switch (op) {
        case 0x4e70: return;                                 /* RESET: devices only */
        case 0x4e71: return;
        case 0x4e72: { const uint16_t v = fetch16(m); md_set_sr(m, v); m->stopped = 1; return; }
        case 0x4e73: {
            const uint16_t sr = md_pop16(m);
            m->pc = md_pop32(m);
            md_spend(m, MD_BRANCH_FLUSH_WAIT(m));
            md_set_sr(m, sr);
            return;
        }
        case 0x4e75: m->pc = md_pop32(m); md_spend(m, MD_RTS_ADJUST(m)); return;
        case 0x4e76: if (m->sr & MD_V) { md_spend(m, 30); md_exception(m, 7, m->pc); } return;
        case 0x4e77: {
            const uint16_t ccr = md_pop16(m);
            m->sr = (uint16_t)((m->sr & 0xff00u) | (ccr & 0x1fu));
            m->pc = md_pop32(m);
            md_spend(m, MD_BRANCH_FLUSH_WAIT(m));
            return;
        }
        default: break;
        }
        if ((op & 0xfff0u) == 0x4e40u) { md_exception(m, 32u + (op & 15u), m->pc); return; }
        if ((op & 0xfff8u) == 0x4e50u) {
            const int16_t disp = (int16_t)fetch16(m);
            md_push32(m, m->a[op & 7u]);
            m->a[op & 7u] = m->a[7];
            m->a[7] += (uint32_t)(int32_t)disp;
            return;
        }
        if ((op & 0xfff8u) == 0x4e58u) { m->a[7] = m->a[op & 7u]; m->a[op & 7u] = md_pop32(m); return; }
        if ((op & 0xfff0u) == 0x4e60u) {
            if (op & 8u) m->a[op & 7u] = m->usp; else m->usp = m->a[op & 7u];
            return;
        }
        if ((op & 0xffc0u) == 0x4e80u || (op & 0xffc0u) == 0x4ec0u) {
            const uint32_t target = ea_address(m, bits);
            if (!(op & 0x0040u)) md_push32(m, m->pc);
            if (mode == 2u) md_spend(m, MD_BRANCH_FLUSH_WAIT(m));
            else if (!(op & 0x0040u)) md_spend(m, MD_RTS_ADJUST(m) ? (unsigned)-2 : 0u);   // JSR with an extension word: Saturnus 20 cycles for (d16,PC)   // (An): no extension word, the prefetched one is discarded
            m->pc = target;
            return;
        }
        if ((op & 0xf1c0u) == 0x41c0u) { m->a[reg] = ea_address(m, bits); return; }
        if ((op & 0xf1c0u) == 0x4180u) {                     /* CHK.W */
            const int16_t bound = (int16_t)ea_read(m, ea(m, bits, 2), 2), v = (int16_t)m->d[reg];
            if (v < 0 || v > bound) {
                m->sr = (uint16_t)((m->sr & ~MD_N) | (v < 0 ? MD_N : 0));
                md_spend(m, 30);
                md_exception(m, 6, m->pc);
            }
            return;
        }
        if ((op & 0xfff8u) == 0x4840u) {
            const uint32_t v = m->d[op & 7u];
            m->d[op & 7u] = v << 16 | v >> 16;
            md_logic(m, m->d[op & 7u], 4);
            return;
        }
        if ((op & 0xffc0u) == 0x4840u) { md_push32(m, ea_address(m, bits)); return; }
        if ((op & 0xffb8u) == 0x4880u) {
            const unsigned r = op & 7u;
            if (op & 0x0040u) { m->d[r] = (uint32_t)(int32_t)(int16_t)m->d[r]; md_logic(m, m->d[r], 4); }
            else { md_setd(m, r, (uint32_t)(int32_t)(int8_t)m->d[r], 2); md_logic(m, m->d[r], 2); }
            return;
        }
        if ((op & 0xfb80u) == 0x4880u) {                     /* MOVEM */
            size = (op & 0x0040u) ? 4u : 2u;
            const uint16_t list = fetch16(m);
            const unsigned ar = op & 7u;
            unsigned count = 0;
            for (uint16_t l = list; l; l &= (uint16_t)(l - 1u)) ++count;
            md_spend(m, count * (size == 4u ? 8u : 4u));
            if (mode == 4u) {                                /* registers to -(An), A7 first */
                uint32_t addr = m->a[ar];
                for (unsigned r = 0; r < 16u; ++r) if (list & (1u << r)) {
                    addr -= size;
                    md_wr(m, addr, size, r < 8u ? m->a[7u - r] : m->d[15u - r]);
                }
                m->a[ar] = addr;
                return;
            }
            uint32_t addr = mode == 3u ? m->a[ar] : ea_address(m, bits);
            if (op & 0x0400u) {
                for (unsigned r = 0; r < 16u; ++r) if (list & (1u << r)) {
                    const uint32_t v = md_sext(md_rd(m, addr, size), size);
                    addr += size;
                    if (r < 8u) m->d[r] = v; else m->a[r - 8u] = v;
                }
                if (mode == 3u) m->a[ar] = addr;
            } else
                for (unsigned r = 0; r < 16u; ++r) if (list & (1u << r)) {
                    md_wr(m, addr, size, r < 8u ? m->d[r] : m->a[r - 8u]);
                    addr += size;
                }
            return;
        }
        if ((op & 0xffc0u) == 0x40c0u) { ea_write(m, ea(m, bits, 2), m->sr, 2); return; }
        if ((op & 0xffc0u) == 0x44c0u) {
            const uint32_t v = ea_read(m, ea(m, bits, 2), 2);
            m->sr = (uint16_t)((m->sr & 0xff00u) | (v & 0x1fu));
            return;
        }
        if ((op & 0xffc0u) == 0x46c0u) { md_set_sr(m, (uint16_t)ea_read(m, ea(m, bits, 2), 2)); return; }
        if ((op & 0xffc0u) == 0x4800u) {                     /* NBCD */
            const Ea dst = ea(m, bits, 1);
            ea_write(m, dst, md_sbcd(m, 0, (uint8_t)ea_read(m, dst, 1)), 1);
            return;
        }
        if ((op & 0xffc0u) == 0x4ac0u) {                     /* TAS */
            const Ea dst = ea(m, bits, 1);
            const uint32_t v = ea_read(m, dst, 1);
            md_logic(m, v, 1);
            ea_write(m, dst, v | 0x80u, 1);
            return;
        }
        const unsigned k = (op >> 8) & 15u;
        size = (op >> 6) & 3u;
        if (size == 3u || (k != 0u && k != 2u && k != 4u && k != 6u && k != 10u)) break;
        size = 1u << size;
        const Ea dst = ea(m, bits, size);
        const uint32_t old = ea_read(m, dst, size);
        switch (k) {
        case 0: ea_write(m, dst, md_subx(m, 0, old, size), size); break;
        case 2: ea_write(m, dst, 0, size); md_logic(m, 0, size); break;
        case 4: ea_write(m, dst, md_sub(m, 0, old, size), size); break;
        case 6: ea_write(m, dst, ~old, size); md_logic(m, ~old, size); break;
        default: md_logic(m, old, size); break;
        }
        return;
    }
    case 8: case 9: case 11: case 12: case 13: {
        const unsigned opmode = (op >> 6) & 7u;
        if ((top == 9u || top == 11u || top == 13u) && (opmode == 3u || opmode == 7u)) {
            size = opmode == 3u ? 2u : 4u;
            const uint32_t v = md_sext(ea_read(m, ea(m, bits, size), size), size);
            if (top == 9u) m->a[reg] -= v;
            else if (top == 13u) m->a[reg] += v;
            else md_cmp(m, m->a[reg], v, 4);
            return;
        }
        if ((top == 8u || top == 12u) && (opmode == 3u || opmode == 7u)) {
            const uint16_t v = (uint16_t)ea_read(m, ea(m, bits, 2), 2);
            if (top == 12u) { if (opmode == 3u) md_mulu(m, reg, v); else md_muls(m, reg, v); }
            else if (opmode == 3u) md_divu(m, reg, v, m->pc);
            else md_divs(m, reg, v, m->pc);
            return;
        }
        if ((top == 8u || top == 12u) && opmode == 4u && mode <= 1u) {   /* SBCD/ABCD */
            const unsigned ry = op & 7u;
            if (!mode) {
                const uint8_t r = top == 8u ? md_sbcd(m, (uint8_t)m->d[reg], (uint8_t)m->d[ry])
                                            : md_abcd(m, (uint8_t)m->d[reg], (uint8_t)m->d[ry]);
                md_setd(m, reg, r, 1);
            } else {
                m->a[ry] -= ry == 7u ? 2u : 1u;
                const uint8_t src = md_rd8(m, m->a[ry]);
                m->a[reg] -= reg == 7u ? 2u : 1u;
                const uint8_t dst = md_rd8(m, m->a[reg]);
                md_wr8(m, m->a[reg], top == 8u ? md_sbcd(m, dst, src) : md_abcd(m, dst, src));
            }
            return;
        }
        if (top == 12u && (op & 0x0130u) == 0x0100u && (opmode == 5u || opmode == 6u)) {   /* EXG */
            const unsigned r = op & 7u;
            uint32_t *x = opmode == 5u && mode == 1u ? &m->a[reg] : &m->d[reg];
            uint32_t *y = mode == 1u ? &m->a[r] : &m->d[r];
            const uint32_t t = *x; *x = *y; *y = t;
            return;
        }
        if ((top == 9u || top == 13u) && opmode >= 4u && mode <= 1u) {  /* SUBX/ADDX */
            size = 1u << (opmode - 4u);
            const unsigned ry = op & 7u;
            if (!mode) {
                const uint32_t r = top == 9u ? md_subx(m, m->d[reg], m->d[ry], size) : md_addx(m, m->d[reg], m->d[ry], size);
                md_setd(m, reg, r, size);
            } else {
                m->a[ry] -= size == 1u && ry == 7u ? 2u : size;
                const uint32_t src = md_rd(m, m->a[ry], size);
                m->a[reg] -= size == 1u && reg == 7u ? 2u : size;
                const uint32_t dst = md_rd(m, m->a[reg], size);
                md_wr(m, m->a[reg], size, top == 9u ? md_subx(m, dst, src, size) : md_addx(m, dst, src, size));
            }
            return;
        }
        if (top == 11u && opmode >= 4u && mode == 1u) {    /* CMPM */
            size = 1u << (opmode - 4u);
            const unsigned ry = op & 7u;
            const uint32_t src = md_rd(m, m->a[ry], size);
            m->a[ry] += size == 1u && ry == 7u ? 2u : size;
            const uint32_t dst = md_rd(m, m->a[reg], size);
            m->a[reg] += size == 1u && reg == 7u ? 2u : size;
            md_cmp(m, dst, src, size);
            return;
        }
        if (top == 11u && opmode >= 4u) {                  /* EOR */
            size = 1u << (opmode - 4u);
            const Ea dst = ea(m, bits, size);
            const uint32_t r = ea_read(m, dst, size) ^ m->d[reg];
            ea_write(m, dst, r, size);
            md_logic(m, r, size);
            return;
        }
        if (top == 11u) {                                  /* CMP */
            size = 1u << opmode;
            md_cmp(m, m->d[reg], ea_read(m, ea(m, bits, size), size), size);
            return;
        }
        size = 1u << (opmode & 3u);
        if (opmode <= 2u) {
            const uint32_t v = ea_read(m, ea(m, bits, size), size), old = m->d[reg];
            uint32_t r;
            if (top == 8u) { r = old | v; md_logic(m, r, size); }
            else if (top == 12u) { r = old & v; md_logic(m, r, size); }
            else if (top == 9u) r = md_sub(m, old, v, size);
            else r = md_add(m, old, v, size);
            md_setd(m, reg, r, size);
        } else {
            const Ea dst = ea(m, bits, size);
            const uint32_t old = ea_read(m, dst, size), v = m->d[reg];
            uint32_t r;
            if (top == 8u) { r = old | v; md_logic(m, r, size); }
            else if (top == 12u) { r = old & v; md_logic(m, r, size); }
            else if (top == 9u) r = md_sub(m, old, v, size);
            else r = md_add(m, old, v, size);
            ea_write(m, dst, r, size);
        }
        return;
    }
    case 14: {
        if (((op >> 6) & 3u) == 3u) {                     /* memory, one bit, word */
            if (op & 0x0800u) break;
            const Ea dst = ea(m, bits, 2);
            const uint32_t v = ea_read(m, dst, 2);
            ea_write(m, dst, md_shift(m, (op >> 9) & 3u, !!(op & 0x0100u), v, 1, 2), 2);
            return;
        }
        size = 1u << ((op >> 6) & 3u);
        unsigned count;
        if (op & 0x0020u) { count = m->d[reg] & 63u; md_spend(m, 2u * count); }
        else count = reg ? reg : 8u;
        const unsigned r = op & 7u;
        md_setd(m, r, md_shift(m, (op >> 3) & 3u, !!(op & 0x0100u), m->d[r], count, size), size);
        return;
    }
    default: break;
    }
    /* Line A, line F and what is left: illegal-instruction exceptions. */
    md_exception(m, top == 10u ? 10u : top == 15u ? 11u : 4u, start);
}

/* A generated binary's own report (an instrumented build records its own). */
#if !defined(MD_TRACE) && __has_include("m0_partial_cov.h")
#include "m0_partial_cov.h"
#endif

void md_full_step_interp(MdFull *m) {
    if (m->fault) return;
    if (m->wait.length) md_wait_step(m, m->pc);
    ++m->fallback_hits;
    const uint32_t pc = m->pc;
    m->fault_pc = pc;
#ifdef M0_COV_AVAILABLE
    /* the recompiler's --coverage format: one even PC per line */
    if (pc < md_rom_size && !(pc & 1u) && m0_cov_on("# m0boy Mega Drive coverage: PC\n") && m0_cov_fresh(pc))
        m0_cov_add(pc, "%x", (unsigned)pc);
#endif
    if (m->coverage && pc < m->coverage_bytes * 8u) {
        const uint8_t bit = (uint8_t)(1u << (pc & 7u));
        if (!(m->coverage[pc >> 3] & bit)) {
            m->coverage[pc >> 3] |= bit;
            m->coverage_locations++; /* the explorer's novelty */
        }
    }
    const uint16_t op = MD_QUIET(md_rd16(m, pc));   /* timed by md_full_execute */
    MD_UNQUIET();
    m->pc = pc + 2u;
    if (m->fault) return;
#ifdef MD_TRACE
    md_trace.fetched = 0;
    if (md_trace.step) md_trace.step(md_trace.user, m, pc, op);
    if (m->fault) return;   /* a budget cut: the instruction must not run (its effects would replay) */
    const uint8_t handled = md_trace.handled;   /* HLE: the step hook already applied the effect */
    md_trace.handled = 0;
#else
    const uint8_t handled = 0;
#endif
#ifdef MD_NATIVE_BUS_STEP
    if (!handled && MD_NATIVE_BUS_STEP(m, pc, op)) {
        ++m->native_hits;
        --m->fallback_hits;
    } else if (!handled)
#endif
        if (!handled) md_full_execute(m, op);
#ifdef MD_TRACE
    if (md_trace.end) md_trace.end(md_trace.user, m, pc, m->pc);
#endif
    if (m->branch_at) {                       /* a chain ended on a backward branch */
        if (m->wait_ram && !m->wait.length) md_wait_branch(m, m->branch_at);
        m->branch_at = 0;
    } else if (!m->chained && m->wait_ram && !m->wait.length && (op & 0xf000u) == 0x6000u && m->pc <= pc && pc - m->pc < 48u)
        md_wait_branch(m, pc);
    m->chained = 0;
    /* An idle loop's test just ran: spend the rest of the spin at once, as
     * the recompiled loop does (md_m68k_idle_loop). */
    static int no_idle = -1;
    if (no_idle < 0) no_idle = getenv("MD_NO_IDLE") != NULL;   /* diagnostic: step idle loops instruction by instruction */
    if (!no_idle && pc < md_rom_size && ((op & 0xff00u) == 0x4a00u || (op & 0xff00u) == 0x0800u || (op & 0xff00u) == 0x0c00u) &&
        m->frame_cycles < m->slice_limit) {
        const unsigned len = md_m68k_idle_loop(md_rom, md_rom_size, pc);
        if (len) {
            const uint16_t bop = MD_QUIET(md_rd16(m, pc + len));
            MD_UNQUIET();
            if (md_cc(m, (bop >> 8) & 15u)) md_full_idle(m, md_m68k_cycles(op), 10u, pc, pc + len);
        }
    }
}

/* The spin of an idle loop, entered just after its test (time `a`, the
 * branch back taking `b`): ends where stepping would have, on the first
 * instruction boundary at or past the slice's end. */
void md_full_idle(MdFull *m, unsigned a, unsigned b, uint32_t test_pc, uint32_t branch_pc) {
    const uint32_t left = m->slice_limit - m->frame_cycles, p = a + b, q = left / p, r = left % p;
    if (!r) { md_spend(m, q * p); m->pc = branch_pc; }
    else if (r <= b) { md_spend(m, q * p + b); m->pc = test_pc; }
    else { md_spend(m, (q + 1u) * p); m->pc = branch_pc; }
}

static int interrupt(MdFull *m) {
    const unsigned mask = (m->sr >> 8) & 7u;
    unsigned level;
    if (m->irq_pending && (m->vdp_reg[1] & 0x20u) && mask < 6u) { level = 6; m->irq_pending = 0; { static MdFrameSel vsel; if (md_frame_sel(&vsel, "DP_MD_VDBG", m->frames)) fprintf(stderr, "VINT f=%u line=%u pc=%x r1=%x\n", (unsigned)m->frames, (unsigned)m->line, (unsigned)m->pc, m->vdp_reg[1]); } }
    else if (m->hint_pending && (m->vdp_reg[0] & 0x10u) && mask < 4u) { level = 4; m->hint_pending = 0; }
    else return 0;
    md_spend(m, 44);
    const uint16_t old = m->sr;
    md_set_sr(m, (uint16_t)(((old | MD_S) & ~0x8000u & 0xf8ffu) | (level << 8)));
    md_push32(m, m->pc);
    md_push16(m, old);
    m->pc = md_rd32(m, (24u + level) * 4u);
    m->stopped = 0;
    if (level == 6u && m->phase_on_vint && m->phase_hook) m->phase_hook(m->hook_user, m);   /* sample at the V-int vector, like a Gens exec hook */
    return 1;
}

/* One slice: until frame_cycles reaches `end`.  Interrupts are looked at
 * before each instruction (interpreter) or each region entry (generated
 * code, which leaves its region whenever one could become possible). */
/* Reference-core interrupt latency (Clown68000): the pending level is latched before an instruction and
 * entered after it, so one more instruction runs between the request and the stacked return address. */
static unsigned irq_latched_level(const MdFull *m) {
    if (m->irq_pending && (m->vdp_reg[1] & 0x20u)) return 6;
    if (m->hint_pending && (m->vdp_reg[0] & 0x10u)) return 4;
    return 0;
}

static void run_slice(MdFull *m, uint32_t end, int native) {
    static int latency = -1;
    if (latency < 0) latency = getenv("MD_IRQ_IMMEDIATE") == NULL;   /* default: the reference latency */
    while (m->frame_cycles < end && !m->fault) {
        if (latency && !m->stopped) {
            const unsigned latched = irq_latched_level(m);
            if (latched) {
                /* Unmasked: a slice that is already over makes exactly one instruction run before the
                 * entry (a region leaves after it, no idle loop spins).  Masked: run on, the code leaves
                 * right after any instruction that lowers the mask. */
                m->slice_limit = latched > ((m->sr >> 8) & 7u) ? m->frame_cycles : end;
                if (native) md_full_step_native(m); else md_full_step_interp(m);
                if (m->fault) break;
                if (latched > ((m->sr >> 8) & 7u)) interrupt(m);
                continue;
            }
        } else interrupt(m);
        if (m->stopped) { md_spend(m, end - m->frame_cycles); break; }
        m->slice_limit = end;
        if (native) md_full_step_native(m); else md_full_step_interp(m);
        if (m->instructions > 2000000000u) { m->fault = 6; break; }
    }
}

enum { LINE_CYCLES = 488, FRAME_LINES = 262, ACTIVE_LINES = 224, VBLANK_LINES = 38 };
/* A frame starts at the vertical interrupt (line 0 here is VDP line 224), like the reference core's frame and
 * the way pads are latched: the game reads its input in the V-int that opens the frame. Active line n is slot 38+n. */

/* End of a line's slice.  Exact mode follows the reference: lines run 3419 master clocks in the blanking (38) and 3418 in the
 * active display (224), the frame ends at 895780, and the 68000 runs while 7 * time + carry < the target. */
static uint32_t md_line_end(const MdFull *m, unsigned line) {
    if (!m->exact_clock) return (line + 1u) * (m->line_master ? m->line_master : 3420u) / 7u;
    uint32_t t = line < 38u ? (line + 1u) * 3419u : 38u * 3419u + (line - 38u + 1u) * 3418u;
    if (line == 261u) t = 895780u;
    return (t - m->clock_off + 6u) / 7u;
}

static void md_frame_wrap(MdFull *m) {
    if (!m->exact_clock) { m->frame_cycles -= FRAME_LINES * (m->line_master ? m->line_master : 3420u) / 7u; return; }
    const uint32_t x = 7u * m->frame_cycles + m->clock_off - 895780u;
    m->frame_cycles = x / 7u; m->clock_off = (uint8_t)(x % 7u);
}

#ifdef MD_TRACE
/* resume: go on from the line a snapshot or a budget cut stopped in, without doing that line's start again */
void md_full_frame_from(MdFull *m, int native, int resume) {
    const unsigned first = resume ? m->line : 0;
#define MD_LINE_STARTS(line) (!(resume && (line) == first))
#else
void md_full_frame(MdFull *m, int native) {
    const unsigned first = 0;
#define MD_LINE_STARTS(line) 1
#endif
    for (unsigned line = first; line < FRAME_LINES && !m->fault; ++line) {
        m->line = (uint16_t)line;
        if (line == 0 && MD_LINE_STARTS(line)) m->irq_pending = !m->no_vint0;        /* vertical blank */
        if (m->gens_dma && m->gdma_rem && MD_LINE_STARTS(line)) { if (!md_full_gens_dmaph()) { const uint32_t st = md_full_gens_dma_line(m); m->cycles += st; m->frame_cycles += st; } }
        { static int vd = -1; if (vd < 0) vd = getenv("DP_MD_VINT_DELAY") ? atoi(getenv("DP_MD_VINT_DELAY")) : 0;
          if (vd && line == 0 && m->irq_pending) { m->irq_pending = 0; run_slice(m, (uint32_t)vd, native); if (!m->fault) m->irq_pending = 1; } }   /* Gens raises the V-int 128 cycles into its line */
        { static MdFrameSel vsel2; if (line == 0 && md_frame_sel(&vsel2, "DP_MD_VDBG2", m->frames)) fprintf(stderr, "F f=%u pc=%x sr=%x r1=%x pend=%d\n", (unsigned)m->frames, (unsigned)m->pc, (unsigned)m->sr, m->vdp_reg[1], m->irq_pending); }
        if (line == 0 && m->vint_drop && !(m->vdp_reg[1] & 0x20u)) m->irq_pending = 0;   /* Gens raises the request only while the VDP enables it */
        if (m->phase_hook && !m->phase_on_vint && line == m->phase_line) {   /* host sampling point: phase_cycle cycles into line phase_line */
            run_slice(m, (line ? md_line_end(m, line - 1u) : 0u) + (unsigned)m->phase_cycle, native);
            if (!m->fault) m->phase_hook(m->hook_user, m);
        }
        if (line == VBLANK_LINES && m->pend_set) { m->pad = m->pad_pend; m->pad2 = m->pad2_pend; m->pad2_on = m->pad2_on_pend; m->pend_set = 0; }
        int hint_done = 0;
        if (line == FRAME_LINES - 1u && !getenv("DP_MD_HINT_LATE")) {
            /* Gens raises the H-int 404 cycles before the end of each active line, so the last line's H-int is served before the V-int of the
             * next line (it would otherwise run after the V-int handler's palette DMA and leave the next frame with the H-int palette) */
            run_slice(m, md_line_end(m, line) - 404u, native);
            if (!m->fault) { if (m->hint_counter == 0) { m->hint_counter = (uint8_t)m->vdp_reg[10]; m->hint_pending = 1; } else --m->hint_counter; m->slice_limit = 0; }
            hint_done = 1;
        }
        { static int trip = -1; if (trip < 0) trip = getenv("DP_MD_GENS_TRIP") ? atoi(getenv("DP_MD_GENS_TRIP")) : 0;
          /* DP_MD_GENS_TRIP=<fc>: Gens' frame starts <fc> cycles after ours (its active line 0, 18418 here), where it drops the 68000's
           * overshoot (main68k_tripOdometer) and the Z80's (z80_Clear_Odo) */
          /* once per frame (gtrip_frame = frames + 1), also when a DMA stall already carried the 68000 past that point */
          if (trip && m->frames && line >= VBLANK_LINES - 1u && m->gtrip_frame != m->frames + 1u && (uint32_t)trip < md_line_end(m, line)) {
              if (m->frame_cycles < (uint32_t)trip) run_slice(m, (uint32_t)trip, native);
              if (!m->fault) m->gtrip_frame = m->frames + 1u;
              if (!m->fault && m->frame_cycles > (uint32_t)trip) { const uint32_t o = m->frame_cycles - (uint32_t)trip; m->frame_cycles -= o; m->cycles -= o; m->insn_cycles -= o; if (getenv("DP_MD_TRIPLOG")) fprintf(stderr, "TRIP f=%u o=%u pc=%x\n", (unsigned)m->frames, o, (unsigned)m->pc); }
              if (!m->fault) md_full_gens_trip(m, (uint32_t)trip);
          } }
        if (m->gens_dma && md_full_gens_dmaph() && m->gdma_done != m->frames * FRAME_LINES + line + 1u) {
            run_slice(m, md_line_end(m, line) - 128u, native);
            if (!m->fault) { m->gdma_done = m->frames * FRAME_LINES + line + 1u;
                if (m->gdma_rem) { const uint32_t st = md_full_gens_dma_line(m); m->cycles += st; m->frame_cycles += st; } }
        }
        run_slice(m, md_line_end(m, line), native);
#ifdef MD_TRACE
        if (m->fault) break;   /* a budget cut inside the line: its end runs once, when it really finishes */
#endif
        { static int ld = -1; if (ld < 0) ld = getenv("DP_MD_LINEDELAY") ? atoi(getenv("DP_MD_LINEDELAY")) : 0;   /* diagnostic */
          if (ld && !m->fault) run_slice(m, md_line_end(m, line) + (unsigned)ld, native); }
        md_full_sound_line(m, line);
        if (line >= VBLANK_LINES) {
            /* the frontend hook first (the ESP32 one captures the line's
             * registers for its second core), then the reference row */
            if (m->line_hook) m->line_hook(m->hook_user, m, line - VBLANK_LINES);
            if (m->screen) md_full_render_line(m, line - VBLANK_LINES, m->screen + (line - VBLANK_LINES) * 320u);
        }
        /* The horizontal counter counts active lines (and the first blank
         * one) and is reloaded during the vertical blank. */
        if (!hint_done && (line == 0 || line >= VBLANK_LINES)) {
            if (m->hint_counter == 0) { m->hint_counter = (uint8_t)m->vdp_reg[10]; m->hint_pending = 1; }
            else --m->hint_counter;
        } else m->hint_counter = (uint8_t)m->vdp_reg[10];
    }
#ifdef MD_TRACE
    if (m->fault) return;
#endif
    md_frame_wrap(m);
    m->no_vint0 = 0;
    ++m->frames;
    md_full_sound_frame(m);
}
#ifdef MD_TRACE
void md_full_frame(MdFull *m, int native) { md_full_frame_from(m, native, 0); }
#endif

uint32_t md_full_hash(const MdFull *m) {
    uint32_t h = 2166136261u;
    const uint8_t *data[] = {(const uint8_t *)m->d, (const uint8_t *)m->a,
        (const uint8_t *)m->ram, (const uint8_t *)m->vram, (const uint8_t *)m->cram};
    const size_t sizes[] = {sizeof m->d, sizeof m->a, sizeof m->ram, sizeof m->vram, sizeof m->cram};
    for (unsigned j = 0; j < 5; ++j)
        for (size_t i = 0; i < sizes[j]; ++i) h = (h ^ data[j][i]) * 16777619u;
    for (unsigned i = 0; i < 4; ++i) h = (h ^ ((m->pc >> (i * 8)) & 255u)) * 16777619u;
    return h;
}

#ifdef MD_EXT_BUS
void md_full_ext_reset(MdFull *m) {
    m->fault = 0; m->stopped = 0;
    m->sr = 0x2700; m->usp = 0;
    m->a[7] = md_rd32(m, 0); m->pc = md_rd32(m, 4);
}
#if defined(MD_SOUND_NATIVE) && !defined(MD_TRACE)
// Native templates for command scans in writable sound RAM. Read the actual
// opcode and displacement every time, including after a partial slice.
static inline int md_sound_native(MdFull *m) {
    const uint32_t pc = m->pc;
    if (pc >= m->win_rom_len || m->wait.length || md_diag || md_star_time()) return 0;
    const uint8_t *p = m->win_rom + pc;
    const unsigned op = (unsigned)p[0] << 8 | p[1];
    if (op != 0x1010 && op != 0x6700 && op != 0x41e8 && op != 0x51cf) return 0;
    m->fault_pc = pc;
    md_spend(m, m->ext_rd_wait);
    m->insn_cycles = m->cycles;
    m->last_opcode = op;
    ++m->native_hits;
    ++m->instructions;
    m->pc = pc + 2u;
    if (op == 0x1010) { // MOVE.B (A0),D0
        md_spend(m, md_m68k_cycles(0x1010));
        const uint8_t v = md_rd8(m, m->a[0]);
        md_setd(m, 0, v, 1);
        md_logic(m, v, 1);
    } else {
        const int32_t disp = (int16_t)fetch16(m);
        if (op == 0x6700) { // BEQ.W
            md_spend(m, md_m68k_cycles(0x6700));
            if (m->sr & MD_Z) {
                md_spend(m, (unsigned)md_m68k_branch_taken(0x6700));
                m->pc = pc + 2u + (uint32_t)disp;
            }
        } else if (op == 0x41e8) { // LEA d16(A0),A0
            md_spend(m, md_m68k_cycles(0x41e8));
            m->a[0] += (uint32_t)disp;
        } else { // DBF D7
            const uint16_t v = (uint16_t)(m->d[7] - 1u);
            md_setd(m, 7, v, 2);
            md_spend(m, md_m68k_cycles(0x51cf) + (v == 0xffffu ? MD_DBCC_EXPIRED : MD_DBCC_LOOP));
            if (v != 0xffffu) m->pc = pc + 2u + (uint32_t)disp;
        }
    }
    return 1;
}
#endif

/* The interrupt is taken between instructions at the level the bus reports; time is counted in m->cycles. */
void md_full_ext_run(MdFull *m, uint32_t cycles) {
    const uint32_t end = m->cycles + cycles;
    while ((int32_t)(end - m->cycles) > 0 && !m->fault) {
        const unsigned level = m->ext_level ? m->ext_level(m->ext_user) : 0;
        if (level && level > ((m->sr >> 8) & 7u)) {
            md_spend(m, 44);
            const uint16_t old = m->sr;
            md_set_sr(m, (uint16_t)(((old | MD_S) & ~0x8000u & 0xf8ffu) | (level << 8)));
            md_push32(m, m->pc);
            md_push16(m, old);
            m->pc = md_rd32(m, (24u + level) * 4u);
            md_spend(m, 3u * MD_BRANCH_FLUSH_WAIT(m));   // the manual's 5 reads for an interrupt: the vector's 2, the pipeline refill's 2 and a discarded one
            m->stopped = 0;
            if (m->ext_ack) m->ext_ack(m->ext_user, level);
            continue;
        }
        if (m->stopped) { m->frame_cycles += end - m->cycles; m->cycles = end; break; }
        m->slice_limit = m->frame_cycles + (end - m->cycles);
#if defined(MD_SOUND_NATIVE) && !defined(MD_TRACE)
        if (m->ext_native) {
            if (!m->wait.length && !md_diag && !md_star_time()) {   /* a wait loop being followed runs instruction by instruction */
                const int ran = m->ext_native(m);
                if (m->branch_at) {
                    if (m->wait_ram) md_wait_branch(m, m->branch_at);
                    m->branch_at = 0;
                }
                if (ran) continue;
            }
        } else if (md_sound_native(m)) continue;
#endif
        md_full_step_interp(m);
    }
}
#endif
