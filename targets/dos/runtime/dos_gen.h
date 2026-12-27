#ifndef M0BOY_DOS_GEN_H
#define M0BOY_DOS_GEN_H

/* Helpers shared by the generated DOS C regions (src/dos_gen.c) and the
 * dispatcher in the generated host.  The guest is the flat 32-bit 386 of
 * dos_x86.h; only the decoded subset is translated, everything else goes
 * back to dos_x86_execute. */
#include "dos_services.h"
#include "dos_x86.h"

#ifdef DOS_GEN_NATIVE
#if defined(__GNUC__)
#define DOS_GEN_INLINE inline __attribute__((always_inline))
#else
#define DOS_GEN_INLINE inline
#endif
static DOS_GEN_INLINE uint8_t dos_gen_rd8(const DosX86Bus *bus, uint32_t linear) {
    if (bus->direct && linear < bus->direct_size)
        return bus->direct[linear];
    return bus->read ? bus->read(bus->context, linear) : 0;
}

static DOS_GEN_INLINE void dos_gen_wr8(const DosX86Bus *bus, uint32_t linear, uint8_t value) {
    if (bus->direct && linear < bus->direct_size)
        bus->direct[linear] = value;
    else if (bus->write)
        bus->write(bus->context, linear, value);
}

static DOS_GEN_INLINE uint32_t dos_gen_rd(const DosX86Bus *bus, uint32_t linear, unsigned width) {
    uint32_t value = 0;
    for (unsigned i = 0; i < width; ++i)
        value |= (uint32_t)dos_gen_rd8(bus, linear + i) << (8 * i);
    return value;
}

static DOS_GEN_INLINE void dos_gen_wr(const DosX86Bus *bus, uint32_t linear, unsigned width, uint32_t value) {
    for (unsigned i = 0; i < width; ++i)
        dos_gen_wr8(bus, linear + i, (uint8_t)(value >> (8 * i)));
}

static DOS_GEN_INLINE uint32_t dos_gen_seg_linear(const DosX86 *cpu, unsigned seg, uint32_t offset) {
    return cpu->seg[seg].base + offset;
}

/* Whether a byte string at a guest linear address still matches the bytes
 * the region was translated from. */
static DOS_GEN_INLINE int dos_gen_bytes_match(const DosX86Bus *bus, uint32_t linear,
                                      const uint8_t *bytes, unsigned count) {
    for (unsigned i = 0; i < count; ++i)
        if (dos_gen_rd8(bus, linear + i) != bytes[i]) return 0;
    return 1;
}


/* The interpreter's alu() semantics for 8/16/32-bit operands, updating the
 * arithmetic flags in *eflags exactly as dos_x86.c does. */
static DOS_GEN_INLINE uint32_t dos_gen_alu(uint32_t *eflags, unsigned op, unsigned width,
                                   uint32_t a, uint32_t b)
{
    const uint32_t mask = width == 4 ? 0xffffffffu : width == 2 ? 0xffffu : 0xffu;
    const uint32_t sign = (mask >> 1) + 1u;
    uint32_t carry = *eflags & 1u;
    uint32_t flags = *eflags & ~(1u | 4u | 16u | 64u | 128u | 2048u);
    uint32_t result;
    a &= mask;
    b &= mask;
    switch (op) {
    case 1: result = a | b; break;
    case 4: result = a & b; break;
    case 6: result = a ^ b; break;
    default: {
        const int subtract = op >= 5u || op == 3u;
        if (op != 2u && op != 3u) carry = 0;
        const uint64_t rhs = (uint64_t)b + carry;
        result = subtract ? (uint32_t)(a - rhs) : (uint32_t)(a + rhs);
        flags &= ~16u;
        if (subtract ? a < rhs : (uint64_t)a + rhs > mask) flags |= 1u;
        if ((a ^ b ^ result) & 16u) flags |= 16u;
        const uint32_t overflow = (a ^ result) & (subtract ? (a ^ b) : ~(a ^ b));
        if (overflow & sign) flags |= 2048u;
        break;
    }
    }
    result &= mask;
    if (!result) flags |= 64u;
    if (result & sign) flags |= 128u;
    unsigned parity = result & 255u;
    parity ^= parity >> 4;
    parity ^= parity >> 2;
    parity ^= parity >> 1;
    if (!(parity & 1u)) flags |= 4u;
    *eflags = flags;
    return result;
}

static DOS_GEN_INLINE int dos_gen_cond(uint32_t flags, unsigned code)
{
    const int signed_less = ((flags & 128u) != 0) != ((flags & 2048u) != 0);
    int taken;
    switch (code >> 1) {
    case 0: taken = (flags & 2048u) != 0; break;
    case 1: taken = (flags & 1u) != 0; break;
    case 2: taken = (flags & 64u) != 0; break;
    case 3: taken = (flags & (1u | 64u)) != 0; break;
    case 4: taken = (flags & 128u) != 0; break;
    case 5: taken = (flags & 4u) != 0; break;
    case 6: taken = signed_less; break;
    default: taken = signed_less || (flags & 64u) != 0; break;
    }
    return taken != ((code & 1u) != 0);
}

static DOS_GEN_INLINE int dos_gen_mem_ok(const DosX86 *cpu, unsigned seg, uint32_t offset, unsigned width)
{
    const DosX86Segment *s = &cpu->seg[seg];
    if ((cpu->cr0 & 1u) && !(s->selector & 0xfffcu)) return 0;
    if (width && (offset > s->limit || s->limit - offset < width - 1u)) return 0;
    return 1;
}

/* After an instruction's effect and new EIP: the interpreter's commit tail
 * (the clock sees the incremented tick count and the new EIP).  The DOS
 * services' clock and ports only read ticks and memory; registers stay in
 * the region's locals until it exits. */
static DOS_GEN_INLINE void dos_gen_after(DosX86 *cpu, const DosX86Bus *bus, uint32_t eip)
{
    const uint32_t ticks = ++cpu->ticks;
    /* dos_services_clock returns at once outside its chunk boundary; keeping
     * the same guard here is exact for the DOS runtime's clock. */
    if ((ticks & (DOS_AUDIO_CHUNK_STEPS - 1u)) == 0 && bus->clock) {
        cpu->eip = eip;
        bus->clock(bus, cpu);
    }
}
#endif
#endif
