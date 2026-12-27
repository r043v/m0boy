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
enum { M0_GBA_FUNC_RETURN = 0, M0_GBA_FUNC_LEAVE = 1, M0_GBA_FUNC_CHANGED = 2, M0_GBA_FUNC_EXCEPTION = 3 };
typedef unsigned (*GbaRegion)(GbaBus *);
extern uint64_t gba_aot_steps;

/* A fixed-address data access from generated code. With constant arguments
   the compiler folds the region and width; fixed peripherals are called
   directly, while ROM, saves and other dynamic cases return to the faithful
   bus. */
GBA_INLINE int gba_fixed_access(GbaBus *g, uint32_t address, unsigned size, unsigned flags, uint32_t *value)
{
#ifdef GBA_TRACE
    if (GBA_RARE(g->trace)) return gba_memory(g, address, size, flags, value);
#endif
    uint32_t a = address & ~(size - 1u);
    unsigned region = a >> 24;
    if (region == 3) {
        uint8_t *p = g->iwram + (a & 0x7fff);
        g->sequential = 0;
        gba_spend(g, 1);
        if (flags & A4_WRITE) gba_store(p, size, *value);
        else *value = gba_load(p, size);
        return 1;
    }
    if (region == 2) {
        uint8_t *p = g->ewram + (a & 0x3ffff);
        g->sequential = 0;
        gba_spend(g, size == 4 ? 6u : 3u);
        if (flags & A4_WRITE) gba_store(p, size, *value);
        else *value = gba_load(p, size);
        return 1;
    }
    if (region == 4) return gba_io_access(g, a, size, flags, value);
    if (region >= 5 && region <= 7) return gba_video_access(g, a, size, flags, value);
    return gba_memory(g, address, size, flags, value);
}

GBA_SHARED int gba_wanted(GbaBus *g)
{
    int line = gba_irq_line(g);
    return (g->attention & (GBA_HALT | GBA_VBLANK)) || (line && !(g->cpu.cpsr & A4_I));
}

/* `next_fetch` always holds the address reached here: see gba_aot_run. */
GBA_INLINE void gba_fetch_at(GbaBus *g, uint32_t pc, unsigned size)
{
#ifdef M0_ARM_PORT
    /* True-port clock: fetch timing is not charged; time advances at waits
       and at the machine accesses below. */
    (void)size;
    g->last_fetch = pc;
    g->sequential = 1;
#else
    unsigned cycles = gba_fetch_cycles(g, pc + 2 * size, size, g->sequential);
    g->last_fetch = pc;
    g->sequential = 1;
    gba_advance(g, cycles);
#endif
}

#ifdef M0_ARM_PORT
/* Advance directly to the next hardware event: the true-port wait primitive. */
GBA_SHARED void gba_port_wait(GbaBus *g)
{
    uint32_t delta = g->next - g->now;
    gba_advance(g, delta ? delta : 1u);
}

/* Read a polled value without charging the iteration to the clock. */
GBA_INLINE int gba_port_sample(GbaBus *g, uint32_t port, unsigned size, uint32_t *sample)
{
    if (size != 1u && size != 2u && size != 4u) return 0;
    if ((port & (size - 1u)) != 0u) return 0;
    if ((port >> 24) == 3) {
        if ((port & 0x7fff) + size > 0x8000u) return 0;
        *sample = gba_load(g->iwram + (port & 0x7fff), size);
        return 1;
    }
    if (port >= 0x04000000u && port < 0x04000400u) {
        *sample = gba_io_read(g, port, size);
        return 1;
    }
    return 0;
}

/* Safety valve for a loop that waits on software: after enough back edges
   without time moving, let the next hardware event in. */
GBA_SHARED void gba_port_backedge(GbaBus *g, uint32_t pc)
{
    (void)pc;
    static const GbaBus *owner;
    static uint32_t when, hits;
    if (owner != g || when != g->now) {
        owner = g;
        when = g->now;
        hits = 0;
    }
    if (++hits >= 4096u) {
        hits = 0;
        gba_port_wait(g);
        when = g->now;
    }
}
#endif

/* Reserve a register-only span before the next device deadline. The emitter
   splits at Game Pak burst boundaries. Failed reservations change no state. */
GBA_INLINE int gba_cart_span(GbaBus *g, uint32_t pc, unsigned size, unsigned count, unsigned sequential) {
    const uint32_t addr = pc + 2 * size;
    const unsigned region = addr >> 24;
    uint32_t end;
    if (!(g->waitcnt & 0x4000)) {
        const uint8_t *cost = g->cost[region][size >> 2];
        unsigned seq = sequential && (addr & 0x1ffff);
        end = g->now + cost[seq] + (count - 1) * cost[1];
    } else {
        unsigned duty = g->cost[region][0][1];
        if (g->prefetch_mgba) return 0;
        if (!g->prefetch_on || g->prefetch_head != addr) {
            unsigned seq = sequential && (addr & 0x1ffff);
            end = g->now + g->cost[region][size >> 2][seq] + (count - 1) * (size / 2) * duty;
        } else {
            /* The FIFO cannot grow during uninterrupted fetches. Unless it
               saturates initially or still has a lead at the end, the last
               halfword's arrival fixes both the clock and the empty FIFO. */
            unsigned queued = g->prefetch_count;
            unsigned elapsed = g->now - g->prefetch_at;
            if (elapsed >= (8 - queued) * duty) return 0;
            unsigned needed = count * (size / 2);
            if (needed <= queued || (needed - queued) * duty < elapsed + count) return 0;
            end = g->prefetch_at + (needed - queued) * duty;
        }
    }
    if ((int32_t)(end - g->next) >= 0) return 0;
    if (g->waitcnt & 0x4000) {
        g->prefetch_on = 1;
        g->prefetch_count = 0;
        g->prefetch_at = end;
        g->prefetch_head = addr + count * size;
    }
    g->now = end;
    return 1;
}

GBA_SHARED int gba_rom_run(GbaBus *g, uint32_t pc, unsigned size, unsigned count)
{
    if (g->attention || !gba_cart_span(g, pc, size, count, g->sequential)) return 0;
    g->last_fetch = pc + size * (count - 1);
    g->sequential = 1;
    return 1;
}

/* A taken Thumb branch refills two halfwords and leaves the FIFO empty.
   With a sequential wait of at least two clocks the I/O read and load
   interlock fit entirely inside the next fetch. Each lap then restores
   this same pipeline state. DMA and IRQ handlers cannot change an IWRAM
   flag before the next event. LCD status also stays constant. */
GBA_SHARED unsigned gba_poll_cost(GbaBus *g, uint32_t pc, uint32_t port,
                                  unsigned count, uint32_t *sample)
{
#ifdef GBA_TRACE
    if (g->trace) return 0;
#endif
    /* With two-clock waits the first fetch after the load consumes a
       buffered halfword in one clock. The following fetch pays it back. */
    if (count < 3 || g->attention || !(g->waitcnt & 0x4000) || g->prefetch_mgba || g->credit ||
        !g->prefetch_on || g->prefetch_head != pc + 4 || g->prefetch_count ||
        g->prefetch_at != g->now || !g->sequential) return 0;
    const uint8_t *cost = g->cost[pc >> 24][0];
    if (cost[1] < 2 || (port & 1)) return 0;
    if ((port >> 24) == 3) *sample = gba_load(g->iwram + (port & 0x7fff), 2);
    else if (port == 0x04000004 || port == 0x04000006) *sample = gba_io_read(g, port, 2);
    else return 0;
    return cost[0] + (count + 1) * cost[1];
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
