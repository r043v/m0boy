#ifndef M0BOY_NEOGEO_NATIVE_H
#define M0BOY_NEOGEO_NATIVE_H

/* What the C written by the recompiler offers: the 68000's regions, then the sound CPU's entries. */
#include "neogeo_m68k.h"

/* Runs the region that holds m->pc, at least one instruction and no new one from slice_limit on.  Returns 0, having
 * done nothing, when the instruction at m->pc is not compiled. */
int ng68k_native(M68kMachine *m);

/* The sound CPU's bus as chained code sees it: the fixed low window (M or
 * SM1), the four banked M windows and the 2 KiB of sound RAM, all in place.
 * Nothing observes a translated run. */
typedef struct {
    const uint8_t *low;
    uint32_t low_size;
    const uint8_t *m;
    uint32_t m_size;
    uint8_t *ram;
    uint32_t bank_base[4];
    uint8_t m_pow2;
} NgSoundBus;
extern _Thread_local NgSoundBus ng_sound_bus;
static inline __attribute__((always_inline)) uint8_t ng_z80_rd_fast(uint16_t a)
{
    if (a >= 0xf800u) return ng_sound_bus.ram[a & 0x7ffu];
    if (a < 0x8000u) return a < ng_sound_bus.low_size ? ng_sound_bus.low[a] : 0xff;
    uint32_t off;
    if (a < 0xc000u) off = ng_sound_bus.bank_base[0] | (a & 0x3fffu);
    else if (a < 0xe000u) off = ng_sound_bus.bank_base[1] | (a & 0x1fffu);
    else if (a < 0xf000u) off = ng_sound_bus.bank_base[2] | (a & 0xfffu);
    else off = ng_sound_bus.bank_base[3] | (a & 0x7ffu);
    if (!ng_sound_bus.m_size) return 0xff;
    if (ng_sound_bus.m_pow2) off &= ng_sound_bus.m_size - 1u;
    else off %= ng_sound_bus.m_size;
    return ng_sound_bus.m[off];
}
static inline __attribute__((always_inline)) void ng_z80_wr_fast(uint16_t a, uint8_t v)
{
    if (a >= 0xf800u) ng_sound_bus.ram[a & 0x7ffu] = v;   /* the rest of the map ignores writes */
}
void ng_z80_prepare_bus(const z80_t *cpu);
uint32_t ng_z80_loc(const z80_t *cpu, uint16_t pc);
void ng_z80_sound_run(z80_t *cpu, uint64_t stop);
#endif
