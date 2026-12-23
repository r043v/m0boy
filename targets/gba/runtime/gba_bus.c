#include "gba_bus.h"

int gba_init(GbaBus *g, const uint8_t *bios, size_t bios_size,
             const uint8_t *rom, size_t rom_size)
{
    if (!g || !bios || bios_size != 0x4000 || !rom || !rom_size || rom_size > 0x2000000)
        return 0;
    memset(g, 0, sizeof *g);
    g->keys = 1023;
    g->dispcnt = 0x80;
    g->dispstat = 4;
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

static unsigned transfer_cycles(const GbaBus *g, uint32_t a, unsigned size, unsigned seq)
{
    switch (a >> 24) {
    case 2: return size == 4 ? 6 : 3;
    case 5: case 6: return size == 4 ? 2 : 1;
    case 8: case 9: case 10: case 11: case 12: case 13:
        return cart_cycles((a >> 25) - 4, g->waitcnt, seq && (a & 0x1ffff), size);
    default: return 1;
    }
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

static void compare_line(GbaBus *g)
{
    if (g->vcount != (g->dispstat >> 8)) {
        g->dispstat &= ~4u;
    } else {
        if ((g->dispstat & 0x24) == 0x20) g->pending |= 4;
        g->dispstat |= 4;
    }
}

static int irq_line(const GbaBus *g)
{
    return g->ime && (g->ie & g->pending);
}

static void timers(GbaBus *g, unsigned cycles)
{
    static const unsigned divisor[] = {1, 64, 256, 1024};
    unsigned wraps = 0;
    for (unsigned i = 0; i < 4; ++i) {
        GbaTimer *t = &g->timer[i];
        if (!(t->control & 128)) {
            wraps = 0;
            continue;
        }
        unsigned ticks = wraps;
        if (!(t->control & 4)) {
            unsigned scale = divisor[t->control & 3];
            t->phase += cycles;
            ticks = t->phase / scale;
            t->phase %= scale;
        }
        unsigned total = t->counter + ticks;
        wraps = 0;
        if (total >= 65536) {
            unsigned period = 65536 - t->reload;
            wraps = 1 + (total - 65536) / period;
            total = t->reload + (total - 65536) % period;
            if (t->control & 64) g->pending |= 8u << i;
        }
        t->counter = total;
    }
}

static void dma_trigger(GbaBus *g, unsigned timing)
{
    for (unsigned i = 0; i < 4; ++i)
        if (((g->dma[i].control >> 12) & 11) == (8 | timing))
            g->dma_pending |= 1u << i;
    if (g->dma_active) return;
    g->dma_active = 1;
    unsigned served = 0;
    while (g->dma_pending) {
        unsigned i = 0;
        while (!(g->dma_pending & (1u << i))) ++i;
        served |= 1u << i;
        g->dma_pending &= ~served;
        GbaDma *d = &g->dma[i];
        unsigned ctrl = d->control;
        if (!(ctrl & 0x8000)) continue;
        unsigned size = ctrl & 1024 ? 4 : 2;
        unsigned src = (ctrl >> 7) & 3, dst = (ctrl >> 5) & 3;
        unsigned count = d->count ? d->count : i == 3 ? 65536 : 16384;
        unsigned flags = 0;
        for (unsigned j = 0; j < count; ++j) {
            uint32_t data = 0;
            gba_access(g, d->read, size, flags, &data);
            gba_access(g, d->write, size, flags | A4_WRITE, &data);
            if (src < 2) d->read += src ? -size : size;
            if (dst != 2) d->write += dst == 1 ? -size : size;
            flags = A4_SEQUENTIAL;
        }
        if (ctrl & 0x4000) g->pending |= 0x100u << i;
        if (!(ctrl & 512) || !(ctrl & 0x3000)) d->control &= ~0x8000u;
        if (dst == 3) d->write = d->destination;
        /* Edges during this transfer cannot queue another copy of itself. */
        g->dma_pending &= ~served;
    }
    g->dma_active = 0;
}

void gba_keys(GbaBus *g, unsigned pressed)
{
    g->keys = ~pressed & 1023;
    unsigned mask = g->keycnt & 1023;
    unsigned selected = pressed & mask;
    if ((g->keycnt & 0x4000) && mask &&
        ((g->keycnt & 0x8000) ? selected == mask : selected != 0))
        g->pending |= 0x1000;
}

static void bitmap_line(GbaBus *g)
{
    unsigned y = g->vcount, mode = g->dispcnt & 7;
    uint16_t *line = g->pixels[y];
    unsigned page = (g->dispcnt & 16) ? 0xa000 : 0;
    for (unsigned x = 0; x < 240; ++x) {
        unsigned color = read_le(g->palette, 2);
        if (g->dispcnt & 128) color = 0x7fff;
        else if (g->dispcnt & 1024) {
            if (mode == 3) color = read_le(g->vram + 2 * (240 * y + x), 2);
            if (mode == 4) color = read_le(g->palette + 2 * g->vram[page + 240 * y + x], 2);
            if (mode == 5 && x < 160 && y < 128)
                color = read_le(g->vram + page + 2 * (160 * y + x), 2);
        }
        line[x] = color & 0x7fff;
    }
}

void gba_lcd_advance(GbaBus *g, unsigned cycles)
{
    while (cycles) {
        unsigned end = g->line_cycle < 1006 ? 1006 : 1232;
        unsigned remaining = end - g->line_cycle;
        /* Count only time before the next LCD edge. The discarded fetch
           in gba_step accounts for the last synchronization cycle. */
        unsigned span = cycles < remaining ? cycles : remaining;
        timers(g, span);
        if (!irq_line(g)) g->irq_age = 0;
        else if (g->irq_age < 2) g->irq_age = span >= 2 ? 2 : g->irq_age + 1;
        if (cycles < remaining) {
            g->line_cycle += cycles;
            return;
        }
        cycles -= remaining;
        if (end == 1006) {
            g->line_cycle = end;
            g->dispstat |= 2;
            if (g->dispstat & 0x10) g->pending |= 2;
            if (g->vcount < 160) {
                bitmap_line(g);
                dma_trigger(g, 2);
            }
        } else {
            g->line_cycle = 0;
            g->dispstat &= ~2u;
            if (++g->vcount == 228) g->vcount = 0;
            if (g->vcount == 160) {
                g->dispstat |= 1;
                if (g->dispstat & 8) g->pending |= 1;
            }
            if (g->vcount == 227) g->dispstat &= ~1u;
            compare_line(g);
            if (g->vcount == 160) dma_trigger(g, 1);
        }
    }
}

static void charge_bus(GbaBus *g, unsigned cycles)
{
    g->bus_cycles += cycles;
    gba_lcd_advance(g, cycles);
}

static int io_access(GbaBus *g, uint32_t a, unsigned size, unsigned write, uint32_t *value)
{
    unsigned shift = (a & 3) * 8;
    uint32_t mask = size == 1 ? 255 : size == 2 ? 65535 : UINT32_MAX;
    uint32_t data = write ? (*value & mask) << shift : 0;
    uint32_t keep = ~(mask << shift);
    uint32_t reg;
    unsigned base = a & ~3u;
    if (base >= 0x04000100 && base < 0x04000110) {
        unsigned i = (base - 0x04000100) / 4;
        GbaTimer *t = &g->timer[i];
        reg = t->counter | ((uint32_t)t->control << 16);
        if (write) {
            t->reload = (t->reload & keep) | data;
            unsigned old = t->control;
            t->control = (((reg & keep) | data) >> 16) & (i ? 0xc7 : 0xc3);
            if (!(old & 128) && (t->control & 128)) {
                t->counter = t->reload;
                t->phase = 0;
            }
        }
    } else if (base >= 0x040000b0 && base < 0x040000e0) {
        unsigned i = (base - 0x040000b0) / 12;
        unsigned offset = (base - 0x040000b0) % 12;
        GbaDma *d = &g->dma[i];
        reg = offset == 8 ? (uint32_t)d->control << 16 : 0;
        if (write && offset == 0)
            d->source = ((d->source & keep) | data) & (i ? 0xfffffff : 0x7ffffff);
        if (write && offset == 4)
            d->destination = ((d->destination & keep) | data) & (i == 3 ? 0xfffffff : 0x7ffffff);
        if (write && offset == 8) {
            d->count = ((d->count & keep) | data) & (i == 3 ? 65535 : 16383);
            d->control = (((reg & keep) | data) >> 16) & (i == 3 ? 0xffe0 : 0xf7e0);
            if (!(reg >> 31) && (d->control & 0x8000)) {
                d->read = d->source;
                d->write = d->destination;
                if (!(d->control & 0x3000)) dma_trigger(g, 0);
            }
        }
    } else switch (base) {
    case 0x04000130:
        reg = g->keys | ((uint32_t)g->keycnt << 16);
        if (write) {
            g->keycnt = (((reg & keep) | data) >> 16) & 0xc3ff;
            gba_keys(g, ~g->keys);
        }
        break;
    case 0x04000300:
        reg = 0;
        if (write && !(keep & 0xff00) && !(data & 0x8000)) g->halted = 1;
        break;
    case 0x04000000:
        reg = g->dispcnt | ((uint32_t)g->green_swap << 16);
        if (write) {
            reg = (reg & keep) | data;
            g->dispcnt = reg & 0xfff7;
            g->green_swap = (reg >> 16) & 1;
        }
        break;
    case 0x04000004:
        reg = g->dispstat | ((uint32_t)g->vcount << 16);
        if (write) {
            g->dispstat = (reg & 7) | (((reg & keep) | data) & 0xff38);
            compare_line(g);
        }
        break;
    case 0x04000200:
        reg = g->ie | ((uint32_t)g->pending << 16);
        if (write) {
            g->ie = ((reg & keep) | data) & 0x3fff;
            /* IF acknowledges only the ones written in the selected lanes. */
            g->pending &= ~(data >> 16);
        }
        break;
    case 0x04000204:
        reg = g->waitcnt;
        if (write) g->waitcnt = ((reg & keep) | data) & 0x5fff;
        break;
    case 0x04000208:
        reg = g->ime;
        if (write) g->ime = ((reg & keep) | data) & 1;
        break;
    default: return 0;
    }
    if (!write) *value = (reg >> shift) & mask;
    charge_bus(g, 1);
    return 1;
}

static int access_timed(void *context, uint32_t address, unsigned size, unsigned flags,
                        uint32_t *value, unsigned lookahead)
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
    switch (a >> 24) {
    case 0:
        if (a >= 0x4000) goto unused;
        if (!fetch && g->last_fetch >= 0x4000) goto unused;
        src = g->bios + a;
        break;
    case 2:
        src = dst = g->ewram + (a & 0x3ffff);
        break;
    case 3:
        src = dst = g->iwram + (a & 0x7fff);
        break;
    case 4: return io_access(g, a, size, write, value);
    case 5: case 6: case 7: {
        unsigned region = a >> 24;
        unsigned offset = region == 6 ? vram_offset(a) : a & 1023;
        uint8_t *base = region == 5 ? g->palette : region == 6 ? g->vram : g->oam;
        if (write && size == 1) {
            unsigned mode = g->dispcnt & 7;
            unsigned obj = mode >= 3 && mode <= 5 ? 0x14000 : 0x10000;
            if (region != 7 && offset < obj)
                base[offset & ~1u] = base[offset | 1u] = (uint8_t)*value;
            charge_bus(g, 1);
            return 1;
        }
        src = dst = base + offset;
        break;
    }
    case 8: case 9: case 10: case 11: case 12: case 13: {
        uint32_t offset = a & 0x1ffffff;
        if (offset + size > g->rom_size) return 0;
        src = g->rom + offset;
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
        charge_bus(g, 1);
        return 1;
    }
    charge_bus(g, transfer_cycles(g, a + lookahead, size, seq));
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

int gba_access(void *context, uint32_t address, unsigned size, unsigned flags, uint32_t *value)
{
    return access_timed(context, address, size, flags, value, 0);
}

/* ARM7TDMI stops after each byte if the remaining bits are all sign extension
   or zero. Unsigned long products only stop on zero. */
static unsigned multiply_cycles(uint32_t x, int sign)
{
    for (unsigned m = 1; m < 4; ++m) {
        uint32_t mask = UINT32_MAX << (8 * m);
        if (!(x & mask) || (sign && (x & mask) == mask)) return m;
    }
    return 4;
}

static unsigned arm_internal(const Armv4tState *cpu, Armv4tArm t)
{
    if (!armv4t_pass(t.cond, cpu->cpsr)) return 0;
    if (t.op <= A4_MVN) return t.rs != A4_NONE;
    switch (t.op) {
    case A4_MUL: case A4_MLA: case A4_UMULL: case A4_UMLAL: case A4_SMULL: case A4_SMLAL:
        return multiply_cycles(cpu->r[t.rs], t.op != A4_UMULL && t.op != A4_UMLAL)
             + (t.op >= A4_UMULL) + (t.op == A4_MLA || t.op == A4_UMLAL || t.op == A4_SMLAL);
    case A4_LDR: case A4_LDRB: case A4_LDRH: case A4_LDRSB: case A4_LDRSH:
    case A4_LDM: case A4_SWP: case A4_SWPB: return 1;
    default: return 0;
    }
}

static unsigned thumb_internal(const Armv4tState *cpu, Armv4tThumb t)
{
    switch (t.op) {
    case T4_MUL: return multiply_cycles(cpu->r[t.rd], 1);
    case T4_LSL_REG: case T4_LSR_REG: case T4_ASR_REG: case T4_ROR:
    case T4_LDR: case T4_LDRB: case T4_LDRH: case T4_LDRSB: case T4_LDRSH:
    case T4_LDM: case T4_POP: return 1;
    default: return 0;
    }
}

/* Time the two target fetches without reading MMIO or replacing the BIOS latch.
   Instruction bytes are still sampled at execution time. */
static void refill(GbaBus *g)
{
    uint32_t pc = g->cpu.r[15];
    unsigned size = g->cpu.cpsr & A4_T ? 2 : 4;
    charge_bus(g, transfer_cycles(g, pc, size, 0));
    charge_bus(g, transfer_cycles(g, pc + size, size, 1));
    g->next_fetch = pc;
    g->sequential = 1;
}

Armv4tExit gba_step(GbaBus *g)
{
    if (g->halted && !(g->ie & g->pending)) {
        ++g->internal_cycles;
        gba_lcd_advance(g, 1);
        return A4_NEXT;
    }
    g->halted = 0;
    Armv4tState *cpu = &g->cpu;
    uint32_t pc = cpu->r[15], word = 0;
    unsigned size = cpu->cpsr & A4_T ? 2 : 4;
    if (armv4t_interrupt(cpu, irq_line(g) && g->irq_age == 2, 0)) {
        charge_bus(g, transfer_cycles(g, pc + 2 * size, size, g->sequential && pc == g->next_fetch));
        refill(g);
        return A4_TRAP;
    }
    Armv4tBus bus = {g, gba_access, NULL, NULL, 0};
    Armv4tExit result;
    unsigned internal = 0;
    if (!access_timed(g, pc, size, A4_FETCH, &word, 2 * size)) {
        result = armv4t_trap(cpu, A4_PREFETCH_ABORT, pc);
    } else if (size == 2) {
        Armv4tThumb t = armv4t_thumb((uint16_t)word);
        internal = thumb_internal(cpu, t);
        result = armv4t_run_thumb(cpu, &bus, t);
    } else {
        Armv4tArm t = armv4t_arm(word);
        internal = arm_internal(cpu, t);
        result = armv4t_run_arm(cpu, &bus, t);
    }
    if (internal && result != A4_TRAP) {
        g->internal_cycles += internal;
        gba_lcd_advance(g, internal);
        /* With Game Pak prefetch off, an idle cycle breaks the ROM burst.
           Loads already broke it on the data transfer. */
        if (!(g->waitcnt & 0x4000) && pc >= 0x08000000 && pc < 0x0e000000)
            g->sequential = 0;
    }
    if (result != A4_NEXT) refill(g);
    return result;
}
