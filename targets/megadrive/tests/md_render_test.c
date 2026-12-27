/* The word-at-a-time VDP line renderer against the per-pixel one
 * (md_full_video.c built a second time with MD_VIDEO_SWAR=0), on random
 * VRAM, VSRAM, registers and sprite lists. */
#include "md_full.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void md_scalar_render_line(const MdFull *m, unsigned y, uint32_t *row);

static unsigned seed = 7;
static unsigned rnd(unsigned n)
{
    seed = seed * 1664525u + 1013904223u;
    return (unsigned)(((uint64_t)(seed >> 8) * n) >> 24);
}
static MdFull m;

int main(void)
{
    static uint32_t want[320], got[320];
    enum { ROUNDS = 600 };
    for (unsigned i = 0; i < 64; i++) m.cram_argb[i] = 0xff000000u | i;
    for (unsigned round = 0; round < ROUNDS; round++) {
        for (unsigned i = 0; i < 24; i++) m.vdp_reg[i] = (uint16_t)rnd(256);
        if (rnd(16)) m.vdp_reg[1] |= 0x40;
        m.frames = round >> 1; /* both fields of interlace mode 2 */
        if (rnd(2)) m.vdp_reg[11] &= (uint16_t)~3u;
        for (unsigned i = 0; i < 65536; i++) m.vram[i] = (uint8_t)(rnd(3) ? rnd(256) : 0);
        for (unsigned i = 0; i < 80; i++) m.vsram[i] = (uint8_t)rnd(256);
        if (round & 1) { /* many linked sprites on and around the screen */
            const unsigned base = (m.vdp_reg[5] & 0x7eu) << 9;
            for (unsigned i = 0; i < 80; i++) {
                const unsigned sy = 100 + rnd(260), sx = rnd(8) ? rnd(512) : 0;
                const uint8_t e[8] = { (uint8_t)(sy >> 8), (uint8_t)sy, (uint8_t)rnd(16),
                                       (uint8_t)(rnd(10) ? i + 1 : rnd(80)), (uint8_t)rnd(256), (uint8_t)rnd(256),
                                       (uint8_t)(sx >> 8), (uint8_t)sx };
                for (unsigned k = 0; k < 8; k++) m.vram[(base + i * 8 + k) & 0xffffu] = e[k];
            }
        }
        for (unsigned y = 0; y < 224; y++) {
            md_scalar_render_line(&m, y, want);
            md_full_render_line(&m, y, got);
            if (memcmp(want, got, sizeof want)) {
                unsigned x = 0;
                while (want[x] == got[x]) x++;
                fprintf(stderr, "round %u line %u x %u: %08x, per pixel %08x\n", round, y, x, got[x], want[x]);
                return 1;
            }
        }
    }
    printf("%u random Mega Drive scenes identical\n", (unsigned)ROUNDS);
    return 0;
}
