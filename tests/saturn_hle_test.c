#define _POSIX_C_SOURCE 200809L
/* The BIOS services that a disc reaches before and between its frames: the published table, the end of the security code,
 * and the dispatcher of the SCU interrupts.  Every value here is what the hardware does, none comes from a BIOS image. */
#include "saturn_hle_internal.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

static Saturn s;
#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "failed line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

static uint32_t r32(uint32_t at) { return saturn_hle_read32(&s, at); }
static void w32(uint32_t at, uint32_t value) { saturn_hle_write32(&s, at, value); }
static uint32_t vram(uint32_t at, unsigned bytes) { return saturn_bus_read(&s, 0x25e00000u + at, bytes); }
static void text(uint32_t at, const char *line) { while (*line) saturn_bus_write(&s, at++, 1, (uint8_t)*line++); saturn_bus_write(&s, at, 1, 0); }

static int call(uint32_t slot, uint32_t r4, uint32_t r5)
{
    SaturnCpu *c = &s.state.sh2[0].cpu;
    c->pc = r32(slot); c->pr = 0x06008000u; c->r[4] = r4; c->r[5] = r5;
    for (unsigned i = 0; i < 8 && c->pc != c->pr; i++) if (!saturn_step(&s)) return 0;
    return c->pc == c->pr;
}

static int published(void)
{
    CHECK(call(0x5e4, 0, 0));                                   /* the font: 256 characters of 8 x 16, 1 and 4 bits a dot */
    unsigned ink = 0;
    for (unsigned k = 0; k < 64; k++) ink += vram('A' * 64u + k, 1) != 0;
    CHECK(ink > 8);
    for (unsigned k = 0; k < 64; k++) CHECK(!vram(' ' * 64u + k, 1));
    text(0x06010000u, "PRODUCED BY OR UNDERLICENSE FROM");
    text(0x06010040u, "ACME");
    CHECK(call(0x5e8, 0x06010000u, 0x06010040u));               /* the notice: 20 characters, 12 characters, a name */
    CHECK(vram(0x6988, 2) == 'P' * 2 && vram(0x6a08, 2) == 'P' * 2 + 1 && vram(0x6988 + 42, 2) == 'L' * 2);
    CHECK(vram(0x6b14, 2) == 'A' * 2 && vram(0x6b1a, 2) == 'E' * 2 && vram(0x6b1c, 2) != 'E' * 2);
    for (unsigned slot = 0; slot < 10; slot++) CHECK((r32(0x5d8 + 4 * slot) != 0) == (slot == 0 || (slot >= 3 && slot <= 5) || slot == 8));

    /* the end of the security code clears $06000D00-$06001FFF and gives control back; the devices keep their state */
    SaturnCpu *c = &s.state.sh2[0].cpu;
    w32(0x06000cfcu, 0x11111111u); w32(0x06000d00u, 0x22222222u); w32(0x06001ffcu, 0x33333333u); w32(0x06002000u, 0x44444444u);
    w32(0x25fe00a0u, 0xfffffffeu); c->r[15] = 0x06001000u; c->sr = 0;
    CHECK(call(0x5ec, 0, 0) && c->r[15] == 0x06002000u && (c->sr & 0xf0u) == 0xf0u);
    CHECK(r32(0x06000cfcu) == 0x11111111u && !r32(0x06000d00u) && !r32(0x06001ffcu) && r32(0x06002000u) == 0x44444444u);
    CHECK(vram('A' * 64u + 16, 4) | vram('A' * 64u + 20, 4) | vram('A' * 64u + 24, 4) | vram('A' * 64u + 28, 4));
    return 0;
}

enum { CODE = 0x06010000, LOOP = 0x06010100, DATA = 0x06010200 };
static void code(uint32_t at, const uint16_t *word, unsigned count) { for (unsigned i = 0; i < count; i++) saturn_bus_write(&s, at + 2 * i, 2, word[i]); }

/* a handler that clears SR and lasts many lines: without the masks it would pile up, a level per line */
static int interrupts(void)
{
    static const uint16_t handler[] = {
        0xd10fu, 0x6012u, 0x7001u, 0x2102u,     /* 00: r1 = DATA; depth++ */
        0x5211u, 0x3026u, 0x8b00u, 0x1101u,     /* 08: deepest = max(deepest, depth) */
        0x5212u, 0x7201u, 0x1122u,              /* 10: runs++ */
        0xe200u, 0x420eu, 0xd30au,              /* 16: sr = 0; r3 = count */
        0x4310u, 0x8bfdu,                       /* 1c: wait */
        0x6012u, 0x70ffu, 0x2102u, 0x000bu, 0x0009u, /* 20: depth--; rts */
    };
    static const uint16_t idle[] = { 0xaffeu, 0x0009u };
    SaturnCpu *c = &s.state.sh2[0].cpu;
    CHECK(r32(0x06000a80u) == 0x00f0ffffu && r32(0x06000a84u) == 0x00e0fffeu && r32(0x06000a9cu) == 0x0080ff80u &&
          r32(0x06000aa0u) == 0x0080ff80u && r32(0x06000aa4u) == 0x0070fe00u && r32(0x06000afcu) == 0x0070fe00u);
    code(CODE, handler, sizeof handler / 2); code(LOOP, idle, 2);
    for (unsigned i = 0; i < 4; i++) w32(DATA + 4 * i, 0);
    w32(CODE + 0x40, DATA); w32(CODE + 0x40 + 4, 3000);   /* the two literals */
    w32(0x06000a08u, CODE);                     /* HBlank-in is vector 66 */
    w32(0x06000348u, 0xfffffffbu); w32(0x25fe00a0u, 0xfffffffbu);
    c->pc = LOOP; c->r[15] = 0x06002000u; c->sr = 0;
    for (unsigned i = 8; i < 15; i++) c->r[i] = i * 0x01010101u;
    for (unsigned i = 0; i < 400000; i++) CHECK(saturn_step(&s));
    CHECK(r32(DATA + 8) > 10 && r32(DATA + 4) <= 2);   /* one more: the request the SCU was already presenting */
    for (unsigned i = 0; i < 100000 && (c->pc != LOOP || r32(DATA)); i++) CHECK(saturn_step(&s));
    CHECK(c->pc == LOOP && !(c->sr & 0xf0u) && c->r[15] == 0x06002000u && r32(0x06000348u) == 0xfffffffbu);
    for (unsigned i = 8; i < 15; i++) CHECK(c->r[i] == i * 0x01010101u);
    return 0;
}

/* One call of a published service, to its return or to the shell. */
static void service(uint32_t vector)
{
    SaturnCpu *c = &s.state.sh2[0].cpu;
    c->pc = r32(vector); c->pr = 0x06050000u;
    for (unsigned i = 0; i < 4000000 && c->pc != 0x06050000u && !saturn_hle_shell_entered(&s); i++) if (!saturn_step(&s)) return;
}

/* A program that leaves through SYS_EXECDMP finds its disc started again, with the work RAM cleared and the saves untouched; without
 * a disc the console stays in its idle loop.  The interrupt masks of the console stay whole: they are not at the same place
 * in Japan. */
static int leaves(char area)
{
    static uint8_t disc[24 * 2048];
    SaturnImage image = { 0 };
    SaturnCpu *c = &s.state.sh2[0].cpu;
    memcpy(disc, "SEGA SEGASATURN ", 16);
    disc[0x40] = (uint8_t)area; disc[0xe2] = 0x10; disc[0xf0] = 0x06; disc[0xf2] = 0x40;
    image.disc = disc; image.disc_size = sizeof disc; image.sector_size = 2048;
    for (int with = 0; with < 2; with++) {
        saturn_reset(&s, 0x06004000u, 0x06002000u);
        if (with) CHECK(saturn_hle_boot(&s, &image, area == 'J' ? SATURN_BIOS_JP_100 : SATURN_BIOS_US_100A)); else saturn_hle_seed(&s, NULL);
        w32(0x06050000u, 0x12345678u); s.state.backup[0x801] = 0x5a; s.state.slave_on = 1; s.state.slave_wait = 1;
        w32(0x06002000u, 0xffffffffu);
        c->pc = r32(0x0600026cu); c->pr = 0x06050000u; c->sr = 0;
        CHECK(saturn_step(&s) && saturn_hle_shell_entered(&s) && c->sr == 0xf0u);
        saturn_hle_boot_tick(&s);
        CHECK(r32(0x06050000u) == (with ? 0 : 0x12345678u) && s.state.backup[0x801] == 0x5a);
        CHECK(saturn_hle_shell_entered(&s) == !with);
        if (with) CHECK(c->pc == SATURN_IP_ENTRY && !s.state.slave_on && r32(0x06002000u) == 0x53454741u);
        if (!with) continue;                                     /* it stays in the shell */
        /* Start the disc ($288): 1 until the sectors asked for ($29C) are there, then the program starts over. */
        static const uint16_t idle[] = { 0xaffeu, 0x0009u };
        code(0x06050000u, idle, 2);
        service(0x0600029cu);
        for (unsigned i = 0; i < 20000 && !saturn_hle_shell_entered(&s); i++) {
            service(0x06000288u);
            CHECK(saturn_hle_shell_entered(&s) || c->r[0] == 1);
            for (unsigned k = 0; k < 2000 && !saturn_hle_shell_entered(&s); k++) CHECK(saturn_step(&s));   /* the drive needs time */
        }
        CHECK(saturn_hle_shell_entered(&s));
        const uint32_t masks = area == 'J' ? 0x06000384u : 0x06000380u;
        for (unsigned i = 0; i < 8; i++) CHECK(r32(masks + 4 * i) == 0x00010002u << 2 * i);
        CHECK(!r32(area == 'J' ? 0x06000380u : 0x060003a0u));
    }
    return 0;
}

/* A change of clock is done at once, or takes the three frames of the console when asked to; both leave the same state. */
static int clock_change(void)
{
    SaturnCpu *c = &s.state.sh2[0].cpu;
    for (int wait = 0; wait < 2; wait++) {
        if (wait) setenv("SATURN_CLOCK_WAIT", "1", 1);
        saturn_reset(&s, LOOP, 0x06002000u);
        saturn_hle_seed(&s, NULL);
        const uint32_t frame = (uint32_t)s.state.frame;
        c->r[4] = 1; c->sr = 0x10u;
        service(0x06000320u);
        CHECK(c->pc == 0x06050000u && c->sr == 0x10u && c->r[6] == 0x10u && r32(0x06000324u) == 1);
        CHECK((uint32_t)s.state.frame - frame == (wait ? 3u : 0u));
    }
    unsetenv("SATURN_CLOCK_WAIT");
    return 0;
}

/* What the services do not publish is counted, whether read or run: nothing passes for a BIOS byte in silence. */
static int unknown(void)
{
    SaturnHleStats before, after;
    saturn_reset(&s, LOOP, 0x06002000u);
    saturn_hle_seed(&s, NULL);
    saturn_hle_stats(&s, &before);
    r32(0x5d8); r32(0x420);
    saturn_hle_stats(&s, &after);
    CHECK(after.unknown_reads == before.unknown_reads);
    r32(0x00010000u); r32(0x20010000u);
    saturn_hle_stats(&s, &after);
    CHECK(after.unknown_reads == before.unknown_reads + 8);
    s.state.sh2[0].cpu.pc = 0x00012340u;
    saturn_step(&s);
    CHECK(s.state.sh2[0].cpu.stop == SATURN_BAD_FETCH);
    saturn_hle_stats(&s, &before);
    CHECK(before.unknown_reads > after.unknown_reads);
    return 0;
}

int main(void)
{
    saturn_reset(&s, LOOP, 0x06002000u);
    saturn_hle_seed(&s, NULL);
    if (!saturn_hle_active(&s)) return 1;
    const int bad = published() || interrupts() || leaves('U') || leaves('J') || clock_change() || unknown();
    saturn_hle_destroy(&s);
    if (!bad) puts("saturn hle ok");
    return bad;
}
