#include "gba_bus.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static GbaBus g;
static uint8_t bios[16384], rom[4];

static void put(unsigned offset, unsigned size, uint32_t data)
{
    CHECK(gba_access(&g, 0x04000000 + offset, size, A4_WRITE, &data));
}

static unsigned get(unsigned offset)
{
    uint32_t data = 0;
    CHECK(gba_access(&g, 0x04000000 + offset, 2, 0, &data));
    return data;
}

static void reset(void)
{
    CHECK(gba_init(&g, bios, sizeof bios, rom, sizeof rom));
}

int main(void)
{
    reset();
    for (unsigned i = 3; i; --i) put(0x100 + 4*i, 4, 0xc4fffe);
    put(0x100, 4, 0xc0fffe);
    gba_lcd_advance(&g, 17);
    CHECK((g.pending & 120) == 120);
    CHECK(get(0x10c) == 0xfffe);
    reset();
    put(0x100, 4, 0x81abcd);
    gba_lcd_advance(&g, 62);
    CHECK(get(0x100) == 0xabcd);
    CHECK(get(0x100) == 0xabce);
    for (unsigned i = 0; i < 4; ++i) {
        reset();
        unsigned base = 0xb0 + 12*i;
        g.ewram[0] = 17;
        g.ewram[4] = 31;
        put(base, 4, 0x02000000);
        put(base+4, 4, 0x03000000);
        put(base+8, 4, 0xc4000002);
        CHECK(!g.iwram[0]); /* the bus is taken two cycles later */
        gba_lcd_advance(&g, 2);
        CHECK(g.iwram[0] == 17 && g.iwram[4] == 31);
        CHECK((g.pending & (256u << i)) && !(get(base+10) & 0x8000));
    }
    reset();
    g.ewram[0] = 99;
    g.ewram[2] = 42;
    put(0xb0, 4, 0x02000000);
    put(0xb4, 4, 0x03000000);
    put(0xb8, 4, 0xa2600001);
    CHECK(!g.iwram[0]);
    gba_lcd_advance(&g, 1010 - gba_line_cycle(&g));
    CHECK(g.iwram[0] == 99);
    gba_lcd_advance(&g, 1232);
    CHECK(g.iwram[0] == 42);
    reset();
    g.ewram[0] = 55;
    put(0xd4, 4, 0x02000000);
    put(0xd8, 4, 0x03000000);
    put(0xdc, 4, 0x90000001);
    gba_lcd_advance(&g, 160*1232 + 2 - g.now);
    CHECK(!g.iwram[0]);
    gba_lcd_advance(&g, 1);
    CHECK(g.iwram[0] == 55);
    reset();
    put(0x132, 2, 0xc003);
    put(0x200, 2, 0x1000);
    put(0x301, 1, 0);
    gba_keys(&g, 1);
    CHECK(get(0x130) == 1022);
    gba_step(&g);
    CHECK(g.halted && !g.cpu.r[15]);
    gba_keys(&g, 3);
    CHECK(g.pending & 0x1000);
    gba_step(&g);
    CHECK(!g.halted && g.cpu.r[15] == 4);
    for (unsigned mode = 3; mode <= 5; ++mode) {
        reset();
        put(0, 2, 0x410 | mode);
        g.vram[0] = 3;
        g.vram[0xa000] = 5;
        g.palette[10] = 4;
        gba_lcd_advance(&g, 1007);
        CHECK(g.pixels[0][0] == mode);
    }
    return 0;
}
