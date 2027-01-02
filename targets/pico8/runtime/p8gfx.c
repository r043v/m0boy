/* PICO-8 drawing: shapes, sprites, map, textured lines, text, and the frame
 * input state.  Written from the public PICO-8 manual and wiki; no emulator
 * source was used.  The screen is 4 bits per pixel, left pixel in the low
 * nibble, as the sprite sheet of the cartridge is. */
#include "p8gfx.h"
#include "p8rt.h"
#include "p8_font.h"
#include <string.h>

P8Gfx p8g;
uint8_t p8_screen[(P8_W * P8_H) / 2] __attribute__((aligned(4)));
volatile uint8_t p8_screen_busy;
uint16_t p8_buttons, p8_btnp;
uint32_t p8_frames;
unsigned p8_fps = 30;
static uint32_t held[6]; /* frames each button has been down */

const uint32_t p8_palette_rgb[16] = {
    0x000000, 0x1d2b53, 0x7e2553, 0x008751, 0xab5236, 0x5f574f, 0xc2c3c7, 0xfff1e8,
    0xff004d, 0xffa300, 0xffec27, 0x00e436, 0x29adff, 0x83769c, 0xff77a8, 0xffccaa,
};

/* ---- cartridge memory ---- */

static inline unsigned cart_u8(unsigned a) { return p8_rom_u8(&p8_cart[a]); }

int p8_gfx_sget(int x, int y)
{
    if ((unsigned)x >= 128u || (unsigned)y >= 128u) return 0;
    return cart_u8((unsigned)y * 64u + ((unsigned)x >> 1)) >> ((x & 1) * 4) & 15;
}

/* rows 32 to 63 of the map share the lower half of the sprite sheet */
static inline int map_address(int x, int y)
{
    if ((unsigned)x >= 128u || (unsigned)y >= 64u) return -1;
    return y < 32 ? 0x2000 + y * 128 + x : 0x1000 + (y - 32) * 128 + x;
}

int p8_gfx_mget(int x, int y)
{
    const int a = map_address(x, y);
    return a < 0 ? 0 : (int)cart_u8((unsigned)a);
}

int p8_gfx_fget(int n)
{
    return (unsigned)n < 256u ? (int)cart_u8(0x3000u + (unsigned)n) : 0;
}

void p8_gfx_sset(int x, int y, int colour)
{
#ifdef P8_CART_WRITABLE
    if ((unsigned)x >= 128u || (unsigned)y >= 128u) return;
    uint8_t *const p = &p8_cart[y * 64 + (x >> 1)];
    const int shift = (x & 1) * 4;
    *p = (uint8_t)((*p & ~(15 << shift)) | (colour & 15) << shift);
#else
    (void)x; (void)y; (void)colour;
#endif
}

void p8_gfx_mset(int celx, int cely, int tile)
{
#ifdef P8_CART_WRITABLE
    const int a = map_address(celx, cely);
    if (a >= 0) p8_cart[a] = (uint8_t)tile;
#else
    (void)celx; (void)cely; (void)tile;
#endif
}

void p8_gfx_fset(int n, int bit, int value)
{
#ifdef P8_CART_WRITABLE
    if ((unsigned)n >= 256u || bit > 7) return;
    uint8_t *const p = &p8_cart[0x3000 + n];
    if (bit < 0) *p = (uint8_t)value;
    else *p = (uint8_t)(value ? *p | 1 << bit : *p & ~(1 << bit));
#else
    (void)n; (void)bit; (void)value;
#endif
}

/* ---- state ---- */

void p8_gfx_pal_changed(void)
{
    int simple = p8g.pal_draw[0] == 0x10;
    for (int i = 1; i < 16; i++) simple &= p8g.pal_draw[i] == i;
    p8g.pal_simple = (uint8_t)simple;
}

void p8_gfx_reset(void)
{
    memset(&p8g, 0, sizeof p8g);
    p8g.clip_x1 = P8_W;
    p8g.clip_y1 = P8_H;
    p8g.pen = 6;
    p8g.tline_precision = 13;
    for (int i = 0; i < 16; i++) p8g.pal_draw[i] = p8g.pal_screen[i] = (uint8_t)i;
    p8g.pal_draw[0] = 0x10;
    p8_gfx_pal_changed();
}

#if defined(__GNUC__)
typedef uint32_t __attribute__((may_alias)) Word;
#else
typedef uint32_t Word;
#endif

/* Sets `n` screen bytes, by words once aligned: the C library of a small
 * target fills byte by byte, and fills are most of what games draw. */
#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("no-tree-loop-distribute-patterns"))) /* no call back to memset */
#endif
static void fill(uint8_t *p, unsigned byte, size_t n)
{
    while (n && ((uintptr_t)p & 3u)) *p++ = (uint8_t)byte, n--;
    const Word word = byte * 0x01010101u;
    Word *w = (Word *)(void *)p;
    for (; n >= 16; n -= 16, w += 4) w[0] = word, w[1] = word, w[2] = word, w[3] = word;
    for (; n >= 4; n -= 4) *w++ = word;
    p = (uint8_t *)w;
    while (n--) *p++ = (uint8_t)byte;
}

void p8_gfx_cls(int color)
{
    P8_SCREEN_WRITE();
    fill(p8_screen, (unsigned)(color & 15) * 0x11u, sizeof p8_screen);
    p8g.cur_x = p8g.cur_y = p8g.margin = 0;
    p8g.clip_x0 = p8g.clip_y0 = 0;
    p8g.clip_x1 = P8_W;
    p8g.clip_y1 = P8_H;
}

/* ---- pixels and spans (screen coordinates) ---- */

static inline void store(int x, int y, unsigned c)
{
    uint8_t *const p = &p8_screen[y * 64 + (x >> 1)];
    *p = (uint8_t)(x & 1 ? (*p & 0x0f) | c << 4 : (*p & 0xf0) | c);
}

/* a pixel of a shape: clip, fill pattern, draw palette */
static void dot(int x, int y, int col)
{
    if (x < p8g.clip_x0 || x >= p8g.clip_x1 || y < p8g.clip_y0 || y >= p8g.clip_y1) return;
    unsigned c = (unsigned)col & 15u;
    if (p8g.fillp >> (15 - (x & 3) - 4 * (y & 3)) & 1) {
        if (p8g.fillp_clear) return;
        c = (unsigned)col >> 4 & 15u;
    }
    store(x, y, p8g.pal_draw[c] & 15u);
}

/* x0..x1 inclusive */
static void span(int x0, int x1, int y, int col)
{
    if (y < p8g.clip_y0 || y >= p8g.clip_y1) return;
    if (x0 < p8g.clip_x0) x0 = p8g.clip_x0;
    if (x1 >= p8g.clip_x1) x1 = p8g.clip_x1 - 1;
    if (x0 > x1) return;
    if ((p8g.fillp >> (12 - 4 * (y & 3)) & 15) != 0) {
        for (int x = x0; x <= x1; x++) dot(x, y, col);
        return;
    }
    const unsigned c = p8g.pal_draw[col & 15] & 15u;
    if (x0 & 1) store(x0++, y, c);
    if (x0 > x1) return;
    if (!(x1 & 1)) store(x1--, y, c);
    if (x0 <= x1) fill(&p8_screen[y * 64 + (x0 >> 1)], c * 0x11u, (size_t)(x1 - x0 + 1) >> 1);
}

static void column(int x, int y0, int y1, int col)
{
    if (x < p8g.clip_x0 || x >= p8g.clip_x1) return;
    if (y0 < p8g.clip_y0) y0 = p8g.clip_y0;
    if (y1 >= p8g.clip_y1) y1 = p8g.clip_y1 - 1;
    for (int y = y0; y <= y1; y++) dot(x, y, col);
}

/* ---- shapes (map coordinates: the camera applies) ---- */

void p8_gfx_pset(int x, int y, int col)
{
    P8_SCREEN_WRITE();
    dot(x - p8g.cam_x, y - p8g.cam_y, col);
}

int p8_gfx_pget(int x, int y)
{
    x -= p8g.cam_x;
    y -= p8g.cam_y;
    if ((unsigned)x >= P8_W || (unsigned)y >= P8_H) return 0;
    return p8_screen[y * 64 + (x >> 1)] >> ((x & 1) * 4) & 15;
}

static int iabs(int v) { return v < 0 ? -v : v; }

/* Bresenham from the first point: one pixel per step of the longer axis, the
 * other coordinate rounded, halves away from the start. */
void p8_gfx_line(int x0, int y0, int x1, int y1, int col)
{
    P8_SCREEN_WRITE();
    x0 -= p8g.cam_x; x1 -= p8g.cam_x;
    y0 -= p8g.cam_y; y1 -= p8g.cam_y;
    const int dx = x1 - x0, dy = y1 - y0;
    if (dy == 0) { span(x0 < x1 ? x0 : x1, x0 < x1 ? x1 : x0, y0, col); return; }
    if (dx == 0) { column(x0, y0 < y1 ? y0 : y1, y0 < y1 ? y1 : y0, col); return; }
    const int flat = iabs(dx) >= iabs(dy);
    const int length = flat ? iabs(dx) : iabs(dy), rise = flat ? iabs(dy) : iabs(dx);
    const int major = (flat ? dx : dy) < 0 ? -1 : 1, minor = (flat ? dy : dx) < 0 ? -1 : 1;
    int a = flat ? x0 : y0, b = flat ? y0 : x0, error = length;
    for (int i = 0; i <= length; i++, a += major) {
        dot(flat ? a : b, flat ? b : a, col);
        error += 2 * rise;
        if (error >= 2 * length) { error -= 2 * length; b += minor; }
    }
}

void p8_gfx_rect(int x0, int y0, int x1, int y1, int col, int fill)
{
    P8_SCREEN_WRITE();
    x0 -= p8g.cam_x; x1 -= p8g.cam_x;
    y0 -= p8g.cam_y; y1 -= p8g.cam_y;
    if (x0 > x1) { const int t = x0; x0 = x1; x1 = t; }
    if (y0 > y1) { const int t = y0; y0 = y1; y1 = t; }
    if (fill) {
        const int first = y0 < p8g.clip_y0 ? p8g.clip_y0 : y0;
        const int last = y1 >= p8g.clip_y1 ? p8g.clip_y1 - 1 : y1;
        for (int y = first; y <= last; y++) span(x0, x1, y, col);
        return;
    }
    span(x0, x1, y0, col);
    span(x0, x1, y1, col);
    column(x0, y0 + 1, y1 - 1, col);
    column(x1, y0 + 1, y1 - 1, col);
}

/* ---- circles, ellipses, rounded corners ---- */

/* The integer circle of PICO-8, one octant: x and y from (r, 0) to the
 * diagonal. */
typedef struct { int x, y, error; } Octant;

static inline Octant octant(int r) { return (Octant){r, 0, -r - 1}; }

static inline void octant_step(Octant *o)
{
    o->y++;
    o->error += 2 * o->y + 1;
    if (o->error > 0) {
        o->x--;
        o->error -= 2 * o->x - 2;
    }
}

/* The four corners of a box whose quarter centres are (left, top) to
 * (right, bottom), at the offset (dx, dy). */
static void corners(int left, int right, int top, int bottom, int dx, int dy, int col, int fill)
{
    if (fill) {
        /* in a box two pixels wide the quarter centres cross over */
        const int a = left - dx, b = right + dx, lo = a < b ? a : b, hi = a < b ? b : a;
        span(lo, hi, top - dy, col);
        span(lo, hi, bottom + dy, col);
    } else {
        dot(left - dx, top - dy, col); dot(right + dx, top - dy, col);
        dot(left - dx, bottom + dy, col); dot(right + dx, bottom + dy, col);
    }
}

void p8_gfx_circ(int cx, int cy, int r, int col, int fill)
{
    if (r <= 0) return;
    P8_SCREEN_WRITE();
    cx -= p8g.cam_x;
    cy -= p8g.cam_y;
    for (Octant o = octant(r); o.y <= o.x; octant_step(&o)) {
        corners(cx, cx, cy, cy, o.x, o.y, col, fill);
        corners(cx, cx, cy, cy, o.y, o.x, col, fill);
    }
}

/* The ellipse of the box: the circle of the longer radius, scaled down along
 * the other axis. Of an odd width or height the last column or row is left. */
void p8_gfx_oval(int x0, int y0, int x1, int y1, int col, int fill)
{
    /* the corners are not sorted: an axis given backwards has a negative radius,
     * and the box only draws when the longer radius is positive */
    const int a = (x1 - x0) / 2, b = (y1 - y0) / 2, r = a > b ? a : b;
    if (r <= 0) return;
    P8_SCREEN_WRITE();
    /* the centre is rounded on the map, before the camera */
    const int cx = (x0 + x1) / 2 - p8g.cam_x, cy = (y0 + y1) / 2 - p8g.cam_y;
    for (Octant o = octant(r); o.y <= o.x; octant_step(&o)) {
        const int xa = o.x * a / r, ya = o.y * b / r;
        const int xb = o.y * a / r, yb = o.x * b / r;
        if (!fill || xa >= 0) corners(cx, cx, cy, cy, xa, ya, col, fill);
        if (!fill || xb >= 0) corners(cx, cx, cy, cy, xb, yb, col, fill);
    }
}

/* A rectangle whose corners are quarters of that circle. */
void p8_gfx_rrect(int x, int y, int w, int h, int r, int col, int fill)
{
    if (w <= 0 || h <= 0) return;
    P8_SCREEN_WRITE();
    x -= p8g.cam_x;
    y -= p8g.cam_y;
    const int most = (w < h ? w : h) / 2;
    if (r > most) r = most;
    if (r < 0) r = 0;
    const int left = x + r, right = x + w - 1 - r, top = y + r, bottom = y + h - 1 - r;
    if (fill) {
        for (int row = top; row <= bottom; row++) span(x, x + w - 1, row, col);
    } else {
        span(left, right, y, col);
        span(left, right, y + h - 1, col);
        column(x, top, bottom, col);
        column(x + w - 1, top, bottom, col);
    }
    for (Octant o = octant(r); r && o.y <= o.x; octant_step(&o)) {
        corners(left, right, top, bottom, o.x, o.y, col, fill);
        corners(left, right, top, bottom, o.y, o.x, col, fill);
    }
}

/* ---- sprites ---- */

/* Eight pixels of a row at once, as nibbles of a word: `value` holds their
 * colours and `t` has the low bit of each nibble that is drawn.  At an odd x
 * the last pixel goes to a fifth screen byte. */
static inline void put_row(int x, int y, uint32_t value, uint32_t t)
{
    const unsigned shift = (unsigned)(x & 1) * 4u;
    uint8_t *const d = &p8_screen[y * 64 + (x >> 1)];
    if (shift && t >> 28) /* the pixel pushed out of the word */
        d[4] = (uint8_t)((d[4] & 0xf0u) | value >> 28);
    uint32_t mask = (t * 15u) << shift;
    value <<= shift;
    if (mask == 0xffffffffu && !((uintptr_t)d & 3u)) {
        *(Word *)(void *)d = value;
        return;
    }
    for (uint8_t *o = d; mask; mask >>= 8, value >>= 8, o++) {
        const unsigned m = (unsigned)mask & 0xffu;
        if (m == 0xffu) *o = (uint8_t)value;
        else if (m) *o = (uint8_t)((*o & ~m) | ((unsigned)value & m));
    }
}

/* the low bit of each nibble of w that is not zero */
static inline uint32_t set_nibbles(uint32_t w)
{
    w |= w >> 1;
    return (w | w >> 2) & 0x11111111u;
}

/* The low bits of the nibbles of a row at x that are inside the clip; zero
 * when none is. */
static inline uint32_t clip_row(int x)
{
    if (x + 8 <= p8g.clip_x0 || x >= p8g.clip_x1) return 0;
    uint32_t keep = 0x11111111u;
    if (x < p8g.clip_x0) keep &= 0xffffffffu << 4 * (p8g.clip_x0 - x);
    if (x + 8 > p8g.clip_x1) keep &= 0xffffffffu >> 4 * (x + 8 - p8g.clip_x1);
    return keep;
}

/* A whole sprite at its own size: the common case of spr() and map(). */
static void tile(unsigned n, int x, int y, int flip_x, int flip_y)
{
    const uint8_t *row = p8_cart + (n >> 4) * 512u + (n & 15u) * 4u;
    int y0 = p8g.clip_y0 - y, y1 = p8g.clip_y1 - y;
    if (y0 < 0) y0 = 0;
    if (y1 > 8) y1 = 8;
    const uint32_t keep = clip_row(x);
    if (!keep) return;
    const int simple = p8g.pal_simple;
    for (int i = y0; i < y1; i++) {
        uint32_t w = p8_rom_u32(row + (flip_y ? 7 - i : i) * 64);
        if (flip_x) {
            w = __builtin_bswap32(w);
            w = (w >> 4 & 0x0f0f0f0fu) | (w << 4 & 0xf0f0f0f0u);
        }
        uint32_t t;
        if (simple) t = set_nibbles(w); /* colour 0 transparent, the others themselves */
        else {
            uint32_t mapped = 0;
            t = 0;
            for (int k = 0; k < 32; k += 4) {
                const unsigned c = p8g.pal_draw[w >> k & 15u];
                if (c & 0x10u) continue;
                mapped |= (uint32_t)(c & 15u) << k;
                t |= 1u << k;
            }
            w = mapped;
        }
        t &= keep;
        if (t) put_row(x, y + i, w & t * 15u, t);
    }
}

/* A w by h region of the sheet drawn as dw by dh pixels at the screen position
 * (x, y).  Destination pixel i shows source pixel i * sw / dw: the 16.16 step
 * is rounded up to give that exactly.  A flip mirrors the source.  A negative
 * source size reads backwards from the corner.  Past the edges of the sheet
 * sspr leaves pixels out, while spr goes on in sprite numbers: right of the
 * sheet is the next row of sprites, and after the last row comes the first. */
static void blit(int sx, int sy, int sw, int sh, int x, int y, int dw, int dh, int flip_x, int flip_y, int wrap)
{
    if (dw < 0) { dw = -dw; x -= dw; flip_x = !flip_x; }
    if (dh < 0) { dh = -dh; y -= dh; flip_y = !flip_y; }
    if (!dw || !dh) return;
    const int back_x = sw < 0, back_y = sh < 0;
    const int width = sw, height = sh; /* a flip counts from the signed size */
    if (back_x) sw = -sw;
    if (back_y) sh = -sh;
    const int32_t step_x = (int32_t)((((int64_t)sw << 16) + dw - 1) / dw), step_y = (int32_t)((((int64_t)sh << 16) + dh - 1) / dh);
    int i0 = p8g.clip_x0 - x, i1 = p8g.clip_x1 - x, j0 = p8g.clip_y0 - y, j1 = p8g.clip_y1 - y;
    if (i0 < 0) i0 = 0;
    if (j0 < 0) j0 = 0;
    if (i1 > dw) i1 = dw;
    if (j1 > dh) j1 = dh;
    /* the positions are summed: a 64-bit product for each pixel is slow */
    int64_t along_y = (int64_t)step_y * j0;
    const int64_t first_x = (int64_t)step_x * i0;
    for (int j = j0; j < j1; j++, along_y += step_y) {
        const int down = (int)(along_y >> 16);
        int v = back_y ? -down : down;
        v = sy + (flip_y ? height - 1 - v : v);
        if (wrap) v &= 127;
        else if ((unsigned)v >= 128u) continue;
        int64_t along_x = first_x;
        for (int i = i0; i < i1; i++, along_x += step_x) {
            const int across = (int)(along_x >> 16);
            int u = back_x ? -across : across, line = v;
            u = sx + (flip_x ? width - 1 - u : u);
            if (wrap) {
                line = (v + 8 * (u >> 7)) & 127;
                u &= 127;
            } else if ((unsigned)u >= 128u) continue;
            const uint8_t *const row = p8_cart + line * 64;
            const unsigned c = p8g.pal_draw[p8_rom_u8(row + (u >> 1)) >> ((u & 1) * 4) & 15];
            if (!(c & 0x10)) store(x + i, y + j, c & 15u);
        }
    }
}

void p8_gfx_sspr(int sx, int sy, int sw, int sh, int dx, int dy, int dw, int dh, int flip_x, int flip_y)
{
    P8_SCREEN_WRITE();
    blit(sx, sy, sw, sh, dx - p8g.cam_x, dy - p8g.cam_y, dw, dh, flip_x, flip_y, 0);
}

/* w and h in pixels: spr() takes fractions of a sprite */
void p8_gfx_spr(int n, int x, int y, int w, int h, int flip_x, int flip_y)
{
    if (w <= 0 || h <= 0) return;
    n &= 255;
    P8_SCREEN_WRITE();
    x -= p8g.cam_x;
    y -= p8g.cam_y;
    if (w == 8 && h == 8) tile((unsigned)n, x, y, flip_x, flip_y);
    else blit((n & 15) * 8, (n >> 4) * 8, w, h, x, y, w, h, flip_x, flip_y, 1);
}

void p8_gfx_map(int celx, int cely, int sx, int sy, int cw, int ch, int layers)
{
    P8_SCREEN_WRITE();
    sx -= p8g.cam_x;
    sy -= p8g.cam_y;
    /* only the cells that can reach the clip rectangle */
    int i0 = (p8g.clip_x0 - sx) >> 3, j0 = (p8g.clip_y0 - sy) >> 3;
    int i1 = (p8g.clip_x1 - sx + 7) >> 3, j1 = (p8g.clip_y1 - sy + 7) >> 3;
    if (i0 < 0) i0 = 0;
    if (j0 < 0) j0 = 0;
    if (i1 > cw) i1 = cw;
    if (j1 > ch) j1 = ch;
    for (int j = j0; j < j1; j++)
        for (int i = i0; i < i1; i++) {
            const int n = p8_gfx_mget(celx + i, cely + j);
            if (!n || (layers && (p8_gfx_fget(n) & layers) != layers)) continue;
            tile((unsigned)n, sx + i * 8, sy + j * 8, 0, 0);
        }
}

/* A line whose pixels read the map: (mx, my) is the position in tiles (16.16
 * by default), (mdx, mdy) its step per pixel. */
void p8_gfx_tline(int x0, int y0, int x1, int y1, uint32_t mx, uint32_t my, uint32_t mdx, uint32_t mdy, int layer)
{
    P8_SCREEN_WRITE();
    x0 -= p8g.cam_x; x1 -= p8g.cam_x;
    y0 -= p8g.cam_y; y1 -= p8g.cam_y;
    const int dx = x1 - x0, dy = y1 - y0;
    const int flat = iabs(dx) >= iabs(dy);
    const int length = flat ? iabs(dx) : iabs(dy);
    const int rise = flat ? iabs(dy) : iabs(dx);
    const int dir = (flat ? dx : dy) < 0 ? -1 : 1, minor = (flat ? dy : dx) < 0 ? -1 : 1;
    int a = flat ? x0 : y0, b = flat ? y0 : x0, error = length;
    const unsigned shift = p8g.tline_precision & 31u;
    for (int i = 0; i <= length; i++, a += dir, mx += mdx, my += mdy) {
        /* the pixels of line() */
        const int x = flat ? a : b, y = flat ? b : a;
        error += 2 * rise;
        if (length && error >= 2 * length) { error -= 2 * length; b += minor; }
        if (x < p8g.clip_x0 || x >= p8g.clip_x1 || y < p8g.clip_y0 || y >= p8g.clip_y1) continue;
        const int px = (int32_t)mx >> shift, py = (int32_t)my >> shift;
        int tx = px >> 3, ty = py >> 3;
        /* with no size given, the position wraps past the map's far edges and
         * reads nothing before its near ones */
        if ((!p8g.tline[0] && tx < 0) || (!p8g.tline[1] && ty < 0)) continue;
        tx &= p8g.tline[0] ? p8g.tline[0] - 1 : 127;
        ty &= p8g.tline[1] ? p8g.tline[1] - 1 : 63;
        const int n = p8_gfx_mget(tx + p8g.tline[2], ty + p8g.tline[3]);
        if (!n || (layer && (p8_gfx_fget(n) & layer) != layer)) continue;
        const unsigned c = p8g.pal_draw[p8_gfx_sget((n & 15) * 8 + (px & 7), (n >> 4) * 8 + (py & 7))];
        if (!(c & 0x10)) store(x, y, c & 15u);
    }
}

/* ---- text ---- */

static void glyph(unsigned ch, int x, int y, unsigned col)
{
    const uint8_t *const rows = font_map + (ch >> 4) * 512u + (ch & 15u) * 4u;
    const uint32_t keep = clip_row(x);
    if (!keep) return;
    for (int j = 0; j < 8; j++) {
        if (y + j < p8g.clip_y0 || y + j >= p8g.clip_y1) continue;
        const uint32_t t = set_nibbles(p8_rom_u32(rows + j * 64)) & keep;
        if (t) put_row(x, y + j, t * col, t);
    }
}

/* Draws len bytes of P8SCII at (x, y).  Returns the x after the rightmost
 * character and gives the position a following character would take. */
int p8_gfx_print(const char *s, unsigned len, int x, int y, int col, int margin, int *out_x, int *out_y)
{
    P8_SCREEN_WRITE();
    const unsigned c = p8g.pal_draw[col & 15] & 15u;
    int right = x;
    for (unsigned i = 0; i < len; i++) {
        const unsigned ch = (uint8_t)s[i];
        if (ch == '\n') { x = margin; y += 6; if (x > right) right = x; continue; }
        if (ch == 0) break;
        /* the other control codes are blank characters here */
        glyph(ch, x - p8g.cam_x, y - p8g.cam_y, c);
        x += ch < 128 ? 4 : 8;
        if (x > right) right = x;
    }
    if (out_x) *out_x = x;
    if (out_y) *out_y = y;
    return right;
}

/* ---- input ---- */

void p8_input_reset(void)
{
    p8_buttons = p8_btnp = 0;
    p8_frames = 0;
    memset(held, 0, sizeof held);
}

/* btnp: the frame the button goes down, then after 15 frames every 4 */
void p8_input_update(uint16_t mask)
{
    p8_buttons = mask;
    p8_btnp = 0;
    for (int i = 0; i < 6; i++) {
        if (!(mask >> i & 1)) { held[i] = 0; continue; }
        const uint32_t n = held[i]++;
        if (n == 0 || (n >= 15 && (n - 15) % 4 == 0)) p8_btnp |= (uint16_t)(1u << i);
    }
}

/* ---- save states ---- */

void p8_gfx_state_io(p8_state_fn io, void *ctx)
{
    io(&p8g, sizeof p8g, ctx);
    P8_SCREEN_WRITE();
    io(p8_screen, sizeof p8_screen, ctx);
#ifdef P8_CART_WRITABLE
    io(p8_cart, P8_CART_BYTES, ctx);
#endif
    io(&p8_buttons, sizeof p8_buttons, ctx);
    io(&p8_btnp, sizeof p8_btnp, ctx);
    io(&p8_frames, sizeof p8_frames, ctx);
    io(&p8_fps, sizeof p8_fps, ctx);
    io(held, sizeof held, ctx);
}
