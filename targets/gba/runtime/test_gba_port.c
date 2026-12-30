/* True-port clock: immediate DMA with no time passing between two set-ups. */
#include "gba_bus.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static GbaBus g;
static uint8_t bios[16384], rom[4];

static void put(unsigned offset, uint32_t data)
{
    CHECK(gba_access(&g, 0x04000000 + offset, 4, A4_WRITE, &data));
}

int main(void)
{
    CHECK(gba_init(&g, bios, sizeof bios, rom, sizeof rom));
    g.ewram[0] = 17;
    g.ewram[4] = 31;
    for (unsigned i = 0; i < 2; ++i) { /* the second reuses channel 3 */
        put(0xd4, 0x02000000 + 4 * i);
        put(0xd8, 0x03000000 + 4 * i);
        put(0xdc, 0x84000001);
    }
    CHECK(g.iwram[0] == 17 && g.iwram[4] == 31);
    return 0;
}
