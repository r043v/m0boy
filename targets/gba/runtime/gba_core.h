/* What an instruction does to the machine, shared by gba_step and by the
   recompiled code: with a constant instruction the compiler folds the rest. */
#ifndef M0_GBA_CORE_H
#define M0_GBA_CORE_H
#include "gba_bus.h"

#if defined(__GNUC__)
#define GBA_RARE(x) __builtin_expect(!!(x), 0)
#define GBA_INLINE static inline __attribute__((always_inline))
/* Shared by thousands of recompiled instructions: one copy per file. */
#define GBA_SHARED static __attribute__((noinline, unused))
#else
#define GBA_RARE(x) (x)
#define GBA_INLINE static inline
#define GBA_SHARED static inline
#endif
#ifndef GBA_MEMORY
#define GBA_MEMORY static inline
#endif

GBA_INLINE uint32_t gba_load(const uint8_t *p, unsigned size)
{
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    if (size == 4) { uint32_t v; memcpy(&v, p, 4); return v; }
    if (size == 2) { uint16_t v; memcpy(&v, p, 2); return v; }
    return *p;
#else
    uint32_t v = 0;
    for (unsigned i = 0; i < size; ++i) v |= (uint32_t)p[i] << (8 * i);
    return v;
#endif
}

GBA_INLINE void gba_store(uint8_t *p, unsigned size, uint32_t v)
{
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    if (size == 4) memcpy(p, &v, 4);
    else if (size == 2) { uint16_t h = (uint16_t)v; memcpy(p, &h, 2); }
    else *p = (uint8_t)v;
#else
    for (unsigned i = 0; i < size; ++i) p[i] = (uint8_t)(v >> (8 * i));
#endif
}

GBA_INLINE void gba_advance(GbaBus *g, unsigned cycles)
{
    g->now += cycles;
    if (GBA_RARE((int32_t)(g->now - g->next) >= 0)) gba_events(g);
}

/* The processor sees the request late, and its end as late: a request
   withdrawn at once still interrupts. */
static inline int gba_irq_line(GbaBus *g)
{
    if (g->irq_high) return g->now - g->irq_at >= GBA_IRQ_DELAY;
    if (!(g->attention & GBA_IRQ)) return 0;
    if (g->now - g->irq_end < GBA_IRQ_DELAY) return g->now - g->irq_at >= GBA_IRQ_DELAY;
    g->attention &= ~(unsigned)GBA_IRQ;
    return 0;
}

GBA_INLINE int gba_in_cart(uint32_t a) { return a - 0x08000000u < 0x06000000u; }

/* The Game Pak prefetch unit reads on while the cartridge bus is free and
   holds up to eight halfwords. Its progress is only computed when asked. */
static inline unsigned gba_prefetch(GbaBus *g, uint32_t a, unsigned size, unsigned seq)
{
    const uint8_t *cost = g->cost[a >> 24][0];
    unsigned duty = cost[1], need = size / 2, cycles;
    if (g->prefetch_on && a == g->prefetch_head) {
        /* An empty FIFO with the next halfword still in flight stalls
           until the last requested halfword arrives. */
        if (!g->prefetch_count && g->now - g->prefetch_at < duty) {
            g->prefetch_at += need * duty;
            g->prefetch_head = a + size;
            return g->prefetch_at - g->now;
        }
        while (g->prefetch_count < 8 && g->now - g->prefetch_at >= duty) {
            ++g->prefetch_count;
            g->prefetch_at += duty;
        }
        if (g->prefetch_count == 8) g->prefetch_at = g->now;
        if (g->prefetch_count >= need) {
            g->prefetch_count -= need;
            cycles = 1;
        } else {
            cycles = duty - (g->now - g->prefetch_at);
            if (need - g->prefetch_count == 2) cycles += duty;
            g->prefetch_count = 0;
            g->prefetch_at = g->now + cycles;
        }
    } else {
        cycles = g->cost[a >> 24][size >> 2][seq && (a & 0x1ffff)];
        g->prefetch_on = 1;
        g->prefetch_count = 0;
        g->prefetch_at = g->now + cycles;
    }
    g->prefetch_head = a + size;
    return cycles;
}

/* The kind of the instruction being executed, for the count below. */
enum { GBA_OTHER, GBA_SHIFT, GBA_LOAD_BLOCK };
unsigned gba_running(const GbaBus *);

/* The other count: every fetch is paid in full, and the wait of an access or
   of an internal cycle disappears as long as the halfwords read meanwhile fit
   in the buffer, whether the program uses them or jumps away. */
static inline unsigned gba_prefetch_credit(GbaBus *g, uint32_t a, unsigned size, unsigned seq)
{
    unsigned ahead = g->credit_end - a;
    seq = seq || (g->prefetch_on && a == g->prefetch_head);
    g->prefetch_on = 1;
    g->prefetch_head = a + size;
    g->credit_used = ahead < 16 ? ahead >> 1 : 0;
    g->credit_spent = 0;
    g->credit = (8 - g->credit_used) * g->cost[a >> 24][0][1];
    return g->cost[a >> 24][size >> 2][seq];
}

/* The part of these cycles the credit does not cover. */
GBA_SHARED unsigned gba_credit_spend(GbaBus *g, unsigned cycles)
{
    uint32_t a = g->last_fetch + 2 * g->fetch_size;
    unsigned duty = g->cost[a >> 24 & 15][0][1], before = g->credit_spent;
    unsigned spent = g->credit_spent = before + cycles, read = 1;
    while (read < 8 - g->credit_used && read * duty < spent) ++read;
    g->credit_end = a + 2 * (read + g->credit_used - 1);
    return spent <= g->credit ? 0 : before >= g->credit ? cycles : spent - g->credit;
}

/* Time the program spends outside its fetches. */
GBA_INLINE void gba_spend(GbaBus *g, unsigned cycles)
{
    if (GBA_RARE(g->credit)) cycles = gba_credit_spend(g, cycles);
    gba_advance(g, cycles);
}

GBA_INLINE unsigned gba_fetch_cycles(GbaBus *g, uint32_t a, unsigned size, unsigned seq)
{
    if (a >= 0x10000000u) return 1;
    if (gba_in_cart(a) && (g->waitcnt & 0x4000))
        return GBA_RARE(g->prefetch_mgba) ? gba_prefetch_credit(g, a, size, seq) : gba_prefetch(g, a, size, seq);
    return g->cost[a >> 24][size >> 2][seq && (a & 0x1ffff)];
}

/* The fetch issued while the instruction at `pc` executes. */
GBA_INLINE void gba_fetch(GbaBus *g, uint32_t pc, unsigned size)
{
    unsigned cycles = gba_fetch_cycles(g, pc + 2 * size, size,
                                       g->sequential && pc == g->next_fetch);
    g->last_fetch = pc;
    g->fetch_size = size;
    g->next_fetch = pc + size;
    g->sequential = 1;
    gba_advance(g, cycles);
}

/* A taken branch drops the pipeline and fetches its two first instructions. */
GBA_SHARED void gba_refill_at(GbaBus *g, uint32_t pc, unsigned size)
{
    g->credit = 0;
    if (GBA_RARE(g->prefetch_mgba)) {
        g->prefetch_on = 0;
        g->credit_end = 0;
    }
    /* A fresh cartridge burst resets the FIFO. Combine both reads
       only if no device can observe or change the intermediate state. */
    if (gba_in_cart(pc) && (g->waitcnt & 0x4000) && !g->prefetch_mgba &&
        (!g->prefetch_on || pc != g->prefetch_head) &&
        (pc >> 24) == ((pc + size) >> 24)) {
        const uint8_t (*cost)[2] = g->cost[pc >> 24];
        unsigned end = g->now + cost[size >> 2][0] + (size / 2) * cost[0][1];
        if ((int32_t)(end - g->next) < 0) {
            g->prefetch_on = 1;
            g->prefetch_count = 0;
            g->prefetch_at = g->now = end;
            g->prefetch_head = pc + 2 * size;
            g->next_fetch = pc;
            g->sequential = 1;
            return;
        }
    }
    gba_advance(g, gba_fetch_cycles(g, pc, size, 0));
    gba_advance(g, gba_fetch_cycles(g, pc + size, size, 1));
    g->next_fetch = pc;
    g->sequential = 1;
}

static inline void gba_refill(GbaBus *g)
{
    gba_refill_at(g, g->cpu.r[15], g->cpu.cpsr & A4_T ? 2 : 4);
}

/* Data accesses of the program: the memories without side effects inline. */
#ifdef GBA_TRACE
static inline int gba_transfer(void *, uint32_t, unsigned, unsigned, uint32_t *);
GBA_MEMORY int gba_memory(void *context, uint32_t address, unsigned size,
                             unsigned flags, uint32_t *value)
{
    GbaBus *g = context;
    int done = gba_transfer(g, address, size, flags, value);
    if (g->trace) g->trace(g->trace_context, address & ~(size - 1u), size, flags & A4_WRITE, *value);
    return done;
}
static inline int gba_transfer(void *context, uint32_t address, unsigned size,
                               unsigned flags, uint32_t *value)
#else
GBA_MEMORY int gba_memory(void *context, uint32_t address, unsigned size,
                             unsigned flags, uint32_t *value)
#endif
{
    GbaBus *g = context;
    uint32_t a = address & ~(size - 1u);
    uint8_t *p;
    unsigned cycles;
    if (a >> 24 == 3) {
        p = g->iwram + (a & 0x7fff);
        cycles = 1;
    } else if (a >> 24 == 2) {
        p = g->ewram + (a & 0x3ffff);
        cycles = size == 4 ? 6 : 3;
    } else {
        return gba_access(g, address, size, flags, value);
    }
    g->sequential = 0;
    gba_spend(g, cycles);
    if (flags & A4_WRITE) gba_store(p, size, *value);
    else *value = gba_load(p, size);
    return 1;
}

/* The processor state opens the machine. Transfers never call the BIOS. */
GBA_INLINE Armv4tBus gba_cpu_bus(Armv4tState *cpu)
{
    Armv4tBus bus = {(GbaBus *)cpu, gba_memory, NULL, NULL, 0};
    return bus;
}

GBA_INLINE Armv4tBus gba_full_bus(Armv4tState *cpu)
{
    Armv4tBus bus = gba_cpu_bus(cpu);
    if (((GbaBus *)cpu)->hle) bus.swi = gba_bios_swi;
    return bus;
}

/* ARM7TDMI stops after each byte if the remaining bits are all sign extension
   or zero. Unsigned long products only stop on zero. */
static inline unsigned gba_multiply_cycles(uint32_t x, int sign)
{
    for (unsigned m = 1; m < 4; ++m) {
        uint32_t mask = UINT32_MAX << (8 * m);
        if (!(x & mask) || (sign && (x & mask) == mask)) return m;
    }
    return 4;
}

GBA_INLINE unsigned gba_arm_internal(const Armv4tState *cpu, Armv4tArm t)
{
    if (t.op <= A4_MVN) return t.rs != A4_NONE && armv4t_pass(t.cond, cpu->cpsr);
    switch (t.op) {
    case A4_MUL: case A4_MLA: case A4_UMULL: case A4_UMLAL: case A4_SMULL: case A4_SMLAL:
        if (!armv4t_pass(t.cond, cpu->cpsr)) return 0;
        return gba_multiply_cycles(cpu->r[t.rs], t.op != A4_UMULL && t.op != A4_UMLAL)
             + (t.op >= A4_UMULL) + (t.op == A4_MLA || t.op == A4_UMLAL || t.op == A4_SMLAL);
    case A4_LDR: case A4_LDRB: case A4_LDRH: case A4_LDRSB: case A4_LDRSH:
    case A4_LDM: case A4_SWP: case A4_SWPB: return armv4t_pass(t.cond, cpu->cpsr);
    default: return 0;
    }
}

GBA_INLINE unsigned gba_thumb_internal(const Armv4tState *cpu, Armv4tThumb t)
{
    switch (t.op) {
    case T4_MUL: return gba_multiply_cycles(cpu->r[t.rd], 1);
    case T4_LSL_REG: case T4_LSR_REG: case T4_ASR_REG: case T4_ROR:
    case T4_LDR: case T4_LDRB: case T4_LDRH: case T4_LDRSB: case T4_LDRSH:
    case T4_LDM: case T4_POP: return 1;
    default: return 0;
    }
}

GBA_SHARED void gba_idle_cart(GbaBus *g, unsigned cycles)
{
    /* The same count never hides the cycle of a shift by a register,
       which leaves the burst whole. */
    if (GBA_RARE(g->prefetch_mgba) && gba_running(g) == GBA_SHIFT) {
        gba_advance(g, cycles);
        return;
    }
    gba_spend(g, cycles);
    /* With Game Pak prefetch off, an idle cycle breaks the ROM burst.
       Loads already broke it on the data transfer. */
    if (!(g->waitcnt & 0x4000)) g->sequential = 0;
}

GBA_INLINE void gba_idle(GbaBus *g, uint32_t pc, unsigned cycles)
{
    if (gba_in_cart(pc)) gba_idle_cart(g, cycles);
    else gba_spend(g, cycles);
}
#endif
