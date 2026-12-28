/* TVMR TVM 2/3/4 rendering, software against Vulkan: ST-013 4.1 table 4.2 (rotation 16/8 planes, HDTV) and
 * ST-058 6.4 (rotated read through rotation parameter A).  Exit 77 (skipped) without a Vulkan device. */
#include "saturn_vulkan.h"
#include "saturn_vdp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static Saturn machine;
static uint32_t soft[SATURN_VDP_MAX_W * SATURN_VDP_MAX_H * 8];
static uint32_t hard[SATURN_VDP_MAX_W * SATURN_VDP_MAX_H * 8];

static void w16(uint8_t *p, unsigned at, unsigned v) { p[at] = (uint8_t)(v >> 8); p[at + 1] = (uint8_t)v; }
static void reg(unsigned at, unsigned v) { w16(machine.state.vdp2_regs, at, v); }
static void color(unsigned idx, unsigned r, unsigned g, unsigned b) { w16(machine.state.cram, idx * 2, r | g << 5 | b << 10); }
static void w32(unsigned at, uint32_t v) { w16(machine.state.vdp2, at, (unsigned)(v >> 16)); w16(machine.state.vdp2, at + 2, (unsigned)v); }
static void rot_table(unsigned xst, unsigned yst, unsigned dxst, unsigned dyst, unsigned dx, unsigned dy)
{
    const unsigned a = ((((unsigned)machine.state.vdp2_regs[0xbc] << 24) |
                         ((unsigned)machine.state.vdp2_regs[0xbd] << 16) |
                         ((unsigned)machine.state.vdp2_regs[0xbe] << 8) |
                         (unsigned)machine.state.vdp2_regs[0xbf]) * 2u) & 0xfff7cu;
    w32(a + 0, xst << 6); w32(a + 4, yst << 6);
    w32(a + 12, dxst << 6); w32(a + 16, dyst << 6);
    w32(a + 20, dx << 6); w32(a + 24, dy << 6);
}

static int compare(const char *what, SaturnVulkan *video, unsigned want_w, unsigned want_h)
{
    unsigned sw = 0, sh = 0, hw = 0, hh = 0;
    saturn_render(&machine, soft, &sw, &sh);
    if (!saturn_vulkan_render(video, &machine, NULL, hard, &hw, &hh)) {
        printf("%s: Vulkan render failed\n", what);
        return 0;
    }
    if (sw != want_w || sh != want_h || hw != sw || hh != sh) {
        printf("%s: size software %ux%u Vulkan %ux%u, expected %ux%u\n", what, sw, sh, hw, hh, want_w, want_h);
        return 0;
    }
    for (unsigned i = 0; i < (size_t)sw * sh; i++) {
        if ((soft[i] & 0xffffff) == (hard[i] & 0xffffff)) continue;
        printf("%s: pixel %u,%u software %06x Vulkan %06x\n", what, i % sw, i / sw, soft[i] & 0xffffff, hard[i] & 0xffffff);
        return 0;
    }
    return 1;
}

int main(void)
{
    SaturnVulkan *video = saturn_vulkan_create();
    if (!video) { fprintf(stderr, "no Vulkan device: skipped\n"); return 77; }
    int good = 1;

    /* rotation 16, transpose read: plane (20, 10) appears at screen (10, 20) */
    memset(&machine, 0, sizeof machine);
    reg(0x00, 0x8000); reg(0xe0, 0x0000); reg(0xf0, 3); color(4, 31, 0, 0);
    machine.state.vdp1_regs[1] = 2;
    rot_table(0, 0, 1024, 0, 0, 1024);
    w16(machine.state.framebuffer[1], (10 * 512 + 20) * 2, 4);
    good &= compare("rotation 16", video, 320, 224);

    /* rotation 8: 512 x 512 8-bit plane, source above line 255 */
    memset(&machine, 0, sizeof machine);
    reg(0x00, 0x8000); reg(0xe0, 8); reg(0xf0, 3); color(4, 0, 0, 31);
    machine.state.vdp1_regs[1] = 3;
    rot_table(0, 300 * 1024, 0, 1024, 1024, 0);
    machine.state.framebuffer[1][300 * 512 + 40] = 4;
    good &= compare("rotation 8", video, 320, 224);

    /* HDTV: each VDP1 dot is shown 2x2 on the exclusive 31 kHz 640 x 480 mode */
    memset(&machine, 0, sizeof machine);
    reg(0x00, 0x8006); reg(0xe0, 0x0000); reg(0xf0, 3); color(4, 0, 31, 0);
    machine.state.vdp1_regs[1] = 4;
    w16(machine.state.framebuffer[1], (20 * 512 + 10) * 2, 4);
    good &= compare("HDTV", video, 640, 480);

    saturn_vulkan_close(video);
    printf("%s\n", good ? "good" : "WRONG");
    return !good;
}
