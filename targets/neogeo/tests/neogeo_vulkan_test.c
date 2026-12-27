#include "m0_vk.h"
#include "neogeo_capture.h"
#include "neogeo_lspc_spirv.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "failed at line %d\n", __LINE__); exit(1); } } while (0)
#define W NG_WIDTH
#define H NG_HEIGHT
static unsigned seed = 1;
static unsigned rnd(unsigned n) { seed = seed * 1664525u + 1013904223u; return (unsigned)(((uint64_t)(seed >> 8) * n) >> 24); }
static uint32_t expected[W * H], got[W * H];
static M0VCapture capture;
static uint8_t rom_p[256], rom_bios[256], rom_m[256], rom_s[0x8000], rom_sfix[0x8000], rom_lo[0x10000], rom_c[0x8000];
static void mark_all(void) {
    memset(ng_vram_dirty, 1, sizeof ng_vram_dirty);
    memset(ng_pal_dirty, 1, sizeof ng_pal_dirty);
}
static void frame(M0Vk *vk, NgMachine *m, unsigned n, int mid)
{
    NgState *s = ng_state(m);
    for (unsigned y = 0; y < H; y++) {
        const unsigned line = y + 16;
        if (mid) {
            if (!rnd(11)) for (unsigned i = 0; i < 8; i++) {
                const unsigned w = rnd(0x8800);
                s->vram[w] = (uint16_t)rnd(65536);
                ng_vram_dirty[(w * 2) >> 8] = 1;
            }
            if (!rnd(17)) {
                const unsigned w = rnd(0x2000);
                s->palette[w >> 12][w & 0xfff] = (uint16_t)rnd(65536);
                ng_pal_dirty[(w * 2) >> 8] = 1;
            }
            if (!rnd(23)) { s->sys = (uint8_t)rnd(256); }
            if (!rnd(29)) { s->vmode = (uint16_t)rnd(65536); }
            if (!rnd(31)) { s->anim = (uint8_t)rnd(256); }
        }
        ng_prepare_line_list(m, line);
        neogeo_capture_line(&capture, m, line);
        ng_render_line(m, line, expected + y * W);
    }
    CHECK(m0_vk_composite(vk, &capture));
    CHECK(m0_vk_read(vk, got));
    for (unsigned i = 0; i < W * H; i++) if (got[i] != expected[i]) {
        fprintf(stderr, "frame %u: pixel %u,%u is %08x, software %08x\n", n, i % W, i / W, got[i], expected[i]);
        exit(1);
    }
}
int main(void)
{
    for (unsigned i = 0; i < sizeof rom_p; i++) { rom_p[i] = (uint8_t)rnd(256); rom_bios[i] = (uint8_t)rnd(256); rom_m[i] = (uint8_t)rnd(256); }
    for (unsigned i = 0; i < sizeof rom_s; i++) { rom_s[i] = (uint8_t)rnd(256); rom_sfix[i] = (uint8_t)rnd(256); }
    for (unsigned i = 0; i < sizeof rom_lo; i++) rom_lo[i] = (uint8_t)rnd(256);
    for (unsigned i = 0; i < sizeof rom_c; i++) rom_c[i] = (uint8_t)rnd(256);
    NgRoms roms = {0};
    roms.p = (NgRom){rom_p, sizeof rom_p}; roms.bios = (NgRom){rom_bios, sizeof rom_bios};
    roms.m = (NgRom){rom_m, sizeof rom_m}; roms.s = (NgRom){rom_s, sizeof rom_s};
    roms.sfix = (NgRom){rom_sfix, sizeof rom_sfix}; roms.lo = (NgRom){rom_lo, sizeof rom_lo};
    roms.c = (NgRom){rom_c, sizeof rom_c};
    NgMachine *m = ng_create(&roms);
    CHECK(m != NULL);
    CHECK(neogeo_capture_init(&capture, m));
    M0Vk *vk = m0_vk_open(NULL);
    if (!vk) { fprintf(stderr, "no Vulkan device: skipped\n"); ng_destroy(m); m0_vc_close(&capture); return 77; }
    CHECK(m0_vk_compositor(vk, neogeo_lspc_spirv, sizeof neogeo_lspc_spirv, W, H,
                           capture.memory_size, NG_CAPTURE_REG_WORDS));
    NgState *s = ng_state(m);
    unsigned n = 0;
    for (unsigned round = 0; round < 12; round++) {
        s->sys = (uint8_t)rnd(256);
        s->vmode = (uint16_t)rnd(65536);
        s->anim = (uint8_t)rnd(256);
        for (unsigned i = 0; i < 0x8800; i++) s->vram[i] = (uint16_t)rnd(65536);
        for (unsigned b = 0; b < 2; b++)
            for (unsigned i = 0; i < 0x1000; i++) s->palette[b][i] = (uint16_t)rnd(65536);
        mark_all();
        frame(vk, m, n++, round > 0);
    }
    printf("%s: %u Neo Geo frames identical\n", m0_vk_device_name(vk), n);
    m0_vk_close(vk); m0_vc_close(&capture); ng_destroy(m);
    return 0;
}
