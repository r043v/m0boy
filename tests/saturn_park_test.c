#include "saturn.h"
#include "saturn_devices.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The slave in its FTCSR poll loop, caught up to a clock of the master: the
 * park computes its state, the reference steps every instruction.  Random
 * phase, parity, lead, stall, mask, flags, timer arms and targets, including
 * targets a timer event comes before (the steps then run).  SATURN_TEST_CASES
 * sets the cases per configuration (200), SATURN_TEST_SEED the draw (0). */
void saturn_test_slave_steps(Saturn *s, uint64_t target);
void saturn_test_catch_up(Saturn *s);
extern int saturn_test_trace;
#define TRACE(...) do { if (saturn_test_trace) fprintf(stderr, __VA_ARGS__); } while (0)

static Saturn fast, single, pristine;
static uint32_t rng, park_seed;   // the seed: SATURN_TEST_SEED, else 0
static uint32_t rnd(void) { rng = rng * 1664525u + 1013904223u; return rng >> 8; }

static int park_case(unsigned layout, unsigned phase, unsigned far, unsigned i)
{
    // Every case draws from its own seed: a case is replayed alone by its indices
    rng = park_seed ^ 0x9e3779b9u * (i + 1u) ^ (0x85ebca6bu * (layout + 1u)) ^ (0xc2b2ae35u * (phase + 1u)) ^ (0x27d4eb2fu * (far + 1u));
    const uint32_t base = SATURN_WRAM_H + 0x6000u + 2u * layout;
    const unsigned m = 1 + rnd() % 7u, j = 1 + rnd() % 7u, counter = 8 + rnd() % 8u;
    const unsigned mask[4] = {0, 1, 0x82, 0xfffffeffu};
    const uint8_t code[] = {0x60, (uint8_t)(m << 4), 0x20, (uint8_t)(8 | j << 4), 0x8d, 0xfc, 0x70 | (uint8_t)counter,
                            (uint8_t)rnd(), 0, 9, 0, 9, 0, 9, 0, 9};
    fast = pristine;   // the machine was reset once: every case starts from the pristine copy
    if (!saturn_load(&fast, base, code, sizeof code)) return 0;
    fast.bus_cache = 1;
    fast.state.slave_on = 1;
    fast.state.slave_wait = 0;
    SaturnSh2 *sh = &fast.state.sh2[1];
    SaturnCpu *c = &sh->cpu;
    c->pc = base + 2u * phase;
    c->stop = SATURN_RUNNING;
    c->sr = 0xf0u | (rnd() & 1u);
    c->r[0] = rnd();
    c->r[j] = mask[rnd() & 3u] ^ (rnd() & 3u);
    c->r[m] = (rnd() & 7u) ? 0xfffffe11u : rnd();   // mostly FTCSR
    c->r[counter] = rnd();
    c->pending_load = rnd() & 1u;
    sh->ma_until = rnd() % 48u;
    fast.state.slave_cycles = rnd() & 1u;
    sh->onchip[0x11] = (uint8_t)(rnd() & 7u ? 0u : rnd());   // FTCSR: mostly clear
    sh->onchip[0x16] = (uint8_t)(rnd() & 3u);                // the clock selection of the free-running timer
    sh->onchip[0x12] = (uint8_t)rnd();
    sh->onchip[0x13] = (uint8_t)rnd();
    sh->onchip[0x38] = sh->onchip[0x39] = sh->onchip[0x3a] = sh->onchip[0x3b] = 0xff;   // compares off
    if (rnd() & 1u) sh->onchip[0x3b] = (uint8_t)rnd();      // compare B armed near
    sh->frt_acc = rnd() % 32u;
    sh->onchip[0x80] = (uint8_t)(rnd() & 7u);               // the watchdog off
    if (!(rnd() & 7u)) sh->onchip[0x80] |= 0x20u;           // ... or counting
    sh->onchip[0x81] = (uint8_t)rnd();
    sh->wdt_acc = rnd() % 16u;
    single = fast;
    saturn_select(&single, 0);
    saturn_select(&fast, 0);
    const uint64_t target = far ? 129u + rnd() % 900u : 1u + rnd() % 128u;
    fast.state.cycles = single.state.cycles = 0;
    fast.owed = single.owed = (uint32_t)target;
    TRACE("layout=%u phase=%u far=%u i=%u base=%08x sc0=%llu ma0=%llu target=%llu r0=%08x rj=%08x rm=%08x rk=%08x imm=%d sr=%x "
          "ftcsr=%02x tcr=%02x frch=%02x frcl=%02x cmpb=%02x wtcnt=%02x\n",
          layout, phase, far, i, base, (unsigned long long)fast.state.slave_cycles, (unsigned long long)sh->ma_until, (unsigned long long)target,
          c->r[0], c->r[j], c->r[m], c->r[counter], (int8_t)code[7], c->sr, sh->onchip[0x11], sh->onchip[0x10], sh->onchip[0x12], sh->onchip[0x13],
          sh->onchip[0x3b], sh->onchip[0x80]);
    saturn_test_catch_up(&fast);
    TRACE("    park at=%llu ma=%llu pc=%08x laps=%llu\n", (unsigned long long)fast.state.slave_cycles,
          (unsigned long long)fast.state.sh2[1].ma_until, fast.state.sh2[1].cpu.pc, (unsigned long long)fast.trace_stats.park_laps);
    saturn_test_slave_steps(&single, target);
    if (fast.owed != single.owed || fast.extra_cycles != single.extra_cycles || fast.dly_adjust != single.dly_adjust ||
        memcmp(&fast.state, &single.state, sizeof fast.state)) {
        const SaturnCpu *f = &fast.state.sh2[1].cpu, *g = &single.state.sh2[1].cpu;
        fprintf(stderr, "park mismatch layout=%u phase=%u far=%u i=%u target=%llu: "
                "park pc=%08x sc=%llu r0=%08x rk=%08x sr=%x ma=%llu | steps pc=%08x sc=%llu r0=%08x rk=%08x sr=%x ma=%llu\n",
                layout, phase, far, i, (unsigned long long)target,
                f->pc, (unsigned long long)fast.state.slave_cycles, f->r[0], f->r[counter], f->sr, (unsigned long long)fast.state.sh2[1].ma_until,
                g->pc, (unsigned long long)single.state.slave_cycles, g->r[0], g->r[counter], g->sr, (unsigned long long)single.state.sh2[1].ma_until);
        {
            const unsigned char *x = (const unsigned char *)&fast.state, *y = (const unsigned char *)&single.state;
            unsigned shown = 0;
            for (unsigned i = 0; i < sizeof fast.state && shown < 8; i++) if (x[i] != y[i]) { fprintf(stderr, "  state[%u]=%02x vs %02x\n", i, x[i], y[i]); shown++; }
        }
        return 0;
    }
    return 1;
}

int main(void)
{
    saturn_reset(&pristine, SATURN_WRAM_H + 0x1000, SATURN_WRAM_H + 0x4000);
    pristine.bus_cache = 1;
    const unsigned cases = getenv("SATURN_TEST_CASES") ? (unsigned)atoi(getenv("SATURN_TEST_CASES")) : 200u;
    if (getenv("SATURN_TEST_SEED")) park_seed = (uint32_t)strtoul(getenv("SATURN_TEST_SEED"), NULL, 0);
    const int progress = getenv("SATURN_TEST_PROGRESS") != NULL;
    // SATURN_TEST_TRACE=layout,phase,far,i prints every step of that case (the others still run)
    unsigned only[4] = {99, 99, 99, 99};
    int traced = 0;
    if (getenv("SATURN_TEST_TRACE")) {
        sscanf(getenv("SATURN_TEST_TRACE"), "%u,%u,%u,%u", &only[0], &only[1], &only[2], &only[3]);
        traced = 1;
    }
    for (unsigned layout = 0; layout < 2; layout++)
        for (unsigned phase = 0; phase < 3; phase++)
            for (unsigned far = 0; far < 2; far++)
                for (unsigned i = 0; i < cases; i++) {
                    saturn_test_trace = traced && layout == only[0] && phase == only[1] && far == only[2] && i == only[3];
                    if (progress && !(i % 250)) fprintf(stderr, "layout=%u phase=%u far=%u i=%u\n", layout, phase, far, i);
                    if (!park_case(layout, phase, far, i)) return 1;
                }
    return 0;
}
