#include "gba_bus.h"
#include <stdio.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(void)
{
    static GbaBus g;
    static const uint8_t bios[16384] = {
        0x02,0x03,0xa0,0xe3, /* mov r0, #0x08000000 */
        0x10,0xff,0x2f,0xe1  /* bx r0 */
    };
    static const uint8_t cart[] = {
        0x09,0x10,0x80,0xe2, /* add r1, r0, #9 */
        0x11,0xff,0x2f,0xe1, /* bx r1 */
        0x2a,0x22,           /* movs r2, #42 */
        0x1a,0x60,           /* str r2, [r3] */
        0x1c,0x68            /* ldr r4, [r3] */
    };
    CHECK(!gba_init(&g, bios, 1, cart, sizeof cart));
    CHECK(gba_init(&g, bios, sizeof bios, cart, sizeof cart));
    CHECK(gba_step(&g) == A4_NEXT);
    CHECK(gba_step(&g) == A4_REDIRECT && g.cpu.r[15] == 0x08000000);
    CHECK(g.bus_cycles == 2);
    CHECK(gba_step(&g) == A4_NEXT && g.bus_cycles == 10);
    CHECK(gba_step(&g) == A4_REDIRECT && g.bus_cycles == 16);
    CHECK(g.cpu.cpsr & A4_T);
    g.cpu.r[3] = 0x02040000;
    CHECK(gba_step(&g) == A4_NEXT && g.bus_cycles == 21);
    CHECK(gba_step(&g) == A4_NEXT && g.ewram[0] == 42 && g.bus_cycles == 30);
    CHECK(gba_step(&g) == A4_NEXT && g.cpu.r[4] == 42 && g.bus_cycles == 41);
    uint32_t v = 0;
    CHECK(!gba_access(&g, 0, 4, 0, &v));
    CHECK(!gba_access(&g, 0x0800000c, 4, 0, &v));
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
    return 0;
}
