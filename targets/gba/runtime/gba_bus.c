/* Memories, bus timing, timers, DMA, LCD timing and interrupts of the GBA. */
#include "gba_core.h"

/* An image sent through the link cable is linked for the external RAM. */
static int multiboot(const uint8_t *rom, size_t size)
{
    size_t external = 0, cartridge = 0;
    if (size < 0xc4 || size > 0x40000 || rom[0xc3] != 0xea) return 0;
    for (size_t at = 0xc0; at + 4 <= size; at += 4) {
        uint32_t word = gba_load(rom + at, 4);
        external += word - 0x02000000 < size;
        cartridge += word - 0x08000000 < size;
    }
    return external > cartridge;
}

int gba_init(GbaBus *g, const uint8_t *bios, size_t bios_size,
             const uint8_t *rom, size_t rom_size)
{
    if (!g || (bios && bios_size != 0x4000) || !rom || !rom_size || rom_size > 0x2000000)
        return 0;
    memset(g, 0, sizeof *g);
    g->keys = 1023;
    g->dispcnt = 0x80;
    g->dispstat = 4;
    g->bios = bios;
    g->hle = !bios;
    g->rom = rom;
    const int received = multiboot(rom, rom_size);
    g->rom_size = received ? 0 : rom_size; /* no cartridge then */
    g->dma_level = 4;
    g->next = g->lcd_at = GBA_HBLANK;
    armv4t_reset(&g->cpu, ARMV4T_ARM7TDMI, 0);
    gba_waitcnt(g, 0);
    gba_save_detect(g);
    gba_audio_reset(g);
    if (received) {
        memcpy(g->ewram, rom, rom_size);
        g->ewram[0xc4] = 3; /* received in multiplayer mode, */
        g->ewram[0xc5] = 1; /* as the first client */
        gba_bios_boot(g, 0x020000c0);
    } else if (g->hle) {
        gba_bios_boot(g, 0x08000000);
    }
    return 1;
}

/* WAITCNT encodes wait states in addition to the transfer cycle. */
void gba_waitcnt(GbaBus *g, unsigned value)
{
    static const uint8_t first[] = {5, 4, 3, 9};
    g->waitcnt = value & 0x5fff;
    g->prefetch_on = 0;
    for (unsigned region = 0; region < 16; ++region) {
        unsigned half = region == 2 ? 3 : 1;
        unsigned word = region == 2 ? 6 : region == 5 || region == 6 ? 2 : 1;
        unsigned next = half;
        if (region >= 8 && region < 14) {
            unsigned ws = (region >> 1) - 4, field = value >> (2 + 3 * ws);
            next = field & 4 ? 2 : 1 + (2u << ws);
            half = first[field & 3];
            word = half + next;
        } else if (region >= 14) {
            half = word = next = first[value & 3];
        }
        g->cost[region][0][0] = (uint8_t)half;
        g->cost[region][0][1] = (uint8_t)next;
        g->cost[region][1][0] = (uint8_t)word;
        g->cost[region][1][1] = (uint8_t)(region >= 8 && region < 14 ? 2 * next : word);
    }
}

unsigned gba_line_cycle(const GbaBus *g)
{
    return g->now - g->lcd_at + (g->in_hblank ? GBA_LINE : GBA_HBLANK);
}

static unsigned vram_offset(uint32_t a)
{
    unsigned offset = a & 0x1ffff;
    return offset >= 0x18000 ? offset - 0x8000 : offset;
}

/* Memory without a side effect, or NULL. */
static const uint8_t *plain(const GbaBus *g, uint32_t a, unsigned size)
{
    switch (a >> 24) {
    case 0: return g->bios && a < 0x4000 ? g->bios + a : NULL;
    case 2: return g->ewram + (a & 0x3ffff);
    case 3: return g->iwram + (a & 0x7fff);
    case 5: return g->palette + (a & 1023);
    case 6: return g->vram + vram_offset(a);
    case 7: return g->oam + (a & 1023);
    case 8: case 9: case 10: case 11: case 12: case 13:
        a &= 0x1ffffff;
        return a + size <= g->rom_size ? g->rom + a : NULL;
    default: return NULL;
    }
}

/* What the pipeline left on the bus, without issuing a timed access. */
uint32_t gba_open_bus(GbaBus *g)
{
    unsigned size = g->fetch_size;
    uint32_t a = g->last_fetch + 2 * size;
    if (!size) return g->open_bus;
    const uint8_t *p = plain(g, a, size);
    if (!p) return g->open_bus;
    if (size == 4) return g->open_bus = gba_load(p, 4);
    uint32_t code = gba_load(p, 2) * 0x10001u;
    unsigned region = a >> 24;
    if (region == 3 || region == 7 || !region) {
        /* 32-bit memories keep the neighbouring halfword on the bus. */
        const uint8_t *other = plain(g, a & 2 || region == 3 ? a - 2 : a + 2, 2);
        if (region == 3 || (a & 2)) {
            const uint8_t *low = a & 2 ? other : p, *high = a & 2 ? p : other;
            code = gba_load(low, 2) | gba_load(high, 2) << 16;
        } else {
            code = gba_load(p, 2) | gba_load(other, 2) << 16;
        }
    }
    return g->open_bus = code;
}

/* Interrupts ------------------------------------------------------------- */

void gba_irq_update(GbaBus *g, uint32_t date)
{
    unsigned high = g->ime && (g->ie & g->pending);
    if (high && !g->irq_high) g->irq_at = date;
    g->irq_high = high;
    g->attention = (g->attention & ~(unsigned)GBA_IRQ) | (high ? GBA_IRQ : 0);
}

void gba_halt(GbaBus *g, unsigned stop)
{
    g->halted = stop ? 2 : 1;
    g->attention |= GBA_HALT;
}

/* Timers ------------------------------------------------------------------ */

static const uint8_t timer_shift[] = {0, 6, 8, 10};

static int timer_counts(const GbaTimer *t) { return (t->control & 0x84) == 0x80; }

static uint32_t timer_end(const GbaTimer *t)
{
    return t->start + ((65536u - t->counter) << timer_shift[t->control & 3]);
}

/* Bring a running timer up to date; its overflow is an event, not seen here. */
static unsigned timer_value(GbaBus *g, unsigned i)
{
    GbaTimer *t = &g->timer[i];
    if (timer_counts(t)) {
        unsigned shift = timer_shift[t->control & 3];
        uint32_t ticks = (g->now - t->start) >> shift;
        t->counter = (uint16_t)(t->counter + ticks);
        t->start += ticks << shift;
    }
    return t->counter;
}

static void dma_request(GbaBus *g, unsigned timing);

static void timer_overflow(GbaBus *g, unsigned i, uint32_t date)
{
    for (;; ++i) {
        GbaTimer *t = &g->timer[i];
        t->counter = t->reload;
        t->start = date;
        if (t->control & 64) g->pending |= 8u << i;
        if (i < 2) {
            unsigned fifo = (unsigned)gba_audio_overflow(g, i);
            for (unsigned f = 0; f < 2; ++f)
                if ((fifo & (1u << f)))
                    for (unsigned d = 1; d < 3; ++d)
                        if ((g->dma[d].control & 0xb000) == 0xb000 &&
                            (g->dma[d].write & ~3u) == 0x040000a0u + 4 * f)
                            g->dma_pending |= 1u << d;
        }
        if (i == 3 || (g->timer[i + 1].control & 0x84) != 0x84) return;
        if (++g->timer[i + 1].counter) return;
    }
}

/* DMA --------------------------------------------------------------------- */

static void dma_request(GbaBus *g, unsigned timing)
{
    for (unsigned i = 0; i < 4; ++i)
        if (((g->dma[i].control >> 12) & 11) == (8 | timing))
            g->dma_pending |= 1u << i;
}

static void dma_transfer(GbaBus *g, unsigned i)
{
    GbaDma *d = &g->dma[i];
    unsigned control = d->control;
    if (!(control & 0x8000)) return;
    unsigned timing = (control >> 12) & 3;
    unsigned fifo = timing == 3 && (i == 1 || i == 2);
    unsigned size = fifo || (control & 1024) ? 4 : 2;
    unsigned src = (control >> 7) & 3, dst = fifo ? 2 : (control >> 5) & 3;
    unsigned count = fifo ? 4 : d->count ? d->count : i == 3 ? 65536 : 16384;
    unsigned flags = 0;
    if (i == 3 && size == 2) {
        /* The length of a serial command tells the size of the EEPROM. */
        if (gba_eeprom_selected(g, d->write) && (count == 9 || count == 73)) g->eeprom_width = 6;
        if (gba_eeprom_selected(g, d->write) && (count == 17 || count == 81)) g->eeprom_width = 14;
    }
#ifdef GBA_TRACE
    void (*trace)(void *, uint32_t, unsigned, unsigned, uint32_t) = g->trace;
    g->trace = NULL;
#endif
    gba_advance(g, 2);
    for (unsigned j = 0; j < count; ++j) {
        uint32_t data;
        if (d->read >= 0x02000000) {
            gba_memory(g, d->read, size, flags, &data);
            g->dma_latch = size == 4 ? data : data * 0x10001u;
        } else {
            data = g->dma_latch >> (size == 2 ? 8 * (d->write & 2) : 0);
            gba_advance(g, 1);
        }
        gba_memory(g, d->write, size, flags | A4_WRITE, &data);
#ifdef GBA_TRACE
        if (trace && g->trace_dma) g->trace_dma(g->trace_context, d->read, d->write, size, data);
#endif
        if (src < 2) d->read += src ? -size : size;
        if (dst != 2) d->write += dst == 1 ? -size : size;
        flags = A4_SEQUENTIAL;
    }
#ifdef GBA_TRACE
    g->trace = trace;
#endif
    if (control & 0x4000) {
        g->pending |= 0x100u << i;
        gba_irq_update(g, g->now);
    }
    if (!(control & 512) || !timing) d->control &= ~0x8000u;
    if (dst == 3) d->write = d->destination;
}

/* A channel interrupts those of a higher number between two transfers. */
static void dma_run(GbaBus *g)
{
    unsigned ready;
    while ((ready = g->dma_pending & ((1u << g->dma_level) - 1))) {
        unsigned i = 0, level = g->dma_level;
        while (!(ready & (1u << i))) ++i;
        g->dma_level = i;
        g->dma_pending &= ~(1u << i);
        dma_transfer(g, i);
        /* Edges during this transfer cannot queue another copy of itself. */
        g->dma_pending &= ~(1u << i);
        g->dma_level = level;
    }
}

/* LCD timing and events --------------------------------------------------- */

static void compare_line(GbaBus *g)
{
    if (g->vcount != (g->dispstat >> 8)) {
        g->dispstat &= ~4u;
    } else {
        if ((g->dispstat & 0x24) == 0x20) g->pending |= 4;
        g->dispstat |= 4;
    }
}

static void lcd_event(GbaBus *g)
{
    if (!g->in_hblank) {
        g->in_hblank = 1;
        g->lcd_at += GBA_LINE - GBA_HBLANK;
        g->dispstat |= 2;
        if (g->dispstat & 0x10) g->pending |= 2;
        if (g->vcount < 160) {
            gba_draw_line(g);
            dma_request(g, 2);
        }
        /* Channel 3 copies one line of video input per blank, from the third. */
        if ((g->dma[3].control & 0xb000) == 0xb000) {
            if (g->vcount >= 2 && g->vcount < 162) g->dma_pending |= 8;
            else if (g->vcount == 162) g->dma[3].control &= ~0x8000u;
        }
        return;
    }
    g->in_hblank = 0;
    g->lcd_at += GBA_HBLANK;
    g->dispstat &= ~2u;
    if (++g->vcount == GBA_LINES) g->vcount = 0;
    if (g->vcount == 160) {
        g->dispstat |= 1;
        if (g->dispstat & 8) g->pending |= 1;
        ++g->frames;
        g->attention |= GBA_VBLANK;
        gba_audio_sync(g);
        dma_request(g, 1);
    }
    if (g->vcount == 227) g->dispstat &= ~1u;
    compare_line(g);
    gba_line_start(g);
}

static void sio_event(GbaBus *g)
{
    /* No other console answers: the lines stay high. */
    uint16_t *control = &g->io[0x128 / 2];
    g->sio_busy = 0;
    *control &= ~0x80u;
    if ((*control >> 12 & 3) == 2) {
        for (unsigned i = 1; i < 4; ++i) g->io[0x120 / 2 + i] = 0xffff;
        g->io[0x120 / 2] = g->io[0x12a / 2];
    } else if (*control & 0x1000) {
        g->io[0x120 / 2] = g->io[0x122 / 2] = 0xffff;
    } else {
        g->io[0x12a / 2] = 0xff;
    }
    if (*control & 0x4000) g->pending |= 0x80;
}

void gba_events(GbaBus *g)
{
    for (;;) {
        uint32_t date = g->lcd_at;
        unsigned source = 4;
        for (unsigned i = 0; i < 4; ++i)
            if (timer_counts(&g->timer[i])) {
                uint32_t end = timer_end(&g->timer[i]);
                if ((int32_t)(end - date) < 0) {
                    date = end;
                    source = i;
                }
            }
        if (g->sio_busy && (int32_t)(g->sio_at - date) < 0) {
            date = g->sio_at;
            source = 5;
        }
        g->next = date;
        if ((int32_t)(g->now - date) < 0) break;
        if (source < 4) timer_overflow(g, source, date);
        else if (source == 4) lcd_event(g);
        else sio_event(g);
        gba_irq_update(g, date);
    }
    dma_run(g);
}

void gba_lcd_advance(GbaBus *g, unsigned cycles) { gba_advance(g, cycles); }

/* Registers --------------------------------------------------------------- */

void gba_keys(GbaBus *g, unsigned pressed)
{
    g->keys = ~pressed & 1023;
    unsigned mask = g->keycnt & 1023;
    unsigned selected = pressed & mask;
    if ((g->keycnt & 0x4000) && mask &&
        ((g->keycnt & 0x8000) ? selected == mask : selected != 0))
        g->pending |= 0x1000;
    gba_irq_update(g, g->now);
}

/* A halfword register; -1 where nothing answers. */
static int32_t read_register(GbaBus *g, unsigned a)
{
    if (a >= 0x60 && a < 0xa0) return a >= 0x8c && a < 0x90 ? -1 : (int32_t)gba_audio_read(g, a);
    if (a >= 0xb0 && a < 0xe0) {
        unsigned i = 0, base = 0xb0;
        while (a >= base + 12) { base += 12; ++i; }
        return a - base == 10 ? g->dma[i].control : a - base == 8 ? 0 : -1;
    }
    if (a >= 0x100 && a < 0x110) {
        unsigned i = (a - 0x100) / 4;
        return a & 2 ? g->timer[i].control : (int32_t)timer_value(g, i);
    }
    switch (a) {
    case 0x00: return g->dispcnt;
    case 0x02: return g->green_swap;
    case 0x04: return g->dispstat;
    case 0x06: return g->vcount;
    case 0x08: case 0x0a: return g->io[a / 2] & 0xdfff;
    case 0x0c: case 0x0e: return g->io[a / 2];
    case 0x48: case 0x4a: return g->io[a / 2] & 0x3f3f;
    case 0x50: return g->io[a / 2] & 0x3fff;
    case 0x52: return g->io[a / 2] & 0x1f1f;
    case 0x120: case 0x122: case 0x124: case 0x126: case 0x128: case 0x12a:
    case 0x134: case 0x140: case 0x150: case 0x152: case 0x154: case 0x156: case 0x158:
        return g->io[a / 2];
    case 0x130: return g->keys;
    case 0x132: return g->keycnt;
    case 0x200: return g->ie;
    case 0x202: return g->pending;
    case 0x204: return g->waitcnt;
    case 0x208: return g->ime;
    case 0x300: return g->io[0x21e / 2]; /* POSTFLG, kept in a free slot */
    case 0x136: case 0x142: case 0x15a: case 0x206: case 0x20a: case 0x302: return 0;
    default: return -1;
    }
}

static void write_register(GbaBus *g, unsigned a, unsigned data, unsigned lanes)
{
#define MERGE(old) (((old) & ~lanes) | (data & lanes))
    if (a >= 0x60 && a < 0xa8) {
        if (a >= 0x8c && a < 0x90) return;
        gba_audio_sync(g);
        g->io[a / 2] = (uint16_t)MERGE(g->io[a / 2]);
        gba_audio_write(g, a, lanes);
        return;
    }
    if (a >= 0xb0 && a < 0xe0) {
        unsigned i = 0, base = 0xb0;
        while (a >= base + 12) { base += 12; ++i; }
        GbaDma *d = &g->dma[i];
        uint32_t *address = a - base < 4 ? &d->source : &d->destination;
        switch (a - base) {
        case 0: case 4:
            *address = (*address & 0xffff0000u) | MERGE(*address & 0xffff);
            return;
        case 2: case 6:
            *address = (*address & 0xffffu) | MERGE(*address >> 16) << 16;
            *address &= a - base == 2 ? (i ? 0xfffffffu : 0x7ffffffu)
                                      : (i == 3 ? 0xfffffffu : 0x7ffffffu);
            return;
        case 8: d->count = MERGE(d->count) & (i == 3 ? 65535 : 16383); return;
        }
        unsigned old = d->control;
        d->control = MERGE(old) & (i == 3 ? 0xffe0 : 0xf7e0);
        if (!(old & 0x8000) && (d->control & 0x8000)) {
            unsigned word = d->control & 1024 ? 3 : 1;
            d->read = d->source & ~word;
            d->write = d->destination & ~word;
            if (!(d->control & 0x3000)) {
                g->dma_pending |= 1u << i;
                g->next = g->now;
            }
        } else if (!(d->control & 0x8000)) {
            g->dma_pending &= ~(1u << i);
        }
        return;
    }
    if (a >= 0x100 && a < 0x110) {
        unsigned i = (a - 0x100) / 4;
        GbaTimer *t = &g->timer[i];
        if (!(a & 2)) {
            t->reload = (uint16_t)MERGE(t->reload);
            return;
        }
        timer_value(g, i);
        unsigned old = t->control;
        t->control = MERGE(old) & (i ? 0xc7 : 0xc3);
        if (!(old & 128) && (t->control & 128)) t->counter = t->reload;
        if (!(old & 128) || ((old ^ t->control) & 7)) t->start = g->now;
        g->next = g->now; /* look for the next event again */
        return;
    }
    switch (a) {
    case 0x00: g->dispcnt = MERGE(g->dispcnt) & 0xfff7; return;
    case 0x02: g->green_swap = MERGE(g->green_swap) & 1; return;
    case 0x04:
        g->dispstat = (g->dispstat & 7) | (MERGE(g->dispstat) & 0xff38);
        compare_line(g);
        break;
    case 0x28: case 0x2a: case 0x2c: case 0x2e:
    case 0x38: case 0x3a: case 0x3c: case 0x3e: {
        g->io[a / 2] = (uint16_t)MERGE(g->io[a / 2]);
        unsigned word = (a & ~3u) / 2;
        uint32_t v = g->io[word] | (uint32_t)(g->io[word + 1] & 0xfff) << 16;
        g->affine[a >= 0x38][(a >> 2) & 1] = (int32_t)(v ^ 0x8000000u) - 0x8000000;
        return;
    }
    case 0x128: {
        unsigned old = g->io[a / 2], fresh = MERGE(old);
        g->io[a / 2] = (uint16_t)fresh;
        if (!(old & 0x80) && (fresh & 0x80) && (((fresh >> 12) & 3) == 2 || (fresh & 1))) {
            g->sio_busy = 1;
            g->sio_at = g->now + ((fresh & 0x2000) ? 8192 : fresh & 0x1000 ? 2048 : 512);
            g->next = g->now;
        }
        return;
    }
    case 0x130: return;
    case 0x132:
        g->keycnt = MERGE(g->keycnt) & 0xc3ff;
        gba_keys(g, ~(unsigned)g->keys & 1023);
        return;
    case 0x200: g->ie = MERGE(g->ie) & 0x3fff; break;
    /* IF acknowledges only the ones written in the selected lanes. */
    case 0x202: g->pending &= ~(data & lanes); break;
    case 0x204: gba_waitcnt(g, MERGE(g->waitcnt)); return;
    case 0x208: g->ime = MERGE(g->ime) & 1; break;
    case 0x300:
        if (lanes & 0xff) g->io[0x21e / 2] |= data & 1;
        if (lanes & 0xff00) gba_halt(g, data & 0x8000);
        return;
    default:
        if (a < 0x200) g->io[a / 2] = (uint16_t)MERGE(g->io[a / 2]);
        return;
    }
    gba_irq_update(g, g->now);
#undef MERGE
}

uint32_t gba_io_read(GbaBus *g, uint32_t a, unsigned size)
{
    unsigned offset = a & 0xffffff;
    if (size == 4) return gba_io_read(g, a, 2) | gba_io_read(g, a + 2, 2) << 16;
    int32_t v = offset < 0x304 ? read_register(g, offset & ~1u) : -1;
    if (v < 0) v = (int32_t)((gba_open_bus(g) >> (8 * (a & 2))) & 0xffff);
    return size == 2 ? (uint32_t)v : ((uint32_t)v >> (8 * (a & 1))) & 255;
}

void gba_io_write(GbaBus *g, uint32_t a, unsigned size, uint32_t value)
{
    unsigned offset = a & 0xffffff;
    if (offset >= 0x304) return;
    if (size == 1) {
        write_register(g, offset & ~1u, (value & 255) * 0x101, offset & 1 ? 0xff00 : 0xff);
        return;
    }
    write_register(g, offset, value & 0xffff, 0xffff);
    if (size == 4) write_register(g, offset + 2, value >> 16, 0xffff);
}

/* Bus --------------------------------------------------------------------- */

static uint32_t lane(uint32_t bus, uint32_t a, unsigned size)
{
    return (bus >> (8 * (a & 3))) & (size == 1 ? 255u : size == 2 ? 65535u : UINT32_MAX);
}

/* Nothing aborts on this bus: reads nobody answers return what is left on it. */
int gba_access(void *context, uint32_t address, unsigned size, unsigned flags, uint32_t *value)
{
    GbaBus *g = context;
    if (size != 1 && size != 2 && size != 4) return 0;
    uint32_t a = address & ~(size - 1u);
    unsigned write = flags & A4_WRITE, region = a >> 24;
    if (flags & A4_FETCH) {
        g->last_fetch = a;
        g->fetch_size = size;
    }
    g->sequential = 0;
    uint8_t *ram;
    switch (region) {
    case 2: ram = g->ewram + (a & 0x3ffff); break;
    case 3: ram = g->iwram + (a & 0x7fff); break;
    case 4:
        if (write) gba_io_write(g, a, size, *value);
        else *value = gba_io_read(g, a, size);
        gba_advance(g, 1);
        return 1;
    case 5: case 6: case 7: {
        unsigned offset = region == 6 ? vram_offset(a) : a & 1023;
        uint8_t *base = region == 5 ? g->palette : region == 6 ? g->vram : g->oam;
        if (write && size == 1) {
            /* 16-bit memories double a byte, except the sprites which drop it. */
            unsigned mode = g->dispcnt & 7;
            unsigned obj = mode >= 3 && mode <= 5 ? 0x14000 : 0x10000;
            if (region != 7 && offset < obj)
                base[offset & ~1u] = base[offset | 1u] = (uint8_t)*value;
            gba_advance(g, 1);
            return 1;
        }
        ram = base + offset;
        break;
    }
    case 8: case 9: case 10: case 11: case 12: case 13: {
        uint32_t offset = a & 0x1ffffff;
        g->prefetch_on = 0;
        gba_advance(g, g->cost[region][size >> 2]
                              [(flags & A4_SEQUENTIAL) && (a & 0x1ffff)]);
        if (gba_eeprom_selected(g, a)) {
            if (write) gba_eeprom_write(g, *value & 1);
            else *value = gba_eeprom_read(g);
        } else if (!write) {
            /* An empty cartridge bus holds the address just latched. */
            *value = offset + size <= g->rom_size ? gba_load(g->rom + offset, size)
                   : lane(((offset & ~3u) >> 1 & 0xffff) | (((offset | 2u) >> 1) & 0xffff) << 16,
                          a, size);
        }
        return 1;
    }
    case 14: case 15:
        g->prefetch_on = 0;
        gba_advance(g, g->cost[region][0][0]);
        if (write) gba_save_write(g, address, (uint8_t)(*value >> (8 * (address & (size - 1)))));
        else *value = gba_save_read(g, address) * (size == 1 ? 1 : size == 2 ? 0x101 : 0x1010101u);
        return 1;
    default:
        if (!write) {
            uint32_t bus = a >= 0x4000 ? gba_open_bus(g)
                         : g->bios && (g->last_fetch < 0x4000 || (flags & A4_FETCH))
                           ? gba_load(g->bios + (a & ~3u), 4) : g->bios_latch;
            *value = lane(bus, a, size);
            if ((flags & A4_FETCH) && a < 0x4000) g->bios_latch = gba_open_bus(g);
        }
        gba_advance(g, 1);
        return 1;
    }
    gba_advance(g, g->cost[region][size >> 2][0]);
    if (write) gba_store(ram, size, *value);
    else *value = gba_load(ram, size);
    return 1;
}

/* CPU --------------------------------------------------------------------- */

static uint32_t opcode(GbaBus *g, uint32_t pc, unsigned size)
{
    const uint8_t *p = plain(g, pc, size);
    if (p) {
        uint32_t word = gba_load(p, size);
        if (pc < 0x4000) g->bios_latch = gba_open_bus(g);
        return word;
    }
    if (gba_in_cart(pc)) {
        uint32_t half = (pc >> 1) & 0xffff;
        return size == 2 ? half : half | ((half + 1) & 0xffff) << 16;
    }
    return lane(g->open_bus, pc, size);
}

/* The rest of an instruction whose fetch time has passed. */
Armv4tExit gba_fetched(GbaBus *g, uint32_t pc, unsigned size)
{
    Armv4tState *cpu = &g->cpu;
    Armv4tBus bus = gba_full_bus(cpu);
    Armv4tExit result;
    unsigned internal;
    uint32_t word = opcode(g, pc, size);
    if (size == 2) {
        Armv4tThumb t = armv4t_thumb((uint16_t)word);
        internal = gba_thumb_internal(cpu, t);
        result = armv4t_run_thumb(cpu, &bus, t);
    } else {
        Armv4tArm t = armv4t_arm(word);
        internal = gba_arm_internal(cpu, t);
        result = armv4t_run_arm(cpu, &bus, t);
    }
    if (internal && result != A4_TRAP) gba_idle(g, pc, internal);
    if (result != A4_NEXT) gba_refill(g);
    ++g->steps;
    return result;
}

Armv4tExit gba_step(GbaBus *g)
{
    if (g->halted) {
        /* A stopped console only hears the keypad, the link and the cartridge. */
        if (!(g->ie & g->pending & (g->halted == 2 ? 0x3080 : 0x3fff))) {
            uint32_t left = g->next - g->now;
            gba_advance(g, left ? left : 1);
            return A4_NEXT;
        }
        g->halted = 0;
        g->attention &= ~(unsigned)GBA_HALT;
    }
    Armv4tState *cpu = &g->cpu;
    uint32_t pc = cpu->r[15];
    unsigned size = cpu->cpsr & A4_T ? 2 : 4;
    if (armv4t_interrupt(cpu, g->irq_high && g->now - g->irq_at >= 2, 0)) {
        gba_advance(g, gba_fetch_cycles(g, pc + 2 * size, size,
                                        g->sequential && pc == g->next_fetch));
        gba_refill(g);
        return A4_TRAP;
    }
    if (GBA_RARE(g->hle && pc < 0x4000)) return gba_bios_step(g);
    gba_fetch(g, pc, size);
    return gba_fetched(g, pc, size);
}
