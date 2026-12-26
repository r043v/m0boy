/* Runtime interface of the code the shared Z80 translator generates
 * (m0boy/cpu/z80/translate.h), for every platform.  The includer provides:
 *   Z            the z80_t registers
 *   Z80_CYC      T-states run, Z80_NEXT the next event (lvalues)
 *   RD, WR       the memory map (WR includes whatever a write triggers)
 *   SG_IO_OUT    port writes; sg_fn, sg_event(pc), sg_halt, sg_stack_limit
 * and may define SG_STOPPED() (leave after a call). */
#ifndef M0_Z80_REGION_H
#define M0_Z80_REGION_H
#include "m0_idle.h"
static inline __attribute__((always_inline)) uint16_t RD16(uint16_t a) {
    return (uint16_t)(RD(a) | (RD((uint16_t)(a + 1)) << 8));
}
static inline __attribute__((always_inline)) void WR16(uint16_t a, uint16_t v) {
    WR(a, (uint8_t)v);
    WR((uint16_t)(a + 1), (uint8_t)(v >> 8));
}
/* The interpreter's instruction semantics, specialised on constant
 * operands, for the instructions not lowered by the generator. */
#define Z80_NATIVE_READ(c, a) ((void)(c), RD(a))
#define Z80_NATIVE_WRITE(c, a, v) ((void)(c), WR((a), (v)))
#define Z80_NATIVE_INLINE __attribute__((always_inline))
#include "z80_ops.h"

static inline __attribute__((always_inline)) void PUSH(uint16_t v) {
    WR(--Z.sp, (uint8_t)(v >> 8));
    WR(--Z.sp, (uint8_t)v);
}
static inline __attribute__((always_inline)) uint16_t POP(void) {
    uint8_t lo = RD(Z.sp++);
    uint8_t hi = RD(Z.sp++);
    return (uint16_t)(lo | (hi << 8));
}

/* Out of line: one call instead of the inline expansion at every site
 * (flash).  Constant addresses are resolved by the generator instead. */
#define SG_HELPER static __attribute__((noinline, unused))
SG_HELPER uint8_t sg_rd(uint16_t a) { return RD(a); }
SG_HELPER void sg_wr(uint16_t a, uint8_t v) { WR(a, v); }
SG_HELPER uint16_t sg_rd16(uint16_t a) { return RD16(a); }
SG_HELPER void sg_wr16(uint16_t a, uint16_t v) { WR16(a, v); }
SG_HELPER void sg_push(uint16_t v) { PUSH(v); }
SG_HELPER uint16_t sg_pop(void) { return POP(); }
SG_HELPER void sg_add(uint8_t v) { z80_alu(&Z, 0, v); }
SG_HELPER void sg_adc(uint8_t v) { z80_alu(&Z, 1, v); }
SG_HELPER void sg_sub(uint8_t v) { z80_alu(&Z, 2, v); }
SG_HELPER void sg_sbc(uint8_t v) { z80_alu(&Z, 3, v); }
SG_HELPER void sg_and(uint8_t v) { z80_alu(&Z, 4, v); }
SG_HELPER void sg_xor(uint8_t v) { z80_alu(&Z, 5, v); }
SG_HELPER void sg_or(uint8_t v) { z80_alu(&Z, 6, v); }
SG_HELPER void sg_cp(uint8_t v) { z80_alu(&Z, 7, v); }
SG_HELPER uint8_t sg_inc(uint8_t v) { return z80_incdec(&Z, v, 0); }
SG_HELPER uint8_t sg_dec(uint8_t v) { return z80_incdec(&Z, v, 1); }
SG_HELPER uint8_t sg_rot0(uint8_t v) { return z80_rotate(&Z, v, 0); }
SG_HELPER uint8_t sg_rot1(uint8_t v) { return z80_rotate(&Z, v, 1); }
SG_HELPER uint8_t sg_rot2(uint8_t v) { return z80_rotate(&Z, v, 2); }
SG_HELPER uint8_t sg_rot3(uint8_t v) { return z80_rotate(&Z, v, 3); }
SG_HELPER uint8_t sg_rot4(uint8_t v) { return z80_rotate(&Z, v, 4); }
SG_HELPER uint8_t sg_rot5(uint8_t v) { return z80_rotate(&Z, v, 5); }
SG_HELPER uint8_t sg_rot6(uint8_t v) { return z80_rotate(&Z, v, 6); }
SG_HELPER uint8_t sg_rot7(uint8_t v) { return z80_rotate(&Z, v, 7); }
SG_HELPER void sg_daa(void) { z80_daa(&Z); }
/* ADC/SBC HL,rr, as in z80_execute */
SG_HELPER void sg_hl16(unsigned adc, uint16_t b) {
    uint16_t a = Z.hl;
    unsigned carry = Z.f & 1;
    uint32_t value = adc ? (uint32_t)a + b + carry : (uint32_t)a - b - carry;
    uint16_t r = (uint16_t)value;
    Z.f = (uint8_t)(((r >> 8) & (Z80_S | Z80_Y | Z80_X)) | (r ? 0 : Z80_Z) | (((a ^ b ^ r) & 0x1000) ? Z80_H : 0) |
                    ((value >> 16) & 1) | (adc ? 0 : Z80_N) | ((((adc ? ~(a ^ b) : (a ^ b)) & (a ^ r)) & 0x8000) ? Z80_PV : 0));
    Z.hl = r;
}
SG_HELPER void sg_neg(void) { Z.a = z80_add8(&Z, 0, Z.a, 0, 1); }
/* OUTI / OUTD, as in z80_execute (port C: the bus decodes the low byte) */
static inline __attribute__((always_inline)) void sg_outx(int delta) {
    const uint8_t v = RD(Z.hl);
    Z.b--;
    Z.hl = (uint16_t)(Z.hl + delta);
    SG_IO_OUT(Z.c, v);
    const unsigned s = v + Z.l;
    Z.f = (uint8_t)(z80_sz(Z.b) | (v & 0x80 ? Z80_N : 0) | (s > 255 ? Z80_H | Z80_C : 0) | z80_parity((uint8_t)((s & 7) ^ Z.b)));
}
SG_HELPER void sg_outi(void) { sg_outx(1); }
SG_HELPER void sg_outd(void) { sg_outx(-1); }
/* Instructions without a generated lowering: the interpreter's semantics
 * (pc and refresh included), expanded once here. */
SG_HELPER unsigned sg_op(const z80_decoded_t *d) { return z80_execute(&Z, d); }

/* T-states and refresh counter.  Only LD A,R reads R: a ROM without that
 * instruction (SG_TRACK_R 0, the generator's scan) does not need the counter
 * kept, which is a load, an add, a mask and a store at every group of
 * instructions.  Precise builds always keep it (they must equal the
 * interpreter, which does). */
#ifndef SG_TRACK_R
#define SG_TRACK_R 1
#endif
#ifndef SG_PRECISE
#define SG_PRECISE 0
#endif
#if SG_TRACK_R && SG_PRECISE
#define ADV(cy, rf) do { \
        Z80_CYC += (uint32_t)(cy); \
        Z.r = (uint8_t)((Z.r & 128) | ((Z.r + (rf)) & 127)); \
    } while (0)
#elif SG_TRACK_R /* R's bit 7 comes from r7 (z80.h): the sum may carry into it without harm */
#define ADV(cy, rf) do { \
        Z80_CYC += (uint32_t)(cy); \
        Z.r = (uint8_t)(Z.r + (rf)); \
    } while (0)
#else
#define ADV(cy, rf) ((void)(rf), Z80_CYC += (uint32_t)(cy))
#endif
#define CY(cy) (Z80_CYC += (uint32_t)(cy))
/* JR $ / JP $ of cy T-states and rf refreshes, a game waiting for its
 * interrupt (m0_idle.h): the loops that end before the next event but the
 * last, at once; the caller then runs the last one and its loop head's
 * SYNC, where spinning would have stopped. */
#define SG_IDLE(cy, rf) do { \
        if (!EVT()) { \
            const uint32_t n_ = m0_idle_loops(Z80_NEXT - Z80_CYC, (cy)) - 1u; \
            ADV(n_ * (cy), n_ * (rf)); \
        } \
    } while (0)
#define EVT() ((int32_t)(Z80_CYC - Z80_NEXT) >= 0)
#define SYNC(pc) do { if (EVT() && sg_event(pc)) return; } while (0)
/* Bounded syncs (m0recomp --meta-sync-cycles, default 40 T-states): the
 * fast mode's polls between loop heads, which keep an interrupt from
 * waiting a whole loop body.  SG_BOUNDED_SYNC=0 drops them (the code still
 * has the cycle flushes that precede them). */
#ifndef SG_BOUNDED_SYNC
#define SG_BOUNDED_SYNC 1
#endif
#if SG_BOUNDED_SYNC
#define BSYNC(pc) SYNC(pc)
#else
#define BSYNC(pc) ((void)0)
#endif
#ifndef SG_STOPPED
#define SG_STOPPED() 0
#endif
/* EI takes effect after the next instruction: force a sync there. */
#define EI_DONE() do { Z.ei_delay = 0; if (Z.irq) Z80_NEXT = Z80_CYC; } while (0)

/* Region entry: a guest that recurses without returning (stack reset and
 * jump back to its main loop from a handler) would overflow the C stack;
 * below the limit the region returns at once with pc untouched and its
 * callers unwind to a dispatch loop, which resumes from pc. */
#if defined(__arm__)
#define SG_SP() ({ uintptr_t sp_; __asm__ volatile("mov %0, sp" : "=r"(sp_)); sp_; })
#else
#define SG_SP() ((uintptr_t)__builtin_frame_address(0))
#endif
#define ENTER() do { if (SG_SP() < sg_stack_limit) return; } while (0)

/* A jump to another region: that region replaces the frame (no C stack
 * growth, no return through this one) where the compiler guarantees a tail
 * call; elsewhere a call then a return, the same behaviour. */
#if defined(__clang__) && defined(__has_attribute)
#if __has_attribute(musttail)
#define SG_MUSTTAIL 1
#endif
#endif
#ifdef SG_MUSTTAIL
#define SG_TAIL(f) do { __attribute__((musttail)) return f(); } while (0)
#else
#define SG_TAIL(f) do { f(); return; } while (0)
#endif

#define F_C 0x01
#define F_PV 0x04
#define F_Z 0x40
#define F_S 0x80
#endif
