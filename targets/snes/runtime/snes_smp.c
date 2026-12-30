/* The S-SMP: a complete SPC700 interpreter in front of the 64 KiB A-RAM,
 * the three timers and the comm ports.  Cycle counts follow the SPC700
 * opcode matrix; the master clock is the 65816's at 1024000/3579545
 * (1024000/3546895 on PAL),
 * driven from the frame loop through snes_apu_run.  The timers tick at
 * 8 kHz (T0/T1) and 64 kHz (T2), their readable outputs ($FD-$FF)
 * increment at source/target while the run bit of $F1 stands.
 *
 * The boot IPL is simulated one SPC instruction at a time without a
 * firmware image. CPU writes only update input latches; the IPL polls
 * those latches, acknowledges bytes, and writes them to A-RAM itself.
 *
 * Not modelled: the TEST register ($F0) and the SPC700's own cycle-level
 * bus interleaving. */
#include "snes.h"

#include <limits.h>
#include <setjmp.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#define PSW_N 0x80
#define PSW_V 0x40
#define PSW_P 0x20
#define PSW_B 0x10
#define PSW_H 0x08
#define PSW_I 0x04
#define PSW_Z 0x02
#define PSW_C 0x01

/* the DSP's face (snes_dsp.c) */
uint8_t snes_dsp_read(uint8_t at);
void snes_dsp_write(uint8_t at, uint8_t v);
void snes_dsp_sample(void);

static inline void smp_push_(uint8_t *sp, uint8_t v) {
    machine.smp.ram[0x100u | *sp] = v;
    (*sp)--;
}
static inline uint8_t smp_pop_(uint8_t *sp) {
    return machine.smp.ram[0x100u | ++*sp];
}

/* the opcode whose execution is reading: snes9x records IAPU.PC there
 * (apumem.h S9xAPUGetByte/Z, the two-slot wait-address shift) */
static uint16_t smp_op_pc;
static unsigned smp_dsp_early_ticks;

const uint8_t snes_smp_ipl_rom[64] = {
    0xCD,0xEF,0xBD,0xE8,0x00,0xC6,0x1D,0xD0,0xFC,0x8F,0xAA,0xF4,0x8F,
    0xBB,0xF5,0x78,0xCC,0xF4,0xD0,0xFB,0x2F,0x19,0xEB,0xF4,0xD0,0xFC,
    0x7E,0xF4,0xD0,0x0B,0xE4,0xF5,0xCB,0xF4,0xD7,0x00,0xFC,0xD0,0xF3,
    0xAB,0x01,0x10,0xEF,0x7E,0xF4,0x10,0xEB,0xBA,0xF6,0xDA,0x00,0xBA,
    0xF4,0xC4,0xF4,0xDD,0x5D,0xD0,0xDB,0x1F,0x00,0x00,0xC0,0xFF
};

/* Instruction-internal clock position (12-clock half-units) and the
 * mid-instruction yield used by bsnes synchronize_cpu() inside port
 * accesses.  The interpreter executes instructions atomically, so a port
 * access that yields aborts the instruction (longjmp) with the elapsed
 * half-cycles charged to the clock debt; it is re-executed on resume and
 * the already-consumed part is skipped for yield checks. */
static unsigned smp_pos2;
static jmp_buf smp_yield_env;
static int smp_yield_armed;

static void smp_port_yield_check(unsigned pos2, unsigned den) {
    if (!smp_yield_armed) return;
    if (pos2 <= machine.smp.pause2) return;
    const unsigned elapsed = pos2 - machine.smp.pause2;
    if (2 * (__int128)machine.smp.debt <= (__int128)elapsed * (__int128)den) {
        smp_pos2 = pos2;
        longjmp(smp_yield_env, 1);
    }
}

/* the registers ($00F0-$00FF) and the IPL window */
static uint8_t smp_read_special(uint16_t at) {
    switch (at & 0xFFF0u) {
    case 0x00F0:
        switch (at & 0xF) {
        case 1: return machine.smp.control;
        case 2: return machine.smp.dsp_addr;
        case 3:
            if (!machine.s9x_idle_skip) { snes_dsp_tick(); smp_dsp_early_ticks++; }
            return snes_dsp_read(machine.smp.dsp_addr);
        case 4: case 5: case 6: case 7:
            if (!machine.s9x_idle_skip) {
                const unsigned den = machine.pal ? 21281370u : 21477272u;
                smp_port_yield_check(smp_pos2, den);
            }
            /* snes9x's SPC700_SHUTDOWN: a port read marks the reader's PC
             * (apumem.h S9xAPUGetByte/Z, the two-slot shift) */
            if (machine.s9x_idle_skip) {
                machine.smp_wait_addr2 = machine.smp_wait_addr1;
                machine.smp_wait_addr1 = smp_op_pc;
            }
            return machine.smp.ports_in[at & 3];
        case 0xD: case 0xE: case 0xF: { /* 4-bit counter, cleared by the read */
            if (machine.s9x_idle_skip) {
                machine.smp_wait_addr2 = machine.smp_wait_addr1;
                machine.smp_wait_addr1 = smp_op_pc;
            }
            /* Under the snes9x compat profile, the WIP ticks increment
             * IAPU.RAM[0xFD+t] in place and S9xAPUGetByte clears it on read;
             * hardware mode keeps timer_out separate from SPC RAM. */
            uint8_t *o = machine.s9x_idle_skip
                ? &machine.smp.ram[(at & 0xF) + 0xF0]
                : &machine.smp.timer_out[(at & 0xF) - 0xD];
            const uint8_t v = (uint8_t)(*o & 0xF);
            *o = 0;
            return v;
        }
        case 0: return 0; /* TEST */
        default: break;   /* $F8-$FC: plain RAM */
        }
        break;
    default:
        if (at >= 0xFFC0 && (machine.smp.control & 0x80))
            return machine.s9x_idle_skip ? 0 : snes_smp_ipl_rom[at - 0xFFC0];
        break;
    }
    return machine.smp.ram[at];
}

/* A read, almost always of plain RAM: that case stays in line. */
static inline uint8_t smp_read(uint16_t at) {
#if defined(__GNUC__)
    if (__builtin_expect((at & 0xFFF0u) != 0x00F0u && at < 0xFFC0u, 1))
#else
    if ((at & 0xFFF0u) != 0x00F0u && at < 0xFFC0u)
#endif
        return machine.smp.ram[at];
    return smp_read_special(at);
}

/* DEEPEEL_SNES_SPC_STATS, asked once: these probes sit on register writes. */
static int spc_stats(void) {
    static int on = -1;
    if (on < 0) on = getenv("DEEPEEL_SNES_SPC_STATS") != NULL;
    return on;
}

/* $F1: a timer's run bit going up restarts its stage and its output; bits 4
 * and 5 clear the CPU's bytes on ports 0/1 and 2/3 */
static void smp_control(uint8_t v) {
    snes_smp_t *s = &machine.smp;
    if (spc_stats())
        fprintf(stderr, "SPCF1 f=%u l=%u ctrl=%02x\n", machine.frames, machine.scanline, v);
    for (unsigned t = 0; t < 3; t++)
        if ((v & ~s->control) & (1u << t)) {
            s->timer_phase[t] = s->timer_out[t] = s->wip_phase[t] = 0;
            /* snes9x clears IAPU.RAM[0xFD+t] on the rising enable edge
             * (apu.cpp S9xSetAPUControl) */
            if (machine.s9x_idle_skip) s->ram[0xFD + t] = 0;
        }
    if (v & 0x10) {
        s->ports_in[0] = s->ports_in[1] = 0;
        /* snes9x clears the A-RAM latches too (apu.cpp S9xSetAPUControl);
         * the SPC700's own port reads see them through the RAM there. */
        if (machine.s9x_idle_skip) s->ram[0xF4] = s->ram[0xF5] = 0;
    }
    if (v & 0x20) {
        s->ports_in[2] = s->ports_in[3] = 0;
        if (machine.s9x_idle_skip) s->ram[0xF6] = s->ram[0xF7] = 0;
    }
    s->control = v;
}

static void smp_write(uint16_t at, uint8_t v) {
    if (machine.dsp_idle_pending && !machine.s9x_idle_skip && at <= 3)
        snes_dsp_flush_idle();
    if (!machine.s9x_idle_skip && at >= 0xF4 && at <= 0xF7) {
        const unsigned den = machine.pal ? 21281370u : 21477272u;
        smp_port_yield_check(smp_pos2, den);
    }
    /* The DSP sees the underlying RAM even where the SPC700 sees I/O —
     * except under the snes9x profile, whose S9xAPUSetByte (apumem.h)
     * routes $F3 (DSP data), $F4-$F7 (output ports) and $FD-$FF (timer
     * counters) to their registers without touching the A-RAM; $F1
     * (control), $F2 (DSP address) and $F8-$FC are stored. */
    const int skip_ports = !machine.spc_ports_in_ram && at >= 0xF4 && at <= 0xF7;
    const int skip_s9x = machine.s9x_idle_skip &&
        (at == 0xF3 || (at >= 0xFD && at <= 0xFF));
    if (!skip_ports && !skip_s9x) {
        SNES_SINK(smp_store, at, v);   /* before the store: the sink sees the previous byte */
        machine.smp.ram[at] = v;
    }
    switch (at & 0xFFF0u) {
    case 0x00F0:
        if ((at & 0xF) >= 0xA && (at & 0xF) <= 0xC && spc_stats())
            fprintf(stderr, "SPCTGT f=%u l=%u reg=%x v=%02x\n",
                    machine.frames, machine.scanline, at & 0xF, v);
        switch (at & 0xF) {
        case 1: smp_control(v); return;
        case 2: machine.smp.dsp_addr = v; return;
        case 3:
            if (!machine.s9x_idle_skip) { snes_dsp_tick(); smp_dsp_early_ticks++; }
            snes_dsp_write(machine.smp.dsp_addr, v);
            return;
        case 4: case 5: case 6: case 7:
            machine.smp.ports_out[at & 3] = v;
            {
                FILE *tf = snes_apu_trace_file();
                if (tf) fprintf(tf, "S c=%u s=%llu l=%u f=%u p=%u v=%02x a=%u\n",
                                machine.cpu.cycles, (unsigned long long)machine.smp.spc_cycles,
                                machine.scanline, machine.frames, at & 3, v, (uint32_t)machine.cpu.cycles * 6u);
            }
            return;
        case 0xD: case 0xE: case 0xF:
            return; /* the counters are read-only */
        default: break; /* $F0, $F8-$FC: plain RAM */
        }
        break;
    default: break; /* writes under the IPL ROM land in the RAM */
    }
}

/* the flag and arithmetic helpers run on the interpreter's locals */
static void nz(uint8_t v, uint8_t *psw) {
    *psw &= (uint8_t)~(PSW_N | PSW_Z);
    if (!v) *psw |= PSW_Z;
    if (v & 0x80) *psw |= PSW_N;
}
static void nz16(uint16_t v, uint8_t *psw) {
    *psw &= (uint8_t)~(PSW_N | PSW_Z);
    if (!v) *psw |= PSW_Z;
    if (v & 0x8000) *psw |= PSW_N;
}
static uint8_t adc(uint8_t a, uint8_t m, uint8_t *psw) {
    const unsigned r = a + m + (*psw & PSW_C);
    *psw &= (uint8_t)~(PSW_C | PSW_V | PSW_H);
    if (((a ^ r) & (m ^ r) & 0x80)) *psw |= PSW_V;
    if ((a ^ m ^ r) & 0x10) *psw |= PSW_H;
    if (r > 0xFF) *psw |= PSW_C;
    nz((uint8_t)r, psw);
    return (uint8_t)r;
}
static uint8_t sbc(uint8_t a, uint8_t m, uint8_t *psw) {
    const unsigned r = a - m - !(*psw & PSW_C);
    *psw &= (uint8_t)~(PSW_C | PSW_V | PSW_H);
    if (((a ^ r) & (a ^ m) & 0x80)) *psw |= PSW_V;
    if (!((a ^ m ^ r) & 0x10)) *psw |= PSW_H;
    if (!(r & 0x100)) *psw |= PSW_C;
    nz((uint8_t)r, psw);
    return (uint8_t)r;
}
static uint8_t cmpv(uint8_t reg, uint8_t m, uint8_t *psw) {
    *psw &= (uint8_t)~PSW_C;
    if (reg >= m) *psw |= PSW_C;
    nz((uint8_t)(reg - m), psw);
    return (uint8_t)(reg - m); /* for N/Z only, never stored */
}

/* snes9x's APUShutdown (spc700.cpp): a taken branch onto the last port or
 * timer reader spends the spin counter, and at zero — ICPU.CPUExecuting
 * stands only inside WAI — both clocks jump to the event horizon: the SPC
 * stops granting instructions for the rest of this sync and the S-CPU ends
 * its slice. */
/* per-frame S-SMP throttle counters (diagnosis only, stderr) */
static unsigned smp_stat_ops, smp_stat_wakes, smp_stat_freezes;
static unsigned smp_stat_guard, smp_stat_starve, smp_stat_cost;
static int smp_stat_mincredit;
static uint64_t smp_stat_ticks;
void snes_smp_frame_stats(unsigned frame) {
    static int on = -1;
    if (on == -1) on = getenv("DEEPEEL_SNES_SPC_STATS") != NULL;
    if (on && (machine.s9x_idle_skip)) {
        fprintf(stderr, "SPCSTAT f=%u ops=%u wakes=%u freezes=%u pc=%04x halt=%u ctrl=%02x frozen=%u tick=%llu wait=%u skip=%u\n",
                frame, smp_stat_ops, smp_stat_wakes, smp_stat_freezes,
                machine.smp.pc, machine.smp.halted, machine.smp.control, machine.smp_frozen,
                (unsigned long long)smp_stat_ticks, machine.cpu.waiting, machine.smp_skip_sync);
        static int cpulo, cpuhi = -1;
        if (cpuhi == -1) {
            const char *range = getenv("DEEPEEL_SNES_CPU_PROBE");
            cpulo = range ? atoi(range) : 55;
            cpuhi = range ? (unsigned)atoi(range + 1 + strcspn(range, ":")) : 65;
        }
        if (machine.frames >= (unsigned)cpulo && machine.frames <= (unsigned)cpuhi)
            fprintf(stderr, "CPUWAIT f=%u waddr=%06x wcount=%u halted=%u pc=%06x slow=%u\n",
                    machine.frames, machine.cpu_wait_addr, machine.cpu_wait_counter,
                    machine.cpu.halted, machine.cpu.pc, machine.cpu.slow);
        if (smp_stat_ops == 0 && smp_stat_ticks > 1000)
            fprintf(stderr, "SPCDRY f=%u guard=%u starve=%u cost=%u mincredit=%d credit=%d\n",
                    frame, smp_stat_guard, smp_stat_starve, smp_stat_cost,
                    smp_stat_mincredit, (int)machine.smp.credit);
    }
    smp_stat_ops = smp_stat_wakes = smp_stat_freezes = 0;
    smp_stat_guard = smp_stat_starve = smp_stat_cost = 0;
    smp_stat_mincredit = 0;
    smp_stat_ticks = 0;
}

static int smp_compat_cpu_idle;

static void smp_shutdown_check(uint16_t target) {
    if (!machine.s9x_idle_skip) return;
    if (target != machine.smp_wait_addr1 && target != machine.smp_wait_addr2) return;
    if (machine.smp_wait_counter == 0) {
        if (!smp_compat_cpu_idle) {
            /* ICPU.CPUExecuting stands: snes9x freezes only the S-SMP here
             * (IAPU.APUExecuting = FALSE, spc700.cpp APUShutdown) until the
             * next timer target hit or CPU port access sets it back; the
             * 65816 does NOT jump to NextEvent, and APU.Cycles stays frozen
             * until hblank_end resets it to 0 (i386/cpuexec.S:377). */
            smp_stat_freezes++;
            machine.smp_frozen = 1;
        } else {
            /* in WAI (CPUExecuting clear) snes9x does not freeze: it jumps
             * both clocks to the line event (APU.Cycles = CPU.Cycles =
             * CPU.NextEvent), so the SPC loses the rest of the line — about
             * one spin iteration per scanline */
            machine.smp_skip_sync = 1;
        }
    } else if (machine.smp_wait_counter > 1) machine.smp_wait_counter = 1;
    else machine.smp_wait_counter--;
}

/* cycles per opcode; a taken branch adds 2 */
static const uint8_t smp_cycles[256] = {
    2,8,4,5,3,4,3,6, 2,6,5,4,5,4,6,8,    2,8,4,5,4,5,5,6, 5,5,6,5,2,2,4,6,
    2,8,4,5,3,4,3,6, 2,6,5,4,5,4,5,4,    2,8,4,5,4,5,5,6, 5,5,6,5,2,2,3,8,
    2,8,4,5,3,4,3,6, 2,6,4,4,5,4,6,6,    2,8,4,5,4,5,5,6, 5,5,4,5,2,2,4,3,
    2,8,4,5,3,4,3,6, 2,6,4,4,5,4,5,5,    2,8,4,5,4,5,5,6, 5,5,5,5,2,2,3,6,
    2,8,4,5,3,4,3,6, 2,6,5,4,5,2,4,5,    2,8,4,5,4,5,5,6, 5,5,5,5,2,2,12,5,
    3,8,4,5,3,4,3,6, 2,6,4,4,5,2,4,4,    2,8,4,5,4,5,5,6, 5,5,5,5,2,2,3,4,
    3,8,4,5,4,5,4,7, 2,5,6,4,5,2,4,9,    2,8,4,5,5,6,6,7, 4,5,4,5,2,2,6,3,
    2,8,4,5,3,4,3,6, 2,4,5,3,4,3,4,3,    2,8,4,5,4,5,5,6, 3,4,5,4,2,2,4,3,
};

static inline unsigned smp_instruction_cycles(uint8_t op) {
    /* MOVW dp,YA reads the low byte before the two writes. */
    return smp_cycles[op] + (op == 0xDA && !machine.s9x_idle_skip);
}

/* A PC gets one copy of the SPC700 decoder per opcode: with the opcode
 * constant the range test and the switches fold away. */
#if (defined(__x86_64__) || defined(__aarch64__)) && defined(__GNUC__)
#define SMP_WIDE_DECODE 1
#define SMP_INLINE inline __attribute__((always_inline))
#else
#define SMP_WIDE_DECODE 0
#define SMP_INLINE
#endif

static inline void smp_cycle_tick(void);
/* the instruction `op`, already fetched (`pc` is past it), its cycles
 * returned; the hot state lives in locals and commits at the end, as the
 * 65816 interpreter's does */
static SMP_INLINE unsigned smp_exec(const uint8_t op, uint16_t pc) {
    smp_pos2 = 2; /* the opcode fetch already took one 24-clock cycle */
    unsigned ticks_done = 0;
    if (!machine.s9x_idle_skip) { smp_cycle_tick(); ticks_done = 1; }
    uint8_t a_ = machine.smp.a, x_ = machine.smp.x, y_ = machine.smp.y;
    uint8_t psw_ = machine.smp.psw, sp_ = machine.smp.sp;
#define SMP_TICK() do { if (!machine.s9x_idle_skip) { smp_cycle_tick(); ticks_done++; } } while (0)
#define RD(at) ({ const uint16_t ra_ = (uint16_t)(at); smp_pos2 += 1; \
                  const uint8_t rv_ = smp_read(ra_); smp_pos2 += 1; SMP_TICK(); rv_; })
#define WR(at, v) do { const uint16_t wa_ = (uint16_t)(at); \
                       const uint8_t wv_ = (uint8_t)(v); \
                       smp_pos2 += 2; smp_write(wa_, wv_); SMP_TICK(); } while (0)
#define P8() RD(pc++)
#define P16() ({ const uint8_t plo_ = RD(pc++); (uint16_t)(plo_ | RD(pc++) << 8); })
/* direct page: the offset wraps inside the page PSW.P selects */
#define DP(o) ((uint16_t)((psw_ & PSW_P ? 0x100u : 0u) | (uint8_t)(o)))
#define IO() do { smp_pos2 += 2; SMP_TICK(); } while (0)
#define PTR(o) ({ const unsigned po_ = (o); const uint8_t ql_ = RD(DP(po_)); \
                  (uint16_t)(ql_ | RD(DP(po_ + 1)) << 8); })
#define WORD(at) ({ const uint16_t wa_ = (at); const uint8_t wl_ = RD(wa_); \
                    (uint16_t)(wl_ | RD(wa_ + 1) << 8); })
#define PUSH(v) smp_push_(&sp_, (uint8_t)(v))
#define POP() smp_pop_(&sp_)
#define CALL(to) do { const uint16_t to_ = (to); PUSH(pc >> 8); PUSH(pc); pc = to_; } while (0)
#define BRANCH(c) do { const int8_t off_ = (int8_t)P8(); \
                       if (c) { pc = (uint16_t)(pc + off_); cyc += 2; } } while (0)
/* the six conditional branches snes9x arms with APUShutdown (BVC/BVS and
 * the BBS/BBC/CBNE/DBNE forms stand bare in 1.43) */
#define BRANCH_S(c) do { const unsigned base_ = cyc; BRANCH(c); \
                         if (cyc != base_) smp_shutdown_check(pc); } while (0)
#define SETF(f, c) (psw_ = (uint8_t)((c) ? psw_ | (f) : psw_ & ~(f)))
/* the loads set N and Z, as every move into a register but SP does */
#define LOAD(r, v) do { r = (v); nz(r, &psw_); } while (0)
/* read-modify-write: the new byte sets N and Z */
#define MODIFY(at, expr) do { const uint16_t ma_ = (at); uint8_t m = RD(ma_); \
                              m = (uint8_t)(expr); WR(ma_, m); nz(m, &psw_); } while (0)
    unsigned cyc = smp_instruction_cycles(op);
    const unsigned lo = op & 0x1F;

    /* ---- the ALU matrix: OR 0x, AND 2x, EOR 4x, CMP 6x, ADC 8x, SBC Ax,
     * the same twelve operand forms each.  The three memory-destination
     * forms encode the source operand first; (X),(Y) sit in the direct
     * page.  CMP writes nothing back. ---- */
    if (op < 0xC0 && ((lo >= 0x04 && lo <= 0x09) || (lo >= 0x14 && lo <= 0x19))) {
        uint8_t src = 0;
        int dst = -1; /* -1: the accumulator */
        switch (lo) {
        case 0x04: src = RD(DP(P8())); break;
        case 0x05: src = RD(P16()); break;
        case 0x06: IO(); src = RD(DP(x_)); break;
        case 0x07: { const uint8_t d = P8(); IO(); src = RD(PTR(d + x_)); } break;
        case 0x08: src = P8(); break;
        case 0x09: src = RD(DP(P8())); dst = DP(P8()); break;
        case 0x14: { const uint8_t d = P8(); IO(); src = RD(DP(d + x_)); } break;
        case 0x15: { const uint16_t w = P16(); IO(); src = RD(w + x_); } break;
        case 0x16: { const uint16_t w = P16(); IO(); src = RD(w + y_); } break;
        case 0x17: { const uint8_t d = P8(); IO(); src = RD(PTR(d) + y_); } break;
        case 0x18: src = P8(); dst = DP(P8()); break;
        case 0x19: IO(); src = RD(DP(y_)); dst = DP(x_); break;
        }
        uint8_t v = dst < 0 ? a_ : RD(dst);
        switch (op >> 5) {
        case 0: v |= src; nz(v, &psw_); break;
        case 1: v &= src; nz(v, &psw_); break;
        case 2: v ^= src; nz(v, &psw_); break;
        case 3: (void)cmpv(v, src, &psw_); if (dst >= 0) IO(); goto commit;
        case 4: v = adc(v, src, &psw_); break;
        default: v = sbc(v, src, &psw_); break;
        }
        if (dst < 0) a_ = v;
        else WR(dst, v);
        goto commit;
    }

    switch (op) {
    /* ---- the loads ---- */
    case 0xE8: LOAD(a_, P8()); break;
    case 0xE4: LOAD(a_, RD(DP(P8()))); break;
    case 0xF4: { const uint8_t d = P8(); IO(); LOAD(a_, RD(DP(d + x_))); } break;
    case 0xE5: LOAD(a_, RD(P16())); break;
    case 0xF5: { const uint16_t w = P16(); IO(); LOAD(a_, RD(w + x_)); } break;
    case 0xF6: { const uint16_t w = P16(); IO(); LOAD(a_, RD(w + y_)); } break;
    case 0xE7: { const uint8_t d = P8(); IO(); LOAD(a_, RD(PTR(d + x_))); } break;
    case 0xF7: { const uint8_t d = P8(); IO(); LOAD(a_, RD(PTR(d) + y_)); } break;
    case 0xE6: IO(); LOAD(a_, RD(DP(x_))); break;
    case 0xBF: IO(); LOAD(a_, RD(DP(x_))); x_++; IO(); break;
    case 0xCD: LOAD(x_, P8()); break;
    case 0xF8: LOAD(x_, RD(DP(P8()))); break;
    case 0xF9: { const uint8_t d = P8(); IO(); LOAD(x_, RD(DP(d + y_))); } break;
    case 0xE9: LOAD(x_, RD(P16())); break;
    case 0x8D: LOAD(y_, P8()); break;
    case 0xEB: LOAD(y_, RD(DP(P8()))); break;
    case 0xFB: { const uint8_t d = P8(); IO(); LOAD(y_, RD(DP(d + x_))); } break;
    case 0xEC: LOAD(y_, RD(P16())); break;
    case 0xBA: { const uint8_t d = P8(); const uint8_t lo = RD(DP(d)); IO();
                 const uint8_t hi = RD(DP(d + 1));
                 const uint16_t w = (uint16_t)(lo | (uint16_t)hi << 8);
                 a_ = (uint8_t)w; y_ = (uint8_t)(w >> 8); nz16(w, &psw_); } break;
    case 0x5D: IO(); LOAD(x_, a_); break;
    case 0x7D: IO(); LOAD(a_, x_); break;
    case 0xDD: IO(); LOAD(a_, y_); break;
    case 0xFD: IO(); LOAD(y_, a_); break;
    case 0x9D: IO(); LOAD(x_, sp_); break;
    case 0xBD: IO(); sp_ = x_; break;

    /* ---- the stores ---- */
    case 0xC4: { const uint8_t d = P8(); (void)RD(DP(d)); WR(DP(d), a_); } break;
    case 0xD4: { const uint8_t d = P8(); IO(); (void)RD(DP(d + x_)); WR(DP(d + x_), a_); } break;
    case 0xC5: { const uint16_t w = P16(); (void)RD(w); WR(w, a_); } break;
    case 0xD5: { const uint16_t w = P16(); IO(); (void)RD(w + x_); WR(w + x_, a_); } break;
    case 0xD6: { const uint16_t w = P16(); IO(); (void)RD(w + y_); WR(w + y_, a_); } break;
    case 0xC6: IO(); (void)RD(DP(x_)); WR(DP(x_), a_); break;
    case 0xAF: IO(); IO(); WR(DP(x_), a_); x_++; break;
    case 0xC7: { const uint8_t d = P8(); IO(); const uint16_t at = PTR(d + x_);
                 (void)RD(at); WR(at, a_); } break;
    case 0xD7: { const uint8_t d = P8(); const uint16_t p = PTR(d); IO();
                 const uint16_t at = (uint16_t)(p + y_);
                 (void)RD(at); WR(at, a_); } break;
    case 0x8F: { const uint8_t v = P8(); const uint8_t d = P8();
                 (void)RD(DP(d)); WR(DP(d), v); } break;   /* #i, d */
    case 0xFA: { const uint8_t v = RD(DP(P8())); WR(DP(P8()), v); } break; /* src, dst */
    case 0xCB: { const uint8_t d = P8(); (void)RD(DP(d)); WR(DP(d), y_); } break;
    case 0xCC: { const uint16_t w = P16(); (void)RD(w); WR(w, y_); } break;
    case 0xD8: { const uint8_t d = P8(); (void)RD(DP(d)); WR(DP(d), x_); } break;
    case 0xC9: { const uint16_t w = P16(); (void)RD(w); WR(w, x_); } break;
    case 0xD9: { const uint8_t d = P8(); IO(); (void)RD(DP(d + y_)); WR(DP(d + y_), x_); } break;
    case 0xDB: { const uint8_t d = P8(); IO(); (void)RD(DP(d + x_)); WR(DP(d + x_), y_); } break;
    case 0xDA: {
        const uint8_t d = P8();
        if (!machine.s9x_idle_skip) (void)RD(DP(d));
        WR(DP(d), a_);
        WR(DP(d + 1), y_);
        break;
    }

    /* ---- the shifts and the inc/dec ---- */
#define ASL_(v) (SETF(PSW_C, (v) & 0x80), (v) << 1)
#define LSR_(v) (SETF(PSW_C, (v) & 1), (v) >> 1)
#define ROL_(v) ({ const unsigned c_ = psw_ & PSW_C; SETF(PSW_C, (v) & 0x80); (v) << 1 | c_; })
#define ROR_(v) ({ const unsigned c_ = psw_ & PSW_C; SETF(PSW_C, (v) & 1); (v) >> 1 | c_ << 7; })
#define SHIFT(base, f) \
    case base + 0x0B: MODIFY(DP(P8()), f(m)); break; \
    case base + 0x1B: { const uint8_t d = P8(); IO(); MODIFY(DP(d + x_), f(m)); } break; \
    case base + 0x0C: MODIFY(P16(), f(m)); break; \
    case base + 0x1C: LOAD(a_, (uint8_t)f(a_)); break;
    SHIFT(0x00, ASL_)
    SHIFT(0x20, ROL_)
    SHIFT(0x40, LSR_)
    SHIFT(0x60, ROR_)
    case 0xAB: MODIFY(DP(P8()), m + 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++; break;
    case 0xBB: { const uint8_t d = P8(); IO(); MODIFY(DP(d + x_), m + 1); } if (machine.s9x_idle_skip) machine.smp_wait_counter++; break;
    case 0xAC: MODIFY(P16(), m + 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++; break;
    case 0x8B: MODIFY(DP(P8()), m - 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++; break;
    case 0x9B: { const uint8_t d = P8(); IO(); MODIFY(DP(d + x_), m - 1); } if (machine.s9x_idle_skip) machine.smp_wait_counter++; break;
    case 0x8C: MODIFY(P16(), m - 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++; break;
    case 0xBC: LOAD(a_, a_ + 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++; break;
    case 0x9C: LOAD(a_, a_ - 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++; break;
    case 0x3D: LOAD(x_, x_ + 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++; break;
    case 0x1D: LOAD(x_, x_ - 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++; break;
    case 0xFC: LOAD(y_, y_ + 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++; break;
    case 0xDC: LOAD(y_, y_ - 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++; break;
    case 0x3A: case 0x1A: { /* INCW/DECW dp */
        const uint8_t d = P8();
        const uint16_t w = (uint16_t)(RD(DP(d)) + (op == 0x3A ? 1 : -1));
        const uint8_t lo = (uint8_t)w;
        WR(DP(d), lo);
        const uint8_t hi = (uint8_t)((uint8_t)(w >> 8) + RD(DP(d + 1)));
        WR(DP(d + 1), hi);
        nz16((uint16_t)(lo | (uint16_t)hi << 8), &psw_);
        break;
    }

    /* ---- the 16-bit ALU and the X/Y compares ---- */
    case 0x7A: { const uint8_t d = P8(); const unsigned lo = RD(DP(d)); IO();
                 const unsigned m = lo | (unsigned)RD(DP(d + 1)) << 8;
                 const unsigned ya = (unsigned)y_ << 8 | a_;
                 const unsigned r = ya + m;
                 SETF(PSW_V, (ya ^ r) & (m ^ r) & 0x8000);
                 SETF(PSW_H, (ya ^ m ^ r) & 0x1000);
                 SETF(PSW_C, r > 0xFFFF);
                 y_ = (uint8_t)(r >> 8); a_ = (uint8_t)r;
                 nz16((uint16_t)r, &psw_); } break;
    case 0x9A: { const uint8_t d = P8(); const unsigned lo = RD(DP(d)); IO();
                 const unsigned m = lo | (unsigned)RD(DP(d + 1)) << 8;
                 const unsigned ya = (unsigned)y_ << 8 | a_;
                 const unsigned r = ya - m;
                 SETF(PSW_V, (ya ^ r) & (ya ^ m) & 0x8000);
                 SETF(PSW_H, !((ya ^ m ^ r) & 0x1000));
                 SETF(PSW_C, ya >= m);
                 y_ = (uint8_t)(r >> 8); a_ = (uint8_t)r;
                 nz16((uint16_t)r, &psw_); } break;
    case 0x5A: { const uint8_t d = P8(); const unsigned lo = RD(DP(d));
                 const unsigned m = lo | (unsigned)RD(DP(d + 1)) << 8;
                 const unsigned ya = (unsigned)y_ << 8 | a_;
                 SETF(PSW_C, ya >= m);
                 nz16((uint16_t)(ya - m), &psw_); } break;
    case 0xC8: (void)cmpv(x_, P8(), &psw_); break;
    case 0x3E: (void)cmpv(x_, RD(DP(P8())), &psw_); break;
    case 0x1E: (void)cmpv(x_, RD(P16()), &psw_); break;
    case 0xAD: (void)cmpv(y_, P8(), &psw_); break;
    case 0x7E: (void)cmpv(y_, RD(DP(P8())), &psw_); break;
    case 0x5E: (void)cmpv(y_, RD(P16()), &psw_); break;

    /* ---- the special arithmetic ---- */
    case 0xCF: { const unsigned r = y_ * a_;                          /* MUL */
                 y_ = (uint8_t)(r >> 8); a_ = (uint8_t)r;
                 nz(y_, &psw_); } break;
    case 0x9E: { /* DIV, with the hardware's out-of-range quotient */
        const unsigned ya = (unsigned)y_ << 8 | a_;
        SETF(PSW_H, (y_ & 15) >= (x_ & 15));
        SETF(PSW_V, y_ >= x_);
        if (y_ < (unsigned)x_ << 1) {
            a_ = (uint8_t)(ya / x_);
            y_ = (uint8_t)(ya % x_);
        } else {
            const unsigned over = ya - ((unsigned)x_ << 9);
            a_ = (uint8_t)(255u - over / (256u - x_));
            y_ = (uint8_t)(x_ + over % (256u - x_));
        }
        nz(a_, &psw_);
        break;
    }
    case 0x9F: LOAD(a_, a_ >> 4 | a_ << 4); break;                    /* XCN */
    case 0xDF: /* DAA */
        if ((psw_ & PSW_C) || a_ > 0x99) { a_ += 0x60; psw_ |= PSW_C; }
        if ((psw_ & PSW_H) || (a_ & 0x0F) > 9) a_ += 0x06;
        nz(a_, &psw_);
        break;
    case 0xBE: /* DAS */
        if (!(psw_ & PSW_C) || a_ > 0x99) { a_ -= 0x60; psw_ &= (uint8_t)~PSW_C; }
        if (!(psw_ & PSW_H) || (a_ & 0x0F) > 9) a_ -= 0x06;
        nz(a_, &psw_);
        break;

    /* ---- the flags ---- */
    case 0x60: psw_ &= (uint8_t)~PSW_C; break; /* CLRC */
    case 0x80: psw_ |= PSW_C; break;           /* SETC */
    case 0xED: psw_ ^= PSW_C; break;           /* NOTC */
    case 0xE0: psw_ &= (uint8_t)~(PSW_V | PSW_H); break; /* CLRV */
    case 0x20: psw_ &= (uint8_t)~PSW_P; break; /* CLRP */
    case 0x40: psw_ |= PSW_P; break;           /* SETP */
    case 0xA0: psw_ |= PSW_I; break;           /* EI */
    case 0xC0: psw_ &= (uint8_t)~PSW_I; break; /* DI */

    /* ---- the stack ---- */
    case 0x2D: PUSH(a_); break;
    case 0x4D: PUSH(x_); break;
    case 0x6D: PUSH(y_); break;
    case 0x0D: PUSH(psw_); break;
    case 0xAE: a_ = POP(); break;
    case 0xCE: x_ = POP(); break;
    case 0xEE: y_ = POP(); break;
    case 0x8E: psw_ = POP(); break;

    /* ---- the jumps and the calls ---- */
    case 0x5F: pc = P16(); break;
    case 0x1F: { const uint16_t w = P16(); pc = WORD((uint16_t)(w + x_));
                 SNES_SINK(smp_ind, w, pc); } break;
    case 0x3F: CALL(P16()); break;
    case 0x4F: CALL((uint16_t)(0xFF00u | P8())); break;               /* PCALL */
    case 0x01: case 0x11: case 0x21: case 0x31: case 0x41: case 0x51:
    case 0x61: case 0x71: case 0x81: case 0x91: case 0xA1: case 0xB1:
    case 0xC1: case 0xD1: case 0xE1: case 0xF1:                       /* TCALL */
        CALL(WORD((uint16_t)(0xFFDEu - 2u * (op >> 4))));
        break;
    case 0x6F: { const uint8_t l = POP(); pc = (uint16_t)(l | POP() << 8); } break; /* RET */
    case 0x7F: { psw_ = POP();                                        /* RETI */
                 const uint8_t l = POP(); pc = (uint16_t)(l | POP() << 8); } break;
    case 0x0F: /* BRK */
        PUSH(pc >> 8); PUSH(pc); PUSH(psw_);
        psw_ = (uint8_t)((psw_ | PSW_B) & ~PSW_I);
        pc = WORD(0xFFDEu);
        break;

    /* ---- the branches ---- */
    case 0x10: BRANCH_S(!(psw_ & PSW_N)); break;
    case 0x30: BRANCH_S(psw_ & PSW_N); break;
    case 0x50: BRANCH(!(psw_ & PSW_V)); break;
    case 0x70: BRANCH(psw_ & PSW_V); break;
    case 0x90: BRANCH_S(!(psw_ & PSW_C)); break;
    case 0xB0: BRANCH_S(psw_ & PSW_C); break;
    case 0xD0: BRANCH_S(!(psw_ & PSW_Z)); break;
    case 0xF0: BRANCH_S(psw_ & PSW_Z); break;
    case 0x2F: { const int8_t off = (int8_t)P8(); pc = (uint16_t)(pc + off); } break; /* BRA, 4 */
    case 0xFE: y_--; BRANCH(y_); break;                               /* DBNZ Y */
    case 0x6E: { const uint16_t at = DP(P8());                        /* DBNZ dp */
                 const uint8_t v = (uint8_t)(RD(at) - 1);
                 WR(at, v);
                 BRANCH(v); } break;
    case 0x2E: { const uint8_t m = RD(DP(P8())); BRANCH_S(a_ != m); } break;    /* CBNE dp */
    case 0xDE: { const uint8_t d = P8(); IO(); const uint8_t m = RD(DP(d + x_));
                 BRANCH_S(a_ != m); } break;                                   /* CBNE dp+X */
    case 0x03: case 0x23: case 0x43: case 0x63:
    case 0x83: case 0xA3: case 0xC3: case 0xE3:
    case 0x13: case 0x33: case 0x53: case 0x73:
    case 0x93: case 0xB3: case 0xD3: case 0xF3: { /* BBS/BBC dp.b */
        const unsigned set = (RD(DP(P8())) >> (op >> 5)) & 1;
        BRANCH(op & 0x10 ? !set : set);
        break;
    }

    /* ---- the bit operations ---- */
    case 0x02: case 0x22: case 0x42: case 0x62:
    case 0x82: case 0xA2: case 0xC2: case 0xE2: {                     /* SET1 */
        const uint16_t at = DP(P8());
        WR(at, RD(at) | (1u << (op >> 5)));
        break;
    }
    case 0x12: case 0x32: case 0x52: case 0x72:
    case 0x92: case 0xB2: case 0xD2: case 0xF2: {                     /* CLR1 */
        const uint16_t at = DP(P8());
        WR(at, RD(at) & ~(1u << (op >> 5)));
        break;
    }
    case 0x0E: case 0x4E: { /* TSET1/TCLR1 abs: N/Z from A - m */
        const uint16_t at = P16();
        const uint8_t m = RD(at);
        nz((uint8_t)(a_ - m), &psw_);
        (void)RD(at);
        WR(at, op == 0x0E ? m | a_ : m & ~a_);
        break;
    }
    case 0x0A: case 0x2A: case 0x4A: case 0x6A:
    case 0x8A: case 0xAA: case 0xCA: case 0xEA: { /* 13-bit address, bit */
        const uint16_t w = P16();
        const uint16_t at = w & 0x1FFF;
        const unsigned bit = w >> 13;
        const uint8_t m = RD(at);
        const unsigned b = (m >> bit) & 1, c = psw_ & PSW_C;
        switch (op) {
        case 0x0A: SETF(PSW_C, c | b); break;                          /* OR1 */
        case 0x2A: SETF(PSW_C, c | !b); break;                         /* OR1 / */
        case 0x4A: SETF(PSW_C, c & b); break;                          /* AND1 */
        case 0x6A: SETF(PSW_C, c & !b); break;                         /* AND1 / */
        case 0x8A: SETF(PSW_C, c ^ b); break;                          /* EOR1 */
        case 0xAA: SETF(PSW_C, b); break;                              /* MOV1 C */
        case 0xCA: WR(at, (m & ~(1u << bit)) | c << bit); break;       /* MOV1 m.b */
        default: WR(at, m ^ (1u << bit)); break;                       /* NOT1 */
        }
        break;
    }

    /* ---- the stops and the nop ---- */
    case 0xEF: machine.smp.halted = 1; break;                          /* SLEEP */
    case 0xFF: machine.smp.halted = 2; break;                          /* STOP */
    default: break;                                                    /* NOP */
    }

commit:
    if (!machine.s9x_idle_skip) {
        while (ticks_done < cyc) { smp_cycle_tick(); ticks_done++; }
    }
    {
        FILE *tf = snes_apu_trace_file();
        if (tf) fprintf(tf, "O pc=%04x c=%u a=%u\n", smp_op_pc, cyc * 13u, (uint32_t)machine.cpu.cycles * 6u);
    }
    machine.smp.pc = pc;
    machine.smp.a = a_;
    machine.smp.x = x_;
    machine.smp.y = y_;
    machine.smp.sp = sp_;
    machine.smp.psw = psw_;
    return cyc;
#undef RD
#undef WR
#undef P8
#undef P16
#undef DP
#undef PTR
#undef WORD
#undef PUSH
#undef POP
#undef CALL
#undef BRANCH
#undef SETF
#undef LOAD
#undef MODIFY
#undef SMP_TICK
#undef ASL_
#undef LSR_
#undef ROL_
#undef ROR_
#undef SHIFT
}

/* one instruction, its cycles returned */
static unsigned smp_step(void) {
    const uint16_t pc = machine.smp.pc;
    smp_op_pc = pc;
    const uint8_t op = smp_read(pc);
#if SMP_WIDE_DECODE
#define SMP_1(n) case (n): return smp_exec((n), (uint16_t)(pc + 1));
#define SMP_4(n) SMP_1(n) SMP_1((n) + 1) SMP_1((n) + 2) SMP_1((n) + 3)
#define SMP_16(n) SMP_4(n) SMP_4((n) + 4) SMP_4((n) + 8) SMP_4((n) + 12)
#define SMP_64(n) SMP_16(n) SMP_16((n) + 16) SMP_16((n) + 32) SMP_16((n) + 48)
    switch (op) {
    SMP_64(0) SMP_64(64) SMP_64(128) SMP_64(192)
    }
    __builtin_unreachable();
#undef SMP_1
#undef SMP_4
#undef SMP_16
#undef SMP_64
#else
    return smp_exec(op, (uint16_t)(pc + 1));
#endif
}

void snes_smp_port_write(unsigned n, uint8_t v) {
    /* The S-CPU writes the input latch. Snes9x 1.43 (S9xSetPPU)
     * additionally mirrors that write into A-RAM and wakes the S-SMP. */
    machine.smp.ports_in[n] = v;
    if (machine.s9x_idle_skip) {
        machine.smp.ram[0xf4 + n] = v;
        machine.smp_wait_counter++;
        machine.smp_idle = 0;
        machine.smp_frozen = 0;
        smp_stat_wakes++;
    }
}

/* snes9x 1.43's live timers under movie replay are the inline WIP block of
 * i386/cpuexec.S .hblank_end (movie.cpp sets UseWIPAPUTiming from the SMV's
 * MOVIE_SYNC_WIP1TIMING flag, so the C S9xUpdateAPUTimer returns at its
 * head): T2 += 4 every scanline, T0/T1 += 1 on odd V_Counter only; a target
 * hit wraps the 4-bit output counter, re-arms the SPC (APUExecuting +
 * APUWaitCounter) and for T2 subtracts the target instead of clearing.  The
 * targets are the $FA-$FC bytes, 0 standing for 256 (apu.cpp
 * S9xSetAPUControl/S9xSetAPUDSP).  This cadence — not the hardware rates —
 * is what paces the reference's engine wake-ups (Illusion of Gaia's quiet
 * phase: one T0 hit every 512 lines). */
static uint16_t smp_wip_target(unsigned t) {
    const unsigned v = machine.smp.ram[0xfa + t];
    return v ? (uint16_t)v : 256;
}
static void smp_wip_hit(unsigned t) {
    machine.smp.timer_out[t] = (uint8_t)((machine.smp.timer_out[t] + 1) & 0xF);
    /* snes9x keeps the 4-bit outputs in IAPU.RAM[0xFD+t] (i386/cpuexec.S
     * WIP block writes them in place and S9xAPUGetByte clears on read) */
    machine.smp.ram[0xFD + t] = (uint8_t)((machine.smp.ram[0xFD + t] + 1) & 0xF);
    /* diagnosis only: date the timer hit (matches the reference harness's
     * DEEPEEL_SNES_WIP_TRACE record: frame, scanline, timer) */
    {
        static FILE *wf;
        static int wf_tried;
        if (!wf_tried) {
            wf_tried = 1;
            const char *p = getenv("DEEPEEL_SNES_WIP_TRACE");
            if (p) wf = fopen(p, "wb");
        }
        if (wf) {
            const uint32_t rec[3] = { machine.frames, machine.scanline, t };
            fwrite(rec, 4, 3, wf);
        }
    }
    machine.smp_wait_counter++;
    machine.smp_idle = 0;
    machine.smp_frozen = 0;
    smp_stat_wakes++;
}
/* Keep the master-clock offset in the former billing accumulator's slot.
 * Legacy snapshots stored a nonnegative fractional remainder below 2^25
 * there. Start their next scheduled instruction at the scanline origin. */
#define S9X_APU_CLOCK_BIAS INT32_C(0x40000000)

static int32_t smp_compat_next(void) {
    const uint32_t saved = machine.smp.compat_clock;
    return saved >= S9X_APU_CLOCK_BIAS / 2 ? (int32_t)saved - S9X_APU_CLOCK_BIAS : 0;
}

static void smp_compat_set_next(int32_t clock) {
    machine.smp.compat_clock = (uint32_t)(clock + S9X_APU_CLOCK_BIAS);
}

void snes_smp_wip_line(unsigned master_clocks, unsigned vc) {
    if (!machine.s9x_idle_skip) return;
    /* i386/cpuexec.S:372-378: at hblank_end, if APUExecuting is clear,
     * snes9x resets APU.Cycles = 0 before the WIP timer block runs. */
    const int stopped = machine.smp_frozen || machine.smp.halted;
    smp_compat_set_next(stopped ? 0 : smp_compat_next() - (int32_t)master_clocks);
    /* i386/cpuexec.S .hblank_end, WIP timing (this movie's SyncFlags carry
     * MOVIE_SYNC_WIP1TIMING): T2 gains 4 per scanline against its target;
     * T0/T1 gain 1 on the odd post-increment V_Counter.  A target hit
     * (0 = 256) bumps the 4-bit output and restarts the stage; the C++
     * twin is cpuexec.cpp:395 but the asm block is what links. */
    if (machine.smp.control & 4u) {
        machine.smp.wip_phase[2] = (uint16_t)(machine.smp.wip_phase[2] + 4);
        while (machine.smp.wip_phase[2] >= smp_wip_target(2)) {
            machine.smp.wip_phase[2] =
                (uint16_t)(machine.smp.wip_phase[2] - smp_wip_target(2));
            smp_wip_hit(2);
        }
    }
    if (vc & 1u) {
        for (unsigned t = 0; t < 2; t++) {
            if (!(machine.smp.control & (1u << t))) continue;
            if (++machine.smp.wip_phase[t] >= smp_wip_target(t)) {
                machine.smp.wip_phase[t] = 0;
                smp_wip_hit(t);
            }
        }
    }
}

/* the timers tick at 8 kHz (T0/T1) and 64 kHz (T2); the outputs count at
 * source/target (0 = 256) while the run bits of $F1 stand.  Under the
 * compat profile the WIP per-scanline cadence above replaces them. */
static void smp_tick8k(void) {
    for (unsigned t = 0; t < 2; t++) {
        if (!(machine.smp.control & (1u << t))) continue;
        /* an 8-bit stage against the target (0 = 256): a target lowered
         * under it is met after the wrap */
        if ((uint8_t)++machine.smp.timer_phase[t] == machine.smp.ram[0xFA + t]) {
            machine.smp.timer_phase[t] = 0;
            machine.smp.timer_out[t]++;
            /* a target hit re-arms the SPC (apu.cpp S9xUpdateAPUTimer) */
            if (machine.s9x_idle_skip) {
                machine.smp_wait_counter++;
                machine.smp_idle = 0;
                machine.smp_frozen = 0;
            }
        }
    }
}
static void smp_tick64k(void) {
    if (!(machine.smp.control & 4)) return;
    if ((uint8_t)++machine.smp.timer_phase[2] == machine.smp.ram[0xFC]) {
        machine.smp.timer_phase[2] = 0;
        machine.smp.timer_out[2]++;
        if (machine.s9x_idle_skip) {
            machine.smp_wait_counter++;
            machine.smp_idle = 0;
            machine.smp_frozen = 0;
        }
    }
}

static inline void smp_cycle_tick(void) {
    snes_smp_t *s = &machine.smp;
    s->spc_cycles++;
    if (++s->tick64k == 16) {
        s->tick64k = 0;
        if (s->control & 4) smp_tick64k();
    }
    if (++s->tick8k == 128) {
        s->tick8k = 0;
        if (s->control & 3) smp_tick8k();
    }
    if (smp_dsp_early_ticks) smp_dsp_early_ticks--;
    else snes_dsp_tick();
    s->dsp_acc = (s->dsp_acc + 1) & 31u;
}

void snes_smp_ipl_start(void) {
    machine.smp.pc = 0xFFC0;
}

static int smp_in_ipl(const snes_smp_t *s) {
    return s->pc >= 0xFFC0 && (s->control & 0x80);
}

/* Execute the IPL's clear loop, command parser and byte receiver. The
 * architectural PC selects which operation comes next so checkpoints also
 * preserve partially processed bytes, including the echo before the store. */
static unsigned smp_ipl_step(snes_smp_t *s, int credit, int32_t trace_clock) {
    unsigned cycles;
    uint16_t next;
    smp_op_pc = s->pc;
    switch (s->pc) {
    case 0xFFC0: cycles = 2; next = 0xFFC2; break;
    case 0xFFC2: cycles = 2; next = 0xFFC3; break;
    case 0xFFC3: cycles = 2; next = 0xFFC5; break;
    case 0xFFC5: cycles = 4; next = 0xFFC6; break;
    case 0xFFC6: cycles = 2; next = 0xFFC7; break;
    case 0xFFC7: next = (s->psw & PSW_Z) ? 0xFFC9 : 0xFFC5; cycles = next == 0xFFC5 ? 4 : 2; break;
    case 0xFFC9: cycles = 5; next = 0xFFCC; break;
    case 0xFFCC: cycles = 5; next = 0xFFCF; break;
    case 0xFFCF: cycles = 5; next = 0xFFD2; break;
    case 0xFFD2: next = (s->psw & PSW_Z) ? 0xFFD4 : 0xFFCF; cycles = next == 0xFFCF ? 4 : 2; break;
    case 0xFFD4: cycles = 4; next = 0xFFEF; break;
    case 0xFFD6: cycles = 3; next = 0xFFD8; break;
    case 0xFFD8: next = (s->psw & PSW_Z) ? 0xFFDA : 0xFFD6; cycles = next == 0xFFD6 ? 4 : 2; break;
    case 0xFFDA: cycles = 3; next = 0xFFDC; break;
    case 0xFFDC: next = (s->psw & PSW_Z) ? 0xFFDE : 0xFFE9; cycles = next == 0xFFE9 ? 4 : 2; break;
    case 0xFFDE: cycles = 3; next = 0xFFE0; break;
    case 0xFFE0: cycles = 4; next = 0xFFE2; break;
    case 0xFFE2: cycles = 7; next = 0xFFE4; break;
    case 0xFFE4: cycles = 2; next = 0xFFE5; break;
    case 0xFFE5: next = (s->psw & PSW_Z) ? 0xFFE7 : 0xFFDA; cycles = next == 0xFFDA ? 4 : 2; break;
    case 0xFFE7: cycles = 4; next = 0xFFE9; break;
    case 0xFFE9: next = (s->psw & PSW_N) ? 0xFFEB : 0xFFDA; cycles = next == 0xFFDA ? 4 : 2; break;
    case 0xFFEB: cycles = 3; next = 0xFFED; break;
    case 0xFFED: next = (s->psw & PSW_N) ? 0xFFEF : 0xFFDA; cycles = next == 0xFFDA ? 4 : 2; break;
    case 0xFFEF: cycles = 5; next = 0xFFF1; break;
    /* bsnes v085 executes the two MOV direct writes in 5 cycles (Snes9x
     * 1.43's IPL table has 4). */
    case 0xFFF1: cycles = machine.s9x_idle_skip ? 4 : 5; next = 0xFFF3; break;
    case 0xFFF3: cycles = 5; next = 0xFFF5; break;
    case 0xFFF5: cycles = 4; next = 0xFFF7; break;
    case 0xFFF7: cycles = 2; next = 0xFFF8; break;
    case 0xFFF8: cycles = 2; next = 0xFFF9; break;
    case 0xFFF9: next = (s->psw & PSW_Z) ? 0xFFFB : 0xFFD6; cycles = next == 0xFFD6 ? 4 : 2; break;
    case 0xFFFB: cycles = 6; next = 0; break;
    default:      cycles = 2; next = 0xFFC0; break;
    }
    /* the unconditional 4-cycle steps never target a wait address, so no
     * false fires; the taken 2/4-cycle branches of the polling loops do */
    if (credit < (int)cycles) return 0;
    (void)trace_clock;
    SNES_SINK(smp_exec, s->pc, 0);
    SNES_SINK(smp_timing, -1, trace_clock);
    smp_stat_ops++;
    const int taken = cycles == 4;

    const uint16_t page = (s->psw & PSW_P) ? 0x100u : 0;
    switch (s->pc) {
    case 0xFFC0: s->x = 0xEF; nz(s->x, &s->psw); break;
    case 0xFFC2: s->sp = s->x; break;
    case 0xFFC3: s->a = 0; nz(s->a, &s->psw); break;
    case 0xFFC5: smp_write(page + s->x, s->a); break;
    case 0xFFC6: --s->x; nz(s->x, &s->psw); if (machine.s9x_idle_skip) machine.smp_wait_counter++; break;
    case 0xFFC9: smp_write(page + 0xF4, 0xAA); break;
    case 0xFFCC: smp_write(page + 0xF5, 0xBB); break;
    case 0xFFCF: cmpv(smp_read(page + 0xF4), 0xCC, &s->psw); break;
    case 0xFFD6: s->y = smp_read(page + 0xF4); nz(s->y, &s->psw); break;
    case 0xFFDA: case 0xFFEB: cmpv(s->y, smp_read(page + 0xF4), &s->psw); break;
    case 0xFFDE: s->a = smp_read(page + 0xF5); nz(s->a, &s->psw); break;
    case 0xFFE0: smp_write(page + 0xF4, s->y); break;
    case 0xFFE2: {
        const uint16_t addr = smp_read(page) | (uint16_t)smp_read(page + 1) << 8;
        smp_write((uint16_t)(addr + s->y), s->a);
        break;
    }
    case 0xFFE4: ++s->y; nz(s->y, &s->psw); if (machine.s9x_idle_skip) machine.smp_wait_counter++; break;
    case 0xFFE7: {
        const uint8_t high = smp_read(page + 1) + 1;
        smp_write(page + 1, high);
        nz(high, &s->psw);
        if (machine.s9x_idle_skip) machine.smp_wait_counter++;
        break;
    }
    case 0xFFEF: s->a = smp_read(page + 0xF6); s->y = smp_read(page + 0xF7);
                 nz16(s->a | (uint16_t)s->y << 8, &s->psw); break;
    case 0xFFF1: smp_write(page, s->a); smp_write(page + 1, s->y); break;
    case 0xFFF3: s->a = smp_read(page + 0xF4); s->y = smp_read(page + 0xF5);
                 nz16(s->a | (uint16_t)s->y << 8, &s->psw); break;
    case 0xFFF5: smp_write(page + 0xF4, s->a); break;
    case 0xFFF7: s->a = s->y; nz(s->a, &s->psw); break;
    case 0xFFF8: s->x = s->a; nz(s->x, &s->psw); break;
    case 0xFFFB: next = smp_read(s->x) | (uint16_t)smp_read(s->x + 1) << 8; break;
    }
    if (taken && machine.s9x_idle_skip) smp_shutdown_check(next);
    {
        FILE *tf = snes_apu_trace_file();
        if (tf) fprintf(tf, "O pc=%04x c=%u a=%u\n", smp_op_pc, cycles * 13u, (uint32_t)machine.cpu.cycles * 6u);
    }
    s->pc = next;
    return cycles;
}

void snes_apu_compat_run(int32_t clock, int cpu_idle) {
    snes_smp_t *s = &machine.smp;
    if (machine.smp_frozen || s->halted) return;
    int32_t next = smp_compat_next();
    /* MainAsmLoop and DMA finish catch-up even if APUShutdown stops the
     * SPC700 during the loop. CPUShutdown instead executes at least one
     * instruction and stops once APU.Cycles reaches NextEvent. */
    machine.smp_skip_sync = 0;
    smp_compat_cpu_idle = cpu_idle;
    do {
        if (!cpu_idle && next > clock) break;
        unsigned cycles;
        if (smp_in_ipl(s)) {
            cycles = smp_ipl_step(s, INT_MAX, next);
        } else {
            smp_stat_ops++;
            SNES_SINK(smp_exec, s->pc, s->ram[s->pc]);
            SNES_SINK(smp_timing, s->ram[s->pc], next);
            cycles = smp_step();
        }
        next += (int32_t)cycles * machine.s9x_apu_onecycle;
        if (machine.smp_skip_sync) {
            next = clock;
            break;
        }
    } while (!s->halted && (!cpu_idle || next < clock));
    smp_compat_cpu_idle = 0;
    smp_compat_set_next(next);
}

/* MOV A/X/Y,$FD..$FF followed by BEQ back to it: the program waits for a
 * timer.  Returns the timer's number plus one while that wait cannot end
 * before the timer's next tick. */
static unsigned smp_timer_wait(const snes_smp_t *s) {
    const uint16_t pc = s->pc;
    if (pc >= 0xFFB0u || (s->psw & PSW_P)) return 0;
    const uint8_t op = s->ram[pc];
    if (op != 0xE4 && op != 0xF8 && op != 0xEB) return 0;
    const unsigned t = (unsigned)s->ram[pc + 1] - 0xFDu;
    if (t > 2u || s->ram[pc + 2] != 0xF0 || s->ram[pc + 3] != 0xFC || s->timer_out[t]) return 0;
    return t + 1u;
}

/* Run at once the laps of that wait whose instructions commit before the last
 * tick of a grant (`due`: the credit they can see); each reads 0 again.  A
 * lap is MOV (needs 3, takes 3) and BEQ taken (needs 2, takes 4). */
static void smp_skip_wait(snes_smp_t *s, int due) {
    const unsigned laps = due >= 5 ? (unsigned)(due + 2) / 7u : 0u;
    const int rest = due - (int)laps * 7;
    if (!laps && rest < 3) return;
    const uint8_t op = s->ram[s->pc];
    *(op == 0xE4 ? &s->a : op == 0xF8 ? &s->x : &s->y) = 0;
    nz(0, &s->psw);
    s->credit = (int16_t)(s->credit - (int)laps * 7);
    if (rest >= 3) { s->pc = (uint16_t)(s->pc + 2); s->credit = (int16_t)(s->credit - 3); }
}

/* The instructions that commit before the last tick of a grant see no timer
 * step and no DSP sample of it: run them in a row, ahead of those. */
static inline void smp_run_due(snes_smp_t *s, int due) {
    while (!s->halted) {
        const uint16_t pc = s->pc;
        const uint8_t op = smp_in_ipl(s) ? snes_smp_ipl_rom[pc - 0xFFC0] : s->ram[pc];
        if (due < (int)smp_instruction_cycles(op)) break;
        const int cyc = (int)smp_step();
        smp_stat_ops++;
        due -= cyc;
        s->credit = (int16_t)(s->credit - cyc);
    }
}

static void smp_run_ticks(snes_smp_t *s, uint64_t ticks) {
    /* a timing sink wants every instruction at its own tick */
    int stepped = 0;
#ifdef SNES_TRACE
    stepped = snes_sinks.smp_timing || snes_sinks.smp_exec || snes_apu_trace_file();
#endif
    while (ticks) {
        /* Nothing happens before the next timer step or DSP sample: go there
         * in one grant, with the same order of events as tick by tick. */
        unsigned chunk = 32u - s->dsp_acc;
        unsigned wait = 0;
        const int running = !machine.s9x_idle_skip && !s->halted && !machine.smp_frozen;
        if (running && !stepped)
            wait = smp_timer_wait(s);
        if (wait) {
            /* only the awaited timer matters: the loops below take any number
             * of DSP samples and of the other timers' ticks */
            chunk = wait == 3u ? 16u - s->tick64k : 128u - s->tick8k;
        } else if (!machine.s9x_idle_skip) {
            if (16u - s->tick64k < chunk) chunk = 16u - s->tick64k;
            if (128u - s->tick8k < chunk) chunk = 128u - s->tick8k;
            if (running && stepped) {
                const uint8_t next = smp_in_ipl(s)
                    ? snes_smp_ipl_rom[s->pc - 0xFFC0] : s->ram[s->pc];
                const int owed = (int)smp_instruction_cycles(next) - s->credit;
                if (owed < (int)chunk) chunk = owed > 1 ? (unsigned)owed : 1u;
            }
        }
        if (chunk > ticks) chunk = (unsigned)ticks;
        ticks -= chunk;
        if (wait) smp_skip_wait(s, s->credit + (int)chunk - 1);
        else if (running && !stepped) smp_run_due(s, s->credit + (int)chunk - 1);
        s->spc_cycles += chunk;
        smp_stat_ticks += chunk;
        if (!machine.s9x_idle_skip) {
            s->tick64k = (uint8_t)(s->tick64k + chunk);
            while (s->tick64k >= 16) { s->tick64k -= 16; smp_tick64k(); }
            s->tick8k = (uint8_t)(s->tick8k + chunk);
            while (s->tick8k >= 128) { s->tick8k -= 128; smp_tick8k(); }
        }
        s->dsp_acc += chunk;
        while (s->dsp_acc >= 32) { s->dsp_acc -= 32; snes_dsp_sample(); }
        if (machine.s9x_idle_skip) continue;
        /* Commit each instruction once its cycle budget is available. */
        int credit = s->credit + (int)chunk;
        if (credit <= 0 || s->halted) smp_stat_starve++;
        while (!s->halted && credit > 0) {
            if (machine.smp_frozen) { smp_stat_guard++; break; }
            const uint16_t pc = s->pc;
            const uint8_t op = smp_in_ipl(s)
                ? snes_smp_ipl_rom[pc - 0xFFC0] : s->ram[pc];
            const unsigned base_cyc = smp_instruction_cycles(op);
            if (credit < (int)base_cyc) {
                smp_stat_cost++;
                if ((int)credit < smp_stat_mincredit) smp_stat_mincredit = (int)credit;
                /* bsnes starts the instruction while clock < 0 and lets it
                 * cross; the credit model keeps the same overshoot. */
            }
            smp_stat_ops++;
            SNES_SINK(smp_exec, pc, op);
            SNES_SINK(smp_timing, op, credit);
            const unsigned cyc = smp_step();
            credit -= (int)cyc;
        }
        /* A regular instruction's taken-branch penalty can carry over. */
        s->credit = s->halted ? 0 : (int16_t)credit;
    }
}

/* Advance the SPC700, including IPL execution, in S-CPU clock units.
 * The timers and DSP also keep running during SLEEP/STOP. */
static void smp_run_master_legacy(uint32_t master_clocks) {
    snes_smp_t *s = &machine.smp;
    const uint32_t spc_hz = machine.spc_clock_hz ? machine.spc_clock_hz :
                            (machine.s9x_idle_skip ? 1024000u : 1025296u);
    s->acc += (uint64_t)master_clocks * spc_hz;
    /* master clocks: 21477272 Hz NTSC, 21281370 Hz PAL, 6 per CPU cycle */
    const uint32_t cpu_hz = machine.pal ? 3546895u : 3579545u;
    const uint64_t den = (uint64_t)cpu_hz * 6u;
    uint64_t ticks = s->acc / den;
    s->acc %= den;
    if (spc_stats()) {
        static uint64_t tot_c, tot_t; static unsigned calls;
        tot_c += master_clocks; tot_t += ticks; calls++;
        if (calls == 524) {
            fprintf(stderr, "APURUN hz=%u oc=%u cpucyc/line=%llu ticks/line=%llu\n",
                    spc_hz, machine.s9x_apu_onecycle, (unsigned long long)(tot_c / 1572), (unsigned long long)(tot_t / 262));
            tot_c = tot_t = 0; calls = 0;
        }
    }
    smp_run_ticks(s, ticks);
}

/* Advance the SPC timers and DSP by `n` cycles without executing any
 * instruction (used when the program sits in a poll loop whose port value
 * cannot change until the next CPU synchronisation). */
static void smp_advance_ticks(snes_smp_t *s, uint32_t n) {
    if (!n) return;
    s->spc_cycles += n;
    const uint32_t t64 = (uint32_t)s->tick64k + n;
    s->tick64k = (uint8_t)(t64 & 15u);
    if (s->control & 4) {
        const uint32_t hits = t64 >> 4;
        for (uint32_t i = 0; i < hits; i++) smp_tick64k();
    }
    const uint32_t t8 = (uint32_t)s->tick8k + n;
    s->tick8k = (uint8_t)(t8 & 127u);
    if (s->control & 3) {
        const uint32_t hits = t8 >> 7;
        for (uint32_t i = 0; i < hits; i++) smp_tick8k();
    }
    if (machine.dsp_idle && machine.dsp.regs[0x6C] == 0xE0 && !machine.s9x_idle_skip) {
        machine.dsp_idle_pending += n;
    } else {
        uint32_t left = n;
        while (left >= 32) { snes_dsp_sample(); left -= 32; }
        while (left--) snes_dsp_clock();
    }
    s->dsp_acc = (uint8_t)((s->dsp_acc + n) & 31u);
}

static inline uint8_t smp_ipl_byte(uint16_t at) {
    return snes_smp_ipl_rom[at - 0xFFC0u];
}

/* A tight CMP dp,#imm / BNE|BEQ-to-self polling loop over a comm port with
 * an unchanged input value: skip whole iterations in one batch, leaving a
 * few cycles for the normal path (and its port-yield point).  Returns the
 * number of SPC cycles consumed. */
static uint32_t smp_skip_port_poll(snes_smp_t *s, int64_t *debt, int64_t den) {
    const uint16_t pc = s->pc;
    if (!smp_in_ipl(s) || machine.s9x_idle_skip || s->pause2 ||
        pc < 0xFFC0u || pc > 0xFFFAu) return 0;
    if (s->psw & PSW_P) return 0;
    const uint8_t op = smp_ipl_byte(pc);
    if (op != 0x78) return 0;
    const uint8_t imm = smp_ipl_byte((uint16_t)(pc + 1));
    const uint8_t port = smp_ipl_byte((uint16_t)(pc + 2));
    const uint8_t br = smp_ipl_byte((uint16_t)(pc + 3));
    const uint8_t rel = smp_ipl_byte((uint16_t)(pc + 4));
    if ((br != 0xD0 && br != 0xF0) || rel != 0xFB) return 0;
    if (port < 0xF4 || port > 0xF7) return 0;
    const uint8_t val = machine.smp.ports_in[port & 3];
    const int taken = br == 0xD0 ? val != imm : val == imm;
    if (!taken) return 0;
    const unsigned c1 = smp_instruction_cycles(0x78);
    const unsigned c2 = smp_instruction_cycles(br) + 2u;
    const unsigned L = c1 + c2;
    const int64_t iter = (int64_t)L * den;
    /* A full iteration needs the CMP to finish before the BNE (debt > c1),
     * and the port read must not yield (debt > 7/2 cycles). */
    const int64_t need = (int64_t)(c1 > 4u ? c1 : 4u) * den;
    const int64_t gap = *debt - need;
    if (gap <= 0) return 0;
    const int64_t k = (gap - 1) / iter + 1;
    *debt -= k * iter;
    uint8_t psw = s->psw;
    cmpv(val, imm, &psw);
    s->psw = psw;
    const uint64_t done = (uint64_t)k * L;
    smp_advance_ticks(s, (uint32_t)done);
    smp_stat_ops += (unsigned)(k * 2);
    return (uint32_t)done;
}

/* Exact bsnes v085 SMP clock model for the non-Snes9x profiles: the SMP
 * clock is a debt of master-clock time converted to SPC cycles; port
 * reads/writes synchronize to the CPU mid-instruction, so a port write
 * can be deferred to the next resume. */
static void smp_run_master(uint32_t master_clocks) {
    snes_smp_t *s = &machine.smp;
    if (machine.s9x_idle_skip) { smp_run_master_legacy(master_clocks); return; }
    const uint32_t spc_hz = machine.spc_clock_hz ? machine.spc_clock_hz : 1024000u;
    uint64_t den;
    if (spc_hz == 1025296u) {
        den = machine.pal ? 21281370u : 21477272u;
    } else {
        const uint32_t cpu_hz = machine.pal ? 3546895u : 3579545u;
        den = (uint64_t)cpu_hz * 6u;
    }
    const int64_t target_debt = s->debt + (int64_t)master_clocks * (int64_t)spc_hz;
    if (target_debt > 0 && s->pout_pending_mask) {
        for (unsigned p = 0; p < 4; p++)
            if (s->pout_pending_mask & (1u << p))
                s->ports_out[p] = s->pout_pending[p];
        s->pout_pending_mask = 0;
    }
    /* Add the whole elapsed CPU time to the debt at once: timer chunking
     * must not split the SMP clock budget or change port yield points. */
    const uint64_t old_rem = s->acc;
    uint64_t acc = old_rem + (uint64_t)master_clocks * spc_hz;
    const uint64_t ticks = acc / den;
    s->acc = acc % den;
    const int64_t frac_adjust = (int64_t)s->acc - (int64_t)old_rem;
    s->debt += (int64_t)ticks * (int64_t)den + frac_adjust;
    uint64_t done = 0;
    const int64_t den_half = (int64_t)(den / 2u);
    const int tracing =
#ifdef SNES_TRACE
        snes_sinks.smp_timing != NULL ||
#endif
        snes_apu_trace_file() != NULL;
    while (!s->halted && !machine.smp_frozen && s->debt > 0) {
        const uint16_t pc = s->pc;
        const uint8_t op = smp_in_ipl(s)
            ? snes_smp_ipl_rom[pc - 0xFFC0] : s->ram[pc];
        if (!tracing && op == 0x78 && s->debt > 5 * (int64_t)den) {
            const uint32_t skipped = smp_skip_port_poll(s, &s->debt, (int64_t)den);
            if (skipped) { done += skipped; smp_stat_ticks += skipped; continue; }
        }
        const unsigned prev_pause2 = machine.smp.pause2;
        /* A port read/write only yields when the SPC clock reaches the
         * synchronisation point inside this instruction.  Its last bus
         * position is at most 2*cycles, so a debt larger than that and a
         * non-special opcode page cannot yield: skip the DSP snapshot and
         * setjmp and run it straight. */
        const int plain = (pc & 0xFFF0u) != 0x00F0u || pc >= 0xFFC0;
        const int snap = !plain || s->debt <= (int64_t)(smp_instruction_cycles(op) + 2u) * (int64_t)den;
        if (snap) {
            const uint64_t save_spc = s->spc_cycles;
            const uint8_t save_t64 = s->tick64k, save_t8 = s->tick8k, save_da = s->dsp_acc;
            const uint8_t save_ph[3] = { s->timer_phase[0], s->timer_phase[1], s->timer_phase[2] };
            const uint8_t save_out[3] = { s->timer_out[0], s->timer_out[1], s->timer_out[2] };
            snes_dsp_snapshot();
            smp_yield_armed = 1;
            if (setjmp(smp_yield_env)) {
                smp_yield_armed = 0;
                s->spc_cycles = save_spc;
                s->tick64k = save_t64; s->tick8k = save_t8; s->dsp_acc = save_da;
                for (unsigned ti = 0; ti < 3; ti++) { s->timer_phase[ti] = save_ph[ti]; s->timer_out[ti] = save_out[ti]; }
                snes_dsp_restore();
                /* Yielded at a port access: charge the elapsed half-cycles
                 * and retry the instruction on the next resume. */
                const unsigned now2 = smp_pos2;
                const unsigned delta2 = now2 - prev_pause2;
                s->debt -= (int64_t)delta2 * den_half;
                machine.smp.pause2 = now2;
                break;
            }
        } else smp_yield_armed = 0;
        smp_stat_ops++;
        SNES_SINK(smp_exec, s->pc, op);
        SNES_SINK(smp_timing, op, (int32_t)(s->debt / (int64_t)den));
        const unsigned cyc = smp_step();
        smp_yield_armed = 0;
        const int64_t rem_half = (int64_t)cyc * 2 - (int64_t)prev_pause2;
        s->debt -= rem_half * den_half;
        machine.smp.pause2 = 0;
        done += cyc;
        smp_stat_ticks += cyc;
    }
    smp_yield_armed = 0;
    if (s->halted || machine.smp_frozen) {
        s->debt = 0;
        /* SLEEP/STOP keeps the timers and DSP on the elapsed wall clock. */
        uint64_t rem = ticks > done ? ticks - done : 0;
        done += rem;
        smp_stat_ticks += rem;
        s->tick64k = (uint8_t)(s->tick64k + rem);
        while (s->tick64k >= 16) { s->tick64k -= 16; smp_tick64k(); }
        s->tick8k = (uint8_t)(s->tick8k + rem);
        while (s->tick8k >= 128) { s->tick8k -= 128; smp_tick8k(); }
        s->dsp_acc += rem;
        while (s->dsp_acc >= 32) { s->dsp_acc -= 32; snes_dsp_sample(); }
    }
    s->credit = (int16_t)(s->debt / (int64_t)den);
}

void snes_apu_run_master(uint32_t master_clocks) { smp_run_master(master_clocks); }

void snes_apu_run(uint32_t cpu_cycles) {
    smp_run_master(cpu_cycles * 6u);
}

/* drain n stereo samples for the host */
unsigned snes_apu_read(int16_t *dst, unsigned n) {
    snes_dsp_t *d = &machine.dsp;
    unsigned got = 0;
    while (got < n && d->ring_r != d->ring_w) {
        *dst++ = d->ring[d->ring_r];
        d->ring_r = (d->ring_r + 1) & 8191;
        got++;
    }
    while (got < n) { *dst++ = 0; got++; } /* underrun: silence */
    return got;
}
