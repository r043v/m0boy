#include "m0_vk.h"
#include "pce_capture.h"
#include "pce_vdc_spirv.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "failed at line %d\n", __LINE__); exit(1); } } while (0)
#define W 256u
#define H 64u
static unsigned seed = 1;
static unsigned rnd(unsigned n) { seed = seed * 1664525u + 1013904223u; return (unsigned)(((uint64_t)(seed >> 8) * n) >> 24); }
static uint32_t expected[W * H], got[W * H];
static M0VCapture capture;
static uint32_t argb565(uint16_t c) { return 0xff000000u | ((uint32_t)(c & 0xf800u) << 8) | ((uint32_t)(c & 0x07e0u) << 5) | ((uint32_t)(c & 0x001fu) << 3); }
static void vdc_reg(vdc_t *v, unsigned reg, unsigned value) {
    vdc_write(v, 0, (uint8_t)reg); vdc_write(v, 2, (uint8_t)value); vdc_write(v, 3, (uint8_t)(value >> 8));
}
static void vram_write(vdc_t *v, unsigned addr, uint16_t value) {
    vdc_reg(v, 0x00, addr); vdc_write(v, 0, 0x02);
    vdc_write(v, 2, (uint8_t)value); vdc_write(v, 3, (uint8_t)(value >> 8));
}
static void vce_write_entry(unsigned index, uint16_t value) {
    pce_bus_write(0x0402, (uint8_t)index); pce_bus_write(0x0403, (uint8_t)(index >> 8));
    pce_bus_write(0x0404, (uint8_t)value); pce_bus_write(0x0405, (uint8_t)(value >> 8));
}
static void frame(M0Vk *vk, unsigned n, int mid)
{
    vdc_t *v = &machine.vdc;
    v->vphase = 2; v->vcounter = 1000; v->burst_mode = 0; v->rcr_count = 0;
    v->row_width = W; v->bg_y = (int)v->byr - 1;
    for (unsigned y = 0; y < H; y++) {
        if (mid) {
            if (!rnd(11)) vdc_reg(v, 0x05, (uint8_t)rnd(256) | 0xC0u);
            if (!rnd(13)) vdc_reg(v, 0x07, rnd(1024));
            if (!rnd(17)) vdc_reg(v, 0x08, rnd(512));
            if (!rnd(19)) vdc_reg(v, 0x09, (uint8_t)((rnd(3) << 4) | (rnd(2) << 6)));
            if (!rnd(23)) for (unsigned i = 0; i < 8; i++) vram_write(v, rnd(32768), (uint16_t)rnd(65536));
            if (!rnd(29)) {
                const unsigned i = rnd(64);
                v->sat[i * 4] = (uint16_t)rnd(0x140); v->sat[i * 4 + 1] = (uint16_t)rnd(0x140);
                v->sat[i * 4 + 2] = (uint16_t)rnd(0x400); v->sat[i * 4 + 3] = (uint16_t)(rnd(0x10000) | 0x0080);
                memset(pce_sat_dirty, 1, sizeof pce_sat_dirty);
            }
            if (!rnd(31)) vce_write_entry(rnd(512), (uint16_t)rnd(512));
        }
        vdc_line(v, y + 1);
        for (unsigned x = 0; x < W; x++) expected[y * W + x] = argb565(machine.vce_final[v->linebuf[x] & 0x1FF]);
        pce_capture_line(&capture, &machine, y);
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
    M0Vk *vk = m0_vk_open(NULL);
    if (!vk) { fprintf(stderr, "no Vulkan device: skipped\n"); return 77; }
    CHECK(m0_vk_compositor(vk, pce_vdc_spirv, sizeof pce_vdc_spirv, W, H, PCE_CAPTURE_MEMORY, PCE_CAPTURE_REG_WORDS));
    CHECK(pce_capture_init(&capture, H));
    static uint8_t rom[32768];
    pce_init(rom, sizeof rom);
    memset(pce_vram_dirty, 1, sizeof pce_vram_dirty);
    memset(pce_sat_dirty, 1, sizeof pce_sat_dirty);
    memset(pce_pal_dirty, 1, sizeof pce_pal_dirty);
    unsigned n = 0;
    for (unsigned round = 0; round < 16; round++) {
        vdc_t *v = &machine.vdc;
        for (unsigned i = 0; i < 512; i++) vce_write_entry(i, (uint16_t)rnd(512));
        for (unsigned i = 0; i < 600; i++) vram_write(v, rnd(32768), (uint16_t)rnd(65536));
        for (unsigned i = 0; i < 256; i++) v->sat[i] = (uint16_t)rnd(65536);
        memset(pce_sat_dirty, 1, sizeof pce_sat_dirty);
        vdc_reg(v, 0x09, (uint16_t)((rnd(3) << 4) | (rnd(2) << 6)));
        vdc_reg(v, 0x0A, (uint16_t)rnd(0x20));
        vdc_reg(v, 0x0B, 31); vdc_reg(v, 0x0C, (uint16_t)rnd(0x40));
        vdc_reg(v, 0x0D, H - 1); vdc_reg(v, 0x0E, 0);
        vdc_reg(v, 0x05, (uint8_t)(0xC0 | rnd(8)));
        vdc_reg(v, 0x07, rnd(1024)); vdc_reg(v, 0x08, rnd(512));
        frame(vk, n++, round > 0);
    }
    printf("%s: %u PCE frames identical\n", m0_vk_device_name(vk), n);
    m0_vk_close(vk); m0_vc_close(&capture);
    return 0;
}
