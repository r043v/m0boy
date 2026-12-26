/* VDP1 double interlace drawing (FBCR DIE/DIL): the lines of one field only, in a frame buffer of half the height. */
#include "saturn.h"
#include "saturn_vdp.h"
#include <stdio.h>
#include <string.h>

static Saturn machine;
static void word(unsigned at, unsigned value) { machine.state.vdp1[at] = (uint8_t)(value >> 8); machine.state.vdp1[at + 1] = (uint8_t)value; }

/* A polygon over the lines 1..100: the frame buffer rows it fills. */
static int draws(unsigned fbcr, unsigned first, unsigned last)
{
    memset(&machine, 0, sizeof machine);
    machine.state.vdp1_regs[3] = (uint8_t)fbcr;
    word(0, 9); word(20, 319); word(22, 447);                              /* system clip */
    word(32, 4); word(36, 0x00c0); word(38, 0x801f);                       /* polygon */
    word(44, 0); word(46, 1); word(48, 63); word(50, 1);
    word(52, 63); word(54, 100); word(56, 0); word(58, 100);
    word(64, 0x8000);
    saturn_vdp1_start(&machine);
    for (unsigned n = 0; n < 100000 && saturn_vdp1_walk(&machine, 263) == 0; n++) {}
    const uint8_t *fb = (const uint8_t *)machine.state.framebuffer[machine.state.vdp1_draw_fb];
    for (unsigned y = 0; y < 256; y++) {
        const int lit = fb[(y * 512 + 8) * 2] == 0x80;
        if (lit != (y >= first && y <= last)) { printf("FBCR %02x: row %u %s\n", fbcr, y, lit ? "drawn" : "missing"); return 0; }
    }
    return 1;
}

int main(void)
{
    const int good = draws(0, 1, 100) & draws(8, 1, 50) & draws(12, 0, 49);
    printf("%s\n", good ? "good" : "WRONG");
    return !good;
}
