/* Random VDP1 quads drawn three ways: the loop that handles any row, the rows drawn directly (whole, cut by the clip,
 * shrunk, meshed), and the time alone without a frame buffer.  Same pixels, same cost. */
#include "saturn_vdp.c"

enum { GUARD = 4096, SIZE = 512 * 256 * 2 };
static uint8_t loop_fb[GUARD * 2 + SIZE], row_fb[GUARD * 2 + SIZE], vram[VRAM_MASK + 17];
static uint32_t seed = 0x2545f491u;
static int rnd(int n) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return (int)((seed >> 4) % (uint32_t)n); }

static void memory(int kind)   /* noise, 4-bit then 8-bit pictures with rare end codes, RGB */
{
    for (unsigned i = 0; i < sizeof vram; i++)
        vram[i] = (uint8_t)(kind == 0 ? rnd(256) : kind == 1 ? (rnd(20) ? rnd(256) & 0x77 : 0xff) :
                            kind == 2 ? (rnd(40) ? 0x11 * (1 + rnd(14)) : 0xff) : rnd(3) ? 0x80 | rnd(256) : 0);
    for (unsigned i = 0; i < sizeof loop_fb; i++) loop_fb[i] = row_fb[i] = (uint8_t)rnd(256);
}

int main(void)
{
    static const int sizes[4] = {20, 120, 500, 1400};
    v1_probe_init();
    for (int round = 0; round < 24000; round++) {
        if (round % 2000 == 0) memory(round / 2000 % 4);
        const int size = sizes[rnd(4)], ox = rnd(700) - 150, oy = rnd(500) - 120;
        int p[8];
        for (int k = 0; k < 4; k++) { p[k * 2] = ox + rnd(size) - size / 2; p[k * 2 + 1] = oy + rnd(size) - size / 2; }
        if (!rnd(3)) { p[1] = p[3] = oy; p[5] = p[7] = oy + rnd(size); p[6] = p[0]; p[4] = p[2]; }   /* a sprite */
        unsigned pmod = (unsigned)rnd(0x2000);
        if (rnd(3)) pmod &= ~0x100u;
        if (rnd(2)) pmod &= ~0x400u;
        if (!rnd(3)) pmod = (pmod & ~7u) | 4u;
        if (!rnd(6)) pmod |= 0x8000u;                                 /* MSB ON */
        const unsigned ctrl = (unsigned)rnd(64), colr = (unsigned)rnd(65536), src = (unsigned)rnd(0x8000) << 3,
                       tw = 8u * (unsigned)(1 + rnd(63)), th = 1u + (unsigned)rnd(255), grda = (unsigned)rnd(65536) << 3;
        const int textured = rnd(5) != 0;
        V1 v[3];
        memset(v, 0, sizeof v);
        v[0].vram = vram; v[0].eos = (unsigned)rnd(2);
        v[0].sys_x = rnd(3) ? 319 : rnd(700); v[0].sys_y = rnd(3) ? 223 : rnd(400);
        v[0].usr_x0 = rnd(300); v[0].usr_y0 = rnd(200);
        v[0].usr_x1 = v[0].usr_x0 + rnd(300) - 10; v[0].usr_y1 = v[0].usr_y0 + rnd(200) - 10;
        v[1] = v[2] = v[0];
        v[0].fb = loop_fb + GUARD; v[1].fb = row_fb + GUARD;
        for (int way = 0; way < 3; way++) {
            v1_probe_n = way == 0; v1_probe_x[0] = -1;   /* a watched pixel, never drawn: every row goes through the loop */
            v1_quad(&v[way], p, ctrl, pmod, colr, src, tw, th, textured, grda);
        }
        if (v[0].cost != v[1].cost || v[0].cost != v[2].cost || v[0].drawn != v[1].drawn ||
            (round % 16 == 15 && memcmp(loop_fb, row_fb, sizeof row_fb))) {
            printf("round %d: cost %u %u %u, drawn %lu %lu, pmod %04x\n", round, v[0].cost, v[1].cost, v[2].cost, v[0].drawn, v[1].drawn, pmod);
            return 1;
        }
    }
    if (memcmp(loop_fb, row_fb, sizeof row_fb)) return 1;
    /* TVMR 8 bits a pixel: one byte a dot in lines of 1024, beyond the 512th column too, and nothing else touched */
    memset(row_fb, 0, sizeof row_fb);
    V1 v;
    memset(&v, 0, sizeof v);
    v.vram = vram; v.fb = row_fb + GUARD; v.bits8 = 1;
    v.sys_x = 703; v.sys_y = 255;
    const int box[8] = {600, 5, 610, 5, 610, 8, 600, 8};
    v1_probe_n = 0;
    v1_quad(&v, box, 0, 0, 0x12ab, 0, 8, 1, 0, 0);
    for (unsigned at = 0; at < sizeof row_fb; at++) {
        const unsigned x = (at - GUARD) % 1024u, y = (at - GUARD) / 1024u;
        const int inside = at >= GUARD && x >= 600 && x <= 610 && y >= 5 && y <= 8;
        if (row_fb[at] != (inside ? 0xab : 0)) { printf("8 bits: byte %u is %02x\n", at, row_fb[at]); return 1; }
    }
    return 0;
}
