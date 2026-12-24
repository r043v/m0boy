/* Support of the generated parts. Each macro stands for one piece of gba_step
   with the address, width and instruction known in advance. */
#ifndef M0_GBA_AOT_CODE_H
#define M0_GBA_AOT_CODE_H
#if defined(__GNUC__)
#define M0_ARMV4T_FOLD static inline __attribute__((always_inline))
#define GBA_MEMORY GBA_SHARED
#endif
#include "gba_core.h"

/* A region returns AGAIN to look its next address up, or the reason why
   gba_step has to run an instruction. */
enum { AOT_LEAVE, AOT_AGAIN, AOT_MISS };
typedef unsigned (*GbaRegion)(GbaBus *);
extern uint64_t gba_aot_steps;

GBA_SHARED int gba_wanted(GbaBus *g)
{
    int line = gba_irq_line(g);
    return (g->attention & (GBA_HALT | GBA_VBLANK)) || (line && !(g->cpu.cpsr & A4_I));
}

/* `next_fetch` always holds the address reached here: see gba_aot_run. */
GBA_INLINE void gba_fetch_at(GbaBus *g, uint32_t pc, unsigned size)
{
    unsigned cycles = gba_fetch_cycles(g, pc + 2 * size, size, g->sequential);
    g->last_fetch = pc;
    g->sequential = 1;
    gba_advance(g, cycles);
}

GBA_INLINE Armv4tExit gba_exit(Armv4tState *cpu, Armv4tExit result)
{
    (void)cpu;
    return result;
}

GBA_INLINE uint32_t gba_alu(Armv4tState *cpu, Armv4tArmOp op, uint32_t a, uint32_t b,
                            int flags, int carry)
{
    Armv4tShift rhs = {b, carry ? A4_C : 0};
    Armv4tResult r = armv4t_alu(op, a, rhs, cpu->cpsr);
    if (flags) armv4t_flags(cpu, r);
    return r.value;
}

GBA_INLINE void gba_nz(Armv4tState *cpu, uint32_t value)
{
    cpu->cpsr = (cpu->cpsr & ~(A4_N | A4_Z)) | armv4t_nz(value);
}

GBA_INLINE Armv4tExit gba_thumb_word(Armv4tState *cpu, uint32_t pc, Armv4tThumbOp op,
                                     uint8_t rd, uint8_t rn, int32_t offset)
{
    Armv4tBus bus = gba_cpu_bus(cpu);
    Armv4tThumb t = {op, offset, 0, rd, rn, T4_NONE, 14};
    return armv4t_thumb_memory(cpu, &bus, t, pc);
}

/* Anything the emitter leaves to the common processor. */
GBA_SHARED Armv4tExit gba_arm(Armv4tState *cpu, uint32_t word, uint32_t pc)
{
    Armv4tBus bus = gba_full_bus(cpu);
    cpu->r[15] = pc;
    return armv4t_run_arm(cpu, &bus, armv4t_arm(word));
}

GBA_SHARED Armv4tExit gba_thumb(Armv4tState *cpu, uint32_t word, uint32_t pc)
{
    Armv4tBus bus = gba_full_bus(cpu);
    cpu->r[15] = pc;
    return armv4t_run_thumb(cpu, &bus, armv4t_thumb((uint16_t)word));
}

void gba_aot_changed(GbaBus *, uint32_t pc, unsigned size);

#define C A4_C
#define true 1
#define false 0

/* Everything that precedes an instruction. In the cartridge it is long
   enough to be shared; in RAM it folds to a few operations. */
GBA_INLINE int gba_begin(GbaBus *g, uint32_t pc, unsigned size)
{
    if (GBA_RARE(g->attention) && gba_wanted(g)) {
        g->cpu.r[15] = pc;
        return 0;
    }
    gba_fetch_at(g, pc, size);
    return 1;
}
GBA_SHARED int gba_begin_thumb(GbaBus *g, uint32_t pc) { return gba_begin(g, pc, 2); }
GBA_SHARED int gba_begin_arm(GbaBus *g, uint32_t pc) { return gba_begin(g, pc, 4); }

#define BEGIN(PC, SIZE) \
    if (GBA_RARE(!(!gba_in_cart(PC) ? gba_begin(g, PC, SIZE) : (SIZE) == 2 ? \
                   gba_begin_thumb(g, PC) : gba_begin_arm(g, PC)))) goto leave; \
    ++steps;
/* Code in RAM may have been replaced since the recompilation. */
#define CHECK(PC, SIZE, WORD, MEMORY) \
    if (GBA_RARE(gba_load(MEMORY, SIZE) != (WORD))) EXACT(PC, SIZE)
/* The BIOS only shows its last instruction to the program. */
#define LATCH() g->bios_latch = gba_open_bus(g);
/* The common step finishes the instruction and counts it. */
#define EXACT(PC, SIZE) { \
        --steps; \
        cpu->r[15] = PC; \
        g->next_fetch = (PC) + (SIZE); \
        gba_aot_changed(g, PC, SIZE); \
        goto jumped; \
    }
#define GO(PC) { cpu->r[15] = PC; goto jumped; }

#endif
