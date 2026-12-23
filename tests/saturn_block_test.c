#include "saturn.h"
#include "saturn_devices.h"
#include <stdio.h>
#include <string.h>

// The reference takes one instruction at a time, including the delay slot.
static Saturn block, single;
static int check(unsigned first, unsigned second, unsigned third, unsigned count,
                 unsigned steps, unsigned deadline, unsigned flags)
{
    const uint32_t pc = SATURN_WRAM_H + 0x2000;
    const uint8_t code[] = { first >> 8, first, second >> 8, second, third >> 8, third, 0, 9 };
    saturn_reset(&block, pc, pc + 0x1000);
    if (!saturn_load(&block, pc, code, sizeof code)) return 0;
    block.deadline = deadline;
    block.sh->cpu.r[1] = pc + 8;
    block.sh->cpu.r[2] = count;
    block.sh->cpu.r[3] = 9;
    block.sh->cpu.pr = pc + 16;
    block.sh->cpu.sr |= flags & 1;
    block.sh->ma_until = flags & 2 ? 7 : 0;
    block.sh->cpu.pending_load = 2;
    block.state.slave_on = block.state.slave_wait = 1;
    block.state.sh2[1].onchip[0x11] = flags & 4 ? 1 : 0;
    if (count == 0xfffffe11u) {
        block.bus_cache = flags & 1;
        block.sh->onchip[0x11] = 0x80;
        // An overflow before the read must appear in the signed result.
        block.sh->onchip[0x12] = block.sh->onchip[0x13] = 0xff;
        block.sh->frt_acc = 7;
    }
    single = block;
    saturn_select(&single, 0);
    single.interp_only = 1;
    if (saturn_run(&block, steps, UINT64_MAX) != steps) return 0;
    for (unsigned i = 0; i < steps; i++) if (!saturn_step(&single)) return 0;
    if (block.owed != single.owed || block.deadline != single.deadline ||
        memcmp(&block.state, &single.state, sizeof block.state)) {
        fprintf(stderr, "block mismatch %04x %04x %04x steps=%u flags=%u\n",
                first, second, third, steps, flags);
        return 0;
    }
    return 1;
}

static int timer_edges(void)
{
    saturn_reset(&block, SATURN_WRAM_H, SATURN_WRAM_H + 0x1000);
    uint8_t *oc = block.sh->onchip;
    uint32_t *acc = &block.sh->frt_acc;
    oc[0x12] = 0xff;
    oc[0x13] = 0xfd;
    *acc = 3;
    if (saturn_next_event(&block) != 13) return 0;
    frt_tick(oc, acc, 12);
    if (oc[0x13] != 0xfe || oc[0x11] || saturn_next_event(&block) != 1) return 0;
    frt_tick(oc, acc, 1);
    if (oc[0x11] != 12 || saturn_next_event(&block) != 8) return 0;
    frt_tick(oc, acc, 8);
    if (oc[0x11] != 14 || oc[0x12] || oc[0x13]) return 0;
    // A matches the current count, B will match on the next tick.
    oc[0x38] = oc[0x39] = oc[0x3a] = 0xff;
    oc[0x3b] = 0xfe;
    oc[0x11] = 0;
    if (saturn_next_event(&block) != 8) return 0;
    frt_tick(oc, acc, 8);
    return oc[0x11] == 4 && oc[0x13] == 1;
}

static unsigned sampled, invalid_sample;
static void record_poll(uint32_t pc, const uint8_t *code)
{
    if (pc != single.state.sh2[1].cpu.pc || code[0] != saturn_peek(&single, pc) ||
        single.state.frame < 1 || single.state.frame >= 6) invalid_sample = 1;
    sampled++;
}

/* The slave in its FTCSR poll loop, caught up after each master step: the
 * park computes the slave's state, the reference steps it.  `flags & 2`: the
 * loop at the other longword half; `flags & 1`: the bus cache model. */
static int slave_poll(unsigned flags)
{
    const uint32_t pc = SATURN_WRAM_H + 0x2000 + (flags & 2);
    const uint8_t code[] = {0x60,0x20, 0x20,0x18, 0x8d,0xfc, 0x74,1, 0,9};
    saturn_reset(&block, pc + 8, pc + 0x1000);
    if (!saturn_load(&block, pc, code, sizeof code)) return 0;
    block.bus_cache = flags & 1;
    block.state.slave_on = 1;
    block.state.slave_wait = 0;
    SaturnSh2 *sh = &block.state.sh2[1];
    sh->cpu.pc = pc;
    sh->cpu.stop = SATURN_RUNNING;
    sh->cpu.sr = 0xf0;
    sh->cpu.r[1] = 128;
    sh->cpu.r[2] = 0xfffffe11u;
    sh->cpu.r[4] = UINT32_MAX;
    sh->ma_until = 7;
    single = block;
    saturn_select(&single, 0);
    single.no_park = 1;
    sampled = invalid_sample = 0;
    single.block_cpu = 1;
    single.block_first = 1;
    single.block_end = 6;
    single.block_sample = record_poll;
    for (unsigned i = 0; i < 12; ++i) {
        block.state.frame = single.state.frame = i;
        if (i == 9) sh->onchip[0x11] = single.state.sh2[1].onchip[0x11] = 128;
        block.state.cycles = single.state.cycles = block.state.slave_cycles;
        block.owed = single.owed = 0;
        block.sh->cpu.pc = single.sh->cpu.pc = pc + 8;
        if (!saturn_step(&block) || !saturn_step(&single) || block.owed != single.owed ||
            memcmp(&block.state, &single.state, sizeof block.state)) return 0;
    }
    return sampled == 5 && !invalid_sample && sh->cpu.pc == pc + 8 && sh->cpu.r[4] == 3;
}

int main(void)
{
    for (unsigned f = 0; f < 4; ++f)
        if (!slave_poll(f)) { fprintf(stderr, "slave poll mismatch %u\n", f); return 1; }
    if (!timer_edges()) return 1;
    for (unsigned f = 0; f < 8; ++f)
        if (!check(0x4310, 0x8902, 0x6020, 0xfffffe11u, 3, 100, f) ||
            !check(0x6220, 9, 9, 0xfffffe11u, 1, 100, f)) return 1;
    const unsigned branches[] = {0x8902, 0x8b02, 0x8d02, 0x8f02, 0xa002, 0xb002, 0x000b, 0x410b, 0x412b};
    for (unsigned i = 0; i < sizeof branches / sizeof *branches; i++)
        for (unsigned f = 0; f < 4; f++)
            if (!check(branches[i], 0x6316, 9, 0, 1, 50, f) ||
                !check(branches[i], 0x2136, 9, 0, 1, 50, f) ||
                !check(branches[i], 0x6322, 9, 0, 1, 50, f) ||
                !check(branches[i], 0x7101, 9, 0, 1, 50, f) ||
                !check(branches[i], 0xc703, 9, 0, 1, 50, f)) return 1;
    for (unsigned n = 3; n <= 31; n++)
        if (!check(0x71fd, 0x4210, 0x8bfc, 11, n, 100, 0) ||
            !check(0x313c, 0x4210, 0x8bfc, 0, n, 17, 0) ||
            !check(0x7101, 0x3210, 0x8bfc, SATURN_WRAM_H + 0x2013, n, 100, 0) ||
            !check(0x312c, 0x4210, 0x8bfc, 11, n, 100, 4)) return 1;
    const unsigned budgets[] = { 6, 9, 96, 99, 102, 120 };
    for (unsigned i = 0; i < sizeof budgets / sizeof *budgets; i++)
        if (!check(0x312c, 0x4210, 0x8bfc, 0, budgets[i], 1000, 0) ||
            !check(0x311c, 0x4210, 0x8bfc, 100, budgets[i], 1000, 0)) return 1;
    return 0;
}
