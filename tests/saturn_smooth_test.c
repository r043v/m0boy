/* The picture between two frames (saturn_smooth.h): shapes found again, joined corners, scrolls around their field. */
#include "../targets/saturn/video/saturn_smooth.h"
#include <stdio.h>

static Smooth m;
static unsigned wrong;

static void quad(uint32_t *w, unsigned texture, int x, int y, int size)
{
    const int px[4] = { x, x + size, x + size, x }, py[4] = { y, y, y + size, y + size };
    memset(w, 0, SATURN_VDP1_SHAPE_WORDS * 4);
    for (unsigned c = 0; c < 4; c++) w[c] = (uint16_t)px[c] | (uint32_t)(uint16_t)py[c] << 16;
    w[6] = texture;
}

static void corner(const char *what, uint32_t word, int x, int y)
{
    if ((int16_t)word == x && (int16_t)(word >> 16) == y) return;
    printf("%s: %d,%d instead of %d,%d\n", what, (int16_t)word, (int16_t)(word >> 16), x, y);
    wrong++;
}

static SmoothScreen screen;

static void scroll(unsigned from, unsigned to, unsigned half, unsigned stays)
{
    static uint8_t lines[256][0x120];
    memset(&screen, 0, sizeof screen);
    for (unsigned n = 0; n <= stays + 1; n++) {
        const unsigned x = n < stays ? from : to, wanted = n == stays ? half : x;
        for (unsigned y = 0; y < 256; y++) { lines[y][0x90] = (uint8_t)(x >> 8); lines[y][0x91] = (uint8_t)x; }
        smooth_lines(&screen, lines, 1);
        const unsigned shown = screen.mixed[100][0x90] << 8 | screen.mixed[100][0x91];
        if (n && shown != wanted) { printf("scroll %u to %u, frame %u: %u instead of %u\n", from, to, n, shown, wanted); wrong++; }
    }
}

static void rotation(uint32_t from, uint32_t to, uint32_t half)
{
    uint8_t table[SMOOTH_TABLE] = {0};
    memset(&screen, 0, sizeof screen);
    smooth_put32(table + 0x44, from);
    for (unsigned n = 0; n < 3; n++) smooth_rotation(&screen, table, 0);
    smooth_put32(table + 0x44, to);
    smooth_rotation(&screen, table, 0);
    const uint32_t shown = smooth_get32(screen.table_mixed + 0x44);
    if (shown != half) { printf("rotation %x to %x: %x instead of %x\n", from, to, shown, half); wrong++; }
}

int main(void)
{
    uint32_t list[4][SATURN_VDP1_SHAPE_WORDS];
    smooth_open(&m);
    smooth_begin(&m, 0);
    quad(list[0], 1, 0, 0, 32); quad(list[1], 1, 32, 0, 32); quad(list[2], 2, 200, 100, 8);
    smooth_shapes(&m, list, 3);
    corner("first frame", list[1][0], 32, 0);
    /* 10 to the right, 4 down, in another order; a new face joined to the second one, and a sprite that jumps */
    smooth_begin(&m, 1);
    quad(list[0], 1, 42, 4, 32); quad(list[1], 1, 10, 4, 32); quad(list[2], 3, 74, 4, 32); quad(list[3], 2, 20, 20, 8);
    smooth_shapes(&m, list, 4);
    corner("second face", list[0][0], 37, 2);
    corner("first face", list[1][0], 5, 2);
    corner("its bounds", list[1][13], 5, 2);
    corner("new face, joined", list[2][0], 69, 2);
    corner("new face, free corner", list[2][1], 101, 2);   /* with the rest of its face */
    corner("jump", list[3][0], 20, 20);
    /* 30 more than half the pitch: only the way they were going tells the two faces apart */
    smooth_begin(&m, 0);
    quad(list[0], 1, 30, 8, 32); quad(list[1], 1, 62, 8, 32);
    smooth_shapes(&m, list, 2);
    corner("fast, first face", list[0][0], 20, 6);
    corner("fast, second face", list[1][0], 52, 6);
    /* a face seen from its back is another one, however near: it stays where it is */
    smooth_begin(&m, 1);
    quad(list[0], 5, 0, 0, 32);
    smooth_shapes(&m, list, 1);
    smooth_begin(&m, 0);
    quad(list[0], 5, 6, 0, 32);
    const uint32_t swap[2] = { list[0][0], list[0][3] };
    list[0][0] = list[0][1]; list[0][1] = swap[0]; list[0][3] = list[0][2]; list[0][2] = swap[1];
    smooth_shapes(&m, list, 1);
    corner("turned over", list[0][1], 6, 0);
    scroll(10, 20, 15, 3); scroll(2046, 4, 1, 3); scroll(4, 2046, 1, 3); scroll(0, 1000, 1000, 3);
    scroll(10, 20, 20, 1);                          /* it moves every frame */
    rotation(0x03aa0000, 0x03ac0000, 0x03ab0000); rotation(0, 0x01000000, 0x01000000);
    {   /* Gouraud: a face seen again gets the colours half way, each component on its own; a new one keeps its own */
        static Smooth g;
        uint32_t face[1][SATURN_VDP1_SHAPE_WORDS];
        smooth_open(&g);
        for (unsigned frame = 0; frame < 2; frame++) {
            quad(face[0], 7, 10 + (int)frame * 2, 10, 16);
            face[0][4] = 4u << 16;
            face[0][8] = face[0][9] = frame ? (31u | 10u << 5 | 0u << 10) * 0x10001u : (1u | 20u << 5 | 31u << 10) * 0x10001u;
            smooth_begin(&g, frame & 1);
            smooth_shapes(&g, face, 1);
            const uint32_t wanted = frame ? (16u | 15u << 5 | 15u << 10) * 0x10001u : (1u | 20u << 5 | 31u << 10) * 0x10001u;
            if (face[0][8] != wanted || face[0][9] != wanted) { printf("gouraud, frame %u: %08x instead of %08x\n", frame, face[0][8], wanted); wrong++; }
        }
    }
    {   /* a fade is shown half way, a cycle and a colour that changes every frame are not mixed */
        static SmoothScreen p;
        static uint8_t cram[0x1000];
        const unsigned frames[4][3] = { { 0x0008, 0x001f, 0x0001 }, { 0x0008, 0x001f, 0x0002 }, { 0x0008, 0x001f, 0x0003 }, { 0x000c, 0x7c00, 0x0004 } };
        const unsigned shown[3] = { 0x000a, 0x7c00, 0x0004 };
        for (unsigned f = 0; f < 4; f++) {
            for (unsigned i = 0; i < 3; i++) { cram[2 * i] = (uint8_t)(frames[f][i] >> 8); cram[2 * i + 1] = (uint8_t)frames[f][i]; }
            smooth_palette(&p, cram, 1, f > 0);
        }
        for (unsigned i = 0; i < 3; i++) {
            const unsigned got = (unsigned)(p.cram_mixed[2 * i] << 8 | p.cram_mixed[2 * i + 1]);
            if (got != shown[i]) { printf("palette %u: %04x instead of %04x\n", i, got, shown[i]); wrong++; }
        }
    }
    printf("%u wrong\n", wrong);
    return wrong != 0;
}
