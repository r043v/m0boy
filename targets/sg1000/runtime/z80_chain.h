#ifndef M0_Z80_CHAIN_H
#define M0_Z80_CHAIN_H
/* Support of the chained Z80 code of recompiler/src/z80_chain_emit.h, for any
 * Z80 platform.  A chain runs compiled instructions back to back until
 * cpu->cycles reaches `stop`, the next point where the platform has something
 * to do (interrupt, timer, shared access); it never holds an instruction that
 * touches the ports or the interrupt state. */
#include "z80.h"

/* A wait loop (it only tests memory, so every lap leaves the same state) has
 * just run a whole lap and branched back: account at once for the laps that
 * end before `stop`.  `period`, `length` and `refresh` are constants of the
 * loop, so the division compiles to a multiplication. */
static inline __attribute__((always_inline))
void z80_skip_laps(z80_t *c, uint64_t stop, unsigned *count, unsigned period, unsigned length, unsigned refresh)
{
    if (c->cycles + period >= stop) return;
    const uint32_t laps = (uint32_t)(stop - c->cycles - 1u) / period;
    c->cycles += (uint64_t)laps * period;
    c->r = (uint8_t)((c->r & 128) | ((c->r + laps * refresh) & 127));
    *count += laps * length;
}
#endif
