/* Memories, bus timing, timers, DMA, LCD timing and interrupts of the GBA. */
#include "gba_core.h"

unsigned gba_keys_read;
void (*gba_video_log)(uint32_t address, unsigned size, uint32_t value);

/* A line in the order of its effects. The flags change first; the channels,
   then the interrupts, hear of it a little later. */
enum { LCD_LINE, LCD_MATCH, LCD_VBLANK_IRQ, LCD_MATCH_IRQ, LCD_VIDEO,
       LCD_HBLANK, LCD_HBLANK_DMA, LCD_HBLANK_IRQ, LCD_STEPS };
static const uint16_t lcd_cycle[LCD_STEPS] = {
    0, 1, 2, 3, 4, GBA_HBLANK, GBA_HBLANK + 1, GBA_HBLANK + 2
};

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
#ifdef GBA_VIDEO_CAPTURE
    memset(gba_vram_dirty, 1, sizeof gba_vram_dirty);
    memset(gba_palette_dirty, 1, sizeof gba_palette_dirty);
    memset(gba_oam_dirty, 1, sizeof gba_oam_dirty);
#endif
#if defined(GBA_PPU_ACTIVE_LIST) || defined(GBA_PPU_TILE_CACHE)
    gba_ppu_reset();
#endif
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
    g->lcd_step = LCD_HBLANK;
    armv4t_reset(&g->cpu, ARMV4T_ARM7TDMI, 0);
    gba_waitcnt(g, 0);
    gba_save_detect(g);
    g->eeprom_cycles = 108368; /* about 6.5 ms */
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
    g->credit = 0;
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

/* The bitmap modes leave the first half of the repeated 32 KiB empty. */
static int vram_hole(const GbaBus *g, uint32_t a)
{
    return (a & 0x1c000) == 0x18000 && (g->dispcnt & 7) >= 3;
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
    if (g->dma_end == g->now) return g->dma_bus; /* the processor drove nothing since */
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
    if (!high && g->irq_high) {
        g->irq_end = date;
        if (date == g->irq_at) g->attention &= ~(unsigned)GBA_IRQ;
    }
    g->irq_high = high;
    if (high) g->attention |= GBA_IRQ;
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
    if (timer_counts(t) && (int32_t)(g->now - t->start) > 0) {
        unsigned shift = timer_shift[t->control & 3];
        uint32_t ticks = (g->now - t->start) >> shift;
        t->counter = (uint16_t)(t->counter + ticks);
        t->start += ticks << shift;
    }
    return t->counter;
}

static void dma_ask(GbaBus *g, unsigned i, uint32_t date);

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
                            dma_ask(g, d, date);
        }
        if (i == 3 || (g->timer[i + 1].control & 0x84) != 0x84) return;
        if (++g->timer[i + 1].counter) return;
    }
}

/* DMA --------------------------------------------------------------------- */

/* A channel takes the bus two cycles after the request. */
static void dma_ask(GbaBus *g, unsigned i, uint32_t date)
{
    if (g->dma_waiting & (1u << i)) return;
    g->dma_waiting |= 1u << i;
    g->dma[i].at = date + 2;
}

static void dma_request(GbaBus *g, unsigned timing, uint32_t date)
{
    for (unsigned i = 0; i < 4; ++i)
        if (((g->dma[i].control >> 12) & 11) == (8 | timing)) dma_ask(g, i, date);
}

/* Once opened, the cartridge counts the addresses by itself. */
static void dma_move(GbaBus *g, uint32_t address, unsigned size, unsigned flags, uint32_t *data)
{
    if (gba_in_cart(address)) {
        if (g->cart_open) {
            address = g->cart_next;
            flags |= A4_SEQUENTIAL;
        }
        g->cart_open = 1;
        g->cart_next = address + size;
    }
    gba_memory(g, address, size, flags, data);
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
    unsigned count = fifo ? 4 : d->left ? d->left : i == 3 ? 65536 : 16384;
    if (i == 3 && size == 2) {
        /* The length of a serial command tells the size of the EEPROM. */
        if (gba_eeprom_selected(g, d->write) && (count == 9 || count == 73)) g->eeprom_width = 6;
        if (gba_eeprom_selected(g, d->write) && (count == 17 || count == 81)) g->eeprom_width = 14;
    }
#ifdef GBA_TRACE
    void (*trace)(void *, uint32_t, unsigned, unsigned, uint32_t) = g->trace;
    g->trace = NULL;
#endif
    g->cart_open = 0;
    gba_advance(g, 1);
    for (unsigned j = 0; j < count; ++j) {
        uint32_t data;
        if (d->read >= 0x02000000) {
            dma_move(g, d->read, size, 0, &data);
            d->latch = size == 4 ? data : data * 0x10001u;
        } else {
            data = d->latch >> (size == 2 ? 8 * (d->write & 2) : 0);
            gba_advance(g, 1);
        }
        dma_move(g, d->write, size, A4_WRITE, &data);
#ifdef GBA_TRACE
        if (trace && g->trace_dma) g->trace_dma(g->trace_context, d->read, d->write, size, data);
#endif
        if (src < 2) d->read += src ? -size : size;
        if (dst != 2) d->write += dst == 1 ? -size : size;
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
    d->left = d->count;
    g->dma_bus = d->latch;
    g->cart_open = 0;
    gba_advance(g, 1);
}

/* A channel interrupts those of a higher number between two transfers. */
static void dma_run(GbaBus *g)
{
    unsigned ready, credit = g->credit, sequential = g->sequential, reading = g->prefetch_on;
    if (!g->dma_pending) return;
    g->credit = 0; /* it hides the waits of the program, never a transfer */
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
    g->credit = credit;
    if (GBA_RARE(g->prefetch_mgba)) { /* mGBA resumes the burst of the program */
        g->sequential = sequential;
        g->prefetch_on = reading;
    }
    g->dma_end = g->now;
}

/* LCD timing and events --------------------------------------------------- */

unsigned gba_line_cycle(const GbaBus *g)
{
    return g->now - g->lcd_at + (g->lcd_step ? lcd_cycle[g->lcd_step] : GBA_LINE);
}

static int line_matches(const GbaBus *g) { return g->vcount == g->dispstat >> 8; }

static void compare_line(GbaBus *g)
{
    if (!line_matches(g)) {
        g->dispstat &= ~4u;
    } else {
        if ((g->dispstat & 0x24) == 0x20) g->pending |= 4;
        g->dispstat |= 4;
    }
}

/* Steps without an effect on this line are not events. */
static int lcd_needs(const GbaBus *g, unsigned step)
{
    switch (step) {
    case LCD_MATCH: return g->vcount == 160 || line_matches(g) != !!(g->dispstat & 4);
    case LCD_VBLANK_IRQ: return g->vcount == 160;
    case LCD_MATCH_IRQ: return line_matches(g);
    case LCD_VIDEO: return g->video_on || g->vcount == 162;
    case LCD_HBLANK_DMA: return g->vcount < 160;
    default: return 1;
    }
}

static void lcd_event(GbaBus *g, uint32_t date)
{
    unsigned step = g->lcd_step;
    switch (step) {
    case LCD_LINE:
        g->dispstat &= ~2u;
        if (++g->vcount == GBA_LINES) g->vcount = 0;
        if (g->vcount == 160) {
            g->dispstat |= 1;
#ifdef GBA_VIDEO_CAPTURE
            if (gba_video_end_hook) gba_video_end_hook(g);
#endif
            ++g->frames;
            /* A long DMA holds the processor over several frames. */
            if (g->attention & GBA_VBLANK) ++g->frames_due;
            g->attention |= GBA_VBLANK;
            gba_audio_sync(g);
        }
        if (g->vcount == 227) g->dispstat &= ~1u;
        gba_line_start(g);
        break;
    case LCD_MATCH:
        g->dispstat = (g->dispstat & ~4u) | (line_matches(g) ? 4 : 0);
        if (g->vcount == 160) dma_request(g, 1, date);
        break;
    case LCD_VBLANK_IRQ:
        if (g->dispstat & 8) g->pending |= 1;
        break;
    case LCD_MATCH_IRQ:
        if (g->dispstat & 0x20) g->pending |= 4;
        break;
    case LCD_VIDEO:
        /* Channel 3 copies one line of video input at a time, from the third.
           It joins at the end of a capture, never in the middle. */
        if (g->vcount >= 2 && g->vcount < 162) {
            if ((g->dma[3].control & 0xb000) == 0xb000) dma_ask(g, 3, date);
        } else if (g->vcount == 162) {
            if (g->video_on) g->dma[3].control &= ~0x8000u;
            g->video_on = (g->dma[3].control & 0xb000) == 0xb000;
        }
        break;
    case LCD_HBLANK:
        g->dispstat |= 2;
        if (g->vcount < 160) gba_visible_hblank(g);
        break;
    case LCD_HBLANK_DMA:
        dma_request(g, 2, date);
        break;
    case LCD_HBLANK_IRQ:
        if (g->dispstat & 0x10) g->pending |= 2;
        break;
    }
    unsigned from = lcd_cycle[step];
    do step = step + 1 == LCD_STEPS ? 0 : step + 1; while (!lcd_needs(g, step));
    g->lcd_at += lcd_cycle[step] - from + (step ? 0 : GBA_LINE);
    g->lcd_step = step;
}

/* Serial port. No other console answers: the lines stay high. */
enum { SIO_BYTE, SIO_WORD, SIO_MULTI, SIO_UART, SIO_PINS, SIO_JOY };

static unsigned sio_mode(const GbaBus *g)
{
    unsigned pins = g->io[0x134 / 2] >> 14;
    return pins & 2 ? SIO_PINS + (pins & 1) : (g->io[0x128 / 2] >> 12) & 3;
}

static unsigned sio_read(const GbaBus *g, unsigned a)
{
    static const uint8_t lines[] = {5, 5, 15, 15, 0, 12};
    unsigned mode = sio_mode(g), v = g->io[a / 2];
    switch (a) {
    case 0x120: case 0x122: return mode == SIO_WORD || mode == SIO_MULTI ? v : 0;
    case 0x124: case 0x126: return mode == SIO_MULTI ? v : 0;
    case 0x128: return (v & 0x7f8b) | 4 | (mode == SIO_MULTI ? 8 : mode == SIO_UART ? 0x20 : 0);
    case 0x12a: return mode == SIO_UART ? 0 : v;
    case 0x134:
        /* A pin used as an output reads what it was given. */
        return (v & 0xc1f0) | (mode == SIO_PINS ? (v | ~(v >> 4)) & 15 : lines[mode]);
    case 0x140: return v & 0x40;
    default: return 0;
    }
}

static void sio_start(GbaBus *g)
{
    static const uint16_t multi[] = {31976, 8378, 5750, 3140}; /* 9600 to 115200 bauds */
    unsigned mode = sio_mode(g), control = g->io[0x128 / 2];
    uint32_t cycles;
    if (mode == SIO_MULTI) cycles = multi[control & 3];
    else if (mode <= SIO_WORD && (control & 1))
        cycles = (mode == SIO_WORD ? 32u : 8u) << (control & 2 ? 3 : 6);
    else return; /* the clock would come from the other side */
    g->sio_busy = 1;
    g->sio_at = g->now + cycles + 5;
    g->next = g->now;
}

static void sio_event(GbaBus *g)
{
    unsigned mode = sio_mode(g);
    g->sio_busy = 0;
    g->io[0x128 / 2] &= ~0x80u;
    if (mode == SIO_MULTI) {
        for (unsigned i = 1; i < 4; ++i) g->io[0x120 / 2 + i] = 0xffff;
        g->io[0x120 / 2] = g->io[0x12a / 2];
    } else if (mode == SIO_WORD) {
        g->io[0x120 / 2] = g->io[0x122 / 2] = 0xffff;
    } else {
        g->io[0x12a / 2] = 0xff;
    }
    if (g->io[0x128 / 2] & 0x4000) g->pending |= 0x80;
}

static void devices(GbaBus *g)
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
        for (unsigned left = g->dma_waiting, i = 0; left; left >>= 1, ++i)
            if ((left & 1) && (int32_t)(g->dma[i].at - date) < 0) {
                date = g->dma[i].at;
                source = 6 + i;
            }
        g->next = date;
        if ((int32_t)(g->now - date) < 0) break;
        if (source < 4) timer_overflow(g, source, date);
        else if (source == 4) lcd_event(g, date);
        else if (source == 5) sio_event(g);
        else {
            g->dma_waiting &= ~(1u << (source - 6));
            g->dma_pending |= 1u << (source - 6);
            continue;
        }
        gba_irq_update(g, source == 4 ? date - 1 : date);
    }
}

void gba_events(GbaBus *g)
{
    devices(g);
    dma_run(g);
}

void gba_frame_end(GbaBus *g)
{
    if (g->frames_due) --g->frames_due;
    else g->attention &= ~(unsigned)GBA_VBLANK;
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
        return (int32_t)sio_read(g, a);
    case 0x130: gba_keys_read = 1; return g->keys;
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
            d->left = d->count;
            if (!(d->control & 0x3000)) {
                dma_ask(g, i, g->now);
                g->next = g->now;
#ifdef M0_ARM_PORT
                /* No fetch is charged: the start delay would never pass and
                   the program would reprogram the channel first. */
                g->now += 2;
                gba_events(g);
#endif
            }
        } else if (!(d->control & 0x8000)) {
            g->dma_pending &= ~(1u << i);
            g->dma_waiting &= ~(1u << i);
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
        if (!(old & 128) || ((old ^ t->control) & 7)) /* the divider never stops */
            t->start = (g->now + 1) & ~((1u << timer_shift[t->control & 3]) - 1);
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
    case 0x120: case 0x122: case 0x124: case 0x126:
        if (sio_mode(g) == SIO_WORD) g->io[a / 2] = (uint16_t)MERGE(g->io[a / 2]);
        return;
    case 0x128: {
        unsigned old = g->io[a / 2];
        g->io[a / 2] = (uint16_t)MERGE(old);
        if (!(g->io[a / 2] & 0x80)) g->sio_busy = 0;
        else if (!(old & 0x80)) sio_start(g);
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
    case 0x300: /* reserved to the BIOS */
        if (g->last_fetch >= 0x4000) return;
        if (lanes & 0xff) g->io[0x21e / 2] |= data & 1;
        if (lanes & 0xff00) gba_halt(g, data & 0x8000);
        return;
    default:
        if (a < 0x200) g->io[a / 2] = (uint16_t)MERGE(g->io[a / 2]);
        return;
    }
    gba_irq_update(g, g->now - 1);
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

/* A halfword one cycle from its end holds the cartridge until it is read. */
static void prefetch_stop(GbaBus *g)
{
    if (!g->prefetch_on) return;
    if (g->prefetch_mgba) {
        g->prefetch_on = 0;
        g->credit = 0;
        return;
    }
    unsigned duty = g->cost[g->prefetch_head >> 24 & 15][0][1], count = g->prefetch_count;
    uint32_t left = g->now - g->prefetch_at;
    while (count < 8 && left >= duty) {
        ++count;
        left -= duty;
    }
    g->prefetch_on = 0;
    if (count < 8 && left == duty - 1) gba_advance(g, 1);
}

unsigned gba_running(const GbaBus *g)
{
    const uint8_t *p = plain(g, g->last_fetch, g->fetch_size);
    if (!p) return GBA_OTHER;
    uint32_t word = gba_load(p, g->fetch_size);
    if (g->fetch_size == 2) {
        Armv4tThumb t = armv4t_thumb((uint16_t)word);
        return t.op == T4_LSL_REG || t.op == T4_LSR_REG || t.op == T4_ASR_REG || t.op == T4_ROR
             ? GBA_SHIFT : t.op == T4_LDM ? GBA_LOAD_BLOCK : GBA_OTHER;
    }
    Armv4tArm t = armv4t_arm(word);
    return t.op <= A4_MVN && t.rs != A4_NONE ? GBA_SHIFT : t.op == A4_LDM ? GBA_LOAD_BLOCK : GBA_OTHER;
}

/* While a line is drawn, the screen has its own cycles on the background part
   of the video memory. An access waits for the next free one. Over 32 cycles
   a text layer takes five, an affine one half of them, a bitmap one in four.
   Transfers are not delayed: measured on mGBA, unknown on a console. */
enum { GBA_FETCH_FIRST = 0, GBA_FETCH_END = 1008 };

static uint32_t vram_fetches(const GbaBus *g)
{
    unsigned mode = g->dispcnt & 7, layers = g->dispcnt >> 8 & 15;
    uint32_t taken = 0;
    if (g->dispcnt & 0x80) return 0;
    if (mode >= 3) return mode < 6 && (layers & 4) ? 0x88888888u : 0;
    for (unsigned i = 0; i < (mode == 0 ? 4u : mode == 1 ? 2u : 0u); ++i)
        if (layers & (1u << i)) taken |= 0x10111010u << i;
    if (mode && (layers & 4)) taken |= 0xccccccccu;
    if (mode == 2 && (layers & 8)) taken |= 0x33333333u;
    return taken;
}

static unsigned vram_wait(const GbaBus *g, unsigned offset, unsigned halves)
{
    if (g->vcount >= 160 || g->dma_level < 4) return 0;
    if (offset >= ((g->dispcnt & 7) >= 3 ? 0x14000u : 0x10000u)) return 0;
    uint32_t taken = vram_fetches(g);
    /* The mGBA of the movies only knew the case without a free cycle. */
    if (!taken || (g->prefetch_mgba && ~taken)) return 0;
    unsigned start = gba_line_cycle(g) + GBA_FETCH_FIRST, x = start;
    for (unsigned i = 0; i < halves; ++i, ++x)
        while (x < GBA_FETCH_END && (taken >> (x & 31) & 1)) ++x;
    return x - start - halves;
}

/* A fixed-address peripheral access: the same timing and effects as the
   corresponding region of gba_access(), without its region decode. */
int gba_io_access(GbaBus *g, uint32_t address, unsigned size, unsigned flags, uint32_t *value)
{
    if (size != 1 && size != 2 && size != 4) return 0;
    uint32_t a = address & ~(size - 1u);
    unsigned write = flags & A4_WRITE;
    g->sequential = 0;
    if (!write) {
        *value = gba_io_read(g, a, size);
        gba_spend(g, 1);
        return 1;
    }
    /* A register changes at the end of the cycle, after what the devices
       do meanwhile. No channel takes the bus before this. */
    g->now += g->credit ? gba_credit_spend(g, 1) : 1;
    if (GBA_RARE((int32_t)(g->now - g->next) >= 0)) devices(g);
    gba_io_write(g, a, size, *value);
    gba_advance(g, 0);
    return 1;
}

int gba_video_access(GbaBus *g, uint32_t address, unsigned size, unsigned flags, uint32_t *value)
{
    if (size != 1 && size != 2 && size != 4) return 0;
    uint32_t a = address & ~(size - 1u);
    unsigned write = flags & A4_WRITE, region = a >> 24;
    if (region < 5 || region > 7) return 0;
    if (write && GBA_RARE(gba_video_log != NULL)) gba_video_log(a, size, *value);
    g->sequential = 0;
    unsigned offset = region == 6 ? vram_offset(a) : a & 1023;
    uint8_t *base = region == 5 ? g->palette : region == 6 ? g->vram : g->oam;
    if (write && size == 1 && !(region == 6 && vram_hole(g, a))) {
        /* 16-bit memories double a byte, except the sprites which drop it. */
        unsigned mode = g->dispcnt & 7;
        unsigned obj = mode >= 3 && mode <= 5 ? 0x14000 : 0x10000;
        if (region != 7 && offset < obj) {
            base[offset & ~1u] = base[offset | 1u] = (uint8_t)*value;
#ifdef GBA_VIDEO_CAPTURE
            if (region == 5) gba_palette_dirty[offset >> 8] = 1;
            else if (region == 6) gba_vram_dirty[offset >> 8] = 1;
#endif
#ifdef GBA_PPU_TILE_CACHE
            if (region == 5) gba_ppu_palette_changed(offset, 1);
            else if (region == 6) gba_ppu_vram_changed(offset, 1);
#endif
        }
        gba_spend(g, 1 + (region == 6 ? vram_wait(g, offset, 1) : 0));
        return 1;
    }
    if (GBA_RARE(region == 6 && vram_hole(g, a))) {
        if (!write) *value = 0;
        gba_spend(g, g->cost[6][size >> 2][0]);
        return 1;
    }
    if (region == 6) gba_spend(g, vram_wait(g, offset, size == 4 ? 2 : 1));
    gba_spend(g, g->cost[region][size >> 2][0]);
    if (write) {
        gba_store(base + offset, size, *value);
#ifdef GBA_VIDEO_CAPTURE
        if (region == 5) gba_palette_dirty[offset >> 8] = 1;
        else if (region == 6) gba_vram_dirty[offset >> 8] = 1;
        else if (region == 7) gba_oam_dirty[offset >> 8] = 1;
#endif
#ifdef GBA_PPU_TILE_CACHE
        if (region == 5) gba_ppu_palette_changed(offset, size);
        else if (region == 6) gba_ppu_vram_changed(offset, size);
#endif
#ifdef GBA_PPU_ACTIVE_LIST
        if (region == 7) gba_ppu_oam_changed();
#endif
    } else *value = gba_load(base + offset, size);
    return 1;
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
    case 4: return gba_io_access(g, a, size, flags, value);
    case 5: case 6: case 7: return gba_video_access(g, a, size, flags, value);
    case 8: case 9: case 10: case 11: case 12: case 13: {
        uint32_t offset = a & 0x1ffffff;
        prefetch_stop(g);
        unsigned cycles = g->cost[region][size >> 2][(flags & A4_SEQUENTIAL) && (a & 0x1ffff)];
        /* mGBA forgets twice the start of the burst of a block. */
        if (GBA_RARE(g->prefetch_mgba) && !(flags & (A4_SEQUENTIAL | A4_WRITE)) &&
            g->dma_level == 4 && gba_running(g) == GBA_LOAD_BLOCK) {
            unsigned start = 2u * (g->cost[region][0][0] - g->cost[region][0][1]);
            cycles = cycles > start ? cycles - start : 0;
        }
        gba_advance(g, cycles);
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
        prefetch_stop(g);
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
        gba_spend(g, 1);
        return 1;
    }
    gba_spend(g, g->cost[region][size >> 2][0]);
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

int gba_wake(GbaBus *g)
{
    if (g->halted) {
        /* A stopped console only hears the keypad, the link and the cartridge. */
        if (!(g->ie & g->pending & (g->halted & 2 ? 0x3080 : 0x3fff))) {
            g->halted |= 4;
            uint32_t left = g->next - g->now;
            gba_advance(g, left ? left : 1);
            return 0;
        }
        /* The clock of the processor comes back, later if it had stopped. */
        gba_advance(g, g->halted & 4 ? 4 : 2);
        g->halted = 0;
        g->attention &= ~(unsigned)GBA_HALT;
    }
    return 1;
}

Armv4tExit gba_step(GbaBus *g)
{
    if (g->halted && !gba_wake(g)) return A4_NEXT;
    Armv4tState *cpu = &g->cpu;
    uint32_t pc = cpu->r[15];
    unsigned size = cpu->cpsr & A4_T ? 2 : 4;
    if (armv4t_interrupt(cpu, gba_irq_line(g), 0)) {
        gba_advance(g, gba_fetch_cycles(g, pc + 2 * size, size,
                                        g->sequential && pc == g->next_fetch));
        gba_refill(g);
        return A4_TRAP;
    }
    if (GBA_RARE(g->hle && pc < 0x4000)) return gba_bios_step(g);
    gba_fetch(g, pc, size);
    return gba_fetched(g, pc, size);
}
