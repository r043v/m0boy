/* Game Boy DMG PPU compositor against the software scanline renderer: random
 * VRAM, OAM, registers, palettes, window, sprites, mid-frame changes and
 * several frames in a row.  Pixels read back from Vulkan must equal the
 * software line buffer converted as the PC front end does.
 * Returns 77 (skipped) without a Vulkan device. */
#include "m0_vk.h"
#include "gb_capture.h"
#include "gb_ppu_spirv.h"
#include "gbl.h"
#include "gbl_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { fprintf(stderr, "failed at line %d\n", __LINE__); exit(1); } } while (0)

const uint8_t gbl_rom[0x8000];
const uint32_t gbl_rom_size = sizeof gbl_rom;
const gbl_bank_table gbl_tables[2] = {{0, 0, 0, 0}, {0, 0, 0, 0}};
const uint16_t gbl_table_count = 2;

static unsigned seed = 12345;
static unsigned rnd(unsigned n)
{
    seed = seed * 1664525u + 1013904223u;
    return (unsigned)(((uint64_t)(seed >> 8) * n) >> 24);
}

static uint32_t expected[144 * 160], got[144 * 160];
static M0VCapture capture;
static uint16_t sw_line[160] __attribute__((aligned(4)));

static uint32_t argb565(uint16_t c)
{
    return 0xff000000u | ((c & 0xf800u) << 8) | ((c & 0x07e0u) << 5) | ((c & 0x001fu) << 3);
}

int gbl_platform_line_check(uint8_t ly, uint32_t sig) { (void)ly; (void)sig; return 1; }
uint16_t *gbl_platform_line_begin(uint8_t ly) { (void)ly; return sw_line; }
void gbl_platform_line_end(uint8_t ly)
{
    if (ly < 144) for (unsigned x = 0; x < 160; x++) expected[ly * 160 + x] = argb565(sw_line[x]);
}
void gbl_platform_vblank(void) {}

static int test_capture_hook(uint8_t ly, uint8_t lcdc, uint8_t win_line, uint8_t cgb)
{
    gb_capture_line(&capture, ly, lcdc, win_line, cgb);
    return 0; /* also let the software renderer draw the oracle line */
}

static void cr_write(unsigned reg, uint8_t v) { gbl_io_wr((uint8_t)reg, v); }

static void frame(M0Vk *vk, unsigned n, int mid_frame)
{
    gbl_reset();
#if GBL_CGB
    gbl_cgb = 1;
    for (unsigned i = 0; i < 128; i++) gbl_cgb_pal[i >> 6][i & 63] = (uint8_t)rnd(256);
#endif
    for (unsigned i = 0; i < sizeof gbl_vram; i++) gbl_vram[i] = (uint8_t)rnd(256);
    for (unsigned i = 0; i < sizeof gbl_oam; i++) gbl_oam[i] = (uint8_t)(i % 4 == 1 ? rnd(176) : rnd(256));
    for (unsigned i = 0; i < 40; i++) gbl_oam[i * 4] = (uint8_t)rnd(176);
    gbl_oam_dirty = 1;
    gbl_lcd_palette[0] = (uint16_t)rnd(65536); gbl_lcd_palette[1] = (uint16_t)rnd(65536);
    gbl_lcd_palette[2] = (uint16_t)rnd(65536); gbl_lcd_palette[3] = (uint16_t)rnd(65536);
    gbl_io_wr(0x40, (uint8_t)(0x80 | rnd(0x80)));
    gbl_io_wr(0x42, (uint8_t)rnd(256));
    gbl_io_wr(0x43, (uint8_t)rnd(256));
    gbl_io_wr(0x47, (uint8_t)rnd(256));
    gbl_io_wr(0x48, (uint8_t)rnd(256));
    gbl_io_wr(0x49, (uint8_t)rnd(256));
    gbl_io_wr(0x4a, (uint8_t)(rnd(160)));
    gbl_io_wr(0x4b, (uint8_t)(rnd(180)));
    const uint32_t base = gbr.cyc;
    for (unsigned y = 0; y < 144; y++) {
        gbr.cyc = base + (y + 1) * 456u - 1u;
        gbl_sync();
        if (mid_frame && !rnd(9)) {
            unsigned count = 1 + rnd(16);
            for (unsigned i = 0; i < count; i++) {
                if (rnd(2)) gbl_wr((uint16_t)(0x8000 + rnd(0x2000)), (uint8_t)rnd(256));
                else gbl_wr((uint16_t)(0xfe00 + rnd(0xa0)), (uint8_t)rnd(256));
            }
        }
        if (mid_frame && !rnd(17)) gbl_io_wr((uint8_t)(0x42 + rnd(2)), (uint8_t)rnd(256));
        if (mid_frame && !rnd(29)) gbl_io_wr((uint8_t)(0x47 + rnd(3)), (uint8_t)rnd(256));
    }
    gbr.cyc = base + 70224u;
    gbl_sync();
    CHECK(m0_vk_composite(vk, &capture));
    CHECK(m0_vk_read(vk, got));
    for (unsigned i = 0; i < 144 * 160; i++)
        if (got[i] != expected[i]) {
            fprintf(stderr, "frame %u: pixel %u,%u is %08x, the software renderer says %08x\n", n,
                    i % 160, i / 160, got[i], expected[i]);
            exit(1);
        }
}

int main(void)
{
    M0Vk *vk = m0_vk_open(NULL);
    if (!vk) {
        fprintf(stderr, "no Vulkan device: skipped\n");
        return 77;
    }
    CHECK(m0_vk_compositor(vk, gb_ppu_spirv, sizeof gb_ppu_spirv, 160, 144, GB_CAPTURE_MEMORY, GB_CAPTURE_REG_WORDS));
    CHECK(gb_capture_init(&capture));
    gbl_video_capture_hook = test_capture_hook;
    for (unsigned n = 0; n < 40; n++) frame(vk, n, n & 1);
    printf("%s: 40 Game Boy %s frames identical\n", m0_vk_device_name(vk), GBL_CGB ? "CGB" : "DMG");
    gbl_video_capture_hook = NULL;
    m0_vk_close(vk);
    m0_vc_close(&capture);
    (void)cr_write;
    return 0;
}
