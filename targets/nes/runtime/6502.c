/* 6502 interpreter, after the repo's Z80 core's model: cycle counts per
 * the documented table (page-cross penalties where they apply), no decimal
 * mode (the 2A03 has none), NMI on the host's edge and IRQ level-sampled.
 * The unofficial opcodes are run as the NMOS part runs them (the unstable
 * ones only keep their length and cycles, a JAM stays on its byte). */
#if __has_include("nes_config.h") /* a generated project's: NES_NATIVE */
#ifndef M0_TL
#define M0_TL   /* deepeel builds with -DM0_TL=__thread: one machine per worker thread */
#endif
#include "nes_config.h"
#endif
#include "6502.h"
#include "nes_native.h"
#ifdef NES_TRACE
#include "nes_trace.h"
M0_TL NesTrace nes_trace;
#endif
#if defined(NES_NATIVE) || defined(NES_TRACE)
#include "m0_partial_cov.h"
#endif
#ifdef M0_COV_AVAILABLE
#define NES_COV_HEADER "# deepeel nes coverage v1: bank offset flags hits @address ~context\n"
/* the instruction about to be interpreted, in nes_host's --coverage format;
 * `d`: not reached by falling from the previous one, so it needs an entry */
static void nes_cov_report(const nes6502_t *cpu, uint16_t pc, int entry) {
    const int fixed = !cpu->banked || pc >= 0xC000u;
    const unsigned long rom = NES_PRG_AT(cpu, pc);
    if (!m0_cov_fresh((uint64_t)rom << 17 | (uint64_t)pc << 1 | (unsigned)entry)) return;
    (void)fixed;
    m0_cov_add_v1_fields(rom, (unsigned)(rom >> 14), (unsigned)(rom & 0x3fffu),
                         1u | 32u | (entry ? 2u : 0u), 1, pc, 4,
                         (rom >> 14) & 0xffu, 2);
}
#ifdef NES_TRACE
static void nes_cov_trace(const nes6502_t *cpu, uint16_t pc) {
    static __thread uint16_t last;
    if (pc < 0x8000u || !m0_cov_on(NES_COV_HEADER)) return;
    nes_cov_report(cpu, pc, (uint16_t)(pc - last - 1u) > 2u);
    last = pc;
}
#endif
#endif
#ifdef NES_COVERAGE
#include <stdio.h>
#include <stdlib.h>
#endif

/* The interpreter's hot state — PC, the stack pointer and the bus's two
 * hot windows — lives in nes6502_run's locals, in registers: a read is a
 * compare, a mask and a load (nes_rd's pointer chase through the machine
 * cost a third of the interpreter's cycles).  The opcode table and the
 * helpers below are macros over those locals; they exist only inside the
 * run loop's reach, which nes6502_reset steps around with nes_rd. */
#ifndef NES_TRACE
#define rd(cpu, at) (__extension__({ (void)(cpu); uint16_t a_ = (at); \
    a_ < 0x2000u ? ram_[a_ & 0x7FFu] \
    : a_ >= 0x8000u ? prg_[NES_PRG_AT(cpu, a_)] \
    : nes_bus_read(a_); }))
#define wr(cpu, at, v) do { (void)(cpu); uint16_t a_ = (at); \
    if (a_ < 0x2000u) ram_[a_ & 0x7FFu] = (v); else nes_bus_write(a_, (v)); } while (0)
#else
/* the traced variants: every data read and write goes through the hook
 * (the fetch and the stack stay out), and a stop ends the slice at the
 * next instruction boundary with only the cycles actually consumed */
#define NES_T_RD(cpu, a_, v_) do { if (nes_trace.rd) nes_trace.rd(nes_trace.user, (a_), (v_)); } while (0)
#define NES_T_WR(cpu, a_, v) do { if (nes_trace.wr) nes_trace.wr(nes_trace.user, (a_), (v)); } while (0)
#define rd(cpu, at) (__extension__({ (void)(cpu); uint16_t a_ = (at); \
    uint8_t v_ = a_ < 0x2000u ? ram_[a_ & 0x7FFu] \
    : a_ >= 0x8000u ? prg_[NES_PRG_AT(cpu, a_)] \
    : nes_bus_read(a_); \
    NES_T_RD(cpu, a_, v_); v_; }))
/* the value is evaluated once: ROR/ROL carry side effects must not run twice */
#define wr(cpu, at, v) do { (void)(cpu); uint16_t a_ = (at); uint8_t wv_ = (uint8_t)(v); NES_T_WR(cpu, a_, wv_); \
    if (a_ < 0x2000u) ram_[a_ & 0x7FFu] = wv_; else nes_bus_write(a_, wv_); } while (0)
#endif
#define push(cpu, v) do { (void)(cpu); ram_[0x100u | s_] = (v); s_--; } while (0)
#define pop(cpu) ram_[0x100u | ++s_]
#define set_zn(cpu, v) nes_zn(cpu, v)
#define adc(cpu, m) nes_adc(cpu, m)
#define sbc(cpu, m) nes_sbc(cpu, m)
#define cmp(cpu, r, m) nes_cmp(cpu, r, m)

#define A cpu->a
#define X cpu->x
#define Y cpu->y
#define P cpu->p

/* addressing modes, computed only when the opcode needs them (a 16-bit
 * pointer read inside the zero page wraps at $FF -> $00) */
#define A_ZP() rd(cpu, (uint16_t)(pc_ + 1))
#define A_ZPX() (uint16_t)(uint8_t)(A_ZP() + X)
#define A_ZPY() (uint16_t)(uint8_t)(A_ZP() + Y)
#define A_ABS() (uint16_t)(rd(cpu, (uint16_t)(pc_ + 1)) | (rd(cpu, (uint16_t)(pc_ + 2)) << 8))
#define A_IZX() (__extension__({ unsigned b_ = (unsigned)(uint8_t)(A_ZP() + X); \
    (uint16_t)(rd(cpu, (uint16_t)b_) | (rd(cpu, (uint16_t)((b_ + 1) & 0xFFu)) << 8)); }))
#define A_IZY() (__extension__({ unsigned b_ = (unsigned)A_ZP() & 0xFFu; \
    (uint16_t)(rd(cpu, (uint16_t)b_) | (rd(cpu, (uint16_t)((b_ + 1) & 0xFFu)) << 8)); }))
/* the page-cross penalty: the high byte of the effective address changed */
#define CROSS(a, b) ((((uint16_t)(a) ^ (uint16_t)(b)) & 0xFF00u) ? 1u : 0u)
/* the partially fixed address an indexed access presents before the carry
 * is applied: reads on a page cross and indexed stores read it as a dummy */
#define PARTIAL_ADDR(b, i) ((uint16_t)(((b) & 0xFF00u) | (((b) + (i)) & 0x00FFu)))
/* A dummy read is observable only on the bus's side-effecting window (PPU,
 * APU, open bus/WRAM).  RAM and cartridge reads are pure; tracing keeps
 * every dummy access for the explorer. */
#ifdef NES_TRACE
#define NES_DUMMY_RD(addr) ((void)rd(cpu, (addr)))
#else
#define NES_DUMMY_RD(addr) do { \
    const uint16_t dummy_a_ = (uint16_t)(addr); \
    if (dummy_a_ >= 0x2000u && dummy_a_ < 0x8000u) (void)rd(cpu, dummy_a_); \
} while (0)
#endif
#ifdef NES_TRACE
#define NES_DUMMY_STORE(b_, i_) NES_DUMMY_RD(PARTIAL_ADDR(b_, i_))
#else
#define NES_DUMMY_STORE(b_, i_) do { \
    if ((b_) >= 0x2000u && (b_) < 0x8000u) NES_DUMMY_RD(PARTIAL_ADDR(b_, i_)); \
} while (0)
#endif
#define RD_ABS_IDX(base_expr, idx_expr) (__extension__({ \
    const uint16_t b_ = (base_expr), i_ = (uint16_t)(idx_expr); \
    const uint16_t t_ = (uint16_t)(b_ + i_); \
    if (CROSS(b_, t_)) NES_DUMMY_RD(PARTIAL_ADDR(b_, i_)); \
    rd(cpu, t_); }))
#define WR_ABS_IDX(base_expr, idx_expr, val_expr) do { \
    const uint16_t b_ = (base_expr), i_ = (uint16_t)(idx_expr); \
    const uint16_t t_ = (uint16_t)(b_ + i_); \
    const uint8_t v_ = (uint8_t)(val_expr); \
    NES_DUMMY_STORE(b_, i_); \
    wr(cpu, t_, v_); } while (0)
#define RD_IZY_IDX(idx_expr) (__extension__({ \
    const uint16_t b_ = A_IZY(), i_ = (uint16_t)(idx_expr); \
    const uint16_t t_ = (uint16_t)(b_ + i_); \
    if (CROSS(b_, t_)) NES_DUMMY_RD(PARTIAL_ADDR(b_, i_)); \
    rd(cpu, t_); }))
#define WR_IZY_IDX(idx_expr, val_expr) do { \
    const uint16_t b_ = A_IZY(), i_ = (uint16_t)(idx_expr); \
    const uint16_t t_ = (uint16_t)(b_ + i_); \
    const uint8_t v_ = (uint8_t)(val_expr); \
    NES_DUMMY_STORE(b_, i_); \
    wr(cpu, t_, v_); } while (0)
/* read-modify-write instructions present the old value on the bus before
 * the new one; RAM has no side effect so only tracing keeps the old write,
 * and $4014 starts one OAM DMA from the final write only */
#ifdef NES_TRACE
#define NES_RMW_OLD(at) ((at) != 0x4014u)
#else
#define NES_RMW_OLD(at) ((at) >= 0x2000u && (at) != 0x4014u) /* mapper registers too */
#endif
#define RMW_WRITE(cpu, at, oldv, newv) do { \
    const uint16_t rmw_at_ = (uint16_t)(at); \
    const uint8_t rmw_old_ = (uint8_t)(oldv), rmw_new_ = (uint8_t)(newv); \
    if (NES_RMW_OLD(rmw_at_)) wr(cpu, rmw_at_, rmw_old_); \
    wr(cpu, rmw_at_, rmw_new_); } while (0)
#ifdef NES_TRACE
#define RMW_RAM(cpu, at, oldv, newv) RMW_WRITE(cpu, at, oldv, newv)
#else
#define RMW_RAM(cpu, at, oldv, newv) wr(cpu, at, newv)
#endif
#define ASL(m) ((P = (P & ~NES_P_C) | ((m) >> 7), (uint8_t)((m) << 1)))
#define LSR(m) ((P = (P & ~NES_P_C) | ((m) & 1), (uint8_t)((m) >> 1)))
#define ROL(m) nes_rol(cpu, m)
#define ROR(m) nes_ror(cpu, m)
/* branches: operand first, then the page-crossing cost */
#define BRANCH(cpu, take) do { \
    const int8_t off = (int8_t)rd(cpu, (uint16_t)(pc_ + 1)); \
    if (take) { \
        const uint16_t from = (uint16_t)(pc_ + 2); \
        const uint16_t to = (uint16_t)(from + off); \
        left = 3u + (((from ^ to) & 0xFF00u) ? 1u : 0u); \
        pc_ = to; \
        moved = 1; \
    } else { \
        pc_ = (uint16_t)(pc_ + 2); \
        left = 2u; \
    } \
} while (0)
/* NMI, IRQ and BRK share the sequence; an NMI edge noticed before the
 * vector fetch hijacks a BRK/IRQ (pushed B still follows the instruction) */
#ifdef NES_TRACE
#define INTERRUPT(cpu, vector, brk) do { \
    const uint16_t v0_ = (uint16_t)(vector); \
    if (nes_trace.interrupt) nes_trace.interrupt(nes_trace.user, v0_); \
    push(cpu, (uint8_t)(pc_ >> 8)); \
    push(cpu, (uint8_t)pc_); \
    push(cpu, (uint8_t)(P | NES_P_U | ((brk) ? NES_P_B : 0))); \
    P |= NES_P_I; \
    (cpu)->irq_poll = 0; \
    uint16_t v_ = v0_; \
    if ((cpu)->nmi_edge && v0_ != 0xFFFAu) { (cpu)->nmi_edge = 0; v_ = 0xFFFAu; } \
    pc_ = (uint16_t)(rd(cpu, v_) | (rd(cpu, (uint16_t)(v_ + 1)) << 8)); \
} while (0)
#else
#define INTERRUPT(cpu, vector, brk) do { \
    const uint16_t v0_ = (uint16_t)(vector); \
    push(cpu, (uint8_t)(pc_ >> 8)); \
    push(cpu, (uint8_t)pc_); \
    push(cpu, (uint8_t)(P | NES_P_U | ((brk) ? NES_P_B : 0))); \
    P |= NES_P_I; \
    (cpu)->irq_poll = 0; \
    uint16_t v_ = v0_; \
    if ((cpu)->nmi_edge && v0_ != 0xFFFAu) { (cpu)->nmi_edge = 0; v_ = 0xFFFAu; } \
    pc_ = (uint16_t)(rd(cpu, v_) | (rd(cpu, (uint16_t)(v_ + 1)) << 8)); \
} while (0)
#endif

void nes6502_reset(nes6502_t *cpu) {
    cpu->stall_pending = 0;
    cpu->a = cpu->x = cpu->y = 0;
    cpu->s = 0xFD;
    cpu->p = NES_P_I | NES_P_U;
    cpu->pc = (uint16_t)(nes_rd(cpu, 0xFFFC) | (nes_rd(cpu, 0xFFFD) << 8));
    cpu->nmi_edge = 0;
    cpu->irq_line = 0;
    cpu->irq_poll = 0;
    cpu->cycles = 7;
}

void nes6502_stall(nes6502_t *cpu, uint32_t cycles) { cpu->stall_pending += cycles; }

/* the page-cross penalty: the high byte of the effective address changed */
#define CROSS(a, b) ((((uint16_t)(a) ^ (uint16_t)(b)) & 0xFF00u) ? 1u : 0u)
#define ASL(m) ((P = (P & ~NES_P_C) | ((m) >> 7), (uint8_t)((m) << 1)))
#define LSR(m) ((P = (P & ~NES_P_C) | ((m) & 1), (uint8_t)((m) >> 1)))
#define ROL(m) nes_rol(cpu, m)
#define ROR(m) nes_ror(cpu, m)

#ifdef NES_NATIVE
/* to_transfer: also return after a taken branch, jump, call, return or
 * interrupt, where the dispatcher may find recompiled code */
#define NES_INTERP_FN(cpu_, until_) static void nes6502_interp(cpu_, until_, const int to_transfer)
#else
#define NES_INTERP_FN(cpu_, until_) void nes6502_run(cpu_, until_)
#endif
#ifdef NES_COVERAGE
/* the harness's --coverage: executions per PRG address in its bank
 * context (the switchable bank mapped at the fetch, the fixed window at
 * $C000-$FFFF, slot bank_count), the addresses a dynamic transfer (RTS,
 * RTI, JMP (ind)) landed on — the recompiler's entries the static walk
 * cannot see — and the distinct addresses played, the explorer's novelty
 * (m0_explore.h).  The tables are allocated to the cartridge's banks
 * (nes_coverage_init, the host calls it before nes_init). */
M0_TL uint32_t *nes_coverage_hits;
M0_TL uint8_t *nes_coverage_dynamic;
M0_TL uint32_t nes_coverage_locations;
void nes_coverage_init(unsigned banks) {
    nes_coverage_hits = calloc((size_t)(banks + 1) * 0x8000u, sizeof *nes_coverage_hits);
    nes_coverage_dynamic = calloc((size_t)(banks + 1) * 0x8000u, 1);
    if (!nes_coverage_hits || !nes_coverage_dynamic) { fprintf(stderr, "no memory for coverage\n"); exit(2); }
}
/* MMC1 away from its usual mode: $C000 is not the last bank, nothing to record */
#if NES_MMC3_ABLE /* 8 KiB banks: the slots below do not describe them */
#define NES_FINE cpu->fine
#define NES_WIN8(pc) (cpu->win[((pc) >> 13) & 3u] >> 13)
#else
#define NES_FINE 0
#define NES_WIN8(pc) 0u
#endif
/* MMC3 keys a hit below $E000 by the 8 KiB bank mapped there */
#define NES_C000_MOVED(pc) (NES_FINE ? 0 : ((pc) >= 0xC000u && !cpu->wide && cpu->banked && \
    cpu->fixed_base != (cpu->bank_count - 1u) * 0x4000u))
#define COVER(pc) do { if ((pc) >= 0x8000u && !NES_C000_MOVED(pc)) { \
    const unsigned slot_ = NES_FINE ? ((pc) >= 0xE000u ? 2u * cpu->bank_count : NES_WIN8(pc)) : \
    !cpu->banked ? 0u : cpu->wide ? cpu->bank : (pc) >= 0xC000u ? cpu->bank_count : cpu->bank; \
    uint32_t *hit_ = &nes_coverage_hits[slot_ * 0x8000u + ((pc) - 0x8000u)]; \
    if (!(*hit_)++) nes_coverage_locations++; } } while (0)
#define COVER_DYNAMIC(pc) do { if ((pc) >= 0x8000u && !NES_C000_MOVED(pc)) { \
    const unsigned slot_ = NES_FINE ? ((pc) >= 0xE000u ? 2u * cpu->bank_count : NES_WIN8(pc)) : \
    !cpu->banked ? 0u : cpu->wide ? cpu->bank : (pc) >= 0xC000u ? cpu->bank_count : cpu->bank; \
    nes_coverage_dynamic[slot_ * 0x8000u + ((pc) - 0x8000u)] = 1; } } while (0)
#else
#define COVER(pc) do { } while (0)
#define COVER_DYNAMIC(pc) do { } while (0)
#endif

NES_INTERP_FN(nes6502_t *cpu, uint32_t until) {
    /* signed: an instruction runs past `until`, the budget goes negative
     * and the overshoot stays in cpu->cycles, as `cycles += left` did */
    int32_t budget = (int32_t)(until - cpu->cycles);
    uint16_t pc_ = cpu->pc;
    uint8_t s_ = cpu->s;
    uint8_t *ram_ = cpu->ram;
    const uint8_t *prg_ = cpu->prg;
    /* the fixed window never moves; the bank at $8000 does, mid-slice
     * (a banked game's write to $8000-$FFFF): read cpu->bank_base live */
    uint32_t left;
#ifndef NES_NATIVE
    const int to_transfer = 0;
#endif
    if (!cpu->irq_line) cpu->irq_poll = 0;
    while (budget > 0) {
        if (cpu->stall_pending) { /* the slice ends where the DMA bit */
            budget -= (int32_t)cpu->stall_pending;
            cpu->stall_pending = 0;
            if (budget <= 0) break;
        }
#ifdef NES_TRACE
        if (nes_trace.stop) { cpu->cycles = until - budget; goto done; }
#endif
        if (cpu->nmi_edge) {
            cpu->nmi_edge = 0;
            cpu->irq_poll = 0;
            INTERRUPT(cpu, 0xFFFA, 0);
            COVER_DYNAMIC(pc_);
            budget -= 7;
            if (to_transfer) break;
            continue;
        }
        if (cpu->irq_line) {
            /* CLI/SEI/PLP poll with the I flag from before the instruction */
            const int irq_take = cpu->irq_poll == 1 ||
                (cpu->irq_poll != 2 && !(P & NES_P_I));
            cpu->irq_poll = 0;
            if (irq_take) {
                INTERRUPT(cpu, 0xFFFE, 0);
                COVER_DYNAMIC(pc_);
                budget -= 7;
                if (to_transfer) break;
                continue;
            }
        }
        {
            int moved = 0;
            COVER(pc_);
#ifdef NES_TRACE
#ifdef M0_COV_AVAILABLE
            nes_cov_trace(cpu, (uint16_t)pc_);
#endif
            const uint8_t op = (__extension__({ uint16_t a_ = (uint16_t)pc_; \
                a_ < 0x2000u ? ram_[a_ & 0x7FFu] \
                : prg_[NES_PRG_AT(cpu, a_)]; }));
            if (nes_trace.step) {
                /* the loop keeps pc, s and cycles in locals: sync them so a
                 * hook (and any snapshot it takes) sees the exact state */
                cpu->pc = pc_;
                cpu->s = s_;
                cpu->cycles = until - budget;
                nes_trace.step(nes_trace.user, pc_, op);
            }
            if (nes_trace.stop) { cpu->cycles = until - budget; goto done; }
#else
            const uint8_t op = rd(cpu, pc_);
#endif
            left = 2;
            switch (op) {
        /* loads */
        case 0xA9: A = rd(cpu, (uint16_t)(pc_ + 1)); set_zn(cpu, A); pc_ += 2; left = 2; break;
        case 0xA5: A = rd(cpu, A_ZP()); set_zn(cpu, A); pc_ += 2; left = 3; break;
        case 0xB5: A = rd(cpu, A_ZPX()); set_zn(cpu, A); pc_ += 2; left = 4; break;
        case 0xAD: A = rd(cpu, A_ABS()); set_zn(cpu, A); pc_ += 3; left = 4; break;
        case 0xBD: { const uint16_t b = A_ABS(), t = (uint16_t)(b + X);
            if (CROSS(b, t)) NES_DUMMY_RD(PARTIAL_ADDR(b, X));
            A = rd(cpu, t); set_zn(cpu, A); pc_ += 3; left = 4 + CROSS(b, t); break; }
        case 0xB9: { const uint16_t b = A_ABS(), t = (uint16_t)(b + Y);
            if (CROSS(b, t)) NES_DUMMY_RD(PARTIAL_ADDR(b, Y));
            A = rd(cpu, t); set_zn(cpu, A); pc_ += 3; left = 4 + CROSS(b, t); break; }
        case 0xA1: A = rd(cpu, A_IZX()); set_zn(cpu, A); pc_ += 2; left = 6; break;
        case 0xB1: { const uint16_t b = A_IZY(), t = (uint16_t)(b + Y);
            if (CROSS(b, t)) NES_DUMMY_RD(PARTIAL_ADDR(b, Y));
            A = rd(cpu, t); set_zn(cpu, A); pc_ += 2; left = 5 + CROSS(b, t); break; }
        case 0xA2: X = rd(cpu, (uint16_t)(pc_ + 1)); set_zn(cpu, X); pc_ += 2; left = 2; break;
        case 0xA6: X = rd(cpu, A_ZP()); set_zn(cpu, X); pc_ += 2; left = 3; break;
        case 0xB6: X = rd(cpu, A_ZPY()); set_zn(cpu, X); pc_ += 2; left = 4; break;
        case 0xAE: X = rd(cpu, A_ABS()); set_zn(cpu, X); pc_ += 3; left = 4; break;
        case 0xBE: { const uint16_t b = A_ABS(), t = (uint16_t)(b + Y);
            if (CROSS(b, t)) NES_DUMMY_RD(PARTIAL_ADDR(b, Y));
            X = rd(cpu, t); set_zn(cpu, X); pc_ += 3; left = 4 + CROSS(b, t); break; }
        case 0xA0: Y = rd(cpu, (uint16_t)(pc_ + 1)); set_zn(cpu, Y); pc_ += 2; left = 2; break;
        case 0xA4: Y = rd(cpu, A_ZP()); set_zn(cpu, Y); pc_ += 2; left = 3; break;
        case 0xB4: Y = rd(cpu, A_ZPX()); set_zn(cpu, Y); pc_ += 2; left = 4; break;
        case 0xAC: Y = rd(cpu, A_ABS()); set_zn(cpu, Y); pc_ += 3; left = 4; break;
        case 0xBC: { const uint16_t b = A_ABS(), t = (uint16_t)(b + X);
            if (CROSS(b, t)) NES_DUMMY_RD(PARTIAL_ADDR(b, X));
            Y = rd(cpu, t); set_zn(cpu, Y); pc_ += 3; left = 4 + CROSS(b, t); break; }
        /* stores */
        case 0x85: wr(cpu, A_ZP(), A); pc_ += 2; left = 3; break;
        case 0x95: wr(cpu, A_ZPX(), A); pc_ += 2; left = 4; break;
        case 0x8D: wr(cpu, A_ABS(), A); pc_ += 3; left = 4; break;
        case 0x9D: WR_ABS_IDX(A_ABS(), X, A); pc_ += 3; left = 5; break;
        case 0x99: WR_ABS_IDX(A_ABS(), Y, A); pc_ += 3; left = 5; break;
        case 0x81: wr(cpu, A_IZX(), A); pc_ += 2; left = 6; break;
        case 0x91: WR_IZY_IDX(Y, A); pc_ += 2; left = 6; break;
        case 0x86: wr(cpu, A_ZP(), X); pc_ += 2; left = 3; break;
        case 0x96: wr(cpu, A_ZPY(), X); pc_ += 2; left = 4; break;
        case 0x8E: wr(cpu, A_ABS(), X); pc_ += 3; left = 4; break;
        case 0x84: wr(cpu, A_ZP(), Y); pc_ += 2; left = 3; break;
        case 0x94: wr(cpu, A_ZPX(), Y); pc_ += 2; left = 4; break;
        case 0x8C: wr(cpu, A_ABS(), Y); pc_ += 3; left = 4; break;
        /* arithmetic */
        case 0x69: A = adc(cpu, rd(cpu, (uint16_t)(pc_ + 1))); pc_ += 2; left = 2; break;
        case 0x65: A = adc(cpu, rd(cpu, A_ZP())); pc_ += 2; left = 3; break;
        case 0x75: A = adc(cpu, rd(cpu, A_ZPX())); pc_ += 2; left = 4; break;
        case 0x6D: A = adc(cpu, rd(cpu, A_ABS())); pc_ += 3; left = 4; break;
        case 0x7D: { const uint16_t b = A_ABS(), t = (uint16_t)(b + X);
            if (CROSS(b, t)) NES_DUMMY_RD(PARTIAL_ADDR(b, X));
            A = adc(cpu, rd(cpu, t)); pc_ += 3; left = 4 + CROSS(b, t); break; }
        case 0x79: { const uint16_t b = A_ABS(), t = (uint16_t)(b + Y);
            if (CROSS(b, t)) NES_DUMMY_RD(PARTIAL_ADDR(b, Y));
            A = adc(cpu, rd(cpu, t)); pc_ += 3; left = 4 + CROSS(b, t); break; }
        case 0x61: A = adc(cpu, rd(cpu, A_IZX())); pc_ += 2; left = 6; break;
        case 0x71: { const uint16_t b = A_IZY(), t = (uint16_t)(b + Y);
            if (CROSS(b, t)) NES_DUMMY_RD(PARTIAL_ADDR(b, Y));
            A = adc(cpu, rd(cpu, t)); pc_ += 2; left = 5 + CROSS(b, t); break; }
        case 0xE9: A = sbc(cpu, rd(cpu, (uint16_t)(pc_ + 1))); pc_ += 2; left = 2; break;
        case 0xE5: A = sbc(cpu, rd(cpu, A_ZP())); pc_ += 2; left = 3; break;
        case 0xF5: A = sbc(cpu, rd(cpu, A_ZPX())); pc_ += 2; left = 4; break;
        case 0xED: A = sbc(cpu, rd(cpu, A_ABS())); pc_ += 3; left = 4; break;
        case 0xFD: { const uint16_t b = A_ABS(), t = (uint16_t)(b + X);
            if (CROSS(b, t)) NES_DUMMY_RD(PARTIAL_ADDR(b, X));
            A = sbc(cpu, rd(cpu, t)); pc_ += 3; left = 4 + CROSS(b, t); break; }
        case 0xF9: { const uint16_t b = A_ABS(), t = (uint16_t)(b + Y);
            if (CROSS(b, t)) NES_DUMMY_RD(PARTIAL_ADDR(b, Y));
            A = sbc(cpu, rd(cpu, t)); pc_ += 3; left = 4 + CROSS(b, t); break; }
        case 0xE1: A = sbc(cpu, rd(cpu, A_IZX())); pc_ += 2; left = 6; break;
        case 0xF1: { const uint16_t b = A_IZY(), t = (uint16_t)(b + Y);
            if (CROSS(b, t)) NES_DUMMY_RD(PARTIAL_ADDR(b, Y));
            A = sbc(cpu, rd(cpu, t)); pc_ += 2; left = 5 + CROSS(b, t); break; }
        /* logic */
        case 0x09: A |= rd(cpu, (uint16_t)(pc_ + 1)); set_zn(cpu, A); pc_ += 2; left = 2; break;
        case 0x05: A |= rd(cpu, A_ZP()); set_zn(cpu, A); pc_ += 2; left = 3; break;
        case 0x15: A |= rd(cpu, A_ZPX()); set_zn(cpu, A); pc_ += 2; left = 4; break;
        case 0x0D: A |= rd(cpu, A_ABS()); set_zn(cpu, A); pc_ += 3; left = 4; break;
        case 0x1D: { const uint16_t b = A_ABS(), t = (uint16_t)(b + X);
            if (CROSS(b, t)) NES_DUMMY_RD(PARTIAL_ADDR(b, X));
            A |= rd(cpu, t); set_zn(cpu, A); pc_ += 3; left = 4 + CROSS(b, t); break; }
        case 0x19: { const uint16_t b = A_ABS(), t = (uint16_t)(b + Y);
            if (CROSS(b, t)) NES_DUMMY_RD(PARTIAL_ADDR(b, Y));
            A |= rd(cpu, t); set_zn(cpu, A); pc_ += 3; left = 4 + CROSS(b, t); break; }
        case 0x01: A |= rd(cpu, A_IZX()); set_zn(cpu, A); pc_ += 2; left = 6; break;
        case 0x11: { const uint16_t b = A_IZY(), t = (uint16_t)(b + Y);
            if (CROSS(b, t)) NES_DUMMY_RD(PARTIAL_ADDR(b, Y));
            A |= rd(cpu, t); set_zn(cpu, A); pc_ += 2; left = 5 + CROSS(b, t); break; }
        case 0x29: A &= rd(cpu, (uint16_t)(pc_ + 1)); set_zn(cpu, A); pc_ += 2; left = 2; break;
        case 0x25: A &= rd(cpu, A_ZP()); set_zn(cpu, A); pc_ += 2; left = 3; break;
        case 0x35: A &= rd(cpu, A_ZPX()); set_zn(cpu, A); pc_ += 2; left = 4; break;
        case 0x2D: A &= rd(cpu, A_ABS()); set_zn(cpu, A); pc_ += 3; left = 4; break;
        case 0x3D: { const uint16_t b = A_ABS(), t = (uint16_t)(b + X);
            if (CROSS(b, t)) NES_DUMMY_RD(PARTIAL_ADDR(b, X));
            A &= rd(cpu, t); set_zn(cpu, A); pc_ += 3; left = 4 + CROSS(b, t); break; }
        case 0x39: { const uint16_t b = A_ABS(), t = (uint16_t)(b + Y);
            if (CROSS(b, t)) NES_DUMMY_RD(PARTIAL_ADDR(b, Y));
            A &= rd(cpu, t); set_zn(cpu, A); pc_ += 3; left = 4 + CROSS(b, t); break; }
        case 0x21: A &= rd(cpu, A_IZX()); set_zn(cpu, A); pc_ += 2; left = 6; break;
        case 0x31: { const uint16_t b = A_IZY(), t = (uint16_t)(b + Y);
            if (CROSS(b, t)) NES_DUMMY_RD(PARTIAL_ADDR(b, Y));
            A &= rd(cpu, t); set_zn(cpu, A); pc_ += 2; left = 5 + CROSS(b, t); break; }
        case 0x49: A ^= rd(cpu, (uint16_t)(pc_ + 1)); set_zn(cpu, A); pc_ += 2; left = 2; break;
        case 0x45: A ^= rd(cpu, A_ZP()); set_zn(cpu, A); pc_ += 2; left = 3; break;
        case 0x55: A ^= rd(cpu, A_ZPX()); set_zn(cpu, A); pc_ += 2; left = 4; break;
        case 0x4D: A ^= rd(cpu, A_ABS()); set_zn(cpu, A); pc_ += 3; left = 4; break;
        case 0x5D: { const uint16_t b = A_ABS(), t = (uint16_t)(b + X);
            if (CROSS(b, t)) NES_DUMMY_RD(PARTIAL_ADDR(b, X));
            A ^= rd(cpu, t); set_zn(cpu, A); pc_ += 3; left = 4 + CROSS(b, t); break; }
        case 0x59: { const uint16_t b = A_ABS(), t = (uint16_t)(b + Y);
            if (CROSS(b, t)) NES_DUMMY_RD(PARTIAL_ADDR(b, Y));
            A ^= rd(cpu, t); set_zn(cpu, A); pc_ += 3; left = 4 + CROSS(b, t); break; }
        case 0x41: A ^= rd(cpu, A_IZX()); set_zn(cpu, A); pc_ += 2; left = 6; break;
        case 0x51: { const uint16_t b = A_IZY(), t = (uint16_t)(b + Y);
            if (CROSS(b, t)) NES_DUMMY_RD(PARTIAL_ADDR(b, Y));
            A ^= rd(cpu, t); set_zn(cpu, A); pc_ += 2; left = 5 + CROSS(b, t); break; }
        /* compares */
        case 0xC9: cmp(cpu, A, rd(cpu, (uint16_t)(pc_ + 1))); pc_ += 2; left = 2; break;
        case 0xC5: cmp(cpu, A, rd(cpu, A_ZP())); pc_ += 2; left = 3; break;
        case 0xD5: cmp(cpu, A, rd(cpu, A_ZPX())); pc_ += 2; left = 4; break;
        case 0xCD: cmp(cpu, A, rd(cpu, A_ABS())); pc_ += 3; left = 4; break;
        case 0xDD: { const uint16_t b = A_ABS(), t = (uint16_t)(b + X);
            if (CROSS(b, t)) NES_DUMMY_RD(PARTIAL_ADDR(b, X));
            cmp(cpu, A, rd(cpu, t)); pc_ += 3; left = 4 + CROSS(b, t); break; }
        case 0xD9: { const uint16_t b = A_ABS(), t = (uint16_t)(b + Y);
            if (CROSS(b, t)) NES_DUMMY_RD(PARTIAL_ADDR(b, Y));
            cmp(cpu, A, rd(cpu, t)); pc_ += 3; left = 4 + CROSS(b, t); break; }
        case 0xC1: cmp(cpu, A, rd(cpu, A_IZX())); pc_ += 2; left = 6; break;
        case 0xD1: { const uint16_t b = A_IZY(), t = (uint16_t)(b + Y);
            if (CROSS(b, t)) NES_DUMMY_RD(PARTIAL_ADDR(b, Y));
            cmp(cpu, A, rd(cpu, t)); pc_ += 2; left = 5 + CROSS(b, t); break; }
        case 0xE0: cmp(cpu, X, rd(cpu, (uint16_t)(pc_ + 1))); pc_ += 2; left = 2; break;
        case 0xE4: cmp(cpu, X, rd(cpu, A_ZP())); pc_ += 2; left = 3; break;
        case 0xEC: cmp(cpu, X, rd(cpu, A_ABS())); pc_ += 3; left = 4; break;
        case 0xC0: cmp(cpu, Y, rd(cpu, (uint16_t)(pc_ + 1))); pc_ += 2; left = 2; break;
        case 0xC4: cmp(cpu, Y, rd(cpu, A_ZP())); pc_ += 2; left = 3; break;
        case 0xCC: cmp(cpu, Y, rd(cpu, A_ABS())); pc_ += 3; left = 4; break;
        case 0x24: { const uint8_t m = rd(cpu, A_ZP());
            P = (P & ~(NES_P_Z | NES_P_N | NES_P_V)) | (A & m ? 0 : NES_P_Z) | (m & 0xC0);
            pc_ += 2; left = 3; break; }
        case 0x2C: { const uint8_t m = rd(cpu, A_ABS());
            P = (P & ~(NES_P_Z | NES_P_N | NES_P_V)) | (A & m ? 0 : NES_P_Z) | (m & 0xC0);
            pc_ += 3; left = 4; break; }
        /* shifts */
        case 0x0A: A = ASL(A); set_zn(cpu, A); pc_ += 1; left = 2; break;
        case 0x06: { const uint16_t at = A_ZP(); const uint8_t m = rd(cpu, at); const uint8_t r = ASL(m);
            RMW_RAM(cpu, at, m, r); set_zn(cpu, r); pc_ += 2; left = 5; break; }
        case 0x16: { const uint16_t at = A_ZPX(); const uint8_t m = rd(cpu, at); const uint8_t r = ASL(m);
            RMW_RAM(cpu, at, m, r); set_zn(cpu, r); pc_ += 2; left = 6; break; }
        case 0x0E: { const uint16_t at = A_ABS(); const uint8_t m = rd(cpu, at); const uint8_t r = ASL(m);
            RMW_WRITE(cpu, at, m, r); set_zn(cpu, r); pc_ += 3; left = 6; break; }
        case 0x1E: { const uint16_t b = A_ABS(), at = (uint16_t)(b + X); const uint8_t m = rd(cpu, at); const uint8_t r = ASL(m);
            RMW_WRITE(cpu, at, m, r); set_zn(cpu, r); pc_ += 3; left = 7; break; }
        case 0x4A: A = LSR(A); set_zn(cpu, A); pc_ += 1; left = 2; break;
        case 0x46: { const uint16_t at = A_ZP(); const uint8_t m = rd(cpu, at); const uint8_t r = LSR(m);
            RMW_RAM(cpu, at, m, r); set_zn(cpu, r); pc_ += 2; left = 5; break; }
        case 0x56: { const uint16_t at = A_ZPX(); const uint8_t m = rd(cpu, at); const uint8_t r = LSR(m);
            RMW_RAM(cpu, at, m, r); set_zn(cpu, r); pc_ += 2; left = 6; break; }
        case 0x4E: { const uint16_t at = A_ABS(); const uint8_t m = rd(cpu, at); const uint8_t r = LSR(m);
            RMW_WRITE(cpu, at, m, r); set_zn(cpu, r); pc_ += 3; left = 6; break; }
        case 0x5E: { const uint16_t b = A_ABS(), at = (uint16_t)(b + X); const uint8_t m = rd(cpu, at); const uint8_t r = LSR(m);
            RMW_WRITE(cpu, at, m, r); set_zn(cpu, r); pc_ += 3; left = 7; break; }
        case 0x2A: A = ROL(A); pc_ += 1; left = 2; break;
        case 0x26: { const uint16_t at = A_ZP(); const uint8_t m = rd(cpu, at); const uint8_t r = ROL(m);
            RMW_RAM(cpu, at, m, r); pc_ += 2; left = 5; break; }
        case 0x36: { const uint16_t at = A_ZPX(); const uint8_t m = rd(cpu, at); const uint8_t r = ROL(m);
            RMW_RAM(cpu, at, m, r); pc_ += 2; left = 6; break; }
        case 0x2E: { const uint16_t at = A_ABS(); const uint8_t m = rd(cpu, at); const uint8_t r = ROL(m);
            RMW_WRITE(cpu, at, m, r); pc_ += 3; left = 6; break; }
        case 0x3E: { const uint16_t b = A_ABS(), at = (uint16_t)(b + X); const uint8_t m = rd(cpu, at); const uint8_t r = ROL(m);
            RMW_WRITE(cpu, at, m, r); pc_ += 3; left = 7; break; }
        case 0x6A: A = ROR(A); pc_ += 1; left = 2; break;
        case 0x66: { const uint16_t at = A_ZP(); const uint8_t m = rd(cpu, at); const uint8_t r = ROR(m);
            RMW_RAM(cpu, at, m, r); pc_ += 2; left = 5; break; }
        case 0x76: { const uint16_t at = A_ZPX(); const uint8_t m = rd(cpu, at); const uint8_t r = ROR(m);
            RMW_RAM(cpu, at, m, r); pc_ += 2; left = 6; break; }
        case 0x6E: { const uint16_t at = A_ABS(); const uint8_t m = rd(cpu, at); const uint8_t r = ROR(m);
            RMW_WRITE(cpu, at, m, r); pc_ += 3; left = 6; break; }
        case 0x7E: { const uint16_t b = A_ABS(), at = (uint16_t)(b + X); const uint8_t m = rd(cpu, at); const uint8_t r = ROR(m);
            RMW_WRITE(cpu, at, m, r); pc_ += 3; left = 7; break; }
        /* inc/dec */
        case 0xE6: { const uint16_t at = A_ZP(); const uint8_t m = rd(cpu, at); const uint8_t r = (uint8_t)(m + 1);
            RMW_RAM(cpu, at, m, r); set_zn(cpu, r); pc_ += 2; left = 5; break; }
        case 0xF6: { const uint16_t at = A_ZPX(); const uint8_t m = rd(cpu, at); const uint8_t r = (uint8_t)(m + 1);
            RMW_RAM(cpu, at, m, r); set_zn(cpu, r); pc_ += 2; left = 6; break; }
        case 0xEE: { const uint16_t at = A_ABS(); const uint8_t m = rd(cpu, at); const uint8_t r = (uint8_t)(m + 1);
            RMW_WRITE(cpu, at, m, r); set_zn(cpu, r); pc_ += 3; left = 6; break; }
        case 0xFE: { const uint16_t b = A_ABS(), at = (uint16_t)(b + X); const uint8_t m = rd(cpu, at); const uint8_t r = (uint8_t)(m + 1);
            RMW_WRITE(cpu, at, m, r); set_zn(cpu, r); pc_ += 3; left = 7; break; }
        case 0xC6: { const uint16_t at = A_ZP(); const uint8_t m = rd(cpu, at); const uint8_t r = (uint8_t)(m - 1);
            RMW_RAM(cpu, at, m, r); set_zn(cpu, r); pc_ += 2; left = 5; break; }
        case 0xD6: { const uint16_t at = A_ZPX(); const uint8_t m = rd(cpu, at); const uint8_t r = (uint8_t)(m - 1);
            RMW_RAM(cpu, at, m, r); set_zn(cpu, r); pc_ += 2; left = 6; break; }
        case 0xCE: { const uint16_t at = A_ABS(); const uint8_t m = rd(cpu, at); const uint8_t r = (uint8_t)(m - 1);
            RMW_WRITE(cpu, at, m, r); set_zn(cpu, r); pc_ += 3; left = 6; break; }
        case 0xDE: { const uint16_t b = A_ABS(), at = (uint16_t)(b + X); const uint8_t m = rd(cpu, at); const uint8_t r = (uint8_t)(m - 1);
            RMW_WRITE(cpu, at, m, r); set_zn(cpu, r); pc_ += 3; left = 7; break; }
        case 0xE8: X++; set_zn(cpu, X); pc_ += 1; left = 2; break;
        case 0xCA: X--; set_zn(cpu, X); pc_ += 1; left = 2; break;
        case 0xC8: Y++; set_zn(cpu, Y); pc_ += 1; left = 2; break;
        case 0x88: Y--; set_zn(cpu, Y); pc_ += 1; left = 2; break;
        /* branches */
        case 0x10: BRANCH(cpu, !(P & NES_P_N)); break;
        case 0x30: BRANCH(cpu, P & NES_P_N); break;
        case 0x50: BRANCH(cpu, !(P & NES_P_V)); break;
        case 0x70: BRANCH(cpu, P & NES_P_V); break;
        case 0x90: BRANCH(cpu, !(P & NES_P_C)); break;
        case 0xB0: BRANCH(cpu, P & NES_P_C); break;
        case 0xD0: BRANCH(cpu, !(P & NES_P_Z)); break;
        case 0xF0: BRANCH(cpu, P & NES_P_Z); break;
        /* jumps, calls, returns */
        case 0x4C: pc_ = A_ABS(); left = 3; moved = 1; break;
        case 0x6C: { /* the 6502's page-wrap bug, faithfully */
            const uint16_t ptr = A_ABS();
            const uint16_t tgt = (uint16_t)(rd(cpu, ptr) |
                (rd(cpu, (uint16_t)((ptr & 0xFF00) | ((ptr + 1) & 0xFF))) << 8));
            pc_ = tgt; COVER_DYNAMIC(pc_); left = 5; moved = 1; break; }
        case 0x20: { const uint16_t ret = (uint16_t)(pc_ + 2);
            push(cpu, (uint8_t)(ret >> 8));
            push(cpu, (uint8_t)ret);
            pc_ = A_ABS(); left = 6; moved = 1; break; }
        case 0x60: { const uint8_t lo8 = pop(cpu), hi8 = pop(cpu);
            pc_ = (uint16_t)((lo8 | (hi8 << 8)) + 1); COVER_DYNAMIC(pc_); left = 6; moved = 1; break; }
        case 0x40: { P = (uint8_t)((pop(cpu) & ~NES_P_B) | NES_P_U);
            { const uint8_t lo8 = pop(cpu), hi8 = pop(cpu);
              pc_ = (uint16_t)(lo8 | (hi8 << 8)); }
            COVER_DYNAMIC(pc_); left = 6; moved = 1; break; }
        case 0x00: pc_ += 2; INTERRUPT(cpu, 0xFFFE, 1); left = 7; moved = 1; break;
        /* flags */
        case 0x18: P &= ~NES_P_C; pc_ += 1; left = 2; break;
        case 0x38: P |= NES_P_C; pc_ += 1; left = 2; break;
        case 0x58: { const uint8_t old_i = P & NES_P_I; P &= (uint8_t)~NES_P_I;
            cpu->irq_poll = (cpu->irq_line && old_i) ? 2 : 0; pc_ += 1; left = 2; break; }
        case 0x78: { const uint8_t old_i = P & NES_P_I; P |= NES_P_I;
            cpu->irq_poll = (cpu->irq_line && !old_i) ? 1 : 0; pc_ += 1; left = 2; break; }
        case 0xB8: P &= ~NES_P_V; pc_ += 1; left = 2; break;
        case 0xD8: P &= ~NES_P_D; pc_ += 1; left = 2; break;
        case 0xF8: P |= NES_P_D; pc_ += 1; left = 2; break;
        /* transfers, stack */
        case 0xAA: X = A; set_zn(cpu, X); pc_ += 1; left = 2; break;
        case 0xA8: Y = A; set_zn(cpu, Y); pc_ += 1; left = 2; break;
        case 0x8A: A = X; set_zn(cpu, A); pc_ += 1; left = 2; break;
        case 0x98: A = Y; set_zn(cpu, A); pc_ += 1; left = 2; break;
        case 0xBA: X = s_; set_zn(cpu, X); pc_ += 1; left = 2; break;
        case 0x9A: s_ = X; pc_ += 1; left = 2; break;
        case 0x48: push(cpu, A); pc_ += 1; left = 3; break;
        case 0x08: push(cpu, (uint8_t)(P | NES_P_B | NES_P_U)); pc_ += 1; left = 3; break;
        case 0x68: A = pop(cpu); set_zn(cpu, A); pc_ += 1; left = 4; break;
        case 0x28: { const uint8_t old_i = P & NES_P_I;
            P = (uint8_t)((pop(cpu) & ~NES_P_B) | NES_P_U);
            const uint8_t new_i = P & NES_P_I;
            cpu->irq_poll = (cpu->irq_line && old_i != new_i) ? (old_i ? 2 : 1) : 0;
            pc_ += 1; left = 4; break; }
        /* unofficial: the official pairs run together */
        case 0x83: wr(cpu, A_IZX(), A & X); pc_ += 2; left = 6; break;
        case 0x87: wr(cpu, A_ZP(), A & X); pc_ += 2; left = 3; break;
        case 0x8F: wr(cpu, A_ABS(), A & X); pc_ += 3; left = 4; break;
        case 0x97: wr(cpu, A_ZPY(), A & X); pc_ += 2; left = 4; break;
        case 0xA3: A = X = rd(cpu, A_IZX()); set_zn(cpu, A); pc_ += 2; left = 6; break;
        case 0xA7: A = X = rd(cpu, A_ZP()); set_zn(cpu, A); pc_ += 2; left = 3; break;
        case 0xAF: A = X = rd(cpu, A_ABS()); set_zn(cpu, A); pc_ += 3; left = 4; break;
        case 0xB3: { const uint16_t b = A_IZY(), t = (uint16_t)(b + Y);
            if (CROSS(b, t)) NES_DUMMY_RD(PARTIAL_ADDR(b, Y));
            A = X = rd(cpu, t); set_zn(cpu, A); pc_ += 2; left = 5 + CROSS(b, t); break; }
        case 0xB7: A = X = rd(cpu, A_ZPY()); set_zn(cpu, A); pc_ += 2; left = 4; break;
        case 0xBF: { const uint16_t b = A_ABS(), t = (uint16_t)(b + Y);
            if (CROSS(b, t)) NES_DUMMY_RD(PARTIAL_ADDR(b, Y));
            A = X = rd(cpu, t); set_zn(cpu, A); pc_ += 3; left = 4 + CROSS(b, t); break; }
        case 0xAB: A = X = rd(cpu, (uint16_t)(pc_ + 1)); set_zn(cpu, A); pc_ += 2; left = 2; break;
        case 0xBB: { const uint16_t b = A_ABS(), t = (uint16_t)(b + Y);
            if (CROSS(b, t)) NES_DUMMY_RD(PARTIAL_ADDR(b, Y));
            A = X = s_ = (uint8_t)(rd(cpu, t) & s_); set_zn(cpu, A); pc_ += 3; left = 4 + CROSS(b, t); break; }
        case 0x0B: case 0x2B: /* ANC */
            A &= rd(cpu, (uint16_t)(pc_ + 1)); set_zn(cpu, A);
            P = (uint8_t)((P & ~NES_P_C) | (A >> 7)); pc_ += 2; left = 2; break;
        case 0x4B: /* ALR */
            A &= rd(cpu, (uint16_t)(pc_ + 1)); A = LSR(A); set_zn(cpu, A); pc_ += 2; left = 2; break;
        case 0x6B: /* ARR: C from bit 6, V from bits 6 and 5 */
            A &= rd(cpu, (uint16_t)(pc_ + 1));
            A = (uint8_t)((A >> 1) | ((P & NES_P_C) << 7)); set_zn(cpu, A);
            P = (uint8_t)((P & ~(NES_P_C | NES_P_V)) | ((A >> 6) & 1) | ((A ^ (A << 1)) & NES_P_V));
            pc_ += 2; left = 2; break;
        case 0xCB: { /* AXS: X = (A & X) - imm, carry as CMP */
            const uint8_t ax = (uint8_t)(A & X), m = rd(cpu, (uint16_t)(pc_ + 1));
            cmp(cpu, ax, m); X = (uint8_t)(ax - m); pc_ += 2; left = 2; break; }
        case 0xEB: A = sbc(cpu, rd(cpu, (uint16_t)(pc_ + 1))); pc_ += 2; left = 2; break;
        /* JAM: the part stops until a reset */
        case 0x02: case 0x12: case 0x22: case 0x32: case 0x42: case 0x52:
        case 0x62: case 0x72: case 0x92: case 0xB2: case 0xD2: case 0xF2:
            left = 2; break;
        default:
            if ((op & 3) == 3 && (op & 0xC0) != 0x80 && (op & 0x1F) != 0x0B) {
                /* SLO, RLA, SRE, RRA, DCP, ISC: a read-modify-write, then the ALU */
                uint16_t at;
                switch (op & 0x1F) {
                case 0x03: at = A_IZX(); pc_ += 2; left = 8; break;
                case 0x07: at = A_ZP(); pc_ += 2; left = 5; break;
                case 0x0F: at = A_ABS(); pc_ += 3; left = 6; break;
                case 0x13: at = (uint16_t)(A_IZY() + Y); pc_ += 2; left = 8; break;
                case 0x17: at = A_ZPX(); pc_ += 2; left = 6; break;
                case 0x1B: at = (uint16_t)(A_ABS() + Y); pc_ += 3; left = 7; break;
                default: at = (uint16_t)(A_ABS() + X); pc_ += 3; left = 7; break;
                }
                uint8_t m = rd(cpu, at), r = m;
                switch (op >> 5) {
                case 0: r = ASL(r); RMW_WRITE(cpu, at, m, r); A |= r; set_zn(cpu, A); break;
                case 1: r = ROL(r); RMW_WRITE(cpu, at, m, r); A &= r; set_zn(cpu, A); break;
                case 2: r = LSR(r); RMW_WRITE(cpu, at, m, r); A ^= r; set_zn(cpu, A); break;
                case 3: r = ROR(r); RMW_WRITE(cpu, at, m, r); A = adc(cpu, r); break;
                case 6: r--; RMW_WRITE(cpu, at, m, r); cmp(cpu, A, r); break;
                default: r++; RMW_WRITE(cpu, at, m, r); A = sbc(cpu, r); break;
                }
                break;
            }
            /* NOPs, and the unstable stores by their length */
            if (op == 0x1A || op == 0x3A || op == 0x5A || op == 0x7A ||
                op == 0xDA || op == 0xFA) { pc_ += 1; left = 2; }
            else if (op == 0x80 || op == 0x82 || op == 0x89 || op == 0xC2 ||
                     op == 0xE2 || op == 0x8B) { pc_ += 2; left = 2; }
            else if (op == 0x04 || op == 0x44 || op == 0x64) { pc_ += 2; left = 3; }
            else if (op == 0x14 || op == 0x34 || op == 0x54 || op == 0x74 ||
                     op == 0xD4 || op == 0xF4) { pc_ += 2; left = 4; }
            else if (op == 0x0C) { pc_ += 3; left = 4; }
            else if (op == 0x1C || op == 0x3C || op == 0x5C || op == 0x7C ||
                     op == 0xDC || op == 0xFC) {
                const uint16_t b = A_ABS(); pc_ += 3; left = 4 + CROSS(b, (uint16_t)(b + X)); }
            else if (op == 0x93) { pc_ += 2; left = 6; }
            else if (op == 0x9B || op == 0x9C || op == 0x9E || op == 0x9F) { pc_ += 3; left = 5; }
            else { pc_ += 1; left = 2; }
            break;
        }
            budget -= left;
            if (to_transfer && moved) break;
        }
    }
#ifdef NES_TRACE
done:
#endif
    cpu->pc = pc_;
    cpu->s = s_;
    cpu->cycles = until - budget;
}

#ifdef NES_NATIVE
/* Recompiled code (nes_gen.c) in front of the interpreter.  The loop is the
 * interpreter's own — DMA stall, NMI, IRQ, then one step — except that a
 * step is a call into the recompiled entry at pc when there is one: it runs
 * until the slice is spent (precisely: after the instruction that spends
 * it, the same boundary as the interpreter; otherwise at its next check),
 * or until a transfer it cannot follow.  Anything else — code in RAM, code
 * left out of the flash budget, undocumented opcodes — is interpreted up to
 * the next transfer of control, and only its target is looked up (one
 * instruction at a time while the coverage report runs).  nes_native = 0 is
 * the reference (--interp). */
#include "nes_gen.h"

M0_TL int nes_native = 1;
#ifdef NES_GEN_STATS
uint32_t nes_gen_calls, nes_gen_steps, nes_gen_ram_steps; /* the harness prints them */
#define GEN_STAT(n) ((n)++)
#else
#define GEN_STAT(n) ((void)0)
#endif

void nes6502_run(nes6502_t *cpu, uint32_t until) {
    if (!nes_native) { nes6502_interp(cpu, until, 0); return; }
    int32_t budget = (int32_t)(until - cpu->cycles);
#ifdef M0_COV_AVAILABLE
    const int report = m0_cov_on(NES_COV_HEADER);
    uint16_t cov_last = 0; /* the last interpreted address, 0 after native code */
#endif
    while (budget > 0) {
        if (cpu->stall_pending) {
            budget -= (int32_t)cpu->stall_pending;
            cpu->stall_pending = 0;
            if (budget <= 0) break;
        }
        if (cpu->nmi_edge) {
            cpu->nmi_edge = 0;
            cpu->irq_poll = 0;
            nes_push(cpu, (uint8_t)(cpu->pc >> 8));
            nes_push(cpu, (uint8_t)cpu->pc);
            nes_push(cpu, (uint8_t)(cpu->p | NES_P_U));
            cpu->p |= NES_P_I;
            cpu->pc = (uint16_t)(nes_rd(cpu, 0xFFFAu) | (nes_rd(cpu, 0xFFFBu) << 8));
            budget -= 7;
            continue;
        }
        if (cpu->irq_line && cpu->irq_poll == 2) {
            /* CLI/PLP delay the IRQ by one instruction: interpreted, as a
             * translated region would see the line again at its entry */
            cpu->cycles = until - (uint32_t)budget;
            nes6502_interp(cpu, cpu->cycles + 1u, 0);
            budget = (int32_t)(until - cpu->cycles);
            continue;
        }
        if (cpu->irq_line) {
            const int irq_take = cpu->irq_poll == 1 ||
                (cpu->irq_poll != 2 && !(cpu->p & NES_P_I));
            cpu->irq_poll = 0;
            if (irq_take) {
                nes_push(cpu, (uint8_t)(cpu->pc >> 8));
                nes_push(cpu, (uint8_t)cpu->pc);
                nes_push(cpu, (uint8_t)(cpu->p | NES_P_U));
                cpu->p |= NES_P_I;
                cpu->pc = (uint16_t)(nes_rd(cpu, 0xFFFEu) | (nes_rd(cpu, 0xFFFFu) << 8));
                budget -= 7;
                continue;
            }
        }
#ifndef M0_NO_WAIT_SHORTCUT /* diagnostic: every lap runs */
        /* JMP to itself in PRG, a game waiting for its NMI: the rest of
         * the slice in jumps of 3 cycles, as the recompiled loop spends it
         * (emitter.cpp), without entering it each line */
        if (cpu->pc >= 0x8000u && nes_rd(cpu, cpu->pc) == 0x4C &&
            (nes_rd(cpu, (uint16_t)(cpu->pc + 1u)) | nes_rd(cpu, (uint16_t)(cpu->pc + 2u)) << 8) == cpu->pc) {
            budget = NES_SPIN3(budget);
            break;
        }
#endif
        const int entry = nes_gen_lookup(cpu->pc);
        if (entry >= 0) {
            GEN_STAT(nes_gen_calls);
            budget = nes_gen_enter(entry, budget);
#ifdef M0_COV_AVAILABLE
            cov_last = 0;
#endif
            continue;
        }
#ifdef M0_COV_AVAILABLE
        if (report && cpu->pc >= 0x8000u) {
            nes_cov_report(cpu, cpu->pc, !cov_last || (uint16_t)(cpu->pc - cov_last - 1u) > 2u);
            cov_last = cpu->pc;
        }
#endif
        GEN_STAT(nes_gen_steps);
#ifdef NES_GEN_STATS
        if (cpu->pc < 0x8000u) nes_gen_ram_steps++; /* code in RAM or PRG-RAM: never translated */
#endif
        cpu->cycles = until - (uint32_t)budget;
#ifdef M0_COV_AVAILABLE
        if (report) /* each address: one cycle of budget, one instruction */
            nes6502_interp(cpu, cpu->cycles + 1u, 0);
        else
#endif
            nes6502_interp(cpu, until, 1);
        budget = (int32_t)(until - cpu->cycles);
    }
    cpu->cycles = until - (uint32_t)budget;
}
#endif

#if NES_PORT
M0_TL int nes_port_wait_pending;
void nes_gen_port_wait_request(void) { nes_port_wait_pending = 1; }
/* A guessed wait first draws one line only: it may be long work, inside the
 * NMI handler too, which must not have the next NMI nested on it.  Only a
 * program that keeps tripping the valve with no interrupt taken in between is
 * waiting, and skips to the next PPU event like any wait. */
static M0_TL int nes_port_soft;
static M0_TL unsigned nes_port_trips;
void nes_gen_port_spin(void) { if (++nes_port_trips <= 16u) nes_port_soft = 1; }
#endif

#if NES_PORT && defined(NES_NATIVE)
static void nes_port_step(nes_t *nes) {
    nes6502_t *cpu = &nes->cpu;
    const int entry = nes_native ? nes_gen_lookup(cpu->pc) : -1;
    if (entry >= 0) {
        (void)nes_gen_enter(entry, 0);
        return;
    }
    /* a JMP to itself the coverage never saw: a wait for the interrupt */
    const uint16_t pc = cpu->pc;
    if (pc >= 0x8000u && nes_rd(cpu, pc) == 0x4Cu &&
        (nes_rd(cpu, (uint16_t)(pc + 1u)) | (nes_rd(cpu, (uint16_t)(pc + 2u)) << 8)) == pc) {
        nes_port_wait_pending = 1;
        return;
    }
    nes6502_interp(cpu, cpu->cycles + 1u, 1);
}

/* Take one pending NMI/IRQ at the boundary where the game waits: its handler
 * then runs like any other code, and RTI comes back to the wait. */
static void nes_port_take_pending(nes_t *nes) {
    nes6502_t *cpu = &nes->cpu;
    const int irq_take = cpu->irq_poll == 1 ||
        (cpu->irq_poll != 2 && !(cpu->p & NES_P_I));
    cpu->irq_poll = 0;
    if (!cpu->nmi_edge && !(cpu->irq_line && irq_take)) return;
    nes_port_trips = 0;
    const uint16_t ret = cpu->pc;
    const uint16_t vector = cpu->nmi_edge ? 0xFFFAu : 0xFFFEu;
    cpu->nmi_edge = 0;
    nes_push(cpu, (uint8_t)(ret >> 8));
    nes_push(cpu, (uint8_t)ret);
    nes_push(cpu, (uint8_t)(cpu->p | NES_P_U));
    cpu->p |= NES_P_I;
    cpu->pc = (uint16_t)(nes_rd(cpu, vector) | (nes_rd(cpu, (uint16_t)(vector + 1u)) << 8));
}

void nes_port_frame(void) {
    nes_t *nes = &machine;
    nes->line = 0;
    nes->line_left = 0;
    while (nes->line < NES_LINES(nes->ppu.pal)) {
        /* Run the translated game until a recognised wait.  No
         * per-instruction cycle budget is involved. */
        /* A poll nobody recognised (interpreted, or a shape the recompiler
         * does not know) must not freeze the machine: after that many blocks
         * without a wait, one line is drawn and its interrupts delivered. */
        unsigned steps = 0;
        while (!nes_port_wait_pending && ++steps < 2048u) nes_port_step(nes);
        const int waited = nes_port_wait_pending && !nes_port_soft;
        nes_port_wait_pending = 0;
        nes_port_soft = 0;
        /* Jump to the next event: draw lines until the PPU status the game
         * may be polling changes (sprite 0, vblank and its end) or an
         * interrupt is raised.  The end of the frame hands back to the host;
         * the game is still on its wait and asks again. */
        const uint8_t status = nes->ppu.status;
        do {
            const unsigned line = nes->line;
            if (nes->ppu.pal) { /* 106.5625 CPU cycles a line */
                nes->line_until += 106u;
                nes->dots += 9u;
                if (nes->dots >= 16u) { nes->dots -= 16u; nes->line_until++; }
            } else {
                nes->line_until += 113u;
                nes->dots += 2u;
                if (nes->dots >= 3u) { nes->dots -= 3u; nes->line_until++; }
            }
            nes->cpu.cycles = nes->line_until;
            nes_apu_tick_line(nes);
            if (nes_ppu_line(&nes->ppu, line)) nes->cpu.nmi_edge = 1;
#if NES_MMC3_ABLE
            if (nes->cpu.fine) mmc3_line(line);
#endif
            nes->line++;
        } while (waited && nes->line < NES_LINES(nes->ppu.pal) && nes->ppu.status == status && !nes->cpu.nmi_edge &&
                 !(nes->cpu.irq_line && !(nes->cpu.p & NES_P_I)));
        nes_port_take_pending(nes);
    }
}
#endif
