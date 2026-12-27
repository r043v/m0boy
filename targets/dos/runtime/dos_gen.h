#ifndef M0BOY_DOS_GEN_H
#define M0BOY_DOS_GEN_H

/* Helpers shared by the generated DOS C regions (src/dos_gen.c) and the
 * dispatcher in the generated host.  The guest is the flat 32-bit 386 of
 * dos_x86.h; only the decoded subset is translated, everything else goes
 * back to dos_x86_execute. */
#include "dos_x86.h"

#ifdef DOS_GEN_NATIVE
static inline uint8_t dos_gen_rd8(const DosX86Bus *bus, uint32_t linear) {
    if (bus->direct && linear < bus->direct_size)
        return bus->direct[linear];
    return bus->read ? bus->read(bus->context, linear) : 0;
}

static inline void dos_gen_wr8(const DosX86Bus *bus, uint32_t linear, uint8_t value) {
    if (bus->direct && linear < bus->direct_size)
        bus->direct[linear] = value;
    else if (bus->write)
        bus->write(bus->context, linear, value);
}

static inline uint32_t dos_gen_rd(const DosX86Bus *bus, uint32_t linear, unsigned width) {
    uint32_t value = 0;
    for (unsigned i = 0; i < width; ++i)
        value |= (uint32_t)dos_gen_rd8(bus, linear + i) << (8 * i);
    return value;
}

static inline void dos_gen_wr(const DosX86Bus *bus, uint32_t linear, unsigned width, uint32_t value) {
    for (unsigned i = 0; i < width; ++i)
        dos_gen_wr8(bus, linear + i, (uint8_t)(value >> (8 * i)));
}

static inline uint32_t dos_gen_seg_linear(const DosX86 *cpu, unsigned seg, uint32_t offset) {
    return cpu->seg[seg].base + offset;
}

/* Whether a byte string at a guest linear address still matches the bytes
 * the region was translated from. */
static inline int dos_gen_bytes_match(const DosX86Bus *bus, uint32_t linear,
                                      const uint8_t *bytes, unsigned count) {
    for (unsigned i = 0; i < count; ++i)
        if (dos_gen_rd8(bus, linear + i) != bytes[i]) return 0;
    return 1;
}

/* The interpreter's per-instruction epilogue: ticks advance, then the bus
 * clock runs with the committed state. */
static inline void dos_gen_clock(DosX86 *cpu, const DosX86Bus *bus) {
    ++cpu->ticks;
    if (bus->clock) bus->clock(bus, cpu);
}
#endif
#endif
