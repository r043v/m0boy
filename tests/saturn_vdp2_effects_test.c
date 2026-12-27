/* Built VDP2 scenes for the screen effects of the software renderer.  The expected colours are worked out from the
 * VDP2 manual (ST-058-R2), not from another renderer. */
#include "saturn_vdp.h"
#include <stdio.h>
#include <string.h>

static Saturn m;
static uint32_t out[SATURN_VDP_MAX_W * SATURN_VDP_MAX_H];
static unsigned width, height, failures;

static void w16(uint8_t *p, unsigned at, unsigned v) { p[at] = (uint8_t)(v >> 8); p[at + 1] = (uint8_t)v; }
static void reg(unsigned at, unsigned v) { w16(m.state.vdp2_regs, at, v); }
static void color(unsigned index, unsigned r, unsigned g, unsigned b) { w16(m.state.cram, index * 2, r | g << 5 | b << 10); }
static void sprite(unsigned x, unsigned y, unsigned word)
{
    for (int b = 0; b < 2; b++) w16(m.state.framebuffer[b], (y * 512 + x) * 2, word);
}

/* NBG0 and NBG1 as 256-colour bitmaps at VRAM 0 and 0x20000, filled with the colours 1 and 2; the colour 3 and the
 * colour 4 are free for the back screen and the sprites. */
enum { RED = 0xf80000, GREEN = 0x00f800, BLUE = 0x0000f8, GREY = 0x808080 };
static void scene(void)
{
    memset(&m, 0, sizeof m);
    reg(0x00, 0x8000);
    reg(0x20, 0x0003);
    reg(0x28, 0x1212);
    reg(0x3c, 0x0010);
    reg(0xf8, 0x0102);                  /* NBG0 priority 2, NBG1 priority 1 */
    memset(m.state.vdp2, 1, 0x20000);
    memset(m.state.vdp2 + 0x20000, 2, 0x20000);
    color(1, 31, 0, 0);
    color(2, 0, 31, 0);
    color(4, 16, 16, 16);
    reg(0xac, 0x0002); reg(0xae, 0x0000);                  /* back screen: one colour at 0x40000 */
    w16(m.state.vdp2, 0x40000, 31u << 10);                 /* blue */
}

static void draw(void) { saturn_render(&m, out, &width, &height); }

static void expect(const char *name, unsigned x, unsigned y, uint32_t rgb)
{
    const uint32_t got = out[y * width + x] & 0xffffff;
    if (got == rgb) return;
    printf("%s: at %u,%u got %06x, expected %06x\n", name, x, y, got, rgb);
    failures++;
}

/* ST-058 12.1: with the ratio register at n the picture is (31-n)/32 of the top image and (n+1)/32 of the second. */
static void color_calculation(void)
{
    scene(); reg(0xec, 0x0001); reg(0x108, 7); draw();
    expect("ratio of the top image, 24:8", 10, 10, 0xba3e00);

    scene(); reg(0xec, 0x0201); reg(0x108, 7 | 15 << 8); draw();
    expect("ratio of the second image, 16:16", 10, 10, 0x7c7c00);

    scene(); reg(0xec, 0x0101); reg(0x108, 7); draw();
    expect("add as is", 10, 10, 0xf8f800);

    scene(); reg(0xec, 0x0002); reg(0x108, 7); draw();
    expect("top image not enabled", 10, 10, RED);

    /* colour calculation window (8.3): window 0, inside x 0-15 (register coordinates are halves of a dot), no calculation */
    scene(); reg(0xec, 0x0001); reg(0x108, 7);
    reg(0xc0, 0); reg(0xc2, 0); reg(0xc4, 30); reg(0xc6, 223); reg(0xd6, 0x0200); draw();
    expect("inside the colour calculation window", 10, 10, RED);
    expect("outside the colour calculation window", 20, 10, 0xba3e00);

    /* back screen as second image, its ratio (BKCCRT) */
    scene(); reg(0x20, 0x0001); reg(0xec, 0x0201); reg(0x10e, 15 << 8); draw();
    expect("back screen ratio", 10, 10, 0x7c007c);

    /* sprite of type 0, palette: priority register 0 = 3, ratio register 0 = 7; condition "priority <= 3" (9.2) */
    scene(); reg(0xe0, 0x0300); reg(0xf0, 3); reg(0x100, 7); reg(0xec, 0x0040); sprite(10, 10, 4); draw();
    expect("sprite, condition met", 10, 10, 0x9e6060);
    reg(0xe0, 0x0200); draw();
    expect("sprite, condition not met", 10, 10, GREY);
    reg(0xe0, 0x1300); draw();
    expect("sprite, priority equal", 10, 10, 0x9e6060);
    reg(0xe0, 0x3000); draw();
    expect("sprite, colour data MSB clear", 10, 10, GREY);
    w16(m.state.cram, 8, 0x8000 | 0x4210); draw();
    expect("sprite, colour data MSB set", 10, 10, 0x9e6060);

    /* extended calculation (12.1): the second image is half of itself and half of the third */
    scene(); reg(0xec, 0x0403); reg(0x108, 15 | 0 << 8); draw();
    expect("extended, three screens", 10, 10, 0x7c3e3e);   /* red/2 + (green + blue)/4 */
}

int main(void)
{
    color_calculation();
    printf("%u failures\n", failures);
    return failures != 0;
}
