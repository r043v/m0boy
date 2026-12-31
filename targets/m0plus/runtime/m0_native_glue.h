#ifndef M0BOY_M0_NATIVE_GLUE_H
#define M0BOY_M0_NATIVE_GLUE_H
/* Vocabulary of the generated Thumb code (m0_native_page_*.c).  A page
 * function runs chains of instructions: registers and flags live in the CPU
 * struct, cycles accumulate in `c` and reach the clock when the chain ends,
 * and the machine (timers, DMA, NVIC) is looked at only where something can
 * have changed:
 *   - at the start of a block, where `room` (cycles before the next deadline,
 *     samd21_room) must cover the block's longest path; otherwise the
 *     instruction goes to the interpreter, which ticks after every one;
 *   - after an instruction that reached the machine (an access outside SRAM,
 *     a poll-loop skip, PRIMASK), which ends the chain: the access saw the
 *     right time because the cycles so far were put on the clock first.
 * Same cycles and side effects as m0_cpu_execute, instruction by instruction. */
#include "m0_cpu.h"
#include "m0_machine.h"
#include <string.h>

extern const uint8_t m0_rom[];
#ifndef M0_FLASH_BASE
#error "M0_FLASH_BASE missing"
#endif
#define TGT_META 0
#define TGT_POKITTO 1
#define T TGT_META
/* Registers and flags of a page are C locals, so the compiler keeps them in
 * host registers and drops the flags nobody reads.  They go back to the CPU
 * struct wherever something else can look at them: on every way out, around
 * an exception return and before the loop detector. */
#define M0_STATE uint32_t R[16]; uint8_t gN, gZ, gC, gV
#define M0_LOAD() do { memcpy(R, m->r, sizeof R); gN = m->n; gZ = m->z; gC = m->c; gV = m->v; } while (0)
#define M0_STORE() do { memcpy(m->r, R, 15 * sizeof *R); m->n = gN; m->z = gZ; m->c = gC; m->v = gV; } while (0)
#define regs R
#define fN gN
#define fZ gZ
#define fC gC
#define fV gV
#define primask (m->primask)
#define irq_work() (hw = 1)
#define exc_active() ((uint32_t)m->exception)
#define pk_blx(op) ((void)0)
#define stepTicks m0_native_sink
#define setNZ(r) do { const uint32_t nz_ = (r); gN = (uint8_t)(nz_ >> 31); gZ = (uint8_t)(nz_ == 0); } while (0)
#define addSetCond(a, b, k) m0_local_add(&gN, &gZ, &gC, &gV, (a), (b), (unsigned)(k))
#define BRANCH(t) do { cyc = 2; br = 1; bt = (t); } while (0)
#define BRANCH_LOCAL(t) do { cyc = 2; br = 1; bt = (t); blocal = 1; } while (0)
#define LD32(a) m0_ld(m, (a), 4, &c, &hw)
#define LD16(a) m0_ld(m, (a), 2, &c, &hw)
#define LD8(a) m0_ld(m, (a), 1, &c, &hw)
#define ST32(a, v) m0_st(m, (a), (v), 4, &c, &hw)
#define ST16(a, v) m0_st(m, (a), (v), 2, &c, &hw)
#define ST8(a, v) m0_st(m, (a), (v), 1, &c, &hw)
#define stm_t(t, a, list, n) m0_stm(m, R, (a), (list), &c, &hw)
#define ldm_t(t, a, list, n, wp) m0_ldm(m, R, (a), (list), &c, &hw)
/* a short loop that stores nothing: if its registers repeat, the wait is spent */
#define loop_spin(pc) do { M0_STORE(); c += m0_native_loop(m, (pc), c); } while (0)
#define idle_spin(pc, addr) do { M0_STORE(); m->cycles += c; c = 0; hw = 1; m0_native_idle(m, (pc), (addr)); } while (0)

static uint32_t m0_native_sink;
static inline uint32_t m0_local_add(uint8_t *n, uint8_t *z, uint8_t *cf, uint8_t *v,
                                    uint32_t a, uint32_t b, unsigned carry) {
    const uint64_t wide = (uint64_t)a + b + carry;
    const uint32_t value = (uint32_t)wide;
    *cf = (uint8_t)(wide >> 32);
    *v = (uint8_t)((~(a ^ b) & (a ^ value)) >> 31);
    *n = (uint8_t)(value >> 31);
    *z = (uint8_t)(value == 0);
    return value;
}
static inline uint32_t m0_bswap32(uint32_t x) {
    return x << 24 | (x & 0xff00u) << 8 | (x >> 8 & 0xff00u) | x >> 24;
}

/* Anything but SRAM goes to the board (samd21.c): flash reads and the few
 * registers it can serve without ending the chain run there, the rest puts
 * the chain's cycles on the clock first and sets *hw. */
uint32_t m0_native_ld_slow(M0Cpu *m, uint32_t a, unsigned n, uint32_t *c, int *hw);
void m0_native_st_slow(M0Cpu *m, uint32_t a, uint32_t v, unsigned n, uint32_t *c, int *hw);

/* The board's SRAM size, a constant so that the RAM test stays an immediate:
 * the whole array unless the program states a smaller one (the Pokitto's). */
#ifndef M0_RAM_BYTES
#define M0_RAM_BYTES sizeof(((M0Machine *)0)->ram)
#endif

static inline uint32_t m0_ld(M0Cpu *m, uint32_t a, unsigned n, uint32_t *c, int *hw) {
    M0Machine *b = (M0Machine *)m->board;
    uint32_t o = a - b->ram_base, v = 0;
    if (__builtin_expect(o <= M0_RAM_BYTES - n, 1)) { memcpy(&v, b->ram + o, n); return v; }
    return m0_native_ld_slow(m, a, n, c, hw);
}
/* code a copy put in RAM still holds the bytes it was translated from */
static inline int m0_native_same(M0Cpu *m, uint32_t a, uint32_t value, unsigned n) {
    const M0Machine *b = (const M0Machine *)m->board;
    uint32_t o = a - b->ram_base, v = 0;
    if (o > M0_RAM_BYTES - n) return 0;
    memcpy(&v, b->ram + o, n);
    return v == value;
}
static inline void m0_st(M0Cpu *m, uint32_t a, uint32_t v, unsigned n, uint32_t *c, int *hw) {
    M0Machine *b = (M0Machine *)m->board;
    uint32_t o = a - b->ram_base;
    ++m->stores;
    if (__builtin_expect(o <= M0_RAM_BYTES - n, 1)) { memcpy(b->ram + o, &v, n); return; }
    m0_native_st_slow(m, a, v, n, c, hw);
}
static inline void m0_stm(M0Cpu *m, const uint32_t *r, uint32_t a, uint32_t list, uint32_t *c, int *hw) {
    for (; list; list &= list - 1, a += 4) m0_st(m, a, r[__builtin_ctz(list)], 4, c, hw);
}
static inline void m0_ldm(M0Cpu *m, uint32_t *r, uint32_t a, uint32_t list, uint32_t *c, int *hw) {
    for (; list; list &= list - 1, a += 4) r[__builtin_ctz(list)] = m0_ld(m, a, 4, c, hw);
}
static inline void m0_native_branch(M0Cpu *m, uint32_t t) {
    if (t == 0xfffffff1u || t == 0xfffffff9u) m0_cpu_exc_return(m, t);
    else if (!(t & 1u)) m->fault = 1;
    else m->r[15] = t & ~1u;
}
/* a poll loop (load, compare, branch back) whose value only an event can
 * change: the board spends the wait up to its next deadline */
void m0_native_idle(M0Cpu *m, uint32_t pc, uint32_t addr);
uint32_t m0_native_loop(M0Cpu *m, uint32_t pc, uint32_t pending);
#endif
