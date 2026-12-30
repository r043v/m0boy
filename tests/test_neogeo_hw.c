/* Neo Geo hardware behaviour, written from the NeoGeo Development Wiki
 * (Z80 port map, Palettes). */
#include "neogeo.h"
#include <stdio.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "failed: line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

/* Z80 ports are decoded on address bits 2-3 (bits 2-4 for the NMI switch), so
 * every one of them has mirrors. */
static int sound_ports(void)
{
    static const uint8_t blank[0x20000] = {0};
    static uint8_t m1[0x20000];
    static const uint8_t code[] = {
        0xf3,                   /* di */
        0x31, 0x00, 0x00,       /* ld sp,0 */
        0x3e, 0x08, 0xd3, 0xc4, /* YM address, port C4 = 04 */
        0x06, 0x40,             /* ld b,40: a short wait */
        0x10, 0xfe,             /* djnz $ */
        0x3e, 0x0f, 0xd3, 0xc5, /* YM data, port C5 = 05 */
        0xd3, 0x09,             /* NMI on, port 09 = 08 */
        0x3e, 0x77, 0xd3, 0xcc, /* reply, port CC = 0C */
        0x76                    /* halt */
    };
    memcpy(m1, code, sizeof code);
    m1[0x66] = 0xdb; m1[0x67] = 0xc0;                   /* in a,($c0): the command, port 00 */
    m1[0x68] = 0x32; m1[0x69] = 0x00; m1[0x6a] = 0xf8;  /* ld ($f800),a */
    m1[0x6b] = 0xd3; m1[0x6c] = 0x19;                   /* NMI off, port 19 = 18 */
    m1[0x6d] = 0x76;
    NgRom stub = {blank, sizeof blank};
    NgRoms roms = {.p = stub, .bios = stub, .m = {m1, sizeof m1}};
    NgMachine *m = ng_create(&roms);
    CHECK(m);
    NgState *s = ng_state(m);
    ng_frame(m);
    CHECK(s->audio.regs[0][8] == 0x0f);
    CHECK(s->sound_reply == 0x77);
    CHECK(s->nmi_enable == 1);
    ng_poke(m, 0x320000, 0x42);
    ng_frame(m);
    ng_frame(m);
    CHECK(s->zram[0] == 0x42);
    CHECK(s->sound_pending == 0);
    CHECK(s->nmi_enable == 0);
    ng_destroy(m);
    return 0;
}

/* The palette RAM has a single write enable: a byte write stores the byte in
 * both halves of the word. */
static int palette_bytes(void)
{
    static const uint8_t blank[0x20000] = {0};
    NgRom stub = {blank, sizeof blank};
    NgRoms roms = {.p = stub, .bios = stub, .m = stub};
    NgMachine *m = ng_create(&roms);
    CHECK(m);
    NgState *s = ng_state(m);
    ng_poke(m, 0x400002, 0x12);
    CHECK(s->palette[0][1] == 0x1212);
    ng_poke(m, 0x400005, 0x34);
    CHECK(s->palette[0][2] == 0x3434);
    ng_destroy(m);
    return 0;
}

int main(int argc, char **argv)
{
    static const struct { const char *name; int (*run)(void); } tests[] = {
        {"ports", sound_ports}, {"palette", palette_bytes}
    };
    int failed = 0;
    for (unsigned i = 0; i < sizeof tests / sizeof tests[0]; ++i)
        if (argc < 2 || !strcmp(argv[1], tests[i].name)) failed |= tests[i].run();
    if (!failed) puts("neogeo hardware behaviour ok");
    return failed;
}
