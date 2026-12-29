/* Picture, sound, backup memories and BIOS services, each on a known case. */
#include "gba_core.h"
#include <stdio.h>
#include <stdlib.h>

static GbaBus g;
static uint8_t rom[0x1000];
#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); return EXIT_FAILURE; } } while (0)

static void put(uint32_t a, unsigned size, uint32_t v) { gba_access(&g, a, size, A4_WRITE, &v); }
static uint32_t get(uint32_t a, unsigned size)
{
    uint32_t v = 0;
    gba_access(&g, a, size, 0, &v);
    return v;
}
static void start(const char *library)
{
    memset(rom, 0, sizeof rom);
    /* b . */
    rom[0] = 0xfe; rom[1] = 0xff; rom[2] = 0xff; rom[3] = 0xea;
    if (library) memcpy(rom + 0x200, library, strlen(library));
    gba_init(&g, NULL, 0, rom, sizeof rom);
}
static void swi(unsigned n, uint32_t r0, uint32_t r1, uint32_t r2)
{
    g.cpu.r[0] = r0;
    g.cpu.r[1] = r1;
    g.cpu.r[2] = r2;
    g.cpu.r[15] = 0x08000000;
    gba_bios_swi(&g, &g.cpu, n << 16, 0x08000000);
    /* its cost runs apart when a device asks for the processor meanwhile */
    while (g.cpu.r[15] < 0x4000) gba_step(&g);
}

/* Reset-to-SWI costs measured with the firmware on the same bus. */
static int sleep_calls(void)
{
    static const unsigned cases[][4] = {
        /* SWI, r2, sleep mode, ARM cycles to sleep */
        {2, 0x80, 1, 48}, {3, 0, 2, 45}, {0x27, 0x100, 1, 44}, {0x27, 0x80, 2, 44}
    };
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++)
        for (unsigned thumb = 0; thumb < 2; thumb++) {
            const unsigned *c = cases[i];
            start(NULL);
            gba_store(rom, thumb ? 2 : 4, thumb ? 0xdf00 | c[0] : 0xef000000 | (c[0] << 16));
            g.cpu.r[2] = c[1];
            if (thumb) g.cpu.cpsr |= A4_T;
            gba_step(&g);
            CHECK(g.halted == c[2] && (g.attention & GBA_HALT));
            CHECK(g.now == c[3] - 3 * thumb);
            /* Isolate the return cost from time spent asleep. */
            g.halted = 0;
            g.attention &= ~(unsigned)GBA_HALT;
            gba_step(&g);
            CHECK(g.now == c[3] + 33 - 9 * thumb);
            CHECK(g.cpu.r[15] == (thumb ? 0x08000002 : 0x08000004));
            CHECK(!!(g.cpu.cpsr & A4_T) == thumb && g.cpu.r[2] == c[1]);
        }
    return EXIT_SUCCESS;
}

static int services(void)
{
    start(NULL);
    CHECK(g.cpu.r[13] == 0x03007f00 && g.cpu.r[15] == 0x08000000 && (g.cpu.cpsr & 31) == 31);
    swi(6, (uint32_t)-1234, 10, 0);
    CHECK(g.cpu.r[0] == (uint32_t)-123 && g.cpu.r[1] == (uint32_t)-4 && g.cpu.r[3] == 123);
    swi(7, 7, 100, 0);
    CHECK(g.cpu.r[0] == 14 && g.cpu.r[1] == 2);
    swi(8, 0xffffffff, 0, 0);
    CHECK(g.cpu.r[0] == 0xffff);
    swi(8, 99, 0, 0);
    CHECK(g.cpu.r[0] == 9);
    swi(9, 0x4000, 0, 0);
    CHECK(g.cpu.r[0] - 0x1ff0 < 0x20);
    swi(10, 0, 5, 0);
    CHECK(g.cpu.r[0] == 0x4000);
    swi(10, (uint32_t)-5, 0, 0);
    CHECK(g.cpu.r[0] == 0x8000);
    /* "ab" then a copy of ten bytes, two back: byte then halfword output */
    static const uint8_t packed[] = {0x10, 12, 0, 0, 0x20, 'a', 'b', 0x70, 1};
    memcpy(g.ewram, packed, sizeof packed);
    swi(0x11, 0x02000000, 0x02000100, 0);
    CHECK(!memcmp(g.ewram + 0x100, "abababababab", 12));
    swi(0x12, 0x02000000, 0x06000000, 0);
    CHECK(!memcmp(g.vram, "abababababab", 12));
    static const uint8_t runs[] = {0x30, 7, 0, 0, 0x81, 'z', 2, 'x', 'y', 'w'};
    memcpy(g.ewram, runs, sizeof runs);
    swi(0x14, 0x02000000, 0x02000100, 0);
    CHECK(!memcmp(g.ewram + 0x100, "zzzzxyw", 7));
    /* two leaves: 0 is 'A', 1 is 'B' */
    static const uint8_t tree[] = {0x28, 4, 0, 0, 1, 0xc0, 'A', 'B', 0, 0, 0, 0x50};
    memcpy(g.ewram, tree, sizeof tree);
    swi(0x13, 0x02000000, 0x02000100, 0);
    CHECK(!memcmp(g.ewram + 0x100, "ABAB", 4));
    static const uint8_t unpack[] = {1, 0, 1, 4, 1, 0, 0, 0, 0x81};
    memcpy(g.ewram, unpack, sizeof unpack);
    swi(0x10, 0x02000008, 0x02000100, 0x02000000);
    CHECK(gba_load(g.ewram + 0x100, 4) == 0x20000002);
    put(0x02000000, 4, 0x12345678);
    swi(0x0b, 0x02000000, 0x02000200, 1u << 26 | 1u << 24 | 3);
    CHECK(get(0x02000208, 4) == 0x12345678 && !get(0x0200020c, 4));
    /* identity matrix */
    put(0x02000000, 4, 0x01000100);
    put(0x02000004, 4, 0);
    g.cpu.r[3] = 2;
    swi(0x0f, 0x02000000, 0x02000100, 1);
    CHECK(get(0x02000100, 4) == 0x100 && get(0x02000104, 4) == 0x01000000);
    swi(0x25, 0x02000000, 1, 0);        /* MultiBoot without a peer fails */
    CHECK(g.cpu.r[0] == 1);
    CHECK(!g.hle_missing && !g.hle_lost);
    /* VBlankIntrWait: the handler of the program sets the flag. */
    static const uint32_t handler[] = { /* str r1,[r0,#0x200+2]; [03007FF8] |= 1; bx lr */
        0xe3a01001, 0xe2802c02, 0xe1c210b2, 0xe59f2004, 0xe1c210b0, 0xe12fff1e, 0x03007ff8};
    for (unsigned i = 0; i < 7; ++i) gba_store(g.iwram + 0x100 + 4 * i, 4, handler[i]);
    put(0x03007ffc, 4, 0x03000100);
    put(0x04000004, 2, 8);
    put(0x04000200, 2, 1);
    g.cpu.r[15] = 0x08000000;
    uint32_t stack = g.cpu.r[13];
    gba_bios_swi(&g, &g.cpu, 5u << 16, 0x08000000);
    for (unsigned i = 0; i < 200000 && g.cpu.r[15] != 0x08000004; ++i) gba_step(&g);
    CHECK(g.cpu.r[15] == 0x08000004 && g.vcount == 160 && g.cpu.r[13] == stack);
    CHECK((g.cpu.cpsr & 255) == 31 && g.ime == 1 && !g.iwram[0x7ff8]);
    return EXIT_SUCCESS;
}

/* Cycles from the call to the next instruction, from the IWRAM: what the BIOS
   of a console was seen to take. */
static uint32_t took(unsigned n, uint32_t r0, uint32_t r1, uint32_t r2)
{
    gba_store(g.iwram, 4, 0xef000000u | n << 16);
    gba_store(g.iwram + 4, 4, 0xe1a00000);
    g.cpu.r[0] = r0;
    g.cpu.r[1] = r1;
    g.cpu.r[2] = r2;
    g.cpu.r[15] = 0x03000000;
    uint32_t begin = g.now;
    for (unsigned i = 0; i < 1000000 && g.cpu.r[15] != 0x03000004; ++i) gba_step(&g);
    return g.now - begin;
}

static int costs(void)
{
    static const struct { unsigned n; uint32_t r0, r1, r2, cycles; } known[] = {
        {6, 0, 1, 0, 70}, {6, 2, 1, 0, 78}, {6, 255, 1, 0, 161}, {6, 0x80000000, 1, 0, 468},
        {8, 0, 0, 0, 99}, {8, 1, 0, 0, 80}, {8, 15, 0, 0, 150}, {8, 16, 0, 0, 113},
        {10, 100, 0, 0, 74}, {10, 5, 5, 0, 362}, {10, 100, (uint32_t)-30, 0, 344},
        {11, 0x03001000, 0x03002000, 1, 108}, {11, 0x03001000, 0x03002000, 1u << 26 | 4, 135},
        {11, 0, 0x03002000, 4, 85}, {12, 0x03001000, 0x03002000, 8, 117},
        {12, 0x03001000, 0x03002000, 1u << 24 | 8, 117}, {13, 0, 0, 0, 41011},
    };
    start(NULL);
    for (unsigned i = 0; i < sizeof known / sizeof *known; ++i) {
        uint32_t cycles = took(known[i].n, known[i].r0, known[i].r1, known[i].r2);
        if (cycles != known[i].cycles)
            fprintf(stderr, "service %u, line %u: %u cycles, not %u\n", known[i].n, i, cycles, known[i].cycles);
        CHECK(cycles == known[i].cycles);
    }
    return EXIT_SUCCESS;
}

static void flash(uint32_t a, unsigned v) { put(0x0e000000 + a, 1, v); }
static void command(unsigned v) { flash(0x5555, 0xaa); flash(0x2aaa, 0x55); flash(0x5555, v); }

static void serial(uint32_t value, unsigned bits)
{
    while (bits--) put(0x0d000000, 2, value >> bits & 1);
}

static int saves(void)
{
    start("SRAM_V113");
    CHECK(gba_save_size(&g) == 0x8000 && get(0x0e000001, 1) == 255);
    put(0x0e000001, 1, 0x5a);
    CHECK(get(0x0e000001, 1) == 0x5a && g.save_dirty);
    start("FLASH1M_V103");
    CHECK(gba_save_size(&g) == 0x20000);
    command(0x90);
    CHECK(get(0x0e000000, 1) == 0x62 && get(0x0e000001, 1) == 0x13);
    command(0xf0);
    command(0xb0);
    flash(0, 1);
    command(0xa0);
    flash(0x1234, 0x42);
    CHECK(get(0x0e001234, 1) == 0x42 && g.save[0x11234] == 0x42);
    command(0x80);
    flash(0x5555, 0xaa);
    flash(0x2aaa, 0x55);
    flash(0x1000, 0x30);
    CHECK(get(0x0e001234, 1) == 255);
    start("EEPROM_V124");
    g.eeprom_width = 14;
    serial(2, 2);
    serial(5, 14);
    serial(0x01234567, 32);
    serial(0x89abcdef, 32);
    serial(0, 1);
    CHECK(g.save[40] == 0x01 && g.save[47] == 0xef);
    /* the chip answers busy while it stores the block */
    CHECK(!(get(0x0d000000, 2) & 1));
    gba_advance(&g, 110000);
    CHECK(get(0x0d000000, 2) & 1);
    serial(3, 2);
    serial(5, 14);
    serial(0, 1);
    uint64_t v = 0;
    for (unsigned i = 0; i < 68; ++i) v = v << 1 | (get(0x0d000000, 2) & 1);
    CHECK(v == UINT64_C(0x0123456789abcdef));
    return EXIT_SUCCESS;
}

static int picture(void)
{
    start(NULL);
    put(0x05000000, 2, 0x1111);
    put(0x05000002, 2, 0x001f);  /* background colour 1 */
    put(0x05000202, 2, 0x7c00);  /* sprite colour 1 */
    put(0x06004000, 4, 0x00000001);
    put(0x06010020, 4, 0x00000011);
    for (unsigned i = 0; i < 1024; i += 8) put(0x07000000 + i, 2, 0x200);
    put(0x07000000, 4, 0x00000000); /* sprite 0 at the corner, tile 1 */
    put(0x07000004, 2, 0x0001);
    put(0x04000008, 2, 0x0004);  /* tiles at 4000, map at 0 */
    put(0x04000000, 2, 0x1140);
    gba_run_frame(&g);
    CHECK(g.pixels[0][0] == 0x7c00 && g.pixels[0][1] == 0x7c00 && g.pixels[0][2] == 0x1111);
    CHECK(g.pixels[0][8] == 0x001f && g.pixels[8][0] == 0x001f && g.pixels[8][1] == 0x1111);
    /* the clear dots of a later sprite lift the one behind the background */
    put(0x04000008, 2, 0x0005);
    put(0x07000004, 2, 0x0801);
    gba_run_frame(&g);
    CHECK(g.pixels[0][0] == 0x001f && g.pixels[0][1] == 0x7c00);
    put(0x07000008, 4, 0x00000000);
    put(0x0700000c, 2, 0x0003);
    gba_run_frame(&g);
    CHECK(g.pixels[0][0] == 0x7c00 && g.pixels[0][1] == 0x7c00 && g.pixels[0][2] == 0x1111);
    CHECK(g.pixels[8][0] == 0x001f);
    put(0x07000008, 2, 0x200);
    put(0x07000004, 2, 0x0001);
    put(0x04000008, 2, 0x0004);
    /* half of the sprite, half of what is behind it */
    put(0x04000050, 2, 0x2150);
    put(0x04000052, 2, 0x0808);
    gba_run_frame(&g);
    CHECK(g.pixels[0][0] == 0x3c0f);
    /* a window that hides the sprite from the second pixel */
    put(0x04000000, 2, 0x3140);
    put(0x04000040, 2, 0x01f0);
    put(0x04000044, 2, 0x00a0);
    put(0x04000048, 2, 0x0001);
    put(0x0400004a, 2, 0x0011);
    gba_run_frame(&g);
    gba_run_frame(&g);
    CHECK(g.pixels[0][0] == 0x7c00 && g.pixels[0][1] == 0x1111);
    /* bitmap, then a doubled one */
    put(0x04000000, 2, 0x0403);
    put(0x06000000 + 2 * (240 * 3 + 5), 2, 0x7fff);
    gba_run_frame(&g);
    CHECK(g.pixels[3][5] == 0x7fff && !g.pixels[3][6]);
    put(0x04000020, 2, 0x80);
    put(0x04000026, 2, 0x80);
    gba_run_frame(&g);
    CHECK(g.pixels[6][10] == 0x7fff && g.pixels[7][11] == 0x7fff && !g.pixels[3][5]);
    return EXIT_SUCCESS;
}

/* A transfer longer than a frame hides no end of frame from the caller. */
static int long_transfer(void)
{
    start(NULL);
    gba_run_frame(&g);
    uint64_t before = g.frames;
    put(0x040000d4, 4, 0x02000000);
    put(0x040000d8, 4, 0x02000000);
    put(0x040000dc, 4, 0x84000000); /* 65536 words, twelve cycles each */
    get(0x02000000, 4);
    CHECK(g.frames >= before + 2);
    for (uint64_t given = before; given < g.frames; ++given) {
        uint64_t steps = g.steps;
        gba_run_frame(&g);
        CHECK(g.steps == steps);
    }
    CHECK(!g.frames_due && !(g.attention & GBA_VBLANK));
    return EXIT_SUCCESS;
}

static int sound(void)
{
    start(NULL);
    gba_run_frame(&g);
    g.audio.count = 0;
    put(0x04000084, 2, 0x80);
    put(0x04000080, 2, 0x1177);
    put(0x04000082, 2, 2);
    put(0x04000062, 2, 0xf080);
    put(0x04000064, 2, 0x8000 | (2048 - 128)); /* 1024 Hz: 32 samples */
    gba_run_frame(&g);
    gba_audio_sync(&g);
    CHECK(g.audio.count > 540 && g.audio.count < 560 && (get(0x04000084, 2) & 15) == 1);
    unsigned edges = 0;
    for (unsigned i = 1; i < g.audio.count; ++i)
        edges += (g.audio.out[i][0] > 0) != (g.audio.out[i - 1][0] > 0);
    CHECK(edges >= 32 && edges <= 36);
    CHECK(g.audio.out[100][0] == g.audio.out[100][1]);
    return EXIT_SUCCESS;
}

int main(void)
{
    return costs() || sleep_calls() || services() || saves() || picture() || long_transfer() || sound();
}
