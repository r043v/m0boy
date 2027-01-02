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
 * TEST ($F0, written with P clear): timer stop (bit 0), RAM write enable
 * (bit 1) and timer enable (bit 3); ignored under the snes9x profile, as
 * snes9x does.  Not modelled: its bit 2, its wait states (bits 4-7) and the
 * SPC700's own cycle-level bus interleaving. */
#include "snes.h"
#include "snes_smp_gen.h"

#include <limits.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
/* the DSP's face (snes_dsp.c) */
uint8_t snes_dsp_read(uint8_t at);
void snes_dsp_write(uint8_t at, uint8_t v);
void snes_dsp_sample(void);

/* the opcode whose execution is reading: snes9x records IAPU.PC there
 * (apumem.h S9xAPUGetByte/Z, the two-slot wait-address shift) */
uint16_t smp_op_pc;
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
unsigned smp_pos2;
/* the pause position the current instruction started at (the interpreter's
 * prev_pause2): the yield handler charges the elapsed half-cycles from
 * here, whatever ran the instruction — the dispatcher's loop or a
 * translated region */
unsigned smp_yield_base2;
jmp_buf smp_yield_env;
int smp_yield_armed;
/* the master-clock units of one SPC cycle (and its half), for the
 * translated regions' per-instruction debt charge (snes_smp_gen.h) */
uint64_t smp_den;
int64_t smp_den_half;
/* the yield's rollback point: what the clock (SPC counters, timers, DSP)
 * was at the last instruction start.  The dispatcher's snap fills it for
 * the interpreted path; the translated regions refresh it every
 * instruction (snes_smp_gen_mark), so a longjmp mid-region rolls back to
 * the yielding instruction's own start. */
static uint64_t smp_yield_spc;
static uint8_t smp_yield_t64, smp_yield_t8, smp_yield_da;
static uint8_t smp_yield_ph[3], smp_yield_out[3];
static uint8_t smp_yield_marked;
static void smp_yield_mark(void) {
    snes_smp_t *s = &machine.smp;
    smp_yield_spc = s->spc_cycles;
    smp_yield_t64 = s->tick64k; smp_yield_t8 = s->tick8k; smp_yield_da = s->dsp_acc;
    for (unsigned ti = 0; ti < 3; ti++) { smp_yield_ph[ti] = s->timer_phase[ti]; smp_yield_out[ti] = s->timer_out[ti]; }
    snes_dsp_snapshot();
    smp_yield_marked = 1;
}
/* the translated regions' per-instruction rollback point: the same rule
 * as the interpreted snap (an access can only yield when the debt still
 * reaches the synchronisation point), so unmarked instructions cannot
 * yield and need no snapshot */
void snes_smp_gen_mark(unsigned cyc, int plain) {
    snes_smp_t *s = &machine.smp;
    if (!plain || s->debt <= (int64_t)(cyc + 2u) * (int64_t)smp_den) smp_yield_mark();
    else smp_yield_marked = 0;
}

static void smp_port_yield_check(unsigned pos2, unsigned den) {
    if (!smp_yield_armed) return;
    if (pos2 <= machine.smp.pause2) return;
    const unsigned elapsed = pos2 - machine.smp.pause2;
    if (2 * (__int128)machine.smp.debt <= (__int128)elapsed * (__int128)den) {
        smp_pos2 = pos2;
        longjmp(smp_yield_env, 1);
    }
}

/* ---- the wait-loop recognition (plan étape 3, the port mode only) ----
 * A poll that reads the same value at the same instruction twice in a row
 * is a parked wait; its loop period is measured from the two reads' clocks.
 * smp_park_mode 2 — a 65816 port access's consumption window — ends on the
 * park: the wait is the return.  Between windows the loops keep running at
 * the fidèle's own per-instruction pace (measured: replaying them in bulk
 * drops the body's unnoted instructions and reorders the driver).  The
 * fidèle runs mode 0: it never parks. */
#ifdef SNES_NATIVE
extern const int snes_gen_portage;   /* snes_gen.h's --snes-port flag */
/* The wake at the port access is OFF by default: measured on Actraiser
 * (étape 3), consuming the driver's work up front — on writes or on reads —
 * reorders ~0.07% of its port-read sequence and shifts the audio: a
 * timer-scheduled driver never parks on the port, so the wake runs its
 * whole scheduler pass ahead of the fidèle's pace.  The fidèle's own
 * wall-paced consumption passes the oracle to the byte.  The machinery
 * stays for the drivers that do park on a port (IPL, handshakes) and for
 * the block model of étapes 4-6: DEEPEEL_SNES_SPC_PARK=1 turns it on. */
static int smp_park_env = -1;
#define SMP_PARK (snes_gen_portage && (smp_park_env == -1 ? \
            (smp_park_env = getenv("DEEPEEL_SNES_SPC_PARK") ? \
             atoi(getenv("DEEPEEL_SNES_SPC_PARK")) : 0) : smp_park_env))
#else
#define SMP_PARK 0
#endif
int smp_park_mode;                   /* 0 off, 1 advance, 2 stop at the wait */
static uint16_t smp_park_pc;         /* the poll's instruction */
static uint8_t smp_park_at, smp_park_val;
static int smp_park_fresh;

static void smp_park_note(uint16_t at, uint8_t v) {
    if (!SMP_PARK || machine.s9x_idle_skip) return;
    if (smp_park_pc == smp_op_pc && smp_park_at == (uint8_t)at && smp_park_val == v)
        smp_park_fresh = 1;   /* the same poll read the same value twice: parked */
    else {
        smp_park_pc = smp_op_pc;
        smp_park_at = (uint8_t)at;
        smp_park_val = v;
        smp_park_fresh = 0;
    }
}

/* DEEPEEL_SNES_SPC_PORTREADS=path: one byte per read of $F4-$F7 the driver
 * makes — the sequence « aucune valeur perdue » compares (doublons
 * excluded at the comparison, both engines read at their own pace). */
static FILE *smp_portread_file;
static int smp_portread_tried;
static void smp_portread_note(uint16_t at, uint8_t v) {
    if (!smp_portread_tried) {
        smp_portread_tried = 1;
        const char *p = getenv("DEEPEEL_SNES_SPC_PORTREADS");
        if (p) smp_portread_file = fopen(p, "wb");
    }
    /* four bytes per read: comm port, value sampled, and the reader's pc */
    if (smp_portread_file) {
        fputc(at & 3, smp_portread_file); fputc(v, smp_portread_file);
        fputc(smp_op_pc & 0xff, smp_portread_file); fputc(smp_op_pc >> 8, smp_portread_file);
    }
}

/* the registers ($00F0-$00FF) and the IPL window */
uint8_t smp_read_special(uint16_t at) {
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
            {
                const uint8_t pv = machine.smp.ports_in[at & 3];
                snes_apu_port_unread &= (uint8_t)~(1u << (at & 3));
                smp_park_note(at, pv);
                smp_portread_note(at, pv);
                return pv;
            }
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
            smp_park_note(at, v);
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
    /* `desync ports`: a command cleared by $F1 before the driver read it */
    FILE *tf = v & 0x30 ? snes_apu_trace_file() : NULL;
    if (tf && !machine.s9x_idle_skip)
        for (unsigned n = 0; n < 4; n++)
            if ((v & (n < 2 ? 0x10u : 0x20u)) && (snes_apu_port_unread >> n & 1u) && s->ports_in[n])
                fprintf(tf, "L f=%u p=%u v=%02x\n", machine.frames, n, s->ports_in[n]);
    if (v & 0x30) snes_apu_port_unread &= (uint8_t)~((v & 0x10 ? 3u : 0u) | (v & 0x20 ? 12u : 0u));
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

void smp_write(uint16_t at, uint8_t v) {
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
    if (!skip_ports && !skip_s9x && smp_ram_writable()) {
        SNES_SINK(smp_store, at, v);   /* before the store: the sink sees the previous byte */
        machine.smp.ram[at] = v;
#ifdef SNES_SMP_NATIVE
        /* an automodified driver (rewritten code, jump tables) drops its
         * guard: the next lookup re-hashes the spans and falls back to the
         * interpreter while the bytes differ */
        snes_smp_gen_touch(at);
#endif
    }
    switch (at & 0xFFF0u) {
    case 0x00F0:
        if ((at & 0xF) >= 0xA && (at & 0xF) <= 0xC && spc_stats())
            fprintf(stderr, "SPCTGT f=%u l=%u reg=%x v=%02x\n",
                    machine.frames, machine.scanline, at & 0xF, v);
        switch (at & 0xF) {
        case 0:
            if (!machine.s9x_idle_skip && !(machine.smp.psw & PSW_P)) machine.smp.test_xor = v ^ 0x0Au;
            return;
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

static unsigned smp_stat_ops, smp_stat_wakes, smp_stat_freezes;
static unsigned smp_stat_guard, smp_stat_starve, smp_stat_cost;
static int smp_stat_mincredit;
static uint64_t smp_stat_ticks;
/* the port mode's counters (étape 3): consumption windows and park stops */
static unsigned smp_stat_grants, smp_stat_parkstops;
/* étape 5: poll iterations the recognized boot-wait loops charged in batch
 * — the S-SMP never runs a wait literally */
static unsigned smp_stat_pollskips;
void snes_smp_frame_stats(unsigned frame) {
    static int on = -1;
    if (on == -1) on = getenv("DEEPEEL_SNES_SPC_STATS") != NULL;
    {   /* diagnosis only: A-RAM snapshot (the last frame's state wins) */
        static FILE *rf;
        if (!rf) {
            const char *rp = getenv("DEEPEEL_SNES_SPC_RAM_DUMP");
            if (rp) rf = fopen(rp, "wb");
        }
        if (rf) { fseek(rf, 0, SEEK_SET); fwrite(machine.smp.ram, 1, 0x10000, rf); }
    }
    if (on && !machine.s9x_idle_skip)
        fprintf(stderr, "SPCCORO f=%u grants=%u parks=%u spc=%llu tick=%llu ops=%u skips=%u\n",
                frame, smp_stat_grants, smp_stat_parkstops,
                (unsigned long long)machine.smp.spc_cycles,
                (unsigned long long)smp_stat_ticks, smp_stat_ops, smp_stat_pollskips);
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

void smp_shutdown_check(uint16_t target) {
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

/* A PC gets one copy of the SPC700 decoder per opcode: with the opcode
 * constant the range test and the switches fold away. */
#if (defined(__x86_64__) || defined(__aarch64__)) && defined(__GNUC__)
#define SMP_WIDE_DECODE 1
#define SMP_INLINE inline __attribute__((always_inline))
#else
#define SMP_WIDE_DECODE 0
#define SMP_INLINE
#endif

/* the instruction `op`, already fetched (`pc` is past it), its cycles
 * returned; the hot state lives in locals and commits at the end, as the
 * 65816 interpreter's does */
static SMP_INLINE unsigned smp_exec(const uint8_t op, uint16_t pc_) {
    smp_pos2 = 2; /* the opcode fetch already took one 24-clock cycle */
    unsigned ticks_done = 0;
    if (!machine.s9x_idle_skip) { smp_cycle_tick(); ticks_done = 1; }
    uint8_t a_ = machine.smp.a, x_ = machine.smp.x, y_ = machine.smp.y;
    uint8_t psw_ = machine.smp.psw, sp_ = machine.smp.sp;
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
        case 0x04: src = SMP_RD(SMP_DP(SMP_P8())); break;
        case 0x05: src = SMP_RD(SMP_P16()); break;
        case 0x06: SMP_IO(); src = SMP_RD(SMP_DP(x_)); break;
        case 0x07: { const uint8_t d = SMP_P8(); SMP_IO(); src = SMP_RD(SMP_PTR(d + x_)); } break;
        case 0x08: src = SMP_P8(); break;
        case 0x09: src = SMP_RD(SMP_DP(SMP_P8())); dst = SMP_DP(SMP_P8()); break;
        case 0x14: { const uint8_t d = SMP_P8(); SMP_IO(); src = SMP_RD(SMP_DP(d + x_)); } break;
        case 0x15: { const uint16_t w = SMP_P16(); SMP_IO(); src = SMP_RD(w + x_); } break;
        case 0x16: { const uint16_t w = SMP_P16(); SMP_IO(); src = SMP_RD(w + y_); } break;
        case 0x17: { const uint8_t d = SMP_P8(); SMP_IO(); src = SMP_RD(SMP_PTR(d) + y_); } break;
        case 0x18: src = SMP_P8(); dst = SMP_DP(SMP_P8()); break;
        case 0x19: SMP_IO(); src = SMP_RD(SMP_DP(y_)); dst = SMP_DP(x_); break;
        }
        uint8_t v = dst < 0 ? a_ : SMP_RD(dst);
        switch (op >> 5) {
        case 0: v |= src; nz(v, &psw_); break;
        case 1: v &= src; nz(v, &psw_); break;
        case 2: v ^= src; nz(v, &psw_); break;
        case 3: (void)cmpv(v, src, &psw_); if (dst >= 0) SMP_IO(); goto commit;
        case 4: v = adc(v, src, &psw_); break;
        default: v = sbc(v, src, &psw_); break;
        }
        if (dst < 0) a_ = v;
        else SMP_WR(dst, v);
        goto commit;
    }

    switch (op) {
    /* ---- the loads ---- */
    case 0xE8: SMP_LOAD(a_, SMP_P8()); break;
    case 0xE4: SMP_LOAD(a_, SMP_RD(SMP_DP(SMP_P8()))); break;
    case 0xF4: { const uint8_t d = SMP_P8(); SMP_IO(); SMP_LOAD(a_, SMP_RD(SMP_DP(d + x_))); } break;
    case 0xE5: SMP_LOAD(a_, SMP_RD(SMP_P16())); break;
    case 0xF5: { const uint16_t w = SMP_P16(); SMP_IO(); SMP_LOAD(a_, SMP_RD(w + x_)); } break;
    case 0xF6: { const uint16_t w = SMP_P16(); SMP_IO(); SMP_LOAD(a_, SMP_RD(w + y_)); } break;
    case 0xE7: { const uint8_t d = SMP_P8(); SMP_IO(); SMP_LOAD(a_, SMP_RD(SMP_PTR(d + x_))); } break;
    case 0xF7: { const uint8_t d = SMP_P8(); SMP_IO(); SMP_LOAD(a_, SMP_RD(SMP_PTR(d) + y_)); } break;
    case 0xE6: SMP_IO(); SMP_LOAD(a_, SMP_RD(SMP_DP(x_))); break;
    case 0xBF: SMP_IO(); SMP_LOAD(a_, SMP_RD(SMP_DP(x_))); x_++; SMP_IO(); break;
    case 0xCD: SMP_LOAD(x_, SMP_P8()); break;
    case 0xF8: SMP_LOAD(x_, SMP_RD(SMP_DP(SMP_P8()))); break;
    case 0xF9: { const uint8_t d = SMP_P8(); SMP_IO(); SMP_LOAD(x_, SMP_RD(SMP_DP(d + y_))); } break;
    case 0xE9: SMP_LOAD(x_, SMP_RD(SMP_P16())); break;
    case 0x8D: SMP_LOAD(y_, SMP_P8()); break;
    case 0xEB: SMP_LOAD(y_, SMP_RD(SMP_DP(SMP_P8()))); break;
    case 0xFB: { const uint8_t d = SMP_P8(); SMP_IO(); SMP_LOAD(y_, SMP_RD(SMP_DP(d + x_))); } break;
    case 0xEC: SMP_LOAD(y_, SMP_RD(SMP_P16())); break;
    case 0xBA: { const uint8_t d = SMP_P8(); const uint8_t lo = SMP_RD(SMP_DP(d)); SMP_IO();
                 const uint8_t hi = SMP_RD(SMP_DP(d + 1));
                 const uint16_t w = (uint16_t)(lo | (uint16_t)hi << 8);
                 a_ = (uint8_t)w; y_ = (uint8_t)(w >> 8); nz16(w, &psw_); } break;
    case 0x5D: SMP_IO(); SMP_LOAD(x_, a_); break;
    case 0x7D: SMP_IO(); SMP_LOAD(a_, x_); break;
    case 0xDD: SMP_IO(); SMP_LOAD(a_, y_); break;
    case 0xFD: SMP_IO(); SMP_LOAD(y_, a_); break;
    case 0x9D: SMP_IO(); SMP_LOAD(x_, sp_); break;
    case 0xBD: SMP_IO(); sp_ = x_; break;

    /* ---- the stores ---- */
    case 0xC4: { const uint8_t d = SMP_P8(); (void)SMP_RD(SMP_DP(d)); SMP_WR(SMP_DP(d), a_); } break;
    case 0xD4: { const uint8_t d = SMP_P8(); SMP_IO(); (void)SMP_RD(SMP_DP(d + x_)); SMP_WR(SMP_DP(d + x_), a_); } break;
    case 0xC5: { const uint16_t w = SMP_P16(); (void)SMP_RD(w); SMP_WR(w, a_); } break;
    case 0xD5: { const uint16_t w = SMP_P16(); SMP_IO(); (void)SMP_RD(w + x_); SMP_WR(w + x_, a_); } break;
    case 0xD6: { const uint16_t w = SMP_P16(); SMP_IO(); (void)SMP_RD(w + y_); SMP_WR(w + y_, a_); } break;
    case 0xC6: SMP_IO(); (void)SMP_RD(SMP_DP(x_)); SMP_WR(SMP_DP(x_), a_); break;
    case 0xAF: SMP_IO(); SMP_IO(); SMP_WR(SMP_DP(x_), a_); x_++; break;
    case 0xC7: { const uint8_t d = SMP_P8(); SMP_IO(); const uint16_t at = SMP_PTR(d + x_);
                 (void)SMP_RD(at); SMP_WR(at, a_); } break;
    case 0xD7: { const uint8_t d = SMP_P8(); const uint16_t p = SMP_PTR(d); SMP_IO();
                 const uint16_t at = (uint16_t)(p + y_);
                 (void)SMP_RD(at); SMP_WR(at, a_); } break;
    case 0x8F: { const uint8_t v = SMP_P8(); const uint8_t d = SMP_P8();
                 (void)SMP_RD(SMP_DP(d)); SMP_WR(SMP_DP(d), v); } break;   /* #i, d */
    case 0xFA: { const uint8_t v = SMP_RD(SMP_DP(SMP_P8())); SMP_WR(SMP_DP(SMP_P8()), v); } break; /* src, dst */
    case 0xCB: { const uint8_t d = SMP_P8(); (void)SMP_RD(SMP_DP(d)); SMP_WR(SMP_DP(d), y_); } break;
    case 0xCC: { const uint16_t w = SMP_P16(); (void)SMP_RD(w); SMP_WR(w, y_); } break;
    case 0xD8: { const uint8_t d = SMP_P8(); (void)SMP_RD(SMP_DP(d)); SMP_WR(SMP_DP(d), x_); } break;
    case 0xC9: { const uint16_t w = SMP_P16(); (void)SMP_RD(w); SMP_WR(w, x_); } break;
    case 0xD9: { const uint8_t d = SMP_P8(); SMP_IO(); (void)SMP_RD(SMP_DP(d + y_)); SMP_WR(SMP_DP(d + y_), x_); } break;
    case 0xDB: { const uint8_t d = SMP_P8(); SMP_IO(); (void)SMP_RD(SMP_DP(d + x_)); SMP_WR(SMP_DP(d + x_), y_); } break;
    case 0xDA: {
        const uint8_t d = SMP_P8();
        if (!machine.s9x_idle_skip) (void)SMP_RD(SMP_DP(d));
        SMP_WR(SMP_DP(d), a_);
        SMP_WR(SMP_DP(d + 1), y_);
        break;
    }

    /* ---- the shifts and the inc/dec ---- */
#define ASL_(v) (SMP_SETF(PSW_C, (v) & 0x80), (v) << 1)
#define LSR_(v) (SMP_SETF(PSW_C, (v) & 1), (v) >> 1)
#define ROL_(v) ({ const unsigned c_ = psw_ & PSW_C; SMP_SETF(PSW_C, (v) & 0x80); (v) << 1 | c_; })
#define ROR_(v) ({ const unsigned c_ = psw_ & PSW_C; SMP_SETF(PSW_C, (v) & 1); (v) >> 1 | c_ << 7; })
#define SHIFT(base, f) \
    case base + 0x0B: SMP_MODIFY(SMP_DP(SMP_P8()), f(m)); break; \
    case base + 0x1B: { const uint8_t d = SMP_P8(); SMP_IO(); SMP_MODIFY(SMP_DP(d + x_), f(m)); } break; \
    case base + 0x0C: SMP_MODIFY(SMP_P16(), f(m)); break; \
    case base + 0x1C: SMP_LOAD(a_, (uint8_t)f(a_)); break;
    SHIFT(0x00, ASL_)
    SHIFT(0x20, ROL_)
    SHIFT(0x40, LSR_)
    SHIFT(0x60, ROR_)
    case 0xAB: SMP_MODIFY(SMP_DP(SMP_P8()), m + 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++; break;
    case 0xBB: { const uint8_t d = SMP_P8(); SMP_IO(); SMP_MODIFY(SMP_DP(d + x_), m + 1); } if (machine.s9x_idle_skip) machine.smp_wait_counter++; break;
    case 0xAC: SMP_MODIFY(SMP_P16(), m + 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++; break;
    case 0x8B: SMP_MODIFY(SMP_DP(SMP_P8()), m - 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++; break;
    case 0x9B: { const uint8_t d = SMP_P8(); SMP_IO(); SMP_MODIFY(SMP_DP(d + x_), m - 1); } if (machine.s9x_idle_skip) machine.smp_wait_counter++; break;
    case 0x8C: SMP_MODIFY(SMP_P16(), m - 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++; break;
    case 0xBC: SMP_LOAD(a_, a_ + 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++; break;
    case 0x9C: SMP_LOAD(a_, a_ - 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++; break;
    case 0x3D: SMP_LOAD(x_, x_ + 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++; break;
    case 0x1D: SMP_LOAD(x_, x_ - 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++; break;
    case 0xFC: SMP_LOAD(y_, y_ + 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++; break;
    case 0xDC: SMP_LOAD(y_, y_ - 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++; break;
    case 0x3A: case 0x1A: { /* INCW/DECW dp */
        const uint8_t d = SMP_P8();
        const uint16_t w = (uint16_t)(SMP_RD(SMP_DP(d)) + (op == 0x3A ? 1 : -1));
        const uint8_t lo = (uint8_t)w;
        SMP_WR(SMP_DP(d), lo);
        const uint8_t hi = (uint8_t)((uint8_t)(w >> 8) + SMP_RD(SMP_DP(d + 1)));
        SMP_WR(SMP_DP(d + 1), hi);
        nz16((uint16_t)(lo | (uint16_t)hi << 8), &psw_);
        break;
    }

    /* ---- the 16-bit ALU and the X/Y compares ---- */
    case 0x7A: { const uint8_t d = SMP_P8(); const unsigned lo = SMP_RD(SMP_DP(d)); SMP_IO();
                 const unsigned m = lo | (unsigned)SMP_RD(SMP_DP(d + 1)) << 8;
                 const unsigned ya = (unsigned)y_ << 8 | a_;
                 const unsigned r = ya + m;
                 SMP_SETF(PSW_V, (ya ^ r) & (m ^ r) & 0x8000);
                 SMP_SETF(PSW_H, (ya ^ m ^ r) & 0x1000);
                 SMP_SETF(PSW_C, r > 0xFFFF);
                 y_ = (uint8_t)(r >> 8); a_ = (uint8_t)r;
                 nz16((uint16_t)r, &psw_); } break;
    case 0x9A: { const uint8_t d = SMP_P8(); const unsigned lo = SMP_RD(SMP_DP(d)); SMP_IO();
                 const unsigned m = lo | (unsigned)SMP_RD(SMP_DP(d + 1)) << 8;
                 const unsigned ya = (unsigned)y_ << 8 | a_;
                 const unsigned r = ya - m;
                 SMP_SETF(PSW_V, (ya ^ r) & (ya ^ m) & 0x8000);
                 SMP_SETF(PSW_H, !((ya ^ m ^ r) & 0x1000));
                 SMP_SETF(PSW_C, ya >= m);
                 y_ = (uint8_t)(r >> 8); a_ = (uint8_t)r;
                 nz16((uint16_t)r, &psw_); } break;
    case 0x5A: { const uint8_t d = SMP_P8(); const unsigned lo = SMP_RD(SMP_DP(d));
                 const unsigned m = lo | (unsigned)SMP_RD(SMP_DP(d + 1)) << 8;
                 const unsigned ya = (unsigned)y_ << 8 | a_;
                 SMP_SETF(PSW_C, ya >= m);
                 nz16((uint16_t)(ya - m), &psw_); } break;
    case 0xC8: (void)cmpv(x_, SMP_P8(), &psw_); break;
    case 0x3E: (void)cmpv(x_, SMP_RD(SMP_DP(SMP_P8())), &psw_); break;
    case 0x1E: (void)cmpv(x_, SMP_RD(SMP_P16()), &psw_); break;
    case 0xAD: (void)cmpv(y_, SMP_P8(), &psw_); break;
    case 0x7E: (void)cmpv(y_, SMP_RD(SMP_DP(SMP_P8())), &psw_); break;
    case 0x5E: (void)cmpv(y_, SMP_RD(SMP_P16()), &psw_); break;

    /* ---- the special arithmetic ---- */
    case 0xCF: { const unsigned r = y_ * a_;                          /* MUL */
                 y_ = (uint8_t)(r >> 8); a_ = (uint8_t)r;
                 nz(y_, &psw_); } break;
    case 0x9E: { /* DIV, with the hardware's out-of-range quotient */
        const unsigned ya = (unsigned)y_ << 8 | a_;
        SMP_SETF(PSW_H, (y_ & 15) >= (x_ & 15));
        SMP_SETF(PSW_V, y_ >= x_);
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
    case 0x9F: SMP_LOAD(a_, a_ >> 4 | a_ << 4); break;                    /* XCN */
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
    case 0x2D: SMP_PUSH(a_); break;
    case 0x4D: SMP_PUSH(x_); break;
    case 0x6D: SMP_PUSH(y_); break;
    case 0x0D: SMP_PUSH(psw_); break;
    case 0xAE: a_ = SMP_POP(); break;
    case 0xCE: x_ = SMP_POP(); break;
    case 0xEE: y_ = SMP_POP(); break;
    case 0x8E: psw_ = SMP_POP(); break;

    /* ---- the jumps and the calls ---- */
    case 0x5F: pc_ = SMP_P16(); break;
    case 0x1F: { const uint16_t w = SMP_P16(); pc_ = SMP_WORD((uint16_t)(w + x_));
                 SNES_SINK(smp_ind, w, pc_); } break;
    case 0x3F: SMP_CALL(SMP_P16()); break;
    case 0x4F: SMP_CALL((uint16_t)(0xFF00u | SMP_P8())); break;               /* PCALL */
    case 0x01: case 0x11: case 0x21: case 0x31: case 0x41: case 0x51:
    case 0x61: case 0x71: case 0x81: case 0x91: case 0xA1: case 0xB1:
    case 0xC1: case 0xD1: case 0xE1: case 0xF1:                       /* TCALL */
        SMP_CALL(SMP_WORD((uint16_t)(0xFFDEu - 2u * (op >> 4))));
        break;
    case 0x6F: { const uint8_t l = SMP_POP(); pc_ = (uint16_t)(l | SMP_POP() << 8); } break; /* RET */
    case 0x7F: { psw_ = SMP_POP();                                        /* RETI */
                 const uint8_t l = SMP_POP(); pc_ = (uint16_t)(l | SMP_POP() << 8); } break;
    case 0x0F: /* BRK */
        SMP_PUSH(pc_ >> 8); SMP_PUSH(pc_); SMP_PUSH(psw_);
        psw_ = (uint8_t)((psw_ | PSW_B) & ~PSW_I);
        pc_ = SMP_WORD(0xFFDEu);
        break;

    /* ---- the branches ---- */
    case 0x10: SMP_BRANCH_S(!(psw_ & PSW_N)); break;
    case 0x30: SMP_BRANCH_S(psw_ & PSW_N); break;
    case 0x50: SMP_BRANCH(!(psw_ & PSW_V)); break;
    case 0x70: SMP_BRANCH(psw_ & PSW_V); break;
    case 0x90: SMP_BRANCH_S(!(psw_ & PSW_C)); break;
    case 0xB0: SMP_BRANCH_S(psw_ & PSW_C); break;
    case 0xD0: SMP_BRANCH_S(!(psw_ & PSW_Z)); break;
    case 0xF0: SMP_BRANCH_S(psw_ & PSW_Z); break;
    case 0x2F: { const int8_t off = (int8_t)SMP_P8(); pc_ = (uint16_t)(pc_ + off); } break; /* BRA, 4 */
    case 0xFE: y_--; SMP_BRANCH(y_); break;                               /* DBNZ Y */
    case 0x6E: { const uint16_t at = SMP_DP(SMP_P8());                        /* DBNZ dp */
                 const uint8_t v = (uint8_t)(SMP_RD(at) - 1);
                 SMP_WR(at, v);
                 SMP_BRANCH(v); } break;
    case 0x2E: { const uint8_t m = SMP_RD(SMP_DP(SMP_P8())); SMP_BRANCH_S(a_ != m); } break;    /* CBNE dp */
    case 0xDE: { const uint8_t d = SMP_P8(); SMP_IO(); const uint8_t m = SMP_RD(SMP_DP(d + x_));
                 SMP_BRANCH_S(a_ != m); } break;                                   /* CBNE dp+X */
    case 0x03: case 0x23: case 0x43: case 0x63:
    case 0x83: case 0xA3: case 0xC3: case 0xE3:
    case 0x13: case 0x33: case 0x53: case 0x73:
    case 0x93: case 0xB3: case 0xD3: case 0xF3: { /* BBS/BBC dp.b */
        const unsigned set = (SMP_RD(SMP_DP(SMP_P8())) >> (op >> 5)) & 1;
        SMP_BRANCH(op & 0x10 ? !set : set);
        break;
    }

    /* ---- the bit operations ---- */
    case 0x02: case 0x22: case 0x42: case 0x62:
    case 0x82: case 0xA2: case 0xC2: case 0xE2: {                     /* SET1 */
        const uint16_t at = SMP_DP(SMP_P8());
        SMP_WR(at, SMP_RD(at) | (1u << (op >> 5)));
        break;
    }
    case 0x12: case 0x32: case 0x52: case 0x72:
    case 0x92: case 0xB2: case 0xD2: case 0xF2: {                     /* CLR1 */
        const uint16_t at = SMP_DP(SMP_P8());
        SMP_WR(at, SMP_RD(at) & ~(1u << (op >> 5)));
        break;
    }
    case 0x0E: case 0x4E: { /* TSET1/TCLR1 abs: N/Z from A - m */
        const uint16_t at = SMP_P16();
        const uint8_t m = SMP_RD(at);
        nz((uint8_t)(a_ - m), &psw_);
        (void)SMP_RD(at);
        SMP_WR(at, op == 0x0E ? m | a_ : m & ~a_);
        break;
    }
    case 0x0A: case 0x2A: case 0x4A: case 0x6A:
    case 0x8A: case 0xAA: case 0xCA: case 0xEA: { /* 13-bit address, bit */
        const uint16_t w = SMP_P16();
        const uint16_t at = w & 0x1FFF;
        const unsigned bit = w >> 13;
        const uint8_t m = SMP_RD(at);
        const unsigned b = (m >> bit) & 1, c = psw_ & PSW_C;
        switch (op) {
        case 0x0A: SMP_SETF(PSW_C, c | b); break;                          /* OR1 */
        case 0x2A: SMP_SETF(PSW_C, c | !b); break;                         /* OR1 / */
        case 0x4A: SMP_SETF(PSW_C, c & b); break;                          /* AND1 */
        case 0x6A: SMP_SETF(PSW_C, c & !b); break;                         /* AND1 / */
        case 0x8A: SMP_SETF(PSW_C, c ^ b); break;                          /* EOR1 */
        case 0xAA: SMP_SETF(PSW_C, b); break;                              /* MOV1 C */
        case 0xCA: SMP_WR(at, (m & ~(1u << bit)) | c << bit); break;       /* MOV1 m.b */
        default: SMP_WR(at, m ^ (1u << bit)); break;                       /* NOT1 */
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
        if (tf) fprintf(tf, "O pc_=%04x c=%u a=%u\n", smp_op_pc, cyc * 13u, (uint32_t)machine.cpu.cycles * 6u);
    }
    machine.smp.pc = pc_;
    machine.smp.a = a_;
    machine.smp.x = x_;
    machine.smp.y = y_;
    machine.smp.sp = sp_;
    machine.smp.psw = psw_;
    return cyc;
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
#ifdef SNES_SMP_NATIVE
    snes_sound_command(n, v);   /* the API's send side observes the dialogue */
#endif
}

#ifdef SNES_SMP_NATIVE
/* étape 6: the sound API's decode of the port dialogue (snes_sound_command).
 * The S-CPU's dialogue passes through here — today through the interpreter's
 * io handler, tomorrow through the translated code's direct calls — and a
 * passive state machine names the sessions the standard family's traffic
 * carries: an address header on the last two ports, a command on the second,
 * the handshake on the first (the IPL receiver's shape, which the Quintet
 * receivers extend):
 *   upload(addr, n): header + start poke + counter/data pairs — the driver,
 *     its sample sets, the streamed BRR blocks;
 *   cmd(addr, c, h): header + one command/handshake pair (e.g. the boot's
 *     "run the driver at $addr");
 *   poke(addr, v):   header + a lone handshake poke (the stream's per-frame
 *     block ready).
 * A flow that breaks its shape ends the session and counts its writes as
 * other: an undecoded driver stays at the étape-3 dialogue.  Observation
 * only — no machine state moves here, so the decode can never reorder the
 * driver (the étape-5 lesson, measured twice). */
static unsigned smp_stat_snd_upload, smp_stat_snd_cmd, smp_stat_snd_poke, smp_stat_snd_other;
/* the receive side: command reads the translated driver took through the API */
unsigned smp_stat_api_reads;
enum { SND_IDLE = 0, SND_ADDR, SND_HDR, SND_CMD, SND_DATA };
static unsigned snd_state;
static uint8_t snd_addr_lo, snd_addr_hi, snd_cmd, snd_prev;
static unsigned snd_bytes;
static int snd_first_counter;
static FILE *smp_snd_trace;

static void smp_sound_trace(const char *fmt, ...) {
    if (!smp_snd_trace) {
        const char *p = getenv("DEEPEEL_SNES_SND_TRACE");
        if (!p) return;
        smp_snd_trace = fopen(p, "a");
        if (!smp_snd_trace) return;
    }
    va_list ap;
    va_start(ap, fmt);
    fprintf(smp_snd_trace, "SND f=%u ", machine.frames);
    vfprintf(smp_snd_trace, fmt, ap);
    fputc('\n', smp_snd_trace);
    va_end(ap);
}

static void smp_sound_end_upload(void) {
    ++smp_stat_snd_upload;
    smp_sound_trace("upload addr=%04x bytes=%u",
                    (unsigned)(snd_addr_lo | snd_addr_hi << 8), snd_bytes);
}

static void smp_sound_idle(void) { snd_first_counter = 0; snd_bytes = 0; }

void snes_sound_command(unsigned n, uint8_t v) {
    switch (snd_state) {
    case SND_IDLE:
        if (n == 2) { snd_addr_lo = v; snd_state = SND_ADDR; }
        else ++smp_stat_snd_other;
        break;
    case SND_ADDR:   /* the low address byte is in */
        if (n == 3) { snd_addr_hi = v; snd_state = SND_HDR; }
        else if (n == 2) snd_addr_lo = v;
        else { ++smp_stat_snd_other; snd_state = SND_IDLE; smp_sound_idle(); }
        break;
    case SND_HDR:    /* the full address is in */
        if (n == 1) { snd_cmd = v; snd_state = SND_CMD; }
        else if (n == 0) {
            ++smp_stat_snd_poke;
            smp_sound_trace("poke addr=%04x v=%02x",
                            (unsigned)(snd_addr_lo | snd_addr_hi << 8), v);
            smp_sound_idle();
            snd_state = SND_IDLE;
        } else if (n == 2) snd_addr_lo = v;
        /* a second high byte re-runs the header wait */
        break;
    case SND_CMD:    /* the command byte is in */
        if (n == 0) {
            if (snd_cmd == 0x01) {
                /* the upload's start poke (any handshake value — $CC on the
                 * boot, whatever the stream uses): the counter resumes there
                 * or resets at the next first-port write */
                snd_prev = v;
                snd_state = SND_DATA;
            } else {
                ++smp_stat_snd_cmd;
                smp_sound_trace("cmd addr=%04x c=%02x h=%02x",
                                (unsigned)(snd_addr_lo | snd_addr_hi << 8), snd_cmd, v);
                smp_sound_idle();
                snd_state = SND_IDLE;
            }
        } else if (n == 1) snd_cmd = v;
        else if (n == 2) { snd_addr_lo = v; snd_state = SND_ADDR; }
        else snd_state = SND_HDR;
        break;
    case SND_DATA:   /* counter/data pairs until the flow breaks */
        if (n == 1) ++snd_bytes;
        else if (n == 0) {
            if (!snd_first_counter) snd_first_counter = 1;
            else if (v != (uint8_t)(snd_prev + 1)) {   /* not advancing: the upload ended */
                smp_sound_end_upload();
                smp_sound_idle();
                snd_state = SND_IDLE;
                break;
            }
            snd_prev = v;
        } else {
            smp_sound_end_upload();
            smp_sound_idle();
            if (n == 2) { snd_addr_lo = v; snd_state = SND_ADDR; }
            else if (n == 3) snd_state = SND_HDR;
            else snd_state = SND_IDLE;
        }
        break;
    }
}

void snes_smp_sound_stats(unsigned *upload, unsigned *cmd, unsigned *poke, unsigned *other,
                          unsigned *api_reads) {
    *upload = smp_stat_snd_upload;
    *cmd = smp_stat_snd_cmd;
    *poke = smp_stat_snd_poke;
    *other = smp_stat_snd_other;
    *api_reads = smp_stat_api_reads;
}
#endif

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
/* TEST: the timers count only with bit 0 clear and bit 3 set */
static inline int smp_timers_stopped(void) { return machine.smp.test_xor & 0x09; }

static void smp_tick8k(void) {
    if (smp_timers_stopped()) return;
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
    if (!(machine.smp.control & 4) || smp_timers_stopped()) return;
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

void smp_cycle_tick(void) {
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
    snes_apu_port_unread &= (uint8_t)~(1u << (port & 3));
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
    smp_stat_pollskips += (unsigned)k;   /* étape 5: the wait charged, not run */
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
    smp_den = den;
    smp_den_half = (int64_t)(den / 2u);
    /* 1: the slices' parked waits advance the wall clock.  A grant's call
     * (master_clocks == 0) keeps its own mode 2 consumption window. */
    if (master_clocks) smp_park_mode = SMP_PARK;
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
        /* The parked wait (étape 3): inside a port access's consumption
         * window (mode 2) the wait is the return.  Outside a window the
         * loops keep the fidèle's own per-instruction pace — replaying
         * them in bulk drops the body's unnoted instructions and reorders
         * the driver (measured on Actraiser, cf. the park gate above). */
        if (smp_park_mode == 2 && smp_park_fresh) {
            smp_stat_parkstops++;
            break;
        }
        if (!tracing && op == 0x78 && s->debt > 5 * (int64_t)den) {
            const uint32_t skipped = smp_skip_port_poll(s, &s->debt, (int64_t)den);
            if (skipped) { done += skipped; smp_stat_ticks += skipped; continue; }
        }
        const unsigned prev_pause2 = (smp_yield_base2 = machine.smp.pause2);
        /* The translated entry at this pc (guard included): it runs under
         * its own per-instruction yield model below. */
#ifdef SNES_SMP_NATIVE
        const int entry = snes_smp_gen_lookup(s->pc);
#else
        const int entry = -1;
#endif
        /* A port read/write only yields when the SPC clock reaches the
         * synchronisation point inside this instruction.  Its last bus
         * position is at most 2*cycles, so a debt larger than that and a
         * non-special opcode page cannot yield: skip the DSP snapshot and
         * setjmp and run it straight.  A translated region is always
         * snapshotted and armed: its port checks carry the same debt math,
         * so arming never changes which accesses yield, and the region
         * charges the debt itself as it goes. */
        const int plain = (pc & 0xFFF0u) != 0x00F0u || pc >= 0xFFC0;
        const int snap = entry >= 0 || !plain ||
            s->debt <= (int64_t)(smp_instruction_cycles(op) + 2u) * (int64_t)den;
        if (snap) {
            smp_yield_mark();
            smp_yield_armed = 1;
            if (setjmp(smp_yield_env)) {
                smp_yield_armed = 0;
                if (smp_yield_marked) {
                    s->spc_cycles = smp_yield_spc;
                    s->tick64k = smp_yield_t64; s->tick8k = smp_yield_t8; s->dsp_acc = smp_yield_da;
                    for (unsigned ti = 0; ti < 3; ti++) { s->timer_phase[ti] = smp_yield_ph[ti]; s->timer_out[ti] = smp_yield_out[ti]; }
                    snes_dsp_restore();
                }
                /* Yielded at a port access: charge the elapsed half-cycles
                 * and retry the instruction on the next resume. */
                const unsigned now2 = smp_pos2;
                const unsigned delta2 = now2 - smp_yield_base2;
                s->debt -= (int64_t)delta2 * den_half;
                machine.smp.pause2 = now2;
                break;
            }
        } else smp_yield_armed = 0;
        /* The translated driver: an entry whose bytes still match runs in
         * place of the interpreted instruction, inside the armed scope — a
         * port access that yields longjmps to the handler above exactly as
         * the interpreted path would.  The region charges the clock debt
         * per instruction (the interpreter's own charge), so its port
         * checks see the same shrinking debt; the budget only stops the
         * run, the leftover fraction loops back through the dispatcher
         * like the interpreted path's per-instruction debt check. */
#ifdef SNES_SMP_NATIVE
        if (entry >= 0) {
            smp_gen_touched = 0;
            const uint32_t steps0 = smp_gen_steps;
            const int32_t given = (int32_t)(s->debt / (int64_t)den);
            const int32_t left = snes_smp_gen_enter(entry, given);
            smp_yield_armed = 0;
            const int64_t used = (int64_t)given - (int64_t)left;
            done += (uint64_t)used;
            smp_stat_ticks += (uint32_t)used;
            smp_stat_ops += smp_gen_steps - steps0;
            continue;
        }
#endif
        smp_stat_ops++;
        SNES_SINK(smp_exec, s->pc, op);
        SNES_SINK(smp_timing, op, (int32_t)(s->debt / (int64_t)den));
        const unsigned cyc = smp_step();
        smp_yield_armed = 0;
#ifdef SNES_SMP_NATIVE
        smp_gen_interp_steps++;   /* the per-game interpreted share */
#endif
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

/* The port mode's consumption window (étape 3, DEEPEEL_SNES_SPC_PARK=1):
 * the 65816 just latched a write (or asks for an answer) — run the driver
 * until it parks on its next wait, so the byte is consumed before the next
 * write can land.  The window invents no time: the driver spends the wall
 * debt its syncs already gave it, and whatever is left stays for the
 * slices.  Measured (Actraiser): off by default, see the park gate. */
void snes_smp_coro_grant(void) {
    snes_smp_t *s = &machine.smp;
    if (!SMP_PARK || machine.s9x_idle_skip || s->halted || machine.smp_frozen) return;
    smp_stat_grants++;
    smp_park_fresh = 0;          /* at least one poll runs, the note revalidates */
    smp_park_mode = 2;
    smp_run_master(0);           /* the driver runs against its wall debt until it parks */
    smp_park_mode = 1;
    /* mode 2 only breaks out of the loop with debt left at a fresh park;
     * debt exhausted means the window ran on budget, not on a wait */
    if (s->debt > 0) smp_stat_parkstops++;
    /* No invented budget: the grant only decides WHEN the driver consumes,
     * never HOW MUCH time it gets.  The leftover wall debt stays for the
     * slices, which run the fidèle's own per-instruction pace. */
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
