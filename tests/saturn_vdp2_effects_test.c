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

/* ST-058 chapter 14: a shadow halves the brightness of the top image, after colour calculation and offset. */
static void shadows(void)
{
    /* normal shadow (type 0): every data bit set but the lowest one; the dot itself is not drawn */
    scene(); reg(0xf0, 3); sprite(10, 10, 0x07fe); draw();
    expect("normal shadow, SDCTL off", 10, 10, RED);
    reg(0xe2, 0x0001); draw();
    expect("normal shadow on NBG0", 10, 10, 0x7c0000);
    reg(0xf0, 1); draw();
    expect("normal shadow under NBG0", 10, 10, RED);
    scene(); reg(0x20, 0); reg(0xf0, 3); reg(0xe2, 0x0020); sprite(10, 10, 0x07fe); draw();
    expect("normal shadow on the back screen", 10, 10, 0x00007c);
    reg(0xf0, 0); draw();
    expect("a sprite of priority 0 casts no shadow", 10, 10, BLUE);

    /* the transparent process window of the sprites takes their shadow away */
    scene(); reg(0xf0, 3); reg(0xe2, 0x0001); sprite(10, 10, 0x07fe); sprite(20, 10, 0x07fe);
    reg(0xc0, 0); reg(0xc2, 0); reg(0xc4, 30); reg(0xc6, 223); reg(0xd4, 0x0200); draw();
    expect("shadow cut by the sprite window", 10, 10, RED);
    expect("shadow outside the sprite window", 20, 10, 0x7c0000);

    /* colour offset first (chapter 13), then the shadow */
    scene(); reg(0xf0, 3); reg(0xe2, 0x0001); reg(0x110, 0x0001); reg(0x116, 0x40); sprite(10, 10, 0x07fe); draw();
    expect("shadow after colour offset", 10, 10, 0x7c2000);

    /* types 8-F: 8 bit words; type 8 has its priority in bit 7 and 7 bits of data */
    scene(); reg(0xe0, 8); reg(0xf0, 0x0300); reg(0xe2, 0x0001); sprite(10, 10, 0x00fe); draw();
    expect("normal shadow of a type 8 sprite", 10, 10, 0x7c0000);

    /* MSB shadow, types 2-7: a sprite with the bit set is shaded itself, whatever SDCTL says */
    scene(); reg(0xe0, 2); reg(0xf0, 3); sprite(10, 10, 0x8004); draw();
    expect("sprite shadow", 10, 10, 0x404040);
    reg(0xf0, 1); reg(0xe2, 0x0101); draw();
    expect("a sprite shadow under a background leaves it alone", 10, 10, RED);
    /* only the bit: a transparent shadow, when TPSDSL asks for it */
    scene(); reg(0xe0, 2); reg(0xf0, 3); reg(0xe2, 0x0001); sprite(10, 10, 0x8000); draw();
    expect("transparent shadow disabled", 10, 10, RED);
    reg(0xe2, 0x0101); draw();
    expect("transparent shadow", 10, 10, 0x7c0000);
    reg(0xe2, 0x0100); draw();
    expect("transparent shadow, NBG0 not enabled", 10, 10, RED);
    /* a normal shadow pattern wins over the bit (14.1) */
    scene(); reg(0xe0, 2); reg(0xf0, 3); reg(0xe2, 0x0001); sprite(10, 10, 0x87fe); draw();
    expect("normal shadow with the bit set", 10, 10, 0x7c0000);
}

/* ST-058 11.2 and 12.3: the priority LSB and the calculation enable taken from the character, the dot or the colour. */
static void special_functions(void)
{
    /* NBG0 priority 2 under NBG1 priority 3; bitmap special priority bit of NBG0 is BMPNA bit 5 */
    scene(); reg(0xf8, 0x0302); reg(0xea, 0x0001); draw();
    expect("per character, bit clear", 10, 10, GREEN);
    reg(0x2c, 0x0020); draw();
    expect("per character, bit set: 3 ties and NBG0 wins", 10, 10, RED);

    scene(); reg(0xf8, 0x0100); reg(0xea, 0x0001); reg(0x2c, 0x0020); reg(0x20, 0x0001); draw();
    expect("priority 0 raised to 1 is shown", 10, 10, RED);
    reg(0x2c, 0); draw();
    expect("priority 0 stays transparent", 10, 10, BLUE);

    /* per dot: the colour 1 has the dot colour code 0 in bits 3-1, bit 0 of the special function code */
    scene(); reg(0xf8, 0x0302); reg(0xea, 0x0002); reg(0x2c, 0x0020); reg(0x26, 0x0001); draw();
    expect("per dot, code matched", 10, 10, RED);
    reg(0x26, 0x0002); draw();
    expect("per dot, code not matched", 10, 10, GREEN);
    reg(0x26, 0x0100); reg(0x24, 0x0001); draw();
    expect("per dot, code B", 10, 10, RED);

    /* two-word pattern names: the special priority bit of each character (bit 13 of the first word) */
    scene(); reg(0x28, 0x1210); reg(0xf8, 0x0302); reg(0xea, 0x0001); reg(0x40, 0x0000);
    memset(m.state.vdp2, 0, 0x20000);
    for (unsigned cell = 0; cell < 64 * 64; cell++) {          /* plane at 0, character 0x400 (VRAM 0x8000) */
        w16(m.state.vdp2, cell * 4, cell & 1 ? 0x2000 : 0);
        w16(m.state.vdp2, cell * 4 + 2, 0x400);
    }
    memset(m.state.vdp2 + 0x8000, 1, 64);
    draw();
    expect("character without the bit", 3, 3, GREEN);
    expect("character with the bit", 11, 3, RED);

    /* special colour calculation, NBG0 over NBG1 at ratio 7 */
    scene(); reg(0xec, 0x0001); reg(0x108, 7); reg(0xee, 0x0001); draw();
    expect("calculation per character, bit clear", 10, 10, RED);
    reg(0x2c, 0x0010); draw();
    expect("calculation per character, bit set", 10, 10, 0xba3e00);
    reg(0xee, 0x0002); reg(0x26, 0x0002); draw();
    expect("calculation per dot, code not matched", 10, 10, RED);
    reg(0x26, 0x0001); draw();
    expect("calculation per dot, code matched", 10, 10, 0xba3e00);
    reg(0xee, 0x0003); draw();
    expect("calculation by colour MSB, clear", 10, 10, RED);
    w16(m.state.cram, 2, 0x8000 | 31); draw();
    expect("calculation by colour MSB, set", 10, 10, 0xba3e00);
}

/* ST-058 7.1 and 11.3: the line colour screen is inserted as second image under the screens LNCLEN names. */
static void line_colour_screen(void)
{
    /* one colour per line, table at VRAM 0x50000: line 10 takes colour 4 (grey), line 11 colour 3 (white) */
    scene(); reg(0xec, 0x0001); reg(0x108, 15); reg(0xa8, 0x8002); reg(0xaa, 0x8000); color(3, 31, 31, 31);
    w16(m.state.vdp2, 0x50000 + 20, 4); w16(m.state.vdp2, 0x50000 + 22, 3);
    reg(0xe8, 0x0001); draw();
    expect("line colour under NBG0", 10, 10, 0xbc4040);
    expect("next line", 10, 11, 0xf87c7c);
    reg(0xa8, 0x0002); reg(0xaa, 0x800a); draw();              /* single colour: the first entry, here 4 */
    expect("single line colour", 10, 11, 0xbc4040);
    reg(0xe8, 0x0002); draw();
    expect("not named: the second screen", 10, 11, 0x7c7c00);
    /* ratio of the second image: LCCCRT */
    reg(0xe8, 0x0001); reg(0xec, 0x0201); reg(0x10e, 7); draw();
    expect("line colour ratio", 10, 10, 0xda2020);
    /* extended: without LCCCEN the line colour alone, with it half line colour, a quarter each of screens 2 and 3 */
    reg(0x10e, 0); reg(0xec, 0x0401); reg(0x108, 15); draw();
    expect("extended, line colour not mixed", 10, 10, 0xbc4040);
    reg(0xec, 0x0423); draw();
    expect("extended, four screens", 10, 10, 0x9c3f3f);
    /* sprites: LNCLEN bit 5 */
    reg(0xf0, 3); reg(0xec, 0x0040); reg(0xe0, 0x0700); reg(0x100, 15); reg(0xe8, 0x0020); color(3, 0, 0, 31);
    w16(m.state.vdp2, 0x50000, 0); reg(0xa8, 0x0002); reg(0xaa, 0x8000); w16(m.state.vdp2, 0x50000, 4);
    sprite(10, 10, 3); draw();
    expect("line colour under a sprite", 10, 10, 0x4040bc);
}

/* ST-058 4.11: every dot of a mosaic cell shows its upper left one. */
static void mosaic(void)
{
    /* NBG0 alone: dot (x, y) takes colour 1, 2, 3 or 4 by the parity of x and y */
    scene(); reg(0x20, 0x0001); color(3, 31, 31, 31);
    for (unsigned y = 0; y < 256; y++)
        for (unsigned x = 0; x < 512; x++) m.state.vdp2[y * 512 + x] = (uint8_t)(1 + (x & 1) + 2 * (y & 1));
    reg(0x22, 0x1101); draw();                               /* 2 x 2 */
    expect("mosaic, right of the cell", 1, 0, RED);
    expect("mosaic, under", 0, 1, RED);
    expect("mosaic, next cell", 2, 2, RED);
    reg(0x22, 0x0201); draw();                               /* 3 across, 1 down */
    expect("mosaic 3 wide, first cell", 2, 0, RED);
    expect("mosaic 3 wide, second cell starts at 3", 4, 0, GREEN);
    expect("mosaic 3 wide, rows kept", 4, 1, GREY);
    reg(0x22, 0x1100); draw();
    expect("size without the enable bit", 1, 0, GREEN);

    /* NBG1 has its own enable bit */
    reg(0x20, 0x0002); memcpy(m.state.vdp2 + 0x20000, m.state.vdp2, 0x20000); reg(0x22, 0x1102); draw();
    expect("mosaic on NBG1", 1, 1, RED);

    /* vertical cell scroll stops working under a mosaic */
    scene(); reg(0x20, 0x0001);
    for (unsigned y = 0; y < 256; y++) memset(m.state.vdp2 + y * 512, y < 8 ? 1 : 2, 512);
    reg(0x9a, 0x0001); reg(0x9c, 0x0003); reg(0x9e, 0x0000);  /* table at 0x60000: 8 dots down, every cell */
    for (unsigned c = 0; c < 64; c++) w16(m.state.vdp2, 0x60000 + c * 4, 8);
    draw();
    expect("vertical cell scroll", 0, 0, GREEN);
    reg(0x22, 0x0001); draw();
    expect("no vertical cell scroll under a mosaic", 0, 0, RED);
}

static void w32(unsigned at, uint32_t v) { w16(m.state.vdp2, at, v >> 16); w16(m.state.vdp2, at + 2, v & 0xffff); }

/* ST-058 12.2: the designated screen (BOKN, 4 = NBG1) is replaced, as second image, by its own dots x-2, x-1 and x
 * in the ratio 1:1:2. */
static void gradation(void)
{
    scene();
    for (unsigned y = 0; y < 256; y++)
        for (unsigned x = 0; x < 512; x++) m.state.vdp2[0x20000 + y * 512 + x] = x < 10 ? 2 : 4;
    reg(0x108, 15); reg(0xec, 0xc001); draw();
    expect("gradation, first dot of the step", 10, 10, 0x9c5e20);
    expect("gradation, second dot of the step", 11, 10, 0xac4f30);
}

/* ST-058 figure 5.8: with both screens scrolled per cell their entries alternate in the table. */
static void cell_scroll_both(void)
{
    scene(); color(3, 31, 31, 31); reg(0x20, 0x0001);
    for (unsigned y = 0; y < 256; y++) {
        memset(m.state.vdp2 + y * 512, y < 8 ? 1 : 2, 512);
        memset(m.state.vdp2 + 0x20000 + y * 512, y < 8 ? 4 : 3, 512);
    }
    reg(0x9a, 0x0101); reg(0x9c, 0x0003); reg(0x9e, 0x0000);  /* table at 0x60000 */
    w16(m.state.vdp2, 0x60000, 8); w16(m.state.vdp2, 0x60004, 0); w16(m.state.vdp2, 0x60008, 0); w16(m.state.vdp2, 0x6000c, 8);
    draw();
    expect("NBG0, first cell", 0, 0, GREEN);
    expect("NBG0, second cell", 8, 0, RED);
    reg(0x20, 0x0002); draw();
    expect("NBG1, first cell", 0, 0, GREY);
    expect("NBG1, second cell", 8, 0, 0xf8f8f8);
}

/* Rotation parameter table p (0 A, 1 B) at VRAM 0x40200: the identity, screen dot (x, y) shows plane dot (x, y). */
static void identity(unsigned p)
{
    const unsigned a = 0x40200 + p * 0x80;
    for (unsigned i = 0; i < 0x80; i += 4) w32(a + i, 0);
    w32(a + 16, 0x10000); w32(a + 20, 0x10000);                     /* dYst, dX */
    w32(a + 28, 0x10000); w32(a + 44, 0x10000);                     /* A, E */
    w32(a + 76, 0x10000); w32(a + 80, 0x10000);                     /* kx, ky */
}

/* A rotating bitmap: parameter A on the red half of VRAM (offset 0), parameter B on a bitmap at 0x20000 that is green
 * left of dot 8 and red from there on. */
static void rotating(void)
{
    scene(); identity(0); identity(1);
    reg(0xbc, 0x0002); reg(0xbe, 0x0100);                           /* parameter tables at 0x40200 */
    reg(0x3e, 0x0010);
    for (unsigned y = 0; y < 256; y++)
        for (unsigned x = 0; x < 512; x++) m.state.vdp2[0x20000 + y * 512 + x] = x < 8 ? 2 : 1;
}

/* ST-058 6.2, 6.4: RBG1 uses parameter B with the settings of NBG0; a coefficient scales a line or makes it
 * transparent; RPMD 2 takes parameter B where the coefficient of A does. */
static void rotation(void)
{
    rotating(); reg(0x20, 0x0020); draw();
    expect("RBG1, parameter B", 3, 10, GREEN);
    expect("RBG1, right part", 20, 10, RED);

    /* coefficients of B at 0x30000, one a line, two words, mode 0 (kx and ky) */
    reg(0xb4, 0x0100); w32(0x40200 + 0x80 + 84, 0xc000u << 16); w32(0x40200 + 0x80 + 88, 0x10000);
    w32(0x30000, 0x00010000); w32(0x30004, 0x80000000u); w32(0x30008, 0x00008000); draw();
    expect("coefficient 1", 10, 0, RED);
    expect("transparent coefficient: the back screen", 10, 1, BLUE);
    expect("coefficient 1/2", 10, 2, GREEN);

    rotating(); reg(0x20, 0x0010); reg(0x2a, 0x1200); reg(0xfc, 2); reg(0xb0, 2); draw();
    expect("RPMD 2 without coefficients: parameter A", 3, 3, RED);
    reg(0xb4, 0x0001); w32(0x40200 + 84, 0xc000u << 16); w32(0x30000, 0x80000000u); draw();
    expect("RPMD 2, A transparent: parameter B", 3, 3, GREEN);
}

/* ST-013 4.1 table 4.2 and ST-058 6.4: TVMR TVM 2/3 read the frame buffer through rotation parameter A;
 * TVM 4 (HDTV) displays each VDP1 dot as a 2x2 block in VDP2 exclusive monitor mode.  TVM 3 is 8bpp on a
 * 512 x 512 plane (rotation 16 is 512 x 256 at 16 bits/pixel). */
static void tvm_rotation_table(unsigned xst, unsigned yst, unsigned dxst, unsigned dyst, unsigned dx, unsigned dy)
{
    const unsigned rbc = (unsigned)(m.state.vdp2_regs[0xbc] << 8 | m.state.vdp2_regs[0xbd]);
    const unsigned rbe = (unsigned)(m.state.vdp2_regs[0xbe] << 8 | m.state.vdp2_regs[0xbf]);
    const unsigned a = (((rbc << 17) | (rbe << 1)) & 0xfff7cu);
    w32(a + 0, xst << 6); w32(a + 4, yst << 6);
    w32(a + 12, dxst << 6); w32(a + 16, dyst << 6);
    w32(a + 20, dx << 6); w32(a + 24, dy << 6);
}

static void tvmr(void)
{
    memset(&m, 0, sizeof m);
    reg(0x00, 0x8000); reg(0xe0, 0x0000); reg(0xf0, 3);
    color(4, 31, 0, 0);
    m.state.vdp1_regs[1] = 2;
    tvm_rotation_table(0, 0, 1024, 0, 0, 1024);
    w16(m.state.framebuffer[1], (10 * 512 + 20) * 2, 4);
    draw();
    if (width != 320 || height != 224) { printf("tvmr rot16 size %ux%u\n", width, height); failures++; }
    expect("rotation 16 readout", 10, 20, RED);
    expect("rotation 16 empty", 20, 10, 0x000000);

    memset(&m, 0, sizeof m);
    reg(0x00, 0x8000); reg(0xe0, 8); reg(0xf0, 3);   /* sprite type 8: 8-bit palette index */
    color(4, 0, 0, 31);
    m.state.vdp1_regs[1] = 3;
    tvm_rotation_table(0, 300 * 1024, 0, 1024, 1024, 0);   /* source y = 300 + output y */
    m.state.framebuffer[1][300 * 512 + 40] = 4;
    draw();
    expect("rotation 8 readout beyond line 255", 40, 0, BLUE);
    expect("rotation 8 empty", 40, 1, 0x000000);

    memset(&m, 0, sizeof m);
    reg(0x00, 0x8006); reg(0xe0, 0x0000); reg(0xf0, 3);
    color(4, 0, 31, 0);
    m.state.vdp1_regs[1] = 4;
    w16(m.state.framebuffer[1], (20 * 512 + 10) * 2, 4);
    draw();
    if (width != 640 || height != 480) { printf("tvmr hdtv size %ux%u\n", width, height); failures++; }
    expect("HDTV 2x2 top left", 20, 40, GREEN);
    expect("HDTV 2x2 top right", 21, 40, GREEN);
    expect("HDTV 2x2 bottom left", 20, 41, GREEN);
    expect("HDTV 2x2 bottom right", 21, 41, GREEN);
    expect("HDTV before block", 19, 40, 0x000000);
}

int main(void)
{
    color_calculation();
    shadows();
    special_functions();
    line_colour_screen();
    mosaic();
    gradation();
    cell_scroll_both();
    rotation();
    tvmr();
    printf("%u failures\n", failures);
    return failures != 0;
}
