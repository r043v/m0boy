/* What the C the recompiler writes needs beyond m68k_ops.h (after the
 * machine's header).
 *
 * A region counts time in a local clock.  fc_ is frame_cycles plus what the
 * region spent since st_; lim_ is the slice's end.  M68K_FLUSH brings the
 * machine up to date and takes back what the machine changed: it goes around
 * anything that may look at the clock or end the slice.  Plain memory does
 * neither, so the accesses below flush only when they leave it.  A machine
 * whose reads have wait states flushes around every access instead (Form.wait
 * in recompiler/src/cpu/m68k/emitter.cpp). */
#ifndef M0BOY_M68K_NATIVE_H
#define M0BOY_M68K_NATIVE_H
#include "m68k_ops.h"

#define M68K_OVER (fc_ >= lim_)
#define M68K_FLUSH() m68k_flush(m, &fc_, &st_, &lim_)
#define M68K_INLINE static inline __attribute__((always_inline))

/* Inlined always, so the locals behind the pointers stay in registers. */
M68K_INLINE void m68k_flush(M68kMachine *m, uint32_t *fc, uint32_t *st, uint32_t *lim) {
    m->cycles += *fc - *st;
    m->frame_cycles += *fc - *st;
    *fc = *st = m->frame_cycles;
    *lim = m->slice_limit;
}

#ifdef M68K_BUS_DIRECT
#define M68K_TRY(access) __builtin_expect(access, 1)
#else
#define M68K_TRY(access) 0
#endif
#define M68K_REGION_READ(name, type, direct, bus) \
    M68K_INLINE type name(M68kMachine *m, uint32_t a, uint32_t *fc, uint32_t *st, uint32_t *lim) { \
        type v; \
        if (M68K_TRY(direct(m, a & 0xffffffu, &v))) return v; \
        m68k_flush(m, fc, st, lim); \
        v = bus(m, a); \
        m68k_flush(m, fc, st, lim); \
        return v; \
    }
#define M68K_REGION_WRITE(name, type, direct, bus) \
    M68K_INLINE void name(M68kMachine *m, uint32_t a, type v, uint32_t *fc, uint32_t *st, uint32_t *lim) { \
        if (M68K_TRY(direct(m, a & 0xffffffu, v))) return; \
        m68k_flush(m, fc, st, lim); \
        bus(m, a, v); \
        m68k_flush(m, fc, st, lim); \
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
M68K_REGION_READ(m68k_region_rd8, uint8_t, m68k_direct_rd8, m68k_slow_rd8)
M68K_REGION_READ(m68k_region_rd16, uint16_t, m68k_direct_rd16, m68k_slow_rd16)
M68K_REGION_READ(m68k_region_rd32, uint32_t, m68k_direct_rd32, m68k_slow_rd32)
M68K_REGION_WRITE(m68k_region_wr8, uint8_t, m68k_direct_wr8, m68k_slow_wr8)
M68K_REGION_WRITE(m68k_region_wr16, uint16_t, m68k_direct_wr16, m68k_slow_wr16)
M68K_REGION_WRITE(m68k_region_wr32, uint32_t, m68k_direct_wr32, m68k_slow_wr32)

#define M68K_REGION_STACK(bits, type, bytes) \
    M68K_INLINE void m68k_region_push##bits(M68kMachine *m, type v, uint32_t *fc, uint32_t *st, uint32_t *lim) { \
        m->a[7] -= bytes; \
        m68k_region_wr##bits(m, m->a[7], v, fc, st, lim); \
    } \
    M68K_INLINE type m68k_region_pop##bits(M68kMachine *m, uint32_t *fc, uint32_t *st, uint32_t *lim) { \
        const type v = m68k_region_rd##bits(m, m->a[7], fc, st, lim); \
        m->a[7] += bytes; \
        return v; \
    }
M68K_REGION_STACK(16, uint16_t, 2u)
M68K_REGION_STACK(32, uint32_t, 4u)

/* As they stand in a region. */
#define RD8(a) m68k_region_rd8(m, (a), &fc_, &st_, &lim_)
#define RD16(a) m68k_region_rd16(m, (a), &fc_, &st_, &lim_)
#define RD32(a) m68k_region_rd32(m, (a), &fc_, &st_, &lim_)
#define WR8(a, v) m68k_region_wr8(m, (a), (v), &fc_, &st_, &lim_)
#define WR16(a, v) m68k_region_wr16(m, (a), (v), &fc_, &st_, &lim_)
#define WR32(a, v) m68k_region_wr32(m, (a), (v), &fc_, &st_, &lim_)
#define PUSH16(v) m68k_region_push16(m, (v), &fc_, &st_, &lim_)
#define PUSH32(v) m68k_region_push32(m, (v), &fc_, &st_, &lim_)
#define POP16() m68k_region_pop16(m, &fc_, &st_, &lim_)
#define POP32() m68k_region_pop32(m, &fc_, &st_, &lim_)

#endif
