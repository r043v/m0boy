#include "m0_vk.h"
#include "ngp_capture.h"
#include "ngp_k2ge_spirv.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "failed at line %d\n", __LINE__); exit(1); } } while (0)
static unsigned seed = 1;
static unsigned rnd(unsigned n) { seed = seed * 1664525u + 1013904223u; return (unsigned)(((uint64_t)(seed >> 8) * n) >> 24); }
static uint32_t expected[NGP_SCREEN_W * NGP_SCREEN_H], got[NGP_SCREEN_W * NGP_SCREEN_H];
static M0VCapture capture;
static uint32_t view[14];
static uint32_t argb565(uint16_t c) { return 0xff000000u | (((uint32_t)((c >> 11) & 31u) * 255u / 31u) << 16) | (((uint32_t)((c >> 5) & 63u) * 255u / 63u) << 8) | ((uint32_t)(c & 31u) * 255u / 31u); }
static void mark_all(void) {
    memset(ngp_vram_dirty, 1, sizeof ngp_vram_dirty);
    memset(ngp_scroll_dirty, 1, sizeof ngp_scroll_dirty);
    memset(ngp_pal_dirty, 1, sizeof ngp_pal_dirty);
    memset(ngp_sprite_dirty, 1, sizeof ngp_sprite_dirty);
}
static void snap_view(void) {
    const ngp_gfx_t *g = &machine.gfx;
    view[0] = g->wba_h; view[1] = g->wba_v; view[2] = g->wsi_h; view[3] = g->wsi_v;
    view[4] = g->s1so_h; view[5] = g->s1so_v; view[6] = g->s2so_h; view[7] = g->s2so_v;
    view[8] = g->po_h; view[9] = g->po_v; view[10] = (g->p_f & 0x80) ? 1u : 0u;
    view[11] = g->bg_col; view[12] = g->control_2d & 7u; view[13] = (g->control_2d & 0x80) ? 1u : 0u;
}
static void frame(M0Vk *vk, unsigned n, int mid)
{
    ngp_gfx_t *g = &machine.gfx;
    g->raster_line = 0;
    for (unsigned y = 0; y < NGP_SCREEN_H; y++) {
        if (mid) {
            if (!rnd(13)) ngp_gfx_write(0x8002 + rnd(4), (uint8_t)rnd(256));
            if (!rnd(17)) ngp_gfx_write(0x8030 + rnd(6), (uint8_t)rnd(256));
            if (!rnd(19)) ngp_gfx_write(0x8012, (uint8_t)(rnd(256)));
            if (!rnd(23)) ngp_gfx_write(0x8118, (uint8_t)rnd(256));
            if (!rnd(11)) for (unsigned i = 0; i < 8; i++) ngp_gfx_write(0x9000 + rnd(0x1000), (uint8_t)rnd(256));
            if (!rnd(7)) for (unsigned i = 0; i < 8; i++) ngp_gfx_write(0xA000 + rnd(0x2000), (uint8_t)rnd(256));
            if (!rnd(5)) for (unsigned i = 0; i < 4; i++) ngp_gfx_write(0x8200 + rnd(0x200), (uint8_t)rnd(256));
            if (!rnd(9)) ngp_gfx_write(0x8800 + rnd(0x100), (uint8_t)rnd(256));
            if (!rnd(29)) ngp_gfx_write(0x8C00 + rnd(0x40), (uint8_t)rnd(256));
        }
        if (y < NGP_SCREEN_H - 1) snap_view();
        ngp_capture_line(&capture, &machine, y, view);
        ngp_gfx_line();
        for (unsigned x = 0; x < NGP_SCREEN_W; x++)
            expected[y * NGP_SCREEN_W + x] = argb565(ngp_frame()[y * NGP_SCREEN_W + x]);
    }
    CHECK(m0_vk_composite(vk, &capture));
    CHECK(m0_vk_read(vk, got));
    for (unsigned i = 0; i < NGP_SCREEN_W * NGP_SCREEN_H; i++) if (got[i] != expected[i]) {
        fprintf(stderr, "frame %u: pixel %u,%u is %08x, software %08x\n", n, i % NGP_SCREEN_W, i / NGP_SCREEN_W, got[i], expected[i]);
        exit(1);
    }
}
int main(int argc, char **argv)
{
    const unsigned rounds = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 10) : 200; /* more: longer random run */
    M0Vk *vk = m0_vk_open(NULL);
    if (!vk) { fprintf(stderr, "no Vulkan device: skipped\n"); return 77; }
    CHECK(m0_vk_compositor(vk, ngp_k2ge_spirv, sizeof ngp_k2ge_spirv, NGP_SCREEN_W, NGP_SCREEN_H,
                           NGP_CAPTURE_MEMORY, NGP_CAPTURE_REG_WORDS));
    CHECK(ngp_capture_init(&capture));
    static uint8_t rom[0x100], bios[NGP_BIOS_BYTES];
    rom[0x23] = 0x10;
    machine.bios = bios;
    ngp_load_rom(rom, sizeof rom);
    ngp_reset();
    unsigned n = 0;
    for (unsigned round = 0; round < rounds; round++) {
        ngp_gfx_t *g = &machine.gfx;
        g->k2ge_mode = (round & 2) ? 0 : 0x80;
        for (unsigned i = 0; i < sizeof g->character_ram; i++) g->character_ram[i] = (uint8_t)rnd(256);
        for (unsigned i = 0; i < sizeof g->scroll_vram; i++) g->scroll_vram[i] = (uint8_t)rnd(256);
        for (unsigned i = 0; i < sizeof g->palette_ram; i++) g->palette_ram[i] = (uint8_t)rnd(256);
        for (unsigned i = 0; i < sizeof g->sprite_vram; i++) g->sprite_vram[i] = (uint8_t)rnd(256);
        for (unsigned i = 0; i < sizeof g->sprite_pal; i++) g->sprite_pal[i] = (uint8_t)rnd(16);
        for (unsigned i = 0; i < 6; i++) { g->spplt[i] = rnd(8); g->scrp1plt[i] = rnd(8); g->scrp2plt[i] = rnd(8); }
        mark_all();
        ngp_gfx_write(0x8002, (uint8_t)(rnd(2) ? rnd(64) : 0));
        ngp_gfx_write(0x8003, (uint8_t)(rnd(2) ? rnd(32) : 0));
        ngp_gfx_write(0x8004, (uint8_t)(rnd(2) ? rnd(200) : 255));
        ngp_gfx_write(0x8005, (uint8_t)(rnd(2) ? rnd(180) : 255));
        ngp_gfx_write(0x8012, (uint8_t)(rnd(256)));
        ngp_gfx_write(0x8020, (uint8_t)rnd(256)); ngp_gfx_write(0x8021, (uint8_t)rnd(256));
        ngp_gfx_write(0x8030, (uint8_t)rnd(256));
        ngp_gfx_write(0x8032, (uint8_t)rnd(256)); ngp_gfx_write(0x8033, (uint8_t)rnd(256));
        ngp_gfx_write(0x8034, (uint8_t)rnd(256)); ngp_gfx_write(0x8035, (uint8_t)rnd(256));
        ngp_gfx_write(0x8118, (uint8_t)((rnd(2) ? 0x80 : 0) | rnd(8)));
        frame(vk, n++, round > 0);
    }
    printf("%s: %u NGP frames identical\n", m0_vk_device_name(vk), n);
    m0_vk_close(vk); m0_vc_close(&capture);
    return 0;
}
