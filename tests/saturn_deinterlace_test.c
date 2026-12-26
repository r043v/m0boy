/* SATURN_DEINTERLACE: in double interlace drawing the other field's lines come from the previous picture, not from doubling.
 * Exit 77 (skipped) without a usable Vulkan device. */
#include "saturn_vulkan.h"
#include "saturn_vdp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static Saturn machine;
static uint32_t plain_argb[SATURN_VDP_MAX_W * SATURN_VDP_MAX_H], woven_argb[SATURN_VDP_MAX_W * SATURN_VDP_MAX_H];
static SaturnVulkan *plain, *woven;
static void word(unsigned at, unsigned value) { machine.state.vdp1[at] = (uint8_t)(value >> 8); machine.state.vdp1[at + 1] = (uint8_t)value; }
static void reg(unsigned at, unsigned value) { machine.state.vdp2_regs[at] = (uint8_t)(value >> 8); machine.state.vdp2_regs[at + 1] = (uint8_t)value; }

/* A polygon of one colour over the whole picture, drawn with this FBCR, then the frame buffers change. */
static void draw(unsigned fbcr, unsigned colour)
{
    memset(machine.state.framebuffer[machine.state.vdp1_draw_fb], 0, sizeof machine.state.framebuffer[0]);
    machine.state.vdp1_regs[3] = (uint8_t)fbcr;
    word(0, 9); word(20, 319); word(22, 447);                              /* system clip */
    word(32, 4); word(36, 0x00c0); word(38, colour);                       /* polygon */
    word(44, 0); word(46, 0); word(48, 63); word(50, 0);
    word(52, 63); word(54, fbcr & 8 ? 447 : 223); word(56, 0); word(58, fbcr & 8 ? 447 : 223);
    word(64, 0x8000);
    saturn_vdp1_start(&machine);
    for (unsigned n = 0; n < 100000 && saturn_vdp1_walk(&machine, 263) == 0; n++) {}
    machine.state.vdp1_draw_fb ^= 1;
    machine.vdp1_changes++;
}

/* Both compositions; the lines of the woven one must be `even` and `odd`, those of the plain one `shown`. */
static int check(const char *what, uint32_t shown, uint32_t even, uint32_t odd)
{
    unsigned w = 0, h = 0, ww = 0, wh = 0;
    if (!saturn_vulkan_render(plain, &machine, NULL, plain_argb, &w, &h) ||
        !saturn_vulkan_render(woven, &machine, NULL, woven_argb, &ww, &wh) || w != 320 || h != 448 || ww != w || wh != h) {
        printf("%s: no picture\n", what);
        return 0;
    }
    for (unsigned y = 0; y < h; y++) {
        const uint32_t a = plain_argb[y * w + 8] & 0xf8f8f8, b = woven_argb[y * w + 8] & 0xf8f8f8, want = y & 1 ? odd : even;
        if (a != shown || b != want) { printf("%s: line %u is %06x, woven %06x (expected %06x, %06x)\n", what, y, a, b, shown, want); return 0; }
    }
    return 1;
}

int main(void)
{
    enum { RED = 0x801f, GREEN = 0x83e0, BLUE = 0xfc00 };
    const uint32_t red = 0xf80000, green = 0x00f800, blue = 0x0000f8;
    unsetenv("SATURN_DEINTERLACE");
    plain = saturn_vulkan_create();
    setenv("SATURN_DEINTERLACE", "1", 1);
    woven = saturn_vulkan_create();
    if (!plain || !woven) { fprintf(stderr, "no Vulkan device: skipped\n"); return 77; }
    reg(0x00, 0x80c0);            /* display on, 320 x 448, double density */
    reg(0xe0, 0x20);              /* sprite type 0, RGB dots */
    reg(0xf0, 0x0101);
    draw(8, RED);                 /* field 0 */
    int good = check("first field", red, red, red);
    draw(12, GREEN);              /* field 1 */
    good &= check("second field", green, red, green);
    good &= check("same picture again", green, red, green);
    draw(8, BLUE);
    good &= check("third field", blue, blue, green);
    draw(8, RED);                 /* the same field twice running: the other one is too old */
    good &= check("field drawn twice", red, red, red);
    draw(12, GREEN);
    draw(8, BLUE);                /* a picture that was never composed */
    good &= check("picture skipped", blue, blue, blue);
    draw(0, GREEN);               /* no double interlace drawing: as without the variable */
    good &= check("DIE clear", green, green, green);
    saturn_vulkan_close(plain);
    saturn_vulkan_close(woven);
    printf("%s\n", good ? "good" : "WRONG");
    return !good;
}
