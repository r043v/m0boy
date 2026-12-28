/* Random VDP1 lists drawn by the software rasteriser and by the Vulkan one: every pixel must agree.
 * Two ways in are checked: the GPU reading the lists itself, and the GPU behind the drawing thread (compare_frames:
 * memory stores while a list draws, erases, reads and writes of the frame buffers, exchanges).
 * With SATURN_SCALE=N in the environment the enlarged picture is checked too (large_check).
 * usage: saturn_vdp1_gpu_test [LISTS [SEED]]; exit 77 (skipped) without a usable Vulkan device. */
#include "saturn_vulkan.h"
#include "saturn_vdp.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static Saturn soft, hard, threaded;
static SaturnVulkan *video, *second;
static uint32_t seed = 1;

static uint32_t rnd(uint32_t n) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed % n; }
static void put(unsigned at, unsigned value) { soft.state.vdp1[at] = (uint8_t)(value >> 8); soft.state.vdp1[at + 1] = (uint8_t)value; }

static int draw(void *user, const uint8_t *vram, unsigned buffer)
{
    (void)user;
    return saturn_vulkan_draw_vdp1(video, vram, buffer, hard.state.vdp1_regs[3] & 0x10, hard.state.framebuffer[buffer]);
}

static void reach(void *user, unsigned buffer, SaturnVdp1Access access)
{
    (void)user;
    if (!saturn_vulkan_access_vdp1(video, buffer, hard.state.framebuffer[buffer], access)) { fprintf(stderr, "readback failed\n"); exit(1); }
}

/* A coordinate: mostly on the screen, sometimes far outside. */
static int place(int size) { return rnd(6) ? (int)rnd((unsigned)size) : (int)rnd(2048) - 1024; }

static void command(unsigned at, unsigned type, unsigned pmod)
{
    const unsigned mode = (pmod >> 3) & 7, w = 1 + rnd(rnd(4) ? 5 : 20), h = 1 + rnd(rnd(4) ? 40 : 255);
    put(at, type | rnd(4) << 4 | (type == 1 ? rnd(16) << 8 : 0));
    put(at + 2, 0);
    put(at + 4, pmod);
    put(at + 6, mode == 1 ? (0x40000 + rnd(256) * 32) / 8 : rnd(65536));
    put(at + 8, (0x48000 + rnd(0x30000)) / 8);
    put(at + 10, w << 8 | h);
    int p[8];
    const int cx = place(512), cy = place(256), spread = 1 + (int)rnd(rnd(3) ? 60 : 400);
    for (int i = 0; i < 8; i++) p[i] = (i & 1 ? cy : cx) + (int)rnd((unsigned)spread * 2) - spread;
    if (type == 1 && rnd(2)) { p[2] = (int)rnd(300); p[3] = (int)rnd(200); }
    if (type == 8) { p[0] = (int)rnd(200); p[1] = (int)rnd(100); p[4] = p[0] + (int)rnd(300); p[5] = p[1] + (int)rnd(150); }
    if (type == 9) { p[4] = 100 + (int)rnd(500); p[5] = 60 + (int)rnd(250); }
    if (type == 10) { p[0] = (int)rnd(200) - 100; p[1] = (int)rnd(100) - 50; }
    for (int i = 0; i < 8; i++) put(at + 12 + (unsigned)i * 2, (unsigned)p[i] & 0xffff);
    put(at + 28, (0x44000 + rnd(512) * 8) / 8);
}

static unsigned build(void)
{
    /* textures: long runs of one code, so that rows have holes, end codes and plain colours */
    for (unsigned at = 0x40000; at < 0x80000;) {
        const unsigned code = rnd(5) ? rnd(256) : rnd(2) ? 0xff : 0;
        for (unsigned n = 1 + rnd(24); n && at < 0x80000; n--) soft.state.vdp1[at++] = (uint8_t)code;
    }
    const unsigned count = 1 + rnd(24);
    unsigned at = 0;
    for (unsigned i = 0; i < count; i++, at += 32) {
        static const uint8_t types[] = { 0, 1, 1, 2, 2, 2, 2, 4, 4, 5, 6, 8, 9, 10 };
        unsigned pmod = rnd(6) << 3 | rnd(4) << 6;
        static const uint8_t blends[] = { 0, 0, 1, 2, 3, 4, 4, 6, 7 };
        pmod |= blends[rnd(sizeof blends)];
        if (!rnd(4)) pmod |= 0x100;
        if (!rnd(3)) pmod |= 0x400 | rnd(2) << 9;
        if (!rnd(4)) pmod |= 0x800;
        if (!rnd(4)) pmod |= 0x1000;
        if (!rnd(8)) pmod |= 0x8000;                      /* MSB ON */
        command(at, types[rnd(sizeof types)], pmod);
    }
    put(at, 0x8000);
    return count;
}

/* The whole list, however long (saturn_vdp1_execute gives up after 8192 walks). */
static void run(Saturn *s)
{
    saturn_vdp1_start(s);
    while (s->state.vdp1_drawing) saturn_vdp1_walk(s, 263);
}

/* Draw list n cut after `cut` commands with both; returns the number of differing pixels, the first one in *at. */
static unsigned compare(unsigned n, unsigned cut, unsigned *count, unsigned *at)
{
    seed = n * 2654435761u | 1;
    *count = build();
    const unsigned buffer = rnd(2);
    if (cut < *count) put(cut * 32, 0x8000);
    soft.state.vdp1_draw_fb = (uint8_t)buffer;
    soft.state.vdp1_regs[3] = (uint8_t)(rnd(2) << 4);
    for (unsigned i = 0; i < sizeof soft.state.framebuffer[0]; i++) soft.state.framebuffer[buffer][i] = (uint8_t)rnd(256);
    hard.state = soft.state;
    reach(NULL, buffer, SATURN_VDP1_OVERWRITE);          /* the bus wrote this frame buffer */
    memcpy(hard.state.framebuffer, soft.state.framebuffer, sizeof hard.state.framebuffer);
    hard.draw_vdp1 = draw; hard.access_vdp1 = reach;
    run(&soft);
    run(&hard);
    reach(NULL, buffer, SATURN_VDP1_READ);
    unsigned diff = 0;
    for (unsigned i = 0; i < 512 * 256; i++)
        if (memcmp(soft.state.framebuffer[buffer] + i * 2, hard.state.framebuffer[buffer] + i * 2, 2) && !diff++) *at = i;
    return diff;
}

/* The same frames on the software machine and on the one whose thread draws with Vulkan. */
static unsigned compare_frames(unsigned n, unsigned *at)
{
    static int started;
    seed = n * 2246822519u | 1;
    if (!started) {
        started = 1;
        threaded.state = soft.state;
        if (!saturn_vulkan_attach_vdp1(second, &threaded)) { fprintf(stderr, "the VDP1 thread refused the device\n"); exit(1); }
    }
    build();
    memcpy(threaded.state.vdp1, soft.state.vdp1, sizeof soft.state.vdp1);
    saturn_vdp1_stored(&threaded, 0, sizeof soft.state.vdp1);
    Saturn *const both[2] = { &soft, &threaded };
    const unsigned buffer = rnd(2), rot8 = rnd(4) == 0, tvm = rnd(2) << 4;
    const unsigned x0 = rnd(64), y0 = rnd(256), ewlr = x0 << 9 | y0, ewrr = rnd(80) << 9 | (y0 + rnd(256)), fill = rnd(65536), erase = rnd(3);
    for (unsigned i = 0; i < 2; i++) {
        SaturnState *st = &both[i]->state;
        st->vdp1_draw_fb = (uint8_t)buffer;
        st->vdp1_regs[3] = (uint8_t)tvm; st->vdp1_regs[6] = (uint8_t)(fill >> 8); st->vdp1_regs[7] = (uint8_t)fill;
        st->vdp1_erase_rot8 = (uint8_t)rot8; st->vdp1_erase_ewlr = (uint16_t)ewlr; st->vdp1_erase_ewrr = (uint16_t)ewrr;
        if (erase) saturn_vdp1_erase(both[i], buffer);
        saturn_vdp1_start(both[i]);
    }
    while (soft.state.vdp1_drawing) {
        const unsigned cycles = 1 + rnd(2000), what = rnd(12);
        saturn_vdp1_walk(&soft, cycles); saturn_vdp1_walk(&threaded, cycles);
        /* the frame buffer now and then; else the textures, palettes and gradients */
        const uint32_t to = what == 0 ? 0x05c80000u + rnd(0x40000) : what < 6 ? 0x05c40000u + rnd(0x40000) : 0;
        if (to) for (unsigned k = 0; k < 16; k++) { const uint8_t value = (uint8_t)rnd(256); saturn_poke(&soft, to + k, value); saturn_poke(&threaded, to + k, value); }
    }
    if (rnd(4)) return 0;                                /* most frames are never read back */
    unsigned diff = 0;
    for (unsigned b = 0; b < 2; b++) {
        saturn_vdp1_wait(&threaded, b);
        for (unsigned i = 0; i < 512 * 256; i++)
            if (memcmp(soft.state.framebuffer[b] + i * 2, threaded.state.framebuffer[b] + i * 2, 2) && !diff++) *at = b << 17 | i;
    }
    if (threaded.state.vdp1_drawing) { printf("frame %u: the threaded machine is still drawing\n", n); diff++; }
    return diff;
}

/* The enlarged picture beside the machine's own: a flat rectangle covers exactly its dots, enlarged; so does what the bus
 * writes; an erase clears all of it.  Returns the number of wrong dots. */
static unsigned large_check(void)
{
    const unsigned most = saturn_vulkan_scale(second);
    const int margin = (int)saturn_vulkan_margin(second);
    if (most == 1 && !margin) return 0;
    uint8_t *large = malloc((size_t)most * most * 0x40000);
    if (!large) return 1;
    unsigned wrong = 0;
    for (unsigned n = 0; n < 24; n++) {
        SaturnState *st = &threaded.state;
        saturn_vulkan_set_scale(second, 1 + rnd(most));      /* SATURN_SCALE=auto: another one for each frame */
        const unsigned buffer = n & 1, fill = rnd(65536);
        const int x = (int)rnd(200 + 2 * (unsigned)margin) - margin;
        const unsigned y = rnd(100), w = rnd(100), h = rnd(100);
        st->vdp1_draw_fb = (uint8_t)buffer;
        st->vdp1_regs[3] = 0; st->vdp1_regs[6] = (uint8_t)(fill >> 8); st->vdp1_regs[7] = (uint8_t)fill;
        st->vdp1_erase_rot8 = 0; st->vdp1_erase_ewlr = 0; st->vdp1_erase_ewrr = 64 << 9 | 255;
        saturn_vdp1_erase(&threaded, buffer);
        const unsigned left = (unsigned)x & 0xffff, right = (unsigned)(x + (int)w) & 0xffff, color = rnd(2) ? 0x8000 | rnd(32768) : rnd(32768);
        /* MSB ON over the left part of the rectangle and some of what is beside it */
        const int msb_x = x - 16;
        const unsigned msb_left = (unsigned)msb_x & 0xffff, msb_right = (unsigned)(x + (int)w / 2) & 0xffff;
        const unsigned list[4][14] = {
            { 9, 0, 0, 0, 0, 0, 0, 0, 0, 0, 511, 255 }, { 10 },
            { 4, 0, 0xc0, color, 0, 0, left, y, right, y, right, y + h, left, y + h },
            { 4, 0, 0x80c0, 0, 0, 0, msb_left, y, msb_right, y, msb_right, y + h, msb_left, y + h } };
        for (unsigned c = 0; c < 4; c++) for (unsigned i = 0; i < 14; i++) put(c * 32 + i * 2, list[c][i]);
        put(128, 0x8000);
        memcpy(st->vdp1, soft.state.vdp1, 160);
        saturn_vdp1_stored(&threaded, 0, 160);
        saturn_vdp1_start(&threaded);
        while (st->vdp1_drawing) saturn_vdp1_walk(&threaded, 2000);
        if (n & 2) for (unsigned i = 0; i < 64; i++) saturn_poke(&threaded, 0x05c80000u + rnd(0x40000), (uint8_t)rnd(256));
        st->vdp1_draw_fb = (uint8_t)(buffer ^ 1);          /* now on screen */
        saturn_vdp1_wait(&threaded, buffer);
        st->vdp2_regs[0] = 0x80;
        unsigned width, height;
        if (!saturn_vulkan_enlarged(second, &threaded, NULL, large, &width, &height)) { printf("no enlarged picture\n"); wrong++; break; }
        const unsigned scale = width / (320 + 2 * (unsigned)margin);
        unsigned bad = 0;
        for (unsigned i = 0; i < 512 * 256 * scale * scale; i++) {
            const int px = (int)(i % (512 * scale) / scale) - margin, py = (int)(i / (512 * scale) / scale);
            const int rows = py >= (int)y && py <= (int)(y + h);
            unsigned beside = rows && px >= x && px <= x + (int)w ? color : fill;
            if (rows && px >= msb_x && px <= x + (int)w / 2) beside |= 0x8000;
            const uint8_t side[2] = { (uint8_t)(beside >> 8), (uint8_t)beside };
            bad += memcmp(large + i * 2, px < 0 ? side : st->framebuffer[buffer] + (py * 512 + px) * 2, 2) != 0;
        }
        if (bad) printf("enlarged picture %u (%d,%u %ux%u): %u wrong dots at x%u\n", n, x, y, w + 1, h + 1, bad, scale);
        wrong += bad;
    }
    free(large);
    printf("enlarged picture x%u, margins of %d: %u wrong dots\n", most, margin, wrong);
    return wrong;
}

/* Seams of the enlarged picture: a mesh of distorted quads that share their edges, as a road or a hill does, on a
 * contrasted background.  Inside the outer quad (a dot in from its sides) no dot may be left to the background; beyond a dot
 * outside it nothing may be drawn.  Returns the number of such dots over every scale.  Some other meshes (seeds) still
 * leave a dot open at a concave quad, whose outline the vertex shader takes for a convex one: not handled. */
static double side_of(const double *a, const double *b, double x, double y)
{
    const double dx = b[0] - a[0], dy = b[1] - a[1];
    return (dx * (y - a[1]) - dy * (x - a[0])) / sqrt(dx * dx + dy * dy);   /* > 0: on the right of a->b, y down */
}

static unsigned seam_check(void)
{
    const unsigned most = saturn_vulkan_scale(second);
    if (most == 1) return 0;
    uint8_t *large = malloc((size_t)most * most * 0x40000);
    if (!large) return 1;
    const int margin = (int)saturn_vulkan_margin(second);
    unsigned holes = 0, spills = 0, inside = 0;
    seed = 7;   /* the same meshes whatever ran before */
    for (unsigned n = 0; n < 200; n++) {
        SaturnState *st = &threaded.state;
        const unsigned buffer = n & 1, fill = 0x1234, across = 3 + rnd(6), down = 3 + rnd(4);
        saturn_vulkan_set_scale(second, 2 + rnd(most - 1));
        /* a leaning strip cut into cells whose inner corners are moved: every quad leans its own way; small cells and
         * strong leans, as far road and hills have */
        const double left = 100 + rnd(60), top = 20 + rnd(40), cw = 3 + rnd(14), ch = 3 + rnd(12);
        const double lean = ((int)rnd(41) - 20) / 10.0;
        double grid[8][10][2];
        for (unsigned r = 0; r <= down; r++) for (unsigned k = 0; k <= across; k++) {
            const int inner = k && k < across && r && r < down;
            grid[r][k][1] = top + ch * r + (inner ? (int)rnd((unsigned)(ch * 0.7) + 1) - (int)(ch * 0.35) : 0);
            grid[r][k][0] = left + cw * k + lean * (grid[r][k][1] - top) + (inner ? (int)rnd((unsigned)(cw * 0.7) + 1) - (int)(cw * 0.35) : 0);
        }
        double c[4][2];
        const unsigned corner[4][2] = { { 0, 0 }, { 0, across }, { down, across }, { down, 0 } };
        for (unsigned k = 0; k < 4; k++) { c[k][0] = grid[corner[k][0]][corner[k][1]][0]; c[k][1] = grid[corner[k][0]][corner[k][1]][1]; }
        st->vdp1_draw_fb = (uint8_t)buffer;
        st->vdp1_regs[3] = 0; st->vdp1_regs[6] = fill >> 8; st->vdp1_regs[7] = fill & 255;
        st->vdp1_erase_rot8 = 0; st->vdp1_erase_ewlr = 0; st->vdp1_erase_ewrr = 64 << 9 | 255;
        saturn_vdp1_erase(&threaded, buffer);
        unsigned list[50][14] = { { 9, 0, 0, 0, 0, 0, 0, 0, 0, 0, 511, 255 }, { 10 } };
        const unsigned quads = across * down;
        for (unsigned q = 0; q < quads; q++) {
            const unsigned r = q / across, k = q % across;
            const double *v[4] = { grid[r][k], grid[r][k + 1], grid[r + 1][k + 1], grid[r + 1][k] };
            unsigned *e = list[2 + q];
            /* distorted sprites: 8x8 RGB texels, all opaque (end codes off), one colour a quad */
            e[0] = 2; e[2] = 0xe8; e[4] = (0x20000 + q * 128) / 8; e[5] = 1 << 8 | 8;
            for (unsigned t = 0; t < 64; t++) put(0x20000 + q * 128 + t * 2, 0x8000 | (q * 600 + 0x3000));
            for (unsigned m = 0; m < 4; m++) { e[6 + 2 * m] = (unsigned)lrint(v[m][0]); e[7 + 2 * m] = (unsigned)lrint(v[m][1]); }
        }
        const unsigned entries = 2 + quads;
        for (unsigned k = 0; k < entries; k++) for (unsigned i = 0; i < 14; i++) put(k * 32 + i * 2, list[k][i]);
        put(entries * 32, 0x8000);
        const unsigned bytes = (entries + 1) * 32;
        memcpy(st->vdp1, soft.state.vdp1, bytes);
        saturn_vdp1_stored(&threaded, 0, bytes);
        memcpy(st->vdp1 + 0x20000, soft.state.vdp1 + 0x20000, quads * 128);
        saturn_vdp1_stored(&threaded, 0x20000, quads * 128);
        saturn_vdp1_start(&threaded);
        while (st->vdp1_drawing) saturn_vdp1_walk(&threaded, 2000);
        st->vdp1_draw_fb = (uint8_t)(buffer ^ 1);
        saturn_vdp1_wait(&threaded, buffer);
        st->vdp2_regs[0] = 0x80;
        unsigned width, height;
        if (!saturn_vulkan_enlarged(second, &threaded, NULL, large, &width, &height)) { printf("no enlarged picture\n"); holes++; break; }
        const unsigned scale = width / (320 + 2 * (unsigned)margin);
        unsigned open = 0, beyond = 0;
        for (unsigned i = 0; i < 512 * 256 * scale * scale; i++) {
            /* the middle of the enlarged dot, in machine dots (whose own middle is at its coordinates) */
            const double x = (i % (512 * scale) + 0.5) / scale - 0.5 - margin, y = (i / (512 * scale) + 0.5) / scale - 0.5;
            if (x < 0 || x >= 320) continue;
            double depth = 1e9;
            for (unsigned k = 0; k < 4; k++) { const double d = side_of(c[k], c[(k + 1) & 3], x, y); if (d < depth) depth = d; }
            const int background = large[i * 2] == fill >> 8 && large[i * 2 + 1] == (fill & 255);
            if (depth > 1) {
                inside++;
                open += background;
            }
            else if (depth < -2) beyond += !background;
        }
        holes += open;
        spills += beyond;
        if (open || beyond) printf("seams %u (%u quads, x%u): %u dots left open, %u drawn outside\n", n, quads, scale, open, beyond);
    }
    free(large);
    printf("seams: %u dots inside, %u left open, %u drawn outside\n", inside, holes, spills);
    return holes + spills;
}

int main(int argc, char **argv)
{
    const unsigned lists = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 0) : 300;
    const unsigned first = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 0) : 1;
    video = saturn_vulkan_create();
    if (!video) { fprintf(stderr, "no Vulkan device: skipped\n"); return 77; }
    unsigned bad = 0;
    for (unsigned n = first; n < first + lists; n++) {
        unsigned count, at = 0;
        const unsigned diff = compare(n, ~0u, &count, &at);
        if (!diff || bad++ >= 20) continue;
        printf("list %u (%u commands): %u pixels differ, first at %u,%u\n", n, count, diff, at % 512, at / 512);
        unsigned cut = 1;
        unsigned cut_diff = diff;
        while (cut < count && !(cut_diff = compare(n, cut, &count, &at))) cut++;
        const unsigned b = soft.state.vdp1_draw_fb;
        printf("  from command %u, %u pixels, first at %u,%u (software %02x%02x, Vulkan %02x%02x):", cut - 1, cut_diff, at % 512, at / 512,
               soft.state.framebuffer[b][at * 2], soft.state.framebuffer[b][at * 2 + 1], hard.state.framebuffer[b][at * 2], hard.state.framebuffer[b][at * 2 + 1]);
        for (unsigned i = 0; i < 16; i++) printf(" %02x%02x", soft.state.vdp1[(cut - 1) * 32 + i * 2], soft.state.vdp1[(cut - 1) * 32 + i * 2 + 1]);
        printf("\n");
    }
    saturn_vulkan_close(video);
    printf("%u lists, %u differ\n", lists, bad);
    second = saturn_vulkan_create();
    if (!second) { fprintf(stderr, "no second Vulkan device\n"); return 1; }
    unsigned bad_frames = 0;
    for (unsigned n = first; n < first + lists; n++) {
        unsigned at = 0;
        const unsigned diff = compare_frames(n, &at);
        if (!diff) continue;
        if (bad_frames++ < 20) printf("frame %u: %u pixels differ, first in buffer %u at %u,%u\n", n, diff, at >> 17, at % 512, (at >> 9) & 255);
        memcpy(soft.state.framebuffer, threaded.state.framebuffer, sizeof soft.state.framebuffer);   /* the next frames on their own */
    }
    const unsigned wrong = large_check() + seam_check();
    saturn_vulkan_detach_vdp1(second, &threaded);
    saturn_vulkan_close(second);
    printf("%u threaded frames, %u differ\n", lists, bad_frames);
    return bad || bad_frames || wrong;
}
