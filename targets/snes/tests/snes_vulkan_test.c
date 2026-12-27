#include "m0_vk.h"
#include "snes_capture.h"
#include "snes_ppu_spirv.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "failed at line %d\n", __LINE__); exit(1); } } while (0)
#define W 256u
#define H 224u
static unsigned seed = 1;
static unsigned rnd(unsigned n) { seed = seed * 1664525u + 1013904223u; return (unsigned)(((uint64_t)(seed >> 8) * n) >> 24); }
static uint32_t expected[W * H], got[W * H];
static M0VCapture capture;
snes_t machine;
static void mark_all(void) {
    memset(snes_vram_dirty, 1, sizeof snes_vram_dirty);
    memset(snes_cgram_dirty, 1, sizeof snes_cgram_dirty);
    memset(snes_oam_dirty, 1, sizeof snes_oam_dirty);
}
static void frame(M0Vk *vk, unsigned n, int mid)
{
    snes_ppu_frame_start();
    for (unsigned y = 0; y < H; y++) {
        if (mid) {
            if (!rnd(13)) machine.ppu_regs[rnd(0x34)] = (uint8_t)rnd(256);
            if (!rnd(17)) machine.scroll[rnd(8)] = (uint16_t)rnd(0x2000);
            if (!rnd(19)) for (unsigned i = 0; i < 8; i++) {
                const unsigned a = rnd(65536);
                machine.vram[a] = (uint8_t)rnd(256);
                snes_vram_dirty[a >> 8] = 1;
            }
            if (!rnd(23)) {
                const unsigned a = rnd(512);
                machine.cgram[a] = (uint8_t)rnd(128);
                snes_cgram_dirty[a >> 8] = 1;
            }
            if (!rnd(29)) {
                const unsigned a = rnd(544);
                machine.oam[a] = (uint8_t)rnd(256);
                if (a < 512) snes_oam_dirty[a >> 8] = 1;
            }
            if (!rnd(31)) machine.fixed_color = (uint16_t)rnd(32768);
        }
        unsigned char row[256 * 3];
        snes_render_line(y, row);
        for (unsigned x = 0; x < W; x++)
            expected[y * W + x] = 0xff000000u | (uint32_t)row[x * 3] << 16 | (uint32_t)row[x * 3 + 1] << 8 | row[x * 3 + 2];
        snes_capture_line(&capture, &machine, y);
    }
    CHECK(m0_vk_composite(vk, &capture));
    CHECK(m0_vk_read(vk, got));
    for (unsigned i = 0; i < W * H; i++) if (got[i] != expected[i]) {
        fprintf(stderr, "frame %u: pixel %u,%u is %08x, software %08x\n", n, i % W, i / W, got[i], expected[i]);
        fprintf(stderr, "r0=%02x mode=%u r5=%02x r6=%02x r30=%02x r31=%02x r33=%02x 2c=%02x 2d=%02x\n",
                machine.ppu_regs[0], machine.ppu_regs[5]&7, machine.ppu_regs[5], machine.ppu_regs[6],
                machine.ppu_regs[0x30], machine.ppu_regs[0x31], machine.ppu_regs[0x33],
                machine.ppu_regs[0x2c], machine.ppu_regs[0x2d]);
        exit(1);
    }
}
int main(void)
{
    M0Vk *vk = m0_vk_open(NULL);
    if (!vk) { fprintf(stderr, "no Vulkan device: skipped\n"); return 77; }
    CHECK(m0_vk_compositor(vk, snes_ppu_spirv, sizeof snes_ppu_spirv, W, H, SNES_CAPTURE_MEMORY, SNES_CAPTURE_REG_WORDS));
    CHECK(snes_capture_init(&capture));
    memset(&machine, 0, sizeof machine);
    machine.vram[0] = 0;
    unsigned n = 0;
    for (unsigned round = 0; round < 64; round++) {
        memset(&machine.ppu_regs, 0, sizeof machine.ppu_regs);
        machine.ppu_regs[0] = (uint8_t)((round == 3 ? 0x80 : 0) | rnd(16));
        machine.ppu_regs[1] = (uint8_t)rnd(256);
        machine.ppu_regs[2] = (uint8_t)rnd(256);
        machine.ppu_regs[3] = (uint8_t)rnd(256);
        machine.ppu_regs[4] = (uint8_t)rnd(256);
        machine.ppu_regs[5] = (uint8_t)(rnd(8) | (rnd(2) ? 0 : 8));
        machine.ppu_regs[6] = (uint8_t)((rnd(4) == 0 ? (rnd(4) << 4) : 0) | rnd(16));
        for (unsigned i = 7; i < 13; i++) machine.ppu_regs[i] = (uint8_t)rnd(256);
        machine.ppu_regs[0x0b] = (uint8_t)rnd(256); machine.ppu_regs[0x0c] = (uint8_t)rnd(256);
        machine.ppu_regs[0x0d] = (uint8_t)rnd(256); machine.ppu_regs[0x0e] = (uint8_t)rnd(256);
        machine.ppu_regs[0x1a] = (uint8_t)rnd(256);
        for (unsigned i = 0x23; i < 0x30; i++) machine.ppu_regs[i] = (uint8_t)rnd(256);
        machine.ppu_regs[0x30] = (uint8_t)rnd(256);
        machine.ppu_regs[0x31] = (uint8_t)rnd(256);
        machine.ppu_regs[0x33] = (uint8_t)rnd(256);
        for (unsigned i = 0; i < 8; i++) machine.scroll[i] = (uint16_t)rnd(0x2000);
        for (unsigned i = 0; i < 12; i++) machine.m7[i] = (uint8_t)rnd(256);
        machine.m7_hofs = (uint16_t)rnd(0x2000); machine.m7_vofs = (uint16_t)rnd(0x2000);
        machine.fixed_color = (uint16_t)rnd(32768);
        for (unsigned i = 0; i < 65536; i++) machine.vram[i] = (uint8_t)rnd(256);
        for (unsigned i = 0; i < 512; i++) machine.cgram[i] = (uint8_t)rnd(128);
        for (unsigned i = 0; i < 544; i++) machine.oam[i] = (uint8_t)rnd(256);
        machine.s9x_idle_skip = (round & 1) ? 1 : 0;
        mark_all();
        frame(vk, n++, round > 0);
    }
    printf("%s: %u SNES frames identical\n", m0_vk_device_name(vk), n);
    m0_vk_close(vk); m0_vc_close(&capture);
    return 0;
}
