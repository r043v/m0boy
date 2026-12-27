#include "gba_aot_code.h"
#include <stdio.h>
#include <stdlib.h>

#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static GbaBus g;
static uint8_t bios[16384], rom[64];

static void reset(void)
{
    REQUIRE(gba_init(&g, bios, sizeof bios, rom, sizeof rom));
}

static uint32_t read_fixed(uint32_t address, unsigned size)
{
    uint32_t value = 0;
    REQUIRE(gba_fixed_access(&g, address, size, 0, &value));
    return value;
}

static void write_fixed(uint32_t address, unsigned size, uint32_t value)
{
    REQUIRE(gba_fixed_access(&g, address, size, A4_WRITE, &value));
}

static void test_memory(void)
{
    reset();
    uint32_t before = g.now;
    write_fixed(0x02000100, 4, 0x11223344);
    REQUIRE(g.now - before == 6 && read_fixed(0x02040100, 4) == 0x11223344);
    before = g.now;
    write_fixed(0x03000100, 4, 0x55667788);
    REQUIRE(g.now - before == 1 && read_fixed(0x03008100, 4) == 0x55667788);
    write_fixed(0x03000200, 2, 0xa1b2);
    REQUIRE(read_fixed(0x03008200, 2) == 0xa1b2);
    write_fixed(0x03000300, 1, 0xc3);
    REQUIRE(read_fixed(0x03008300, 1) == 0xc3);

    reset();
    write_fixed(0x05000002, 2, 0x1234);
    REQUIRE(read_fixed(0x05000402, 2) == 0x1234);
    write_fixed(0x05000003, 1, 0xaa);
    REQUIRE(read_fixed(0x05000402, 1) == 0xaa && read_fixed(0x05000403, 1) == 0xaa);
    g.oam[2] = 0x11;
    g.oam[3] = 0x22;
    write_fixed(0x07000003, 1, 0x55);
    REQUIRE(g.oam[2] == 0x11 && g.oam[3] == 0x22 && read_fixed(0x07000002, 2) == 0x2211);

    /* In bitmap modes 0x18000..0x1ffff is an empty hole; otherwise it wraps. */
    g.dispcnt = 3;
    g.vram[0x10000] = 0x66;
    REQUIRE(read_fixed(0x06018000, 1) == 0 && read_fixed(0x06000000, 1) == 0);
    write_fixed(0x06018000, 1, 0x77);
    REQUIRE(g.vram[0x10000] == 0x66);
    g.dispcnt = 0;
    REQUIRE(read_fixed(0x06018000, 1) == 0x66);
    write_fixed(0x06018000, 1, 0x78); /* upper VRAM drops byte writes */
    REQUIRE(g.vram[0x10000] == 0x66);
    write_fixed(0x06018000, 2, 0x1234);
    REQUIRE(g.vram[0x10000] == 0x34 && g.vram[0x10001] == 0x12);
}

static void test_io(void)
{
    reset();
    write_fixed(0x04000000, 2, 0x0403);
    REQUIRE(read_fixed(0x04000000, 2) == 0x0403);
    write_fixed(0x04000132, 2, 0x4003);
    gba_keys(&g, 2);
    REQUIRE(read_fixed(0x04000130, 2) == 1021);
    g.pending = 0x1234;
    write_fixed(0x04000202, 2, 0x0004);
    REQUIRE(g.pending == 0x1230);
    write_fixed(0x04000200, 2, 0x0001);
    write_fixed(0x04000208, 2, 1);
    REQUIRE(g.ie == 1 && g.ime == 1 && read_fixed(0x04000208, 2) == 1);
    REQUIRE(read_fixed(0x04000304, 2) == read_fixed(0x04000306, 2));
    g.pending = 0x0040;
    write_fixed(0x04000202, 1, 0x40);
    REQUIRE(g.pending == 0);
}

static void test_dma(void)
{
    /* Immediate DMA3 with completion IRQ. */
    reset();
    g.ewram[0] = 17;
    g.ewram[4] = 31;
    write_fixed(0x040000b0, 4, 0x02000000);
    write_fixed(0x040000b4, 4, 0x03000000);
    write_fixed(0x040000b8, 4, 0xc4000002); /* enable, IRQ, 32-bit, count 2 */
    REQUIRE(!g.iwram[0]);
    gba_lcd_advance(&g, 2);
    REQUIRE(g.iwram[0] == 17 && g.iwram[4] == 31);
    REQUIRE(g.pending & 256u);
    REQUIRE(!(read_fixed(0x040000ba, 2) & 0x8000));

    /* Deferred HBlank DMA0, source incrementing to a fixed destination. */
    reset();
    g.ewram[0] = 99;
    g.ewram[2] = 42;
    write_fixed(0x040000b0, 4, 0x02000000);
    write_fixed(0x040000b4, 4, 0x03000000);
    write_fixed(0x040000b8, 4, 0xa2600001); /* enable, HBlank, repeat */
    REQUIRE(!g.iwram[0]);
    gba_lcd_advance(&g, 1010 - gba_line_cycle(&g));
    REQUIRE(g.iwram[0] == 99);
    gba_lcd_advance(&g, 1232);
    REQUIRE(g.iwram[0] == 42 && !g.iwram[2]);

    /* Deferred VBlank DMA3. */
    reset();
    g.ewram[0] = 55;
    write_fixed(0x040000d4, 4, 0x02000000);
    write_fixed(0x040000d8, 4, 0x03000000);
    write_fixed(0x040000dc, 4, 0x90000001); /* enable, VBlank, 16-bit, count 1 */
    gba_lcd_advance(&g, 160 * 1232 + 2 - g.now);
    REQUIRE(!g.iwram[0]);
    gba_lcd_advance(&g, 1);
    REQUIRE(g.iwram[0] == 55);
}

static void test_rom(void)
{
    rom[0] = 0x78; rom[1] = 0x56; rom[2] = 0x34; rom[3] = 0x12;
    reset();
    REQUIRE(read_fixed(0x08000000, 4) == 0x12345678);
    uint32_t value = 0;
    REQUIRE(gba_access(&g, 0x08000000, 2, 0, &value) && value == 0x5678);
    REQUIRE(read_fixed(0x08000002, 2) == 0x1234);
}

int main(void)
{
    test_memory();
    test_io();
    test_dma();
    test_rom();
    return 0;
}
