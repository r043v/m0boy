#include "saturn.h"
#include "saturn_devices.h"
#include "saturn_hle_internal.h"
#include <stdio.h>
#include <string.h>

static Saturn fast, reference;

static int check(unsigned poll, unsigned flags, unsigned deadline, unsigned steps)
{
    uint8_t arithmetic[] = {0xe0,10, 0x30,0x1c, 0x40,0, 0x62,3};
    uint8_t loop[] = {0x43,0x10, 0x89,2, 0x60,0x20, 0x20,0x18, 0x89,0xfa, 0,9, 0,9};
    uint32_t pc = SATURN_WRAM_H + (poll ? 0x3000 : 0x2000);
    if (flags & 64) pc += 0x102;  // opposite fetch alignment
    if (flags & 1) { arithmetic[1]++; loop[0] = 0x44; }
    saturn_reset(&fast, pc, SATURN_WRAM_H + 0x4000);
    if (!saturn_load(&fast, pc, poll ? loop : arithmetic, poll ? sizeof loop : sizeof arithmetic)) return 0;
    SaturnCpu *c = &fast.sh->cpu;
    if (poll) c->pc += 6;
    c->r[0] = flags & 2 ? 128 : 0;
    c->r[1] = poll ? 128 : 0x80000000u;
    c->r[2] = 0xfffffe11u;
    c->r[3] = flags & 4 ? 1 : 7;
    c->pending_load = 1;
    fast.deadline = deadline;
    uint8_t seen[65536] = {0};
    if (!flags || steps > 4) fast.code_seen = seen;
    fast.state.slave_on = fast.state.slave_wait = 1;
    if (flags & 256) {
        // The slave is polling FTCSR. Vary its lead across both sides
        // of the trace boundary, including the aligned fetch stall.
        // 65536: the loop starts at PC & 2, as in NiGHTS (stall at the aligned test)
        const uint32_t slave_pc = SATURN_WRAM_H + 0x5000 + (flags & 65536 ? 2 : 0);
        const uint8_t code[] = {0x60,0x20, 0x20,0x18, 0x8d,0xfc, 0x74,1};
        if (!saturn_load(&fast, slave_pc, code, sizeof code)) return 0;
        fast.state.slave_wait = 0;
        fast.state.slave_cycles = (flags >> 9) & 15u;
        SaturnCpu *slave = &fast.state.sh2[1].cpu;
        slave->pc = slave_pc;
        if (flags & 16384) {
            slave->pc += flags & 32768 ? 4 : 2;
            fast.state.sh2[1].ma_until = 12;
        }
        slave->stop = SATURN_RUNNING;
        slave->sr = 0xf0;
        slave->r[1] = 128;
        slave->r[2] = flags & 8192 ? 0xfffffe12u : 0xfffffe11u;
    }
    fast.bus_cache = 1;
    fast.sh->ma_until = flags & 8 ? 2 : 0;
    if (steps > 4) fast.state.snd.on = 0;
    if (flags & 32) {
        // Overflow can occur just after MOV.B while R0 still holds the old byte.
        c->r[1] = 2;
        fast.sh->onchip[0x12] = 0xff;
        fast.sh->onchip[0x13] = (uint8_t)(256 - (deadline + 7) / 8);
        fast.sh->frt_acc = (8 - deadline) & 7;
        for (unsigned i = 14; i < 48; i += 2) saturn_poke(&fast, pc + i + 1, 9);
    }
    if (flags & 128) {
        // Enabled overflow IRQ, vector 64, handler filled with NOPs.
        c->sr = 0;
        c->vbr = SATURN_WRAM_H + 0x3400;
        fast.sh->onchip[0x10] = 2;
        fast.sh->onchip[0x60] = 12;
        fast.sh->onchip[0x68] = 64;
        saturn_poke_ram(&fast, fast.state.wram + SATURN_WRAM_SIZE + 0x3500, 4, pc + 14);
    }
    if (flags & 16) {
        // Replace DT R3 with DT R4 exactly at the end of the first MOV.B.
        saturn_poke(&fast, pc + 128, 0x44);
        fast.state.dmac[0] = (SaturnDmaChannel){
            .sar = pc + 128, .dar = pc, .tcr = 1, .cost = deadline, .unit = 1, .active = 1
        };
    }
    reference = fast;
    reference.code_seen = NULL;
    saturn_select(&reference, 0);
    reference.interp_only = 1;
    if (saturn_run(&fast, steps, UINT64_MAX) != steps) return 0;
    if (fast.trace_stats.candidates != fast.trace_stats.accepted + fast.trace_stats.budget +
        fast.trace_stats.timing + fast.trace_stats.deadline + fast.trace_stats.slave +
        fast.trace_stats.operands + fast.trace_stats.changed) return 0;
    if (!flags && deadline == 9 && steps == 4 &&
        (fast.trace_stats.potential != 4 || fast.trace_stats.executed != 4)) return 0;
    if ((flags & 256) && !poll && deadline == 9 && steps == 4 &&
        // an unaligned branch is never stalled by the load
        !!fast.native_steps != ((!(flags & 8192) && !(flags & 65536 && flags & 32768)) || ((flags >> 9) & 15u) >= (flags & 8 ? 6u : 4u))) return 0;
    if (!(flags & 263) && deadline == 9 && steps == 4 && fast.native_steps != 4) return 0;
    if (!flags && steps == 4 && (poll ? (!seen[0x4310] || !seen[0x8902] || !seen[0x2018] || !seen[0x89fa] || seen[0x6020]) :
        (!seen[0xe00a] || !seen[0x301c] || !seen[0x4000] || !seen[0x6203]))) return 0;
    if ((flags & 128) && (c->sr & 0xf0) != 0xc0) return 0;
    if (steps == 30 && fast.flushes != 4) return 0;
    if (steps >= 5 && (!seen[0x6020] || fast.trace_valid || fast.native_steps < 5)) return 0;
    if ((flags & 16) && (!seen[0x4410] || fast.native_steps != 5)) return 0;
    if ((flags & 1) && fast.native_steps) return 0;
    for (unsigned i = 0; i < steps; i++) if (!saturn_step(&reference)) return 0;
    return fast.owed == reference.owed && fast.deadline == reference.deadline &&
           !memcmp(&fast.state, &reference.state, sizeof fast.state);
}

static int check_slave_vector(void)
{
    saturn_reset(&fast, SATURN_WRAM_H + 0x4000, SATURN_WRAM_H + 0x8000);
    SaturnCpu *c = &fast.sh->cpu;
    c->vbr = HLE_MASTER_VBR;
    c->r[4] = 0x94;
    c->r[5] = SATURN_WRAM_H + 0x5000;
    saturn_hle_sys_setuint(&fast, NULL);
    saturn_hle_sys_getuint(&fast, NULL);
    if (c->r[0] != c->r[5] || saturn_bus_read(&fast, c->vbr + 0x250, 4) != c->r[5] ||
        saturn_bus_read(&fast, c->vbr + 0x50, 4) != 0) return 0;
    saturn_bus_write(&fast, SATURN_SMPC + 0x1f, 1, 0x02); /* SSHON */
    if (!fast.state.slave_on || fast.state.slave_wait || fast.state.sh2[1].cpu.pc != c->r[5] ||
        saturn_bus_read(&fast, c->vbr + 0x244, 4) != 0x32524453u) return 0;
    c->r[5] = 0;
    saturn_hle_sys_setuint(&fast, NULL);
    return saturn_bus_read(&fast, c->vbr + 0x250, 4) == HLE_SLAVE_IDLE;
}

unsigned saturn_test_wait(const Saturn *s);

static int check_wait_cache(void)
{
    const uint32_t pc = SATURN_WRAM_H + 0x4200;
    const uint8_t loop[] = {0x60,0x10, 0x20,0x08, 0x89,0xfc};
    saturn_reset(&fast, pc, pc + 256);
    if (!saturn_load(&fast, pc, loop, sizeof loop)) return 0;
    fast.sh->cpu.r[1] = pc + 64;
    saturn_poke(&fast, pc + 64, 0);
    if (saturn_test_wait(&fast) != 3) return 0;
    saturn_poke(&fast, pc + 64, 1);
    if (saturn_test_wait(&fast)) return 0;
    saturn_poke(&fast, pc + 64, 0);
    reference.state = fast.state;
    saturn_poke(&fast, (pc + 4) | 0x20000000u, 0x8d);
    if (saturn_test_wait(&fast)) return 0;
    fast.state = reference.state;
    if (saturn_test_wait(&fast) != 3) return 0;
    saturn_select(&fast, 1);
    saturn_poke(&fast, pc + 4, 0x8d);
    saturn_select(&fast, 0);
    if (saturn_test_wait(&fast)) return 0;
    saturn_poke(&fast, pc + 128, 0x89);
    fast.state.dmac[0] = (SaturnDmaChannel){
        .sar = pc + 128, .dar = pc + 4, .tcr = 1, .cost = 1, .unit = 1, .active = 1
    };
    saturn_devices_tick(&fast, 1);
    return saturn_test_wait(&fast) == 3;
}

int main(void)
{
    if (!check_wait_cache()) { fprintf(stderr, "wait cache mismatch\n"); return 1; }
    if (!check_slave_vector()) return 1;
    fast.trace_valid = 1;
    saturn_poke(&fast, SATURN_WRAM_H, 1);
    if (fast.trace_valid) return 1;
    fast.trace_valid = 1;
    saturn_poke_ram(&fast, fast.state.wram, 4, 42);
    if (fast.trace_valid) return 1;
    unsigned profile = saturn_sh2_profile();
    if (!check(1, 16, profile == 1 ? 5 : profile == 3 ? 8 : 7, 10)) {
        fprintf(stderr, "DMA failed to invalidate linked loop\n");
        return 1;
    }
    if (!check(1, 32, profile == 1 ? 5 : profile == 3 ? 8 : 7, 15)) {
        fprintf(stderr, "stale FTCSR after overflow\n");
        return 1;
    }
    for (unsigned align = 0; align <= 64; align += 64) {
        for (unsigned n = 5; n <= 30; ++n)
            if (!check(1, align, 100, n)) {
                fprintf(stderr, "linked poll mismatch align=%u n=%u\n", align, n);
                return 1;
            }
        if (!check(1, align | 32 | 128, 40, 25)) {
            fprintf(stderr, "timer IRQ mismatch align=%u\n", align);
            return 1;
        }
        for (unsigned d = 35; d <= 55; d++)
            if (!check(1, align | 32, d, 25)) {
                fprintf(stderr, "timer event mismatch align=%u deadline=%u\n", align, d);
                return 1;
            }
    }
    const unsigned phases[] = {0, 8192, 16384, 49152}; // load, wrong address, test, branch
    for (unsigned layout = 0; layout <= 65536; layout += 65536)
    for (unsigned phase = 0; phase < 4; ++phase) {
        for (unsigned lead = 0; lead <= 9; ++lead)
            for (unsigned stall = 0; stall <= 8; stall += 8)
                for (unsigned d = 3; d <= 9; ++d)
                    for (unsigned poll = 0; poll < 2; ++poll)
                        if (!check(poll, 256 | layout | phases[phase] | (lead << 9) | stall, d, 4)) {
                            fprintf(stderr, "slave lead mismatch layout=%u phase=%u lead=%u stall=%u deadline=%u poll=%u\n",
                                    layout, phase, lead, stall, d, poll);
                            return 1;
                        }
    }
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
