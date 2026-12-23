#include "gba_bus.h"

int gba_init(GbaBus *g, const uint8_t *bios, size_t bios_size,
             const uint8_t *rom, size_t rom_size)
{
    if (!g || !bios || bios_size != 0x4000 || !rom || !rom_size || rom_size > 0x2000000)
        return 0;
    memset(g, 0, sizeof *g);
    g->bios = bios;
    g->rom = rom;
    g->rom_size = rom_size;
    armv4t_reset(&g->cpu, ARMV4T_ARM7TDMI, 0);
    return 1;
}

/* WAITCNT encodes wait states in addition to the transfer cycle. */
static unsigned cart_cycles(unsigned ws, unsigned wait, unsigned seq, unsigned size)
{
    static const unsigned first[] = {5, 4, 3, 9};
    unsigned field = wait >> (2 + 3 * ws);
    unsigned next = field & 4 ? 2 : 1 + (2u << ws);
    return (seq ? next : first[field & 3]) + (size == 4 ? next : 0);
}

int gba_access(void *context, uint32_t address, unsigned size, unsigned flags, uint32_t *value)
{
    GbaBus *g = context;
    if (size != 1 && size != 2 && size != 4) return 0;
    uint32_t a = address & ~(size - 1u);
    unsigned fetch = flags & A4_FETCH, write = flags & A4_WRITE;
    unsigned seq = (flags & A4_SEQUENTIAL) ||
                   (fetch && g->sequential && a == g->next_fetch);
    g->sequential = 0;
    const uint8_t *src;
    uint8_t *dst = NULL;
    unsigned cycles = 1;
    switch (a >> 24) {
    case 0:
        /* Protected reads need the BIOS prefetch latch, not BIOS contents. */
        if (a >= 0x4000 || (!fetch && g->last_fetch >= 0x4000)) return 0;
        src = g->bios + a;
        break;
    case 2:
        src = dst = g->ewram + (a & 0x3ffff);
        cycles = size == 4 ? 6 : 3;
        break;
    case 3:
        src = dst = g->iwram + (a & 0x7fff);
        break;
    case 4: {
        if (a != 0x04000204 && a != 0x04000205) return 0;
        unsigned shift = (a & 1) * 8;
        unsigned mask = size == 1 ? 255 : 65535;
        if (write)
            g->waitcnt = ((g->waitcnt & ~(mask << shift)) |
                          ((*value & mask) << shift)) & 0x5fff;
        else
            *value = (g->waitcnt >> shift) & mask;
        g->bus_cycles++;
        return 1;
    }
    case 8: case 9: case 10: case 11: case 12: case 13: {
        uint32_t offset = a & 0x1ffffff;
        if (offset + size > g->rom_size) return 0;
        src = g->rom + offset;
        cycles = cart_cycles((a >> 25) - 4, g->waitcnt, seq && (a & 0x1ffff), size);
        break;
    }
    default:
        return 0;
    }
    g->bus_cycles += cycles;
    if (fetch) {
        g->last_fetch = a;
        g->next_fetch = a + size;
        g->sequential = 1;
    }
    if (!write) *value = 0;
    for (unsigned i = 0; i < size; ++i) {
        if (!write) *value |= (uint32_t)src[i] << (8 * i);
        else if (dst) dst[i] = (uint8_t)(*value >> (8 * i));
    }
    return 1;
}

Armv4tExit gba_step(GbaBus *g)
{
    Armv4tBus bus = {g, gba_access, NULL, NULL, 0};
    Armv4tExit result = armv4t_step(&g->cpu, &bus);
    if (result != A4_NEXT) g->sequential = 0;
    return result;
}
