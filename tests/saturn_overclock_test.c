/* The VDP1's time budget (Saturn.vdp1_pace, SATURN_OVERCLOCK): the same command list is done in fewer lines. */
#include "saturn.h"
#include "saturn_vdp.h"
#include <stdio.h>
#include <string.h>

static Saturn machine;
static void word(unsigned at, unsigned value) { machine.state.vdp1[at] = (uint8_t)(value >> 8); machine.state.vdp1[at + 1] = (uint8_t)value; }

static unsigned lines(unsigned pace)
{
    memset(&machine, 0, sizeof machine);
    machine.vdp1_pace = pace;
    unsigned at = 0;
    for (unsigned n = 0; n < 200; n++, at += 32) {   /* polygons of 64 x 64 */
        word(at, 4); word(at + 4, 0x00c0); word(at + 6, 0x8000);
        word(at + 12, 0); word(at + 14, 0); word(at + 16, 63); word(at + 18, 0);
        word(at + 20, 63); word(at + 22, 63); word(at + 24, 0); word(at + 26, 63);
    }
    word(at, 0x8000);
    saturn_vdp1_start(&machine);
    unsigned count = 1;
    while (saturn_vdp1_walk(&machine, 263) == 0 && count < 1000000) count++;
    return count;
}

int main(void)
{
    const unsigned console = lines(0), same = lines(100), twice = lines(200);
    const int good = console == same && console > 100 && console < 1000000 && twice * 100 >= console * 45 && twice * 100 <= console * 55;
    printf("%u lines, %u at 100 %%, %u at 200 %%: %s\n", console, same, twice, good ? "good" : "WRONG");
    return !good;
}
