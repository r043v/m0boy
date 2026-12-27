#include "m0_vk.h"
#include "gba_capture.h"
#include "gba_ppu_spirv.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "failed at line %d\n", __LINE__); exit(1); } } while (0)
#define W GBA_CAPTURE_WIDTH
#define H GBA_CAPTURE_HEIGHT

static unsigned seed = 1;
static unsigned rnd(unsigned n)
{
    seed = seed * 1664525u + 1013904223u;
    return (unsigned)(((uint64_t)(seed >> 8) * n) >> 24);
}

static uint32_t expected[W * H], got[W * H];
static M0VCapture capture;
static GbaBus machine;

static void mark_all(void)
{
    memset(gba_vram_dirty, 1, sizeof gba_vram_dirty);
    memset(gba_palette_dirty, 1, sizeof gba_palette_dirty);
    memset(gba_oam_dirty, 1, sizeof gba_oam_dirty);
}

static void write_vram(uint32_t a, uint8_t v)
{
    a &= 0x17fffu;
    machine.vram[a] = v;
    gba_vram_dirty[a >> 8] = 1;
}
static void write_palette(uint32_t a, uint8_t v)
{
    a &= 1023u;
    machine.palette[a] = v;
    gba_palette_dirty[a >> 8] = 1;
}
static void write_oam(uint32_t a, uint8_t v)
{
    a &= 1023u;
    machine.oam[a] = v;
    gba_oam_dirty[a >> 8] = 1;
}

static uint32_t argb555(uint16_t c)
{
    return 0xff000000u | ((uint32_t)(c & 31u) << 19) |
           ((uint32_t)(c & 0x3e0u) << 6) | ((uint32_t)((c >> 10) & 31u) << 3);
}

static void random_memory(void)
{
    for (unsigned i = 0; i < sizeof machine.vram; i++) machine.vram[i] = (uint8_t)rnd(256);
    for (unsigned i = 0; i < sizeof machine.palette; i += 2) {
        const uint16_t c = (uint16_t)rnd(0x8000);
        machine.palette[i] = (uint8_t)c;
        machine.palette[i + 1] = (uint8_t)(c >> 8);
    }
    for (unsigned i = 0; i < sizeof machine.oam; i++) machine.oam[i] = (uint8_t)rnd(256);
}

static void reload_affine(void)
{
    for (unsigned bg = 0; bg < 2; bg++)
        for (unsigned axis = 0; axis < 2; axis++) {
            const unsigned a = 0x28 + 16 * bg + 4 * axis;
            const uint32_t v = machine.io[a / 2] |
                               ((uint32_t)(machine.io[(a + 2) / 2] & 0xfff) << 16);
            machine.affine[bg][axis] = (int32_t)(v ^ 0x8000000u) - 0x8000000;
        }
}

static void mutate_registers(void)
{
    static const unsigned offsets[] = {
        0x08, 0x0a, 0x0c, 0x0e, 0x10, 0x12, 0x14, 0x16,
        0x18, 0x1a, 0x1c, 0x1e, 0x20, 0x22, 0x24, 0x26,
        0x30, 0x32, 0x34, 0x36, 0x40, 0x42, 0x44, 0x46,
        0x48, 0x4a, 0x4c, 0x50, 0x52, 0x54
    };
    const unsigned n = rnd(sizeof offsets / sizeof offsets[0]);
    for (unsigned i = 0; i < n; i++) {
        const unsigned a = offsets[rnd(sizeof offsets / sizeof offsets[0])];
        machine.io[a / 2] = (uint16_t)rnd(65536);
    }
    if (!rnd(9)) machine.dispcnt = (uint16_t)((rnd(0x1000) & 0xfff0u) | (machine.dispcnt & 7u)) & 0xfff7;
    if (!rnd(13)) machine.green_swap = (uint16_t)(rnd(2));
    if (!rnd(17)) {
        const unsigned bg = rnd(2), axis = rnd(2);
        machine.affine[bg][axis] = (int32_t)rnd(0x100000) - 0x80000;
    }
}

static void frame(M0Vk *vk, unsigned n, unsigned mode, int full_memory, int mid)
{
    memset(&machine.io, 0, sizeof machine.io);
    for (unsigned i = 0; i < 0x110; i++) machine.io[i] = (uint16_t)rnd(65536);
    machine.dispcnt = (uint16_t)(((rnd(0x1000) & 0xfff0u) | mode) & 0xfff7);
    machine.green_swap = (uint16_t)(rnd(2));
    if (full_memory) {
        random_memory();
        mark_all();
    } else {
        for (unsigned i = 0; i < 96; i++) write_vram(rnd(0x18000), (uint8_t)rnd(256));
        for (unsigned i = 0; i < 8; i++) write_palette(rnd(1024), (uint8_t)rnd(256));
        for (unsigned i = 0; i < 8; i++) write_oam(rnd(1024), (uint8_t)rnd(256));
    }
    reload_affine();
    machine.mosaic_line[0] = machine.mosaic_line[1] = 0;
    machine.mosaic_count[0] = machine.mosaic_count[1] = 0;
    for (unsigned y = 0; y < H; y++) {
        machine.vcount = (uint16_t)y;
        gba_line_start(&machine);
        if (mid) {
            if (!rnd(5)) {
                mutate_registers();
                if (!rnd(3)) {
                    for (unsigned i = 0; i < 3; i++) write_vram(rnd(0x18000), (uint8_t)rnd(256));
                }
            }
            if (!rnd(7)) write_palette(rnd(1024), (uint8_t)rnd(256));
            if (!rnd(11)) write_oam(rnd(1024), (uint8_t)rnd(256));
        }
        gba_capture_line(&capture, &machine, y);
        gba_visible_hblank(&machine);
        for (unsigned x = 0; x < W; x++)
            expected[y * W + x] = argb555(machine.pixels[y][x]);
    }
    CHECK(m0_vk_composite(vk, &capture));
    CHECK(m0_vk_read(vk, got));
    for (unsigned i = 0; i < W * H; i++) if (got[i] != expected[i]) {
        const unsigned y = i / W, x = i % W;
        fprintf(stderr, "frame %u mode %u: pixel %u,%u is %08x, software %08x (bgr555 %04x)\n",
                n, mode, x, y, got[i], expected[i], machine.pixels[y][x]);
        fprintf(stderr, "dispcnt=%04x bgcnt=%04x %04x %04x %04x green=%04x\n",
                machine.dispcnt, machine.io[4], machine.io[5], machine.io[6], machine.io[7],
                machine.green_swap);
        fprintf(stderr, "mosaic=%04x winin=%04x winout=%04x bld=%04x %04x %04x\n",
                machine.io[0x4c / 2], machine.io[0x48 / 2], machine.io[0x4a / 2],
                machine.io[0x50 / 2], machine.io[0x52 / 2], machine.io[0x54 / 2]);
        exit(1);
    }
}

int main(int argc, char **argv)
{
    if (argc > 1) seed = (unsigned)strtoul(argv[1], NULL, 10);
    const unsigned rounds = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 10) : 24;
    M0Vk *vk = m0_vk_open(NULL);
    if (!vk) { fprintf(stderr, "no Vulkan device: skipped\n"); return 77; }
    m0_vk_compositor_bgr555(vk);
    CHECK(m0_vk_compositor(vk, gba_ppu_spirv, sizeof gba_ppu_spirv, W, H,
                           GBA_CAPTURE_MEMORY, GBA_CAPTURE_REG_WORDS));
    CHECK(gba_capture_init(&capture));
    memset(&machine, 0, sizeof machine);
    unsigned n = 0;
    for (unsigned round = 0; round < rounds; round++) {
        const unsigned mode = round % 6u;
        frame(vk, n++, mode, round < 6 || round % 4 == 0, round != 0);
    }
    printf("%s: %u GBA frames identical\n", m0_vk_device_name(vk), n);
    m0_vk_close(vk);
    m0_vc_close(&capture);
    return 0;
}
