#include "gba_bus.h"
#include <stdio.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(void)
{
    static GbaBus g;
    static const uint8_t bios[16384] = {
        0x02,0x03,0xa0,0xe3, /* mov r0, #0x08000000 */
        0x10,0xff,0x2f,0xe1, /* bx r0 */
        [12] = 0x78,0x56,0x34,0x12 /* pipeline at bx */
    };
    static const uint8_t cart[] = {
        0x09,0x10,0x80,0xe2, /* add r1, r0, #9 */
        0x11,0xff,0x2f,0xe1, /* bx r1 */
        0x2a,0x22,           /* movs r2, #42 */
        0x1a,0x60,           /* str r2, [r3] */
        0x1c,0x68,           /* ldr r4, [r3] */
        0x35,0x68,           /* ldr r5, [r6] */
        0x3c,0x68,           /* ldr r4, [r7] */
        0xcd,0xab,0xef,0xbe  /* pipeline samples */
    };
    CHECK(!gba_init(&g, bios, 1, cart, sizeof cart));
    CHECK(gba_init(&g, bios, sizeof bios, cart, sizeof cart));
    CHECK(gba_step(&g) == A4_NEXT);
    CHECK(gba_step(&g) == A4_REDIRECT && g.cpu.r[15] == 0x08000000);
    CHECK(g.bus_cycles == 16);
    CHECK(gba_step(&g) == A4_NEXT && g.bus_cycles == 22);
    CHECK(gba_step(&g) == A4_REDIRECT && g.bus_cycles == 36);
    CHECK(g.cpu.cpsr & A4_T);
    g.cpu.r[3] = 0x02040000;
    CHECK(gba_step(&g) == A4_NEXT && g.bus_cycles == 39);
    CHECK(gba_step(&g) == A4_NEXT && g.ewram[0] == 42 && g.bus_cycles == 48);
    CHECK(gba_step(&g) == A4_NEXT && g.cpu.r[4] == 42 && g.bus_cycles == 59 && g.internal_cycles == 1);
    uint32_t v = 0;
    CHECK(gba_access(&g, 0, 4, 0, &v) && v == 0x12345678);
    CHECK(gba_access(&g, 0x3fff, 1, 0, &v) && v == 0x12);
    g.cpu.r[6] = 0x4000;
    g.cpu.r[7] = 0;
    CHECK(gba_step(&g) == A4_NEXT && g.cpu.r[5] == 0xabcdabcd);
    CHECK(gba_step(&g) == A4_NEXT && g.cpu.r[4] == 0x12345678);
    CHECK(gba_access(&g, 0x4000, 4, 0, &v) && v == 0xbeefbeef);
    CHECK(gba_access(&g, 0x03000000, 4, A4_WRITE, &v));
    v = 0x89abcdef;
    CHECK(gba_access(&g, 0x03000008, 4, A4_WRITE, &v));
    CHECK(gba_access(&g, 0x03000000, 4, A4_FETCH, &v));
    CHECK(gba_access(&g, 0x10000002, 2, 0, &v) && v == 0x89ab);
    CHECK(gba_access(&g, 0x01000000, 4, 0, &v) && v == 0x89abcdef);
    CHECK(gba_access(&g, 0x05000401, 1, A4_WRITE, &v));
    CHECK(gba_access(&g, 0x05000000, 2, 0, &v) && v == 0xefef);
    CHECK(gba_access(&g, 0x06018000, 1, A4_WRITE, &v));
    CHECK(gba_access(&g, 0x06010000, 2, 0, &v) && !v);
    v = 0x10003;
    CHECK(gba_access(&g, 0x04000000, 4, A4_WRITE, &v));
    CHECK(gba_access(&g, 0x04000002, 2, 0, &v) && v == 1);
    CHECK(gba_access(&g, 0x06018001, 1, A4_WRITE, &v));
    CHECK(gba_access(&g, 0x06030000, 2, 0, &v) && v == 0x101);
    CHECK(gba_access(&g, 0x06014000, 1, A4_WRITE, &v));
    CHECK(gba_access(&g, 0x06014000, 2, 0, &v) && !v);
    v = 0xdeadbeef;
    CHECK(gba_access(&g, 0x070003fc, 4, A4_WRITE, &v));
    v = 0;
    CHECK(gba_access(&g, 0x070003ff, 1, A4_WRITE, &v));
    CHECK(gba_access(&g, 0x070007fc, 4, 0, &v) && v == 0xdeadbeef);
    CHECK(!gba_access(&g, 0x08000014, 4, 0, &v));
    CHECK(gba_access(&g, 0x02000003, 4, 0, &v) && v == 42);
    v = 0xabcdef01;
    CHECK(gba_access(&g, 0x03008000, 4, A4_WRITE, &v));
    CHECK(gba_access(&g, 0x03000002, 2, 0, &v) && v == 0xabcd);
    for (unsigned ws = 0; ws < 3; ++ws) {
        uint32_t a = 0x08000000 + (ws << 25);
        uint64_t before = g.bus_cycles;
        CHECK(gba_access(&g, a, 4, A4_SEQUENTIAL, &v) && v == 0xe2801009);
        CHECK(g.bus_cycles - before == 6 + (2u << ws));
        CHECK(gba_access(&g, a, 4, A4_WRITE, &v));
    }
    v = 0x18;
    CHECK(gba_access(&g, 0x04000204, 1, A4_WRITE, &v));
    uint64_t before = g.bus_cycles;
    CHECK(gba_access(&g, 0x08000000, 4, 0, &v));
    CHECK(g.bus_cycles - before == 5);
    static const uint8_t timing[16384] = {
        0x91,0x02,0x00,0x00, /* muleq r0, r1, r2 (skipped) */
        0x91,0x02,0x00,0xe0, /* mul r0, r1, r2 */
        0x91,0x02,0x83,0xe0, /* umull r0, r3, r1, r2 */
        0x11,0x02,0xa0,0xe1, /* mov r0, r1, lsl r2 */
        0x48,0x43,           /* muls r0, r1 */
        0x88,0x40            /* lsls r0, r1 */
    };
    CHECK(gba_init(&g, timing, sizeof timing, cart, sizeof cart));
    g.cpu.r[1] = 3;
    g.cpu.r[2] = UINT32_MAX;
    CHECK(gba_step(&g) == A4_NEXT && !g.internal_cycles);
    CHECK(gba_step(&g) == A4_NEXT && g.internal_cycles == 1);
    CHECK(gba_step(&g) == A4_NEXT && g.internal_cycles == 6);
    CHECK(gba_step(&g) == A4_NEXT && g.internal_cycles == 7);
    g.cpu.cpsr |= A4_T;
    g.cpu.r[0] = 0x10000;
    CHECK(gba_step(&g) == A4_NEXT && g.internal_cycles == 10);
    CHECK(gba_step(&g) == A4_NEXT && g.internal_cycles == 11);
    CHECK(g.bus_cycles == 6 && g.line_cycle == 17);
    return 0;
}
