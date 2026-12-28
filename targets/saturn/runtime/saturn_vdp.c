#include "saturn_vdp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define VRAM_MASK 0x7ffffu

// Diagnostic: DEEPEEL_SAT_VDPDBG=1 logs one summary per VDP1 command-list walk (start, progress across
// frames, END or restart) with its emulated cost and host processing time; =2 also logs every command
// and its link.  DEEPEEL_SAT_VDP2DBG=1 logs the wall time of each composed frame.
static int vdp_dbg_level(void)
{
    static int level = -1;
    if (level < 0) { const char *e = getenv("DEEPEEL_SAT_VDPDBG"); level = e ? atoi(e) : 0; }
    return level;
}

static int vdp2_dbg(void)
{
    static int on = -1;
    if (on < 0) on = getenv("DEEPEEL_SAT_VDP2DBG") != NULL;
    return on;
}

// Host time above which a single VDP1/VDP2 processing step is reported as an abnormal blit in debug mode.
static double vdp_slow_us(void)
{
    static double limit = -1.0;
    if (limit < 0.0) {
        const char *e = getenv("DEEPEEL_SAT_VDP_SLOW_US");
        limit = e && *e ? atof(e) : 100000.0;
    }
    return limit;
}

static uint64_t vdp_mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

typedef struct {
    int active;
    uint64_t start_frame, start_phase;
    uint64_t start_ns;
    uint64_t cpu_ns;
    uint64_t last_frame;
    uint64_t commands;
    uint64_t drawn;
    uint64_t charged;
    unsigned last_cmd;
} V1Diag;

static V1Diag v1d;

static unsigned reg(const Saturn *s, unsigned o);

static void vdp_proc(Saturn *s, SaturnProcUnit unit, SaturnProcPhase phase, int stall,
                     uint32_t command, uint64_t start_frame, uint64_t commands, uint64_t cost,
                     uint64_t pixels, double host_us, double span_us)
{
    const int slow = host_us > vdp_slow_us();
    if (slow && vdp_dbg_level())
        fprintf(stderr, "%s abnormal blit f=%llu phase=%s us=%.1f span_us=%.1f commands=%llu cost=%llu pixels=%llu cmd=%03x\n",
                unit == SATURN_PROC_VDP1 ? "vdp1" : "vdp2", (unsigned long long)s->state.frame,
                phase == SATURN_PROC_BUSY ? "busy" : phase == SATURN_PROC_RESTART ? "restart" :
                phase == SATURN_PROC_INVALID ? "invalid" : phase == SATURN_PROC_DONE ? "done" : "start",
                host_us, span_us, (unsigned long long)commands, (unsigned long long)cost,
                (unsigned long long)pixels, command);
    if (s->processing) {
        const SaturnProcEvent ev = {
            .unit = unit, .phase = phase, .stall = (uint8_t)(stall != 0 || slow), .command = command,
            .frame = s->state.frame, .start_frame = start_frame, .commands = commands,
            .cost = cost, .pixels = pixels, .host_us = host_us, .span_us = span_us,
        };
        s->processing(s->processing_user, &ev);
        return;
    }
    if (!vdp_dbg_level()) return;
    const char *name = unit == SATURN_PROC_VDP1 ? "vdp1" : "vdp2";
    if (unit == SATURN_PROC_VDP1) {
        if (phase == SATURN_PROC_START) {
            if (vdp_dbg_level() >= 2)
                fprintf(stderr, "vdp1 start f=%llu phase=%u cyc=%llu fb=%u\n",
                        (unsigned long long)s->state.frame, (unsigned)s->state.video_phase,
                        (unsigned long long)s->state.cycles, (unsigned)s->state.vdp1_draw_fb);
            return;
        }
        if (phase == SATURN_PROC_BUSY)
            fprintf(stderr, "vdp1 busy f=%llu start=%llu cur=%03x credit=%d cmds=%llu cost=%llu drawn=%llu span_us=%.1f cpu_us=%.1f\n",
                    (unsigned long long)s->state.frame, (unsigned long long)start_frame,
                    (unsigned)command, (int)s->state.vdp1_credit, (unsigned long long)commands,
                    (unsigned long long)cost, (unsigned long long)pixels, span_us, host_us);
        else if (phase == SATURN_PROC_RESTART)
            fprintf(stderr, "vdp1 restart f=%llu prev_start=%llu cmds=%llu cost=%llu drawn=%llu last=%03x span_us=%.1f cpu_us=%.1f\n",
                    (unsigned long long)s->state.frame, (unsigned long long)start_frame,
                    (unsigned long long)commands, (unsigned long long)cost,
                    (unsigned long long)pixels, command, span_us, host_us);
        else if (phase == SATURN_PROC_INVALID)
            fprintf(stderr, "vdp1 invalid f=%llu start=%llu cmds=%llu cost=%llu drawn=%llu last=%03x span_us=%.1f cpu_us=%.1f\n",
                    (unsigned long long)s->state.frame, (unsigned long long)start_frame,
                    (unsigned long long)commands, (unsigned long long)cost,
                    (unsigned long long)pixels, command, span_us, host_us);
        else if (phase == SATURN_PROC_DONE)
            fprintf(stderr, "vdp1 end f=%llu start=%llu cmds=%llu cost=%llu drawn=%llu last=%03x span_us=%.1f cpu_us=%.1f\n",
                    (unsigned long long)s->state.frame, (unsigned long long)start_frame,
                    (unsigned long long)commands, (unsigned long long)cost,
                    (unsigned long long)pixels, command, span_us, host_us);
    } else if (phase == SATURN_PROC_DONE && (vdp_dbg_level() || vdp2_dbg()))
        fprintf(stderr, "vdp2 f=%llu mode=%ux%u us=%.1f tvm=%04x bgon=%04x chctla=%04x chctlb=%04x pnc=%04x,%04x,%04x,%04x plsz=%04x prina=%04x prinb=%04x prinr=%04x ccctl=%04x wctl=%04x,%04x,%04x,%04x,%04x rpmd=%04x\n",
                (unsigned long long)s->state.frame, (unsigned)(command >> 16), (unsigned)(command & 0xffff), span_us,
                reg(s, 0x00), reg(s, 0x20), reg(s, 0x28), reg(s, 0x2a),
                reg(s, 0x30), reg(s, 0x32), reg(s, 0x34), reg(s, 0x36), reg(s, 0x3a),
                reg(s, 0xf8), reg(s, 0xfa), reg(s, 0xfc), reg(s, 0xec),
                reg(s, 0xd0), reg(s, 0xd2), reg(s, 0xd4), reg(s, 0xd6), reg(s, 0xd8), reg(s, 0xb0));
    (void)name;
}

void saturn_vdp2_report(Saturn *s, unsigned width, unsigned height, double host_us)
{
    vdp_proc(s, SATURN_PROC_VDP2, SATURN_PROC_DONE, 0, width << 16 | height,
             s->state.frame, 1, 0, (uint64_t)width * height, 0.0, host_us);
}

static unsigned r16(const uint8_t *p, unsigned o) { return (unsigned)p[o] << 8 | p[o + 1]; }
// VDP1 vertices are signed 13-bit values, local origins use 11 bits.
static int signed_field(unsigned value, unsigned sign)
{
    return (int)(value & (sign - 1)) - (int)(value & sign);
}
static unsigned v2w(const Saturn *s, unsigned o) { return r16(s->state.vdp2, o & VRAM_MASK & ~1u); }
static unsigned v2l(const Saturn *s, unsigned o) { return v2w(s, o) << 16 | v2w(s, o + 2); }
static unsigned reg(const Saturn *s, unsigned o) { return r16(s->state.vdp2_regs, o); }

static uint32_t rgb555(unsigned w)
{
    const unsigned r = w & 31, g = (w >> 5) & 31, b = (w >> 10) & 31;
    // VDP2 aligns five-bit channels to bits 7:3 before color calculation.
    return 0xff000000u | (r << 19) | (g << 11) | (b << 3);
}

// Colour RAM: the RAMCTL mode picks the entry format.
static uint32_t cram_color(const Saturn *s, unsigned idx)
{
    const unsigned mode = (reg(s, 0x0e) >> 12) & 3;
    if (mode >= 2) {
        const uint8_t *p = s->state.cram + ((idx & 0x3ff) << 2);
        return 0xff000000u | ((uint32_t)p[3] << 16) | ((uint32_t)p[2] << 8) | p[1];
    }
    return rgb555(r16(s->state.cram, (idx & (mode ? 0x7ffu : 0x3ffu)) << 1));
}

// ---------------------------------------------------------------- VDP1 ----------------------------------------

typedef struct {
    uint8_t *fb;                  // sprite frame buffer, big-endian bytes as on the bus; NULL = timing only
    const uint8_t *vram;          // the VDP1 memory the commands and their textures are read from
    unsigned bits8;               // TVMR 8 bits a pixel (high-resolution TVM 1 or rotation 8 TVM 3)
    unsigned tvm;                 // TVMR TVM 0..4 (normal, high-res, rotation 16/8, HDTV)
    unsigned stride, fb_w, fb_h;  // frame buffer row stride in bytes and plane bounds
    unsigned eos;                 // FBCR.EOS: high speed shrink reads the odd columns
    unsigned lace;                // FBCR.DIE (8) and DIL (4): only the lines of one field are drawn, at half height
    int sys_x, sys_y;             // system clipping (inclusive)
    int usr_x0, usr_y0, usr_x1, usr_y1;
    int loc_x, loc_y;
    unsigned cost;                // cycles the command being executed has spent
    unsigned cur_cmd;             // diagnostic: command address the current draw belongs to
    unsigned long drawn;          // diagnostic: pixels plotted for the current command
    int stat;                     // diagnostic: log per-command pixel counts and cost
    const SaturnVdp1Device *device;   // set: the shapes go there, nothing is drawn here
    unsigned buffer;              // the frame buffer the device draws into
} V1;

// Saturnus charges one cycle for every pixel the rasteriser steps over, plus five when the
// color mode has to read the destination word first (MSBOn: see vdp1_common.h PlotPixel).
static unsigned v1_pixel_cost(unsigned pmod) { return 1u + (((pmod & 0x8000) || (pmod & 1)) ? 5u : 0u); }

// Diagnostic: DEEPEEL_SAT_V1PX="x,y[;x,y...]" (frame-buffer pixels) reports every command that plots one of them,
// and the value the compositor reads for it each frame (see the VDP2 sprite layer).
static int v1_probe_n = -1, v1_probe_x[8], v1_probe_y[8];
static unsigned long long v1_probe_frame; static unsigned v1_probe_fb;
static void v1_probe_init(void)
{
    v1_probe_n = 0;
    const char *e = getenv("DEEPEEL_SAT_V1PX");
    while (e && *e && v1_probe_n < 8) {
        int a, b, n = 0;
        if (sscanf(e, "%d,%d%n", &a, &b, &n) < 2) break;
        v1_probe_x[v1_probe_n] = a; v1_probe_y[v1_probe_n++] = b; e += n;
        if (*e == ';') e++;
    }
}

static inline void v1_plot(V1 *v, int x, int y, unsigned pmod, uint16_t col)
{
    if (!v->fb) return;
    const unsigned fw = v->fb_w ? v->fb_w : (v->bits8 ? 1024u : 512u);
    const unsigned fh = v->fb_h ? v->fb_h : (v->tvm == 3u ? 512u : 256u);
    const unsigned stride = v->stride ? v->stride : (v->tvm == 3u ? 512u : 1024u);
    if (x < 0 || y < 0 || x > v->sys_x || y > v->sys_y || (unsigned)x >= fw || (unsigned)y >= (v->lace & 8u ? 512u : fh)) return;
    if (v1_probe_n < 0) v1_probe_init();
    for (int i = 0; i < v1_probe_n; i++)   // diagnostic: DEEPEEL_SAT_V1PX (see v1_probe_init)
        if (v1_probe_x[i] == x && v1_probe_y[i] == y)
            fprintf(stderr, "v1px f=%llu fb=%u (%d,%d) cmd=%03x pmod=%04x col=%04x\n", v1_probe_frame, v1_probe_fb, x, y, v->cur_cmd >> 2, pmod, col);
    if (pmod & 0x400) {           // user clipping enabled; bit 9 selects "draw outside"
        const int in = x >= v->usr_x0 && x <= v->usr_x1 && y >= v->usr_y0 && y <= v->usr_y1;
        if (((pmod >> 9) & 1) ? in : !in) return;
    }
    if ((pmod & 0x100) && ((x ^ y) & 1)) return;   // mesh: checkerboard
    if (v->lace & 8u) {            // double interlace: clips and mesh go by the line of the whole picture
        if ((unsigned)(y & 1) != (v->lace >> 2 & 1u)) return;
        y >>= 1;
    }
    if (v->bits8) {   // the low byte of the colour; there is no colour calculation in this mode
        // MSB ON is not to be used with 8 bits a pixel (ST-013): the colour is written as without it.
        v->fb[y * stride + x] = (uint8_t)col;
        v->drawn++;
        return;
    }
    uint8_t *p = &v->fb[y * stride + x * 2];
    if (pmod & 0x8000u) {   // MSB ON (ST-013 p.97): bit 15 of the dot already there; the part's colour is not written
        p[0] |= 0x80;
        v->drawn++;
        return;
    }
    uint16_t pix = col;
    // PMOD bit 0 = half-background (read the destination), bit 1 = half-foreground.
    // Same 16-bit blend as Saturnus vdp1_common.h PlotPixel.
    if (pmod & 1u) {
        const uint16_t bg = (uint16_t)((unsigned)p[0] << 8 | p[1]);
        if (bg & 0x8000u) {
            if (pmod & 2u)
                pix = (uint16_t)((((unsigned)pix + bg) - ((pix ^ bg) & 0x8421u)) >> 1);
            else
                pix = (uint16_t)(((bg & 0x7bdeu) >> 1) | (bg & 0x8000u));
        } else if (!(pmod & 2u)) {
            pix = bg;
        }
    } else if (pmod & 2u) {
        pix = (uint16_t)(((pix & 0x7bdeu) >> 1) | (pix & 0x8000u));
    }
    p[0] = (uint8_t)(pix >> 8);
    p[1] = (uint8_t)pix;
    v->drawn++;
}

static int iabs(int a) { return a < 0 ? -a : a; }
static int imax(int a, int b) { return a > b ? a : b; }

static unsigned v1_texel(const uint8_t *m, unsigned pmod, unsigned colr, unsigned src, unsigned w, unsigned u, unsigned v, int *opaque, int *end_code)
{
    const unsigned mode = (pmod >> 3) & 7, spd = (pmod >> 6) & 1;
    unsigned code, out;
    switch (mode) {
    case 0: case 1:
        code = m[(src + v * (w >> 1) + (u >> 1)) & VRAM_MASK];
        code = (u & 1) ? code & 15 : code >> 4;
        out = mode == 0 ? (colr & 0xfff0) | code : r16(m, ((colr << 3) + code * 2) & VRAM_MASK);
        break;
    case 2: case 3: case 4:
        code = m[(src + v * w + u) & VRAM_MASK];
        out = mode == 2 ? (colr & 0xffc0) | (code & 0x3f) : mode == 3 ? (colr & 0xff80) | (code & 0x7f) : (colr & 0xff00) | code;
        break;
    default:
        code = out = r16(m, (src + (v * w + u) * 2) & VRAM_MASK);
        break;
    }
    *end_code = !(pmod & 0x80) &&
        (mode <= 1 ? code == 0xf : mode <= 4 ? code == 0xff : (code & 0xc000) == 0x4000);
    *opaque = spd || (mode <= 4 ? code != 0 : code >= 0x4000);
    return out;
}

// One side of a polygon or distorted sprite, walked the way the VDP1 does it: a Bresenham stepper per axis, both
// paced by the longer side of the quad (Saturnus EdgeStepper).  The Gouraud ramp along the edge follows the
// paces actually taken.
typedef struct { int x, y, xi, yi, xe, xei, xea, ye, yei, yea, d, di, da; } V1Edge;

static void v1_edge_init(V1Edge *e, int x0, int y0, int x1, int y1, int dmax)
{
    const int dx = x1 - x0, dy = y1 - y0, ax = iabs(dx), ay = iabs(dy), m = imax(ax, ay);
    e->x = x0; e->xi = dx >= 0 ? 1 : -1; e->xe = m + (dy >= 0) - 1; e->xei = 2 * ax; e->xea = 2 * m;
    e->y = y0; e->yi = dy >= 0 ? 1 : -1; e->ye = m + (dx >= 0) - 1; e->yei = 2 * ay; e->yea = 2 * m;
    e->d = -dmax; e->di = 2 * m; e->da = 2 * dmax;
}

static int v1_edge_step(V1Edge *e)   /* whether it paced */
{
    e->d += e->di;
    if (e->d < 0) return 0;
    e->d -= e->da;
    e->xe -= e->xei;
    if (e->xe < 0) { e->x += e->xi; e->xe += e->xea; }
    e->ye -= e->yei;
    if (e->ye < 0) { e->y += e->yi; e->ye += e->yea; }
    return 1;
}

// Sample texel and shade ramps at cell centres when shrinking. When
// expanding, keep both endpoints. Reverse ramps resolve ties in reverse.
// Position i of `length` from a to b, for i = 0, 1, 2...: a division to start, its quotient and rest carried from one
// step to the next.
typedef struct { int value, sign, whole, part, rest, limit; } V1Ramp;

static inline V1Ramp v1_ramp_start(int a, int b, int length)
{
    const int delta = iabs(b - a), reverse = b < a;
    V1Ramp r = {a, reverse ? -1 : 1, 0, 0, 0, 1};
    if (!delta) return r;
    const int fit = length <= delta, step = 2 * (fit ? delta + 1 : delta), first = fit ? delta + 1 - reverse : length - 2 + reverse;
    r.limit = 2 * (fit ? length : length - 1);
    r.whole = (step / r.limit) * r.sign;
    r.part = step % r.limit;
    r.value += (first / r.limit) * r.sign;
    r.rest = first % r.limit;
    return r;
}

static inline void v1_ramp_step(V1Ramp *r)
{
    r->rest += r->part;
    const int carry = r->rest >= r->limit;
    r->rest -= carry ? r->limit : 0;
    r->value += r->whole + (carry ? r->sign : 0);
}

/* Colour calculation modes 4, 6 and 7 shade (ST-013 p.95), then halve or blend as their low bits say; 5 is prohibited. */
static inline int v1_shaded(unsigned pmod) { return (pmod & 4) && (pmod & 3) != 1; }

static unsigned v1_gouraud(unsigned color, unsigned shade)
{
    unsigned result = color & 0x8000;
    for (unsigned k = 0; k < 15; k += 5) {
        int value = (int)((color >> k) & 31) + (int)((shade >> k) & 31) - 16;
        result |= (unsigned)(value < 0 ? 0 : value > 31 ? 31 : value) << k;
    }
    return result;
}

/* The three ramps of a Gouraud row stepped at once, a 16-bit lane each: red in the low one.  Lengths under 16384. */
#define V1_LANES UINT64_C(0x000100010001)
typedef struct {
    uint64_t shade;                    /* value + 0x7ff0: with a colour added, bit 15 says the sum reaches 16 */
    uint64_t rest, part, limit;        /* rest + 0x8000 - limit: bit 15 is the carry */
    uint64_t whole, up, down;          /* the plain step of the three, a sum of signed lanes; the carry's direction */
} V1Light;

static inline __attribute__((always_inline)) V1Light v1_light_start(const V1Ramp ramp[3])
{
    V1Light l = {0};
    for (unsigned k = 0; k < 3; k++) {
        const V1Ramp *r = &ramp[k];
        const unsigned at = 16 * k;
        l.shade += (uint64_t)(r->value + 0x7ff0) << at;
        l.rest += (uint64_t)(r->rest + 0x8000 - r->limit) << at;
        l.part += (uint64_t)r->part << at;
        l.limit += (uint64_t)r->limit << at;
        l.whole += (uint64_t)(int64_t)r->whole << at;
        *(r->sign > 0 ? &l.up : &l.down) |= UINT64_C(1) << at;
    }
    return l;
}

static inline void v1_light_step(V1Light *l)
{
    l->rest += l->part;
    const uint64_t carry = l->rest >> 15 & V1_LANES;
    l->rest -= ((carry << 16) - carry) & l->limit;
    l->shade += l->whole + (carry & l->up) - (carry & l->down);
}

/* v1_gouraud with the shade of the ramps */
static inline __attribute__((always_inline)) unsigned v1_light_apply(const V1Light *l, unsigned color)
{
    const uint64_t c = color & 0x7fffu;
    const uint64_t sum = ((c | c << 11 | c << 22) & 31u * V1_LANES) + l->shade;
    const uint64_t kept = sum >> 15 & V1_LANES;                              /* else below zero */
    uint64_t v = sum & ((kept << 6) - kept);
    const uint64_t over = v >> 5 & V1_LANES;
    v = (v | ((over << 5) - over)) & 31u * V1_LANES;
    return (unsigned)((v | v >> 11 | v >> 22) & 0x7fffu) | (color & 0x8000u);
}

/* The ramp `n` steps further. */
static inline void v1_ramp_skip(V1Ramp *r, int n)
{
    const int sum = r->rest + r->part * n;
    r->value += r->whole * n + (sum / r->limit) * r->sign;
    r->rest = sum % r->limit;
}

/* The part of a row inside a clip rectangle: positions first..last of 0..span.  A position is a major step, with the pixel
 * a minor step squeezes past before its own. */
typedef struct {
    int first, last;
    int before;                        /* minor steps taken before `first` */
    int bare;                          /* `first` has a squeezed pixel, outside the clip */
    int tail;                          /* the squeezed pixel of last + 1 is inside: drawn, then the row stops */
    unsigned stepped;                  /* pixels charged */
} V1Cut;

/* The clip as distances along the row: major positions [major_lo, major_hi], minor steps [minor_lo, minor_hi].
 * ahead: the squeezed pixel has the new minor and the old major coordinate, else the reverse.
 * 0: no position is inside (the row may still cut a corner with a squeezed pixel). */
static int v1_cut(V1Cut *cut, int span, int minor, int major_lo, int major_hi, int minor_lo, int minor_hi, int ahead)
{
#define V1_STEPS(j) ((2 * (j) * minor + span - 1) / (2 * span))              /* minor steps once at position j */
#define V1_REACH(c) ((2 * span * (c) - span + 2 * minor) / (2 * minor))      /* the first position with c of them, c > 0 */
    int first = major_lo > 0 ? major_lo : 0, last = major_hi < span ? major_hi : span;
    if (minor_hi < 0 || minor_lo > minor) return 0;
    if (minor_lo > 0) { const int j = V1_REACH(minor_lo); if (j > first) first = j; }
    if (minor_hi < minor) { const int j = V1_REACH(minor_hi + 1) - 1; if (j < last) last = j; }
    if (first > last) return 0;
    cut->first = first; cut->last = last;
    cut->before = first ? V1_STEPS(first - 1) : 0;
    const int at_first = V1_STEPS(first), at_last = V1_STEPS(last);
    cut->bare = at_first > cut->before && (ahead ? first - 1 < major_lo : cut->before < minor_lo);
    cut->tail = last < span && V1_STEPS(last + 1) > at_last && (ahead ? at_last < minor_hi : last < major_hi);
    cut->stepped = (unsigned)(last + 1 + at_last + cut->tail);
    return 1;
#undef V1_STEPS
#undef V1_REACH
}

/* A row whose drawn pixels all lie inside the clip, on a frame buffer, without outside clipping: the same pixels and the
 * same cost as the loop of v1_quad, with the format, the shading, the blend and the mesh known when compiled. */
typedef struct {
    const uint8_t *fb;                 /* the mesh goes by the place in the frame buffer */
    uint8_t *at;                       /* the pixel before the first one */
    const uint8_t *vram;
    int span, err, einc, eadj;
    int major, minor, extra;           /* byte steps; extra: the squeezed pixel, from the position after the major step */
    V1Ramp texel, light[3];
    unsigned base, bank, bank_mask, solid, last_u, stop;   /* stop: the end code that ends the row, 0 for none */
    int spd, ecd;                      /* every code is opaque; end codes stop the row */
    const uint16_t *lut;               /* 16 colours: the colours of a 4-bit code */
} V1Row;
enum { V1_NONE, V1_NIBBLE, V1_BYTE, V1_WORD };
enum { V1_MSB_ON = 4 };                /* v1_put: beside the four colour calculations of PMOD bits 0-1 */

static inline __attribute__((always_inline)) void v1_put(uint8_t *p, unsigned pix, const unsigned blend)
{
    if (blend == V1_MSB_ON) { p[0] |= 0x80; return; }
    if (blend) {
        const unsigned bg = (unsigned)p[0] << 8 | p[1];
        if (blend == 2) pix = ((pix & 0x7bdeu) >> 1) | (pix & 0x8000u);
        else if (bg & 0x8000u) pix = blend == 3 ? ((pix + bg) - ((pix ^ bg) & 0x8421u)) >> 1 : ((bg & 0x7bdeu) >> 1) | (bg & 0x8000u);
        else if (blend == 1) pix = bg;
    }
    p[0] = (uint8_t)(pix >> 8);
    p[1] = (uint8_t)pix;
}

/* The number of pixels stepped over; *drawn: those written. */
static inline __attribute__((always_inline)) unsigned v1_row(const V1Row *r, unsigned long *drawn, const unsigned format, const int gouraud, const unsigned blend, const int mesh)
{
    uint8_t *at = r->at;
    const uint8_t *m = r->vram;
    V1Ramp texel = r->texel;
    V1Light light = {0};
    if (gouraud) light = v1_light_start(r->light);
    unsigned last_u = r->last_u, ends = 0, stepped = 0, written = 0;
    int err = r->err;
    const int einc = r->einc, eadj = r->eadj, spd = r->spd, ecd = r->ecd;
    const ptrdiff_t major = r->major, minor = r->minor, extra = r->extra;
    for (int left = r->span; ; left--) {
        at += major;
        uint8_t *squeezed = NULL;
        if (err >= 0) { squeezed = at + extra; at += minor; err += eadj; }
        err += einc;
        unsigned col = r->solid;
        int plot = 1;
        if (format != V1_NONE) {
            const unsigned u = (unsigned)texel.value;
            int end;
            if (format == V1_NIBBLE) {
                const unsigned pair = m[(r->base + (u >> 1)) & VRAM_MASK], code = u & 1 ? pair & 15 : pair >> 4;
                col = r->lut[code]; plot = code != 0; end = code == 15;
            } else if (format == V1_BYTE) {
                const unsigned code = m[(r->base + u) & VRAM_MASK];
                col = r->bank | (code & r->bank_mask); plot = code != 0; end = code == 0xff;
            } else {
                col = r16(m, (r->base + u * 2) & VRAM_MASK); plot = col >= 0x4000; end = (col & 0xc000) == 0x4000;
            }
            plot |= spd;
            end &= ecd;
            if (end) {
                if (u != last_u && ++ends == r->stop) break;
                plot = 0;
            }
            last_u = u;
        }
        stepped += 1u + (squeezed != NULL);
        if (plot) {
            if (gouraud) col = v1_light_apply(&light, col);
#define V1_SHOWN(p) (!mesh || !(((p) - r->fb) >> 1 & 1) == !(((p) - r->fb) >> 10 & 1))
            if (squeezed && V1_SHOWN(squeezed)) { v1_put(squeezed, col, blend); written++; }
            if (V1_SHOWN(at)) { v1_put(at, col, blend); written++; }
#undef V1_SHOWN
        }
        if (!left) break;
        if (format != V1_NONE) v1_ramp_step(&texel);
        if (gouraud) v1_light_step(&light);
    }
    *drawn += written;
    return stepped;
}

static unsigned v1_row_run(const V1Row *r, unsigned long *drawn, unsigned kind)
{
#define V1_BLENDS(format, mesh) \
    case (mesh) * 32 + (format) * 8 + 0: return v1_row(r, drawn, format, 0, 0, mesh); \
    case (mesh) * 32 + (format) * 8 + 1: return v1_row(r, drawn, format, 0, 1, mesh); \
    case (mesh) * 32 + (format) * 8 + 2: return v1_row(r, drawn, format, 0, 2, mesh); \
    case (mesh) * 32 + (format) * 8 + 3: return v1_row(r, drawn, format, 0, 3, mesh); \
    case (mesh) * 32 + (format) * 8 + 4: return v1_row(r, drawn, format, 1, 0, mesh); \
    case (mesh) * 32 + (format) * 8 + 5: return v1_row(r, drawn, format, 0, V1_MSB_ON, mesh); \
    case (mesh) * 32 + (format) * 8 + 6: return v1_row(r, drawn, format, 1, 2, mesh); \
    case (mesh) * 32 + (format) * 8 + 7: return v1_row(r, drawn, format, 1, 3, mesh);
#define V1_KIND(format) V1_BLENDS(format, 0) V1_BLENDS(format, 1)
    switch (kind) {
    V1_KIND(V1_NONE) V1_KIND(V1_NIBBLE) V1_KIND(V1_BYTE) V1_KIND(V1_WORD)
    }
#undef V1_BLENDS
#undef V1_KIND
    return 0;
}

/* ---- the time of a row without its pixels ---- */
static inline int v1_end_code(const uint8_t *m, unsigned format, unsigned base, unsigned u)
{
    if (format == V1_NIBBLE) { const unsigned pair = m[(base + (u >> 1)) & VRAM_MASK]; return (u & 1 ? pair & 15 : pair >> 4) == 15; }
    if (format == V1_BYTE) return m[(base + u) & VRAM_MASK] == 0xff;
    return (m[(base + u * 2) & VRAM_MASK] & 0xc0) == 0x40;
}

/* Whether a texture row holds the two end codes that stop a line. */
static int v1_row_ends(const uint8_t *m, unsigned format, unsigned base, unsigned w)
{
    unsigned u = 0, ends = 0;
    const unsigned bytes = format == V1_NIBBLE ? w >> 1 : w, at = base & VRAM_MASK;
    if (format != V1_WORD && at + bytes <= VRAM_MASK + 1u) for (; u + 8 <= bytes; u += 8) {   /* codes of all ones, eight bytes at once */
        uint64_t x;
        memcpy(&x, m + at + u, 8);
        x &= x >> 1; x &= x >> 2;
        if (format == V1_NIBBLE) x &= UINT64_C(0x1111111111111111);
        else x &= x >> 4 & UINT64_C(0x0101010101010101);
        if (!x) continue;
        ends += 1u + ((x & (x - 1)) != 0);
        if (ends >= 2) return 1;
    }
    if (format == V1_NIBBLE) u *= 2;
    for (; u < w; u++) if (v1_end_code(m, format, base, u) && ++ends == 2) return 1;
    return 0;
}

/* The pixels v1_row steps over in a row its texture stops. */
static unsigned v1_row_stepped(const uint8_t *m, unsigned format, unsigned base, V1Ramp texel, unsigned last_u, int span, int minor)
{
    unsigned ends = 0, stepped = 0;
    int err = -span - 1;
    for (int left = span; ; left--) {
        const int squeezed = err >= 0;
        if (squeezed) err -= 2 * span;
        err += 2 * minor;
        const unsigned u = (unsigned)texel.value;
        if (u != last_u && v1_end_code(m, format, base, u) && ++ends == 2) break;
        last_u = u;
        stepped += 1u + (unsigned)squeezed;
        if (!left) break;
        v1_ramp_step(&texel);
    }
    return stepped;
}

// Hands a quad (or a line: two corners) to the device, in the layout of saturn_vdp.h.  `shade`: the Gouraud colours of
// the corners (of a line: of its two ends, then zeroes), NULL when the part is not shaded.
static int v1_has_end_code(const uint8_t *vram, uint32_t src, unsigned tw, unsigned th, unsigned format);
static void v1_shape(V1 *v, const int *p, unsigned corners, unsigned kind, unsigned ctrl, unsigned pmod, unsigned colr, unsigned src, unsigned tw, unsigned th, const unsigned shade[4])
{
    if (kind == SATURN_VDP1_TEXTURED && (!tw || !th)) return;
    uint32_t w[SATURN_VDP1_SHAPE_WORDS] = {0};
    int x0 = p[0], y0 = p[1], x1 = x0, y1 = y0;
    for (unsigned i = 0; i < corners; i++) {
        const int x = p[i * 2], y = p[i * 2 + 1];
        w[i] = ((unsigned)x & 0xffff) | (unsigned)y << 16;
        if (x < x0) x0 = x;
        if (x > x1) x1 = x;
        if (y < y0) y0 = y;
        if (y > y1) y1 = y;
    }
    const int margin = v->device->margin;
    if (x1 < -margin || y1 < 0 || x0 > v->sys_x + margin || y0 > v->sys_y || x0 > 511 + margin || y0 > 255) return;
    if (kind == SATURN_VDP1_TEXTURED && !(pmod & 0x80) && !v1_has_end_code(v->vram, src & VRAM_MASK, tw, th, pmod >> 3 & 7)) pmod |= 0x80;
    w[4] = ctrl | pmod << 16; w[5] = colr | kind << 16;
    w[6] = (src & VRAM_MASK) | (v->eos ? 0x80000000u : 0); w[7] = tw | th << 16;
    if (shade)
        for (unsigned i = 0; i < 4; i++) w[8 + i / 2] |= shade[i] << (i & 1) * 16;
    w[10] = (unsigned)v->sys_x | (unsigned)v->sys_y << 16;
    w[11] = (unsigned)v->usr_x0 | (unsigned)v->usr_y0 << 16; w[12] = (unsigned)v->usr_x1 | (unsigned)v->usr_y1 << 16;
    w[13] = ((unsigned)x0 & 0xffff) | (unsigned)y0 << 16; w[14] = ((unsigned)x1 & 0xffff) | (unsigned)y1 << 16;
    v->device->shape(v->device->user, v->buffer, w);
}

/* The four corners inside the clip: every row is. */
static int v1_all_inside(const V1 *v, const int p[8], unsigned pmod)
{
    int x0 = 0, y0 = 0, x1 = v->sys_x, y1 = v->sys_y;
    if ((pmod & 0x600) == 0x400) { x0 = imax(x0, v->usr_x0); y0 = imax(y0, v->usr_y0); x1 = v->usr_x1 < x1 ? v->usr_x1 : x1; y1 = v->usr_y1 < y1 ? v->usr_y1 : y1; }
    int in = 1;
    for (unsigned i = 0; i < 8; i += 2) in &= (p[i] >= x0) & (p[i] <= x1) & (p[i + 1] >= y0) & (p[i + 1] <= y1);
    return in;
}

/* The pixels stepped over by the rows of such a quad: a row makes its major steps, and squeezes past a pixel at each minor one. */
static unsigned v1_rows_stepped(const V1Edge walk[2], const int p[8], int extent)
{
    const unsigned rows = (unsigned)extent + 1u;
    if (p[6] - p[0] == p[4] - p[2] && p[7] - p[1] == p[5] - p[3])            /* parallel edges move together */
        return rows * (unsigned)(iabs(p[2] - p[0]) + iabs(p[3] - p[1]) + 1);
    V1Edge a = walk[0], b = walk[1];
    unsigned stepped = rows + (unsigned)(iabs(b.x - a.x) + iabs(b.y - a.y));
    for (int i = 0; i < extent; i++) {
        v1_edge_step(&a);
        v1_edge_step(&b);
        stepped += (unsigned)(iabs(b.x - a.x) + iabs(b.y - a.y));
    }
    return stepped;
}

static void v1_quad(V1 *v, const int p[8], unsigned ctrl, unsigned pmod, unsigned colr, unsigned src, unsigned tw, unsigned th, int textured, unsigned grda)
{
    int gouraud = v1_shaded(pmod);
    unsigned shade[4];
    if (gouraud) for (unsigned i = 0; i < 4; i++) shade[i] = r16(v->vram, (grda + i * 2) & VRAM_MASK);
    if (v->device) { v1_shape(v, p, 4, textured ? SATURN_VDP1_TEXTURED : SATURN_VDP1_PLAIN, ctrl, pmod, colr, src, tw, th, gouraud ? shade : NULL); return; }
    if (textured && (!tw || !th)) return;
    if ((pmod & 7) == 4) v->cost += 4;                    // gouraud table read (vdp1_sprite.cpp); modes 6-7 not measured
    if (!v->fb) gouraud = 0;                              // timing only: the shade costs nothing more
    if (((pmod >> 3) & 7) == 1) v->cost += 16;            // CLUT load
    const unsigned per_row = (pmod & 0x800) ? 8u : 12u;   // DrawLine: 4 for the pre-clip (not with PCD) + 8 setup
    const unsigned per_pixel = v1_pixel_cost(pmod);
    const int len0 = imax(iabs(p[6] - p[0]), iabs(p[7] - p[1])), len1 = imax(iabs(p[4] - p[2]), iabs(p[5] - p[3]));
    const int extent = imax(len0, len1);
    V1Edge edge_walk[2];
    v1_edge_init(&edge_walk[0], p[0], p[1], p[6], p[7], extent);
    v1_edge_init(&edge_walk[1], p[2], p[3], p[4], p[5], extent);
    const int length[2] = {len0, len1};
    if (!v->fb && (!textured || pmod & 0x80) && v1_all_inside(v, p, pmod)) {   // the time alone, and no texture stops a row
        v->cost += v1_rows_stepped(edge_walk, p, extent) * per_pixel + (unsigned)(extent + 1) * per_row;
        return;
    }
    V1Ramp side[2][3], column = {0};     // the shade along each edge, the texture row
    if (gouraud) for (int k = 0; k < 2; k++) for (unsigned c = 0; c < 3; c++)
        side[k][c] = v1_ramp_start((shade[k] >> 5 * c) & 31, (shade[3-k] >> 5 * c) & 31, length[k] + 1);
    if (textured) column = v1_ramp_start(ctrl & 32 ? (int)th - 1 : 0, ctrl & 32 ? 0 : (int)th - 1, extent + 1);
    // Rows that v1_row can draw, when they lie inside the clip
    const unsigned mode = (pmod >> 3) & 7;
    const unsigned format = !textured ? V1_NONE : mode <= 1 ? V1_NIBBLE : mode <= 4 ? V1_BYTE : V1_WORD;
    const unsigned kind = (pmod & 0x100 ? 32 : 0) + format * 8 + (pmod & 0x8000 ? 5 : gouraud ? pmod & 7 : pmod & 3);
    if (v1_probe_n < 0) v1_probe_init();
    const int direct = v->fb && !v->bits8 && !(v->lace & 8u) && !v1_probe_n && (pmod & 0x600) != 0x600;   // the row runs write 16-bit words
    uint16_t lut[16];
    if (direct && format == V1_NIBBLE) for (unsigned c = 0; c < 16; c++)
        lut[c] = (uint16_t)(mode ? r16(v->vram, ((colr << 3) + c * 2) & VRAM_MASK) : (colr & 0xfff0) | c);
    V1Row row = { .fb = v->fb, .vram = v->vram, .solid = colr, .last_u = tw, .spd = (pmod >> 6) & 1, .ecd = !(pmod & 0x80), .lut = lut,
                  .bank_mask = mode == 2 ? 0x3f : mode == 3 ? 0x7f : 0xff, .bank = colr & (mode == 2 ? 0xffc0 : mode == 3 ? 0xff80 : 0xff00) };
    const unsigned row_bytes = format == V1_NIBBLE ? tw >> 1 : format == V1_WORD ? tw * 2 : tw;
    unsigned ends_row = ~0u; int ends_two = 0;   // the texture row last searched for end codes
    for (int i = 0; i <= extent; i++) {
        if (i) {
            for (int k = 0; k < 2; k++)
                if (v1_edge_step(&edge_walk[k]) && gouraud) for (unsigned c = 0; c < 3; c++) v1_ramp_step(&side[k][c]);
            if (textured) v1_ramp_step(&column);
        }
        int x[2], y[2];
        unsigned edge[2] = {0};
        for (int k = 0; k < 2; k++) {
            x[k] = edge_walk[k].x;
            y[k] = edge_walk[k].y;
            if (gouraud) edge[k] = (unsigned)(side[k][0].value | side[k][1].value << 5 | side[k][2].value << 10);
        }
        int sx = x[1] - x[0], sy = y[1] - y[0];
        int span = imax(iabs(sx), iabs(sy));
        // Saturnus DrawLine clips on the user rectangle when only that is enabled (inside mode), else on the system clip.
        const int user_in = (pmod & 0x400) && !((pmod >> 9) & 1);
        const int cx0 = user_in ? v->usr_x0 : 0, cx1 = user_in ? v->usr_x1 : v->sys_x;
        const int cy0 = user_in ? v->usr_y0 : 0, cy1 = user_in ? v->usr_y1 : v->sys_y;
        const int pre_clipped = (x[0] < cx0 && x[1] < cx0) || (x[0] > cx1 && x[1] > cx1) ||
                                (y[0] < cy0 && y[1] < cy0) || (y[0] > cy1 && y[1] > cy1);
        // Saturnus DrawLine: 4 cycles for the pre-clip test, and a row outside the clip stops there; otherwise +8 for
        // the line setup (the pre-clip is skipped, so 8 only, with PCD) and one cycle per stepped pixel.
        if (pre_clipped && !(pmod & 0x800)) { v->cost += 4; continue; }
        v->cost += per_row;
        if (pre_clipped) { v->cost += ((unsigned)span + 1) * per_pixel; continue; }
        // A horizontal row that starts outside the clip is walked from its other end (Saturnus DrawLine `swapped`).
        int swapped = 0;
        if (!(pmod & 0x800) && y[0] == y[1] && (x[0] < cx0 || x[0] > cx1)) {
            const int tx = x[0]; x[0] = x[1]; x[1] = tx;
            const unsigned te = edge[0]; edge[0] = edge[1]; edge[1] = te;
            swapped = 1; sx = -sx;
        }
        const int right = (int)tw - 1;
        const unsigned tv = (unsigned)column.value;
        unsigned ends = 0, last_u = tw;
        // High speed shrink (PMOD bit 12): a row shorter than its texture reads only the even or the odd columns
        // (FBCR EOS) and end codes no longer stop it (VDP1 manual; Saturnus vdp1_common.h DrawLine).
        const int hss = textured && (pmod & 0x1000) && span < right;
        const unsigned eos = hss && (v->eos);
        // The row is a Bresenham line with the VDP1's anti-gap rule: a diagonal step also plots the pixel it
        // squeezed past (Saturnus DrawLine with AA), so adjacent rows and polygons leave no hairline cracks.
        const int major_y = iabs(sy) > iabs(sx);
        const int xi = sx >= 0 ? 1 : -1, yi = sy >= 0 ? 1 : -1;
        const int einc = 2 * (major_y ? iabs(sx) : iabs(sy)), eadj = -2 * span;
        int err = -span - 1, cx = x[0], cy = y[0];
        if (major_y) cy -= yi; else cx -= xi;
        // Saturnus drawn_ac ("drawn all-clipped"): a row keeps stepping while every pixel so far was clipped, and
        // stops at the first clipped pixel after it drew; each stepped pixel costs one cycle (more with MSBOn).
        int drawn_ac = 1, stop = 0;
        const int x_lo = x[0] < x[1] ? x[0] : x[1], x_hi = x[0] ^ x[1] ^ x_lo, y_lo = y[0] < y[1] ? y[0] : y[1], y_hi = y[0] ^ y[1] ^ y_lo;
        const int inside = x_lo >= 0 && y_lo >= 0 && x_hi <= v->sys_x && y_hi <= v->sys_y &&
                           (!user_in || (x_lo >= cx0 && x_hi <= cx1 && y_lo >= cy0 && y_hi <= cy1));
        int sampled = textured, stops = 0;       // the row needs its texture: always to draw, else only if it stops the row
        if (textured && (!v->fb || !inside)) {
            if (!hss && !(pmod & 0x80)) {
                if (tv != ends_row) { ends_row = tv; ends_two = v1_row_ends(v->vram, format, src + tv * row_bytes, tw); }
                stops = ends_two;
            }
            if (!v->fb) sampled = stops;
        }
        const int minor = major_y ? iabs(sx) : iabs(sy);
        // The part of the row that is drawn; a row its texture may stop, or without any position inside, is walked below.
        V1Cut cut = { 0, span, 0, 0, 0, (unsigned)(span + 1 + minor) };   // each minor step squeezes a pixel
        int whole = inside;
        if (!inside && !stops && span) {
            const int kx0 = user_in ? imax(cx0, 0) : 0, kx1 = cx1 < v->sys_x ? cx1 : v->sys_x;
            const int ky0 = user_in ? imax(cy0, 0) : 0, ky1 = cy1 < v->sys_y ? cy1 : v->sys_y;
            const int x_near = xi > 0 ? kx0 - x[0] : x[0] - kx1, x_far = xi > 0 ? kx1 - x[0] : x[0] - kx0;
            const int y_near = yi > 0 ? ky0 - y[0] : y[0] - ky1, y_far = yi > 0 ? ky1 - y[0] : y[0] - ky0;
            whole = major_y ? v1_cut(&cut, span, minor, y_near, y_far, x_near, x_far, yi != xi ? 0 : 1)
                            : v1_cut(&cut, span, minor, x_near, x_far, y_near, y_far, yi != xi ? 1 : 0);
        }
        if (!v->fb && !sampled && whole) { v->cost += cut.stepped * per_pixel; continue; }
        const int flip = ((ctrl & 16) != 0) ^ swapped;
        const int from = flip ? right : 0, to = flip ? 0 : right;
        V1Ramp texel = {0}, light[3] = {{0}};
        if (sampled) texel = hss ? v1_ramp_start(from >> 1, to >> 1, span + 1) : v1_ramp_start(from, to, span + 1);
        if (gouraud) for (unsigned k = 0; k < 3; k++) light[k] = v1_ramp_start((edge[0] >> 5 * k) & 31, (edge[1] >> 5 * k) & 31, span + 1);
        if (!v->fb && inside) {
            v->cost += v1_row_stepped(v->vram, format, src + tv * row_bytes, texel, tw, span, minor) * per_pixel;
            continue;
        }
        if (direct && whole && (inside ? x_hi < 512 && y_hi < 256 : cx1 < 512 && cy1 < 256)) {
            const int dx = xi * 2, dy = yi * 1024;
            row.span = cut.last - cut.first; row.einc = einc; row.eadj = eadj;
            row.err = err + cut.first * einc + cut.before * eadj;
            row.major = major_y ? dy : dx;
            row.minor = major_y ? dx : dy;
            row.at = v->fb + (cy * 512 + cx) * 2 + cut.first * row.major + cut.before * row.minor;
            if (cut.bare) { row.at += row.minor; row.err += eadj; }
            row.extra = major_y ? (yi < 0 ? (xi < 0 ? 1022 : 0) : (xi > 0 ? -1022 : 0))
                                : (xi < 0 ? (yi > 0 ? 1026 : 0) : (yi < 0 ? -1026 : 0));
            row.base = src + tv * row_bytes;
            row.stop = hss ? 0 : 2;
            if (hss) { texel.value = texel.value * 2 + (int)eos; texel.whole *= 2; texel.sign *= 2; }
            row.texel = texel;
            for (unsigned k = 0; k < 3; k++) row.light[k] = light[k];
            if (cut.first) {
                if (sampled) v1_ramp_skip(&row.texel, cut.first);
                if (gouraud) for (unsigned k = 0; k < 3; k++) v1_ramp_skip(&row.light[k], cut.first);
            }
            const unsigned stepped = v1_row_run(&row, &v->drawn, kind);
            v->cost += (inside ? stepped : cut.stepped) * per_pixel;
            if (cut.tail) {
                row.at = v->fb + (cy * 512 + cx) * 2 + (cut.last + 1) * row.major + (int)(cut.stepped - (unsigned)cut.last - 2) * row.minor + row.extra;
                row.span = 0; row.err = -1;
                row.texel = texel;
                if (sampled) v1_ramp_skip(&row.texel, cut.last + 1);
                if (gouraud) for (unsigned k = 0; k < 3; k++) { row.light[k] = light[k]; v1_ramp_skip(&row.light[k], cut.last + 1); }
                v1_row_run(&row, &v->drawn, kind);
            }
            continue;
        }
        for (int j = 0; j <= span && !stop; j++) {
            if (j) {
                if (sampled) v1_ramp_step(&texel);
                if (gouraud) for (unsigned k = 0; k < 3; k++) v1_ramp_step(&light[k]);
            }
            int has_extra = 0, extra_x = 0, extra_y = 0;
            if (major_y) {
                cy += yi;
                if (err >= 0) {
                    has_extra = 1;
                    if (yi < 0) { extra_x = cx - (xi < 0); extra_y = cy + (xi < 0); }
                    else { extra_x = cx + (xi > 0); extra_y = cy - (xi > 0); }
                    err += eadj; cx += xi;
                }
            } else {
                cx += xi;
                if (err >= 0) {
                    has_extra = 1;
                    if (xi < 0) { extra_x = cx + (yi > 0); extra_y = cy + (yi > 0); }
                    else { extra_x = cx - (yi < 0); extra_y = cy - (yi < 0); }
                    err += eadj; cy += yi;
                }
            }
            err += einc;
            const int px = cx, py = cy;
            unsigned col;
            int plot = 1;
            if (sampled) {
                const unsigned tu = hss ? (unsigned)texel.value * 2u + eos : (unsigned)texel.value;
                int opaque, end_code;
                col = v1_texel(v->vram, pmod, colr, src, tw, tu, tv, &opaque, &end_code);
                if (!hss && end_code && tu != last_u) ++ends;
                last_u = tu;
                if (ends == 2) break;
                plot = opaque && !end_code;
            } else {
                col = colr;
            }
            if (gouraud) col = v1_gouraud(col, (unsigned)(light[0].value | light[1].value << 5 | light[2].value << 10));
            for (int k = has_extra ? 0 : 1; k < 2; k++) {
                const int qx = k ? px : extra_x, qy = k ? py : extra_y;
                const int clip = (unsigned)qx > (unsigned)v->sys_x || (unsigned)qy > (unsigned)v->sys_y ||
                                 (user_in && (qx < v->usr_x0 || qx > v->usr_x1 || qy < v->usr_y0 || qy > v->usr_y1));
                if (clip && !drawn_ac) { stop = 1; break; }
                drawn_ac &= clip;
                v->cost += per_pixel;
                if (plot) v1_plot(v, qx, qy, pmod, (uint16_t)col);
            }
        }
    }
}

/* A line, or a side of a polyline.  `shade`: the Gouraud colours of its two ends (ST-013 p.141), NULL when not shaded.
 * The time of the table read is not counted: not measured. */
static void v1_line(V1 *v, int x0, int y0, int x1, int y1, unsigned pmod, unsigned col, const unsigned shade[2])
{
    if (v->device) {
        const int p[4] = {x0, y0, x1, y1};
        unsigned ends[4] = {0};
        if (shade) { ends[0] = shade[0]; ends[1] = shade[1]; }
        v1_shape(v, p, 2, SATURN_VDP1_LINE, 6, pmod, col, 0, 0, 0, shade ? ends : NULL);
        return;
    }
    const int n = imax(iabs(x1 - x0), iabs(y1 - y0));
    v->cost += 2 + 12 + (unsigned)(n + 1) * v1_pixel_cost(pmod);   // CMD_Line setup + DrawLine + stepped pixels
    if (!v->fb) return;
    V1Ramp light[3] = {{0}};
    if (shade) for (unsigned k = 0; k < 3; k++) light[k] = v1_ramp_start((shade[0] >> 5 * k) & 31, (shade[1] >> 5 * k) & 31, n + 1);
    for (int i = 0; i <= n; i++) {
        unsigned dot = col;
        if (shade) {
            if (i) for (unsigned k = 0; k < 3; k++) v1_ramp_step(&light[k]);
            dot = v1_gouraud(dot, (unsigned)(light[0].value | light[1].value << 5 | light[2].value << 10));
        }
        v1_plot(v, n ? x0 + (x1 - x0) * i / n : x0, n ? y0 + (y1 - y0) * i / n : y0, pmod, (uint16_t)dot);
    }
}

/* Side `side` of a polyline (0: A to B ... 3: D to A), or the line A to B. */
static void v1_side(V1 *v, const int p[8], unsigned side, unsigned pmod, unsigned col, unsigned grda)
{
    const unsigned to = (side + 1) & 3;
    unsigned shade[2];
    if (v1_shaded(pmod)) {
        shade[0] = r16(v->vram, (grda + side * 2) & VRAM_MASK);
        shade[1] = r16(v->vram, (grda + to * 2) & VRAM_MASK);
    }
    v1_line(v, p[side * 2] + v->loc_x, p[side * 2 + 1] + v->loc_y, p[to * 2] + v->loc_x, p[to * 2 + 1] + v->loc_y,
            pmod, col, v1_shaded(pmod) ? shade : NULL);
}

// One command, the way Saturnus' Update executes it.  Returns 0 to continue, 1 for END, -1 for an
// invalid command (which stops the list without a Draw End interrupt).
static int v1_command(V1 *v, const unsigned addr)
{
    const uint8_t *m = v->vram;
    const unsigned ctrl = r16(m, addr);
    if (ctrl & 0x8000) return 1;                          // END
    if (!(ctrl & 0x4000)) {                               // SKIP bit clear: execute the command
        const unsigned pmod = r16(m, addr + 4), colr = r16(m, addr + 6), src = r16(m, addr + 8) * 8u, size = r16(m, addr + 10);
        const unsigned grda = r16(m, addr + 28) * 8u;
        int p[8];
        for (int i = 0; i < 8; i++) p[i] = signed_field(r16(m, addr + 12 + i * 2), 0x1000);
        v->cur_cmd = addr; v->drawn = 0; v->cost = 0;
        const unsigned tw = ((size >> 8) & 0x3f) * 8, th = size & 0xff;
        int q[8];
        switch (ctrl & 0xf) {
        case 0:               // normal sprite
            q[0] = p[0] + v->loc_x; q[1] = p[1] + v->loc_y;
            q[2] = q[0] + (int)tw - 1; q[3] = q[1];
            q[4] = q[2]; q[5] = q[1] + (int)th - 1;
            q[6] = q[0]; q[7] = q[5];
            v1_quad(v, q, ctrl, pmod, colr, src, tw, th, 1, grda);
            break;
        case 1: {             // scaled sprite: two corners, or an anchor plus a width/height
            int x0, y0, x1, y1;
            const unsigned zp = (ctrl >> 8) & 15;
            if (!zp) { x0 = p[0]; y0 = p[1]; x1 = p[4]; y1 = p[5]; }
            else {
                const int W = p[2], H = p[3];
                const unsigned hz = zp & 3, vz = zp >> 2;
                x0 = p[0] - (hz == 2 ? W >> 1 : hz == 3 ? W : 0); x1 = x0 + W;
                y0 = p[1] - (vz == 2 ? H >> 1 : vz == 3 ? H : 0); y1 = y0 + H;
            }
            q[0] = x0 + v->loc_x; q[1] = y0 + v->loc_y; q[2] = x1 + v->loc_x; q[3] = q[1];
            q[4] = q[2]; q[5] = y1 + v->loc_y; q[6] = q[0]; q[7] = q[5];
            v1_quad(v, q, ctrl, pmod, colr, src, tw, th, 1, grda);
            break;
        }
        case 2: case 3: case 4:       // distorted sprite / polygon
            for (int i = 0; i < 4; i++) { q[i * 2] = p[i * 2] + v->loc_x; q[i * 2 + 1] = p[i * 2 + 1] + v->loc_y; }
            v1_quad(v, q, ctrl, pmod, colr, src, tw, th, (ctrl & 0xf) != 4, grda);
            break;
        case 5: case 7:       // polyline
            for (unsigned i = 0; i < 4; i++) v1_side(v, p, i, pmod, colr, grda);
            break;
        case 6:
            v1_side(v, p, 0, pmod, colr, grda);
            break;
        case 8: case 11:
            v->usr_x0 = p[0] & 1023; v->usr_y0 = p[1] & 511;
            v->usr_x1 = p[4] & 1023; v->usr_y1 = p[5] & 511;
            break;
        case 9: v->sys_x = p[4] & 1023; v->sys_y = p[5] & 511; break;
        case 10: v->loc_x = signed_field(p[0], 1024); v->loc_y = signed_field(p[1], 1024); break;
        default: return -1;   // Invalid drawing commands stop the list.
        }
        if (v->stat) fprintf(stderr, "v1 cmd %03x ctrl %04x drawn %lu cost %u\n", addr, ctrl, v->drawn, v->cost);
    }
    return 0;
}

#include "saturn_vdp1_thread.h"
#include "saturn_vdp1_order.h"
#include "saturn_texdump.h"

static void v1_load(const Saturn *s, V1 *v)
{
    const SaturnState *st = &s->state;
    memset(v, 0, sizeof *v);
    v->vram = st->vdp1; v->eos = st->vdp1_regs[3] & 0x10; v->lace = st->vdp1_regs[3] & 0x0cu;
    v->tvm = st->vdp1_regs[1] & 7u;
    v->bits8 = v->tvm == 1u || v->tvm == 3u;
    v->stride = v->tvm == 3u ? 512u : 1024u;
    v->fb_w = v->tvm == 1u ? 1024u : 512u;
    v->fb_h = v->tvm == 3u ? 512u : 256u;
    v->fb = st->vdp1_gpu || s->vdp1_blind || (v1w.on && s == v1w.owner) ? NULL : (uint8_t *)st->framebuffer[st->vdp1_draw_fb];
    v->sys_x = st->vdp1_sys_x; v->sys_y = st->vdp1_sys_y;
    v->usr_x0 = st->vdp1_usr_x0; v->usr_y0 = st->vdp1_usr_y0;
    v->usr_x1 = st->vdp1_usr_x1; v->usr_y1 = st->vdp1_usr_y1;
    v->loc_x = st->vdp1_loc_x; v->loc_y = st->vdp1_loc_y;
    {   // diagnostic: DEEPEEL_SAT_V1STAT=1 prints one line per command with its pixel count and cost
        static int vs = -1;
        if (vs < 0) vs = getenv("DEEPEEL_SAT_V1STAT") != NULL;
        v->stat = vs;
    }
}

static void v1_save(Saturn *s, const V1 *v)
{
    SaturnState *st = &s->state;
    st->vdp1_sys_x = v->sys_x; st->vdp1_sys_y = v->sys_y;
    st->vdp1_usr_x0 = v->usr_x0; st->vdp1_usr_y0 = v->usr_y0;
    st->vdp1_usr_x1 = v->usr_x1; st->vdp1_usr_y1 = v->usr_y1;
    st->vdp1_loc_x = v->loc_x; st->vdp1_loc_y = v->loc_y;
}

void saturn_vdp1_start(Saturn *s)
{
    SaturnState *st = &s->state;
    const int diag = s->processing != NULL || vdp_dbg_level() != 0;
    if (diag && v1d.active) {
        const int timed = vdp_dbg_level() != 0;
        const double cpu_us = timed ? (double)v1d.cpu_ns / 1000.0 : 0.0;
        const double span_us = timed ? (double)(vdp_mono_ns() - v1d.start_ns) / 1000.0 : 0.0;
        vdp_proc(s, SATURN_PROC_VDP1, SATURN_PROC_RESTART, 1, v1d.last_cmd,
                 v1d.start_frame, v1d.commands, v1d.charged, v1d.drawn, cpu_us, span_us);
    }
    if (diag) {
        v1d = (V1Diag){ .active = 1, .start_frame = st->frame, .start_phase = st->video_phase,
                        .start_ns = vdp_dbg_level() ? vdp_mono_ns() : 0, .last_frame = st->frame };
    }
    {   // diagnostic: DEEPEEL_SAT_V1START=1 prints the frame and phase of every VDP1 drawing start (reference: REF_V1START)
        static int vs = -1;
        if (vs < 0) vs = getenv("DEEPEEL_SAT_V1START") != NULL;
        if (vs) fprintf(stderr, "v1start f=%llu phase=%llu fb=%u\n", (unsigned long long)st->frame, (unsigned long long)st->video_phase, (unsigned)st->vdp1_draw_fb);
    }
    {   // diagnostic: DEEPEEL_SAT_PEEK=FRAME:ADDR:LEN dumps bytes of the bus view at the first VDP1 start at or after FRAME
        static long pf = -2; static unsigned pa, pl; static int done;
        if (pf == -2) { pf = -1; const char *e = getenv("DEEPEEL_SAT_PEEK"); if (e) { long f; unsigned a1, l1; if (sscanf(e, "%ld:%x:%x", &f, &a1, &l1) == 3) { pf = f; pa = a1; pl = l1; } } }
        if (pf >= 0 && !done && st->frame >= (uint64_t)pf) {
            done = 1;
            fprintf(stderr, "peek f=%llu %08x:", (unsigned long long)st->frame, pa);
            for (unsigned i = 0; i < pl; i++) fprintf(stderr, " %02x", saturn_peek(s, pa + i));
            fprintf(stderr, "\n");
        }
    }
    v1_probe_frame = st->frame; v1_probe_fb = st->vdp1_draw_fb;
    vdp_proc(s, SATURN_PROC_VDP1, SATURN_PROC_START, 0, 0, st->frame, 0, 0, 0, 0.0, 0.0);
    saturn_vdp1_order(s);   // optional (SATURN_ORDER_HOLD): before the list is read or sent
    st->vdp1_drawing = 1;
    st->vdp1_gpu = 0;
    st->vdp1_cur = 0;
    st->vdp1_ret = 0xffffffffu;
    st->vdp1_credit = 263;                                // Saturnus StartDrawing(): CycleCounter = 263
    st->vdp1_since = st->vdp1_wait = 0;                   // and the first walk comes at once
    st->vdp1_sys_x = 511; st->vdp1_sys_y = 255;
    st->vdp1_usr_x0 = st->vdp1_usr_y0 = 0;
    st->vdp1_usr_x1 = 511; st->vdp1_usr_y1 = 255;
    st->vdp1_loc_x = st->vdp1_loc_y = 0;
    if (s == v1w.owner) v1w.stated = 0;                                       // the thread starts from this clip and origin
    st->vdp1_regs[0x11] &= ~2u;                           // StartDrawing clears CEF
    s->vdp1_field[st->vdp1_draw_fb] = st->vdp1_regs[3] & 0x0cu;
    s->vdp1_field_at[st->vdp1_draw_fb] = s->vdp1_changes;
    // the video device rasterises 16-bit normal-layout buffers only (not high-res or rotation 8)
    const unsigned tvm = st->vdp1_regs[1] & 7u;
    if (s->draw_vdp1 && (tvm == 0u || tvm == 2u || tvm == 4u) && !(st->vdp1_regs[3] & 8u) && s->draw_vdp1(s->user, st->vdp1, st->vdp1_draw_fb)) {
        st->vdp1_gpu = 1;                                 // the video device rasterises the list itself
    } else {
        if (s->access_vdp1) s->access_vdp1(s->user, st->vdp1_draw_fb, SATURN_VDP1_WRITE);   // draws over what the erase left (Saturnus: no clear at StartDrawing)
    }
}

int saturn_vdp1_walk(Saturn *s, unsigned cycles)
{
    SaturnState *st = &s->state;
    if (!st->vdp1_drawing) return 0;
    {   // diagnostic: DEEPEEL_SAT_V1UPD=1 prints every VDP1 walk (cycles since the last one, credit before the clamp); reference: REF_V1UPD
        static int vu = -1;
        if (vu < 0) vu = getenv("DEEPEEL_SAT_V1UPD") != NULL;
        if (vu) fprintf(stderr, "v1upd f=%llu cyc=%d cc=%d\n", (unsigned long long)st->frame, (int)cycles, (int)st->vdp1_credit);
    }
    const unsigned pace = s->vdp1_pace ? s->vdp1_pace : 100;
    const int32_t most = (int32_t)(263u * pace / 100u);
    st->vdp1_credit += (int32_t)((uint64_t)cycles * pace / 100u);
    if (st->vdp1_credit > most) st->vdp1_credit = most;     // the reference clamps idle cycles the same way
    const int dbg = vdp_dbg_level();
    const int step_log = dbg >= 2;
    const int diag = s->processing != NULL || dbg != 0;
    const uint64_t call_ns = dbg ? vdp_mono_ns() : 0;
    if (diag && v1d.active && v1d.last_frame != st->frame) {
        const int timed = dbg != 0;
        const double cpu_us = timed ? (double)v1d.cpu_ns / 1000.0 : 0.0;
        const double span_us = timed ? (double)(vdp_mono_ns() - v1d.start_ns) / 1000.0 : 0.0;
        vdp_proc(s, SATURN_PROC_VDP1, SATURN_PROC_BUSY, st->frame > v1d.start_frame,
                 st->vdp1_cur, v1d.start_frame, v1d.commands, v1d.charged, v1d.drawn, cpu_us, span_us);
        v1d.last_frame = st->frame;
    }
    V1 v;
    v1_load(s, &v);
    int threaded = v1w.on && s == v1w.owner;
    // A device has no double interlace drawing: such a list is drawn here, over the machine's frame buffer.
    if (threaded && v1w.device && v.lace & 8u) {
        saturn_vdp1_own(s, st->vdp1_draw_fb);
        if (!s->vdp1_blind) v.fb = (uint8_t *)st->framebuffer[st->vdp1_draw_fb];
        v1w.stated = 0;                                   // the thread's clip and origin are behind from here
        threaded = 0;
    }
    pthread_once(&texdump.once, texdump_init);
    int result = 0;
    while (st->vdp1_credit > 0) {
        const uint8_t *m = st->vdp1;
        const uint32_t addr = st->vdp1_cur;
        // Only the two words fetched here, never a speculative scan of the list.
        if (s->observe)
            for (unsigned i = 0; i < 4; ++i)
                s->observe(s->user, SATURN_DEVICE_READ, SATURN_VDP1 + addr + i, m[addr + i]);
        const unsigned ctrl = r16(m, addr), link = (r16(m, addr + 2) & ~3u) * 8u;
        // COPR (ST-013 p.55): the address / 8 of the command being processed; it keeps the END command's.
        st->vdp1_regs[0x14] = (uint8_t)(addr >> 11); st->vdp1_regs[0x15] = (uint8_t)(addr >> 3);
        const uint64_t cmd_ns = step_log ? vdp_mono_ns() : 0;
        st->vdp1_credit -= 16;                            // command fetch
        if (texdump.dir) saturn_texdump(s, addr);
        if (threaded) v1w_command(s, &v, addr);
        result = v1_command(&v, addr);
#ifdef SATURN_DEVICE_PROFILE
        s->device_stats.commands++;
        if (result > 0) s->device_stats.lists++;
#endif
        if (!result) st->vdp1_credit -= (int32_t)v.cost;
        if (diag) {
            v1d.commands++;
            v1d.charged += 16u + (result ? 0u : v.cost);
            v1d.drawn += v.drawn;
            v1d.last_cmd = addr;
            if (step_log) {
                const unsigned pmod = r16(m, addr + 4), size = r16(m, addr + 10);
                fprintf(stderr, "vdp1 f=%llu cmd=%03x ctrl=%04x link=%05x type=%x pmod=%04x size=%04x cost=%u drawn=%lu credit=%d us=%.1f colr=%04x srca=%04x xy=%d,%d %d,%d %d,%d %d,%d grd=%04x\n",
                        (unsigned long long)st->frame, addr, ctrl, link, ctrl & 0xf, pmod, size,
                        result ? 0u : v.cost, result ? 0ul : v.drawn, (int)st->vdp1_credit,
                        (double)(vdp_mono_ns() - cmd_ns) / 1000.0, r16(m, addr + 6), r16(m, addr + 8),
                        (int16_t)r16(m, addr + 12), (int16_t)r16(m, addr + 14), (int16_t)r16(m, addr + 16),
                        (int16_t)r16(m, addr + 18), (int16_t)r16(m, addr + 20), (int16_t)r16(m, addr + 22),
                        (int16_t)r16(m, addr + 24), (int16_t)r16(m, addr + 26), r16(m, addr + 28));
            }
        }
        if (result) break;
        uint32_t next = (addr + 0x20) & VRAM_MASK;
        switch ((ctrl >> 12) & 3) {                       // jump mode
        case 0: break;
        case 1: next = link; break;
        case 2:
            if (st->vdp1_ret == 0xffffffffu) st->vdp1_ret = next;
            next = link;
            break;
        default:
            if (st->vdp1_ret != 0xffffffffu) { next = st->vdp1_ret; st->vdp1_ret = 0xffffffffu; }
            break;
        }
        st->vdp1_cur = next & VRAM_MASK;
    }
    if (result) { st->vdp1_drawing = 0; if (threaded) { v1w_flush(); v1w_kick(); } }
    if (diag) {
        if (dbg) v1d.cpu_ns += vdp_mono_ns() - call_ns;
        if (result) {
            const int timed = dbg != 0;
            const double cpu_us = timed ? (double)v1d.cpu_ns / 1000.0 : 0.0;
            const double span_us = timed ? (double)(vdp_mono_ns() - v1d.start_ns) / 1000.0 : 0.0;
            vdp_proc(s, SATURN_PROC_VDP1, result > 0 ? SATURN_PROC_DONE : SATURN_PROC_INVALID,
                     result < 0, v1d.last_cmd, v1d.start_frame, v1d.commands, v1d.charged,
                     v1d.drawn, cpu_us, span_us);
            v1d.active = 0;
        }
    }
    v1_save(s, &v);
    return result;
}

void saturn_vdp1_execute(Saturn *s)
{
    saturn_vdp1_start(s);
    for (unsigned i = 0; i < 8192u && s->state.vdp1_drawing; i++) saturn_vdp1_walk(s, 263);
}

// ---------------------------------------------------------------- VDP2 normal backgrounds -----------------------

typedef struct {
    int on, bitmap, big_char, ncolors_mode;   // ncolors_mode: 0 16c, 1 256c, 2 2048c, 3 RGB555, 4 RGB888
    int one_word, no_flip;
    int repeat; unsigned repeat_name;         // a dot outside a rotating plane: the one-word name that stands for all
    unsigned supp;                            // PNCNn supplement bits
    unsigned plane_w, plane_h;                // in pages (1 or 2)
    unsigned plane_cols, plane_addr[16];
    unsigned scx, scy;                        // 8.8 fixed
    unsigned zmx, zmy;                        // sampling step in 1/256 pixel (0x100 = 1.0)
    unsigned line_control, line_table;
    unsigned vcs, vcs_table, vcs_step, vcs_first;   // vertical cell scroll (SCRCTL bit 0, VCSTA); bytes per cell
    unsigned pattern_banks;
    unsigned cp_access;                       // the cycle pattern grants enough CP slots for this background's data
    unsigned prio, caos, transp_off;
    unsigned bm_w, bm_h, bm_addr, bm_pal;
    unsigned bm_special;                      // DOT_PR / DOT_CC from the bitmap palette number register
} Bg;

static void bg_setup(const Saturn *s, Bg *b, int n)
{
    memset(b, 0, sizeof *b);
    const unsigned bgon = reg(s, 0x20), cha = reg(s, 0x28), chb = reg(s, 0x2a);
    b->plane_cols = 2;
    b->on = (bgon >> n) & 1;
    b->transp_off = (bgon >> (8 + n)) & 1;
    if (n < 2) {
        const unsigned sh = n * 8;
        b->big_char = (cha >> sh) & 1;
        b->bitmap = (cha >> (sh + 1)) & 1;
        const unsigned bmsz = (cha >> (sh + 2)) & 3;
        b->bm_w = bmsz & 2 ? 1024 : 512; b->bm_h = bmsz & 1 ? 512 : 256;
        b->ncolors_mode = n == 0 ? (int)((cha >> 4) & 7) : (int)((cha >> 12) & 3);
        const unsigned bmp = reg(s, 0x2c) >> (n * 8);
        b->bm_pal = bmp & 7;
        b->bm_special = (bmp & 0x20 ? 2u : 0u) | (bmp & 0x10 ? 4u : 0u);   // DOT_PR, DOT_CC
    } else {
        b->big_char = (chb >> ((n - 2) * 4)) & 1;
        b->ncolors_mode = (int)((chb >> ((n - 2) * 4 + 1)) & 1);
    }
    if (b->ncolors_mode > 4) b->ncolors_mode = 4;
    const unsigned pnc = reg(s, 0x30 + n * 2);
    b->one_word = (pnc >> 15) & 1;
    b->no_flip = (pnc >> 14) & 1;
    b->supp = pnc & 0x3ff;                    // bits 9-5 priority/colour-calc/palette, 4-0 character number bits
    const unsigned plsz = (reg(s, 0x3a) >> (n * 2)) & 3;
    b->plane_w = (plsz & 1) ? 2 : 1;
    b->plane_h = (plsz & 2) ? 2 : 1;
    if (plsz == 1) b->plane_h = 1;
    if (plsz == 2) { b->plane_w = 2; b->plane_h = 2; }  // value 2 is not a valid size; treated like 3
    if (plsz == 3) { b->plane_w = 2; b->plane_h = 2; }
    const unsigned off = (reg(s, 0x3c) >> (n * 4)) & 7;
    const unsigned page_bytes = (b->big_char ? 32 * 32 : 64 * 64) * (b->one_word ? 2 : 4);
    const unsigned plane_bytes = page_bytes * b->plane_w * b->plane_h;
    const unsigned shift = (b->plane_w * b->plane_h == 4) ? 2 : (b->plane_w * b->plane_h == 2 ? 1 : 0);
    for (int k = 0; k < 4; k++) {
        const unsigned r = reg(s, 0x40 + n * 4 + (k >> 1) * 2);
        const unsigned v = ((off << 6) | ((k & 1 ? r >> 8 : r) & 0x3f)) >> shift;
        b->plane_addr[k] = (v * plane_bytes) & VRAM_MASK;
    }
    if (b->bitmap) b->bm_addr = ((reg(s, 0x3c) >> (n * 4)) & 7) * 0x20000u;
    const unsigned scx = n < 2 ? reg(s, 0x70 + n * 0x10) << 8 | (reg(s, 0x72 + n * 0x10) >> 8)
                                : reg(s, 0x90 + (n - 2) * 4) << 8;
    const unsigned scy = n < 2 ? reg(s, 0x74 + n * 0x10) << 8 | (reg(s, 0x76 + n * 0x10) >> 8)
                                : reg(s, 0x92 + (n - 2) * 4) << 8;
    b->scx = scx & 0x7ffff; b->scy = scy & 0x7ffff;
    if (n < 2) {
        const unsigned sc = (reg(s, 0x9a) >> (n * 8)) & 0x3f;
        b->line_control = sc;
        b->line_table = ((reg(s, 0xa0 + n * 4) & 7) << 17) | ((reg(s, 0xa2 + n * 4) & 0xfffe) << 1);
        // SCRCTL bit 0 enables vertical cell scroll: one long word per 8-dot cell, added to the line's
        // vertical scroll in 11.8 fixed point. MZCTL bit n disables it (mosaic takes over the line).
        b->vcs = (sc & 1) && !(reg(s, 0x22) & (1u << n));
        b->vcs_table = ((((reg(s, 0x9c) & 7) << 16) | (reg(s, 0x9e) & 0xfffe)) & 0x3fffeu) * 2;
        /* ST-058 figure 5.8: with both screens scrolled per cell, one entry of NBG0 then one of NBG1. */
        const unsigned both = (reg(s, 0x9a) & 0x0101) == 0x0101;
        b->vcs_step = 4u << both;
        b->vcs_first = n == 1 && both ? 4u : 0u;
    }
    if (n < 2) {
        // ZMXIN0/ZMYIN0 (and NBG1's ZMXIN1/ZMYIN1), read like the scroll: 21-bit window over two 16-bit registers.
        // Values below 0x100 sample the bitmap faster than one pixel per screen pixel, i.e. enlarge it:
        // Clockwork Knight's FMV (ZMXIN0 = 230) stretches its 288-px rasters to 288 * 256/230 = 320.7 px.
        const unsigned zmx = n == 0 ? reg(s, 0x78) << 8 | (reg(s, 0x7a) >> 8) : reg(s, 0x88) << 8 | (reg(s, 0x8a) >> 8);
        const unsigned zmy = n == 0 ? reg(s, 0x7c) << 8 | (reg(s, 0x7e) >> 8) : reg(s, 0x8c) << 8 | (reg(s, 0x8e) >> 8);
        b->zmx = zmx & 0x7ff ? zmx & 0x7ff : 0x100;   // 3 integer bits: up to 7.99
        b->zmy = zmy & 0x7ff ? zmy & 0x7ff : 0x100;
    } else {
        b->zmx = 0x100; b->zmy = 0x100;
    }
    const unsigned pri = n < 2 ? reg(s, 0xf8) >> (n * 8) : reg(s, 0xfa) >> ((n - 2) * 8);
    unsigned configured = 0, cp_slots = 0;
    for (unsigned bank = 0; bank < 4; ++bank) {
        const unsigned partition = 0x100u << (bank / 2);
        const unsigned mapped = reg(s, 0x0e) & partition ? bank : bank & ~1u;
        const unsigned cycles = reg(s, 0x10 + mapped * 4) << 16 | reg(s, 0x12 + mapped * 4);
        configured |= cycles;
        const unsigned slots = (reg(s, 0) & 2) ? 4 : 8;
        for (unsigned slot = 0; slot < slots; ++slot) {
            const unsigned type = (cycles >> (28 - slot * 4)) & 15u;
            if (type == (unsigned)n) b->pattern_banks |= 1u << bank;
            if (type == 4u + (unsigned)n) ++cp_slots;
        }
    }
    if (!configured) b->pattern_banks = 15;  // Legacy register-only snapshots and test scenes.
    // VRAM cycle patterns grant the character-pattern (CP) accesses that feed bitmap and cell data. A background
    // with fewer slots than its colour format needs cannot fetch its data and reads zeroes (Ymir: charPatAccess).
    // The 240p Test Suite turns its bars black that way for a few frames during an intensity change.
    {
        const unsigned expected = b->ncolors_mode == 0 ? 1u : b->ncolors_mode == 1 ? 2u : b->ncolors_mode == 2 ? 4u
                                : b->ncolors_mode == 3 ? 4u : 8u;
        b->cp_access = !configured || cp_slots >= expected;
    }
    b->prio = pri & 7;
    b->caos = (reg(s, 0xe4) >> (n * 4)) & 7;
}

// Vertical cell scroll entry for one 8-dot cell: the reference reads a long word and keeps bits 20-8
// as an 11.8 fixed-point offset added to the line's Y.
static unsigned vcs_offset(const Saturn *s, const Bg *bg, unsigned cell)
{
    return (v2l(s, (bg->vcs_table + bg->vcs_first + cell * bg->vcs_step) & VRAM_MASK) >> 8) & 0x7ffffu;
}

static void bg_line(const Saturn *s, const Bg *bg, unsigned y, unsigned *x, unsigned *row, unsigned *step)
{
    const unsigned control = bg->line_control;
    *x = bg->scx;
    *row = bg->scy + y * bg->zmy;
    *step = bg->zmx;
    if (!(control & 0x0e)) return;
    const unsigned shift = control >> 4;
    const unsigned within = y & ((1u << shift) - 1);
    const unsigned stride = !!(control & 2) + !!(control & 4) + !!(control & 8);
    unsigned address = bg->line_table + (y >> shift) * stride * 4;
    if (control & 2) {
        *x += (v2l(s, address) >> 8) & 0x7ffff;
        address += 4;
    }
    if (control & 4) {
        *row = bg->scy + ((v2l(s, address) >> 8) & 0x7ffff) + within * bg->zmy;
        address += 4;
    }
    // The line-scroll interval reads one entry per group; its zoom stays in effect for every line of the
    // group (Mednafen's CurXCoordInc persists), it is not replaced by ZMXIN on the inner lines.
    if (control & 8) *step = (v2l(s, address) >> 8) & 0x7ff;
}

/* The row of the dot in column `column` of a line that starts at (x0, row0): with vertical cell scroll, one entry for
 * each 8 dots across.  The entries are counted in screen dots on a cell screen without a line table, else in the
 * dots of the zoomed plane, as vdp2.comp does. */
static inline unsigned bg_row(const Saturn *s, const Bg *bg, unsigned x0, unsigned row0, unsigned step, unsigned column)
{
    if (!bg->vcs) return row0 >> 8;
    const unsigned across = bg->bitmap || (bg->line_control & 0x0e) ? step : 256u;
    return (row0 + vcs_offset(s, bg, ((x0 + column * across) >> 11) - (x0 >> 11))) >> 8;
}

// What the colour calculation needs to know about a dot, besides its colour: DOT_MSB is the most significant bit of
// its colour data, DOT_PR and DOT_CC the special priority and colour calculation bits of its character or bitmap,
// DOT_PALETTE a palette format, and bits 4-6 the dot colour code bits 3-1 compared with the special function code.
enum { DOT_MSB = 1, DOT_PR = 2, DOT_CC = 4, DOT_PALETTE = 8, DOT_CODE = 16 };

static unsigned cram_msb(const Saturn *s, unsigned idx)
{
    const unsigned mode = (reg(s, 0x0e) >> 12) & 3;
    if (mode >= 2) return s->state.cram[(idx & 0x3ff) << 2] >> 7;
    return s->state.cram[(idx & (mode ? 0x7ffu : 0x3ffu)) << 1] >> 7;
}

// Returns 0 for a transparent dot, otherwise 1 and the colour.  `attr` (may be NULL) receives the DOT_* bits.
static inline __attribute__((always_inline)) int bg_pixel(const Saturn *s, const Bg *b, unsigned x, unsigned y,
                                                          uint32_t *out, unsigned *attr)
{
    const uint8_t *vr = s->state.vdp2;
    unsigned code = 0, pal = 0;
    unsigned cell_addr, ix, iy;
    if (b->bitmap) {
        x %= b->bm_w; y %= b->bm_h;
        const unsigned bpp = b->ncolors_mode == 0 ? 4 : b->ncolors_mode == 1 ? 8 : b->ncolors_mode == 4 ? 32 : 16;
        cell_addr = (b->bm_addr + (y * b->bm_w + x) * bpp / 8) & VRAM_MASK;
        ix = x; iy = 0;
        pal = b->bm_pal << 8;  // BMPNA selects a 256-entry bank even at 4 bpp.
        if (!b->cp_access) {   // no CP slot: the bitmap reads come back as zero
            if (b->ncolors_mode >= 3 && !b->transp_off) return 0;
            if (b->ncolors_mode >= 3) {
                if (attr) *attr = b->bm_special | DOT_MSB | 7 * DOT_CODE;
                *out = b->ncolors_mode == 3 ? rgb555(0) : 0xff000000u; return 1;
            }
        } else switch (b->ncolors_mode) {
        case 0: code = (vr[cell_addr] >> ((x & 1) ? 0 : 4)) & 15; break;
        case 1: code = vr[cell_addr]; break;
        case 2: code = r16(vr, cell_addr) & 0x7ff; break;
        case 3: { const unsigned w = r16(vr, cell_addr); if (!(w & 0x8000) && !b->transp_off) return 0; *out = rgb555(w);
                  if (attr) *attr = b->bm_special | DOT_MSB | 7 * DOT_CODE; return 1; }
        default: { const uint8_t *p = vr + cell_addr; if (!(p[0] & 0x80) && !b->transp_off) return 0;
                   if (attr) *attr = b->bm_special | DOT_MSB | 7 * DOT_CODE;
                   *out = 0xff000000u | ((uint32_t)p[3] << 16) | ((uint32_t)p[2] << 8) | p[1]; return 1; }
        }
        if (!code && !b->transp_off && b->ncolors_mode < 3) return 0;
        const unsigned index = ((b->ncolors_mode == 2 ? 0 : pal) + code) + (b->caos << 8);
        *out = cram_color(s, index);
        if (attr) *attr = b->bm_special | DOT_PALETTE | cram_msb(s, index) | ((code >> 1) & 7) * DOT_CODE;
        return 1;
    }
    const unsigned charpx = b->big_char ? 16 : 8;
    const unsigned pagechars = b->big_char ? 32 : 64;
    const unsigned plane_px_w = 512 * b->plane_w, plane_px_h = 512 * b->plane_h;
    x &= plane_px_w * b->plane_cols - 1; y &= plane_px_h * b->plane_cols - 1;
    const unsigned plane = (y / plane_px_h) * b->plane_cols + x / plane_px_w;
    const unsigned px = x % plane_px_w, py = y % plane_px_h;
    const unsigned page = (py / 512) * b->plane_w + px / 512;
    const unsigned qx = px % 512, qy = py % 512;
    const unsigned entry = (qy / charpx) * pagechars + qx / charpx;
    const unsigned pn_bytes = b->one_word ? 2 : 4;
    const unsigned page_bytes = pagechars * pagechars * pn_bytes;
    const unsigned pn_addr = (b->plane_addr[plane] + page * page_bytes + entry * pn_bytes) & VRAM_MASK;
    // Ymir skips a background's access permissions entirely when it lacks enough CP slots, so both its name and
    // cell data read as zero (the 240p Test Suite's intensity blank). Otherwise an inaccessible name bank hides
    // the cell, as before.
    int pn_ok = b->cp_access;
    if (pn_ok && !(b->pattern_banks & (1u << (pn_addr >> 17)))) return 0;
    unsigned charnum, vflip, hflip, special = 0;
    if (b->one_word || b->repeat) {
        const unsigned w = b->repeat ? b->repeat_name : pn_ok ? r16(vr, pn_addr) : 0, sup_char = b->supp & 31, sup_pal = (b->supp >> 5) & 7;
        const unsigned base = b->no_flip ? w & 0xfff : w & 0x3ff;
        hflip = b->no_flip ? 0 : (w >> 10) & 1; vflip = b->no_flip ? 0 : (w >> 11) & 1;
        const unsigned upper = sup_char & (b->big_char
            ? (b->no_flip ? 0x10 : 0x1c) : (b->no_flip ? 0x1c : 0x1f));
        special = (b->supp & 0x200 ? DOT_PR : 0) | (b->supp & 0x100 ? DOT_CC : 0);
        if (b->big_char) charnum = (base << 2) | (sup_char & 3) | (upper << 10);
        else             charnum = base | (upper << 10);
        charnum &= 0x7fff;
        pal = b->ncolors_mode == 0 ? (sup_pal << 4 | (w >> 12)) : (w >> 12) & 7;
    } else {
        const unsigned w0 = pn_ok ? r16(vr, pn_addr) : 0, w1 = pn_ok ? r16(vr, pn_addr + 2) : 0;
        vflip = (w0 >> 15) & 1; hflip = (w0 >> 14) & 1;
        pal = b->ncolors_mode == 1 ? (w0 >> 4) & 7 : w0 & 0x7f;
        charnum = w1 & 0x7fff;
        special = (w0 & 0x2000 ? DOT_PR : 0) | (w0 & 0x1000 ? DOT_CC : 0);
    }
    ix = qx % charpx; iy = qy % charpx;
    if (hflip) ix = charpx - 1 - ix;
    if (vflip) iy = charpx - 1 - iy;
    unsigned bits;
    switch (b->ncolors_mode) { case 0: bits = 4; break; case 1: bits = 8; break; case 4: bits = 32; break; default: bits = 16; break; }
    const unsigned cell_bytes = 8 * 8 * bits / 8;
    const unsigned sub = (iy / 8) * 2 + (ix / 8);
    ix &= 7; iy &= 7;
    cell_addr = (charnum * 0x20 + (b->big_char ? sub * cell_bytes : 0)) & VRAM_MASK;
    const unsigned off = (iy * 8 + ix) * bits / 8;
    if (!b->cp_access && b->ncolors_mode >= 3) {
        if (!b->transp_off) return 0;
        *out = b->ncolors_mode == 3 ? rgb555(0) : 0xff000000u;
        if (attr) *attr = special | DOT_MSB | 7 * DOT_CODE;
        return 1;
    }
    if (b->cp_access) switch (b->ncolors_mode) {
    case 0: code = (vr[(cell_addr + off) & VRAM_MASK] >> ((ix & 1) ? 0 : 4)) & 15; break;
    case 1: code = vr[(cell_addr + off) & VRAM_MASK]; break;
    case 2: code = r16(vr, (cell_addr + off) & VRAM_MASK) & 0x7ff; break;
    case 3: { const unsigned w = r16(vr, (cell_addr + off) & VRAM_MASK); if (!(w & 0x8000) && !b->transp_off) return 0; *out = rgb555(w);
              if (attr) *attr = special | DOT_MSB | 7 * DOT_CODE; return 1; }
    default: { const uint8_t *p = vr + ((cell_addr + off) & VRAM_MASK); if (!(p[0] & 0x80) && !b->transp_off) return 0;
               if (attr) *attr = special | DOT_MSB | 7 * DOT_CODE;
               *out = 0xff000000u | ((uint32_t)p[3] << 16) | ((uint32_t)p[2] << 8) | p[1]; return 1; }
    }
    if (!code && !b->transp_off) return 0;
    const unsigned base = b->ncolors_mode == 0 ? pal << 4 : b->ncolors_mode == 1 ? pal << 8 : 0;
    const unsigned index = base + code + (b->caos << 8);
    *out = cram_color(s, index);
    if (attr) *attr = special | DOT_PALETTE | cram_msb(s, index) | ((code >> 1) & 7) * DOT_CODE;
    return 1;
}

// Fixed-point affine part of an RBG0 parameter set. Keep the 10 fractional
// bits through the matrix product and the 16-bit scale until the final dot.
typedef struct {
    Bg bg;
    int64_t start[2], line[2], dot[2], pivot[2], scale[2];
    unsigned over;
    /* coefficient table (6.4): KTCTL byte, KTAOF bits and the addresses of the parameter table, in 1/1024 entry */
    unsigned coeff, table_offset, start_coeff, per_dot;
    int line_coeff, dot_coeff;
} Rotation;

static void rotation_setup(const Saturn *s, Rotation *r, unsigned sel)
{
    Bg *b = &r->bg;
    memset(r, 0, sizeof *r);
    const unsigned ch = reg(s, 0x2a) >> 8, pnc = reg(s, 0x38);
    const unsigned size = reg(s, 0x3a) >> (8 + 4 * sel);
    const unsigned offset = (reg(s, 0x3e) >> (4 * sel)) & 7;
    r->over = (size >> 2) & 3;
    b->repeat_name = reg(s, 0xb8 + 2 * sel);
    b->prio = reg(s, 0xfc) & 7;
    b->caos = reg(s, 0xe6) & 7;
    b->transp_off = (reg(s, 0x20) >> 12) & 1;
    b->cp_access = 1;
    b->pattern_banks = 15;
    b->big_char = ch & 1;
    b->ncolors_mode = (ch >> 4) & 7;
    if (b->ncolors_mode > 4) b->ncolors_mode = 4;
    b->bitmap = (ch >> 1) & 1;
    b->bm_w = 512;
    b->bm_h = ch & 4 ? 512 : 256;
    b->bm_addr = offset * 0x20000;
    b->bm_pal = reg(s, 0x2e) & 7;
    b->bm_special = (reg(s, 0x2e) & 0x20 ? 2u : 0u) | (reg(s, 0x2e) & 0x10 ? 4u : 0u);
    b->one_word = pnc >> 15;
    b->no_flip = (pnc >> 14) & 1;
    b->supp = pnc & 0x3ff;
    b->plane_w = 1 + (size & 1);
    b->plane_h = 1 + ((size >> 1) & 1);
    b->plane_cols = 4;
    const unsigned pages = b->plane_w * b->plane_h;
    const unsigned bytes = (b->big_char ? 1024 : 4096) * (b->one_word ? 2 : 4);
    for (unsigned i = 0; i < 16; ++i) {
        const unsigned map = reg(s, 0x50 + sel * 16 + (i & ~1u));
        const unsigned number = offset * 64 + ((map >> ((i & 1) * 8)) & 63);
        b->plane_addr[i] = (number / pages * pages * bytes) & VRAM_MASK;
    }

    const unsigned a = (((reg(s, 0xbc) << 17) | (reg(s, 0xbe) << 1)) & 0xfff7c) + sel * 128;
    for (unsigned axis = 0; axis < 2; ++axis) {
        int64_t pivot = signed_field(v2l(s, a + 68 + 4 * axis) >> 6, 1u << 23);
        r->scale[axis] = signed_field(v2l(s, a + 76 + 4 * axis), 1u << 23);
        for (unsigned j = 0; j < 3; ++j) {
            const int64_t m = signed_field(v2l(s, a + 28 + 12 * axis + 4 * j) >> 6, 8192);
            const int p = signed_field(v2w(s, a + 52 + 2 * j), 8192);
            const int c = signed_field(v2w(s, a + 60 + 2 * j), 8192);
            pivot += m * (p - c);
            if (j == axis) pivot += c * 1024;
            r->start[axis] += m * (signed_field(v2l(s, a + 4 * j) >> 6, 1u << 22) - p * 1024);
            if (j == 2) continue;
            r->line[axis] += m * signed_field(v2l(s, a + 12 + 4 * j) >> 6, 4096);
            r->dot[axis] += m * signed_field(v2l(s, a + 20 + 4 * j) >> 6, 4096);
        }
        r->pivot[axis] = pivot;
        r->dot[axis] >>= 10;
    }
    r->coeff = (reg(s, 0xb4) >> (8 * sel)) & 255u;
    r->table_offset = (reg(s, 0xb6) >> (8 * sel)) & 7u;
    r->start_coeff = v2l(s, a + 84) >> 6;
    r->line_coeff = signed_field(v2l(s, a + 88) >> 6, 1u << 19);
    r->dot_coeff = signed_field(v2l(s, a + 92) >> 6, 1u << 19);
    /* 3.3: coefficients are read at every dot from colour RAM (CRKTE) or from a bank set aside for them; else once a line */
    const unsigned ramctl = reg(s, 0x0e);
    r->per_dot = (ramctl & 0x8000u) != 0;
    for (unsigned bank = 0; bank < 4; ++bank) r->per_dot |= ((ramctl >> (bank * 2)) & 3u) == 1u;
}

/* RBG1 (6.2): rotation parameter B with the character, priority, colour and transparency settings of NBG0. */
static void rbg1_setup(const Saturn *s, Rotation *r)
{
    Bg nbg0;
    bg_setup(s, &nbg0, 0);
    rotation_setup(s, r, 1);
    Bg *b = &r->bg;
    b->prio = nbg0.prio; b->caos = nbg0.caos; b->transp_off = nbg0.transp_off;
    b->big_char = nbg0.big_char; b->ncolors_mode = nbg0.ncolors_mode; b->bitmap = nbg0.bitmap;
    b->bm_h = nbg0.bm_h; b->bm_pal = nbg0.bm_pal; b->bm_special = nbg0.bm_special;
    b->one_word = nbg0.one_word; b->no_flip = nbg0.no_flip; b->supp = nbg0.supp;
    const unsigned pages = b->plane_w * b->plane_h, offset = (reg(s, 0x3e) >> 4) & 7;
    const unsigned bytes = (b->big_char ? 1024 : 4096) * (b->one_word ? 2 : 4);
    for (unsigned i = 0; i < 16; ++i) {   /* the page size follows NBG0's pattern names */
        const unsigned map = reg(s, 0x60 + (i & ~1u));
        const unsigned number = offset * 64 + ((map >> ((i & 1) * 8)) & 63);
        b->plane_addr[i] = (number / pages * pages * bytes) & VRAM_MASK;
    }
}

/* One coefficient (6.4).  Returns 0 when its most significant bit makes the dot transparent. */
static int rotation_coefficient(const Saturn *s, const Rotation *r, unsigned at, int64_t *value, unsigned *line_data)
{
    const unsigned words = (r->coeff & 2u) ? 1u : 2u, mode = (r->coeff >> 2) & 3u;
    unsigned address = (at >> 10) * words * 2u;
    uint32_t data;
    if (reg(s, 0x0e) & 0x8000u) {   /* CRKTE: the upper half of colour RAM */
        const uint8_t *cram = s->state.cram;
        address = (address & 0x7ffu) | 0x800u;
        data = (uint32_t)cram[address] << 8 | cram[(address + 1) & 0xfffu];
        if (words == 2) data = data << 16 | (uint32_t)cram[(address + 2) & 0xfffu] << 8 | cram[(address + 3) & 0xfffu];
    } else
        data = words == 2 ? v2l(s, address & VRAM_MASK) : v2w(s, address & VRAM_MASK);
    if (words == 2) {
        *value = signed_field(data, 1u << 23);
        if (mode == 3) *value *= 256;
        *line_data = (data >> 24) & 127u;
        return !(data & 0x80000000u);
    }
    *value = (int64_t)signed_field(data, 1u << 14) * (mode == 3 ? 16384 : 64);
    *line_data = 0;
    return !(data & 0x8000u);
}

/* The plane coordinates of a dot.  Returns 0 when the coefficient makes it transparent; `line_colour` receives the
 * line colour data of the coefficient (KTCTL bit 4), or stays as it is. */
static inline __attribute__((always_inline)) int rotation_point(const Saturn *s, const Rotation *r, unsigned x,
                                                                unsigned y, unsigned point[2], int *line_colour)
{
    int64_t scale[2] = { r->scale[0], r->scale[1] }, pivot[2] = { r->pivot[0], r->pivot[1] };
    if (r->coeff & 1u) {
        unsigned at = (r->table_offset << 26) + r->start_coeff + y * (unsigned)r->line_coeff;
        int accessible = 1;
        if (r->per_dot) {
            at += x * (unsigned)r->dot_coeff;
            const unsigned ramctl = reg(s, 0x0e);
            if (!(ramctl & 0x8000u)) {
                const unsigned bank = (((at >> 10) * ((r->coeff & 2u) ? 2u : 4u)) >> 17) & 3u;
                const unsigned field = bank < 2 ? (ramctl >> (((ramctl & 0x100u) ? bank : 0u) * 2)) & 3u
                                                : (ramctl >> (4 + ((ramctl & 0x200u) ? bank - 2 : 0u) * 2)) & 3u;
                accessible = field == 1u;
            }
        }
        if (accessible) {
            int64_t value;
            unsigned data;
            if (!rotation_coefficient(s, r, at, &value, &data)) return 0;
            const unsigned mode = (r->coeff >> 2) & 3u;
            if (mode == 0 || mode == 1) scale[0] = value;
            if (mode == 0 || mode == 2) scale[1] = value;
            if (mode == 3) pivot[0] = value * 4;
            if (r->coeff & 16u) *line_colour = (int)data;
        }
    }
    for (unsigned i = 0; i < 2; ++i) {
        const int64_t base = ((r->start[i] + y * r->line[i]) >> 10) + x * r->dot[i];
        point[i] = (unsigned)((((base * scale[i]) >> 16) + pivot[i]) >> 10);
    }
    return 1;
}

/* The dot of a rotating screen with parameter *r, or with `other` where the coefficient of *r makes it transparent
 * (RPMD 2). */
static inline __attribute__((always_inline)) int rotation_pixel(const Saturn *s, const Rotation *r, const Rotation *other,
                                                                unsigned x, unsigned y, uint32_t *color, unsigned *attr,
                                                                int *line_colour)
{
    unsigned point[2];
    if (!rotation_point(s, r, x, y, point, line_colour)) {
        if (!other || !rotation_point(s, other, x, y, point, line_colour)) return 0;
        r = other;
    }
    const Bg *b = &r->bg;
    Bg repeated;
    if (r->over) {
        const unsigned w = r->over == 3 ? 512 : b->bitmap ? b->bm_w : 2048 * b->plane_w;
        const unsigned h = r->over == 3 ? 512 : b->bitmap ? b->bm_h : 2048 * b->plane_h;
        if (point[0] >= w || point[1] >= h) {
            if (r->over != 1 || b->bitmap) return 0;
            repeated = *b;   /* screen-over process 1: the character of OVPNRA / OVPNRB all around the plane */
            repeated.repeat = 1;
            b = &repeated;
        }
    }
    return bg_pixel(s, b, point[0], point[1], color, attr);
}

// ---------------------------------------------------------------- composition ------------------------------------

static unsigned clamp_channel(int value)
{
    if (value < 0) return 0;
    if (value > 255) return 255;
    return (unsigned)value;
}

static uint32_t apply_color_offset(uint32_t color, const int offset[3])
{
    const unsigned r = clamp_channel((int)((color >> 16) & 255) + offset[0]);
    const unsigned g = clamp_channel((int)((color >> 8) & 255) + offset[1]);
    const unsigned b = clamp_channel((int)(color & 255) + offset[2]);
    return 0xff000000u | r << 16 | g << 8 | b;
}

typedef struct { unsigned left, right; } WindowSpan;

// Line tables replace the horizontal range only. A negative end is an empty span.
static WindowSpan window_span(const Saturn *s, unsigned id, unsigned y, unsigned xs, unsigned ys)
{
    const unsigned base = 0xc0 + id * 8, table = 0xd8 + id * 4;
    const WindowSpan empty = {1, 0};
    if (y < (reg(s, base + 2) & 1023) * ys || y > (reg(s, base + 6) & 1023) * ys) return empty;
    unsigned left = reg(s, base) & 1023, right = reg(s, base + 4) & 1023;
    if (reg(s, table) & 0x8000) {
        const unsigned addr = ((reg(s, table) & 7) << 17) + reg(s, table + 2) * 2 + (y / ys) * 4;
        left = v2w(s, addr);
        right = v2w(s, addr + 2);
        if (right & 0x8000) return empty;
        if (left & 0x8000) left = 0;
    }
    return (WindowSpan){left * xs / 2, right * xs / 2};
}

// WCTL pairs an area bit with each enable bit. Combine the enabled cutouts only.
static int window_cut(unsigned ctl, unsigned inside)
{
    const unsigned enabled = (ctl >> 1) & 0x15;
    const unsigned hits = (inside ^ ctl) & enabled;
    return (ctl & 0x80) ? enabled && hits == enabled : hits != 0;
}

typedef struct {
    uint32_t color;
    unsigned priority, source;
} Screen;

// Lowest tie priority is inserted first, so later layers win ties.
static void insert_screen(Screen stack[3], Screen next)
{
    for (unsigned i = 0; i < 3; ++i) {
        if (next.priority < stack[i].priority) continue;
        const Screen prev = stack[i];
        stack[i] = next;
        next = prev;
    }
}

// ---- the dot compositor ----
// Two copies of it are compiled: the plain one, and the general one for colour calculation (ST-058 chapter 12).

enum { SRC_RBG0 = 1u << 4, SRC_BACK = 1u << 5, SRC_SPRITE = 1u << 6, SRC_LAYERS = 0x7f,
       SRC_CALC = 1u << 8 };   // this dot takes part in colour calculation

typedef struct {
    const Saturn *s;
    const Bg *bg;
    const Rotation *rot, *rot1;                   // RBG0's two parameters, and RBG1 (NULL when off)
    const unsigned *windows;
    const uint8_t *vis;
    const int (*offsets)[3];
    uint64_t *hit_count, *src_count;
    const uint16_t *mosaic_x;                     // the dot that stands for each column under a mosaic (4.11)
    unsigned mosaic;                              // MZCTL bits 0-4: NBG0-3 and RBG0
    unsigned rbg, mode, rot_window, select_window, calc_window, sptype, sp_rgb_mode, sp_caos;
    unsigned width, xs, ys, ccctl, offset_enable, offset_select;
    unsigned gradation_screen, gradation_source;  // BOKN, and its SRC_ bit (0: no gradation)
    int sprite8, extended, layer_dbg;
    unsigned sprite_mode;                         // TVMR TVM 0..4
    int64_t sprite_rot[6];                        // rotation parameter A: Xst, Yst, dXst, dYst, dX, dY (1/1024 dot)
} Frame;

typedef struct {
    unsigned y;
    WindowSpan win0, win1;
    unsigned x[4], base_y[4], step[4];
    uint32_t back, line_colour;                   // the back screen and the line colour screen of this line
    unsigned line_word;                           // the colour RAM address of the latter
} Line;

// Colour calculation ratio of a scroll screen or of the back screen: the register value n stands for
// (31-n)/32 of the top image and (n+1)/32 of the second one; returns the former, out of 32.
static unsigned screen_ratio(const Saturn *s, unsigned source)
{
    const unsigned n = source == SRC_BACK ? reg(s, 0x10e) >> 8
                     : source == SRC_RBG0 ? reg(s, 0x10c)
                     : reg(s, 0x108 + (__builtin_ctz(source) / 2) * 2) >> ((__builtin_ctz(source) & 1) * 8);
    return 31u - (n & 31u);
}

static uint32_t average(uint32_t a, uint32_t b)
{
    return ((a & 0xfefefe) >> 1) + ((b & 0xfefefe) >> 1) + (a & b & 0x010101) + 0xff000000u;
}

/* The sprite dot under column x, as the 16-bit word of the types that take two bytes. */
static inline unsigned sprite_word(const Frame *f, unsigned x, unsigned y)
{
    if (f->sprite_mode == 2u || f->sprite_mode == 3u) {
        // Rotated frame buffer read (ST-058 6.4): screen coordinates from rotation parameter A.
        const int64_t hx = (int64_t)(x / f->xs), vy = (int64_t)(y / f->ys);
        const int64_t fx = f->sprite_rot[0] + vy * f->sprite_rot[2] + hx * f->sprite_rot[4];
        const int64_t fy = f->sprite_rot[1] + vy * f->sprite_rot[3] + hx * f->sprite_rot[5];
        const int px = (int)(fx >> 10), py = (int)(fy >> 10);
        const int h = f->sprite_mode == 3u ? 512 : 256;
        if (px < 0 || py < 0 || px >= 512 || py >= h) return 0;
        if (f->sprite_mode == 3u) {
            const unsigned dot = f->vis[py * 512u + px];
            return !dot || f->sptype >= 8 ? dot : 0xff00u | dot;
        }
        const unsigned at = ((unsigned)(py * 512 + px)) * 2u;
        return ((unsigned)f->vis[at] << 8) | f->vis[at + 1];
    }
    if (f->sprite8) {   // the upper byte reads as ones, except where the sprite types take 8 bits
        const unsigned dot = f->vis[(y / f->ys) * 1024u + (x & 1023u)];
        return !dot || f->sptype >= 8 ? dot : 0xff00u | dot;
    }
    const unsigned at = ((y / f->ys) * 512u + x / f->xs) * 2u;
    return ((unsigned)f->vis[at] << 8) | f->vis[at + 1];
}

/* The colour a screen (BOKN number: 0 sprites, 2 NBG0, 4 NBG1, 5 NBG2, 6 NBG3) has at column x, 0 where it is
 * transparent: the input of the gradation calculation.  A rotating screen (RBG0, RBG1) is not handled. */
static uint32_t gradation_dot(const Frame *f, const Line *l, unsigned screen, unsigned x)
{
    const Saturn *s = f->s;
    const unsigned y = l->y, column = screen && (f->mosaic >> (screen == 2u ? 0 : screen - 3u) & 1u) ? f->mosaic_x[x] : x;
    uint32_t c = 0;
    if (screen == 0) {
        static const uint8_t data_bits[16] = {11, 11, 11, 11, 10, 11, 10, 9, 7, 6, 6, 6, 8, 8, 8, 8};
        const unsigned px = sprite_word(f, x, y);
        if (f->sp_rgb_mode && (px & 0x8000)) return rgb555(px);
        const unsigned data = px & ((1u << data_bits[f->sptype]) - 1u);
        if (!px || !data || data == (1u << data_bits[f->sptype]) - 2u) return 0;
        return cram_color(s, data + (f->sp_caos << 8));
    }
    const unsigned n = screen == 2u ? 0u : screen - 3u;
    if (!f->bg[n].on) return 0;
    const unsigned bx = (l->x[n] + column * l->step[n]) >> 8;
    return bg_pixel(s, &f->bg[n], bx, bg_row(s, &f->bg[n], l->x[n], l->base_y[n], l->step[n], column), &c, NULL) ? c : 0;
}

// The top image of the dot with what colour calculation makes of it (12.1).
static uint32_t calculate(const Frame *f, const Line *l, unsigned x, const Screen stack[3], uint32_t line_colour, unsigned sprite_ratio)
{
    const unsigned ccctl = f->ccctl, top = stack[0].source & SRC_LAYERS, second = stack[1].source & SRC_LAYERS;
    uint32_t under = stack[1].color;
    /* 12.2: the designated screen, as top or second image, gives the second one: its dots x-2, x-1 and x in the
     * ratio 1:1:2.  No line colour screen and no extended calculation with it. */
    const int graded = f->gradation_source && (top == f->gradation_source || second == f->gradation_source);
    // 11.3: the line colour screen goes in as second image when LNCLEN names the top one (its bit 5 is the sprites).
    const int line = !graded && (reg(f->s, 0xe8) & (top == SRC_SPRITE ? 0x20u : top & 0x1f)) != 0;
    if (graded) {
        for (unsigned k = x < 2 ? x : 2, first = 1;; --k, first = 0) {
            const uint32_t dot = gradation_dot(f, l, f->gradation_screen, x - k);
            under = first ? dot : average(under, dot);
            if (!k) break;
        }
    } else if (f->extended) {   // the second image is itself mixed with the third
        const int mixed = second == SRC_SPRITE ? (stack[1].source & SRC_CALC) != 0 : (ccctl & second & 0x1f) != 0;
        if (mixed) under = average(under, stack[2].color);
        if (line) under = ccctl & 0x20 ? average(under, line_colour) : line_colour;
    } else if (line)
        under = line_colour;
    uint32_t color = 0xff000000u;
    if (ccctl & 0x100) {   // add as is
        for (unsigned shift = 0; shift < 24; shift += 8)
            color |= clamp_channel((int)((under >> shift) & 255) + (int)((stack[0].color >> shift) & 255)) << shift;
        return color;
    }
    const unsigned side = ccctl & 0x200 ? second : top;
    const int ratio = (int)((ccctl & 0x200) && line ? 31u - (reg(f->s, 0x10e) & 31u)
                            : side == SRC_SPRITE ? sprite_ratio : screen_ratio(f->s, side));
    for (unsigned shift = 0; shift < 24; shift += 8) {
        const int a = (int)((stack[0].color >> shift) & 255), b = (int)((under >> shift) & 255);
        color |= (uint32_t)(b + (((a - b) * ratio) >> 5)) << shift;
    }
    return color;
}

// Special priority (11.2) and special colour calculation (12.3) of one dot of the scroll screen n (4: RBG0):
// returns its priority number and adds SRC_CALC to its source when it takes part in colour calculation.
static unsigned special_dot(const Frame *f, unsigned n, unsigned attr, unsigned priority, unsigned *source)
{
    const Saturn *s = f->s;
    const unsigned codes = reg(s, 0x26) >> (((reg(s, 0x24) >> n) & 1) * 8);
    const int match = (codes >> (attr / DOT_CODE)) & 1;
    switch ((reg(s, 0xea) >> (n * 2)) & 3) {
    case 1: priority = (priority & 6) | !!(attr & DOT_PR); break;
    case 2: priority = (priority & 6) | ((attr & DOT_PR) && (attr & DOT_PALETTE) && match); break;
    default: break;
    }
    if (f->ccctl & (1u << n)) {
        const unsigned how = (reg(s, 0xee) >> (n * 2)) & 3;
        if (how == 0 || (how == 1 && (attr & DOT_CC)) || (how == 2 && (attr & DOT_CC) && match) ||
            (how == 3 && (attr & DOT_MSB)))
            *source |= SRC_CALC;
    }
    return priority;
}

static inline __attribute__((always_inline)) void compose_line(const Frame *f, const Line *l, uint32_t *out, const int general)
{
    const Saturn *s = f->s;
    const Bg *bg = f->bg;
    const Rotation *rot = f->rot;
    const unsigned y = l->y, xs = f->xs, ys = f->ys, sptype = f->sptype, sp_rgb_mode = f->sp_rgb_mode, ccctl = f->ccctl;
    const uint8_t *vis = f->vis;
    const Screen back_screen = {l->back, 0, SRC_BACK};
    for (unsigned x = 0; x < f->width; x++) {
        const unsigned px = sprite_word(f, x, y);
        const unsigned inside = (x >= l->win0.left && x <= l->win0.right) |
            ((x >= l->win1.left && x <= l->win1.right) << 2) |
            ((!sp_rgb_mode && sptype >= 2 && sptype < 8 && (px & 0x8000)) << 4);
        Screen stack[3] = {back_screen, back_screen, back_screen};
        unsigned sprite_ratio = 0;
        unsigned shade = 0, shade_priority = 0;       // the screens a sprite shadow halves, and its priority
        int rbg_line = -1, rbg1_line = -1;            // line colour data of the coefficients
        for (int n = 3; n >= 0; n--) {               // NBG0 wins priority ties, so it is tested last with >=
            // the special priority function can raise a screen of priority 0
            const int rbg1 = n == 0 && f->rot1;
            if ((!bg[n].on && !rbg1) || (!bg[n].prio && !(general && (reg(s, 0xea) >> (n * 2) & 3))) || window_cut(f->windows[n], inside))
                continue;
            uint32_t c;
            const unsigned column = general && (f->mosaic >> n & 1) ? f->mosaic_x[x] : x;
            const unsigned bx = (l->x[n] + column * l->step[n]) >> 8;
            const unsigned by = bg_row(s, &bg[n], l->x[n], l->base_y[n], l->step[n], column);
            unsigned attr;
            if (rbg1 ? rotation_pixel(s, f->rot1, NULL, column / xs, y, &c, general ? &attr : NULL, &rbg1_line)
                     : bg_pixel(s, &bg[n], bx, by, &c, general ? &attr : NULL)) {
                if (f->layer_dbg) f->hit_count[n]++;
                unsigned source = 1u << n, priority = bg[n].prio;
                if (general) priority = special_dot(f, (unsigned)n, attr, priority, &source);
                if (!general || priority) insert_screen(stack, (Screen){c, priority, source});
            }
        }
        if (f->rbg && !window_cut(f->rot_window, inside)) {
            const unsigned sel = f->mode == 1 || (f->mode == 3 && window_cut(f->select_window & ~0x20u, inside));
            unsigned priority = rot[sel].bg.prio;
            uint32_t c;
            unsigned attr;
            if ((priority || (general && (reg(s, 0xea) >> 8 & 3))) &&
                rotation_pixel(s, &rot[sel], f->mode == 2 ? &rot[1] : NULL, (general && (f->mosaic & 0x10) ? f->mosaic_x[x] : x) / xs, y, &c,
                               general ? &attr : NULL, &rbg_line)) {
                if (f->layer_dbg) f->hit_count[4]++;
                unsigned source = SRC_RBG0;
                if (general) priority = special_dot(f, 4, attr, priority, &source);
                if (!general || priority) insert_screen(stack, (Screen){c, priority, source});
            }
        }
        if (px && !window_cut(f->windows[4], inside)) {                 // sprite: wins ties against every background
            unsigned prio = 0, data = px, ratio_index = 0, msb = 1;
            uint32_t c = 0;
            int opaque = 1;
            if (sp_rgb_mode && (px & 0x8000)) {
                c = rgb555(px); prio = reg(s, 0xf0) & 7;
            } else {
                // per sprite type: colour data width, then the priority and colour calculation ratio bits (9.1)
                static const uint8_t data_bits[16] = {11, 11, 11, 11, 10, 11, 10, 9, 7, 6, 6, 6, 8, 8, 8, 8};
                static const uint8_t pr_shift[16] = {14, 13, 14, 13, 13, 12, 12, 12, 7, 7, 6, 0, 7, 7, 6, 0};
                static const uint8_t pr_mask[16] = {3, 7, 1, 3, 3, 7, 7, 7, 1, 1, 3, 0, 1, 1, 3, 0};
                static const uint8_t cc_shift[16] = {11, 11, 11, 11, 10, 11, 10, 9, 0, 6, 0, 6, 0, 6, 0, 6};
                static const uint8_t cc_mask[16] = {7, 3, 7, 3, 7, 1, 3, 7, 0, 1, 0, 3, 0, 1, 0, 3};
                const unsigned raw = sptype >= 8 ? px & 0xff : px;
                const unsigned pi = (raw >> pr_shift[sptype]) & pr_mask[sptype];
                data = raw & ((1u << data_bits[sptype]) - 1u);
                if (!data) opaque = 0;
                // Chapter 14.  SDCTL bits 0-5 are the source bits of the screens.  A normal shadow (all data bits
                // but the lowest) and a transparent one (only the MSB, TPSDSL set) are not drawn and shade what is
                // under them; a sprite with the MSB set shades itself.  A sprite window takes the MSB for itself.
                if (data == (1u << data_bits[sptype]) - 2u) {
                    opaque = 0;
                    shade = reg(s, 0xe2) & 0x3f;
                } else if (sptype >= 2 && sptype < 8 && (raw & 0x8000) && !f->sprite8 && !(reg(s, 0xe0) & 0x10)) {
                    if (!(raw & 0x7fff)) shade = reg(s, 0xe2) & 0x100 ? reg(s, 0xe2) & 0x3f : 0;
                    else if (data) shade = SRC_SPRITE;
                }
                prio = (reg(s, 0xf0 + (pi >> 1) * 2) >> ((pi & 1) * 8)) & 7;
                c = cram_color(s, data + (f->sp_caos << 8));
                if (general) {
                    ratio_index = (raw >> cc_shift[sptype]) & cc_mask[sptype];
                    msb = cram_msb(s, data + (f->sp_caos << 8));   // of the colour data, not of the sprite word
                }
            }
            shade_priority = prio;
            if (opaque && prio) {
                unsigned source = SRC_SPRITE;
                if (general) {
                    // 9.2: calculation by the priority number against the condition number, or by the colour data MSB
                    if (ccctl & 0x40) {
                        const unsigned spctl = reg(s, 0xe0), limit = (spctl >> 8) & 7, how = (spctl >> 12) & 3;
                        if (how == 0 ? prio <= limit : how == 1 ? prio == limit : how == 2 ? prio >= limit : msb) source |= SRC_CALC;
                    }
                    sprite_ratio = 31u - ((reg(s, 0x100 + (ratio_index >> 1) * 2) >> ((ratio_index & 1) * 8)) & 31u);
                }
                insert_screen(stack, (Screen){c, prio, source});
            }
        }
        const unsigned source = stack[0].source & SRC_LAYERS;
        if (f->layer_dbg) { for (unsigned b = 0; b < 7; ++b) if (source == (1u << b)) f->src_count[b]++; }
        uint32_t col = stack[0].color;
        if (general && (stack[0].source & SRC_CALC) && !window_cut(f->calc_window, inside)) {
            uint32_t line_colour = l->line_colour;
            const int data = source == SRC_RBG0 ? rbg_line : source == 1u ? rbg1_line : -1;
            if (data >= 0) line_colour = cram_color(s, (l->line_word & 0x780u) | (unsigned)data);
            col = calculate(f, l, x, stack, line_colour, sprite_ratio);
        }
        if (f->offset_enable & source)
            col = apply_color_offset(col, f->offsets[(f->offset_select & source) != 0]);
        if ((shade & source) && shade_priority && shade_priority >= stack[0].priority)
            col = 0xff000000u | ((col >> 1) & 0x7f7f7f);
        out[x] = col;
    }
}

static uint8_t view_new[1u << 16];
void saturn_display_begin(Saturn *s)
{
    struct SaturnDisplayView *v = &s->view;
    if (!v->valid || !v->count) return;
    for (uint32_t i = 0; i < v->count; ++i) {
        uint8_t *b = v->offset[i] < sizeof s->state.vdp2 ? &s->state.vdp2[v->offset[i]] : &s->state.cram[v->offset[i] - sizeof s->state.vdp2];
        view_new[i] = *b;
    }
    for (uint32_t i = v->count; i-- > 0;) {
        uint8_t *b = v->offset[i] < sizeof s->state.vdp2 ? &s->state.vdp2[v->offset[i]] : &s->state.cram[v->offset[i] - sizeof s->state.vdp2];
        *b = v->old[i];
    }
}
void saturn_display_end(Saturn *s)
{
    struct SaturnDisplayView *v = &s->view;
    if (!v->valid || !v->count) return;
    for (uint32_t i = 0; i < v->count; ++i) {
        uint8_t *b = v->offset[i] < sizeof s->state.vdp2 ? &s->state.vdp2[v->offset[i]] : &s->state.cram[v->offset[i] - sizeof s->state.vdp2];
        *b = view_new[i];
    }
}

int saturn_render(const Saturn *s, uint32_t *argb, unsigned *w, unsigned *h)
{
    const int render_timed = s->processing != NULL || vdp2_dbg();
    const uint64_t render_ns = render_timed ? vdp_mono_ns() : 0;
    const unsigned tvmd = reg(s, 0x00);
    const unsigned xs = (tvmd & 2) ? 2 : 1;              // HRESO bit 1: hi-res (640/704); the VDP1 layer stays 320 wide
    const unsigned monitor = (tvmd & 4) ? 1u : 0u;       // exclusive 31 kHz monitor mode: VRESO ignored, 480 lines
    const unsigned ys = monitor || ((tvmd >> 6) & 3) == 3 ? 2 : 1;  // double density / monitor: 2 screen lines per VDP1 line
    const unsigned width = ((tvmd & 1) ? 352 : 320) * xs;
    const unsigned vres = (tvmd >> 4) & 3;
    const unsigned height = monitor ? 480u : (vres == 0 ? 224 : vres == 1 ? 240 : 256) * ys;
    *w = width; *h = height;
    if (!(tvmd & 0x8000)) { memset(argb, 0, (size_t)width * height * sizeof *argb); return -1; }

    Bg bg[4];
    for (int n = 0; n < 4; n++) bg_setup(s, &bg[n], n);

    // VDP1 sprite layer: the display shows the buffer the VDP1 does NOT draw into (the exchange publishes a finished
    // drawing); 0x0000 words are transparent.
    if (s->access_vdp1) s->access_vdp1(s->user, s->state.vdp1_draw_fb ^ 1, SATURN_VDP1_READ);
    saturn_vdp1_wait(s, s->state.vdp1_draw_fb ^ 1);
    const uint8_t *vis = s->state.framebuffer[s->state.vdp1_draw_fb ^ 1];
    if (v1_probe_n < 0) v1_probe_init();
    for (int i = 0; i < v1_probe_n; i++)
        fprintf(stderr, "v1vis f=%llu (%d,%d) = %04x\n", (unsigned long long)s->state.frame, v1_probe_x[i], v1_probe_y[i],
                r16(vis, (unsigned)(v1_probe_y[i] * 512 + v1_probe_x[i]) * 2u));
    const unsigned spctl = reg(s, 0xe0), sptype = spctl & 15, sp_rgb_mode = (spctl >> 5) & 1;
    const unsigned sp_caos = (reg(s, 0xe6) >> 4) & 7;
    const unsigned back = reg(s, 0xac), back_addr = (((back & 7) << 16) | reg(s, 0xae)) * 2;

    const unsigned ccctl = reg(s, 0xec), calc_window = reg(s, 0xd6) >> 8;
    const unsigned offset_enable = reg(s, 0x110), offset_select = reg(s, 0x112);
    int offsets[2][3];
    for (unsigned bank = 0; bank < 2; ++bank) {
        for (unsigned channel = 0; channel < 3; ++channel) {
            const unsigned raw = reg(s, 0x114 + 6 * bank + 2 * channel) & 0x1ff;
            offsets[bank][channel] = (int)raw - (raw & 0x100 ? 512 : 0);
        }
    }

    Rotation rot[2], rot1;
    const unsigned rbg = reg(s, 0x20) & 0x10, mode = reg(s, 0xb0) & 3, rbg1 = reg(s, 0x20) & 0x20;
    const unsigned rot_window = reg(s, 0xd4) & 255, select_window = reg(s, 0xd6) & 255;
    if (rbg) {
        rotation_setup(s, &rot[0], 0);
        rotation_setup(s, &rot[1], 1);
    }
    if (rbg1) rbg1_setup(s, &rot1);
    int layer_dbg = 0;
    {
        static int frame_dbg = -2;
        if (frame_dbg == -2) { const char *e = getenv("DEEPEEL_SAT_VDP2_LAYERDBG"); frame_dbg = e ? atoi(e) : -1; }
        if (frame_dbg >= 0 && (int)s->state.frame == frame_dbg) layer_dbg = 1;
    }
    uint64_t src_count[7] = {0}, hit_count[5] = {0};
    if (layer_dbg) {
        fprintf(stderr, "layerdbg f=%llu rbg=%x mode=%u rotwin=%04x selwin=%04x\n",
                (unsigned long long)s->state.frame, rbg, mode, rot_window, select_window);
        for (unsigned n = 0; n < 4; ++n)
            fprintf(stderr, "  nbg%u on=%d prio=%u bitmap=%d nc=%d bm=%dx%d addr=%x scx=%x scy=%x caos=%u cp=%u\n",
                    n, bg[n].on, bg[n].prio, bg[n].bitmap, bg[n].ncolors_mode, bg[n].bm_w, bg[n].bm_h,
                    bg[n].bm_addr, bg[n].scx, bg[n].scy, bg[n].caos, bg[n].cp_access);
        if (rbg) for (unsigned i = 0; i < 2; ++i)
            fprintf(stderr, "  rot%u prio=%u over=%u start=%lld,%lld line=%lld,%lld dot=%lld,%lld pivot=%lld,%lld scale=%lld,%lld\n",
                    i, rot[i].bg.prio, rot[i].over, (long long)rot[i].start[0], (long long)rot[i].start[1],
                    (long long)rot[i].line[0], (long long)rot[i].line[1], (long long)rot[i].dot[0], (long long)rot[i].dot[1],
                    (long long)rot[i].pivot[0], (long long)rot[i].pivot[1], (long long)rot[i].scale[0], (long long)rot[i].scale[1]);
        fprintf(stderr, "  rpt=%04x,%04x rpmd=%04x ktctl=%04x ktaof=%04x ovpnr=%04x,%04x plsz=%04x chctlb=%04x pncr=%04x\n",
                reg(s,0xbc),reg(s,0xbe),reg(s,0xb0),reg(s,0xb4),reg(s,0xb6),reg(s,0xb8),reg(s,0xba),reg(s,0x3a),reg(s,0x2a),reg(s,0x38));
    }
    const unsigned windows[] = {reg(s, 0xd0) & 255, reg(s, 0xd0) >> 8,
                                reg(s, 0xd2) & 255, reg(s, 0xd2) >> 8, reg(s, 0xd4) >> 8};
    const unsigned sprite_tvm = s->state.vdp1_regs[1] & 7u;
    const int sprite8 = sprite_tvm == 1u || sprite_tvm == 3u;   // one byte a dot: high-res or rotation 8
    int64_t sprite_rot[6] = { 0, 0, 0, 0, 0, 0 };
    if (sprite_tvm == 2u || sprite_tvm == 3u) {
        const unsigned a = (((reg(s, 0xbc) << 17) | (reg(s, 0xbe) << 1)) & 0xfff7cu);
        sprite_rot[0] = signed_field(v2l(s, a) >> 6, 1u << 22);
        sprite_rot[1] = signed_field(v2l(s, a + 4) >> 6, 1u << 22);
        sprite_rot[2] = signed_field(v2l(s, a + 12) >> 6, 1u << 12);
        sprite_rot[3] = signed_field(v2l(s, a + 16) >> 6, 1u << 12);
        sprite_rot[4] = signed_field(v2l(s, a + 20) >> 6, 1u << 12);
        sprite_rot[5] = signed_field(v2l(s, a + 24) >> 6, 1u << 12);
    }
    // The general compositor is only worth its cost when a register asks for it.
    const unsigned mzctl = reg(s, 0x22), mosaic = mzctl & 0x1f;
    const int general = (ccctl & 0x7f) || (reg(s, 0xea) & 0x3ff) || mosaic;
    // a rotating screen takes the horizontal mosaic only; in double density the vertical size counts two lines a step
    const unsigned mosaic_h = ((mzctl >> 8) & 15) + 1, mosaic_v = (((mzctl >> 12) & 15) + 1) * ys;
    uint16_t mosaic_x[SATURN_VDP_MAX_W];
    if (mosaic)
        for (unsigned x = 0, first = 0; x < width; ++x) {
            if (x - first == mosaic_h) first = x;
            mosaic_x[x] = (uint16_t)first;
        }
    /* gradation: normal TV mode, colour RAM mode 0 and a scroll screen or the sprites */
    static const uint8_t gradation_sources[8] = { SRC_SPRITE, 0, 1, 0, 2, 4, 8, 0 };
    const unsigned gradation_screen = (ccctl >> 12) & 7u;
    const unsigned gradation_source = (tvmd & 6) || !(ccctl & 0x8000u) || (reg(s, 0x0e) & 0x3000u) || (gradation_screen == 2u && rbg1)
                                          ? 0u : gradation_sources[gradation_screen];
    const Frame frame = {
        .gradation_screen = gradation_screen, .gradation_source = gradation_source,
        .s = s, .bg = bg, .rot = rot, .rot1 = rbg1 ? &rot1 : NULL, .rbg = rbg, .mode = mode, .rot_window = rot_window, .select_window = select_window,
        .windows = windows, .calc_window = calc_window, .vis = vis, .sprite8 = sprite8, .sptype = sptype,
        .sprite_mode = sprite_tvm, .sprite_rot = { sprite_rot[0], sprite_rot[1], sprite_rot[2], sprite_rot[3], sprite_rot[4], sprite_rot[5] },
        .sp_rgb_mode = sp_rgb_mode, .sp_caos = sp_caos, .width = width, .xs = xs, .ys = ys, .ccctl = ccctl,
        .extended = !(tvmd & 6) && (ccctl & 0x400), .offset_enable = offset_enable, .offset_select = offset_select,
        .mosaic_x = mosaic_x, .mosaic = mosaic, .offsets = offsets, .layer_dbg = layer_dbg, .hit_count = hit_count, .src_count = src_count,
    };
    Line line;
    for (unsigned y = 0; y < height; y++) {
        line.win0 = window_span(s, 0, y, xs, ys);
        line.win1 = window_span(s, 1, y, xs, ys);
        for (unsigned n = 0; n < 4; ++n) {
            bg_line(s, &bg[n], mosaic >> n & 1 ? y - y % mosaic_v : y, &line.x[n], &line.base_y[n], &line.step[n]);
        }
        line.back = rgb555(v2w(s, (back & 0x8000) ? back_addr + y * 2 : back_addr));
        if (general) {   // a colour RAM address, one for the picture or one a line (7.1)
            const unsigned table = reg(s, 0xa8), at = (((table & 7) << 16) | reg(s, 0xaa)) * 2;
            line.line_word = v2w(s, table & 0x8000 ? at + y * 2 : at) & 0x7ff;
            line.line_colour = cram_color(s, line.line_word);
        }
        line.y = y;
        if (general) compose_line(&frame, &line, argb + y * width, 1);
        else         compose_line(&frame, &line, argb + y * width, 0);
    }
    if (layer_dbg)
        fprintf(stderr, "  hits nbg=%llu,%llu,%llu,%llu rbg=%llu src back=%llu n0=%llu n1=%llu n2=%llu n3=%llu rbg=%llu spr=%llu\n",
                (unsigned long long)hit_count[0], (unsigned long long)hit_count[1], (unsigned long long)hit_count[2], (unsigned long long)hit_count[3],
                (unsigned long long)hit_count[4], (unsigned long long)src_count[5],
                (unsigned long long)src_count[0], (unsigned long long)src_count[1], (unsigned long long)src_count[2],
                (unsigned long long)src_count[3], (unsigned long long)src_count[4], (unsigned long long)src_count[6]);
    if (render_timed)
        saturn_vdp2_report((Saturn *)s, width, height, (double)(vdp_mono_ns() - render_ns) / 1000.0);
    return 0;
}
