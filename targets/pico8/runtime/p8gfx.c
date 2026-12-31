/* Drawing, after femto8's p8_lua_helper.h (same pixels), on a screen that is
 * 8 KiB of RAM and a cartridge image that stays in flash. */
#include "p8gfx.h"
#include "p8rt.h"
#include <string.h>

P8Gfx p8g;
uint8_t p8_screen[(P8_W * P8_H) / 2] __attribute__((aligned(4)));
volatile uint8_t p8_screen_busy;
uint16_t p8_buttons, p8_btnp;
uint32_t p8_frames;
unsigned p8_fps = 30;

/* 256 bits: the sprite sheet's 8x8 cells with no colour 0 pixel.  With the
 * default draw palette those cells are fully opaque, so a row can be copied
 * as one word instead of four byte merges.  The sheet is constant; scan it
 * when the graphics state resets instead of testing every row again. */

/* the same fill for a run that may start at any byte: align, then words */
static void fill_pair_run(uint8_t *p, unsigned n, uint8_t pair) {
    const uint32_t v = (uint32_t)pair * 0x01010101u;
    while (n && ((uintptr_t)p & 3u)) { *p++ = pair; n--; }
    unsigned words = n >> 2;
    uint32_t *w = (uint32_t *)p;
    while (words >= 4) { w[0] = v; w[1] = v; w[2] = v; w[3] = v; w += 4; words -= 4; }
    while (words--) *w++ = v;
    p = (uint8_t *)w;
    n &= 3;
    while (n--) *p++ = pair;
}

/* aligned, whole screen or whole rows */
static inline void fill_pairs(uint8_t *p, unsigned bytes, uint8_t pair) {
    fill_pair_run(p, bytes, pair);
}

const uint32_t p8_palette_rgb[16] = {
    0x000000, 0x1D2B53, 0x7E2553, 0x008751, 0xAB5236, 0x5F574F, 0xC2C3C7, 0xFFF1E8,
    0xFF004D, 0xFFA300, 0xFFEC27, 0x00E436, 0x29ADFF, 0x83769C, 0xFF77A8, 0xFFCCAA,
};

void p8_gfx_reset(void) {
    memset(&p8g, 0, sizeof p8g);
    p8g.pen = 6;
    p8g.tline_precision = 13;
    for (int i = 0; i < 16; i++) {
        p8g.pal_draw[i] = (uint8_t)(i == 0 ? 0x10 : i);
        p8g.pal_screen[i] = (uint8_t)i;
    }
    p8g.clip_x1 = P8_W;
    p8g.clip_y1 = P8_H;
    p8_gfx_pal_changed();
}

void p8_gfx_pal_changed(void) {
    unsigned simple = p8g.pal_draw[0] == 0x10;
    for (unsigned i = 1; i < 16; i++) simple &= p8g.pal_draw[i] == i;
    p8g.pal_simple = (uint8_t)simple;
}

/* ---- pixels ---- */
static inline void put(int x, int y, unsigned col) { /* screen coordinates, colour 0-15 */
    P8_SCREEN_WRITE();
    uint8_t *b = &p8_screen[y * 64 + (x >> 1)];
    *b = (x & 1) ? (uint8_t)((col << 4) | (*b & 0x0f)) : (uint8_t)((*b & 0xf0) | col);
}

/* camera and clip, no fill pattern: sprites and text ignore it */
static inline void pset_plain(int x, int y, unsigned col) {
    x -= p8g.cam_x;
    y -= p8g.cam_y;
    if (x >= p8g.clip_x0 && x < p8g.clip_x1 && y >= p8g.clip_y0 && y < p8g.clip_y1) put(x, y, col & 15);
}

static inline void pset_world(int x, int y, unsigned col) { /* camera and clip */
    x -= p8g.cam_x;
    y -= p8g.cam_y;
    if (x < p8g.clip_x0 || x >= p8g.clip_x1 || y < p8g.clip_y0 || y >= p8g.clip_y1) return;
    if (p8g.fillp) { /* pattern bits take the second colour, the high nibble */
        if (p8g.fillp >> (((3 - y) & 3) * 4 + ((3 - x) & 3)) & 1) {
            if (p8g.fillp_clear) return;
            col >>= 4;
        }
    }
    put(x, y, col & 15);
}

/* the colour in the low nibble, the pattern's second colour in the high one */
static inline unsigned draw_color(int col) {
    const unsigned c = p8g.pal_draw[col & 15] & 15u;
    return p8g.fillp ? c | (unsigned)(p8g.pal_draw[col >> 4 & 15] & 15u) << 4 : c;
}

void p8_gfx_cls(int color) {
    const unsigned c = p8g.pal_draw[color & 15] & 15u;
    P8_SCREEN_WRITE();
    fill_pairs(p8_screen, sizeof p8_screen, (uint8_t)(c | (c << 4)));
    p8g.clip_x0 = 0; p8g.clip_y0 = 0; p8g.clip_x1 = P8_W; p8g.clip_y1 = P8_H;
    p8g.cur_x = 0; p8g.cur_y = 0;
}

int p8_gfx_pget(int x, int y) {
    if (x >= p8g.clip_x0 && y >= p8g.clip_y0 && x < p8g.clip_x1 && y < p8g.clip_y1) {
        const uint8_t b = p8_screen[y * 64 + (x >> 1)];
        return (x & 1) ? b >> 4 : b & 15;
    }
    return 0;
}

void p8_gfx_pset(int x, int y, int col) { pset_world(x, y, draw_color(col)); }

/* one row, x0 <= x1 inside the screen */
static inline void fill_row(uint8_t *row, int x0, int x1, unsigned c, uint8_t pair) {
    int x = x0;
    if (x & 1) { row[x >> 1] = (uint8_t)((row[x >> 1] & 0x0f) | (c << 4)); x++; } /* odd first pixel */
    if (x <= x1) {
        const int pairs = (x1 - x + 1) >> 1;
        fill_pair_run(&row[x >> 1], (unsigned)pairs, pair);
        x += pairs * 2;
    }
    if (x <= x1) row[x >> 1] = (uint8_t)((row[x >> 1] & 0xf0) | c); /* the last one, even */
}

void p8_gfx_rectfill(int x0, int y0, int x1, int y1, int col) {
    const unsigned c = draw_color(col);
    x0 -= p8g.cam_x; x1 -= p8g.cam_x;
    y0 -= p8g.cam_y; y1 -= p8g.cam_y;
    if (x0 < p8g.clip_x0) x0 = p8g.clip_x0;
    if (y0 < p8g.clip_y0) y0 = p8g.clip_y0;
    if (x1 >= p8g.clip_x1) x1 = p8g.clip_x1 - 1;
    if (y1 >= p8g.clip_y1) y1 = p8g.clip_y1 - 1;
    if (x0 > x1 || y0 > y1) return;
    if (p8g.fillp) {
        for (int y = y0; y <= y1; y++)
            for (int x = x0; x <= x1; x++) pset_world(x + p8g.cam_x, y + p8g.cam_y, c);
        return;
    }
    const uint8_t pair = (uint8_t)(c | (c << 4));
    if (x0 == 0 && x1 == P8_W - 1) { /* whole rows: one fill */
        P8_SCREEN_WRITE();
        fill_pairs(&p8_screen[y0 * 64], (unsigned)(y1 - y0 + 1) * 64, pair);
        return;
    }
    P8_SCREEN_WRITE();
    for (int y = y0; y <= y1; y++) fill_row(&p8_screen[y * 64], x0, x1, c, pair);
}

static void hline(int x0, int x1, int y, unsigned c) {
    if (p8g.fillp) {
        for (int x = x0; x <= x1; x++) pset_world(x, y, c);
        return;
    }
    x0 -= p8g.cam_x; x1 -= p8g.cam_x; y -= p8g.cam_y;
    if (y < p8g.clip_y0 || y >= p8g.clip_y1) return;
    if (x0 < p8g.clip_x0) x0 = p8g.clip_x0;
    if (x1 >= p8g.clip_x1) x1 = p8g.clip_x1 - 1;
    c &= 15;
    P8_SCREEN_WRITE();
    if (x0 <= x1) fill_row(&p8_screen[y * 64], x0, x1, c, (uint8_t)(c | c << 4));
}
static void vline(int x, int y0, int y1, unsigned c) {
    for (int y = y0; y <= y1; y++) pset_world(x, y, c);
}

void p8_gfx_rect(int x0, int y0, int x1, int y1, int col) {
    const unsigned c = draw_color(col);
    hline(x0, x1, y0, c);
    hline(x0, x1, y1, c);
    vline(x0, y0, y1, c);
    vline(x1, y0, y1, c);
}

void p8_gfx_line(int x0, int y0, int x1, int y1, int col) {
    const unsigned c = draw_color(col);
    int dx = x1 > x0 ? x1 - x0 : x0 - x1;
    int sx = x0 < x1 ? 1 : -1;
    int dy = -(y1 > y0 ? y1 - y0 : y0 - y1);
    int sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        pset_world(x0, y0, c);
        if (x0 == x1 && y0 == y1) break;
        const int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

/* circles and ovals: femto8's segment algorithm */
/* v * k / r, truncated toward zero, for a v that moves one step at a time. */
typedef struct { int q, rem, step_q, step_rem, sign; } OvalScale;

static OvalScale oval_scale(int k, int r, int at_r) {
    OvalScale s = { 0, 0, 0, k < 0 ? -k : k, k < 0 ? -1 : 1 };
    if (at_r) s.q = s.step_rem; /* v == r */
    while (s.step_rem >= r) { s.step_rem -= r; s.step_q++; }
    return s;
}
static inline void oval_up(OvalScale *s, int r) {
    s->q += s->step_q;
    s->rem += s->step_rem;
    if (s->rem >= r) { s->rem -= r; s->q++; }
}
static inline void oval_down(OvalScale *s, int r) {
    s->q -= s->step_q;
    s->rem -= s->step_rem;
    if (s->rem < 0) { s->rem += r; s->q--; }
}

/* x and y scaled by each radius: ax = x * xr / r, by = y * yr / r, and so on */
static void oval_segment(int xc, int yc, int ax, int by, int ay, int bx, unsigned c, int mask) {
    if (mask & 1) pset_world(xc + ax, yc + by, c);
    if (mask & 2) pset_world(xc - ax, yc + by, c);
    if (mask & 4) pset_world(xc + ax, yc - by, c);
    if (mask & 8) pset_world(xc - ax, yc - by, c);
    if (mask & 16) pset_world(xc + ay, yc + bx, c);
    if (mask & 32) pset_world(xc - ay, yc + bx, c);
    if (mask & 64) pset_world(xc + ay, yc - bx, c);
    if (mask & 128) pset_world(xc - ay, yc - bx, c);
}

static void oval_fill_segment(int xc, int yc, int ax, int by, int ay, int bx, unsigned c, int mask) {
    if (mask & 1) hline(xc, xc + ax, yc + by, c);
    if (mask & 2) hline(xc - ax, xc, yc + by, c);
    if (mask & 4) hline(xc, xc + ax, yc - by, c);
    if (mask & 8) hline(xc - ax, xc, yc - by, c);
    if (mask & 16) hline(xc, xc + ay, yc + bx, c);
    if (mask & 32) hline(xc - ay, xc, yc + bx, c);
    if (mask & 64) hline(xc, xc + ay, yc - bx, c);
    if (mask & 128) hline(xc - ay, xc, yc - bx, c);
}

/* mask: the eight octants of oval_segment */
static void oval(int xc, int yc, int xr, int yr, int col, int fill, int mask) {
    const int r = xr > yr ? xr : yr;
    if (r <= 0) return;
    const unsigned c = draw_color(col);
    int x = 0, y = r, d = 3 - 2 * r;
    OvalScale xx = oval_scale(xr, r, 0), xy = oval_scale(yr, r, 0); /* x by each radius */
    OvalScale yx = oval_scale(xr, r, 1), yy = oval_scale(yr, r, 1); /* y by each radius */
    void (*seg)(int, int, int, int, int, int, unsigned, int) = fill ? oval_fill_segment : oval_segment;
    seg(xc, yc, xx.sign * xx.q, yy.sign * yy.q, yx.sign * yx.q, xy.sign * xy.q, c, mask);
    while (y >= x) {
        x++;
        oval_up(&xx, r);
        oval_up(&xy, r);
        if (d > 0) { y--; oval_down(&yx, r); oval_down(&yy, r); d = d + 4 * (x - y) + 10; }
        else d = d + 4 * x + 6;
        seg(xc, yc, xx.sign * xx.q, yy.sign * yy.q, yx.sign * yx.q, xy.sign * xy.q, c, mask);
    }
}

void p8_gfx_circ(int x, int y, int r, int col) { oval(x, y, r, r, col, 0, 0xff); }

/* oval(x0, y0, x1, y1): the centre and radii of the box, as femto8 does */
void p8_gfx_oval(int x0, int y0, int x1, int y1, int col, int fill) { oval((x0 + x1) / 2, (y0 + y1) / 2, (x1 - x0) / 2, (y1 - y0) / 2, col, fill, 0xff); }
void p8_gfx_circfill(int x, int y, int r, int col) { oval(x, y, r, r, col, 1, 0xff); }

/* rrect(x, y, w, h, r): a w by h box, each corner one quadrant of a circle of radius r */
void p8_gfx_rrect(int x, int y, int w, int h, int r, int col, int fill) {
    if (w <= 0 || h <= 0) return;
    const int half = (w < h ? w : h) / 2;
    r = r < 0 ? 0 : r > half ? half : r;
    const int right = x + w - 1, bottom = y + h - 1;
    if (fill) {
        p8_gfx_rectfill(x, y + r, right, bottom - r, col);
        if (!r) return;
        p8_gfx_rectfill(x + r, y, right - r, y + r, col);
        p8_gfx_rectfill(x + r, bottom - r, right - r, bottom, col);
    } else {
        const unsigned c = draw_color(col);
        hline(x + r, right - r, y, c);
        hline(x + r, right - r, bottom, c);
        vline(x, y + r, bottom - r, c);
        vline(right, y + r, bottom - r, c);
    }
    oval(x + r, y + r, r, r, col, fill, 0x88);
    oval(right - r, y + r, r, r, col, fill, 0x44);
    oval(x + r, bottom - r, r, r, col, fill, 0x22);
    oval(right - r, bottom - r, r, r, col, fill, 0x11);
}

/* ---- sprites ---- */
static inline unsigned sheet_pixel(int x, int y) { /* 0 <= x, y < 128 */
    const uint8_t b = p8_rom_u8(&p8_cart[y * 64 + (x >> 1)]);
    return (x & 1) ? b >> 4 : b & 15u;
}

int p8_gfx_sget(int x, int y) { return x >= 0 && y >= 0 && x < 128 && y < 128 ? (int)sheet_pixel(x, y) : 0; }

void p8_gfx_sprite(int n, int left, int top, int flip_x, int flip_y) {
    const int dx = left - p8g.cam_x, dy = top - p8g.cam_y;
    if (dx >= p8g.clip_x1 || dx + 8 <= p8g.clip_x0 || dy >= p8g.clip_y1 || dy + 8 <= p8g.clip_y0) return;
    const uint8_t *sheet = &p8_cart[((n >> 4) & 15) * 8 * 64 + (n & 15) * 4];
    const uint8_t *pal = p8g.pal_draw;
    /* a row of 8 pixels is one word, a nibble each: the columns inside the clip
     * are a mask, computed once; the word lands in at most two screen words */
    uint32_t columns = 0xffffffffu;
    if (dx < p8g.clip_x0) columns <<= 4 * (p8g.clip_x0 - dx);
    if (dx + 8 > p8g.clip_x1) columns &= 0xffffffffu >> 4 * (dx + 8 - p8g.clip_x1);
    const unsigned shift = (unsigned)(dx & 7) * 4;
    const int word = dx >> 3; /* -1 or 16 only where the mask is empty */
    /* the rows inside the clip, once; then one pointer on each side */
    const int from = p8g.clip_y0 > dy ? p8g.clip_y0 - dy : 0, to = p8g.clip_y1 - dy < 8 ? p8g.clip_y1 - dy : 8;
    const uint8_t *source = sheet + (flip_y ? 7 - from : from) * 64;
    const int step = flip_y ? -64 : 64;
    P8_SCREEN_WRITE();
    uint32_t *row = (uint32_t *)(void *)&p8_screen[(dy + from) * 64];
    const int simple = p8g.pal_simple;
    for (int y = from; y < to; y++, source += step, row += 16) {
        uint32_t w = p8_rom_u32(source);
        /* flip_x reverses the four bytes and swaps the two pixels in each */
        if (flip_x) w = __builtin_bswap32(((w & 0x0f0f0f0fu) << 4) | ((w >> 4) & 0x0f0f0f0fu));
        uint32_t mask;
        if (simple) { /* colour 0 alone is transparent: no table */
            mask = w | (w >> 1);
            mask |= mask >> 2;
            mask = (mask & 0x11111111u) * 15u;
        } else {
            uint32_t c = 0;
            mask = 0;
            for (unsigned i = 0; i < 32; i += 4) {
                const unsigned p = pal[(w >> i) & 15u];
                if (p & 0x10) continue;
                c |= (uint32_t)(p & 15u) << i;
                mask |= (uint32_t)15 << i;
            }
            w = c;
        }
        mask &= columns;
        if (!mask) continue;
        w &= mask;
        const uint32_t low = mask << shift;
        if (low) row[word] = (row[word] & ~low) | (w << shift);
        if (shift) {
            const uint32_t high = mask >> (32 - shift);
            if (high) row[word + 1] = (row[word + 1] & ~high) | (w >> (32 - shift));
        }
    }
}

void p8_gfx_sprites(int n, int x, int y, int w, int h, int flip_x, int flip_y) {
    for (int sy = 0; sy < h; sy++)
        for (int sx = 0; sx < w; sx++)
            p8_gfx_sprite((n == -1 ? 0 : n) + sx + sy * 16, x + (flip_x ? w - 1 - sx : sx) * 8,
                          y + (flip_y ? h - 1 - sy : sy) * 8, flip_x, flip_y);
}

void p8_gfx_sspr(int sx, int sy, int sw, int sh, int dx, int dy, int dw, int dh, int flip_x, int flip_y) {
    if (dw <= 0 || dh <= 0) return;
    /* Bresenham in the source: x * sw / dw, truncated toward zero, without a
     * division per pixel; a negative source size walks the other way */
    const int width = sw < 0 ? -sw : sw, height = sh < 0 ? -sh : sh;
    const int step_x = (flip_x != 0) != (sw < 0) ? -1 : 1, step_y = (flip_y != 0) != (sh < 0) ? -1 : 1;
    /* the part of the destination inside the clip rectangle, once */
    const int ox = dx - p8g.cam_x, oy = dy - p8g.cam_y;
    const int x_from = p8g.clip_x0 > ox ? p8g.clip_x0 - ox : 0, x_to = dw < p8g.clip_x1 - ox ? dw : p8g.clip_x1 - ox;
    const int y_from = p8g.clip_y0 > oy ? p8g.clip_y0 - oy : 0, y_to = dh < p8g.clip_y1 - oy ? dh : p8g.clip_y1 - oy;
    if (x_from >= x_to || y_from >= y_to) return;
    const int first_x = (flip_x ? sx + sw - 1 : sx) + step_x * (x_from * width / dw), first_acc = x_from * width % dw;
    int src_y = (flip_y ? sy + sh - 1 : sy) + step_y * (y_from * height / dh), acc_y = y_from * height % dh;
    for (int y = y_from; y < y_to; y++) {
        if (src_y >= 0 && src_y <= 127)
            for (int x = x_from, src_x = first_x, acc_x = first_acc; x < x_to; x++) {
                if (src_x >= 0 && src_x <= 127) {
                    const unsigned color = p8g.pal_draw[sheet_pixel(src_x, src_y)];
                    if (!(color & 0xf0)) put(ox + x, oy + y, color & 15u);
                }
                acc_x += width;
                while (acc_x >= dw) { acc_x -= dw; src_x += step_x; }
            }
        acc_y += height;
        while (acc_y >= dh) { acc_y -= dh; src_y += step_y; }
    }
}

/* ---- map ---- */
static int map_addr(int celx, int cely) {
    if (celx < 0 || cely < 0) return 0;
    int base = 0x2000;
    if (cely >= 32) { base = 0x1000; cely -= 32; }
    const int address = base + celx + cely * 128;
    if (address < 0x1000 || address >= 0x3000) return 0;
    return address;
}

int p8_gfx_mget(int celx, int cely) {
    const int a = map_addr(celx, cely);
    return a ? p8_rom_u8(&p8_cart[a]) : 0;
}

#ifdef P8_CART_WRITABLE
void p8_gfx_sset(int x, int y, int colour) {
    if (x < 0 || y < 0 || x >= 128 || y >= 128) return;
    uint8_t *const byte = &p8_cart[y * 64 + x / 2];
    *byte = (x & 1) ? (uint8_t)((*byte & 0x0f) | (colour & 15) << 4) : (uint8_t)((*byte & 0xf0) | (colour & 15));
}

void p8_gfx_mset(int celx, int cely, int tile) {
    const int a = map_addr(celx, cely);
    if (a) p8_cart[a] = (uint8_t)tile;
}

void p8_gfx_fset(int n, int bit, int value) {
    uint8_t *const flags = &p8_cart[0x3000 + (n & 255)];
    if (bit < 0) *flags = (uint8_t)value;
    else *flags = value ? (uint8_t)(*flags | 1 << (bit & 7)) : (uint8_t)(*flags & ~(1 << (bit & 7)));
}
#else
/* unreachable: p8c makes the cartridge writable when it calls these */
void p8_gfx_sset(int x, int y, int colour) { (void)x; (void)y; (void)colour; }
void p8_gfx_mset(int celx, int cely, int tile) { (void)celx; (void)cely; (void)tile; }
void p8_gfx_fset(int n, int bit, int value) { (void)n; (void)bit; (void)value; }
#endif

static int floor_div(int a, int b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }

void p8_gfx_map(int celx, int cely, int sx, int sy, int celw, int celh, int layer) {
    /* cells whose 8x8 box meets the clip rectangle */
    int x0 = floor_div(p8g.clip_x0 + p8g.cam_x - sx, 8), x1 = floor_div(p8g.clip_x1 - 1 + p8g.cam_x - sx, 8) + 1;
    int y0 = floor_div(p8g.clip_y0 + p8g.cam_y - sy, 8), y1 = floor_div(p8g.clip_y1 - 1 + p8g.cam_y - sy, 8) + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > celw) x1 = celw;
    if (y1 > celh) y1 = celh;
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) {
            const int index = p8_gfx_mget(celx + x, cely + y);
            const int flags = p8_rom_u8(&p8_cart[0x3000 + index]);
            if (index != 0 && (layer == 0 || (layer & flags) == layer))
                p8_gfx_sprite(index, sx + x * 8, sy + y * 8, 0, 0);
        }
}

/* tline: the line of p8_gfx_line, each pixel read from the map at (mx, my) in
 * tiles; `precision` low bits are below one texel (13: 16.16 tiles). */
void p8_gfx_tline(int x0, int y0, int x1, int y1, uint32_t mx, uint32_t my, uint32_t mdx, uint32_t mdy, int layer) {
    const unsigned precision = p8g.tline_precision;
    /* a zero mask wraps to all ones */
    const uint32_t mask_x = ((uint32_t)p8g.tline[0] << (precision + 3)) - 1, mask_y = ((uint32_t)p8g.tline[1] << (precision + 3)) - 1;
    const int dx = x1 > x0 ? x1 - x0 : x0 - x1, sx = x0 < x1 ? 1 : -1;
    const int dy = -(y1 > y0 ? y1 - y0 : y0 - y1), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;; mx += mdx, my += mdy) {
        const int u = (int32_t)(mx & mask_x) >> precision, v = (int32_t)(my & mask_y) >> precision;
        const int tx = u + p8g.tline[2] * 8, ty = v + p8g.tline[3] * 8;
        /* a negative coordinate stays outside the map, whatever the offset */
        const int n = u >= 0 && v >= 0 ? p8_gfx_mget(tx >> 3, ty >> 3) : 0;
        if (n && (!layer || (p8_rom_u8(&p8_cart[0x3000 + n]) & layer) == layer)) {
            const unsigned color = p8g.pal_draw[sheet_pixel((n & 15) * 8 + (tx & 7), (n >> 4) * 8 + (ty & 7))];
            const int px = x0 - p8g.cam_x, py = y0 - p8g.cam_y;
            if (!(color & 0xf0) && px >= p8g.clip_x0 && px < p8g.clip_x1 && py >= p8g.clip_y0 && py < p8g.clip_y1)
                put(px, py, color & 15u);
        }
        if (x0 == x1 && y0 == y1) break;
        const int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

/* ---- text ---- */
#include "p8_font.h"

int p8_gfx_print(const char *s, unsigned len, int x, int y, int col, int margin, int *out_x, int *out_y) {
    const unsigned c = p8g.pal_draw[col & 15] & 15u;
    int right = x;
    for (unsigned i = 0; i < len; i++) {
        const uint8_t ch = (uint8_t)s[i];
        if (ch == '\n') { x = margin; y += 6; right = x > right ? x : right; continue; }
        if (ch == 0) break;
        const uint8_t *row = &font_map[(ch / 16) * 8 * 64 + (ch % 16) * 4];
        if (y - p8g.cam_y < p8g.clip_y1 && y - p8g.cam_y + 8 > p8g.clip_y0)
            for (int gy = 0; gy < 8; gy++, row += 64) {
                /* a row is eight nibbles: keep one bit for each that holds colour 7 */
                const uint32_t w = (uint32_t)p8_rom_u8(row) | (uint32_t)p8_rom_u8(row + 1) << 8 |
                                   (uint32_t)p8_rom_u8(row + 2) << 16 | (uint32_t)p8_rom_u8(row + 3) << 24;
                const uint32_t other = w ^ 0x77777777u;
                uint32_t ink = ~(other | other >> 1 | other >> 2 | other >> 3) & 0x11111111u;
                for (; ink; ink &= ink - 1) pset_plain(x + __builtin_ctz(ink) / 4, y + gy, c);
            }
        x += ch >= 0x80 ? 8 : 4;
        if (x > right) right = x;
    }
    *out_x = x;
    *out_y = y;
    return right;
}

/* ---- buttons ---- */
static uint32_t down_time[6];
static uint8_t first_repeat;

void p8_input_reset(void) {
    for (int i = 0; i < 6; i++) down_time[i] = 0xffffffffu;
    first_repeat = 0xff;
    p8_buttons = 0;
    p8_btnp = 0;
    p8_frames = 0;
}

void p8_input_update(uint16_t mask) {
    const unsigned delay = 15, interval = 4;
    p8_buttons = mask;
    p8_btnp = 0;
    for (unsigned i = 0; i < 6; i++) {
        if (mask & (1u << i)) {
            if (down_time[i] == 0xffffffffu) {
                /* held since the start: ignored until released */
            } else if (!down_time[i]) {
                down_time[i] = p8_frames;
                p8_btnp |= 1u << i;
            } else if (!(first_repeat & (1u << i)) && p8_frames - down_time[i] >= delay) {
                down_time[i] = p8_frames;
                first_repeat |= (uint8_t)(1u << i);
                p8_btnp |= 1u << i;
            } else if ((first_repeat & (1u << i)) && p8_frames - down_time[i] >= interval) {
                down_time[i] = p8_frames;
                p8_btnp |= 1u << i;
            }
        } else if (down_time[i]) {
            down_time[i] = 0;
            first_repeat &= (uint8_t)~(1u << i);
        }
    }
}

void p8_gfx_state_io(p8_state_fn io, void *ctx) {
    io(&p8g, sizeof p8g, ctx);
    P8_SCREEN_WRITE();
    io(p8_screen, sizeof p8_screen, ctx);
#ifdef P8_CART_WRITABLE
    io(p8_cart, sizeof p8_cart, ctx);
#endif
    io(&p8_buttons, sizeof p8_buttons, ctx);
    io(&p8_btnp, sizeof p8_btnp, ctx);
    io(&p8_frames, sizeof p8_frames, ctx);
    io(&p8_fps, sizeof p8_fps, ctx);
    io(down_time, sizeof down_time, ctx);
    io(&first_repeat, sizeof first_repeat, ctx);
}
