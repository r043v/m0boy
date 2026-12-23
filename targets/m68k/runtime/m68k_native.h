/* What the C the recompiler writes needs beyond m68k_ops.h (after the
 * machine's header).
 *
 * A region counts time in a local clock.  fc_ is frame_cycles plus what the
 * region spent since st_; lim_ is the slice's end.  M68K_FLUSH brings the
 * machine up to date and takes back what the machine changed: it goes around
 * anything that may look at the clock or end the slice.  Plain memory does
 * neither, so the accesses below flush only when they leave it; the wait
 * states of a read there go to the local clock.
 *
 * A machine whose devices ask when the instruction in progress started defines
 * M68K_INSN_CLOCK: regions then keep that time in at_, and a flush writes it to
 * insn_cycles. */
#ifndef M0BOY_M68K_NATIVE_H
#define M0BOY_M68K_NATIVE_H
#include "m68k_ops.h"

#define M68K_OVER (fc_ >= lim_)
#ifdef M68K_INSN_CLOCK
#define M68K_CLOCK &fc_, &st_, &lim_, at_
#define M68K_CLOCK_ARGS uint32_t *fc, uint32_t *st, uint32_t *lim, uint32_t at
#define M68K_CLOCK_PASS fc, st, lim, at
#define M68K_CLOCK_START(m) (void)((m)->insn_cycles = (m)->cycles - ((m)->frame_cycles - at))
#else
#define M68K_CLOCK &fc_, &st_, &lim_
#define M68K_CLOCK_ARGS uint32_t *fc, uint32_t *st, uint32_t *lim
#define M68K_CLOCK_PASS fc, st, lim
#define M68K_CLOCK_START(m) (void)0
#endif
#define M68K_FLUSH() m68k_flush(m, M68K_CLOCK)
#define M68K_INLINE static inline __attribute__((always_inline))

/* Inlined always, so the locals behind the pointers stay in registers. */
M68K_INLINE void m68k_flush(M68kMachine *m, M68K_CLOCK_ARGS) {
    m->cycles += *fc - *st;
    m->frame_cycles += *fc - *st;
    *fc = *st = m->frame_cycles;
    *lim = m->slice_limit;
    M68K_CLOCK_START(m);
}

#ifdef M68K_BUS_DIRECT
#define M68K_TRY(access) __builtin_expect(access, 1)
#else
#define M68K_TRY(access) 0
#endif
#define M68K_REGION_READ(name, type, cycles, direct, bus) \
    M68K_INLINE type name(M68kMachine *m, uint32_t a, M68K_CLOCK_ARGS) { \
        type v; \
        if (M68K_TRY(direct(m, a & 0xffffffu, &v))) { *fc += (cycles) * M68K_READ_WAIT(m); return v; } \
        m68k_flush(m, M68K_CLOCK_PASS); \
        v = bus(m, a); \
        m68k_flush(m, M68K_CLOCK_PASS); \
        return v; \
    }
#define M68K_REGION_WRITE(name, type, direct, bus) \
    M68K_INLINE void name(M68kMachine *m, uint32_t a, type v, M68K_CLOCK_ARGS) { \
        if (M68K_TRY(direct(m, a & 0xffffffu, v))) return; \
        m68k_flush(m, M68K_CLOCK_PASS); \
        bus(m, a, v); \
        m68k_flush(m, M68K_CLOCK_PASS); \
    }
/* Past the direct test.  A machine may name its own functions, which do not
 * make that test again. */
#ifndef M68K_BUS_SLOW
#define M68K_BUS_SLOW
#define m68k_slow_rd8 m68k_rd8
#define m68k_slow_rd16 m68k_rd16
#define m68k_slow_rd32 m68k_rd32
#define m68k_slow_wr8 m68k_wr8
#define m68k_slow_wr16 m68k_wr16
#define m68k_slow_wr32 m68k_wr32
#endif
M68K_REGION_READ(m68k_region_rd8, uint8_t, 1u, m68k_direct_rd8, m68k_slow_rd8)
M68K_REGION_READ(m68k_region_rd16, uint16_t, 1u, m68k_direct_rd16, m68k_slow_rd16)
M68K_REGION_READ(m68k_region_rd32, uint32_t, 2u, m68k_direct_rd32, m68k_slow_rd32)
M68K_REGION_WRITE(m68k_region_wr8, uint8_t, m68k_direct_wr8, m68k_slow_wr8)
M68K_REGION_WRITE(m68k_region_wr16, uint16_t, m68k_direct_wr16, m68k_slow_wr16)
M68K_REGION_WRITE(m68k_region_wr32, uint32_t, m68k_direct_wr32, m68k_slow_wr32)

#define M68K_REGION_STACK(bits, type, bytes) \
    M68K_INLINE void m68k_region_push##bits(M68kMachine *m, type v, M68K_CLOCK_ARGS) { \
        m->a[7] -= bytes; \
        m68k_region_wr##bits(m, m->a[7], v, M68K_CLOCK_PASS); \
    } \
    M68K_INLINE type m68k_region_pop##bits(M68kMachine *m, M68K_CLOCK_ARGS) { \
        const type v = m68k_region_rd##bits(m, m->a[7], M68K_CLOCK_PASS); \
        m->a[7] += bytes; \
        return v; \
    }
M68K_REGION_STACK(16, uint16_t, 2u)
M68K_REGION_STACK(32, uint32_t, 4u)

/* As they stand in a region. */
#define RD8(a) m68k_region_rd8(m, (a), M68K_CLOCK)
#define RD16(a) m68k_region_rd16(m, (a), M68K_CLOCK)
#define RD32(a) m68k_region_rd32(m, (a), M68K_CLOCK)
#define WR8(a, v) m68k_region_wr8(m, (a), (v), M68K_CLOCK)
#define WR16(a, v) m68k_region_wr16(m, (a), (v), M68K_CLOCK)
#define WR32(a, v) m68k_region_wr32(m, (a), (v), M68K_CLOCK)
#define PUSH16(v) m68k_region_push16(m, (v), M68K_CLOCK)
#define PUSH32(v) m68k_region_push32(m, (v), M68K_CLOCK)
#define POP16() m68k_region_pop16(m, M68K_CLOCK)
#define POP32() m68k_region_pop32(m, M68K_CLOCK)

#endif
