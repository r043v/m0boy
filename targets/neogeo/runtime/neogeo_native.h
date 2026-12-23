#ifndef M0BOY_NEOGEO_NATIVE_H
#define M0BOY_NEOGEO_NATIVE_H

/* What the C written by the recompiler uses: the 68000's entries, then the sound CPU's. */
#include "neogeo_m68k.h"

int ng_native_main_mapped(const M68kMachine *m, uint32_t pc);
int ng_native_main(M68kMachine *m, uint32_t pc, uint16_t op);

/* The head of every compiled instruction: inlined, so that its constant
 * opcode folds the timing tests away. */
static inline __attribute__((always_inline))
void ng_native_begin(M68kMachine *m, uint16_t op, unsigned cycles, unsigned fetched, uint32_t next)
{
    m->last_opcode = op;
    m->insn_cycles = m->cycles;
    m68k_spend(m, M68K_ADJUST(m, op, cycles));
    ++m->instructions;
    m->pc = next;
    M68K_TRACE.fetched = fetched;
}

/* Goes straight on to the compiled instruction at `next`: the CPU is there and
 * nothing is due before it starts. */
static inline __attribute__((always_inline)) int ng_chain(M68kMachine *m, uint32_t next)
{
    if (m->pc != next || m->frame_cycles >= m->slice_limit) return 0;
    m->insn_cycles = m->cycles;
    return 1;
}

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
