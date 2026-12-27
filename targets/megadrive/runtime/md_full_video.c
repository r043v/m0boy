#include "md_full.h"
#include <stdint.h>
#include <string.h>
#if __has_include("md_config.h")
#include "md_config.h"
#endif
/* The ESP32 projects build the tile-column runs as Xtensa (md_video_asm.S,
 * two pixels per loaded pattern byte); everything else, and MD_VIDEO_ASM=0,
 * uses the C below.  md_span_selftest compares the two at boot. */
#ifndef MD_VIDEO_ASM
#define MD_VIDEO_ASM 0
#endif

/* A 64-bit little-endian host paints eight pixels in one word; the 32-bit
 * boards (and MD_VIDEO_SWAR=0) keep the per-pixel code. */
#ifndef MD_VIDEO_SWAR
#define MD_VIDEO_SWAR (!MD_VIDEO_ASM && UINTPTR_MAX > 0xffffffffu && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
#endif

#ifdef MD_VIDEO_CAPTURE
uint8_t md_vram_dirty[65536 >> 8];
void (*md_video_capture_hook)(const MdFull *m, unsigned line, const MdLineCtx *ctx); /* set by md_capture_attach */
#endif
#if MD_VIDEO_ASM
void md_span_run(uint8_t *dst, uint8_t *pri, const uint8_t *pat, unsigned pal, unsigned packed);
#endif

static uint16_t vram_word(const MdFull *m, unsigned a) {
    return (uint16_t)(m->vram[a & 0xffffu] << 8 | m->vram[(a + 1u) & 0xffffu]);
}
static int16_t vs_word(const uint8_t *vs, unsigned a) {
    a %= 80u;
    return (int16_t)(vs[a] << 8 | vs[(a + 1u) % 80u]);
}
#if !MD_VIDEO_SWAR
static unsigned pattern_pixel(const MdFull *m, unsigned tile, unsigned x, unsigned y) {
    unsigned a = (tile * 32u + y * 4u + (x >> 1)) & 0xffffu;
    return (x & 1u) ? m->vram[a] & 15u : m->vram[a] >> 4;
}
#endif
#if MD_VIDEO_SWAR
#define BYTES(v) ((uint64_t)(v) * 0x0101010101010101u)
/* 0xff in every byte of v that is not zero; bytes below 128. */
static inline uint64_t nonzero_bytes(uint64_t v) {
    return (((v + BYTES(0x7f)) & BYTES(0x80)) >> 7) * 0xffu;
}
/* The eight pixels of the four pattern bytes at p, left pixel in the low
 * byte, the palette added to the opaque ones; `flip`: right to left. */
static inline uint64_t tile_pixels(const uint8_t *p, unsigned pal, int flip) {
    uint32_t four;
    memcpy(&four, p, sizeof four);
    uint64_t w = four;
    w = (w | w << 16) & 0x0000ffff0000ffffu;
    w = (w | w << 8) & 0x00ff00ff00ff00ffu;
    uint64_t v = ((w >> 4) & 0x000f000f000f000fu) | ((w << 8) & 0x0f000f000f000f00u);
    v |= BYTES(pal) & nonzero_bytes(v);
    return flip ? __builtin_bswap64(v) : v;
}
#endif

/* Sprites of line y into idx/pri (0 = none), first in link order wins.
 * Per line at most 20 sprites and 320 pixels in H40 (16 and 256 in H32);
 * a sprite at x = 0 masks the later ones once a sprite with x != 0 is on the line. */
static void sprite_line(const MdFull *m, const uint16_t *reg, unsigned y, unsigned width,
                        uint8_t *idx, uint8_t *pri) {
    /* interlace mode 2: 8x16 cells of 64 bytes, a 10-bit Y from line 256; `y` is then the doubled line */
    const unsigned im2 = (reg[12] & 6u) == 6u, ch = im2 ? 4u : 3u, chmask = im2 ? 15u : 7u;
    const unsigned ymask = im2 ? 0x3ffu : 0x1ffu, yorg = im2 ? 256u : 128u;
    const unsigned namemask = im2 ? 0x3ffu : 0x7ffu;
    const unsigned base = (reg[5] & (width == 320u ? 0x7eu : 0x7fu)) << 9;
    const unsigned max_sprites = width == 320u ? 80u : 64u, line_sprites = width == 320u ? 20u : 16u;
    unsigned link = 0, found = 0, pixels = 0;
    int masked = 0, shown = 0;
    for (unsigned i = 0; i < max_sprites; ++i) {
        MD_PERF_ADD(m, p_sat);
        const unsigned a = base + link * 8u;
        const unsigned sy = vram_word(m, a) & ymask, shape = vram_word(m, a + 2u);
        const unsigned tile = vram_word(m, a + 4u), sx = vram_word(m, a + 6u) & 0x1ffu;
        const unsigned w = (((shape >> 10) & 3u) + 1u) * 8u, h = (((shape >> 8) & 3u) + 1u) << ch;
        const int dy = (int)y - (int)sy + (int)yorg;
        if (dy >= 0 && (unsigned)dy < h) {
            if (++found > line_sprites) break;
            if (sx == 0u && shown) masked = 1;
            if (sx != 0u) shown = 1;
#if MD_VIDEO_SWAR
            /* cell by cell: widths and the line budget are multiples of 8; idx and
             * pri have 8 spare bytes on both sides, pri is 0xff or 0 */
            const unsigned row = tile & 0x1000u ? h - 1u - (unsigned)dy : (unsigned)dy;
            for (unsigned dx = 0; dx < w && !masked; dx += 8) {
                if ((pixels += 8) > width) break;
                const int x = (int)sx - 128 + (int)dx;
                if (x <= -8 || x >= (int)width) continue;
                const unsigned cell = (tile & 0x0800u ? w - 8u - dx : dx) >> 3;
                const unsigned pattern = (tile & namemask) + cell * (h >> ch) + (row >> ch);
                uint64_t px = tile_pixels(m->vram + (((pattern & namemask) << (ch + 2u)) | ((row & chmask) << 2)),
                                          (tile >> 9) & 0x30u, !!(tile & 0x0800u));
                uint64_t under, under_pri;
                memcpy(&under, idx + x, 8);
                memcpy(&under_pri, pri + x, 8);
                const uint64_t put = nonzero_bytes(px) & ~nonzero_bytes(under);
                under |= px & put;
                under_pri |= tile & 0x8000u ? put : 0;
                memcpy(idx + x, &under, 8);
                memcpy(pri + x, &under_pri, 8);
#if defined(MD_PERF)
                for (int i = 0; i < 8; ++i)
                    if (x + i >= 0 && x + i < (int)width && (put >> (8 * i) & 1u)) MD_PERF_ADD(m, p_sprite_px);
#endif
            }
#else
            for (unsigned dx = 0; dx < w && !masked; ++dx) {
                if (++pixels > width) break;
                const int x = (int)sx - 128 + (int)dx;
                if (x < 0 || x >= (int)width || idx[x]) continue;
                const unsigned col = tile & 0x0800u ? w - 1u - dx : dx;
                const unsigned row = tile & 0x1000u ? h - 1u - (unsigned)dy : (unsigned)dy;
                const unsigned pattern = (tile & namemask) + (col >> 3) * (h >> ch) + (row >> ch);
                const unsigned nibble = pattern_pixel(m, (pattern & namemask) << (ch - 3u), col & 7u, row & chmask);
                if (nibble) { idx[x] = (uint8_t)(((tile >> 9) & 0x30u) | nibble); pri[x] = !!(tile & 0x8000u); MD_PERF_ADD(m, p_sprite_px); }
            }
#endif
            if (masked || pixels > width) break;
        }
        link = shape & 0x7fu;
        if (!link) break;
    }
}

#if MD_VIDEO_SWAR
/* Eight pixels of a plane from column px0 of pattern row py: the end of one
 * tile and the start of the next.  *prio: 0xff under the high-priority ones. */
static inline const uint8_t *pattern_row(const MdFull *m, unsigned entry, unsigned py, unsigned ch) {
    const unsigned chmask = (1u << ch) - 1u, namemask = ch == 4u ? 0x3ffu : 0x7ffu;
    const unsigned row = entry & 0x1000u ? chmask - (py & chmask) : py & chmask;
    return m->vram + (((entry & namemask) << (ch + 2u)) | (row << 2));
}
/* `line`: the name table row the pixels come from; ch: 3, or 4 for the 8x16 cells of interlace mode 2 */
static inline uint64_t plane_eight(const MdFull *m, unsigned line, unsigned mask_x,
                                   unsigned px0, unsigned py, unsigned ch, uint64_t *prio) {
    const unsigned skip = px0 & 7u;
    MD_PERF_ADD(m, p_span);
    const unsigned e = vram_word(m, line + ((px0 >> 3) << 1));
    uint64_t v = tile_pixels(pattern_row(m, e, py, ch), (e >> 9) & 0x30u, !!(e & 0x0800u));
    uint64_t pr = e & 0x8000u ? ~(uint64_t)0 : 0;
    if (skip) {
        MD_PERF_ADD(m, p_span);
        const unsigned next = (px0 + 8u - skip) & mask_x;
        const unsigned f = vram_word(m, line + ((next >> 3) << 1));
        const uint64_t u = tile_pixels(pattern_row(m, f, py, ch), (f >> 9) & 0x30u, !!(f & 0x0800u));
        const unsigned cut = skip * 8u;
        v = v >> cut | u << (64u - cut);
        pr = pr >> cut | (f & 0x8000u ? ~(uint64_t)0 << (64u - cut) : 0);
    }
    *prio = pr;
    return v;
}
#endif

#if !MD_VIDEO_SWAR
/* One run inside a tile column: `n` pixels of pattern row `row` of tile
 * `entry`, pattern columns from `col0` stepping in `dir` (1, or -1 when
 * the tile is H-flipped).  Writes the palette indices (0 = transparent)
 * and, when `pri` is set, the tile's priority bit under them.  The run is
 * split by the callers so the columns never wrap inside the tile. */
static void span_pixels_c(const MdFull *m, const uint8_t *p, unsigned entry,
                          unsigned col0, int dir, unsigned n, uint8_t *dst, uint8_t *pri) {
    MD_PERF_ADD(m, p_span);
    (void)m;
    const unsigned pal = (entry >> 9) & 0x30u;
    const uint8_t pr = (uint8_t)(entry >> 15);
    unsigned col = col0;
    for (unsigned i = 0; i < n; ++i) {
        const unsigned nib = (col & 1u) ? p[col >> 1] & 15u : p[col >> 1] >> 4;
        dst[i] = (uint8_t)(nib ? pal | nib : 0);
        if (pri) pri[i] = pr;
        col = dir > 0 ? (col + 1u) & 7u : (col - 1u) & 7u;
    }
}

#if MD_VIDEO_ASM
/* the Xtensa kernel of md_video_asm.S, same run (the callers only make
 * runs that stay inside the tile) */
static void span_pixels(const MdFull *m, const uint8_t *p, unsigned entry,
                        unsigned col0, int dir, unsigned n, uint8_t *dst, uint8_t *pri) {
    MD_PERF_ADD(m, p_span);
    md_span_run(dst, pri, p,
                (entry >> 9) & 0x30u,
                (col0 & 7u) | (unsigned)(dir < 0) << 4 | (entry >> 10 & 0x20u) | n << 8);
}
#else
#define span_pixels span_pixels_c
#endif

#if MD_VIDEO_ASM
/* Deterministic runs through the C and the Xtensa paths; returns the
 * number of differing pixels (0 = the kernel matches). */
int md_span_selftest(MdFull *scratch) {
    uint8_t a[8], pa[8], b[8], pb[8];
    unsigned bad = 0;
    MdFull *const m = scratch; /* the machine is far too big for the task's stack */
    memset(m, 0, sizeof *m);
    for (unsigned seed = 0; seed < 64u; ++seed) {
        for (unsigned i = 0; i < 8; ++i) m->vram[8u * 32u + i] = (uint8_t)(seed * 37u + i * 29u);
        for (unsigned pal = 0; pal <= 0x30u; pal += 0x10u)
            for (unsigned pr = 0; pr <= 1u; ++pr)
                for (unsigned col = 0; col < 8u; ++col)
                    for (unsigned n = 1; n <= 8u; ++n)
                        for (unsigned dir = 0; dir <= 1u; ++dir) {
                            /* both run shapes the renderer may ask for */
                            if (dir == 0u && col + n > 8u) continue;
                            if (dir == 1u && n > col + 1u) continue;
                            const unsigned entry = 8u | (dir ? 0x0800u : 0u) |
                                pal << 9 | pr << 15;
                            span_pixels_c(m, m->vram + 8u * 32u, entry, col, dir ? -1 : 1, n, a, pa);
                            md_span_run(b, pb, m->vram + 8u * 32u, pal,
                                        col | dir << 4 | pr << 5 | n << 8);
                            for (unsigned i = 0; i < n; ++i)
                                if (a[i] != b[i] || pa[i] != pb[i]) ++bad;
                        }
    }
    return (int)bad;
}
#endif

/* The pattern row of `entry` that scanline `py` shows (V flip and the 8x16 cells of interlace mode 2 included). */
static const uint8_t *entry_row(const MdFull *m, unsigned entry, unsigned py, unsigned ch) {
    const unsigned chmask = (1u << ch) - 1u, namemask = ch == 4u ? 0x3ffu : 0x7ffu;
    const unsigned row = entry & 0x1000u ? chmask - (py & chmask) : py & chmask;
    return m->vram + (((entry & namemask) << (ch + 2u)) | (row << 2));
}
/* An H-flipped tile reads its pattern columns the other way. */
static int entry_dir(unsigned entry) {
    return entry & 0x0800u ? -1 : 1;
}
static unsigned entry_col0(unsigned entry, unsigned px) {
    return entry & 0x0800u ? 7u - (px & 7u) : px & 7u;
}
#endif

/* Shadow/highlight (register 12 bit 3; Genesis Technical Overview 11 and genvdp 16): the priority bit of either
 * plane tile lights the pixel, else it is at half intensity; sprites of high priority and colour 14 of palettes
 * 0-2 stay normal; sprite colours $3E (highlight) and $3F (shadow) are not drawn and act on what is below.
 * The result is the palette index with the intensity in bits 6-7 (0 normal, 1 shadow, 2 highlight). */
static inline unsigned sh_pixel(unsigned a, unsigned ap, unsigned b, unsigned bp, unsigned s, unsigned sp,
                                unsigned backdrop) {
    const unsigned lit = ap | bp;
    unsigned under = backdrop;
    if (b && !bp) under = b;
    if (a && !ap) under = a;
    if (b && bp) under = b;
    if (a && ap) under = a;
    if (s && (sp || (!(a && ap) && !(b && bp)))) {
        if (s == 0x3eu) return under | (lit ? 0x80u : 0u);
        if (s == 0x3fu) return under | 0x40u;
        return s | (sp || lit || (s & 15u) == 14u ? 0u : 0x40u);
    }
    return under | (lit ? 0u : 0x40u);
}

/* The line's palette indices, one per column.  Same layering as the pixel
 * reference this replaces (window over plane A where in_h or in_v holds,
 * B under A, sprites on top, high priority over low).  The registers and
 * VSRAM come in as parameters: the caller passes the machine's, or a
 * captured MdLineCtx's (the second-core render, one batch behind) — VRAM
 * is always read through `m`, live. */
static void render_indices(const MdFull *m, const uint16_t *reg, const uint8_t *vs,
                           unsigned y, unsigned field, uint8_t *idx) {
    const unsigned width = reg[12] & 1u ? 320u : 256u;
    const unsigned backdrop = reg[7] & 63u;
    if (!(reg[1] & 0x40u)) { memset(idx, (int)backdrop, 320); return; }

#if MD_VIDEO_SWAR
    uint8_t spr_row[8 + 320 + 8], spr_pri_row[8 + 320 + 8];
    uint8_t *const spr = spr_row + 8, *const spr_pri = spr_pri_row + 8;
    memset(spr_row, 0, sizeof spr_row);
    memset(spr_pri_row, 0, sizeof spr_pri_row);
#else
    uint8_t spr[320], spr_pri[320];
    memset(spr, 0, sizeof spr);
    memset(spr_pri, 0, sizeof spr_pri);
#endif
    /* interlace mode 2 draws one of the two fields of the doubled picture: line `vline` of it, in 8x16 cells;
     * the H scroll table and the window edge stay per field line */
    const unsigned im2 = (reg[12] & 6u) == 6u, ch = im2 ? 4u : 3u;
    const unsigned vline = im2 ? 2u * y + field : y;
    const unsigned sh = reg[12] & 8u;
    sprite_line(m, reg, vline, width, spr, spr_pri);

    /* both planes: base, cell grid, H scroll of this line's row, and the
     * V scroll (one value, or one per 16-pixel column band) */
    const unsigned scroll_mode = reg[11] & 3u;
    /* mode 1 is not a valid setting: per line, over the first eight entries only (genvdp 13) */
    const unsigned hrow = scroll_mode == 3u ? y : scroll_mode == 2u ? y & ~7u : scroll_mode == 1u ? y & 7u : 0;
    const unsigned hbase = (reg[13] & 0x3fu) << 10;
    const int vs_columns = reg[11] & 4u;
    unsigned base[2], mask_x[2], mask_y[2], pw[2];
    int hs[2];
    int16_t vs_tab[2][20];
    for (unsigned p = 0; p < 2; ++p) {
        const unsigned wcode = reg[16] & 3u, hcode = (reg[16] >> 4) & 3u;
        /* width code 2 is invalid: the first row of the name table shows on every line */
        pw[p] = wcode == 3u ? 128u : wcode == 1u ? 64u : wcode == 2u ? 0u : 32u;
        const unsigned height = hcode == 3u ? 128u : hcode == 1u ? 64u : 32u;
        base[p] = p ? (reg[4] & 7u) << 13 : (reg[2] & 0x38u) << 10;
        mask_x[p] = (pw[p] ? pw[p] : 32u) * 8u - 1u;
        mask_y[p] = (height << ch) - 1u;
        hs[p] = (int)(int16_t)vram_word(m, hbase + hrow * 4u + p * 2u);
        for (unsigned b = 0; b < 20; ++b)
            vs_tab[p][b] = vs_columns ? vs_word(vs, b * 4u + p * 2u) : vs_word(vs, p * 2u);
    }

    /* window plane (registers 3, 17, 18): over A where in_h or in_v holds */
    const unsigned hreg = reg[17], vreg = reg[18];
    const unsigned hx = (hreg & 0x1fu) * 16u, vy = (vreg & 0x1fu) * 8u;
    const int window_line = vreg & 0x80u ? y >= vy : y < vy;
    const unsigned wbase = (reg[3] & (width == 320u ? 0x3cu : 0x3eu)) << 10;
    const unsigned wcells = width == 320u ? 64u : 32u;
    const unsigned wline = wbase + (((vline >> ch) * wcells) << 1);
    /* With the window on the left and plane A scrolled off a 16-pixel boundary, the column of A after the window
     * takes its names from the next one (genvdp 17 reg $11; Technical Overview, window priority). */
    const unsigned bug_x = !(hreg & 0x80u) && hx && (hs[0] & 15) ? hx : 0x10000u;

#if MD_VIDEO_SWAR
    for (unsigned x0 = 0; x0 < width; x0 += 8u) {
        const unsigned band = x0 >> 4;
        uint64_t a, b, ap, bp, s, sp;
        const unsigned pyb = (vline + (unsigned)(int16_t)vs_tab[1][band]) & mask_y[1];
        b = plane_eight(m, base[1] + (((pyb >> ch) * pw[1]) << 1), mask_x[1],
                        (unsigned)(x0 - hs[1]) & mask_x[1], pyb, ch, &bp);
        if (window_line || (hreg & 0x80u ? x0 >= hx : x0 < hx))
            a = plane_eight(m, wline, ~0u, x0, vline, ch, &ap); /* x0 is a tile boundary: one tile */
        else {
            const unsigned pya = (vline + (unsigned)(int16_t)vs_tab[0][band]) & mask_y[0];
            const unsigned ahead = x0 - bug_x < 16u ? 16u : 0u;
            a = plane_eight(m, base[0] + (((pya >> ch) * pw[0]) << 1), mask_x[0],
                            (unsigned)(x0 - hs[0] + ahead) & mask_x[0], pya, ch, &ap);
        }
        memcpy(&s, spr + x0, 8);
        memcpy(&sp, spr_pri + x0, 8);
        if (sh) {
            for (unsigned i = 0; i < 8u; ++i)
                idx[x0 + i] = (uint8_t)sh_pixel(a >> 8 * i & 255u, ap >> 8 * i & 1u, b >> 8 * i & 255u,
                                                bp >> 8 * i & 1u, s >> 8 * i & 255u, sp >> 8 * i & 1u, backdrop);
            continue;
        }
        const uint64_t na = nonzero_bytes(a), nb = nonzero_bytes(b), ns = nonzero_bytes(s);
        /* back to front: B, A, sprites of low priority, then of high */
        uint64_t v = BYTES(backdrop), put;
        put = nb & ~bp; v = (v & ~put) | (b & put);
        put = na & ~ap; v = (v & ~put) | (a & put);
        put = ns & ~sp; v = (v & ~put) | (s & put);
        put = nb & bp;  v = (v & ~put) | (b & put);
        put = na & ap;  v = (v & ~put) | (a & put);
        put = ns & sp;  v = (v & ~put) | (s & put);
        memcpy(idx + x0, &v, 8);
    }
    if (width < 320u) memset(idx + width, (int)backdrop, 320u - width);
#else
    for (unsigned x0 = 0; x0 < 320u; x0 += 8u) {
        uint8_t a[8] = {0}, b[8] = {0}, a_pri[8] = {0}, b_pri[8] = {0};
        const unsigned band = x0 >> 4;
        /* plane B */
        {
            const unsigned px0 = (unsigned)(x0 - hs[1]) & mask_x[1];
            const unsigned py = (vline + (unsigned)(int16_t)vs_tab[1][band]) & mask_y[1];
            const unsigned head = (8u - (px0 & 7u)) & 7u;
            const unsigned row = base[1] + (((py >> ch) * pw[1]) << 1);
            const unsigned e = vram_word(m, row + ((px0 >> 3) << 1));
            span_pixels(m, entry_row(m, e, py, ch), e, entry_col0(e, px0), entry_dir(e), head, b, b_pri);
            if (head < 8u) {
                const unsigned px1 = (px0 + head) & mask_x[1];
                const unsigned e1 = vram_word(m, row + ((px1 >> 3) << 1));
                span_pixels(m, entry_row(m, e1, py, ch), e1, entry_col0(e1, px1), entry_dir(e1),
                            8u - head, b + head, b_pri + head);
            }
        }
        /* plane A, or the window over it */
        if (window_line || (hreg & 0x80u ? x0 >= hx : x0 < hx)) {
            const unsigned e = vram_word(m, wline + ((x0 >> 3) << 1));
            span_pixels(m, entry_row(m, e, vline, ch), e, entry_col0(e, x0), entry_dir(e), 8, a, a_pri);
        } else {
            const unsigned ahead = x0 - bug_x < 16u ? 16u : 0u;
            const unsigned px0 = (unsigned)(x0 - hs[0] + ahead) & mask_x[0];
            const unsigned py = (vline + (unsigned)(int16_t)vs_tab[0][band]) & mask_y[0];
            const unsigned head = (8u - (px0 & 7u)) & 7u;
            const unsigned row = base[0] + (((py >> ch) * pw[0]) << 1);
            const unsigned e = vram_word(m, row + ((px0 >> 3) << 1));
            span_pixels(m, entry_row(m, e, py, ch), e, entry_col0(e, px0), entry_dir(e), head, a, a_pri);
            if (head < 8u) {
                const unsigned px1 = (px0 + head) & mask_x[0];
                const unsigned e1 = vram_word(m, row + ((px1 >> 3) << 1));
                span_pixels(m, entry_row(m, e1, py, ch), e1, entry_col0(e1, px1), entry_dir(e1),
                            8u - head, a + head, a_pri + head);
            }
        }
        for (unsigned i = 0; i < 8u; ++i) {
            const unsigned x = x0 + i;
            unsigned index = backdrop;
            if (x < width) {
                const unsigned s = spr[x], ps = spr_pri[x];
                if (sh) { idx[x] = (uint8_t)sh_pixel(a[i], a_pri[i], b[i], b_pri[i], s, ps, backdrop); continue; }
                if (b[i] && !b_pri[i]) index = b[i];
                if (a[i] && !a_pri[i]) index = a[i];
                if (s && !ps) index = s;
                if (b[i] && b_pri[i]) index = b[i];
                if (a[i] && a_pri[i]) index = a[i];
                if (s && ps) index = s;
            }
            idx[x] = (uint8_t)index;
        }
    }
#endif
}

void md_full_line_ctx(const MdFull *m, MdLineCtx *c) {
    memcpy(c->reg, m->vdp_reg, sizeof c->reg);
    c->reg[12] = (uint16_t)((c->reg[12] & 255u) | (m->frames & 1u) << 8); /* the field being drawn */
    memcpy(c->vsram, m->vsram, sizeof c->vsram);
    memcpy(c->cram, m->cram_565, sizeof c->cram);
    memcpy(c->cram_raw, m->cram, sizeof c->cram_raw);
}

/* Half intensity, and half plus half: the two other ladders of shadow/highlight mode. */
static inline uint32_t shade32(uint32_t c, unsigned shade) {
    if (!shade) return c;
    c = (c >> 1) & 0x7f7f7fu;
    return 0xff000000u | c | (shade == 2u ? 0x808080u : 0u);
}
static inline uint16_t shade565(uint16_t c, unsigned shade) {
    if (!shade) return c;
    c = (uint16_t)((c >> 1) & 0x7befu);
    return (uint16_t)(c | (shade == 2u ? 0x8410u : 0u));
}

void md_full_render_line(const MdFull *m, unsigned y, uint32_t *row) {
    uint8_t idx[320];
    render_indices(m, m->vdp_reg, m->vsram, y, m->frames & 1u, idx);
    for (unsigned x = 0; x < 320; ++x) row[x] = shade32(m->cram_argb[idx[x] & 63u], idx[x] >> 6);
}

void md_full_render_line565(const MdFull *m, unsigned y, uint16_t *row) {
    uint8_t idx[320];
    render_indices(m, m->vdp_reg, m->vsram, y, m->frames & 1u, idx);
    for (unsigned x = 0; x < 320; ++x) row[x] = shade565(m->cram_565[idx[x] & 63u], idx[x] >> 6);
}

void md_full_render_line565_ctx(const MdFull *m, const MdLineCtx *c, unsigned y, uint16_t *row) {
    uint8_t idx[320];
    render_indices(m, c->reg, c->vsram, y, (c->reg[12] >> 8) & 1u, idx);
    for (unsigned x = 0; x < 320; ++x) row[x] = shade565(c->cram[idx[x] & 63u], idx[x] >> 6);
}

void md_full_render(const MdFull *m, uint32_t *pixels, unsigned stride) {
    const unsigned rows = md_active_lines(m) < md_screen_rows(m) ? md_active_lines(m) : md_screen_rows(m);
    for (unsigned y = 0; y < rows; ++y) md_full_render_line(m, y, pixels + y * stride);
}
