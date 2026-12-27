/* Scanline renderer of the GBA: text, affine and bitmap backgrounds, sprites,
   windows, mosaic and colour effects. A line is drawn when its blank begins. */
#include "gba_core.h"
#ifdef GBA_PPU_SIMD
#include <emmintrin.h>
#endif

enum { CLEAR = 0x8000, OBJ_SEMI = 4, OBJ_WINDOW = 8 };
#define REG(a) (g->io[(a) / 2])

static unsigned half(const uint8_t *p);

#ifdef GBA_PPU_ACTIVE_LIST
static uint32_t oam_generation = 1, oam_cached;
static uint8_t active_count[160];
static uint8_t active_sprite[160][128];
void gba_ppu_oam_changed(void) { ++oam_generation; }
static void rebuild_active_lists(const GbaBus *g)
{
    static const uint8_t heights[3][4] = {{8, 16, 32, 64}, {8, 8, 16, 32}, {16, 32, 32, 64}};
    memset(active_count, 0, sizeof active_count);
    for (unsigned n = 0; n < 128; ++n) {
        const uint8_t *entry = g->oam + 8 * n;
        unsigned a0 = half(entry), a1 = half(entry + 2);
        unsigned affine = a0 & 0x100, kind = (a0 >> 10) & 3, shape = a0 >> 14;
        if ((!affine && (a0 & 0x200)) || shape == 3 || kind == 3) continue;
        unsigned height = heights[shape][a1 >> 14];
        unsigned tall = affine && (a0 & 0x200) ? 2 * height : height;
        unsigned first = a0 & 255;
        for (unsigned k = 0; k < tall; ++k) {
            unsigned y = (first + k) & 255;
            if (y < 160) active_sprite[y][active_count[y]++] = (uint8_t)n;
        }
    }
    oam_cached = oam_generation;
}
#endif

#ifdef GBA_PPU_TILE_CACHE
#define TILE_CACHE_N 1024
typedef struct {
    uint32_t key, vtag, ptag;
    uint16_t color[8];
    uint8_t valid;
} TileCacheEntry;
static TileCacheEntry tile_cache[TILE_CACHE_N];
static uint32_t vram_version[256], palette_version[4];
void gba_ppu_vram_changed(uint32_t offset, unsigned size)
{
    vram_version[offset >> 8]++;
    if (((offset + size - 1) >> 8) != (offset >> 8)) vram_version[(offset + size - 1) >> 8]++;
}
void gba_ppu_palette_changed(uint32_t offset, unsigned size)
{
    palette_version[(offset >> 8) & 3]++;
    unsigned last = (offset + size - 1) >> 8;
    if ((last & 3) != ((offset >> 8) & 3)) palette_version[last & 3]++;
}
#endif

#if defined(GBA_PPU_ACTIVE_LIST) || defined(GBA_PPU_TILE_CACHE)
void gba_ppu_reset(void)
{
#ifdef GBA_PPU_ACTIVE_LIST
    oam_generation = 1;
    oam_cached = 0;
    memset(active_count, 0, sizeof active_count);
#endif
#ifdef GBA_PPU_TILE_CACHE
    memset(vram_version, 0, sizeof vram_version);
    memset(palette_version, 0, sizeof palette_version);
    memset(tile_cache, 0, sizeof tile_cache);
#endif
}
#endif

#ifdef GBA_VIDEO_CAPTURE
uint8_t gba_vram_dirty[0x18000 >> 8];
uint8_t gba_palette_dirty[1024 >> 8];
uint8_t gba_oam_dirty[1024 >> 8];
void (*gba_video_end_hook)(GbaBus *);
void (*gba_video_capture_hook)(GbaBus *, unsigned y);
unsigned long gba_draw_line_calls;
#endif

static unsigned half(const uint8_t *p) { return gba_load(p, 2); }
static int32_t s16(unsigned v) { return (int32_t)((v & 0xffff) ^ 0x8000) - 0x8000; }

/* Called when a line begins: what the hardware counts rather than computes. */
void gba_line_start(GbaBus *g)
{
    unsigned y = g->vcount;
    for (unsigned w = 0; w < 2; ++w) {
        unsigned range = REG(0x44 + 2 * w);
        if (y == range >> 8) g->window_on[w] = 1;
        if (y == (range & 255)) g->window_on[w] = 0;
    }
    if (y == 160) {
        /* Dates only compare over 2^31 cycles: forget the ones gone by. */
        if ((int32_t)(g->now - g->eeprom_ready) >= 0) g->eeprom_busy = 0;
        for (unsigned bg = 0; bg < 2; ++bg)
            for (unsigned axis = 0; axis < 2; ++axis) {
                unsigned a = 0x28 + 16 * bg + 4 * axis;
                uint32_t v = REG(a) | (uint32_t)(REG(a + 2) & 0xfff) << 16;
                g->affine[bg][axis] = (int32_t)(v ^ 0x8000000u) - 0x8000000;
            }
    }
    if (!y) {
        g->mosaic_line[0] = g->mosaic_line[1] = 0;
        g->mosaic_count[0] = g->mosaic_count[1] = 0;
    } else if (y < 160) {
        for (unsigned kind = 0; kind < 2; ++kind) {
            unsigned size = (REG(0x4c) >> (kind ? 12 : 4)) & 15;
            if (g->mosaic_count[kind]++ >= size) {
                g->mosaic_count[kind] = 0;
                g->mosaic_line[kind] = (uint8_t)y;
            }
        }
    }
}

static void text_line(GbaBus *g, unsigned bg, uint16_t *out)
{
    unsigned control = REG(8 + 2 * bg);
    unsigned y = (control & 64 ? g->mosaic_line[0] : g->vcount) + REG(0x12 + 4 * bg);
    unsigned x = REG(0x10 + 4 * bg) & 511;
    unsigned tiles = ((control >> 2) & 3) << 14, map = ((control >> 8) & 31) << 11;
    unsigned wide = control & 0x4000, deep = control & 128;
    if ((control & 0x8000) && (y & 256)) map += wide ? 0x1000 : 0x800;
    map += (y & 0xf8) << 3;
    int column = -(int)(x & 7);
    for (; column < 240; column += 8, x += 8) {
        unsigned at = map + ((x & 0xf8) >> 2) + (wide && (x & 256) ? 0x800 : 0);
        unsigned entry = half(g->vram + (at & 0xffff));
        unsigned row = (entry & 0x800 ? ~y : y) & 7;
        unsigned flip = entry & 0x400 ? 7 : 0;
        unsigned tile = tiles + (entry & 1023) * (deep ? 64 : 32) + row * (deep ? 8 : 4);
        if (tile >= 0x10000) continue;
        const uint8_t *data = g->vram + tile;
        int first = column < 0 ? -column : 0, last = column > 232 ? 240 - column : 8;
#ifdef GBA_PPU_TILE_CACHE
        const unsigned palette_at = deep ? 0 : ((entry >> 12) << 5);
        uint32_t key = tile | (deep ? 0x10000u : 0) | (flip ? 0x20000u : 0) |
                       (deep ? 0u : (uint32_t)(entry >> 12) << 18);
        TileCacheEntry *slot = &tile_cache[(key * 2654435761u) & (TILE_CACHE_N - 1)];
        uint32_t vtag = vram_version[tile >> 8];
        uint32_t ptag = deep ? (palette_version[0] ^ palette_version[1] ^
                                palette_version[2] ^ palette_version[3])
                             : palette_version[(palette_at >> 8) & 3];
        if (!(slot->valid && slot->key == key && slot->vtag == vtag && slot->ptag == ptag)) {
            slot->key = key;
            slot->vtag = vtag;
            slot->ptag = ptag;
            slot->valid = 1;
            if (deep) {
                for (unsigned i = 0; i < 8; ++i) {
                    unsigned index = data[i ^ flip];
                    slot->color[i] = index ? (uint16_t)(half(g->palette + 2 * index) & 0x7fff) : CLEAR;
                }
            } else {
                uint32_t bits = gba_load(data, 4);
                const uint8_t *colors = g->palette + palette_at;
                for (unsigned i = 0; i < 8; ++i) {
                    unsigned index = (bits >> (4 * (i ^ flip))) & 15;
                    slot->color[i] = index ? (uint16_t)(half(colors + 2 * index) & 0x7fff) : CLEAR;
                }
            }
        }
        for (int i = first; i < last; ++i)
            if (slot->color[(unsigned)i] != CLEAR) out[column + i] = slot->color[(unsigned)i];
#else
        if (deep) {
            for (int i = first; i < last; ++i) {
                unsigned index = data[(unsigned)i ^ flip];
                if (index) out[column + i] = half(g->palette + 2 * index) & 0x7fff;
            }
        } else {
            uint32_t bits = gba_load(data, 4);
            if (!bits) continue;
            const uint8_t *colors = g->palette + ((entry >> 12) << 5);
            for (int i = first; i < last; ++i) {
                unsigned index = (bits >> (4 * ((unsigned)i ^ flip))) & 15;
                if (index) out[column + i] = half(colors + 2 * index) & 0x7fff;
            }
        }
#endif
    }
}

static void affine_line(GbaBus *g, unsigned bg, unsigned mode, uint16_t *out)
{
    unsigned control = REG(8 + 2 * bg), base = 16 * (bg - 1);
    int32_t pa = s16(REG(0x10 + base)), pb = s16(REG(0x12 + base));
    int32_t pc = s16(REG(0x14 + base)), pd = s16(REG(0x16 + base));
    int32_t *origin = g->affine[bg - 2];
    int32_t x = origin[0], y = origin[1];
    if (control & 64) {
        int32_t back = (int32_t)(g->vcount - g->mosaic_line[0]);
        x -= back * pb;
        y -= back * pd;
    }
    if (mode < 3) {
        unsigned size = 128u << (control >> 14), row = (control >> 14) + 4;
        unsigned tiles = ((control >> 2) & 3) << 14, map = ((control >> 8) & 31) << 11;
        for (unsigned i = 0; i < 240; ++i, x += pa, y += pc) {
            uint32_t u = (uint32_t)(x >> 8), v = (uint32_t)(y >> 8);
            if (control & 0x2000) {
                u &= size - 1;
                v &= size - 1;
            } else if (u >= size || v >= size) continue;
            unsigned tile = g->vram[(map + (v >> 3 << row) + (u >> 3)) & 0xffff];
            unsigned at = tiles + tile * 64 + (v & 7) * 8 + (u & 7);
            unsigned index = at < 0x10000 ? g->vram[at] : 0;
            if (index) out[i] = half(g->palette + 2 * index) & 0x7fff;
        }
        return;
    }
    unsigned width = mode == 5 ? 160 : 240, height = mode == 5 ? 128 : 160;
    const uint8_t *page = g->vram + (mode != 3 && (g->dispcnt & 16) ? 0xa000 : 0);
    for (unsigned i = 0; i < 240; ++i, x += pa, y += pc) {
        uint32_t u = (uint32_t)(x >> 8), v = (uint32_t)(y >> 8);
        if (u >= width || v >= height) continue;
        if (mode == 4) {
            unsigned index = page[v * 240 + u];
            if (index) out[i] = half(g->palette + 2 * index) & 0x7fff;
        } else {
            out[i] = half(page + 2 * (v * width + u)) & 0x7fff;
        }
    }
}

/* Each pixel keeps the sprite of the best priority, the first one on a tie. */
static unsigned sprite_line(GbaBus *g, uint16_t *out, uint8_t *attribute, uint8_t *inside)
{
    static const uint8_t widths[3][4] = {{8, 16, 32, 64}, {16, 32, 32, 64}, {8, 8, 16, 32}};
    static const uint8_t heights[3][4] = {{8, 16, 32, 64}, {8, 8, 16, 32}, {16, 32, 32, 64}};
    unsigned used = 0;
    int budget = g->dispcnt & 32 ? 954 : 1210;
    unsigned bitmap = (g->dispcnt & 7) >= 3, linear = g->dispcnt & 64;
    unsigned mosaic = REG(0x4c), across = (mosaic >> 8) & 15;
#ifdef GBA_PPU_ACTIVE_LIST
    if (oam_cached != oam_generation) rebuild_active_lists(g);
    const unsigned candidate_n = active_count[g->vcount];
    const uint8_t *candidate = active_sprite[g->vcount];
    for (unsigned ci = 0; ci < candidate_n && budget > 0; ++ci) {
        unsigned n = candidate[ci];
#else
    for (unsigned n = 0; n < 128 && budget > 0; ++n) {
#endif
        const uint8_t *entry = g->oam + 8 * n;
        unsigned a0 = half(entry);
        unsigned line = (g->vcount - (a0 & 255)) & 255;
        if (line >= 64 && (a0 & 0x300) != 0x300) continue;
        unsigned a1 = half(entry + 2), a2 = half(entry + 4);
        unsigned affine = a0 & 0x100, kind = (a0 >> 10) & 3, shape = a0 >> 14;
        if ((!affine && (a0 & 0x200)) || shape == 3 || kind == 3) continue;
        unsigned width = widths[shape][a1 >> 14], height = heights[shape][a1 >> 14];
        unsigned twice = affine && (a0 & 0x200);
        unsigned box = twice ? 2 * width : width, tall = twice ? 2 * height : height;
        if (line >= tall) continue;
        budget -= affine ? 10 + 2 * (int)box : (int)box;
        int left = (int)((a1 & 511) ^ 256) - 256;
        if (left >= 240 || left + (int)box <= 0) continue;
#ifdef GBA_TEST_OBJECTS
        extern void gba_test_object(unsigned y, unsigned n);
        gba_test_object(g->vcount, n);
#endif
        if (a0 & 0x1000) {
            /* The box begins again on the first line of its mosaic block. */
            unsigned back = g->vcount - g->mosaic_line[1];
            line = line > back ? line - back : 0;
        }
        unsigned deep = a0 & 0x2000, priority = (a2 >> 10) & 3;
        /* A later sprite may replace every dot. A spare priority just
           composites a transparent layer. Include clear priority donors. */
        if (kind != 2) used |= (1u << priority) | (kind == 1 ? 16u : 0u);
        unsigned stride = linear ? width * (deep ? 8 : 4) : 1024;
        unsigned first = (a2 & (deep && !linear ? 1022 : 1023)) * 32;
        const uint8_t *colors = g->palette + 512 + (deep ? 0 : (a2 >> 12) << 5);
        int32_t dx = 256, dy = 0, u, v;
        if (affine) {
            const uint8_t *m = g->oam + ((a1 >> 9) & 31) * 32 + 6;
            dx = s16(half(m));
            dy = s16(half(m + 16));
            int32_t cx = -(int32_t)(box / 2), cy = (int32_t)line - (int32_t)(tall / 2);
            u = dx * cx + s16(half(m + 8)) * cy + (int32_t)(width << 7);
            v = dy * cx + s16(half(m + 24)) * cy + (int32_t)(height << 7);
        } else {
            u = 0;
            v = (int32_t)((a1 & 0x2000 ? height - 1 - line : line) << 8);
            if (a1 & 0x1000) {
                u = (int32_t)((width - 1) << 8);
                dx = -256;
            }
        }
        int i = 0;
        if (left < 0) {
            i = -left;
            u += dx * i;
            v += dy * i;
        }
        unsigned held = 0, last = 0;
        for (; i < (int)box && left + i < 240; ++i, u += dx, v += dy) {
            unsigned x = (unsigned)(left + i), index = 0, covered = 0;
            uint32_t tx = (uint32_t)(u >> 8), ty = (uint32_t)(v >> 8);
            if (tx < width && ty < height) {
                covered = 1;
                unsigned at = first + (ty >> 3) * stride + (tx >> 3) * (deep ? 64 : 32)
                            + (ty & 7) * (deep ? 8 : 4) + (deep ? tx & 7 : (tx & 7) >> 1);
                at &= 0x7fff;
                if (!bitmap || at >= 0x4000) {
                    index = g->vram[0x10000 + at];
                    if (!deep) index = (index >> (4 * (tx & 1))) & 15;
                }
            }
            if ((a0 & 0x1000) && across) {
                if (held) { index = last; --held; }
                else {
                    /* Blocks are aligned on the screen, not on the sprite. */
                    unsigned phase = x;
                    while (phase > across) phase -= across + 1;
                    held = across - phase;
                    last = index;
                }
            }
            if (!index) {
                /* A clear dot still gives its better priority to the dot
                   already there: games hide a sprite behind a door with it. */
                if (covered && kind != 2 && out[x] != CLEAR && priority < (attribute[x] & 3))
                    attribute[x] = (uint8_t)((attribute[x] & ~3u) | priority);
                continue;
            }
            if (kind == 2) {
                inside[x] = 1;
            } else if (out[x] == CLEAR || priority < (attribute[x] & 3)) {
                out[x] = half(colors + 2 * index) & 0x7fff;
                attribute[x] = (uint8_t)(priority | (kind == 1 ? OBJ_SEMI : 0));
            }
        }
    }
    return used;
}

static void window_span(uint8_t *mask, unsigned range, unsigned value)
{
    unsigned x = range >> 8, end = range & 255;
    if (x > end) {
        for (unsigned i = 0; i < end && i < 240; ++i) mask[i] = (uint8_t)value;
        end = 240;
    }
    for (; x < end && x < 240; ++x) mask[x] = (uint8_t)value;
}

static unsigned blend(unsigned a, unsigned b, unsigned eva, unsigned evb)
{
    unsigned out = 0;
    for (unsigned shift = 0; shift < 15; shift += 5) {
        unsigned c = (((a >> shift) & 31) * eva + ((b >> shift) & 31) * evb) >> 4;
        out |= (c > 31 ? 31 : c) << shift;
    }
    return out;
}

static unsigned fade(unsigned a, unsigned target, unsigned amount)
{
    /* Both directions round the change down. */
    unsigned out = 0;
    for (unsigned shift = 0; shift < 15; shift += 5) {
        unsigned c = (a >> shift) & 31;
        c = target ? c + (((31 - c) * amount) >> 4) : c - ((c * amount) >> 4);
        out |= c << shift;
    }
    return out;
}

/* The two layers seen at each pixel, front first. Layers are single bits, in
   the order of the effect register; the backdrop has nothing under it. */
typedef struct {
    uint16_t color[2][240], from[2][240];
} Composition;

static void cover(Composition *restrict c, const uint16_t *restrict layer,
                  const uint16_t *restrict visible, unsigned bit, unsigned under)
{
    uint16_t hide[240];
    for (unsigned x = 0; x < 240; ++x)
        hide[x] = (uint16_t)-(((layer[x] & CLEAR) != 0) | ((visible[x] & bit) == 0));
#ifdef GBA_PPU_SIMD
    const __m128i all = _mm_set1_epi16(-1), bitv = _mm_set1_epi16((short)bit);
    for (unsigned x = 0; under && x < 240; x += 8) {
        __m128i h = _mm_loadu_si128((const __m128i *)(const void *)(hide + x));
        __m128i noth = _mm_xor_si128(h, all);
        __m128i *c1 = (__m128i *)(void *)(c->color[1] + x);
        __m128i *c0 = (__m128i *)(void *)(c->color[0] + x);
        _mm_storeu_si128(c1, _mm_or_si128(_mm_and_si128(_mm_loadu_si128(c1), h),
                                          _mm_and_si128(_mm_loadu_si128(c0), noth)));
    }
    for (unsigned x = 0; under && x < 240; x += 8) {
        __m128i h = _mm_loadu_si128((const __m128i *)(const void *)(hide + x));
        __m128i noth = _mm_xor_si128(h, all);
        __m128i *f1 = (__m128i *)(void *)(c->from[1] + x);
        __m128i *f0 = (__m128i *)(void *)(c->from[0] + x);
        _mm_storeu_si128(f1, _mm_or_si128(_mm_and_si128(_mm_loadu_si128(f1), h),
                                          _mm_and_si128(_mm_loadu_si128(f0), noth)));
    }
    for (unsigned x = 0; x < 240; x += 8) {
        __m128i h = _mm_loadu_si128((const __m128i *)(const void *)(hide + x));
        __m128i noth = _mm_xor_si128(h, all);
        __m128i *c0 = (__m128i *)(void *)(c->color[0] + x);
        __m128i l = _mm_loadu_si128((const __m128i *)(const void *)(layer + x));
        _mm_storeu_si128(c0, _mm_or_si128(_mm_and_si128(_mm_loadu_si128(c0), h),
                                          _mm_and_si128(l, noth)));
    }
    for (unsigned x = 0; x < 240; x += 8) {
        __m128i h = _mm_loadu_si128((const __m128i *)(const void *)(hide + x));
        __m128i noth = _mm_xor_si128(h, all);
        __m128i *f0 = (__m128i *)(void *)(c->from[0] + x);
        _mm_storeu_si128(f0, _mm_or_si128(_mm_and_si128(_mm_loadu_si128(f0), h),
                                          _mm_and_si128(bitv, noth)));
    }
#else
    for (unsigned x = 0; under && x < 240; ++x)
        c->color[1][x] = (uint16_t)((c->color[1][x] & hide[x]) | (c->color[0][x] & ~hide[x]));
    for (unsigned x = 0; under && x < 240; ++x)
        c->from[1][x] = (uint16_t)((c->from[1][x] & hide[x]) | (c->from[0][x] & ~hide[x]));
    for (unsigned x = 0; x < 240; ++x)
        c->color[0][x] = (uint16_t)((c->color[0][x] & hide[x]) | (layer[x] & ~hide[x]));
    for (unsigned x = 0; x < 240; ++x)
        c->from[0][x] = (uint16_t)((c->from[0][x] & hide[x]) | (bit & ~hide[x]));
#endif
}

void gba_draw_line(GbaBus *g)
{
#ifdef GBA_VIDEO_CAPTURE
    gba_draw_line_calls++;
#endif
    static const uint8_t shown[8] = {15, 7, 12, 4, 4, 4, 0, 0};
    uint16_t *line = g->pixels[g->vcount];
    unsigned mode = g->dispcnt & 7, enabled = (g->dispcnt >> 8) & 31;
    if (g->dispcnt & 128) {
        for (unsigned x = 0; x < 240; ++x) line[x] = 0x7fff;
        enabled = 0;
    }
    enabled &= shown[mode] | 16u;
    uint16_t layer[5][240];
    uint8_t attribute[240], inside[240], mask[240];
    for (unsigned bg = 0; bg < 4; ++bg) {
        if (!(enabled & (1u << bg))) continue;
        for (unsigned x = 0; x < 240; ++x) layer[bg][x] = CLEAR;
        if (mode == 0 || (mode == 1 && bg < 2)) text_line(g, bg, layer[bg]);
        else affine_line(g, bg, mode, layer[bg]);
        unsigned across = REG(0x4c) & 15;
        if ((REG(8 + 2 * bg) & 64) && across)
            for (unsigned x = 0, held = 0; x < 240; ++x) {
                if (held) { layer[bg][x] = layer[bg][x - 1]; --held; }
                else held = across;
            }
    }

    if (g->dispcnt & 128) return;
    unsigned sprites = 0;
    if (enabled & 16) {
        for (unsigned x = 0; x < 240; ++x) layer[4][x] = CLEAR;
        memset(attribute, 0, sizeof attribute);
        memset(inside, 0, sizeof inside);
        sprites = sprite_line(g, layer[4], attribute, inside);
    }
    unsigned windows = g->dispcnt >> 13;
    if (windows) {
        unsigned in = REG(0x48), out = REG(0x4a);
        memset(mask, out & 63, sizeof mask);
        if ((windows & 4) && (enabled & 16))
            for (unsigned x = 0; x < 240; ++x)
                if (inside[x]) mask[x] = (out >> 8) & 63;
        if ((windows & 2) && g->window_on[1]) window_span(mask, REG(0x42), (in >> 8) & 63);
        if ((windows & 1) && g->window_on[0]) window_span(mask, REG(0x40), in & 63);
    } else {
        memset(mask, 63, sizeof mask);
    }
    uint16_t visible[240];
    for (unsigned x = 0; x < 240; ++x) visible[x] = mask[x];
    unsigned effect = REG(0x50), alpha = REG(0x52), bright = REG(0x54) & 31;
    unsigned eva = alpha & 31, evb = (alpha >> 8) & 31, kind = (effect >> 6) & 3;
    if (eva > 16) eva = 16;
    if (evb > 16) evb = 16;
    if (bright > 16) bright = 16;
    unsigned semi = (sprites & 16) && (effect & 0x3f00);
    unsigned priorities = sprites & 15;
    if (!(effect & 63) || (kind > 1 && !bright) || (kind == 1 && !(effect & 0x3f00)))
        kind = 0;
    Composition c;
    unsigned backdrop = half(g->palette) & 0x7fff, under = semi || kind == 1;
    for (unsigned x = 0; x < 240; ++x) {
        c.color[0][x] = c.color[1][x] = (uint16_t)backdrop;
        c.from[0][x] = 32;
        c.from[1][x] = 0;
    }
    for (unsigned priority = 4; priority--;) {
        for (unsigned bg = 4; bg--;)
            if ((enabled & (1u << bg)) && (REG(8 + 2 * bg) & 3) == priority)
                cover(&c, layer[bg], visible, 1u << bg, under);
        if (priorities & (1u << priority)) {
            uint16_t part[240];
            for (unsigned x = 0; x < 240; ++x)
                part[x] = (attribute[x] & 3) == priority ? layer[4][x] : (uint16_t)CLEAR;
            cover(&c, part, visible, 16, under);
        }
    }
    memcpy(line, c.color[0], sizeof c.color[0]);
    if (!semi && kind > 1) {
        for (unsigned x = 0; x < 240; ++x) {
            unsigned active = ((visible[x] & 32) != 0) & ((effect & c.from[0][x]) != 0);
            unsigned changed = fade(line[x], kind == 2, bright);
            line[x] = (uint16_t)(active ? changed : line[x]);
        }
    } else if (semi || kind)
        for (unsigned x = 0; x < 240; ++x) {
            unsigned pixel = line[x], second = (effect >> 8) & c.from[1][x];
            if ((c.from[0][x] & 16) && (attribute[x] & OBJ_SEMI) && second)
                line[x] = (uint16_t)blend(pixel, c.color[1][x], eva, evb);
            else if (kind && (visible[x] & 32) && (effect & c.from[0][x])) {
                if (kind > 1) line[x] = (uint16_t)fade(pixel, kind == 2, bright);
                else if (second) line[x] = (uint16_t)blend(pixel, c.color[1][x], eva, evb);
            }
        }
    if (g->green_swap)
        for (unsigned x = 0; x < 240; x += 2) {
            unsigned swap = (line[x] ^ line[x + 1]) & 0x3e0;
            line[x] ^= swap;
            line[x + 1] ^= swap;
        }
}

void gba_visible_hblank(GbaBus *g)
{
    /* Both renderers consume the current origins before the LCD steps them. */
    if (!g->skip_pixels) {
#ifdef GBA_VIDEO_CAPTURE
        if (gba_video_capture_hook) gba_video_capture_hook(g, g->vcount);
        else
#endif
            gba_draw_line(g);
    }
    for (unsigned bg = 0; bg < 2; ++bg) {
        g->affine[bg][0] += s16(REG(0x22 + 16 * bg));
        g->affine[bg][1] += s16(REG(0x26 + 16 * bg));
    }
}
