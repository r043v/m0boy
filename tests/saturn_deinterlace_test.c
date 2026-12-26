/* SATURN_DEINTERLACE: in double interlace drawing the other field's lines come from the previous picture, not from doubling,
 * in the picture at the machine's size and in the enlarged one (the VDP1 thread's device attached, which leaves such lists
 * to the software rasteriser).  Exit 77 (skipped) without a usable Vulkan device. */
#include "saturn_vulkan.h"
#include "saturn_vdp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static Saturn machine;
static uint32_t argb[SATURN_VDP_MAX_W * SATURN_VDP_MAX_H * 8];
static void word(unsigned at, unsigned value) { machine.state.vdp1[at] = (uint8_t)(value >> 8); machine.state.vdp1[at + 1] = (uint8_t)value; saturn_vdp1_stored(&machine, at, 2); }
static void reg(unsigned at, unsigned value) { machine.state.vdp2_regs[at] = (uint8_t)(value >> 8); machine.state.vdp2_regs[at + 1] = (uint8_t)value; }

static unsigned lines = 448;   /* the polygon's height, in lines of the screen */

/* The automatic erase, a polygon of one colour as wide as 64 dots drawn with this FBCR, then the frame buffers change. */
static void draw(unsigned fbcr, unsigned colour)
{
    machine.state.vdp1_erase_ewlr = 0;
    machine.state.vdp1_erase_ewrr = 320 / 8 << 9 | 255;
    saturn_vdp1_erase(&machine, machine.state.vdp1_draw_fb);
    machine.state.vdp1_regs[3] = (uint8_t)fbcr;
    word(0, 9); word(20, 319); word(22, 447);                              /* system clip */
    word(32, 4); word(36, 0x00c0); word(38, colour);                       /* polygon */
    word(44, 0); word(46, 0); word(48, 63); word(50, 0);
    const unsigned end = (fbcr & 8 ? lines : lines / 2) - 1;
    word(52, 63); word(54, end); word(56, 0); word(58, end);
    word(64, 0x8000);
    saturn_vdp1_start(&machine);
    for (unsigned n = 0; n < 100000 && saturn_vdp1_walk(&machine, 263) == 0; n++) {}
    machine.state.vdp1_draw_fb ^= 1;
    machine.vdp1_changes++;
}

static void start(void)
{
    memset(&machine, 0, sizeof machine);
    reg(0x00, 0x80c0);            /* display on, 320 x 448, double density */
    reg(0xe0, 0x20);              /* sprite type 0, RGB dots */
    reg(0xf0, 0x0101);
}

/* A composition: the sprite's column must hold `even` and `odd` by screen line, the rest of the picture stays black. */
static int check(SaturnVulkan *video, unsigned scale, const char *what, uint32_t even, uint32_t odd)
{
    unsigned w = 0, h = 0;
    if (!(scale > 1 ? saturn_vulkan_enlarged(video, &machine, argb, NULL, &w, &h)
                    : saturn_vulkan_render(video, &machine, NULL, argb, &w, &h)) || h != 448 * scale) {
        printf("%s x%u: no picture\n", what, scale);
        return 0;
    }
    const unsigned margin = (w / scale - 320) / 2;
    for (unsigned y = 0; y < h; y++) {
        const uint32_t got = argb[y * w + (margin + 8) * scale] & 0xf8f8f8, want = y / scale >= lines ? 0 : y / scale & 1 ? odd : even;
        const uint32_t side = argb[y * w] & 0xf8f8f8, past = argb[y * w + (margin + 100) * scale] & 0xf8f8f8;
        if (got != want || past || (margin && side)) {
            printf("%s x%u: line %u is %06x (expected %06x), beside it %06x, %06x\n", what, scale, y, got, want, past, side);
            return 0;
        }
    }
    return 1;
}

/* The sequence of fields; without `woven` every picture is the doubled field drawn last. */
static int fields(SaturnVulkan *video, unsigned scale, int woven)
{
    enum { RED = 0x801f, GREEN = 0x83e0, BLUE = 0xfc00 };
    const uint32_t red = 0xf80000, green = 0x00f800, blue = 0x0000f8;
#define SHOWN(what, shown, even, odd) check(video, scale, what, woven ? even : shown, woven ? odd : shown)
    draw(8, RED);                 /* field 0 */
    int good = SHOWN("first field", red, red, red);
    draw(12, GREEN);              /* field 1 */
    good &= SHOWN("second field", green, red, green);
    good &= SHOWN("same picture again", green, red, green);
    draw(8, BLUE);
    good &= SHOWN("third field", blue, blue, green);
    draw(12, RED);
    good &= SHOWN("fourth field", red, blue, red);
    draw(8, GREEN);
    draw(8, RED);                 /* the same field twice running: the other one is too old */
    good &= SHOWN("field drawn twice", red, red, red);
    draw(12, GREEN);
    draw(8, BLUE);                /* a picture that was never composed */
    good &= SHOWN("picture skipped", blue, blue, blue);
    draw(0, GREEN);               /* no double interlace drawing: as without the variable */
    good &= check(video, scale, "DIE clear", green, green);
    draw(0, RED);
    good &= check(video, scale, "DIE clear again", red, red);
    draw(8, BLUE);                /* and back */
    good &= SHOWN("DIE set again", blue, blue, blue);
    lines = 224;                  /* the upper half only: the lines go by the whole picture */
    draw(8, BLUE);                /* not composed: the next picture has nothing to weave */
    draw(12, BLUE);
    good &= SHOWN("upper half", blue, blue, blue);
    draw(8, BLUE);
    good &= SHOWN("upper half, woven", blue, blue, blue);
    lines = 448;
#undef SHOWN
    return good;
}

static int run(const char *weave, const char *scale, const char *raster)
{
    if (weave) setenv("SATURN_DEINTERLACE", weave, 1);
    else unsetenv("SATURN_DEINTERLACE");
    if (scale) { setenv("SATURN_SCALE", scale, 1); setenv("SATURN_WIDE", "16:9", 1); setenv("SATURN_RASTER", raster, 1); }
    SaturnVulkan *video = saturn_vulkan_create();
    if (!video) return -1;
    start();
    const unsigned dots = saturn_vulkan_scale(video);
    if (dots > 1 && !saturn_vulkan_attach_vdp1(video, &machine)) { printf("cannot attach\n"); saturn_vulkan_close(video); return 0; }
    const int good = fields(video, dots, weave != NULL);
    if (dots > 1) saturn_vulkan_detach_vdp1(video, &machine);
    saturn_vulkan_close(video);
    if (!good) printf("(weave %s, scale %s, raster %s)\n", weave ? weave : "off", scale ? scale : "1", raster ? raster : "-");
    return good;
}

int main(void)
{
    int good = run(NULL, NULL, NULL);
    if (good < 0) { fprintf(stderr, "no Vulkan device: skipped\n"); return 77; }
    good &= run("1", NULL, NULL);
    for (unsigned raster = 0; raster < 2; raster++) {
        good &= run(NULL, "2", raster ? "1" : "0") == 1;
        good &= run("1", "3", raster ? "1" : "0") == 1;
    }
    printf("%s\n", good ? "good" : "WRONG");
    return !good;
}
