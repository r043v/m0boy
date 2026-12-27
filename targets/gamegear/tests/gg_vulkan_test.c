/* Game Gear / Master System VDP compositor against the software renderer:
 * random VRAM, CRAM, registers and sprites in mode 4 and the TMS9918 modes,
 * changes in the middle of a frame, several frames in a row.  Pixels read
 * back from Vulkan must equal gg_render_line pixel for pixel.
 * Built twice: Game Gear (160x144 window) and Master System (256x192), with
 * GG_SMS and GG_OUT_WIDTH from each generated project's config.
 * Returns 77 (skipped) without a Vulkan device. */
#include "m0_vk.h"
#include "gg_capture.h"
#include "sega_vdp_spirv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef GG_SMS
#define GG_SMS 0
#endif
#if !GG_SMS && !defined(GG_OUT_WIDTH)
#define GG_OUT_WIDTH 160
#endif

#define CHECK(condition) do { if (!(condition)) { fprintf(stderr, "failed at line %d\n", __LINE__); exit(1); } } while (0)

static unsigned seed = 1;
static unsigned rnd(unsigned n)
{
    seed = seed * 1664525u + 1013904223u;
    return (unsigned)(((uint64_t)(seed >> 8) * n) >> 24);
}

static const unsigned OUT_W = GG_OUT_WIDTH;
static const unsigned OUT_H = GG_SMS ? GG_ACTIVE : GG_HEIGHT;
static uint32_t expected[GG_OUT_WIDTH * (GG_SMS ? GG_ACTIVE : GG_HEIGHT)];
static uint32_t got[GG_OUT_WIDTH * (GG_SMS ? GG_ACTIVE : GG_HEIGHT)];
static uint8_t rom[0x4000];
static M0VCapture capture;
static uint16_t row[GG_ROW_STRIDE] __attribute__((aligned(4)));

static uint32_t argb565(uint16_t c)
{
    return 0xff000000u | ((c & 0xf800u) << 8) | ((c & 0x07e0u) << 5) | ((c & 0x001fu) << 3);
}

static void reg(unsigned r, uint8_t v)
{
    gg_vdp_control_write(v);
    gg_vdp_control_write((uint8_t)(0x80u | r));
}
static void vram_write(uint16_t a, uint8_t v)
{
    gg_vdp_control_write((uint8_t)(a & 0xff));
    gg_vdp_control_write((uint8_t)(0x40u | (a >> 8)));
    gg_vdp_data_write(v);
}
static void cram_write(unsigned a, uint8_t v)
{
    gg_vdp_control_write((uint8_t)(a & 0xff));
    gg_vdp_control_write((uint8_t)(0xc0u | ((a >> 8) & 0x3f)));
    gg_vdp_data_write(v);
}

static void line(unsigned y)
{
    memset(row, 0, sizeof row);
    gg_render_line(y, row + GG_ROW_PAD);
    const unsigned line = y - (machine.height - OUT_H) / 2u;
    for (unsigned x = 0; x < OUT_W; x++)
        expected[line * OUT_W + x] = argb565(row[GG_ROW_PAD + x]);
    gg_capture_line(&capture, &machine, y);
}

static void frame(M0Vk *vk, unsigned n, int mid_frame)
{
    machine.render_at = 0x40000000u;
    machine.cyc = 0;
    const unsigned first_y = (machine.height - OUT_H) / 2u;
    const unsigned last_y = first_y + OUT_H;
    for (unsigned y = first_y; y < last_y; y++) {
        if (mid_frame && !rnd(11)) {
            unsigned count = 1 + rnd(16);
            for (unsigned i = 0; i < count; i++) vram_write((uint16_t)rnd(0x4000), (uint8_t)rnd(256));
        }
        if (mid_frame && !rnd(17)) reg(8, (uint8_t)rnd(256));
        if (mid_frame && !rnd(23)) {
            reg(9, (uint8_t)(rnd(224)));
        }
        if (mid_frame && !rnd(31)) {
            cram_write(rnd(64), (uint8_t)rnd(256));
        }
        line(y);
    }
    CHECK(m0_vk_composite(vk, &capture));
    CHECK(m0_vk_read(vk, got));
    for (unsigned i = 0; i < OUT_W * OUT_H; i++)
        if (got[i] != expected[i]) {
            fprintf(stderr, "frame %u: pixel %u,%u is %08x, the software renderer says %08x\n", n,
                    i % OUT_W, i / OUT_W, got[i], expected[i]);
            exit(1);
        }
}

int main(int argc, char **argv)
{
    const unsigned rounds = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 10) : 24; /* more: longer random run */
    M0Vk *vk = m0_vk_open(NULL);
    if (!vk) {
        fprintf(stderr, "no Vulkan device: skipped\n");
        return 77;
    }
    CHECK(m0_vk_compositor(vk, sega_vdp_spirv, sizeof sega_vdp_spirv, OUT_W, OUT_H, GG_CAPTURE_MEMORY,
                           GG_CAPTURE_REG_WORDS));
    CHECK(gg_capture_init(&capture, GG_SMS));
    gg_init_system(rom, sizeof rom, NULL, GG_SMS);
    machine.row = NULL;
    machine.draw_line = NULL;
    machine.frame = NULL;
    machine.render_at = 0x40000000u;
    machine.cyc = 0;

    /* initial VRAM/CRAM random through the VDP ports (marks asserted) */
    for (uint32_t a = 0; a < 0x4000; a++) vram_write((uint16_t)a, (uint8_t)(rnd(3) ? rnd(256) : 0));
    for (unsigned i = 0; i < 64; i++) cram_write(i, (uint8_t)rnd(256));

    static const uint8_t mode4_regs[11] = { 0x36, 0x40, 0x0e, 0xff, 0xff, 0xfb, 0xfb, 0x00, 0x00, 0x00, 0x30 };
    static const uint8_t tms_regs[11][2] = {
        {0x00, 0x40}, {0x02, 0x40}, {0x00, 0x50}, {0x00, 0x48}, {0x02, 0x60}, {0x00, 0x00}
    };
    unsigned n = 0;
    for (unsigned round = 0; round < rounds; round++) {
        for (unsigned m = 0; m < 11; m++) {
            machine.render_at = 0x40000000u;
            machine.cyc = 0;
            machine.height = 192; /* a new frame: the mode below sets it */
            if (m < 6) {
                /* mode 4 with random scrolling, palette, sprite size/zoom */
                for (unsigned r = 0; r < 11; r++) reg(r, mode4_regs[r]);
                reg(0, (uint8_t)((mode4_regs[0] & 0x3e) | (rnd(2) ? 0x00 : 0x20) | (rnd(2) ? 0x40 : 0) | (rnd(2) ? 0x80 : 0)));
                reg(1, (uint8_t)(0x40 | rnd(4) | (rnd(3) == 0 ? 0x10 : rnd(3) == 0 ? 0x08 : 0))); /* 192, 224, 240 */
                reg(2, (uint8_t)(rnd(2) ? 0x0e : rnd(16)));
                reg(5, 0xfb);
                reg(6, 0xfb);
                reg(7, (uint8_t)rnd(32));
                reg(8, (uint8_t)rnd(256));
                reg(9, (uint8_t)rnd(224));
                machine.vscroll = (uint8_t)(rnd(256));
                if (machine.height == 192) machine.vscroll = (uint8_t)(rnd(224));
                reg(10, (uint8_t)rnd(256));
            } else {
                const unsigned tm = (m - 6) % 6;
                reg(0, tms_regs[tm][0]);
                reg(1, (uint8_t)(tms_regs[tm][1] | (rnd(2) ? 0x20 : 0) | rnd(4))); /* sprite size, magnification */
                reg(2, 0x0e);
                reg(3, tms_regs[tm][0] == 2 ? 0xff : 0x80);
                reg(4, tms_regs[tm][0] == 2 ? 0x03 : 0x00);
                reg(5, 0x76);
                reg(6, 0x00);
                reg(7, (uint8_t)rnd(16));
            }
            for (unsigned i = 0; i < 64; i++) cram_write(i, (uint8_t)rnd(256));
            for (unsigned i = 0; i < 64; i++) vram_write((uint16_t)(0x3f00 + i), (uint8_t)(i < 16 ? rnd(192) : rnd(256)));
            for (unsigned i = 0; i < 200; i++) vram_write((uint16_t)rnd(0x4000), (uint8_t)rnd(256));
            frame(vk, n++, round & 1);
        }
    }
    printf("%s: %u %s frames identical\n", m0_vk_device_name(vk), n, GG_SMS ? "Master System" : "Game Gear");
    m0_vk_close(vk);
    m0_vc_close(&capture);
    return 0;
}
