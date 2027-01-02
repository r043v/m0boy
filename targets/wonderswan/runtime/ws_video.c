#include "ws.h"
#include <stdint.h>
#include <string.h>

/* A PC composes a tile row eight dots at once (byte shuffles look the palette up); the dot by dot code below
 * stays for clipped rows, windows and the small targets.  Both give the same pixels. */
#if WS_ENABLE_COLOR && defined(__SSSE3__) && !defined(WS_NO_SIMD)
#include <tmmintrin.h>
#define WS_ROW_SIMD 1
#else
#define WS_ROW_SIMD 0
#endif

#if WS_ENABLE_COLOR
typedef uint16_t Pixel;
enum { SCREEN2_PIXEL = 0x1000, SPRITE_PIXEL = 0x2000 };
#else
typedef uint8_t Pixel;
enum { SCREEN2_PIXEL = 0x10, SPRITE_PIXEL = 0x20 };
#endif

static unsigned mode(const Ws *ws)
{
#if WS_ENABLE_COLOR
    return ws->video_mode & 0x80 ? ws->video_mode >> 5 : 0;
#else
    (void)ws;
    return 0;
#endif
}

static uint8_t darkness(const Ws *ws, unsigned shade)
{
    unsigned packed = ws->display[0x1c + shade / 2];
    return (packed >> (4 * (shade & 1))) & 15;
}

/* One row of a tile as eight colour indices, a byte each, the leftmost dot in the low byte of *left and then of
 * *right.  vm is mode(ws), read once a line. */
static inline uint32_t spread4(unsigned nibble)
{
    /* bit 3 of the nibble into byte 0 ... bit 0 into byte 3 */
    static const uint32_t table[16] = {
        0x00000000, 0x01000000, 0x00010000, 0x01010000, 0x00000100, 0x01000100, 0x00010100, 0x01010100,
        0x00000001, 0x01000001, 0x00010001, 0x01010001, 0x00000101, 0x01000101, 0x00010101, 0x01010101,
    };
    return table[nibble & 15];
}

#if UINTPTR_MAX > UINT32_MAX
/* Expand each plane byte once at compile time, bit 7 in the lowest byte. */
static inline uint64_t spread8(unsigned byte)
{
#define WS_EXPAND(n) (((n) * UINT64_C(0x8040201008040201)) >> 7 & UINT64_C(0x0101010101010101))
#define WS_FOUR(n) WS_EXPAND(n), WS_EXPAND((n) + 1), WS_EXPAND((n) + 2), WS_EXPAND((n) + 3)
#define WS_GROUP(n) WS_FOUR(n), WS_FOUR((n) + 4), WS_FOUR((n) + 8), WS_FOUR((n) + 12)
    static const uint64_t table[256] = {
        WS_GROUP(0), WS_GROUP(16), WS_GROUP(32), WS_GROUP(48),
        WS_GROUP(64), WS_GROUP(80), WS_GROUP(96), WS_GROUP(112),
        WS_GROUP(128), WS_GROUP(144), WS_GROUP(160), WS_GROUP(176),
        WS_GROUP(192), WS_GROUP(208), WS_GROUP(224), WS_GROUP(240),
    };
#undef WS_GROUP
#undef WS_FOUR
#undef WS_EXPAND
    return table[byte];
}
#endif

#if UINTPTR_MAX <= UINT32_MAX || !(defined(__GNUC__) || defined(__clang__))
static inline uint32_t reverse_bytes(uint32_t v)
{
    return v >> 24 | (v >> 8 & 0xff00) | (v << 8 & 0xff0000) | v << 24;
}
#endif

static inline bool tile_row(const Ws *ws, unsigned vm, unsigned attr, unsigned row, bool sprite,
                            bool skip_empty_2bpp, uint32_t *left, uint32_t *right)
{
    row ^= (attr & 0x8000) ? 7 : 0;
    unsigned bank = vm && !sprite && (attr & 0x2000) ? 1 : 0;
    uint32_t a, b;
    if (vm & 2) {
        const uint8_t *tile = ws->ram + 0x4000 + bank * 0x4000 + (attr & 0x1ff) * 32 + row * 4;
        if (vm & 1) {                                                           /* packed: high nibble first */
            a = (uint32_t)(tile[0] >> 4) | (uint32_t)(tile[0] & 15) << 8 |
                (uint32_t)(tile[1] >> 4) << 16 | (uint32_t)(tile[1] & 15) << 24;
            b = (uint32_t)(tile[2] >> 4) | (uint32_t)(tile[2] & 15) << 8 |
                (uint32_t)(tile[3] >> 4) << 16 | (uint32_t)(tile[3] & 15) << 24;
        } else {
#if UINTPTR_MAX > UINT32_MAX
            const uint64_t dots = spread8(tile[0]) | spread8(tile[1]) << 1 |
                                  spread8(tile[2]) << 2 | spread8(tile[3]) << 3;
            a = (uint32_t)dots;
            b = (uint32_t)(dots >> 32);
#else
            a = spread4(tile[0] >> 4) | spread4(tile[1] >> 4) << 1 |
                spread4(tile[2] >> 4) << 2 | spread4(tile[3] >> 4) << 3;
            b = spread4(tile[0]) | spread4(tile[1]) << 1 | spread4(tile[2]) << 2 | spread4(tile[3]) << 3;
#endif
        }
    } else {
        const uint8_t *tile = ws->ram + 0x2000 + bank * 0x2000 + (attr & 0x1ff) * 16 + row * 2;
        if (skip_empty_2bpp && !(tile[0] | tile[1]))
            return false;
#if UINTPTR_MAX > UINT32_MAX
        const uint64_t dots = spread8(tile[0]) | spread8(tile[1]) << 1;
        a = (uint32_t)dots;
        b = (uint32_t)(dots >> 32);
#else
        a = spread4(tile[0] >> 4) | spread4(tile[1] >> 4) << 1;
        b = spread4(tile[0]) | spread4(tile[1]) << 1;
#endif
    }
#if UINTPTR_MAX > UINT32_MAX && (defined(__GNUC__) || defined(__clang__))
    /* Mirror all eight pixels before splitting the row. */
    uint64_t dots = a | ((uint64_t)b << 32);
    if (attr & 0x4000)
        dots = __builtin_bswap64(dots);
    *left = (uint32_t)dots;
    *right = (uint32_t)(dots >> 32);
#else
    if (attr & 0x4000) {                                                        /* mirrored */
        *left = reverse_bytes(b);
        *right = reverse_bytes(a);
    } else {
        *left = a;
        *right = b;
    }
#endif
    return true;
}

static uint8_t palette_darkness(const Ws *ws, unsigned palette, unsigned color)
{
    unsigned packed = ws->display[0x20 + palette * 2 + color / 2];
    return darkness(ws, (packed >> (4 * (color & 1))) & 7);
}

static inline Pixel palette_pixel(const Ws *ws, unsigned vm, unsigned palette, unsigned color)
{
#if WS_ENABLE_COLOR
    if (vm) {
        unsigned address = 0xfe00 + (palette * 16 + color) * 2;
        return ws->ram[address] | ((ws->ram[address + 1] & 15) << 8);
    }
#else
    (void)vm;
#endif
    return palette_darkness(ws, palette, color);
}

#if WS_ROW_SIMD
/* The low and high bytes of one palette's sixteen (colour) or four (mono) pixel values. */
typedef struct { __m128i lo, hi; } Palette;

static void mono_palettes(const Ws *ws, Palette palettes[16])
{
    /* Unpack the eight shades once. Each shuffle resolves four palettes. */
    const __m128i mask = _mm_set1_epi8(7);
    int packed;
    memcpy(&packed, ws->display + 0x1c, sizeof(packed));
    const __m128i d = _mm_cvtsi32_si128(packed);
    const __m128i shades = _mm_and_si128(_mm_unpacklo_epi8(d, _mm_srli_epi16(d, 4)), _mm_set1_epi8(15));
    for (unsigned p = 0; p < 16; p += 4) {
        const __m128i entries = _mm_loadl_epi64((const __m128i *)(ws->display + 0x20 + p * 2));
        const __m128i indices = _mm_unpacklo_epi8(entries, _mm_srli_epi16(entries, 4));
        const __m128i colors = _mm_shuffle_epi8(shades, _mm_and_si128(indices, mask));
        palettes[p].lo = colors;
        palettes[p + 1].lo = _mm_srli_si128(colors, 4);
        palettes[p + 2].lo = _mm_srli_si128(colors, 8);
        palettes[p + 3].lo = _mm_srli_si128(colors, 12);
        for (unsigned i = 0; i < 4; ++i)
            palettes[p + i].hi = _mm_setzero_si128();
    }
}

static inline Palette row_palette(const Ws *ws, unsigned vm, const Palette *mono, unsigned palette)
{
    if (!vm)
        return mono[palette];
    const __m128i split = _mm_setr_epi8(0, 2, 4, 6, 8, 10, 12, 14, 1, 3, 5, 7, 9, 11, 13, 15);
    const uint8_t *entries = ws->ram + 0xfe00 + palette * 32;
    const __m128i a = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)entries), split);
    const __m128i b = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(entries + 16)), split);
    return (Palette){ _mm_unpacklo_epi64(a, b), _mm_and_si128(_mm_unpackhi_epi64(a, b), _mm_set1_epi8(15)) };
}

static inline __m128i row_colours(Palette palette, __m128i index)
{
    return _mm_unpacklo_epi8(_mm_shuffle_epi8(palette.lo, index), _mm_shuffle_epi8(palette.hi, index));
}

/* all ones in the dots of colour 0 */
static inline __m128i row_blank(__m128i index)
{
    const __m128i zero = _mm_cmpeq_epi8(index, _mm_setzero_si128());
    return _mm_unpacklo_epi8(zero, zero);
}

static inline __m128i row_select(__m128i keep, __m128i old, __m128i drawn)
{
    return _mm_or_si128(_mm_and_si128(keep, old), _mm_andnot_si128(keep, drawn));
}

static inline void draw_full_row(const Ws *ws, unsigned vm, const Palette *mono, unsigned palette,
                                 const uint32_t half[2], bool clear, unsigned flag, Pixel *pixels)
{
    const __m128i index = _mm_set_epi32(0, 0, (int)half[1], (int)half[0]);
    __m128i drawn = _mm_or_si128(row_colours(row_palette(ws, vm, mono, palette), index),
                                 _mm_set1_epi16((short)flag));
    if (clear)
        drawn = row_select(row_blank(index), _mm_loadu_si128((const __m128i *)(pixels)), drawn);
    _mm_storeu_si128((__m128i *)(pixels), drawn);
}
#else
typedef struct { char none; } Palette;
#endif

#if WS_ROW_SIMD && (defined(__GNUC__) || defined(__clang__))
__attribute__((always_inline))
#endif
static inline void draw_screen(const Ws *ws, unsigned vm, unsigned screen, unsigned line,
                        const Palette *mono, Pixel pixels[WS_WIDTH])
{
    const uint8_t *io = ws->display;
    unsigned map = ((io[7] >> (screen * 4)) & (vm ? 15 : 7)) << 11;
    unsigned y = (line + io[0x11 + screen * 2]) & 255;
    unsigned first = 0, end = WS_WIDTH;
    bool window = screen && (io[0] & 0x20);
    bool outside = io[0] & 0x10;
    bool within_y = line >= io[9] && line <= io[0xb];
    unsigned hole_first = 1, hole_last = 0;             /* dots an "outside" window leaves alone */

    if (window && !outside) {
        if (!within_y)
            return;
        first = io[8];
        if (end > (unsigned)io[0xa] + 1)
            end = (unsigned)io[0xa] + 1;
    } else if (window && within_y) {
        hole_first = io[8];
        hole_last = io[0xa];
    }

    const unsigned scroll = io[0x10 + screen * 2];
    const unsigned flag = screen ? SCREEN2_PIXEL : 0;
    for (unsigned x = first; x < end; ) {
#if WS_ROW_SIMD
        /* After a partial leading tile, consume the aligned interior in one pass. */
        if (!vm && hole_first > hole_last && !((x + scroll) & 7) && x + 8 <= end) {
            const uint8_t *entries = ws->ram + map + (y / 8) * 64;
            unsigned offset = (x + scroll) / 8 * 2;
            /* A repeated row is reusable only when fully opaque or completely empty. */
            unsigned previous = 0x10000;
            do {
                const uint8_t *entry = entries + (offset & 63);
                unsigned attr = entry[0] | (entry[1] << 8);
                unsigned palette = (attr >> 9) & 15;
                if (attr == previous) {
                    if (!(palette & 4))
                        memcpy(pixels + x, pixels + x - 8, 8 * sizeof(*pixels));
                } else {
                    uint32_t half[2];
                    previous = attr;
                    if (tile_row(ws, 0, attr, y & 7, false, palette & 4, &half[0], &half[1])) {
                        draw_full_row(ws, 0, mono, palette, half, palette & 4, flag, pixels + x);
                        if (palette & 4)
                            previous = 0x10000; /* Blend against the next background separately. */
                    }
                }
                offset += 2;
                x += 8;
            } while (x + 8 <= end);
            continue;
        }
#endif
        unsigned sx = (x + scroll) & 255;
        unsigned entry = map + ((y / 8) * 32 + sx / 8) * 2;
        unsigned attr = ws->ram[entry] | (ws->ram[entry + 1] << 8);
        unsigned palette = (attr >> 9) & 15;
        unsigned col = sx & 7;
        unsigned count = 8 - col;
        if (count > end - x)
            count = end - x;
        const bool clear = (vm & 2) || (palette & 4);   /* colour 0 shows what is behind */
        uint32_t half[2];
        tile_row(ws, vm, attr, y & 7, false, false, &half[0], &half[1]);
        if (clear && !(half[0] | half[1])) {
            x += count;
            continue;
        }
#if WS_ROW_SIMD
        if (count == 8 && (hole_first > hole_last || x + 7 < hole_first || x > hole_last)) {
            draw_full_row(ws, vm, mono, palette, half, clear, flag, pixels + x);
            x += 8;
            continue;
        }
#else
        (void)mono;
#endif
        for (; count; --count, ++col, ++x) {
            if (x >= hole_first && x <= hole_last)
                continue;
            unsigned color = (half[col >> 2] >> ((col & 3) * 8)) & 15;
            if (!color && clear)
                continue;
            pixels[x] = palette_pixel(ws, vm, palette, color) | flag;
        }
    }
}

static void draw_sprites(const Ws *ws, unsigned vm, unsigned line, const Palette *mono, Pixel pixels[WS_WIDTH])
{
    const uint8_t *io = ws->display;
    const uint8_t *table = ws->sprites;
    unsigned index = io[5] & 127;
    unsigned count = io[6];
    unsigned visible = 0;
    bool within_y = line >= io[0x0d] && line <= io[0x0f];

    if (count > 128)
        count = 128;
    for (; count && visible < 32; --count, ++index) {
        const uint8_t *entry = table + (index & 127) * 4;   /* sprite 0 follows 127 */
        unsigned row = (line - entry[2]) & 255;
        if (row >= 8)
            continue;
        ++visible;

        unsigned attr = entry[0] | (entry[1] << 8);
        unsigned palette = 8 + ((attr >> 9) & 7);
        const bool clear = (vm & 2) || (palette & 4);
        uint32_t half[2];
        tile_row(ws, vm, attr, row, true, false, &half[0], &half[1]);
        if (clear && !(half[0] | half[1]))
            continue;
#if WS_ROW_SIMD
        if (entry[3] <= WS_WIDTH - 8 && !(io[0] & 8)) {
            const __m128i index = _mm_set_epi32(0, 0, (int)half[1], (int)half[0]);
            const __m128i old = _mm_loadu_si128((const __m128i *)(pixels + entry[3]));
            const __m128i under = _mm_and_si128(old, _mm_set1_epi16(SCREEN2_PIXEL));
            /* kept: a dot a sprite already owns, Screen 2 above this one, colour 0 */
            __m128i keep = _mm_cmpeq_epi16(_mm_and_si128(old, _mm_set1_epi16(SPRITE_PIXEL)),
                                           _mm_set1_epi16(SPRITE_PIXEL));
            if (!(attr & 0x2000))
                keep = _mm_or_si128(keep, _mm_cmpeq_epi16(under, _mm_set1_epi16(SCREEN2_PIXEL)));
            if (clear)
                keep = _mm_or_si128(keep, row_blank(index));
            const __m128i drawn = _mm_or_si128(_mm_or_si128(row_colours(row_palette(ws, vm, mono, palette), index), under),
                                               _mm_set1_epi16(SPRITE_PIXEL));
            _mm_storeu_si128((__m128i *)(pixels + entry[3]), row_select(keep, old, drawn));
            continue;
        }
#else
        (void)mono;
#endif
        for (unsigned col = 0; col < 8; ++col) {
            unsigned x = (entry[3] + col) & 255;
            if (x >= WS_WIDTH || (pixels[x] & SPRITE_PIXEL))
                continue;
            if (io[0] & 8) {
                bool inside = within_y && x >= io[0x0c] && x <= io[0x0e];
                if (inside == ((attr & 0x1000) != 0))
                    continue;
            }

            unsigned color = (half[col >> 2] >> ((col & 3) * 8)) & 15;
            if (!color && clear)
                continue;
            // The first sprite both opaque and not hidden by Screen 2 wins: a
            // hidden one leaves the dot to a later sprite above Screen 2.
            if (!(attr & 0x2000) && (pixels[x] & SCREEN2_PIXEL))
                continue;
            pixels[x] = palette_pixel(ws, vm, palette, color) | (pixels[x] & SCREEN2_PIXEL) | SPRITE_PIXEL;
        }
    }
}

static void render(const Ws *ws, unsigned line, Pixel pixels[WS_WIDTH])
{
    const unsigned vm = mode(ws);
#if WS_ENABLE_COLOR
    Pixel background = vm ? palette_pixel(ws, vm, ws->display[1] >> 4, ws->display[1] & 15)
                                : darkness(ws, ws->display[1] & 7);
    for (unsigned x = 0; x < WS_WIDTH; ++x)
        pixels[x] = background;
#else
    memset(pixels, darkness(ws, ws->display[1] & 7), WS_WIDTH);
#endif
    if (line < WS_HEIGHT && !(ws->display[0x1a] & 1) && (ws->display[0] & 7)) {
        const Palette *mono = NULL;
#if WS_ROW_SIMD
        Palette palettes[16];
        if (!vm) {
            mono_palettes(ws, palettes);
            mono = palettes;
        }
#endif
        for (unsigned screen = 0; screen < 2; ++screen)
            if (ws->display[0] & (1u << screen)) {
#if WS_ROW_SIMD
                /* Specialize the tile loop once per layer, outside the hot path. */
                if (!vm)
                    draw_screen(ws, 0, screen, line, mono, pixels);
                else
#endif
                    draw_screen(ws, vm, screen, line, mono, pixels);
            }
        if (ws->display[0] & 4)
            draw_sprites(ws, vm, line, mono, pixels);
    }
}

#if WS_ENABLE_COLOR
void ws_render_line_rgb(const Ws *ws, unsigned line, uint16_t pixels[WS_WIDTH])
{
    render(ws, line, pixels);
    if (mode(ws))
        for (unsigned x = 0; x < WS_WIDTH; ++x)
            pixels[x] &= 0xfff;
    else
        for (unsigned x = 0; x < WS_WIDTH; ++x)
            pixels[x] = (15 - (pixels[x] & 15)) * 0x111;
}
#endif

void ws_render_line(const Ws *ws, unsigned line, uint8_t pixels[WS_WIDTH])
{
#if WS_ENABLE_COLOR
    uint16_t rgb[WS_WIDTH];
    ws_render_line_rgb(ws, line, rgb);
    for (unsigned x = 0; x < WS_WIDTH; ++x) {
        unsigned red = rgb[x] >> 8, green = (rgb[x] >> 4) & 15, blue = rgb[x] & 15;
        pixels[x] = (red * 77 + green * 150 + blue * 29) * 17 / 256;
    }
#else
    render(ws, line, pixels);
    for (unsigned x = 0; x < WS_WIDTH; ++x)
        pixels[x] = 255 - 17 * (pixels[x] & 15);
#endif
}


static void tick_timer(Ws *ws, unsigned timer, unsigned irq)
{
    unsigned control = ws->timer_control >> (timer * 2);
    // BizHawk's core only counts enabled timers and raises the interrupt when the
    // count reaches zero, reloading before the handler can observe the count.
    if ((control & 1) && ws->timer_count[timer]) {
        if (--ws->timer_count[timer] == 0) {
            ws->irq_pending |= ws->irq_enable & irq;
            if (control & 2)
                ws->timer_count[timer] = ws->timer_reload[timer];
        }
    }
}

static void copy_sprites(Ws *ws, unsigned clock, unsigned clocks)
{
    unsigned base = (ws->display[4] & (mode(ws) ? 63 : 31)) << 9;
    memcpy(ws->sprites + 2 * clock, ws->ram + base + 2 * clock, 2 * clocks);
}

// The default sink sees each completed visible line. BizHawk samples at
// line entry and counts a completed frame after executing line 144.
// Hardware transfers two OAM bytes per clock on line 144.
//
// BizHawk's core runs each line as execute(128) + execute(96), then bumps the
// visible line register, then execute(32). So port 02 already reads the next
// line — and the line-hit interrupt asserts — for the last 32 clocks of a
// line, not at the boundary. Measured against the Rockman & Forte TAS: its
// line-wait loops exit 32 clocks earlier there, which drifts a full frame
// every ~13000 frames if the register only moves at the boundary.
#ifdef __GNUC__
__attribute__((noinline))
#endif
static void video_events(Ws *ws, unsigned clocks, WsLineSink sink, void *context)
{
#if WS_ENABLE_BIZHAWK_TIMING
    bool bizhawk_timing = ws->bizhawk_timing;
#else
    const bool bizhawk_timing = false;
#endif
    unsigned until_line = 256 - ws->line_clock;
    if (bizhawk_timing && ws->line_clock < 224 && clocks >= until_line - 32) {
        unsigned head = until_line - 32;
        if (ws->uart_tx_clocks)
            ws_uart_clock(ws, head);
        if (ws->rtc.present || ws->rtc.delay)
            ws_rtc_clock(ws, head);
        ws_audio_clock(ws, head);
        clocks -= head;
        ws->line_clock += head;
        // The register bump BizHawk does before the line's final 32 clocks.
        ws->line_shown = ws->line_override ? ws->display[0x18]
                       : ws->line == ws->display[0x16] ? 0 : ws->line + 1;
        if (ws->line_shown == ws->display[3])
            ws->irq_pending |= ws->irq_enable & 0x10;
        until_line = 32;
    }
    while (clocks >= until_line) {
        if (ws->uart_tx_clocks)
            ws_uart_clock(ws, until_line);
        if (ws->rtc.present || ws->rtc.delay)
            ws_rtc_clock(ws, until_line);
        ws_audio_clock(ws, until_line);
        if (!bizhawk_timing && ws->line == WS_HEIGHT)
            copy_sprites(ws, ws->line_clock, until_line);
        clocks -= until_line;
        ws->line_clock = 0;
        if (bizhawk_timing) {
            if (ws->line == WS_HEIGHT)
                ++ws->frames;
        } else if (sink && ws->line < WS_HEIGHT) {
            sink(context, ws, ws->line);
        }
        if (ws->line_override) {
            ws->line = ws->display[0x18];
            ws->line_override = false;
        } else if (ws->line == ws->display[0x16]) {
            ws->line = 0;
        } else {
            ++ws->line;
        }
        ws->line_shown = ws->line;
        tick_timer(ws, 0, 0x80);
        // The line-hit interrupt moved to the register bump at clock 224 under
        // BizHawk timing; the boundary only asserts it on the default path.
        if (!bizhawk_timing && ws->line == ws->display[3])
            ws->irq_pending |= ws->irq_enable & 0x10;
        if (ws->line == (ws_legacy_cygne(ws) ? 0 : WS_HEIGHT))
            tick_timer(ws, 1, 0x20);
        if (ws->line == WS_HEIGHT) {
            if (!bizhawk_timing)
                ++ws->frames;
            ws->irq_pending |= ws->irq_enable & 0x40;
        }
        if (bizhawk_timing && ws->line == WS_HEIGHT - 2) {
            copy_sprites(ws, 0, 256);
        }
        if (bizhawk_timing && sink && ws->line < WS_HEIGHT)
            sink(context, ws, ws->line);
        until_line = 256;
    }
    if (ws->uart_tx_clocks)
        ws_uart_clock(ws, clocks);
    if (ws->rtc.present || ws->rtc.delay)
        ws_rtc_clock(ws, clocks);
    ws_audio_clock(ws, clocks);
    if (!bizhawk_timing && ws->line == WS_HEIGHT && clocks)
        copy_sprites(ws, ws->line_clock, clocks);
    ws->line_clock += clocks;
}

void ws_video_clock(Ws *ws, unsigned clocks, WsLineSink sink, void *context)
{
    WS_STAT(ws_stats.clocks += clocks);
    // Most instructions end inside a line, with nothing but the audio to count.
    unsigned end = ws->line_clock + clocks;
    unsigned limit = 256;
#if WS_ENABLE_BIZHAWK_TIMING
    if (ws->bizhawk_timing && ws->line_clock < 224)
        limit = 224;
#endif
    if (end < limit && ws->line != WS_HEIGHT && !ws->uart_tx_clocks &&
        !ws->rtc.present && !ws->rtc.delay) {
        ws_audio_clock(ws, clocks);
        ws->line_clock = end;
        return;
    }
    video_events(ws, clocks, sink, context);
}
