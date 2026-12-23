/* SATURN_CD_SPEED: saturn_cd_speed_test SPEED plays a made-up data track without emptying the buffers. */
#include "saturn_hle_internal.h"
#include "saturn_devices.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { SECTORS = 1000, STEP = 100 };
static Saturn s;
static SaturnHle h;
static uint8_t disc[SECTORS * 2048u];
#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "failed: %s\n", #expr); return 1; } } while (0)

static uint64_t now;
static uint64_t until(unsigned sectors)   /* the clock when the buffers hold them */
{
    while (s.state.cdb.buf_count < sectors && now < 1000000000u) { saturn_cd_advance(&s, STEP); now += STEP; }
    return now;
}

int main(int argc, char **argv)
{
    const unsigned speed = argc > 1 ? (unsigned)atoi(argv[1]) : 1u;
    s.hle = &h;
    s.disc = disc; s.disc_size = sizeof disc; s.disc_sector = 2048;
    s.disc_toc = &(SaturnToc){ .count = 1, .track = { 0x41000096u }, .lead_out = 150u + SECTORS };
    saturn_reset(&s, 0x06004000u, 0x06002000u);
    s.state.smpc_dot352 = 1;
    static const uint16_t commands[2][4] = { { 0x3000, 0, 0, 0 },                       /* the drive goes to filter 0 */
                                             { 0x1080, 150 + 500, 0x0080, 400 } };      /* play 400 sectors from there */
    for (unsigned c = 0; c < 2; c++) {
        for (unsigned i = 0; i < 4; i++) saturn_bus_write(&s, 0x25890018u + 4u * i, 2, commands[c][i]);
        while (s.state.cdb.cmd_cycles) saturn_cd_advance(&s, STEP);
    }
    CHECK(s.state.cdb.pend_count == 400);
    const uint64_t first = until(1), quick = until(41) - first, start = until(60), slow = until(160) - start;
    printf("speed %u: seek %llu, 40 sectors %llu, 100 more %llu cycles\n", speed, (unsigned long long)first,
           (unsigned long long)quick, (unsigned long long)slow);
    const uint64_t sector = 28636360u / 150u;
    CHECK(llabs((long long)(quick - 40u * sector / speed)) < (long long)(sector / speed + 2 * STEP));
    CHECK(llabs((long long)(slow - 100u * sector)) < (long long)sector);   /* the buffers fill up: a movie, at its own pace */
    CHECK(first < 60u * sector / speed);
    until(200);
    const uint64_t full = now;
    while (now < full + 10u * sector) { saturn_cd_advance(&s, STEP); now += STEP; }
    CHECK(s.state.cdb.buf_count == 200 && s.state.cdb.pend_count == 200);    /* full: nothing lost */
    return 0;
}
