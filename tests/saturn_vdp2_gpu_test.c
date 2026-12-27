/* Random VDP2 scenes composed by the software renderer and by the Vulkan one: every pixel must agree.
 * The software one draws no sprite dot without colour data, so the scenes do without them.
 * "hash" uses them, for comparing two builds of the shader: it prints one line per scene, with SATURN_SCALE=N for
 * the enlarged picture too.
 * usage: saturn_vdp2_gpu_test [SCENES [SEED [hash]]]
 * Exit 77 (skipped) without a usable Vulkan device. */
#include "saturn_vulkan.h"
#include "saturn_vdp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static Saturn machine;
static uint32_t seed = 1;
static uint32_t rnd(uint32_t n) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed % n; }
static void reg(unsigned at, unsigned value) { machine.state.vdp2_regs[at] = (uint8_t)(value >> 8); machine.state.vdp2_regs[at + 1] = (uint8_t)value; }
static void vram(unsigned at, uint32_t value) { for (int i = 0; i < 4; i++) machine.state.vdp2[at + (unsigned)i] = (uint8_t)(value >> (24 - 8 * i)); }

static void scene(void)
{
    memset(machine.state.vdp2_regs, 0, sizeof machine.state.vdp2_regs);
    for (unsigned at = 0; at < sizeof machine.state.vdp2;) {
        const unsigned byte = rnd(4) ? rnd(256) : 0;
        for (unsigned n = 1 + rnd(12); n && at < sizeof machine.state.vdp2; n--) machine.state.vdp2[at++] = (uint8_t)byte;
    }
    for (unsigned i = 0; i < sizeof machine.state.cram; i++) machine.state.cram[i] = (uint8_t)rnd(256);
    for (unsigned b = 0; b < 2; b++)
        for (unsigned at = 0; at < sizeof machine.state.framebuffer[b];) {
            static const uint16_t shadows[] = { 0x07fe, 0x47fe, 0x87fe, 0xc7fe, 0x00fe, 0x007e, 0x8000 };
            const unsigned word = rnd(3) ? 0 : rnd(8) ? rnd(65536) : shadows[rnd(7)];
            for (unsigned n = 1 + rnd(40); n && at < sizeof machine.state.framebuffer[b]; n--, at += 2) {
                machine.state.framebuffer[b][at] = (uint8_t)(word >> 8);
                machine.state.framebuffer[b][at + 1] = (uint8_t)word;
            }
        }
    reg(0x00, 0x8000);                                    /* display on, 320 x 224 */
    reg(0x0e, rnd(3) << 12 | rnd(4) << 8 | (rnd(3) ? 0 : rnd(256)) | (rnd(8) ? 0 : 0x8000));   /* CRKTE, banks */
    if (rnd(3)) for (unsigned at = 0x10; at < 0x20; at += 2) reg(at, rnd(65536) & 0x7777);   /* access slots */
    reg(0x20, rnd(32) | rnd(32) << 8 | (rnd(5) ? 0 : 0x20));   /* 0x20: RBG1 */
    if (!rnd(4)) reg(0x22, rnd(65536) & 0xff1f);
    reg(0x24, rnd(32)); reg(0x26, rnd(65536));
    reg(0x28, rnd(65536) & 0x3f7f); reg(0x2a, rnd(65536) & 0x7733);
    reg(0x2c, rnd(65536) & 0x3737); reg(0x2e, rnd(64) & 0x37);
    for (unsigned at = 0x30; at < 0x3a; at += 2) reg(at, rnd(65536));
    static const uint8_t sizes[] = { 0, 1, 3 };
    reg(0x3a, sizes[rnd(3)] | sizes[rnd(3)] << 2 | sizes[rnd(3)] << 4 | sizes[rnd(3)] << 6 | sizes[rnd(3)] << 8 | sizes[rnd(3)] << 12 | rnd(4) << 10 | rnd(4) << 14);
    reg(0x3c, rnd(65536) & 0x3333); reg(0x3e, rnd(4) | rnd(4) << 4);
    for (unsigned at = 0x40; at < 0x70; at += 2) reg(at, rnd(65536) & 0x3f3f);
    for (unsigned at = 0x70; at < 0x98; at += 2) reg(at, rnd(65536) & 0x7ff);
    for (unsigned at = 0x78; at < 0x90; at += at == 0x7e ? 10 : 2) reg(at, at & 2 ? rnd(256) << 8 : rnd(4) ? 0 : 1);
    for (unsigned at = 0x78; at < 0x90; at += at == 0x7c ? 12 : 4) if (!rnd(2)) { reg(at, 1); reg(at + 2, 0); }
    if (!rnd(3)) { reg(0x9a, rnd(65536) & 0x3f3f); reg(0x9c, 3); reg(0x9e, rnd(32768) & ~1u); reg(0xa0, 2); reg(0xa2, rnd(32768) & ~1u); reg(0xa4, 3); reg(0xa6, rnd(32768) & ~1u); }
    reg(0xac, rnd(8)); reg(0xae, rnd(65536)); reg(0xa8, rnd(8)); reg(0xaa, rnd(65536));
    reg(0xb0, rnd(4)); reg(0xb4, rnd(2) ? 0 : rnd(65536) & 0x1f1f); reg(0xbc, 1); reg(0xbe, 0);
    for (unsigned p = 0; p < 2; p++) {                    /* rotation tables at 0x20000, near the identity */
        const unsigned a = 0x20000 + p * 0x80;
        for (unsigned i = 0; i < 0x80; i += 4) vram(a + i, 0);
        const uint32_t one = 0x10000;
        vram(a, rnd(512) * one); vram(a + 4, rnd(512) * one);
        vram(a + 16, one); vram(a + 20, one);             /* dYst, dX */
        vram(a + 28, rnd(2 * one) & ~63u); vram(a + 32, rnd(one) & ~63u); vram(a + 40, rnd(one) & ~63u); vram(a + 44, rnd(2 * one) & ~63u);
        vram(a + 76, 0x4000 + rnd(2 * one)); vram(a + 80, 0x4000 + rnd(2 * one));
        vram(a + 84, (0x8000 + rnd(512)) << 16); vram(a + 88, rnd(4) * one); vram(a + 92, rnd(4) * (one / 4));   /* coefficients */
    }
    for (unsigned at = 0xc0; at < 0xd0; at += 2) reg(at, rnd(at & 2 ? 224 : 640));
    if (!rnd(2)) { reg(0xd0, rnd(65536) & 0xbfbf); reg(0xd2, rnd(65536) & 0xbfbf); reg(0xd4, rnd(65536) & 0xbfbf); reg(0xd6, rnd(65536) & 0xbf8f); }
    reg(0xe0, rnd(16) | rnd(4) << 4 | rnd(8) << 8 | rnd(4) << 12); reg(0xe2, rnd(64) | rnd(2) << 8);
    reg(0xe4, rnd(65536) & 0x7777); reg(0xe6, rnd(128) & 0x77);
    reg(0xe8, rnd(64)); reg(0xea, rnd(1024)); reg(0xec, rnd(65536) & 0xf77f); reg(0xee, rnd(1024));
    for (unsigned at = 0xf0; at < 0xfe; at += 2) reg(at, rnd(65536) & 0x0707);
    for (unsigned at = 0x100; at < 0x110; at += 2) reg(at, rnd(65536) & 0x1f1f);
    if (!rnd(3)) for (unsigned at = 0x110; at < 0x120; at += 2) reg(at, rnd(512));
}

static unsigned regs_at(unsigned at) { return (unsigned)machine.state.vdp2_regs[at] << 8 | machine.state.vdp2_regs[at + 1]; }

/* Only what the software renderer knows. */
static void simplify(void)
{
    /* no dot without colour data but with a priority or a ratio (transparent here, drawn by the shader) */
    unsigned spctl = regs_at(0xe0);
    if (spctl & 0x20u) spctl &= ~0x10u;                   /* a sprite window wants palette data only (8.1) */
    reg(0xe0, spctl);
    static const uint8_t bits[16] = { 11, 11, 11, 11, 10, 11, 10, 9, 7, 6, 6, 6, 8, 8, 8, 8 };
    const unsigned type = spctl & 15u, mask = (1u << bits[type]) - 1u;
    for (unsigned b = 0; b < 2; b++)
        for (unsigned at = 0; at < sizeof machine.state.framebuffer[b]; at += 2) {
            uint8_t *dot = machine.state.framebuffer[b] + at;
            const unsigned word = (unsigned)dot[0] << 8 | dot[1];
            if ((spctl & 0x20u) && (word & 0x8000u)) {    /* RGB */
                if (type >= 8 && !(word & 255u)) dot[0] = dot[1] = 0;
                continue;
            }
            const unsigned data = word & mask;
            if (!data && !(type >= 2 && type < 8 && word == 0x8000u)) dot[0] = dot[1] = 0;
        }
}

static uint64_t hash(const uint32_t *p, size_t n)
{
    uint64_t h = 1469598103934665603u;
    for (size_t i = 0; i < n; i++) h = (h ^ (p[i] & 0xffffff)) * 1099511628211u;
    return h;
}

int main(int argc, char **argv)
{
    const unsigned scenes = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 0) : 100;
    const unsigned first = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 0) : 1;
    const int print = argc > 3;
    SaturnVulkan *video = saturn_vulkan_create();
    if (!video) { fprintf(stderr, "no Vulkan device: skipped\n"); return 77; }
    static uint32_t soft[SATURN_VDP_MAX_W * SATURN_VDP_MAX_H], hard[SATURN_VDP_MAX_W * SATURN_VDP_MAX_H];
    const size_t scale = saturn_vulkan_scale(video);
    uint32_t *large = scale > 1 ? malloc(scale * scale * sizeof hard * 2) : NULL;
    if (large && !saturn_vulkan_attach_vdp1(video, &machine)) { fprintf(stderr, "cannot attach\n"); return 1; }
    unsigned bad = 0;
    for (unsigned n = first; n < first + scenes; n++) {
        seed = n * 2654435761u | 1;
        scene();
        if (!print) simplify();
        unsigned w = 320, h = 224, vw = 0, vh = 0, lw = 0, lh = 0;
        saturn_display_begin(&machine);
        saturn_render(&machine, soft, &w, &h);
        saturn_display_end(&machine);
        if (!saturn_vulkan_render(video, &machine, NULL, hard, &vw, &vh)) { fprintf(stderr, "scene %u: no picture\n", n); return 1; }
        size_t differ = 0, at = 0;
        for (size_t i = 0; i < (size_t)w * h; i++) if ((soft[i] ^ hard[i]) & 0xffffff) { if (!differ++) at = i; }
        if (w != vw || h != vh) differ = (size_t)w * h;
        uint64_t big = 0;
        if (large) {
            if (!saturn_vulkan_enlarged(video, &machine, large, NULL, &lw, &lh)) { fprintf(stderr, "scene %u: no enlarged picture\n", n); return 1; }
            big = hash(large, (size_t)lw * lh);
        }
        if (print) printf("%u %016llx %016llx\n", n, (unsigned long long)hash(hard, (size_t)vw * vh), (unsigned long long)big);
        if (differ && bad++ < 20 && !print) printf("scene %u: %zu pixels differ, first at %zu,%zu (software %06x, Vulkan %06x)\n", n, differ, at % w, at / w, soft[at] & 0xffffff, hard[at] & 0xffffff);
    }
    if (large) saturn_vulkan_detach_vdp1(video, &machine);
    free(large);
    saturn_vulkan_close(video);
    if (!print) printf("%u scenes, %u differ\n", scenes, bad);
    return bad && !print;
}
