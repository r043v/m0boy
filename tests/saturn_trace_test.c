#include "saturn.h"
#include <stdio.h>
#include <string.h>

static Saturn fast, reference;

static int check(unsigned poll, unsigned flags, unsigned deadline, unsigned steps)
{
    uint8_t arithmetic[] = {0xe0,10, 0x30,0x1c, 0x40,0, 0x62,3};
    uint8_t loop[] = {0x43,0x10, 0x89,2, 0x60,0x20, 0x20,0x18, 0x89,0xfa, 0,9, 0,9};
    uint32_t pc = SATURN_WRAM_H + (poll ? 0x3000 : 0x2000);
    if (flags & 1) { arithmetic[1]++; loop[0] = 0x44; }
    saturn_reset(&fast, pc, pc + 0x800);
    if (!saturn_load(&fast, pc, poll ? loop : arithmetic, poll ? sizeof loop : sizeof arithmetic)) return 0;
    SaturnCpu *c = &fast.sh->cpu;
    if (poll) c->pc += 6;
    c->r[0] = flags & 2 ? 128 : 0;
    c->r[1] = poll ? 128 : 0x80000000u;
    c->r[3] = flags & 4 ? 1 : 7;
    c->pending_load = 1;
    fast.deadline = deadline;
    uint8_t seen[65536] = {0};
    if (!flags) fast.code_seen = seen;
    fast.state.slave_on = fast.state.slave_wait = 1;
    fast.bus_cache = 1;
    fast.sh->ma_until = flags & 8 ? 2 : 0;
    reference = fast;
    reference.code_seen = NULL;
    saturn_select(&reference, 0);
    reference.interp_only = 1;
    if (saturn_run(&fast, steps, UINT64_MAX) != steps) return 0;
    if (!(flags & 7) && deadline == 9 && steps == 4 && fast.native_steps != 4) return 0;
    if (!flags && steps == 4 && (poll ? (!seen[0x4310] || !seen[0x8902] || !seen[0x2018] || !seen[0x89fa] || seen[0x6020]) :
        (!seen[0xe00a] || !seen[0x301c] || !seen[0x4000] || !seen[0x6203]))) return 0;
    if ((flags & 1) && fast.native_steps) return 0;
    for (unsigned i = 0; i < steps; i++) if (!saturn_step(&reference)) return 0;
    return fast.owed == reference.owed && fast.deadline == reference.deadline &&
           !memcmp(&fast.state, &reference.state, sizeof fast.state);
}

int main(void)
{
    for (unsigned p = 0; p < 2; ++p)
        for (unsigned f = 0; f < 16; ++f)
            for (unsigned d = 3; d <= 9; d += 3)
                for (unsigned n = 3; n <= 4; ++n)
                    if (!check(p, f, d, n)) {
                        fprintf(stderr, "trace mismatch poll=%u flags=%u deadline=%u n=%u\n", p,f,d,n);
                        return 1;
                    }
    return 0;
}
