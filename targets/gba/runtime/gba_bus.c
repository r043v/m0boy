#include "gba_bus.h"

int gba_init(GbaBus *g, const uint8_t *bios, size_t bios_size,
             const uint8_t *rom, size_t rom_size)
{
    if (!g || !bios || bios_size != 0x4000 || !rom || !rom_size || rom_size > 0x2000000)
        return 0;
    memset(g, 0, sizeof *g);
    g->dispcnt = 0x80;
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

static uint32_t read_le(const uint8_t *p, unsigned size)
{
    uint32_t v = 0;
    for (unsigned i = 0; i < size; ++i) v |= (uint32_t)p[i] << (8 * i);
    return v;
}

static unsigned vram_offset(uint32_t a)
{
    unsigned offset = a & 0x1ffff;
    return offset >= 0x18000 ? offset - 0x8000 : offset;
}

/* Sample the pipeline without issuing another timed access or touching I/O. */
static void sample_pipeline(GbaBus *g, uint32_t pc, unsigned size)
{
    uint32_t a = pc + 2 * size;
    const uint8_t *p;
    switch (a >> 24) {
    case 0:
        if (a >= 0x4000) return;
        p = g->bios + a;
        break;
    case 2: p = g->ewram + (a & 0x3ffff); break;
    case 3: p = g->iwram + (a & 0x7fff); break;
    case 5: p = g->palette + (a & 1023); break;
    case 6: p = g->vram + vram_offset(a); break;
    case 7: p = g->oam + (a & 1023); break;
    case 8: case 9: case 10: case 11: case 12: case 13:
        if ((a & 0x1ffffff) + size > g->rom_size) return;
        p = g->rom + (a & 0x1ffffff);
        break;
    default: return;
    }
    g->open_bus = read_le(p, size);
    if (size == 2) g->open_bus *= 0x10001u;
    if (a < 0x4000) g->bios_latch = g->open_bus;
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
        if (a >= 0x4000) goto unused;
        if (!fetch && g->last_fetch >= 0x4000) goto unused;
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
        unsigned shift = (a & 3) * 8;
        uint32_t mask = size == 1 ? 255 : size == 2 ? 65535 : UINT32_MAX;
        uint32_t reg;
        if ((a & ~3u) == 0x04000000)
            reg = g->dispcnt | ((uint32_t)g->green_swap << 16);
        else if ((a & ~3u) == 0x04000204)
            reg = g->waitcnt;
        else return 0;
        if (write) {
            reg = (reg & ~(mask << shift)) | ((*value & mask) << shift);
            if (a < 0x04000004) {
                g->dispcnt = reg & 0xfff7;
                g->green_swap = (reg >> 16) & 1;
            } else g->waitcnt = reg & 0x5fff;
        } else *value = (reg >> shift) & mask;
        g->bus_cycles++;
        return 1;
    }
    case 5: case 6: case 7: {
        unsigned region = a >> 24;
        unsigned offset = region == 6 ? vram_offset(a) : a & 1023;
        uint8_t *base = region == 5 ? g->palette : region == 6 ? g->vram : g->oam;
        if (write && size == 1) {
            unsigned mode = g->dispcnt & 7;
            unsigned obj = mode >= 3 && mode <= 5 ? 0x14000 : 0x10000;
            if (region != 7 && offset < obj)
                base[offset & ~1u] = base[offset | 1u] = (uint8_t)*value;
            g->bus_cycles++;
            return 1;
        }
        src = dst = base + offset;
        if (region != 7 && size == 4) cycles = 2;
        break;
    }
    case 8: case 9: case 10: case 11: case 12: case 13: {
        uint32_t offset = a & 0x1ffffff;
        if (offset + size > g->rom_size) return 0;
        src = g->rom + offset;
        cycles = cart_cycles((a >> 25) - 4, g->waitcnt, seq && (a & 0x1ffff), size);
        break;
    }
    default:
        if (a >= 0x0e000000 && a < 0x10000000) return 0;
    unused:
        if (fetch) g->last_fetch = a;
        if (!write) {
            uint32_t latch = a < 0x4000 ? g->bios_latch : g->open_bus;
            *value = (latch >> (8 * (a & 3))) &
                     (size == 1 ? 255u : size == 2 ? 65535u : UINT32_MAX);
        }
        g->bus_cycles++;
        return 1;
    }
    g->bus_cycles += cycles;
    if (fetch) {
        sample_pipeline(g, a, size);
        g->last_fetch = a;
        g->next_fetch = a + size;
        g->sequential = 1;
    }
    if (!write) *value = read_le(src, size);
    else if (dst)
        for (unsigned i = 0; i < size; ++i) dst[i] = (uint8_t)(*value >> (8 * i));
    return 1;
}

Armv4tExit gba_step(GbaBus *g)
{
    Armv4tBus bus = {g, gba_access, NULL, NULL, 0};
    Armv4tExit result = armv4t_step(&g->cpu, &bus);
    if (result != A4_NEXT) g->sequential = 0;
    return result;
}
