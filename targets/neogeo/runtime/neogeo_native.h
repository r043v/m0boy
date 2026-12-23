#ifndef M0BOY_NEOGEO_NATIVE_H
#define M0BOY_NEOGEO_NATIVE_H

/* What the C written by the recompiler offers: the 68000's regions, then the sound CPU's entries. */
#include "neogeo_m68k.h"

/* Runs the region that holds m->pc, at least one instruction and no new one from slice_limit on.  Returns 0, having
 * done nothing, when the instruction at m->pc is not compiled. */
int ng68k_native(M68kMachine *m);

typedef unsigned (*NgNativeSoundRun)(z80_t *);
typedef struct {
    NgNativeSoundRun run;
    uint16_t length;
    uint8_t opcode;
} NgNativeSound;
NgNativeSound ng_native_sound(NgDomain domain, uint32_t offset);

/* The sound CPU's bus as chained code sees it: its fixed ROM window and its
 * RAM directly, the banked windows through the callbacks.  Nothing observes a
 * chain. */
typedef struct {
    const uint8_t *low;
    uint32_t low_size;
    uint8_t *ram;
} NgSoundBus;
extern _Thread_local NgSoundBus ng_sound_bus;
static inline __attribute__((always_inline)) uint8_t ng_z80_read(z80_t *cpu, uint16_t a)
{
    if (a >= 0xf800) return ng_sound_bus.ram[a & 0x7ff];
    if (a < ng_sound_bus.low_size) return ng_sound_bus.low[a];
    return cpu->read(cpu->user, a);
}
static inline __attribute__((always_inline)) void ng_z80_write(z80_t *cpu, uint16_t a, uint8_t v)
{
    (void)cpu;
    if (a >= 0xf800) ng_sound_bus.ram[a & 0x7ff] = v;   /* the rest of the map ignores writes */
}
unsigned ng_z80_chain_m(z80_t *cpu, uint64_t stop);
unsigned ng_z80_chain_sm1(z80_t *cpu, uint64_t stop);

#endif
