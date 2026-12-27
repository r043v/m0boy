/* MSX TMS9918A compositor against the software reference: random
 * VRAM, registers and sprites in Graphics I/II, text and multicolour modes,
 * changes in the middle of a frame, several frames in a row.  Pixels read
 * back from Vulkan must equal `ref_line` and the palette at the pixel level.
 * Returns 77 (skipped) without a Vulkan device. */
#include "m0_vk.h"
#include "sg_capture.h"
#include "sg_tms_spirv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { fprintf(stderr, "failed at line %d\n", __LINE__); exit(1); } } while (0)

static unsigned seed = 1;
static unsigned rnd(unsigned n)
{
    seed = seed * 1664525u + 1013904223u;
    return (unsigned)(((uint64_t)(seed >> 8) * n) >> 24);
}
static uint8_t rom(void *context, uint32_t offset) { (void)context; return (uint8_t)offset; }

static uint32_t expected[SG_WIDTH * SG_HEIGHT], got[SG_WIDTH * SG_HEIGHT];
static M0VCapture capture;

static uint32_t argb565(uint16_t c)
{
    return 0xff000000u | ((c & 0xf800u) << 8) | ((c & 0x07e0u) << 5) | ((c & 0x001fu) << 3);
}

/* Port writes stay in front of the line renderer so the test controls which
 * line sees which write; SG_VIDEO_MARK is exercised by the data port.  The
 * MSX VDP lives at ports 98/99 rather than the SG-1000's BE/BF. */
static void port_reg(unsigned r, uint8_t v)
{
    msx_vdp_out(0x99, v);
    msx_vdp_out(0x99, (uint8_t)(0x80u | r));
}
static void port_addr(uint16_t a, int write)
{
    msx_vdp_out(0x99, (uint8_t)(a & 0xff));
    msx_vdp_out(0x99, (uint8_t)(((a >> 8) & 63) | (write ? 64 : 0)));
}
static void port_vram(uint16_t a, uint8_t v)
{
    port_addr(a, 1);
    msx_vdp_data(v);
}

static void ports(void)
{
    for (unsigned r = 0; r < 8; r++) port_reg(r, (uint8_t)rnd(256));
    port_reg(1, (uint8_t)(0x40 | (rnd(2) ? 0x20 : 0) | rnd(0x18) | rnd(4)));
    if (rnd(2)) port_reg(5, (uint8_t)(rnd(0x80)));
    /* keep the sprite attribute table inside VRAM in most cases */
    if (rnd(2)) port_reg(5, 0x36);
}

static void line(unsigned y)
{
    uint8_t ref[SG_WIDTH];
    sg1000_render_line(y, ref);
    for (unsigned x = 0; x < SG_WIDTH; x++)
        expected[y * SG_WIDTH + x] = argb565(machine.palette[ref[x] & 15]);
    sg_capture_line(&capture, &machine, y);
}

static void frame(M0Vk *vk, unsigned n, int mid_frame)
{
    machine.render_at = 0x40000000u;
    machine.cyc = 0;
    for (unsigned y = 0; y < SG_HEIGHT; y++) {
        if (mid_frame && !rnd(9)) {
            unsigned count = 1 + rnd(24);
            for (unsigned i = 0; i < count; i++) port_vram((uint16_t)rnd(0x4000), (uint8_t)(rnd(3) ? rnd(256) : 0));
        }
        if (mid_frame && !rnd(13)) port_reg(rnd(8), (uint8_t)rnd(256));
        if (mid_frame && !rnd(29)) {
            /* move one sprite Y or the terminator */
            port_addr((uint16_t)(0x3b00 + rnd(132)), 1);
            sg1000_out(0xbe, (uint8_t)rnd(256));
        }
        line(y);
    }
    CHECK(m0_vk_composite(vk, &capture));
    CHECK(m0_vk_read(vk, got));
    for (unsigned i = 0; i < SG_WIDTH * SG_HEIGHT; i++)
        if (got[i] != expected[i]) {
            fprintf(stderr, "frame %u: pixel %u,%u is %08x, the software renderer says %08x\n", n,
                    i % SG_WIDTH, i / SG_WIDTH, got[i], expected[i]);
            exit(1);
        }
}

int main(int argc, char **argv)
{
    const unsigned rounds = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 10) : 48; /* more: longer random run */
    M0Vk *vk = m0_vk_open(NULL);
    if (!vk) {
        fprintf(stderr, "no Vulkan device: skipped\n");
        return 77;
    }
    CHECK(m0_vk_compositor(vk, sg_tms_spirv, sizeof sg_tms_spirv, SG_WIDTH, SG_HEIGHT, SG_CAPTURE_MEMORY,
                           SG_CAPTURE_REG_WORDS));
    CHECK(sg_capture_init(&capture));
    /* A minimal valid MSX cartridge header (AB, INIT 4010); the VDP is driven directly. */
    static uint8_t rom_data[16384];
    rom_data[0] = 'A'; rom_data[1] = 'B';
    rom_data[2] = 0x10; rom_data[3] = 0x40;
    rom_data[0x10] = 0xf3; rom_data[0x11] = 0x18; rom_data[0x12] = 0xfe;
    sg1000_init(rom_data, sizeof rom_data, NULL);
    machine.row = NULL;
    machine.ref_row = NULL;
    machine.draw_line = NULL;
    machine.frame = NULL;
    for (uint32_t a = 0; a < 16384; a++) port_vram((uint16_t)a, (uint8_t)(rnd(3) ? rnd(256) : 0));

    /* Graphics I, Graphics II, text, multicolour, display off */
    static const uint8_t modes[][2] = {
        {0x00, 0x40}, {0x02, 0x40}, {0x00, 0x50}, {0x00, 0x48}, {0x00, 0x00}, {0x02, 0x60}
    };
    unsigned n = 0;
    for (unsigned round = 0; round < rounds; round++) {
        for (unsigned m = 0; m < sizeof modes / sizeof *modes; m++, n++) {
            machine.render_at = 0x40000000u;
            machine.cyc = 0;
            port_reg(0, modes[m][0]);
            port_reg(1, (uint8_t)(modes[m][1] | (rnd(2) ? 0x20 : 0) | rnd(4))); /* sprite size, magnification */
            port_reg(2, 0x06);
            port_reg(3, modes[m][0] == 2 ? 0xff : 0x80);
            port_reg(4, modes[m][0] == 2 ? 0x03 : 0x00);
            port_reg(5, 0x36);
            port_reg(6, 0x00);
            port_reg(7, (uint8_t)(rnd(16)));
            for (unsigned i = 0; i < 32; i++) {
                port_vram((uint16_t)(0x3b00 + i * 4), (uint8_t)(rnd(176)));
                port_vram((uint16_t)(0x3b00 + i * 4 + 1), (uint8_t)rnd(256));
                port_vram((uint16_t)(0x3b00 + i * 4 + 2), (uint8_t)rnd(256));
                port_vram((uint16_t)(0x3b00 + i * 4 + 3), (uint8_t)rnd(256));
            }
            port_vram(0x3b00 + 31 * 4, 208);
            for (unsigned i = 0; i < 200; i++) port_vram((uint16_t)rnd(0x4000), (uint8_t)rnd(256));
            frame(vk, n, round & 1);
        }
    }
    printf("%s: %u MSX/TMS9918A frames identical\n", m0_vk_device_name(vk), n);
    m0_vk_close(vk);
    m0_vc_close(&capture);
    return 0;
}
