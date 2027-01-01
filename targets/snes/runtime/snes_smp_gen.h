/* What translated S-SMP driver code (snes_smp_gen.c, written by the
 * recompiler's src/system/snes/spx_emitter.cpp) needs from the runtime, and
 * what the dispatcher (snes_smp.c under SNES_SMP_NATIVE) needs from it.
 *
 * A region is one C function over neighbouring driver instructions decoded
 * from one uploaded block.  It loads the S-SMP's registers into locals,
 * runs with the interpreter's own expressions and macros (this header), and
 * stores everything back when it leaves: on the budget's end, on a
 * transfer it cannot follow (a jump through a pointer whose target is not
 * translated, RET into unknown code).  The budget is the interpreter's:
 * SPC700 cycles left in the slice, signed.  A port access that must yield
 * aborts through the interpreter's own setjmp (smp_yield_armed): the
 * regions commit their registers back every instruction, so the machine
 * view the longjmp leaves is the interpreter's exact one — the yielded
 * instruction's start pc, retried on the next resume.  The dispatcher only
 * enters an entry whose block still matches the translated bytes, so a
 * rewritten driver falls back to the interpreter instead of running the
 * wrong bytes.
 *
 * The interpreter (snes_smp.c) includes this header too: the macro layer,
 * the arithmetic helpers and the memory fast path live once, here. */
#ifndef SNES_SMP_GEN_H
#define SNES_SMP_GEN_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <setjmp.h>
#if defined(__has_include)
#if __has_include("snes_config.h")
#include "snes_config.h"
#endif
#endif
#include "snes.h"

/* the PSW flags */
#define PSW_N 0x80
#define PSW_V 0x40
#define PSW_P 0x20
#define PSW_B 0x10
#define PSW_H 0x08
#define PSW_I 0x04
#define PSW_Z 0x02
#define PSW_C 0x01

/* ---- the interpreter's memory layer and clock ----
 * smp_cycle_tick, smp_read_special and smp_write stay in snes_smp.c: they
 * carry the timers, the DSP and the sinks.  Everything here is byte-for-byte
 * what the interpreter runs. */
extern uint8_t smp_read_special(uint16_t at);
extern void smp_write(uint16_t at, uint8_t v);
extern void smp_cycle_tick(void);
/* snes9x's APUShutdown wait-address check, shared with the interpreter's
 * armed branches */
extern void smp_shutdown_check(uint16_t target);
/* instruction-internal clock position (12-clock half-units); the opcode
 * fetch already took one 24-clock cycle, so an instruction starts at 2 */
extern unsigned smp_pos2;
/* the pause position the current instruction started at: each region label
 * records machine.smp.pause2 here, the yield handler charges the elapsed
 * half-cycles from it */
extern unsigned smp_yield_base2;
/* 0: no yield check, 1: the setjmp yield (the interpreter's and the
 * translated code's alike) */
extern int smp_yield_armed;
extern jmp_buf smp_yield_env;
/* the opcode whose execution is reading (idle-skip wait recording, trace) */
extern uint16_t smp_op_pc;

/* A read, almost always of plain RAM: that case stays in line. */
static inline uint8_t smp_read(uint16_t at) {
#if defined(__GNUC__)
    if (__builtin_expect((at & 0xFFF0u) != 0x00F0u && at < 0xFFC0u, 1))
#else
    if ((at & 0xFFF0u) != 0x00F0u && at < 0xFFC0u)
#endif
        return machine.smp.ram[at];
    return smp_read_special(at);
}

/* TEST ($F0) bit 1, for the SPC700's and the S-DSP's writes */
static inline int smp_ram_writable(void) { return !(machine.smp.test_xor & 0x02); }

static inline void smp_push_(uint8_t *sp, uint8_t v) {
    if (smp_ram_writable()) machine.smp.ram[0x100u | *sp] = v;
    (*sp)--;
}
static inline uint8_t smp_pop_(uint8_t *sp) {
    return machine.smp.ram[0x100u | ++*sp];
}

/* cycles per opcode; a taken branch adds 2 */
static const uint8_t smp_cycles[256] = {
    2,8,4,5,3,4,3,6, 2,6,5,4,5,4,6,8,    2,8,4,5,4,5,5,6, 5,5,6,5,2,2,4,6,
    2,8,4,5,3,4,3,6, 2,6,5,4,5,4,5,4,    2,8,4,5,4,5,5,6, 5,5,6,5,2,2,3,8,
    2,8,4,5,3,4,3,6, 2,6,4,4,5,4,6,6,    2,8,4,5,4,5,5,6, 5,5,4,5,2,2,4,3,
    2,8,4,5,3,4,3,6, 2,6,4,4,5,4,5,5,    2,8,4,5,4,5,5,6, 5,5,5,5,2,2,3,6,
    2,8,4,5,3,4,3,6, 2,6,5,4,5,2,4,5,    2,8,4,5,4,5,5,6, 5,5,5,5,2,2,12,5,
    3,8,4,5,3,4,3,6, 2,6,4,4,5,2,4,4,    2,8,4,5,4,5,5,6, 5,5,5,5,2,2,3,4,
    3,8,4,5,4,5,4,7, 2,5,6,4,5,2,4,9,    2,8,4,5,5,6,6,7, 4,5,4,5,2,2,6,3,
    2,8,4,5,3,4,3,6, 2,4,5,3,4,3,4,3,    2,8,4,5,4,5,5,6, 3,4,5,4,2,2,4,3,
};

static inline unsigned smp_instruction_cycles(uint8_t op) {
    /* MOVW dp,YA reads the low byte before the two writes. */
    return smp_cycles[op] + (op == 0xDA && !machine.s9x_idle_skip);
}

/* the flag and arithmetic helpers run on the caller's locals */
static inline void nz(uint8_t v, uint8_t *psw) {
    *psw &= (uint8_t)~(PSW_N | PSW_Z);
    if (!v) *psw |= PSW_Z;
    if (v & 0x80) *psw |= PSW_N;
}
static inline void nz16(uint16_t v, uint8_t *psw) {
    *psw &= (uint8_t)~(PSW_N | PSW_Z);
    if (!v) *psw |= PSW_Z;
    if (v & 0x8000) *psw |= PSW_N;
}
static inline uint8_t adc(uint8_t a, uint8_t m, uint8_t *psw) {
    const unsigned r = a + m + (*psw & PSW_C);
    *psw &= (uint8_t)~(PSW_C | PSW_V | PSW_H);
    if (((a ^ r) & (m ^ r) & 0x80)) *psw |= PSW_V;
    if ((a ^ m ^ r) & 0x10) *psw |= PSW_H;
    if (r > 0xFF) *psw |= PSW_C;
    nz((uint8_t)r, psw);
    return (uint8_t)r;
}
static inline uint8_t sbc(uint8_t a, uint8_t m, uint8_t *psw) {
    const unsigned r = a - m - !(*psw & PSW_C);
    *psw &= (uint8_t)~(PSW_C | PSW_V | PSW_H);
    if (((a ^ r) & (a ^ m) & 0x80)) *psw |= PSW_V;
    if (!((a ^ m ^ r) & 0x10)) *psw |= PSW_H;
    if (!(r & 0x100)) *psw |= PSW_C;
    nz((uint8_t)r, psw);
    return (uint8_t)r;
}
static inline uint8_t cmpv(uint8_t reg, uint8_t m, uint8_t *psw) {
    *psw &= (uint8_t)~PSW_C;
    if (reg >= m) *psw |= PSW_C;
    nz((uint8_t)(reg - m), psw);
    return reg - m;
}

/* ---- the instruction macro layer: the interpreter's own, shared with the
 * generated functions so a translated instruction is its interpreted self,
 * cycle for cycle.  They read the caller's locals: pc (past the opcode),
 * cyc (the instruction's cycles, set by the per-instruction prologue),
 * ticks_done, and the registers under their trailing underscore. ---- */
#define SMP_TICK() do { if (!machine.s9x_idle_skip) { smp_cycle_tick(); ticks_done++; } } while (0)
#define SMP_RD(at) ({ const uint16_t ra_ = (uint16_t)(at); smp_pos2 += 1; \
                      const uint8_t rv_ = smp_read(ra_); smp_pos2 += 1; SMP_TICK(); rv_; })
#define SMP_WR(at, v) do { const uint16_t wa_ = (uint16_t)(at); \
                           const uint8_t wv_ = (uint8_t)(v); \
                           if (wa_ == 0x00F0u) machine.smp.psw = psw_; /* TEST looks at P */ \
                           smp_pos2 += 2; smp_write(wa_, wv_); SMP_TICK(); } while (0)
#define SMP_P8() SMP_RD(pc_++)
#define SMP_P16() ({ const uint8_t plo_ = SMP_RD(pc_++); (uint16_t)(plo_ | SMP_RD(pc_++) << 8); })
/* direct page: the offset wraps inside the page PSW.P selects */
#define SMP_DP(o) ((uint16_t)((psw_ & PSW_P ? 0x100u : 0u) | (uint8_t)(o)))
/* étape 6: the sound API's receive side — the translated receiver's command
 * reads (literal $F4-$F7 dp operands, tagged by the emitter) call it instead
 * of the generic bus read: the same cells, the same clock, the value from
 * the cells snes_sound_command delivered.  Byte-for-byte SMP_RD plus the
 * count; a non-zero direct page (PSW.P) lands outside the ports and stays
 * on the plain read (the count only names port reads). */
extern unsigned smp_stat_api_reads;
#define SMP_SND_DP(o_) ({ const uint16_t da_ = (uint16_t)(SMP_DP(o_)); \
    if (da_ >= 0xF4u && da_ <= 0xF7u) smp_stat_api_reads++; \
    smp_pos2 += 1; const uint8_t rv_ = smp_read(da_); smp_pos2 += 1; SMP_TICK(); rv_; })
#define SMP_IO() do { smp_pos2 += 2; SMP_TICK(); } while (0)
#define SMP_PTR(o) ({ const unsigned po_ = (o); const uint8_t ql_ = SMP_RD(SMP_DP(po_)); \
                      (uint16_t)(ql_ | SMP_RD(SMP_DP(po_ + 1)) << 8); })
#define SMP_WORD(at) ({ const uint16_t wa_ = (at); const uint8_t wl_ = SMP_RD(wa_); \
                        (uint16_t)(wl_ | SMP_RD(wa_ + 1) << 8); })
#define SMP_PUSH(v) smp_push_(&sp_, (uint8_t)(v))
#define SMP_POP() smp_pop_(&sp_)
#define SMP_CALL(to) do { const uint16_t to_ = (to); SMP_PUSH(pc_ >> 8); SMP_PUSH(pc_); pc_ = to_; } while (0)
#define SMP_BRANCH(c) do { const int8_t off_ = (int8_t)SMP_P8(); \
                           if (c) { pc_ = (uint16_t)(pc_ + off_); cyc += 2; } } while (0)
/* the six conditional branches snes9x arms with APUShutdown (BVC/BVS and
 * the BBS/BBC/CBNE/DBNE forms stand bare in 1.43) */
#define SMP_BRANCH_S(c) do { const unsigned base_ = cyc; SMP_BRANCH(c); \
                             if (cyc != base_) smp_shutdown_check(pc_); } while (0)
#define SMP_SETF(f, c) (psw_ = (uint8_t)((c) ? psw_ | (f) : psw_ & ~(f)))
/* the loads set N and Z, as every move into a register but SP does */
#define SMP_LOAD(r, v) do { r = (v); nz(r, &psw_); } while (0)
/* read-modify-write: the new byte sets N and Z */
#define SMP_MODIFY(at, expr) do { const uint16_t ma_ = (at); uint8_t m = SMP_RD(ma_); \
                                  m = (uint8_t)(expr); SMP_WR(ma_, m); nz(m, &psw_); } while (0)

/* a translated region's prologue and epilogue (the interpreter commits the
 * same six fields at its instruction end) */
#define SNES_SMP_LOAD() \
    uint8_t a_ = machine.smp.a, x_ = machine.smp.x, y_ = machine.smp.y; \
    uint8_t psw_ = machine.smp.psw, sp_ = machine.smp.sp; \
    uint16_t pc_ = machine.smp.pc; unsigned cyc = 0, ticks_done = 0
#define SNES_SMP_SAVE() do { \
    machine.smp.pc = pc_; machine.smp.a = a_; machine.smp.x = x_; \
    machine.smp.y = y_; machine.smp.sp = sp_; machine.smp.psw = psw_; } while (0)

#ifdef SNES_SMP_NATIVE
/* ---- the dispatcher's face of snes_smp_gen.c ---- */
int snes_smp_gen_lookup(uint16_t pc);            /* the entry at pc, -1: none (guard included:
                                                    a block whose bytes no longer match is none) */
/* runs translated instructions until the budget is spent (or less: it stops
 * after the instruction that spends it) or a transfer leaves the translated
 * code; always returns what is left, a port access yields through the
 * dispatcher's setjmp instead */
int32_t snes_smp_gen_enter(int entry, int32_t budget);
/* the regions' clock bookkeeping (the interpreter's own charge, per
 * instruction): smp_den/smp_den_half are the master-clock units of one SPC
 * cycle, mark refreshes the yield's rollback point with the interpreted
 * snap rule (plain: the instruction cannot touch a port by its own page) */
extern uint64_t smp_den;
extern int64_t smp_den_half;
void snes_smp_gen_mark(unsigned cyc, int plain);
void snes_smp_gen_touch(uint16_t at);            /* a store landed inside the driver's blocks */
extern uint8_t smp_gen_touched;                  /* set by touch: the regions leave through dyn_ */
extern uint32_t smp_gen_calls, smp_gen_steps, smp_gen_interp_steps;
#endif

#ifdef __cplusplus
}
#endif

#endif
