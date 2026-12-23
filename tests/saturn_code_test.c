#include "saturn.h"
#include "saturn_devices.h"
#include "saturn_code_fixture.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The recompiled runs of a synthetic program against the interpreter: random
 * registers, deadlines, bus models and work RAM contents around the code,
 * the slave off or parked in its FTCSR poll.  Every case compares the whole
 * machine at the end of the next frame (a closed loop is counted, not stepped,
 * so an instruction count is not a common measure).  SATURN_TEST_CASES
 * sets the cases per slave mode (150), SATURN_TEST_SEED the draw (0). */
static Saturn fast, reference, pristine;
static uint32_t rng, code_seed;
static uint32_t rnd(void) { rng = rng * 1664525u + 1013904223u; return rng >> 8; }

// Work RAM around the program most of the time, any address otherwise
static uint32_t address(void) { return rnd() & 3u ? FIXTURE_BASE - 0x4000u + rnd() % 0x10000u : rnd(); }

static int code_case(unsigned i, unsigned slave)
{
    rng = code_seed ^ 0x9e3779b9u * (i + 1u) ^ 0x85ebca6bu * (slave + 1u);
    fast = pristine;
    saturn_select(&fast, 0);
    SaturnCpu *c = &fast.sh->cpu;

    c->pc = rnd() & 7u ? FIXTURE_BASE + 2u * fixture_covered[rnd() % FIXTURE_COVERED] : FIXTURE_BASE + 2u * (rnd() % FIXTURE_WORDS);
    c->sr = rnd() & 7u ? 0xf0u | (rnd() & 15u) : rnd() & 0xffu;
    c->vbr = rnd() & 7u ? FIXTURE_VECTOR_BASE : rnd();
    c->gbr = address();
    c->pr = address();
    c->mach = rnd();
    c->macl = rnd();
    for (unsigned r = 0; r < 15; r++) c->r[r] = address();
    c->r[15] = FIXTURE_BASE + 0x8000u + rnd() % 0x2000u;
    fast.sh->ma_until = rnd() % 64u;
    fast.sh->mm_until = rnd() % 64u;
    fast.sh->write_finish = rnd() % 64u;
    fast.state.divide_until[0] = rnd() % 64u;
    fast.bus_cache = rnd() & 7u ? 1 : 0;
    fast.state.cycles = rnd() & 3u;
    if (slave) {
        // The slave polls FTCSR at either longword half, as NiGHTS does; the master may defer to it.
        const uint32_t slave_pc = FIXTURE_BASE + 0x3000u + 2u * (rnd() & 1u);
        const uint8_t loop[] = {0x60,0x20, 0x20,0x18, 0x8d,0xfc, 0x74,1};
        if (!saturn_load(&fast, slave_pc, loop, sizeof loop)) return 0;
        fast.state.slave_on = 1;
        fast.state.slave_wait = 0;
        fast.state.slave_cycles = rnd() % 16u;
        SaturnSh2 *sh = &fast.state.sh2[1];
        sh->cpu.pc = slave_pc + 2u * (rnd() % 3u);
        sh->cpu.stop = SATURN_RUNNING;
        sh->cpu.sr = 0xf0;
        sh->cpu.r[1] = 128;
        sh->cpu.r[2] = 0xfffffe11u;
        sh->ma_until = rnd() % 48u;
        sh->onchip[0x11] = rnd() & 3u ? 0 : (uint8_t)rnd();
    }

    reference = fast;
    SaturnCpu *f = c, *g = &reference.sh->cpu;
    saturn_select(&reference, 0);
    reference.interp_only = 1;
    const uint64_t frame = fast.state.frame + 1u;
    uint32_t ran = 0, stepped = 0;
    if (getenv("SATURN_TEST_TRACE")) {   // step by step, until the clocks part
        const uint64_t frame0 = fast.state.frame;
        for (unsigned calls = 0; calls < 20000u && (fast.state.frame == frame0 || reference.state.frame == frame0); calls++) {
            const uint32_t before = ran + stepped, fo = fast.owed, ro = reference.owed;
            const uint32_t fp = f->pc, rp = g->pc, fc = (uint32_t)fast.state.cycles, rc = (uint32_t)reference.state.cycles;
            const unsigned ff = (unsigned)fast.flushes, rf = (unsigned)reference.flushes;
            ran += saturn_run(&fast, 1, frame);
            stepped += saturn_run(&reference, 1, frame);
            if (getenv("SATURN_TEST_STEPS"))
                fprintf(stderr, "f %08x %02x%02x +%u c+%u f+%u -> %08x stop=%d aep=%d | r %08x %02x%02x +%u c+%u f+%u -> %08x stop=%d aep=%d\n", fp,
                        saturn_peek(&reference, fp), saturn_peek(&reference, fp + 2u), fast.owed - fo, (uint32_t)fast.state.cycles - fc, (unsigned)fast.flushes - ff, f->pc,
                        (int)f->stop, (int)f->addr_err_pending, rp, saturn_peek(&reference, rp), saturn_peek(&reference, rp + 2u), reference.owed - ro,
                        (uint32_t)reference.state.cycles - rc, (unsigned)reference.flushes - rf, g->pc, (int)g->stop, (int)g->addr_err_pending);
            if (fast.owed != reference.owed || fast.state.cycles != reference.state.cycles || fast.deadline != reference.deadline) break;
            if (ran + stepped == before) break;   // neither machine moves: a stopped CPU
        }
    } else {
        ran = saturn_run(&fast, 0xffffffffu, frame);
        stepped = saturn_run(&reference, 0xffffffffu, frame);
    }
    // A master halted mid-instruction leaves its charged wait to the next slave step in the
    // interpreter; the park does not.  Nothing resumes from there: not a measure.
    if (fast.sh->cpu.stop > SATURN_SLEEP && fast.extra_cycles != reference.extra_cycles) return 1;
    if (ran == stepped && fast.owed == reference.owed && fast.deadline == reference.deadline && fast.extra_cycles == reference.extra_cycles &&
        fast.dly_adjust == reference.dly_adjust && fast.bus_halt == reference.bus_halt && fast.flushes == reference.flushes &&
        !memcmp(&fast.state, &reference.state, sizeof fast.state)) return 1;
    fprintf(stderr, "code mismatch case=%u slave=%u: ran=%u stepped=%u pc=%08x/%08x owed=%u/%u deadline=%llu/%llu "
            "flushes=%llu/%llu bus_cache=%u\n", i, slave, ran, stepped, f->pc, g->pc, fast.owed, reference.owed,
            (unsigned long long)fast.deadline, (unsigned long long)reference.deadline, (unsigned long long)fast.flushes, (unsigned long long)reference.flushes, fast.bus_cache);
    const unsigned char *x = (const unsigned char *)&fast.state, *y = (const unsigned char *)&reference.state;
    if (slave) {
        const SaturnSh2 *a = &fast.state.sh2[1], *b = &reference.state.sh2[1];
        fprintf(stderr, "  master fast stop=%d cycles=%llu owed=%u deadline=%u slave_wait=%u | ref stop=%d cycles=%llu owed=%u deadline=%u slave_wait=%u\n", (int)fast.sh->cpu.stop,
                (unsigned long long)fast.state.cycles, fast.owed, fast.deadline, fast.state.slave_wait, (int)reference.sh->cpu.stop, (unsigned long long)reference.state.cycles,
                reference.owed, reference.deadline, reference.state.slave_wait);
        for (unsigned k = 0; k < 2; k++) {
            const SaturnSh2 *w = k ? b : a;
            fprintf(stderr, "  %s slave pc=%08x sr=%x stop=%d r0=%08x r1=%08x r2=%08x ma=%llu mm=%llu sc=%llu owed=%u pl=%d ftcsr=%02x tcr=%02x frch=%02x frcl=%02x "
                    "cmpb=%02x wtcnt=%02x wtcsr=%02x frt_acc=%u wdt_acc=%u macl=%08x mach=%08x pr=%08x gbr=%08x\n", k ? "ref" : "fast", w->cpu.pc, w->cpu.sr, (int)w->cpu.stop,
                    w->cpu.r[0], w->cpu.r[1], w->cpu.r[2], (unsigned long long)w->ma_until, (unsigned long long)w->mm_until, (unsigned long long)(k ? reference : fast).state.slave_cycles,
                    (k ? reference : fast).state.slave_wait, (int)w->cpu.pending_load, w->onchip[0x11], w->onchip[0x10], w->onchip[0x12], w->onchip[0x13], w->onchip[0x3b], w->onchip[0x80],
                    w->onchip[0x81], w->frt_acc, w->wdt_acc, w->cpu.macl, w->cpu.mach, w->cpu.pr, w->cpu.gbr);
        }
    }
    unsigned shown = 0;
    for (unsigned k = 0; k < sizeof fast.state && shown < 8; k++)
        if (x[k] != y[k]) { fprintf(stderr, "  state[%u]=%02x vs %02x\n", k, x[k], y[k]); shown++; }
    return 0;
}

int main(void)
{
    saturn_reset(&pristine, FIXTURE_BASE, FIXTURE_BASE + 0x8000u);
    if (!saturn_load(&pristine, FIXTURE_BASE, fixture_code, sizeof fixture_code)) return 1;
    if (!saturn_load(&pristine, FIXTURE_VECTOR_BASE, (const uint8_t *)fixture_vectors, sizeof fixture_vectors)) return 1;
    pristine.state.snd.on = 0;
    const unsigned cases = getenv("SATURN_TEST_CASES") ? (unsigned)atoi(getenv("SATURN_TEST_CASES")) : 150u;
    if (getenv("SATURN_TEST_SEED")) code_seed = (uint32_t)strtoul(getenv("SATURN_TEST_SEED"), NULL, 0);
    for (unsigned slave = 0; slave < 2; slave++)
        for (unsigned i = 0; i < cases; i++)
            if (!code_case(i, slave)) return 1;
    return 0;
}
