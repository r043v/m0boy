/* VDP1 behaviour as described by the Sega VDP1 User's Manual (ST-013), software rasteriser.
 * usage: saturn_vdp1_manual_test [mon|gouraud|lines|registers|edsr]; every group without an argument. */
#include "saturn.h"
#include "saturn_vdp.h"
#include <stdio.h>
#include <string.h>

static Saturn machine;
static int bad;

static void word(unsigned at, unsigned value) { machine.state.vdp1[at] = (uint8_t)(value >> 8); machine.state.vdp1[at + 1] = (uint8_t)value; }

enum { SPRITE = 0, POLYGON = 4, POLYLINE = 5, LINE = 6, GRDA = 0x1000 };

/* A command: colour mode and calculation in pmod, four vertices. */
static void command(unsigned n, unsigned type, unsigned pmod, unsigned colr, const int p[8])
{
    const unsigned at = n * 32;
    word(at, type); word(at + 2, 0); word(at + 4, pmod); word(at + 6, colr); word(at + 8, 0x2000 / 8); word(at + 10, 1 << 8 | 4);
    for (unsigned i = 0; i < 8; i++) word(at + 12 + i * 2, (unsigned)p[i] & 0xffff);
    word(at + 28, GRDA / 8);
}

static void shades(unsigned a, unsigned b, unsigned c, unsigned d) { word(GRDA, a); word(GRDA + 2, b); word(GRDA + 4, c); word(GRDA + 6, d); }

static uint8_t *pixel_at(unsigned x, unsigned y) { return (uint8_t *)machine.state.framebuffer[machine.state.vdp1_draw_fb] + (y * 512 + x) * 2; }
static unsigned pixel(unsigned x, unsigned y) { return (unsigned)pixel_at(x, y)[0] << 8 | pixel_at(x, y)[1]; }
static void fill(unsigned x, unsigned y, unsigned value) { pixel_at(x, y)[0] = (uint8_t)(value >> 8); pixel_at(x, y)[1] = (uint8_t)value; }

static void expect(const char *what, unsigned x, unsigned y, unsigned want)
{
    if (pixel(x, y) == want) return;
    printf("%s: (%u,%u) is %04x, expected %04x\n", what, x, y, pixel(x, y), want);
    bad++;
}

static void draw(unsigned commands)
{
    word(commands * 32, 0x8000);
    saturn_vdp1_start(&machine);
    for (unsigned n = 0; n < 100000 && saturn_vdp1_walk(&machine, 263) == 0; n++) {}
}

static unsigned rgb(unsigned r, unsigned g, unsigned b) { return 0x8000 | r | g << 5 | b << 10; }

/* p.97: MSB ON sets bit 15 of the dot already there; the colour of the part is not written; transparent texels stay holes. */
static void mon(void)
{
    static const unsigned under[4] = { 0x0000, 0x0042, 0x7fff, 0x9234 };
    static const int box[8] = { 10, 10, 13, 10, 13, 13, 10, 13 }, row[8] = { 10, 20, 13, 20, 13, 20, 10, 20 };
    static const int sprite[8] = { 20, 10 };
    memset(&machine, 0, sizeof machine);
    for (unsigned i = 0; i < 4; i++) { fill(10 + i, 10, under[i]); fill(10 + i, 20, under[i]); }
    for (unsigned y = 10; y < 14; y++) for (unsigned x = 20; x < 28; x++) fill(x, y, 0x0042);
    machine.state.vdp1[0x2000] = 0x10;                 /* 4-bit texture 8x4: codes 1, 0, then zeroes */
    command(0, POLYGON, 0x80c0, 0x1234, box);
    command(1, LINE, 0x80c0, 0x1234, row);
    command(2, SPRITE, 0x8080, 0x0100, sprite);
    draw(3);
    for (unsigned i = 0; i < 4; i++) {
        expect("MON polygon", 10 + i, 10, under[i] | 0x8000);
        expect("MON line", 10 + i, 20, under[i] | 0x8000);
    }
    expect("MON empty dot", 11, 11, 0x8000);
    expect("MON outside", 14, 10, 0x0000);
    expect("MON opaque texel", 20, 10, 0x8042);
    expect("MON transparent texel", 21, 10, 0x0042);
}

/* p.94-95: modes 6 and 7 shade first, then halve the part, or average it with a background whose bit 15 is set. */
static void gouraud(void)
{
    static const int box[8] = { 10, 10, 73, 10, 73, 13, 10, 13 };
    for (unsigned mode = 6; mode <= 7; mode++) {
        memset(&machine, 0, sizeof machine);
        shades(rgb(31, 31, 31), rgb(31, 31, 31), rgb(31, 31, 31), rgb(31, 31, 31));
        fill(10, 10, rgb(1, 3, 5));
        command(0, POLYGON, 0x00c0 | mode, rgb(10, 8, 6), box);
        draw(1);
        if (mode == 6) {
            expect("Gouraud + half luminance", 10, 10, rgb(12, 11, 10));
            expect("Gouraud + half luminance, empty", 11, 10, rgb(12, 11, 10));
        } else {
            expect("Gouraud + half transparency", 10, 10, rgb(13, 13, 13));
            expect("Gouraud + half transparency, bit 15 clear", 11, 10, rgb(25, 23, 21));
        }
    }
}

/* p.64, p.141: Gouraud shading of lines and polylines, the table giving one colour a vertex. */
static void lines(void)
{
    static const int flat[8] = { 10, 5, 41, 5 }, square[8] = { 10, 10, 41, 10, 41, 41, 10, 41 };
    memset(&machine, 0, sizeof machine);
    shades(rgb(0, 0, 0), rgb(31, 31, 31), rgb(5, 5, 5), rgb(5, 5, 5));
    command(0, LINE, 0x00c4, rgb(16, 16, 16), flat);
    draw(1);
    expect("line start", 10, 5, rgb(0, 0, 0));
    expect("line end", 41, 5, rgb(31, 31, 31));
    unsigned last = 0;
    for (unsigned x = 10; x <= 41; x++) {
        const unsigned level = pixel(x, 5) & 31;
        if (level < last || level > last + 2) { printf("line ramp: %u after %u at %u\n", level, last, x); bad++; break; }
        last = level;
    }
    memset(&machine, 0, sizeof machine);
    shades(rgb(16, 16, 16), rgb(20, 16, 16), rgb(16, 20, 16), rgb(16, 16, 20));
    command(0, POLYLINE, 0x00c4, rgb(8, 8, 8), square);
    draw(1);
    expect("polyline A", 10, 10, rgb(8, 8, 8));
    expect("polyline B", 41, 10, rgb(12, 8, 8));
    expect("polyline C", 41, 41, rgb(8, 12, 8));
    expect("polyline D", 10, 41, rgb(8, 8, 12));
    /* mode 6 on a line: shaded, then halved */
    memset(&machine, 0, sizeof machine);
    shades(rgb(31, 31, 31), rgb(31, 31, 31), 0, 0);
    command(0, LINE, 0x00c6, rgb(10, 8, 6), flat);
    draw(1);
    expect("line Gouraud + half luminance", 20, 5, rgb(12, 11, 10));
}

static unsigned reg(unsigned at) { return (unsigned)saturn_peek(&machine, 0x05d00000 + at) << 8 | saturn_peek(&machine, 0x05d00001 + at); }
static void reg_write(unsigned at, unsigned value) { saturn_bus_write(&machine, 0x05d00000 + at, 2, value); }   /* as the SH-2 does */

static void expect_reg(const char *what, unsigned at, unsigned want)
{
    if (reg(at) == want) return;
    printf("%s: register %02x is %04x, expected %04x\n", what, at, reg(at), want);
    bad++;
}

/* p.54-58: COPR follows the command being processed, MODR reflects the write-only registers. */
static void registers(void)
{
    static const int box[8] = { 10, 10, 13, 10, 13, 13, 10, 13 };
    saturn_reset(&machine, 0, 0);
    reg_write(0, 0x000b);                  /* TVMR: VBE, TVM 3 */
    reg_write(2, 0x001e);                  /* FBCR: EOS, DIE, DIL, FCM */
    reg_write(4, 0x0002);                  /* PTMR: PTM1 */
    expect_reg("MODR all set", 0x16, 0x11fb);
    reg_write(0, 0); reg_write(2, 0); reg_write(4, 0);
    expect_reg("MODR clear", 0x16, 0x1000);
    command(0, POLYGON, 0x00c0, 0x801f, box);
    command(1, POLYGON, 0x00c0, 0x801f, box);
    draw(2);
    expect_reg("COPR at draw end", 0x14, 0x40 / 8);
}

/* p.52-53: bits 1 (CEF) and 0 (BEF) of EDSR; the others read 0, at power on too. */
static void edsr(void)
{
    saturn_reset(&machine, 0, 0);
    expect_reg("EDSR at reset", 0x10, 0x0001);
}

/* p.37 table 4.2: rotation 8 is 8 bits/pixel on a 512 x 512 plane (not a 1024 x 256 high-resolution
 * buffer); clipping coordinates stay in the frame buffer plane (p.15). */
static void tvmr(void)
{
    static const int clip[8] = { 0, 0, 0, 0, 511, 511, 0, 0 }, box[8] = { 500, 300, 510, 300, 510, 310, 500, 310 };
    saturn_reset(&machine, 0, 0);
    memset(machine.state.framebuffer, 0, sizeof machine.state.framebuffer);
    reg_write(0, 0x0003);
    command(0, 9, 0x00c0, 0, clip);
    command(1, POLYGON, 0x00c0, 0x12ab, box);
    word(64, 0x8000);
    saturn_vdp1_start(&machine);
    for (unsigned n = 0; n < 100000 && saturn_vdp1_walk(&machine, 263) == 0; n++) {}
    uint8_t *fb = machine.state.framebuffer[machine.state.vdp1_draw_fb];
    if (fb[305 * 512 + 505] != 0xab) {
        printf("rotation 8 8bpp pixel: %02x\n", fb[305 * 512 + 505]);
        bad++;
    }
    if (fb[300 * 1024 + 600] != 0) {
        printf("rotation 8 wrote outside its 512-byte rows\n");
        bad++;
    }
    /* p.46-49: erase/write fills the frame buffer plane; in 8bpp EWDR high byte is even X, low byte odd X;
       coordinates use 16-dot units for 8bpp and 8-dot units for 16bpp, and an empty window fills 1 dot
       (8 in rotation or HDTV). */
    memset(machine.state.framebuffer, 0, sizeof machine.state.framebuffer);
    machine.state.vdp1_erase_rot8 = 1; machine.state.vdp1_erase_tvm = 3;
    machine.state.vdp1_erase_ewlr = (0u << 9) | 300u;
    machine.state.vdp1_erase_ewrr = (32u << 9) | 500u;
    machine.state.vdp1_regs[6] = 0x12; machine.state.vdp1_regs[7] = 0xab;
    saturn_vdp1_erase(&machine, 0);
    fb = machine.state.framebuffer[0];
    if (fb[300 * 512 + 0] != 0x12 || fb[300 * 512 + 1] != 0xab || fb[500 * 512 + 511] != 0xab || fb[501 * 512] != 0) {
        printf("rotation 8 erase: %02x %02x %02x %02x\n", fb[300 * 512], fb[300 * 512 + 1], fb[500 * 512 + 511], fb[501 * 512]);
        bad++;
    }
    memset(machine.state.framebuffer, 0, sizeof machine.state.framebuffer);
    machine.state.vdp1_erase_rot8 = 0; machine.state.vdp1_erase_tvm = 4;   /* HDTV, 16bpp */
    machine.state.vdp1_erase_ewlr = (10u << 9) | 20u;    /* X1 = 80 */
    machine.state.vdp1_erase_ewrr = (5u << 9) | 20u;     /* X3 < X1: 8 dots in HDTV */
    machine.state.vdp1_regs[6] = 0x55; machine.state.vdp1_regs[7] = 0xaa;
    saturn_vdp1_erase(&machine, 0);
    fb = machine.state.framebuffer[0];
    if (fb[(20 * 512 + 80) * 2] != 0x55 || fb[(20 * 512 + 81) * 2] != 0x55 || fb[(20 * 512 + 87) * 2] != 0x55 ||
        fb[(20 * 512 + 88) * 2] != 0 || fb[(21 * 512 + 80) * 2] != 0) {
        printf("HDTV single-dot erase window\n");
        bad++;
    }
}

int main(int argc, char **argv)
{
    static const struct { const char *name; void (*run)(void); } groups[] = {
        { "mon", mon }, { "gouraud", gouraud }, { "lines", lines }, { "registers", registers }, { "edsr", edsr }, { "tvmr", tvmr } };
    for (unsigned i = 0; i < sizeof groups / sizeof *groups; i++)
        if (argc < 2 || !strcmp(argv[1], groups[i].name)) groups[i].run();
    printf("%s\n", bad ? "WRONG" : "good");
    return bad != 0;
}
