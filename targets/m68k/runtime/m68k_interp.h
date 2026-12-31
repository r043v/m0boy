/* 68000 interpreter, for any machine: included in one C file, after the
 * machine's own header (m68k_cpu.h says what that gives).  Times come from
 * m68k_time.h, semantics from m68k_ops.h: the recompiled C uses the same two,
 * so both count and do the same thing.
 *
 *   m68k_step_interp(m)   one instruction, with the skipping of wait loops
 *   m68k_execute(m, op)   the instruction itself, m->pc past its first word
 *   m68k_idle(...)        the spin of an idle loop
 * m68k_interrupt (m68k_ops.h) enters an interrupt between two steps. */
#ifndef M0BOY_M68K_INTERP_H
#define M0BOY_M68K_INTERP_H
#include <stdlib.h>
#include "m68k_ops.h"
#include "m68k_wait.h"

#ifndef M68K_ADJUST
#define M68K_ADJUST(m, op, c) (c)
#endif
#ifndef M68K_DIAG
#define M68K_DIAG(m, pc) ((void)(m), (void)(pc), 0)
#endif
#ifndef M68K_SEEN
#define M68K_SEEN(m, pc) ((void)0)
#endif

void m68k_execute(M68kMachine *m, uint16_t op);
void m68k_step_interp(M68kMachine *m);
void m68k_idle(M68kMachine *m, unsigned a, unsigned b, uint32_t test_pc, uint32_t branch_pc);

typedef struct { unsigned kind, reg; uint32_t addr, imm; } M68kEa;

static uint16_t m68k_fetch16(M68kMachine *m) { const uint16_t v = M68K_QUIET(m68k_rd16(m, m->pc)); M68K_UNQUIET(); M68K_FETCHED(2u); m->pc += 2u; return v; }
static uint32_t m68k_fetch32(M68kMachine *m) { const uint32_t v = M68K_QUIET(m68k_rd32(m, m->pc)); M68K_UNQUIET(); M68K_FETCHED(4u); m->pc += 4u; return v; }
static uint32_t m68k_index_disp(M68kMachine *m, uint32_t base) {
    const uint16_t ext = m68k_fetch16(m);
    const unsigned reg = (ext >> 12) & 7u;
    int32_t index = (ext & 0x8000u) ? (int32_t)m->a[reg] : (int32_t)m->d[reg];
    if (!(ext & 0x0800u)) index = (int16_t)index;
    return base + (uint32_t)index + (uint32_t)(int32_t)(int8_t)ext;
}
/* Kinds 0..6 as the mode field, 7 absolute or PC-relative, 8 immediate. */
static M68kEa m68k_operand(M68kMachine *m, unsigned bits, unsigned size) {
    M68kEa e = {bits >> 3, bits & 7u, 0, 0};
    switch (e.kind) {
    case 0: case 1: break;
    case 2: e.addr = m->a[e.reg]; break;
    case 3: e.addr = m->a[e.reg]; m->a[e.reg] += size == 1u && e.reg == 7u ? 2u : size; break;
    case 4: m->a[e.reg] -= size == 1u && e.reg == 7u ? 2u : size; e.addr = m->a[e.reg]; break;
    case 5: e.addr = m->a[e.reg] + (uint32_t)(int32_t)(int16_t)m68k_fetch16(m); break;
    case 6: e.addr = m68k_index_disp(m, m->a[e.reg]); break;
    default:
        switch (e.reg) {
        case 0: e.addr = (uint32_t)(int32_t)(int16_t)m68k_fetch16(m); break;
        case 1: e.addr = m68k_fetch32(m); break;
        case 2: { const uint32_t pc = m->pc; e.addr = pc + (uint32_t)(int32_t)(int16_t)m68k_fetch16(m); break; }
        case 3: { const uint32_t pc = m->pc; e.addr = m68k_index_disp(m, pc); break; }
        case 4: e.kind = 8; e.imm = size == 4u ? m68k_fetch32(m) : size == 2u ? m68k_fetch16(m) : (m68k_fetch16(m) & 0xffu); break;
        default: break;             /* m68k_legal let no such opcode through */
        }
    }
    return e;
}
static inline int m68k_read_fault(M68kMachine *m, uint16_t op, uint32_t start, M68kEa e, unsigned size) {
    if (size == 1u || !(e.addr & 1u)) return 0;
    m68k_spend(m, m68k_operand_fault_extra(op, size));
    m68k_operand_error(m, op, start, e.addr, size);
    return 1;
}
static uint32_t m68k_operand_read(M68kMachine *m, M68kEa e, unsigned size) {
    if (e.kind == 0u) return m->d[e.reg] & m68k_mask(size);
    if (e.kind == 1u) return m->a[e.reg] & m68k_mask(size);
    if (e.kind == 8u) return e.imm & m68k_mask(size);
    return m68k_rd(m, e.addr, size);
}
/* Low word first for predecrement moves and long read-modify-write cycles. */
static inline void m68k_wr32_low_first(M68kMachine *m, uint32_t addr, uint32_t v) {
    m68k_wr16(m, addr + 2u, (uint16_t)v);
    if (!m->fault) m68k_wr16(m, addr, (uint16_t)(v >> 16));
}
static void m68k_operand_write(M68kMachine *m, M68kEa e, uint32_t v, unsigned size) {
    if (e.kind == 0u) m68k_setd(m, e.reg, v, size);
    else if (e.kind == 1u) m->a[e.reg] = m68k_sext(v, size);
    else m68k_wr(m, e.addr, size, v);
}
static inline void m68k_rmw_write(M68kMachine *m, M68kEa dst, uint32_t v, unsigned size) {
    if (size == 4u && dst.kind >= 2u) m68k_wr32_low_first(m, dst.addr, v);
    else m68k_operand_write(m, dst, v, size);
}
static uint32_t m68k_operand_address(M68kMachine *m, unsigned bits) {
    return m68k_operand(m, bits, 4).addr;
}

/* What an opcode costs by itself, for all 65536 of them: one load instead of
 * the decode switch; M68K_NO_OPCODE for an illegal one or one of the
 * supervisor's, which are looked at apart (0 is a time: DIVU Dn
 * pays all of its own with the data).  m68k_slow stays set while something is asked at each
 * instruction (diagnostics) and until the table is there; every thread would
 * write the same bytes, and it is only cleared after the last one. */
enum { M68K_NO_OPCODE = 255 };
static uint8_t m68k_times[65536];
static int m68k_slow = 1;
static unsigned m68k_op_time(uint16_t op) {
    return m68k_legal(op) && !m68k_privileged(op) ? M68K_OP_TIME(op) : (unsigned)M68K_NO_OPCODE;
}
static __attribute__((noinline, cold)) unsigned m68k_slow_time(M68kMachine *m, uint32_t pc, uint16_t op) {
    static int ready, wide;
    if (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE)) {
        int over = 0;
        for (unsigned i = 0; i < 65536u; ++i) {
            const unsigned time = m68k_op_time((uint16_t)i);
            m68k_times[i] = (uint8_t)time;
            over |= time > 255u || (time == M68K_NO_OPCODE && m68k_legal((uint16_t)i) && !m68k_privileged((uint16_t)i));
        }
        wide = over;
        __atomic_store_n(&ready, 1, __ATOMIC_RELEASE);
    }
    if (!M68K_DIAG(m, pc) && !wide) __atomic_store_n(&m68k_slow, 0, __ATOMIC_RELEASE);
    return m68k_op_time(op);
}

void m68k_execute(M68kMachine *m, uint16_t op) {
    const unsigned top = op >> 12, reg = (op >> 9) & 7u, bits = op & 63u, mode = (op >> 3) & 7u;
    const uint32_t start = m->fault_pc;
    unsigned size;
    m->last_opcode = op;
    m->insn_cycles = m->cycles;
    unsigned time = __builtin_expect(__atomic_load_n(&m68k_slow, __ATOMIC_ACQUIRE), 0) ? m68k_slow_time(m, start, op) : m68k_times[op];
    ++m->instructions;
    if (__builtin_expect(time == M68K_NO_OPCODE, 0)) {
        /* Illegal (lines A and F have their vectors), or the supervisor's in user mode: its own address is stacked. */
        const int legal = m68k_legal(op);
        if (!legal || !(m->sr & M68K_S)) {
            m68k_spend(m, 34u);
            m68k_exception(m, legal ? 8u : top == 10u ? 10u : top == 15u ? 11u : 4u, start);
            return;
        }
        time = M68K_OP_TIME(op);
    }
    m68k_spend(m, M68K_ADJUST(m, op, time));
    switch (top) {
    case 1: case 2: case 3: {
        size = top == 1u ? 1u : top == 2u ? 4u : 2u;
        const M68kEa src = m68k_operand(m, bits, size);
        if (m68k_read_fault(m, op, start, src, size)) return;
        const uint32_t v = m68k_operand_read(m, src, size);
        const unsigned dmode = (op >> 6) & 7u;
        if (dmode == 1u) { m->a[reg] = m68k_sext(v, size); return; }
        const M68kEa dst = m68k_operand(m, dmode << 3 | reg, size);
        if (size != 1 && (dst.addr & 1u)) {
            m68k_transfer_error(m, op, start, dst.addr, size, m->pc - start, v);
            return;
        }
        if (size == 4u && dmode == 4u) m68k_wr32_low_first(m, dst.addr, v);
        else m68k_operand_write(m, dst, v, size);
        m68k_logic(m, v, size);
        return;
    }
    case 7:
        m->d[reg] = (uint32_t)(int32_t)(int8_t)op;
        m68k_logic(m, m->d[reg], 4);
        return;
    case 6: {
        const unsigned cc = (op >> 8) & 15u;
        int32_t disp = (int8_t)op;
        if (!(op & 255u)) disp = (int16_t)m68k_fetch16(m);
        const uint32_t target = start + 2u + (uint32_t)disp;
        // a flow change with no extension word consumed (Bcc.b, BRA.b, BSR.b) discards the already prefetched next word:
        // one more bus read than the instruction's own words (its wait states; the 68000 manual's read counts)
        const unsigned flush = (op & 255u) ? M68K_READ_WAIT(m) : 0u;
        if (cc == 1u) { m68k_push32(m, m->pc); if (m->fault) return; }
        if (cc > 1u && !m68k_cc(m, cc)) return;
        m68k_spend(m, (cc > 1u ? (unsigned)(int)m68k_branch_taken(op) : 0u) + flush);
        if (target & 1u) {
            m68k_spend(m, 50u);
            m68k_branch_error(m, op, start + 2u, target);
        } else m->pc = target;
        return;
    }
    case 5:
        if ((op & 0x00c0u) == 0x00c0u) {
            const unsigned cc = (op >> 8) & 15u;
            if (mode == 1u) {
                const int16_t disp = (int16_t)m68k_fetch16(m);
                if (m68k_cc(m, cc)) return;
                /* The target fetch precedes the counter update. */
                if (disp & 1) {
                    m68k_spend(m, 50 + M68K_DBCC_LOOP);
                    m68k_branch_error(m, op, m->pc, start + 2u + (uint32_t)(int32_t)disp);
                    return;
                }
                const uint16_t v = (uint16_t)(m->d[op & 7u] - 1u);
                m68k_setd(m, op & 7u, v, 2);
                if (v != 0xffffu) { m68k_spend(m, (unsigned)M68K_DBCC_LOOP); m->pc = start + 2u + (uint32_t)(int32_t)disp; }
                else m68k_spend(m, M68K_DBCC_EXPIRED);
                return;
            }
            const int t = m68k_cc(m, cc);
            if (t && mode == 0u) m68k_spend(m, M68K_SCC_TRUE_DN);
            m68k_operand_write(m, m68k_operand(m, bits, 1), t ? 0xffu : 0u, 1);
            return;
        } else {
            size = 1u << ((op >> 6) & 3u);
            const uint32_t v = reg ? reg : 8u;
            if (mode == 1u) { m->a[op & 7u] += (op & 0x0100u) ? (uint32_t)-v : v; return; }
            const M68kEa dst = m68k_operand(m, bits, size);
            if (m68k_read_fault(m, op, start, dst, size)) return;
            const uint32_t old = m68k_operand_read(m, dst, size);
            m68k_rmw_write(m, dst, (op & 0x0100u) ? m68k_sub(m, old, v, size) : m68k_add(m, old, v, size), size);
            return;
        }
    case 0: {
        if ((op & 0x0138u) == 0x0108u) {                   /* MOVEP */
            const uint32_t at = m->a[op & 7u] + (uint32_t)(int32_t)(int16_t)m68k_fetch16(m);
            const unsigned n = (op & 0x0040u) ? 4u : 2u;
            if (op & 0x0080u)
                for (unsigned i = 0; i < n; ++i) m68k_wr8(m, at + 2u * i, (uint8_t)(m->d[reg] >> (8u * (n - 1u - i))));
            else {
                uint32_t v = 0;
                for (unsigned i = 0; i < n; ++i) v = v << 8 | m68k_rd8(m, at + 2u * i);
                m68k_setd(m, reg, v, n);
            }
            return;
        }
        if ((op & 0x0100u) || (op & 0x0f00u) == 0x0800u) {  /* BTST/BCHG/BCLR/BSET */
            unsigned bit = (op & 0x0100u) ? m->d[reg] : (m68k_fetch16(m) & 0xffu);
            const unsigned kind = (op >> 6) & 3u;
            size = mode == 0u ? 4u : 1u;
            const M68kEa dst = m68k_operand(m, bits, size);
            if (mode == 0u && kind) m68k_spend(m, m68k_bit_surcharge(bit));
            bit &= size == 4u ? 31u : 7u;
            const uint32_t old = m68k_operand_read(m, dst, size), b = 1u << bit;
            m->sr = (uint16_t)((m->sr & ~M68K_Z) | (old & b ? 0 : M68K_Z));
            if (kind) m68k_operand_write(m, dst, kind == 1u ? old ^ b : kind == 2u ? old & ~b : old | b, size);
            return;
        }
        if ((op & 0xffbfu) == 0x003cu || (op & 0xffbfu) == 0x023cu || (op & 0xffbfu) == 0x0a3cu) {
            const uint16_t v = m68k_fetch16(m);
            const unsigned k = (op >> 9) & 7u;
            if (op & 0x0040u) {                              /* to SR */
                m68k_set_sr(m, k == 0u ? m->sr | v : k == 1u ? m->sr & v : m->sr ^ v);
            } else {
                const uint16_t c = v & 0x1fu;
                m->sr = (uint16_t)(k == 0u ? m->sr | c : k == 1u ? m->sr & (0xffe0u | c) : m->sr ^ c);
            }
            return;
        }
        const unsigned k = (op >> 9) & 7u;
        size = (op >> 6) & 3u;
        size = 1u << size;
        const uint32_t imm = size == 4u ? m68k_fetch32(m) : (m68k_fetch16(m) & m68k_mask(size));
        const M68kEa dst = m68k_operand(m, bits, size);
        if (m68k_read_fault(m, op, start, dst, size)) return;
        const uint32_t old = m68k_operand_read(m, dst, size);
        switch (k) {
        case 0: { const uint32_t r = old | imm; m68k_rmw_write(m, dst, r, size); m68k_logic(m, r, size); break; }
        case 1: { const uint32_t r = old & imm; m68k_rmw_write(m, dst, r, size); m68k_logic(m, r, size); break; }
        case 2: m68k_rmw_write(m, dst, m68k_sub(m, old, imm, size), size); break;
        case 3: m68k_rmw_write(m, dst, m68k_add(m, old, imm, size), size); break;
        case 5: { const uint32_t r = old ^ imm; m68k_rmw_write(m, dst, r, size); m68k_logic(m, r, size); break; }
        default: m68k_cmp(m, old, imm, size); break;
        }
        return;
    }
    case 4: {
        switch (op) {
        case 0x4e70: return;                                 /* RESET: devices only */
        case 0x4e71: return;
        case 0x4e72: { const uint16_t v = m68k_fetch16(m); m68k_set_sr(m, v); m->stopped = 1; return; }
        case 0x4e73: {
            const uint16_t sr = m68k_pop16(m);
            m->pc = m68k_pop32(m);
            m68k_spend(m, M68K_READ_WAIT(m));
            m68k_set_sr(m, sr);
            if (m->pc & 1u) {
                m68k_spend(m, 50);
                m68k_branch_error(m, op, start + 2u, m->pc);
            }
            return;
        }
        case 0x4e75: {
            const uint32_t target = m68k_pop32(m);
            m68k_spend(m, M68K_READ_WAIT(m) ? (unsigned)-4 : 0u);
            if (target & 1u) {
                m68k_spend(m, 50);
                m68k_branch_error(m, op, start + 2u, target);
            } else m->pc = target;
            return;
        }
        case 0x4e76: if (m->sr & M68K_V) { m68k_spend(m, 30); m68k_exception(m, 7, m->pc); } return;
        case 0x4e77: {
            const uint16_t ccr = m68k_pop16(m);
            m->sr = (uint16_t)((m->sr & 0xff00u) | (ccr & 0x1fu));
            const uint32_t target = m68k_pop32(m);
            m68k_spend(m, M68K_READ_WAIT(m));
            if (target & 1u) {
                m68k_spend(m, 50);
                m68k_branch_error(m, op, start + 2u, target);
            } else m->pc = target;
            return;
        }
        default: break;
        }
        if ((op & 0xfff0u) == 0x4e40u) { m68k_exception(m, 32u + (op & 15u), m->pc); return; }
        if ((op & 0xfff8u) == 0x4e50u) {
            const int16_t disp = (int16_t)m68k_fetch16(m);
            m68k_push32(m, m->a[op & 7u]);
            m->a[op & 7u] = m->a[7];
            m->a[7] += (uint32_t)(int32_t)disp;
            return;
        }
        if ((op & 0xfff8u) == 0x4e58u) {
            const uint32_t frame = m->a[op & 7u];
            if (frame & 1u) m68k_transfer_error(m, op, start, frame, 4, 0, 0);
            else { m->a[7] = frame; m->a[op & 7u] = m68k_pop32(m); }
            return;
        }
        if ((op & 0xfff0u) == 0x4e60u) {
            if (op & 8u) m->a[op & 7u] = m->usp; else m->usp = m->a[op & 7u];
            return;
        }
        if ((op & 0xffc0u) == 0x4e80u || (op & 0xffc0u) == 0x4ec0u) {
            const uint32_t target = m68k_operand_address(m, bits);
            const int call = !(op & 0x0040u);
            if (call && !(target & 1u)) m68k_push32(m, m->pc);
            if (mode == 2u) m68k_spend(m, M68K_READ_WAIT(m));
            else if (!(op & 0x0040u)) m68k_spend(m, M68K_READ_WAIT(m) ? (unsigned)-2 : 0u);   // JSR with an extension word: Saturnus 20 cycles for (d16,PC)   // (An): no extension word, the prefetched one is discarded
            if (target & 1u) {
                m68k_spend(m, call ? 42u : 50u);
                m68k_branch_error(m, op, call ? m->pc : start + 2u, target);
            } else m->pc = target;
            return;
        }
        if ((op & 0xf1c0u) == 0x41c0u) { m->a[reg] = m68k_operand_address(m, bits); return; }
        if ((op & 0xf1c0u) == 0x4180u) {                     /* CHK.W */
            const M68kEa src = m68k_operand(m, bits, 2);
            if (m68k_read_fault(m, op, start, src, 2)) return;
            const int16_t bound = (int16_t)m68k_operand_read(m, src, 2), v = (int16_t)m->d[reg];
            const unsigned trap = m68k_chk(&m->sr, v, bound);
            if (trap) {
                m68k_spend(m, trap);
                m68k_exception(m, 6, m->pc);
            }
            return;
        }
        if ((op & 0xfff8u) == 0x4840u) {
            const uint32_t v = m->d[op & 7u];
            m->d[op & 7u] = v << 16 | v >> 16;
            m68k_logic(m, m->d[op & 7u], 4);
            return;
        }
        if ((op & 0xffc0u) == 0x4840u) { m68k_push32(m, m68k_operand_address(m, bits)); return; }
        if ((op & 0xffb8u) == 0x4880u) {
            const unsigned r = op & 7u;
            if (op & 0x0040u) { m->d[r] = (uint32_t)(int32_t)(int16_t)m->d[r]; m68k_logic(m, m->d[r], 4); }
            else { m68k_setd(m, r, (uint32_t)(int32_t)(int8_t)m->d[r], 2); m68k_logic(m, m->d[r], 2); }
            return;
        }
        if ((op & 0xfb80u) == 0x4880u) {                     /* MOVEM */
            size = (op & 0x0040u) ? 4u : 2u;
            const uint16_t list = m68k_fetch16(m);
            const unsigned ar = op & 7u;
            uint32_t addr = mode == 3u || mode == 4u ? m->a[ar] : m68k_operand_address(m, bits);
            if ((list || (op & 0x400u)) && (addr & 1u)) {
                m68k_transfer_error(m, op, start, addr, size, m->pc - start, 0);
                return;
            }
            unsigned count = 0;
            for (uint16_t l = list; l; l &= (uint16_t)(l - 1u)) ++count;
            m68k_spend(m, count * (size == 4u ? 8u : 4u));
            if (mode == 4u) {                                /* registers to -(An), A7 first */
                for (unsigned r = 0; r < 16u; ++r) if (list & (1u << r)) {
                    addr -= size;
                    const uint32_t v = r < 8u ? m->a[7u - r] : m->d[15u - r];
                    if (size == 4u) m68k_wr32_low_first(m, addr, v);
                    else m68k_wr16(m, addr, (uint16_t)v);
                    if (m->fault) break;
                }
                m->a[ar] = addr;
                return;
            }
            if (op & 0x0400u) {
                for (unsigned r = 0; r < 16u; ++r) if (list & (1u << r)) {
                    const uint32_t v = m68k_sext(m68k_rd(m, addr, size), size);
                    addr += size;
                    if (r < 8u) m->d[r] = v; else m->a[r - 8u] = v;
                }
                if (mode == 3u) m->a[ar] = addr;
            } else
                for (unsigned r = 0; r < 16u; ++r) if (list & (1u << r)) {
                    m68k_wr(m, addr, size, r < 8u ? m->d[r] : m->a[r - 8u]);
                    addr += size;
                }
            return;
        }
        if ((op & 0xffc0u) == 0x40c0u || (op & 0xffc0u) == 0x44c0u || (op & 0xffc0u) == 0x46c0u) {
            const M68kEa ea = m68k_operand(m, bits, 2);
            if (m68k_read_fault(m, op, start, ea, 2)) return;
            if (!(op & 0x0400u)) m68k_operand_write(m, ea, m->sr, 2);
            else {
                const uint16_t v = (uint16_t)m68k_operand_read(m, ea, 2);
                if (op & 0x0200u) m68k_set_sr(m, v);
                else m->sr = (uint16_t)((m->sr & 0xff00u) | (v & 0x1fu));
            }
            return;
        }
        if ((op & 0xffc0u) == 0x4800u) {                     /* NBCD */
            const M68kEa dst = m68k_operand(m, bits, 1);
            m68k_operand_write(m, dst, m68k_sbcd(m, 0, (uint8_t)m68k_operand_read(m, dst, 1)), 1);
            return;
        }
        if ((op & 0xffc0u) == 0x4ac0u) {                     /* TAS */
            const M68kEa dst = m68k_operand(m, bits, 1);
            const uint32_t v = m68k_operand_read(m, dst, 1);
            m68k_logic(m, v, 1);
            m68k_operand_write(m, dst, v | 0x80u, 1);
            return;
        }
        const unsigned k = (op >> 8) & 15u;
        size = (op >> 6) & 3u;
        size = 1u << size;
        const M68kEa dst = m68k_operand(m, bits, size);
        if (m68k_read_fault(m, op, start, dst, size)) return;
        const uint32_t old = m68k_operand_read(m, dst, size);
        uint32_t result;
        switch (k) {
        case 0: result = m68k_subx(m, 0, old, size); break;
        case 2: result = 0; break; /* CLR also reads the destination. */
        case 4: result = m68k_sub(m, 0, old, size); break;
        case 6: result = ~old; break;
        default: m68k_logic(m, old, size); return; /* TST */
        }
        m68k_rmw_write(m, dst, result, size);
        if (k == 2u || k == 6u) m68k_logic(m, result, size);
        return;
    }
    case 8: case 9: case 11: case 12: case 13: {
        const unsigned opmode = (op >> 6) & 7u;
        if ((top == 9u || top == 11u || top == 13u) && (opmode == 3u || opmode == 7u)) {
            size = opmode == 3u ? 2u : 4u;
            const M68kEa src = m68k_operand(m, bits, size);
            if (m68k_read_fault(m, op, start, src, size)) return;
            const uint32_t v = m68k_sext(m68k_operand_read(m, src, size), size);
            if (top == 9u) m->a[reg] -= v;
            else if (top == 13u) m->a[reg] += v;
            else m68k_cmp(m, m->a[reg], v, 4);
            return;
        }
        if ((top == 8u || top == 12u) && (opmode == 3u || opmode == 7u)) {
            const M68kEa src = m68k_operand(m, bits, 2);
            if (m68k_read_fault(m, op, start, src, 2)) return;
            const uint16_t v = (uint16_t)m68k_operand_read(m, src, 2);
            if (top == 12u) { if (opmode == 3u) m68k_mulu(m, reg, v); else m68k_muls(m, reg, v); }
            else if (opmode == 3u) m68k_divu(m, reg, v, m->pc);
            else m68k_divs(m, reg, v, m->pc);
            return;
        }
        if ((top == 8u || top == 12u) && opmode == 4u && mode <= 1u) {   /* SBCD/ABCD */
            const unsigned ry = op & 7u;
            if (!mode) {
                const uint8_t r = top == 8u ? m68k_sbcd(m, (uint8_t)m->d[reg], (uint8_t)m->d[ry])
                                            : m68k_abcd(m, (uint8_t)m->d[reg], (uint8_t)m->d[ry]);
                m68k_setd(m, reg, r, 1);
            } else {
                m->a[ry] -= ry == 7u ? 2u : 1u;
                const uint8_t src = m68k_rd8(m, m->a[ry]);
                m->a[reg] -= reg == 7u ? 2u : 1u;
                const uint8_t dst = m68k_rd8(m, m->a[reg]);
                m68k_wr8(m, m->a[reg], top == 8u ? m68k_sbcd(m, dst, src) : m68k_abcd(m, dst, src));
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
                const uint32_t r = top == 9u ? m68k_subx(m, m->d[reg], m->d[ry], size) : m68k_addx(m, m->d[reg], m->d[ry], size);
                m68k_setd(m, reg, r, size);
            } else {
                m->a[ry] -= size == 1u && ry == 7u ? 2u : size;
                if (size != 1 && (m->a[ry] & 1u)) {
                    m68k_transfer_error(m, op, start, m->a[ry], size, 0, 0);
                    return;
                }
                const uint32_t src = m68k_rd(m, m->a[ry], size);
                m->a[reg] -= size == 1u && reg == 7u ? 2u : size;
                if (size != 1 && (m->a[reg] & 1u)) {
                    m68k_transfer_error(m, op, start, m->a[reg], size, 1, 0);
                    return;
                }
                const uint32_t dst = m68k_rd(m, m->a[reg], size);
                const uint32_t result = top == 9u ? m68k_subx(m, dst, src, size) : m68k_addx(m, dst, src, size);
                if (size == 4u) m68k_wr32_low_first(m, m->a[reg], result);
                else m68k_wr(m, m->a[reg], size, result);
            }
            return;
        }
        if (top == 11u && opmode >= 4u && mode == 1u) {    /* CMPM */
            size = 1u << (opmode - 4u);
            const unsigned ry = op & 7u;
            if (size != 1 && (m->a[ry] & 1u)) {
                m68k_transfer_error(m, op, start, m->a[ry], size, 0, 0);
                return;
            }
            const uint32_t src = m68k_rd(m, m->a[ry], size);
            m->a[ry] += size == 1u && ry == 7u ? 2u : size;
            if (size != 1 && (m->a[reg] & 1u)) {
                m68k_transfer_error(m, op, start, m->a[reg], size, 1, 0);
                return;
            }
            const uint32_t dst = m68k_rd(m, m->a[reg], size);
            m->a[reg] += size == 1u && reg == 7u ? 2u : size;
            m68k_cmp(m, dst, src, size);
            return;
        }
        if (top == 11u && opmode >= 4u) {                  /* EOR */
            size = 1u << (opmode - 4u);
            const M68kEa dst = m68k_operand(m, bits, size);
            if (m68k_read_fault(m, op, start, dst, size)) return;
            const uint32_t r = m68k_operand_read(m, dst, size) ^ m->d[reg];
            m68k_rmw_write(m, dst, r, size);
            m68k_logic(m, r, size);
            return;
        }
        if (top == 11u) {                                  /* CMP */
            size = 1u << opmode;
            const M68kEa src = m68k_operand(m, bits, size);
            if (m68k_read_fault(m, op, start, src, size)) return;
            m68k_cmp(m, m->d[reg], m68k_operand_read(m, src, size), size);
            return;
        }
        size = 1u << (opmode & 3u);
        const M68kEa operand = m68k_operand(m, bits, size);
        if (m68k_read_fault(m, op, start, operand, size)) return;
        if (opmode <= 2u) {
            const uint32_t v = m68k_operand_read(m, operand, size), old = m->d[reg];
            uint32_t r;
            if (top == 8u) { r = old | v; m68k_logic(m, r, size); }
            else if (top == 12u) { r = old & v; m68k_logic(m, r, size); }
            else if (top == 9u) r = m68k_sub(m, old, v, size);
            else r = m68k_add(m, old, v, size);
            m68k_setd(m, reg, r, size);
        } else {
            const uint32_t old = m68k_operand_read(m, operand, size), v = m->d[reg];
            uint32_t r;
            if (top == 8u) { r = old | v; m68k_logic(m, r, size); }
            else if (top == 12u) { r = old & v; m68k_logic(m, r, size); }
            else if (top == 9u) r = m68k_sub(m, old, v, size);
            else r = m68k_add(m, old, v, size);
            m68k_rmw_write(m, operand, r, size);
        }
        return;
    }
    case 14: {
        if (((op >> 6) & 3u) == 3u) {                     /* memory, one bit, word */
            const M68kEa dst = m68k_operand(m, bits, 2);
            if (m68k_read_fault(m, op, start, dst, 2)) return;
            const uint32_t v = m68k_operand_read(m, dst, 2);
            m68k_operand_write(m, dst, m68k_shift(m, (op >> 9) & 3u, !!(op & 0x0100u), v, 1, 2), 2);
            return;
        }
        size = 1u << ((op >> 6) & 3u);
        unsigned count;
        if (op & 0x0020u) { count = m->d[reg] & 63u; m68k_spend(m, 2u * count); }
        else count = reg ? reg : 8u;
        const unsigned r = op & 7u;
        m68k_setd(m, r, m68k_shift(m, (op >> 3) & 3u, !!(op & 0x0100u), m->d[r], count, size), size);
        return;
    }
    default: break;   /* lines A and F: illegal, gone above */
    }
}

void m68k_step_interp(M68kMachine *m) {
    if (m->fault) return;
    if (m->wait.length) m68k_wait_step(m, m->pc);
    ++m->fallback_hits;
    const uint32_t pc = m->pc;
    m->fault_pc = pc;
    M68K_SEEN(m, pc);
    const uint16_t op = M68K_QUIET(m68k_rd16(m, pc));   /* timed by m68k_execute */
    M68K_UNQUIET();
    m->pc = pc + 2u;
    if (m->fault) return;
#ifdef M68K_TRACE
    M68K_TRACE.fetched = 0;
    if (M68K_TRACE.step) M68K_TRACE.step(M68K_TRACE.user, m, pc, op);
    if (m->fault) return;   /* a budget cut: the instruction must not run (its effects would replay) */
    const uint8_t handled = M68K_TRACE.handled;   /* HLE: the step hook already applied the effect */
    M68K_TRACE.handled = 0;
#else
    const uint8_t handled = 0;
#endif
    if (!handled) m68k_execute(m, op);
#ifdef M68K_TRACE
    if (M68K_TRACE.end) M68K_TRACE.end(M68K_TRACE.user, m, pc, m->pc);
#endif
    if (m->wait_ram && !m->wait.length && (op & 0xf000u) == 0x6000u && m->pc <= pc && pc - m->pc < 48u)
        m68k_wait_branch(m, pc);
#if defined(M68K_ROM) && !defined(M0_NO_WAIT_SHORTCUT)
#ifndef M68K_ROM_FLAT   /* 0 where M68K_ROM[pc] is not what the CPU fetches at pc (a banked cartridge) */
#define M68K_ROM_FLAT(pc) 1
#endif
    /* An idle loop's test just ran: spend the rest of the spin at once, as
     * the recompiled loop does (m68k_idle_loop). */
    if (((op & 0xff00u) == 0x4a00u || (op & 0xff00u) == 0x0800u || (op & 0xff00u) == 0x0c00u) &&
        pc < M68K_ROM_SIZE && M68K_ROM_FLAT(pc) && m->frame_cycles < m->slice_limit) {
        static int no_idle = -1;
        if (no_idle < 0) no_idle = getenv("MD_NO_IDLE") != NULL;   /* diagnostic: step idle loops instruction by instruction */
        const unsigned len = no_idle ? 0u : m68k_idle_loop(M68K_ROM, M68K_ROM_SIZE, M68K_IDLE_RAM, pc);
        if (len) {
            const uint16_t bop = M68K_QUIET(m68k_rd16(m, pc + len));
            M68K_UNQUIET();
            if (m68k_cc(m, (bop >> 8) & 15u)) m68k_idle(m, m68k_cycles(op), 10u, pc, pc + len);
        }
    }
#endif
}

/* The spin of an idle loop, entered just after its test (time `a`, the
 * branch back taking `b`): ends where stepping would have, on the first
 * instruction boundary at or past the slice's end. */
void m68k_idle(M68kMachine *m, unsigned a, unsigned b, uint32_t test_pc, uint32_t branch_pc) {
    const uint32_t left = m->slice_limit - m->frame_cycles, p = a + b, q = left / p, r = left % p;
    if (!r) { m68k_spend(m, q * p); m->pc = branch_pc; }
    else if (r <= b) { m68k_spend(m, q * p + b); m->pc = test_pc; }
    else { m68k_spend(m, (q + 1u) * p); m->pc = branch_pc; }
}

#endif
