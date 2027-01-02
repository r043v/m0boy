#if __has_include("snes_config.h")
#include "snes_config.h"
#endif
#include "snes.h"
#include "snes_header.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>

/* Opt-in APU exchange trace (DEEPEEL_SNES_APU_TRACE=path), never on by default. */
FILE *snes_apu_trace_fp;
uint8_t snes_apu_port_unread;
static void snes_apu_trace_open(void) {
    static int tried;
    if (tried) return;
    tried = 1;
    const char *p = getenv("DEEPEEL_SNES_APU_TRACE");
    if (p) snes_apu_trace_fp = fopen(p, "a");
}

/* Opt-in S-CPU per-instruction trace (DEEPEEL_SNES_CPU_TRACE=path). */
FILE *snes_cpu_trace_file(void) {
    if (snes_quiet) return NULL;
    static FILE *f;
    static int tried;
    if (!tried) {
        tried = 1;
        const char *p = getenv("DEEPEEL_SNES_CPU_TRACE");
        if (p) f = fopen(p, "a");
    }
    return f;
}

/* cumulative cycles actually billed to the S-CPU (compat billing; the
 * desync "billed" domain compares against the reference's own total) */
unsigned long long snes_billed_total;

void snes_ppu_write(uint16_t at, uint8_t v);
uint8_t snes_ppu_read(uint16_t at);
void snes_dma_start(uint8_t mask, int immediate);
void snes_dma_run(uint32_t deadline, int immediate);
void snes_dma_prefetch(void);
void snes_hdma_line(void);
void snes_smp_port_write(unsigned n, uint8_t v);
void snes_smp_coro_grant(void);

snes_t machine; /* one machine per firmware, as the other runtimes' own */
int snes_quiet;
static snes_t stop_backup;
static int stop_hold;

/* diagnosis only: DEEPEEL_SNES_DMA_TRACE=path dates the writes to the WRAM
 * byte DEEPEEL_SNES_WATCH_ADDR */
FILE *snes_watch_file;
unsigned snes_watch_addr = ~0u;

static void watch_init(void) {
    static int tried;
    if (tried) return;
    tried = 1;
    const char *p = getenv("DEEPEEL_SNES_DMA_TRACE");
    if (p) snes_watch_file = fopen(p, "a");
    const char *w = getenv("DEEPEEL_SNES_WATCH_ADDR");
    if (w) snes_watch_addr = (unsigned)strtoul(w, 0, 0);
}

static inline uint64_t cpu_master_time(const snes_cpu_t *c) {
    return (uint64_t)6 * ((uint64_t)c->cycles + machine.dma_total) +
           (uint64_t)(uint32_t)c->slow + machine.dma_frac;
}

/* Read by gm0 --record-input, which finds it by its tag in the firmware:
 * the frame counter and the buttons byte the host wrote (as in the NES
 * and Sega runtimes).  snes_reset references it: --gc-sections would drop
 * it otherwise. */
static const struct { char tag[8]; uint32_t version; const volatile void *frame, *buttons, *extra; }
    snes_input_probe __attribute__((used, aligned(4))) = { "m0input", 1, &machine.frames, &machine.cpu.mdr, 0 };

uint64_t snes_ctx_key(const snes_cpu_t *cpu) {
    /* the emitter's layout: K, DBR, the direct page, then M (bit 0),
     * X (bit 1), E (bit 2) */
    return snes_ctx_pack(cpu->k, cpu->dbr, cpu->d, cpu->p, cpu->e);
}

/* the cartridge's windows: LoROM banks repeat every $800000 (A23 is not
 * connected), HiROM every $400000;
 * ExHiROM: banks $80-$FF at the file's start, $00-$7D at $400000 */
static uint32_t rom_offset(const snes_cpu_t *c, uint32_t at) {
    const unsigned bank = at >> 16, off = at & 0xFFFF;
    if (c->exhirom)
        return bank >= 0x80 ? (uint32_t)(bank & 0x3F) * 0x10000u + off
                            : 0x400000u + (uint32_t)(bank & 0x3F) * 0x10000u + off;
    if (c->hirom) return (uint32_t)(bank & 0x3F) * 0x10000u + off;
    return snes_lorom_offset(at, c->rom_bytes);
}

enum {
    FRAME_START, LINE_START, NMI_DELAY, VISIBLE_START, H_COMPARE, VISIBLE,
    HBLANK, DRAM_REFRESH, H_COMPARE_BEFORE_REFRESH
};

/* Snes9x places the NTSC HBlank event at 256 * 1368 / 342 = 1024
 * master clocks. The scheduler stores whole ticks of six clocks. */
#define S9X_NTSC_HBLANK_CLOCK 1024u

unsigned snes_s9x_slice_fraction(void) {
    return machine.s9x_idle_skip && !machine.pal && machine.frame_phase == VISIBLE
        ? S9X_NTSC_HBLANK_CLOCK % 6u : 0;
}

static uint32_t video_line_master(unsigned line);
static uint32_t hblank_clock(uint32_t start, uint32_t end) {
    (void)start; (void)end;
    if (!machine.s9x_idle_skip) {
        /* bsnes v085 mmio_r4212: HBlank from hcounter 1096 (and 0..2). */
        return machine.frame_start + (video_line_master(machine.scanline) + 1096u) / 6u;
    }
    if (machine.pal) return start + 256u * (end - start) / 340u;
    return start + S9X_NTSC_HBLANK_CLOCK / 6u;
}

static unsigned video_lines(void) {
    return (machine.pal ? 312u : 262u) +
        ((machine.video_flags & (SNES_VIDEO_ODD | SNES_VIDEO_INTERLACE)) == SNES_VIDEO_INTERLACE);
}

unsigned snes_scanline_count(void) { return video_lines(); }
unsigned snes_scanline_length(unsigned line) {
    if (!machine.pal && line == 240 &&
        (machine.video_flags & (SNES_VIDEO_ODD | SNES_VIDEO_INTERLACE)) == SNES_VIDEO_ODD)
        return 1360u;
    return 1364u;
}

static uint32_t video_line_master(unsigned line) {
    const int short_line = !machine.pal && line > 240 &&
        (machine.video_flags & (SNES_VIDEO_ODD | SNES_VIDEO_INTERLACE)) == SNES_VIDEO_ODD;
    return machine.video_fraction + line * 1364u - (short_line ? 4u : 0u);
}

uint32_t snes_ppu_line_master(unsigned line) { return video_line_master(line); }

void snes_ppu_latch_at_master(int64_t frame_master) {
    const unsigned lines = video_lines();
    int64_t m = frame_master;
    if (m < 0) m = 0;
    const int64_t frame_end = video_line_master(lines);
    if (m >= frame_end) m = frame_end - 1;
    unsigned vline = 0;
    while (vline + 1 < lines && m >= (int64_t)video_line_master(vline + 1)) vline++;
    int64_t hc = m - (int64_t)video_line_master(vline);
    if (hc < 0) hc = 0;
    const unsigned hcv = (unsigned)hc;
    const int field = (machine.video_flags & SNES_VIDEO_ODD) != 0;
    const int interlace = (machine.video_flags & SNES_VIDEO_INTERLACE) != 0;
    unsigned dot;
    if (!machine.pal && !interlace && vline == 240 && field)
        dot = hcv >> 2;
    else
        dot = (hcv - ((hcv > 1292) << 1) - ((hcv > 1310) << 1)) >> 2;
    if (dot > 339) dot = 339;
    machine.ophct = (uint16_t)dot;
    machine.opvct = (uint16_t)vline;
    machine.counters_latched = 1;
}

static uint32_t line_clock(unsigned line) {
    if (!machine.s9x_idle_skip)
        return machine.frame_start + video_line_master(line) / 6u;
    /* Snes9x 1.43 sets H_Max to 1368 on NTSC. */
    return machine.frame_start + line * (machine.pal ? 70928u : 59736u) /
        (machine.pal ? 312u : 262u);
}

static void apu_sync_to(uint32_t clock) {
    const uint32_t d = clock - machine.apu_at;
    if ((int32_t)d <= 0) return;
    snes_apu_run(d);
    machine.apu_at = clock;
}

/* bsnes charges the 40-clock DRAM refresh at the exact hcounter crossing,
 * potentially in the middle of an instruction and before a later bus
 * cycle of it.  The scheduler here charges it at the instruction boundary;
 * an access after that crossing must still see the stall. */
int snes_irq_compare_pending(void) {
    return machine.h_match &&
        (machine.frame_phase == H_COMPARE || machine.frame_phase == H_COMPARE_BEFORE_REFRESH);
}
uint32_t snes_cpu_refresh_extra(int write) {
    if (machine.s9x_idle_skip || machine.dram_done) return 0;
    const snes_cpu_t *c = &machine.cpu;
    const uint32_t atk = snes_cpu_access_ticks(write);
    const int64_t rem_line = (int64_t)(video_line_master(machine.scanline) % 6u);
    const int64_t off = 6LL * ((int64_t)c->cycles + (int64_t)machine.dma_stolen -
                               (int64_t)machine.line_start) +
                        (int64_t)c->slow + (int64_t)machine.dma_frac + (int64_t)atk - rem_line;
    const int64_t H = 538 - (int64_t)(machine.dma_d & 7u);
    return (off >= H && off < 1364) ? 40u : 0u;
}

/* The APU's clock in master clocks, modulo 2^32 (deltas stay small). */
static uint32_t apu_master_now(const snes_cpu_t *c, int write) {
    if (c == &machine.cpu && !machine.s9x_idle_skip && snes_cpu_virt_master())
        return (uint32_t)snes_cpu_virt_master();
    return (uint32_t)cpu_master_time(c) + snes_cpu_access_ticks(write) +
           snes_cpu_refresh_extra(write);
}

static void apu_sync_master_to(uint32_t master) {
    const uint32_t d = master - machine.apu_at;
    if ((int32_t)d <= 0) return;
    snes_apu_run_master(d);
    machine.apu_at = master;
}

static int32_t apu_compat_cpu_clock(void) {
    return 6 * (int32_t)(machine.cpu.cycles + machine.dma_stolen -
                         machine.line_start) + (int32_t)machine.cpu.slow;
}

void snes_apu_sync(void) {
    if (machine.s9x_idle_skip) {
        snes_apu_compat_run(apu_compat_cpu_clock(), 0);
        return;
    }
    apu_sync_master_to(apu_master_now(&machine.cpu, 0));
}

/* master clocks; 36 was enough on the case that needed it */
#define SNES_PORT_WRITE_LEAD 72u

static void snes_apu_sync_access(int write) {
    if (machine.s9x_idle_skip) { snes_apu_compat_run(apu_compat_cpu_clock(), 0); return; }
#ifdef SNES_PORT
    /* The port's CPU clock is not exact: a command written right after the
     * driver's echo can land before the driver clears its input ports ($F1),
     * which drops it (Illusion of Time hangs on the next upload).  Let the
     * S-SMP run a little ahead of every CPU write.  Nothing accumulates: the
     * later syncs find it already there. */
    if (write) {
        apu_sync_master_to(apu_master_now(&machine.cpu, write) + SNES_PORT_WRITE_LEAD);
        return;
    }
#endif
    apu_sync_master_to(apu_master_now(&machine.cpu, write));
}

#if defined(SNES_PORT) && defined(SNES_SMP_NATIVE)
/* A synchronous mailbox access never lends the driver extra time. */
uint8_t snes_sound_exchange(unsigned port, int send, uint8_t value) {
    snes_apu_sync_access(send);
    if (send) {
        machine.smp.ports_in[port] = value;
        snes_apu_port_unread |= (uint8_t)(1u << port);
        FILE *tf = snes_apu_trace_file();
        if (tf) fprintf(tf, "W f=%u p=%u v=%02x\n", machine.frames, port, value);
        snes_sound_command(port, value);
    }
    snes_smp_coro_grant();
    return machine.smp.ports_out[port];
}
#endif

/* A direct CPU data read can sample the NMI latch after the beam
 * crosses into VBlank, even while the interpreter is finishing the
 * preceding scanline's slice. The latch rises two master clocks in. */
uint8_t snes_read_rdnmi_timed(uint32_t ticks_after_fetch) {
    snes_cpu_t *c = &machine.cpu;
    const unsigned vblank = machine.vblank_line;
    const uint32_t line_master = video_line_master(vblank);
    const uint32_t edge = machine.frame_start + line_master / 6u;
    const int32_t from_edge = 6 * (int32_t)(c->cycles + machine.dma_stolen - edge) +
                              (int32_t)(c->slow + ticks_after_fetch) -
                              (int32_t)(line_master % 6u) - 2;
    uint8_t result = (uint8_t)(0x02 | (c->mdr & 0x70));
    if (machine.scanline + 1u == vblank && from_edge >= 0) {
        machine.video_flags |= SNES_VIDEO_RDNMI_ACK;
        result |= 0x80;
    } else if (c->vblank_flag && (machine.scanline != vblank || from_edge >= 0)) {
        c->vblank_flag = 0;
        result |= 0x80;
    }
    SNES_SINK(io, 0x4210, result, 0);
    c->mdr = result;
    return result;
}

/* $4212 samples the PPU status at the data cycle, not at the instruction
 * start: an absolute read issued at the last line of VBlank completes on
 * the next frame and sees bit 7 clear (bsnes v085 mmio_r4212 checks
 * vcounter() >= vblank_line). The same edge applies to the start of
 * VBlank and its overscan line. */
static void ppu_status_at_virt(int32_t vhc, int *vblank, int *hblank) {
    /* the virtual hcounter already is the exact data-cycle position */
    const int64_t vline = (int64_t)snes_cpu_virt_line();
    int64_t pos = vline * 1364 + (int64_t)vhc;
    int64_t line = pos / 1364;
    int64_t hc = pos % 1364;
    if (hc < 0) { hc += 1364; line--; }
    *vblank = line >= (int64_t)machine.vblank_line;
    *hblank = (hc <= 2 || hc >= 1096);
}
uint8_t snes_read_4212_timed(uint32_t ticks_after_fetch) {
    snes_cpu_t *c = &machine.cpu;
    const int64_t read_master = 6 * (int64_t)(c->cycles + machine.dma_stolen - machine.frame_start) +
                                (int64_t)c->slow + (int64_t)ticks_after_fetch;
    const int64_t frame_master = (int64_t)video_line_master(video_lines());
    const int64_t vblank_master = (int64_t)video_line_master(machine.vblank_line);
    /* the scheduler switches scanlines on the six-master-clock CPU cycle:
     * round the line edge down like line_clock()/snser_read_rdnmi_timed */
    const int64_t frame_end = frame_master - frame_master % 6;
    const int64_t vblank_edge = vblank_master - vblank_master % 6;
    int vblank = machine.vblank;
    int hblank = machine.hblank;
    if (!machine.s9x_idle_skip) {
        const int32_t vhc = snes_cpu_virt_hc();
        if (vhc != -0x7fffffff) ppu_status_at_virt(vhc, &vblank, &hblank);
    } else {
        if (read_master >= frame_end) vblank = 0;
        else if (!vblank && machine.scanline < machine.vblank_line && read_master >= vblank_edge)
            vblank = 1;
    }
    const uint8_t result = (uint8_t)((vblank ? 0x80 : 0) | (hblank ? 0x40 : 0) |
                                     (machine.alt_poll_timings ? machine.auto_joypad_active : machine.joy_busy) |
                                     (c->mdr & 0x3e));
    SNES_SINK(io, 0x4212, result, 0);
    c->mdr = result;
    return result;
}

/* I/O page: PPU ports, DMA, the APU's comm ports, NMI and WRAM port.
 * Unimplemented devices return open bus. */
static uint8_t io_read_raw(uint16_t at);
static uint8_t io_read(uint16_t at) {
    const uint8_t v = io_read_raw(at);
    SNES_SINK(io, at, v, 0);
    return v;
}
/* cycle-timed chip behaviour (ALU latency, serial pad shift): the snes9x
 * profile answers at once, and the port counts no cycles at all */
#ifdef SNES_PORT
#define SNES_TIMED 0
#else
#define SNES_TIMED (!machine.s9x_idle_skip)
#endif

static void alu_sync(void) {
    if (!machine.alu_mode) return;
    const unsigned need = machine.alu_mode == 1 ? 8u : 16u;
    const uint32_t spent = machine.cpu.cycles - machine.alu_start;
    if (spent >= need) {
        if (machine.alu_mode == 1) {
            machine.rd_mpy = (uint16_t)(machine.alu_multiplicand * machine.alu_operand);
            machine.rd_div = machine.alu_operand;
        } else {
            const unsigned n = machine.alu_dividend, d = machine.alu_operand;
            machine.rd_div = d ? (uint16_t)(n / d) : 0xFFFFu;
            machine.rd_mpy = d ? (uint16_t)(n % d) : (uint16_t)n;
        }
        machine.alu_mode = 0;
        return;
    }
    if (machine.alu_mode == 1) {
        uint16_t product = 0, div = (uint16_t)(machine.alu_operand << 8 | machine.alu_multiplicand);
        uint32_t shift = machine.alu_operand;
        for (unsigned i = 0; i < spent; i++, div >>= 1, shift <<= 1)
            if (div & 1) product = (uint16_t)(product + shift);
        machine.rd_mpy = product;
        machine.rd_div = div;
    } else {
        uint32_t rest = machine.alu_dividend, shift = (uint32_t)machine.alu_operand << 16;
        uint16_t quotient = 0;
        for (unsigned i = 0; i < spent; i++) {
            quotient = (uint16_t)(quotient << 1);
            shift >>= 1;
            if (rest >= shift) { rest -= shift; quotient |= 1; }
        }
        machine.rd_mpy = (uint16_t)rest;
        machine.rd_div = quotient;
    }
}

/* $4218-$421B while the auto-read shifts the pads in: 16 bits over 4224
 * master clocks from the start of vblank (fullsnes) */
static uint16_t joy_read(uint16_t done, uint16_t next) {
    if (!machine.joy_busy || !SNES_TIMED || machine.alt_poll_timings) return done;
    const int64_t at = ((int64_t)machine.scanline - machine.vblank_line) * 1364 +
        6 * ((int64_t)machine.cpu.cycles + machine.dma_stolen - machine.line_start) - 130;
    const unsigned bits = at <= 0 ? 0 : at >= 16 * 264 ? 16 : (unsigned)(at / 264);
    return (uint16_t)(((uint32_t)done << bits) | ((uint32_t)next >> (16 - bits)));
}

static uint8_t io_read_raw(uint16_t at) {
    snes_cpu_t *c = &machine.cpu;
    if (machine.sdd1_attached && at >= 0x4800 && at <= 0x4807 &&
        (at == 0x4800 || at == 0x4801 || at >= 0x4804))
        return snes_sdd1_io_read(at);
    if (at >= 0x2100 && at <= 0x213f) return snes_ppu_read(at);
    if (at >= 0x4300 && at <= 0x437f) {
        const unsigned r = at & 15; /* $43xF mirrors $43xB, $43xC-E are open bus */
        return r >= 12 && r < 15 ? c->mdr : machine.dma[(at >> 4) & 7][r == 15 ? 11 : r];
    }
    if (at >= 0x2140 && at <= 0x217f) {
        /* snes9x re-arms the S-SMP on CPU reads too (ppu.cpp, SPC700_SHUTDOWN:
         * IAPU.APUExecuting = Settings.APUEnabled; IAPU.WaitCounter++), and
         * returns OutPorts without running APU_EXECUTE mid-instruction. */
        if (machine.s9x_idle_skip) {
            machine.smp_wait_counter++;
            machine.smp_idle = 0;
            machine.smp_frozen = 0;
        } else {
            snes_apu_sync_access(0);
        }
        snes_smp_coro_grant();   /* the driver answers before the read samples
                                    (self-gates: no-op without the portage build) */
        {
            FILE *tf = snes_apu_trace_file();
            if (tf) fprintf(tf, "R c=%u d=%u l=%u f=%u p=%u v=%02x apu=%u spc=%llu cred=%d deb=%lld\n",
                            machine.cpu.cycles, machine.dma_stolen, machine.scanline,
                            machine.frames, at & 3, machine.smp.ports_out[at & 3], apu_master_now(c, 0), (unsigned long long)machine.smp.spc_cycles, (int)machine.smp.credit, (long long)machine.smp.debt);
        }
        return machine.smp.ports_out[at & 3];
    }
    switch (at) {
    case 0x4016: {
        unsigned bit;
        if (machine.joy_strobe) bit = (machine.joypad >> 15) & 1;
        else if (machine.joy_count >= 16) bit = 1;
        else {
            bit = (machine.joy_shift >> 15) & 1;
            machine.joy_shift <<= 1;
            machine.joy_count++;
        }
        return (c->mdr & 0xfc) | bit;
    }
    case 0x4017: { /* bits 2-4 are wired high; an empty port reads data 0 */
        unsigned bit = 0;
        if (machine.joy2_present) {
            if (machine.joy_strobe) bit = (machine.joypad2 >> 15) & 1;
            else if (machine.joy2_count >= 16) bit = 1;
            else {
                bit = (machine.joy2_shift >> 15) & 1;
                machine.joy2_shift <<= 1;
                machine.joy2_count++;
            }
        }
        return (uint8_t)((c->mdr & 0xe0) | 0x1c | bit);
    }
    case 0x4213: return machine.wrio; /* RDIO */
    case 0x4210: { /* RDNMI: the VBlank flag (cleared by the read), CPU 2 */
        /* bits 6-4 are open bus, as in Snes9x (ppu.cpp) and bsnes */
        const uint8_t v = (uint8_t)((c->vblank_flag ? 0x80 : 0) | 0x02 |
                                    (c->mdr & 0x70));
        c->vblank_flag = 0;
        return v;
    }
    case 0x4211: { /* TIMEUP: the H/V timer's flag, cleared by the read */
        uint8_t v = (uint8_t)((machine.timeup ? 0x80 : 0) |
                              (c->mdr & (machine.s9x_idle_skip ? 0x3f : 0x7f)));
        if (machine.s9x_idle_skip) {
            const unsigned hblank_start = machine.pal ? 256u * 1364u / 340u
                                                      : 1024u;
            const uint32_t clock = (uint32_t)(apu_compat_cpu_clock() + c->s9x_rest_clock);
            if (clock >= hblank_start) v |= 0x40;
        }
        machine.timeup = 0;
        c->irq_line = machine.fx_irq || machine.sa1_cpu_irq;
        if (machine.s9x_idle_skip && !c->irq_line) { c->irq_pending = 0; c->irq_count = 0; }
        return v;
    }
    case 0x4212: {
        int hblank = machine.hblank;
        if (!machine.s9x_idle_skip) {
            const int32_t vhc = snes_cpu_virt_hc();
            if (vhc != -0x7fffffff) {
                int vb = machine.vblank;
                ppu_status_at_virt(vhc, &vb, &hblank);
            }
        }
        if (machine.s9x_idle_skip) {
            const unsigned hblank_start = machine.pal ? 256u * 1364u / 340u
                                                      : 1024u;
            hblank = (uint32_t)(apu_compat_cpu_clock() + c->s9x_rest_clock) >= hblank_start;
        }
        return (uint8_t)((machine.vblank ? 0x80 : 0) | (hblank ? 0x40 : 0) |
                         (machine.alt_poll_timings ? machine.auto_joypad_active : machine.joy_busy) |
                         (c->mdr & 0x3e));
    }
    case 0x4214: alu_sync(); return (uint8_t)machine.rd_div; /* the division's quotient */
    case 0x4215: alu_sync(); return (uint8_t)(machine.rd_div >> 8);
    case 0x4216: alu_sync(); return (uint8_t)machine.rd_mpy;
    case 0x4217: alu_sync(); return (uint8_t)(machine.rd_mpy >> 8);
    case 0x2180: { /* the WRAM port */
        const uint8_t v = machine.wram[c->wram_addr & 0x1FFFF];
        SNES_SINK(wram, 0x7e0000u | c->wram_addr, v, 0);
        c->wram_addr = (c->wram_addr + 1) & 0x1FFFF;
        return v;
    }
    case 0x2181: return (uint8_t)c->wram_addr;
    case 0x2182: return (uint8_t)(c->wram_addr >> 8);
    case 0x2183: return (uint8_t)(c->wram_addr >> 16);
    case 0x4218: return (uint8_t)joy_read(machine.joy_auto, machine.joy_next);
    case 0x4219: return (uint8_t)(joy_read(machine.joy_auto, machine.joy_next) >> 8);
    case 0x421A: return (uint8_t)joy_read(machine.joy2_auto, machine.joy2_next);
    case 0x421B: return (uint8_t)(joy_read(machine.joy2_auto, machine.joy2_next) >> 8);
    case 0x421C: case 0x421D: case 0x421E: case 0x421F:
        return 0; /* the second data lines: no multitap */
    default: return c->mdr; /* open bus */
    }
}

static void io_write(uint16_t at, uint8_t v) {
    SNES_SINK(io, at, v, 1);
    snes_cpu_t *c = &machine.cpu;
    if (at >= 0x2100 && at <= 0x213f) { snes_ppu_write(at, v); return; }
    if (at >= 0x4300 && at <= 0x437f) {
        const unsigned r = at & 15;
        if (r < 12 || r == 15) machine.dma[(at >> 4) & 7][r == 15 ? 11 : r] = v;
        return;
    }
    if (at >= 0x2140 && at <= 0x217f) {
        if (!machine.s9x_idle_skip) snes_apu_sync_access(1);
        snes_smp_port_write(at & 3, v);
        snes_apu_port_unread |= (uint8_t)(1u << (at & 3));
        snes_smp_coro_grant();   /* the driver consumes the byte right here */
        {
            FILE *tf = snes_apu_trace_file();
            if (tf) fprintf(tf, "W c=%u d=%u l=%u f=%u p=%u v=%02x apu=%u spc=%llu cred=%d deb=%lld\n",
                            machine.cpu.cycles, machine.dma_stolen, machine.scanline,
                            machine.frames, at & 3, v, apu_master_now(c, 1), (unsigned long long)machine.smp.spc_cycles, (int)machine.smp.credit, (long long)machine.smp.debt);
        }
        return;
    }
    if (machine.sdd1_attached && at >= 0x4800 && at <= 0x4807 &&
        (at == 0x4800 || at == 0x4801 || at >= 0x4804)) {
        snes_sdd1_io_write(at, v);
        return;
    }
    switch (at) {
    case 0x4016:
        if ((v & 1) || machine.joy_strobe) {
            machine.joy_shift = machine.joypad;
            machine.joy_count = 0;
            machine.joy2_shift = machine.joypad2;
            machine.joy2_count = 0;
        }
        machine.joy_strobe = v & 1;
        break;
    case 0x420b: snes_dma_start(v, machine.frame_phase == FRAME_START); break;
    case 0x420c: machine.hdma_enable = v; break;
    case 0x4201: /* WRIO: the fall of bit 7 latches the counters */
        if ((machine.wrio & 0x80) && !(v & 0x80)) snes_ppu_latch_counters(1);
        machine.wrio = v;
        break;
    case 0x4202: machine.mpy_a = v; break;
    case 0x4203: /* unsigned 8x8 -> 16, started by the B write; RDDIV is
                  * left holding the multiplier */
        machine.rd_mpy = (uint16_t)(machine.mpy_a * v);
        machine.rd_div = v;
        if (SNES_TIMED) {
            machine.alu_mode = 1;
            machine.alu_multiplicand = machine.mpy_a;
            machine.alu_operand = v;
            machine.alu_start = machine.cpu.cycles;
        }
        break;
    case 0x4204: machine.div_l = v; break;
    case 0x4205: machine.div_h = v; break;
    case 0x4206: { /* unsigned 16/8 -> quotient and remainder; by zero:
                    * $FFFF and the dividend */
        const uint16_t n = (uint16_t)(machine.div_l | machine.div_h << 8);
        machine.rd_div = v ? (uint16_t)(n / v) : 0xFFFFu;
        machine.rd_mpy = v ? (uint16_t)(n % v) : n;
        if (SNES_TIMED) {
            machine.alu_mode = 2;
            machine.alu_dividend = n;
            machine.alu_operand = v;
            machine.alu_start = machine.cpu.cycles;
        }
        break;
    }
    case 0x420D: machine.memsel = v & 1u; break;
    case 0x4207: machine.htime = (uint16_t)((machine.htime & 0x100u) | v); break;
    case 0x4208: machine.htime = (uint16_t)((machine.htime & 0x0FFu) | (v & 1u) << 8); break;
    case 0x4209: machine.vtime = (uint16_t)((machine.vtime & 0x100u) | v); break;
    case 0x420a: machine.vtime = (uint16_t)((machine.vtime & 0x0FFu) | (v & 1u) << 8); break;
    case 0x4200: /* NMI, the H/V timer IRQ enables and the auto-read */
        if ((v & 0x80) && !c->nmi_enable && c->vblank_flag) {
            /* snes9x only raises the NMI from the $4200 enable inside the
             * first 15 lines after vblank start (ppu.cpp S9xSetCPU 0x4200:
             * V_Counter >= ScreenHeight + 1 && <= ScreenHeight + 15,
             * $4210 bit7 set, !NMIActive).  Enabling NMI late in vblank
             * must not fire a spurious interrupt (Star Ocean enables it
             * with CLI/JSL at line 256). */
            if (!machine.s9x_idle_skip ||
                (machine.scanline >= machine.vblank_line &&
                 machine.scanline <= machine.vblank_line + 14u)) {
                c->nmi_pending = 1;
                /* snes9x's write path arms the same dispatch delay
                 * (ppu.cpp:1660: NMICycleCount = NMITriggerPoint = 4, i.e.
                 * three instructions run before the NMI is taken);
                 * bsnes samples the transition at the next instruction's
                 * last_cycle, so the next instruction runs first */
                if (machine.s9x_idle_skip) c->nmi_delay = 3;
                else c->nmi_write_delay = 1;
            }
        }
        c->nmi_enable = (v & 0x80) != 0;
        machine.h_irq_en = (v & 0x10) != 0;
        machine.v_irq_en = (v & 0x20) != 0;
        machine.joy_auto_enable = v & 1;
        if (!(v & 0x30)) { /* both timers off: the flag drops */
            machine.timeup = 0;
            c->irq_line = machine.fx_irq || machine.sa1_cpu_irq;
            /* the line's pending match goes with the timers */
            if (!machine.s9x_idle_skip) machine.h_match = 0;
        }
        break;
    case 0x2180:
        machine.wram[c->wram_addr & 0x1FFFF] = v;
        SNES_SINK(wram, 0x7e0000u | c->wram_addr, v, 1);
        if (snes_watch_file && (c->wram_addr & 0x1FFFF) == snes_watch_addr)
            fprintf(snes_watch_file, "DMA sl=%u wa=%06x v=%02x\n",
                    machine.scanline, 0x7e0000u | c->wram_addr, v);
        c->wram_addr = (c->wram_addr + 1) & 0x1FFFF;
        break;
    case 0x2181: c->wram_addr = (c->wram_addr & 0x1FF00) | v; break;
    case 0x2182: c->wram_addr = (c->wram_addr & 0x100FF) | (uint32_t)v << 8; break;
    case 0x2183: c->wram_addr = (c->wram_addr & 0x0FFFF) | (uint32_t)(v & 1) << 16; break;
    default: break; /* unimplemented device */
    }
}

/* the SRAM window $6000-$7FFF: HiROM banks $20-$3F/$A0-$BF, and banks
 * $00-$3F/$80-$BF on the S-DD1 boards (a plain LoROM leaves the area to
 * the expansion port; the snes9x profile still maps it); the window mirrors the cartridge's declared size */
static int sram_window(snes_cpu_t *c, uint32_t at) {
    const unsigned bank = at >> 16, off = at & 0xFFFF;
    if (off < 0x6000 || off >= 0x8000) return 0;
    if (!(bank <= 0x3F || (bank >= 0x80 && bank <= 0xBF))) return 0;
    if (!(c->hirom || c->exhirom)) /* the snes9x profile keeps its replays' map */
        return machine.sdd1_attached || machine.s9x_idle_skip;
    return (bank & 0x3F) >= 0x20;
}

/* LoROM cartridges put the SRAM at banks $70-$7D/$F0-$FF, offsets
 * $0000-$7FFF (the SuperFX has its own RAM there) */
static int sram_bank_window(snes_cpu_t *c, uint32_t at) {
    const unsigned bank = at >> 16;
    if (c->hirom || c->exhirom || (at & 0x8000u)) return 0;
    /* With S-DD1 the $F0-$FF window is the chip's fourth 1 MiB ROM bank
     * (snes9x memmap.cpp cmemory::MapRAM maps SRAM only at $70-$7D). */
    return (bank >= 0x70 && bank <= 0x7D) || (bank >= 0xF0 && !machine.sdd1_attached);
}

/* HiROM stacks 8 KiB a bank, LoROM 32 KiB a bank */
static uint32_t sram_window_index(uint32_t at) {
    return (((at >> 16) & 0x1Fu) * 0x2000u + (at & 0x1FFFu)) & (machine.sram_bytes - 1);
}
static uint32_t sram_bank_index(uint32_t at) {
    return (((at >> 16) & 0x0Fu) * 0x8000u + (at & 0x7FFFu)) & (machine.sram_bytes - 1);
}

/* the DSP-1's register window: LoROM banks $30-$3F/$B0-$BF ($20-$3F/$A0-$BF
 * on a board with RAM, Fullsnes "DSP Mapping"), DR at $8000-$BFFF and SR at
 * $C000-$FFFF; HiROM banks $00-$1F/$80-$9F, DR at $6000-$6FFF and SR at
 * $7000-$7FFF. The DSP-1B HiROM boards decode $20-$2F instead of $10-$1F,
 * where the older boards mirror their SRAM: the header cannot tell them
 * apart, so those banks stay SRAM. */
static int dsp1_window(snes_cpu_t *c, uint32_t at) {
    if (!machine.dsp1_attached) return 0;
    const unsigned bank = at >> 16, off = at & 0xFFFF;
    if (c->hirom)
        return off >= 0x6000 && off < 0x8000 &&
               (bank <= 0x1F || (bank >= 0x80 && bank <= 0x9F));
    const unsigned low = machine.sram_bytes ? 0x20u : 0x30u;
    return off >= 0x8000 && (bank & 0x7Fu) >= low && (bank & 0x7Fu) <= 0x3Fu;
}

static int dsp1_status(const snes_cpu_t *c, uint32_t at) {
    return (at & 0xFFFFu) >= (c->hirom ? 0x7000u : 0xC000u);
}

/* the SuperFX's register window: banks $00-$3F/$80-$BF at $3000-$34FF
 * (the registers and the cache, mirrored on the low 10 bits) */
static int any_new_mapper(void) {
    return machine.spc7110_attached | machine.srtc_attached | machine.obc1_attached |
           machine.cx4_attached | machine.upd_attached | machine.st018_attached;
}

static int fx_window(snes_cpu_t *c, uint32_t at) {
    if (!machine.fx_attached) return 0;
    const unsigned bank = at >> 16, off = at & 0xFFFF;
    if (!(bank <= 0x3F || (bank >= 0x80 && bank <= 0xBF))) return 0;
    return off >= 0x3000 && off < 0x3500;
}

/* the GSU's RAM: the CPU's windows are banks $00-$3F/$80-$BF at $6000-$7FFF
 * and banks $70-$7F over the full offset (banks $70/$71 are 128 KiB of space,
 * the installed 32 or 64 KiB mirrored); writes always land; when the GSU
 * holds the RAM bus — running, RAN set — the reads see open bus */
uint32_t snes_fx_ram_mask = 0x7FFF;

static unsigned fx_ram_index(uint32_t at) {
    const unsigned bank = at >> 16;
    /* banks $00-$3F/$80-$BF: the 8 KiB window shows the RAM's start */
    return (bank >= 0x70 && bank <= 0x7F) ? (at & snes_fx_ram_mask) : (at & 0x1FFFu);
}

static int fx_ram_window(snes_cpu_t *c, uint32_t at) {
    if (!machine.fx_attached) return 0;
    const unsigned bank = at >> 16, off = at & 0xFFFF;
    if (bank >= 0x70 && bank <= 0x7F) return 1;
    if (!(bank <= 0x3F || (bank >= 0x80 && bank <= 0xBF))) return 0;
    return off >= 0x6000 && off < 0x8000;
}

/* while the GSU owns the bus (running, RON set), the CPU's ROM reads see
 * its contention pattern instead of the cartridge */
static const uint8_t fx_bus_vector[16] = {
    0x00, 0x01, 0x00, 0x01, 0x04, 0x01, 0x00, 0x01,
    0x00, 0x01, 0x08, 0x01, 0x00, 0x01, 0x0c, 0x01,
};

#ifdef SNES_TRACE
snes_sinks_t snes_sinks;
uint8_t snes_access_kind;
/* the S-CPU's side of the SA-1: its registers, or the banked BW-RAM */
static void trace_sa1(uint32_t at, uint8_t v, int write) {
    const unsigned off = at & 0xFFFF;
    if ((at >> 20) != 4 && off < 0x2400)
        SNES_SINK(io, (uint16_t)off, v, write);
}
#endif

static int spc7110_overlay(uint32_t at) {
    if (!machine.spc7110_attached) return 0;
    const unsigned bank = at >> 16, off = at & 0xffff;
    if (bank <= 0x3f || (bank >= 0x80 && bank <= 0xbf))
        return (off >= 0x4800 && off < 0x4843) || (off >= 0x6000 && off < 0x8000);
    return bank == 0x50;
}
static int32_t __attribute__((noinline)) rom_index_mapped(uint32_t at) {
    snes_cpu_t *c = &machine.cpu;
    unsigned bank = at >> 16, off = at & 0xffff;
    int full = (bank >= 0x40 && bank <= 0x7d) || bank >= 0xc0;
    if (bank == 0x7e || bank == 0x7f || (!full && off < 0x8000) ||
        (machine.sa1_attached && snes_sa1_window(c, at)) ||
        fx_ram_window(c, at) || dsp1_window(c, at) ||
        spc7110_overlay(at) || snes_obc1_window(at) || snes_cx4_window(at) ||
        snes_upd_window(at) ||
        (machine.srtc_attached && (bank <= 0x3f || (bank >= 0x80 && bank <= 0xbf)) &&
         off >= 0x2800 && off <= 0x2801) ||
        (machine.sram_bytes && sram_bank_window(c, at))) return -1;
    if (machine.sdd1_attached && !machine.sa1_attached && !machine.fx_attached &&
        !machine.dsp1_attached && !any_new_mapper() &&
        (bank >= 0xC0 || ((bank <= 0x3F || (bank >= 0x80 && bank <= 0xBF)) && off >= 0x8000))) {
        const uint32_t index = snes_sdd1_rom_index(at);
        return index < c->rom_bytes ? (int32_t)index : -1;
    }
    if (machine.spc7110_attached) return snes_spc7110_rom_index(at);
    uint32_t index = machine.fx_attached && bank >= 0x40 && bank <= 0x5f ?
                     (bank - 0x40) * 0x10000u + off : rom_offset(c, at);
    if (full && (c->hirom || c->exhirom) && c->rom_bytes) index %= c->rom_bytes;
    return index < c->rom_bytes ? (int32_t)index : -1;
}

int32_t snes_rom_index(uint32_t at) {
    const snes_cpu_t *c = &machine.cpu;
    /* Every high half-bank in a plain LoROM is cartridge ROM except WRAM. */
    if ((at & 0x8000u) && (at >> 17) != 0x3f &&
        !c->hirom && !c->exhirom && !machine.sa1_attached &&
        !machine.fx_attached && !machine.dsp1_attached && !machine.sdd1_attached &&
        !any_new_mapper()) {
        const uint32_t index = snes_lorom_offset(at, c->rom_bytes);
        return index < c->rom_bytes ? (int32_t)index : -1;
    }
    return rom_index_mapped(at);
}

uint8_t snes_peek(uint32_t at) {
    int32_t index = snes_rom_index(at);
    if (index >= 0) return machine.cpu.rom[index];
    unsigned bank = at >> 16, off = at & 0xffff;
    if (bank == 0x7e || bank == 0x7f) return machine.wram[at & 0x1ffff];
    if (!(bank & 0x40) && off < 0x2000) return machine.wram[off];
    if (machine.obc1_attached && snes_obc1_window(at)) {
        const int32_t ram = snes_obc1_offset(at);
        return ram >= 0 ? machine.sram[ram] : snes_obc1_read(at);
    }
    if (machine.cx4_attached && snes_cx4_window(at)) return snes_cx4_read(at);
    return machine.cpu.mdr;
}


/* the master clock a chip that runs beside the S-CPU must have reached */
static uint64_t coprocessor_clock(void) {
    return 6ULL * ((uint64_t)machine.cpu.cycles + machine.dma_total);
}

/* New cartridge/interrupt/clock devices, checked before the generic I/O
 * and SRAM windows.  Returns 1 when the access was handled. */
static int new_mapper_read(uint32_t at, uint8_t *out, unsigned kind) {
    const unsigned bank = at >> 16, off = at & 0xffff;
    if (machine.spc7110_attached && snes_spc7110_window(at)) {
        if (bank == 0x50) { *out = snes_spc7110_io_read(0x4800); SNES_SINK(io, 0x4800, *out, 0); return 1; }
        if (bank <= 0x3f || (bank >= 0x80 && bank <= 0xbf)) {
            if (off >= 0x4800 && off < 0x4840) { *out = snes_spc7110_io_read(off); SNES_SINK(io, (uint16_t)off, *out, 0); return 1; }
            if (off >= 0x4840 && off <= 0x4842) {
                *out = machine.spc7110_rtc_attached ? snes_epsonrtc_read((uint16_t)(off - 0x4840)) : machine.cpu.mdr;
                SNES_SINK(io, (uint16_t)off, *out, 0);
                return 1;
            }
            if (off >= 0x6000 && off < 0x8000) { *out = snes_spc7110_sram_read(at); SNES_SINK(cart, off - 0x6000, 0); return 1; }
            if (off >= 0x8000) {
                const int32_t ri = snes_spc7110_rom_index(at);
                *out = snes_spc7110_rom_read(at);
                if (ri >= 0) SNES_SINK(rom, (uint32_t)ri, kind);
                return 1;
            }
        }
        if (bank >= 0xc0) {
            const int32_t ri = snes_spc7110_rom_index(at);
            *out = snes_spc7110_rom_read(at);
            if (ri >= 0) SNES_SINK(rom, (uint32_t)ri, kind);
            return 1;
        }
    }
    if (machine.srtc_attached && (bank <= 0x3f || (bank >= 0x80 && bank <= 0xbf)) &&
        off >= 0x2800 && off <= 0x2801) {
        *out = snes_srtc_read(off); SNES_SINK(io, (uint16_t)off, *out, 0);
        return 1;
    }
    if (machine.obc1_attached && snes_obc1_window(at)) {
        *out = snes_obc1_read(at);
        SNES_SINK(io, (uint16_t)off, *out, 0); SNES_SINK(cart, off & 0x1fff, 0);
        return 1;
    }
    if (machine.cx4_attached && snes_cx4_window(at)) {
        snes_cx4_run(coprocessor_clock());
        *out = snes_cx4_read(at);
        SNES_SINK(io, (uint16_t)off, *out, 0); SNES_SINK(cart, (off - 0x6000) & 0x1fff, 0);
        return 1;
    }
    const int upd = snes_upd_window(at);
    if (upd) {
        snes_upd_run(coprocessor_clock());
        *out = snes_upd_read(at);
        if (upd == 3) SNES_SINK(cart, at & 0xfff, 0);
        else SNES_SINK(io, (uint16_t)off, *out, 0);
        return 1;
    }
    return 0;
}
static int new_mapper_write(uint32_t at, uint8_t v) {
    const unsigned bank = at >> 16, off = at & 0xffff;
    if (machine.spc7110_attached && snes_spc7110_window(at)) {
        if (bank == 0x50) { snes_spc7110_io_write(0x4800, v); SNES_SINK(io, 0x4800, v, 1); return 1; }
        if (bank <= 0x3f || (bank >= 0x80 && bank <= 0xbf)) {
            if (off >= 0x4800 && off < 0x4840) { snes_spc7110_io_write(off, v); SNES_SINK(io, (uint16_t)off, v, 1); return 1; }
            if (off >= 0x4840 && off <= 0x4842) {
                if (machine.spc7110_rtc_attached) snes_epsonrtc_write((uint16_t)(off - 0x4840), v);
                SNES_SINK(io, (uint16_t)off, v, 1);
                return 1;
            }
            if (off >= 0x6000 && off < 0x8000) { snes_spc7110_sram_write(at, v); SNES_SINK(cart, off - 0x6000, 1); return 1; }
        }
        if (bank >= 0xc0) return 1;
    }
    if (machine.srtc_attached && (bank <= 0x3f || (bank >= 0x80 && bank <= 0xbf)) &&
        off >= 0x2800 && off <= 0x2801) {
        snes_srtc_write(off, v); SNES_SINK(io, (uint16_t)off, v, 1);
        return 1;
    }
    if (machine.obc1_attached && snes_obc1_window(at)) {
        snes_obc1_write(at, v); SNES_SINK(io, (uint16_t)off, v, 1); SNES_SINK(cart, off & 0x1fff, 1);
        return 1;
    }
    if (machine.cx4_attached && snes_cx4_window(at)) {
        snes_cx4_run(coprocessor_clock());
        snes_cx4_write(at, v); SNES_SINK(io, (uint16_t)off, v, 1); SNES_SINK(cart, (off - 0x6000) & 0x1fff, 1);
        return 1;
    }
    const int upd = snes_upd_window(at);
    if (upd) {
        snes_upd_run(coprocessor_clock());
        snes_upd_write(at, v);
        if (upd == 3) SNES_SINK(cart, at & 0xfff, 1);
        else SNES_SINK(io, (uint16_t)off, v, 1);
        return 1;
    }
    return 0;
}

uint8_t snes_bus_read(uint32_t at) {
#ifdef SNES_TRACE
    const unsigned kind = snes_access_kind; /* consumed by every read */
    snes_access_kind = SNES_ROM_DATA;
#define TRACE_ROM(offset) SNES_SINK(rom, (offset), kind)
#else
    const unsigned kind = 0;
#define TRACE_ROM(offset) ((void)0)
#endif
    snes_cpu_t *c = &machine.cpu;
    /* Nearly every read: banks $00-$3F/$80-$BF from $8000 on a cartridge with
     * no coprocessor to overlay them.  Past the image it falls through. */
    if ((at & 0x408000u) == 0x8000u &&
        !(machine.sa1.active | machine.sa1_attached | machine.fx_attached |
          machine.dsp1_attached | machine.sdd1_attached | any_new_mapper())) {
        const uint32_t fo = rom_offset(c, at);
        if (fo < c->rom_bytes) {
            TRACE_ROM(fo);
            return c->mdr = c->rom[fo];
        }
    }
    if (machine.sa1.active) return snes_sa1_bus_read(at);
    const unsigned bank = at >> 16, off = at & 0xFFFF;
    if (machine.sdd1_attached && bank >= 0xC0) {
        uint8_t dv;
        if (snes_sdd1_dma_read(at, &dv)) return c->mdr = dv;
    }
    uint8_t v;
    if (bank == 0x7E || bank == 0x7F) { /* the whole 128 KiB */
        v = machine.wram[at & 0x1FFFF];
        SNES_SINK(wram, at, v, 0);
    } else if (off < 0x2000 && (bank <= 0x3F || (bank >= 0x80 && bank <= 0xBF))) {
        v = machine.wram[at & 0x1FFF]; /* the WRAM mirror */
        SNES_SINK(wram, at, v, 0);
    } else if (machine.sa1_attached && snes_sa1_window(c, at)) {
        snes_sa1_run(c->cycles + machine.dma_total); /* the register access syncs the SA-1 */
        v = snes_sa1_cpu_read(at);
#ifdef SNES_TRACE
        trace_sa1(at, v, 0);
#endif
    } else if (new_mapper_read(at, &v, kind)) {
        /* handled by an attached mapper/coprocessor */
    } else if (off >= 0x2000 && off < 0x6000 &&
               (bank <= 0x3F || (bank >= 0x80 && bank <= 0xBF)) && !fx_window(c, at)) {
        v = io_read(off);
    } else if (fx_window(c, at)) {
        const uint64_t tg_ = cpu_master_time(c) + snes_cpu_access_ticks(0) + snes_cpu_refresh_extra(0);
        snes_fx_run(tg_); /* the register access syncs the GSU */
        v = snes_fx_reg_read(off);
        SNES_SINK(io, (uint16_t)off, v, 0);
    } else if (fx_ram_window(c, at)) {
        if ((machine.fx.sfr & 0x20) && (machine.fx.scmr & 0x08)) v = c->mdr; /* the GSU owns the RAM */
        else v = machine.fx_ram[fx_ram_index(at)];
        SNES_SINK(cart, fx_ram_index(at), 0);
    } else if (dsp1_window(c, at)) {
        v = dsp1_status(c, at) ? snes_dsp1_sr_read() : snes_dsp1_dr_read();
        SNES_SINK(io, (uint16_t)off, v, 0);
    } else if (machine.sram_bytes && sram_window(c, at)) {
        v = machine.sram[sram_window_index(at)];
        SNES_SINK(cart, sram_window_index(at), 0);
    } else if (machine.sram_bytes && sram_bank_window(c, at)) {
        v = machine.sram[sram_bank_index(at)];
        SNES_SINK(cart, sram_bank_index(at), 0);
    } else if ((bank >= 0x40 && bank <= 0x7D) || bank >= 0xC0) {
        /* LoROM: the upper banks go on through the ROM; HiROM/ExHiROM: $C0-$FF is the ROM's start, the mirrors
         * wrap on the declared size */
        if (c->hirom || c->exhirom) {
            const uint32_t fo = rom_offset(c, at) % (c->rom_bytes ? c->rom_bytes : 1);
            v = c->rom[fo];
            TRACE_ROM(fo);
        } else {
            /* Snes9x AlphaROMMap (S-DD1's 48Mbit LoROM layout): $40-$7D
             * are whole linear 64 KiB banks over the first 4 MiB.  The
             * SuperFX $40-$5F linear banks share the same formula. */
            const uint32_t fo = (machine.sdd1_attached && bank >= 0xC0)
                                    ? snes_sdd1_rom_index(at)
                                    : ((machine.sdd1_attached || machine.fx_attached) && bank <= 0x5F)
                                          ? (uint32_t)(bank - 0x40) * 0x10000u + off
                                          : machine.sdd1_attached
                                                ? (uint32_t)((bank - 0x40u) & 0x3Fu) * 0x10000u + off
                                                : rom_offset(c, at);
            v = fo < c->rom_bytes ? c->rom[fo] : c->mdr;
            if (fo < c->rom_bytes) TRACE_ROM(fo);
        }
    } else if (off < 0x8000) {
        v = c->mdr; /* nothing answers in the expansion area */
    } else { /* banks $00-$3F and $80-$BF from $8000: the cartridge */
        if (machine.fx_attached && (machine.fx.sfr & 0x20) && (machine.fx.scmr & 0x10))
            v = fx_bus_vector[at & 15];
        else {
            const uint32_t fo = machine.sdd1_attached ? snes_sdd1_rom_index(at)
                                                      : rom_offset(c, at);
            v = fo < c->rom_bytes ? c->rom[fo] : c->mdr;
            if (fo < c->rom_bytes) TRACE_ROM(fo);
        }
        if (machine.sa1_attached && bank == 0) { /* the SA-1's vector hand */
            const int vo = snes_sa1_vector_override(at);
            if (vo >= 0) v = (uint8_t)vo;
        }
    }
    c->mdr = v;
    return v;
}

void snes_bus_write(uint32_t at, uint8_t v) {
    snes_cpu_t *c = &machine.cpu;
    c->mdr = v;
    if (machine.sa1.active) { snes_sa1_bus_write(at, v); return; }
    const unsigned bank = at >> 16, off = at & 0xFFFF;
    if (bank == 0x7E || bank == 0x7F) {
        if (snes_watch_file && (at & 0x1FFFF) == snes_watch_addr)
            fprintf(snes_watch_file, "W sl=%u f=%u a=%06x v=%02x pc=%02x%04x\n",
                    machine.scanline, machine.frames, at, v, c->k, c->pc);
        machine.wram[at & 0x1FFFF] = v;
        SNES_SINK(wram, at, v, 1);
    } else if (off < 0x2000 && (bank <= 0x3F || (bank >= 0x80 && bank <= 0xBF))) {
        if (snes_watch_file && (at & 0x1FFF) == snes_watch_addr)
            fprintf(snes_watch_file, "M sl=%u f=%u a=%06x v=%02x pc=%02x%04x\n",
                    machine.scanline, machine.frames, at, v, c->k, c->pc);
        machine.wram[at & 0x1FFF] = v;
        SNES_SINK(wram, at, v, 1);
    } else if (machine.sa1_attached && snes_sa1_window(c, at)) {
        snes_sa1_run(c->cycles + machine.dma_total);
        snes_sa1_cpu_write(at, v);
#ifdef SNES_TRACE
        trace_sa1(at, v, 1);
#endif
    } else if (new_mapper_write(at, v)) {
        /* handled by an attached mapper/coprocessor */
    } else if (off >= 0x2000 && off < 0x6000 &&
               (bank <= 0x3F || (bank >= 0x80 && bank <= 0xBF)) && !fx_window(c, at)) {
        io_write(off, v);
    } else if (fx_window(c, at)) {
        snes_fx_run(cpu_master_time(c) + snes_cpu_access_ticks(1) + snes_cpu_refresh_extra(1)); /* the register access syncs the GSU */
        snes_fx_reg_write(off, v);
        SNES_SINK(io, (uint16_t)off, v, 1);
    } else if (fx_ram_window(c, at)) {
        const unsigned fi = fx_ram_index(at);
        machine.fx_ram[fi] = v; /* writes land even while the GSU runs */
        SNES_SINK(cart, fi, 1);
    } else if (dsp1_window(c, at)) {
        if (!dsp1_status(c, at)) snes_dsp1_dr_write(v); /* SR is read-only */
        SNES_SINK(io, (uint16_t)off, v, 1);
    } else if (machine.sram_bytes && sram_window(c, at)) {
        machine.sram[sram_window_index(at)] = v;
        machine.sram_dirty = 1;
        SNES_SINK(cart, sram_window_index(at), 1);
    } else if (machine.sram_bytes && sram_bank_window(c, at)) {
        machine.sram[sram_bank_index(at)] = v;
        machine.sram_dirty = 1;
        SNES_SINK(cart, sram_bank_index(at), 1);
    }
    /* cartridge writes: nothing (the games' registers live in the I/O page) */
}

void snes_init(const uint8_t *rom, uint32_t rom_bytes, int map, uint32_t sram_bytes, int dsp1,
               int sa1_attached, int fx_attached, int sdd1_attached) {
    snes_cpu_t *c = &machine.cpu;
    watch_init();
    snes_apu_trace_open();
    memset(&machine, 0, sizeof machine);
#ifdef SNES_VIDEO_CAPTURE
    memset(snes_vram_dirty, 1, sizeof snes_vram_dirty);
    memset(snes_cgram_dirty, 1, sizeof snes_cgram_dirty);
    memset(snes_oam_dirty, 1, sizeof snes_oam_dirty);
#endif
    machine.spc_ports_in_ram = 1; /* the console's; a replay profile may clear it */
    c->wram = machine.wram;
    c->rom = rom;
    c->rom_bytes = rom_bytes;
    c->hirom = map == 1;
    c->exhirom = map == 2;
    {   /* the destination code: the games test $213F's NTSC/PAL bit against it */
        const uint32_t at = map == 2 ? 0x40FFD9u : (map ? 0xFFD9u : 0x7FD9u);
        const unsigned dest = at < rom_bytes ? rom[at] : 1;
        machine.pal = (uint8_t)((dest >= 2 && dest <= 0x0C) || dest == 0x11);
    }
    machine.sram_bytes = sram_bytes;
    /* snes9x 1.43's APU timing hacks (memmap.cpp S9xLoadROM): the default
     * ONE_APU_CYCLE is 21; the ROMId "JG" games (Illusion of Gaia, Gaia
     * Gensouki) run the S-SMP at 13. Only read under the compat profile.
     * The machine glue may already express the same hack as the SPC clock
     * (master/13); then OneCycle must follow or the charge double-counts. */
    {   /* the ROMId is header+0x02 (memmap.cpp ParseSNESHeader): $7FB2
         * (LoROM), $FFB2 (HiROM), $40FFB2 (extended HiROM) */
        const uint32_t at = map == 2 ? 0x40FFB2u : (map ? 0xFFB2u : 0x7FB2u);
        machine.s9x_apu_onecycle = 21;
        if ((at + 2 <= rom_bytes && rom[at] == 'J' && rom[at + 1] == 'G') ||
            (rom_bytes > 0x7FB2 && rom[0x7FB2] == 'J') || (rom_bytes > 0xFFB2 && rom[0xFFB2] == 'J'))
            machine.s9x_apu_onecycle = 13;
        else if (machine.spc_clock_hz == 21477272u / 13u)
            machine.s9x_apu_onecycle = 13;
        /* memmap.cpp ApplyROMFixes: Star Ocean (ARF), Tales of Phantasia
         * (ATV), Terranigma (AQT), Robotrek (E9 ), ActRaiser etc. need the
         * APU paced with OneCycle = 15.  Star Ocean's boot handshake with
         * the S-SMP is late by ~11 frames at 21, which misses the early TAS
         * inputs (New Game at frame 222). */
        else if (at + 3 <= rom_bytes &&
                 (!memcmp(rom + at, "ARF", 3) || !memcmp(rom + at, "ATV", 3) ||
                  !memcmp(rom + at, "AQT", 3) || !memcmp(rom + at, "E9 ", 3) ||
                  !memcmp(rom + at, "APR", 3) || !memcmp(rom + at, "A4B", 3) ||
                  !memcmp(rom + at, "Y7 ", 3) || !memcmp(rom + at, "Y9 ", 3) ||
                  !memcmp(rom + at, "APB", 3)))
            machine.s9x_apu_onecycle = 15;
    }
    machine.dsp1_attached = (uint8_t)(dsp1 != 0);
    machine.fx_attached = (uint8_t)(fx_attached != 0);
    machine.sa1_attached = (uint8_t)(sa1_attached != 0);
    machine.sdd1_attached = (uint8_t)(sdd1_attached != 0);
    const int dsp_kind = snes_header_dsp_kind(rom, rom_bytes, map);
    if (dsp_kind >= 2 && dsp_kind <= 4) {
        machine.dsp1_attached = 0;
        machine.upd_attached = (uint8_t)(SNES_UPD_DSP2 + dsp_kind - 2);
    }
    const int spc = snes_header_spc7110(rom, rom_bytes, map);
    machine.spc7110_attached = (uint8_t)(spc != 0);
    machine.spc7110_rtc_attached = (uint8_t)(spc && snes_header_spc7110_rtc(rom, rom_bytes, map));
    machine.obc1_attached = (uint8_t)snes_header_obc1(rom, rom_bytes, map);
    machine.srtc_attached = (uint8_t)snes_header_srtc(rom, rom_bytes, map);
    machine.cx4_attached = (uint8_t)snes_header_cx4(rom, rom_bytes, map);
    if (snes_header_st010(rom, rom_bytes, map)) {
        machine.upd_attached = snes_header_st011(rom, rom_bytes, map) ? SNES_UPD_ST011 : SNES_UPD_ST010;
        if (!sram_bytes) machine.sram_bytes = 4096; /* the chip's own battery-backed RAM */
    }
    machine.st018_attached = (uint8_t)snes_header_st018(rom, rom_bytes, map);
    if (machine.upd_attached) { /* many dumps carry the chip's firmware after the cartridge */
        static const uint16_t sizes[3] = {8192, 10240, 53248};
        for (unsigned i = 0; i < 3; ++i)
            if (rom_bytes > 32768u && (rom_bytes & 0x7fff) == (sizes[i] & 0x7fffu) &&
                snes_upd_firmware(rom + rom_bytes - sizes[i], sizes[i]) && snes_upd_ready()) {
                c->rom_bytes = rom_bytes - sizes[i];
                break;
            }
    }
    if (machine.spc7110_attached && !sram_bytes) machine.sram_bytes = 8192;
    if (machine.obc1_attached && !sram_bytes) machine.sram_bytes = 8192;
    snes_fx_ram_mask = snes_header_fx_ram_size(rom, rom_bytes) - 1;
    if (machine.fx_attached) memset(machine.fx_ram, 0xff, sizeof machine.fx_ram); /* powered on */
    snes_dsp1_reset();
    snes_fx_reset();
    snes_sa1_reset();
    snes_sdd1_reset();
    snes_spc7110_reset();
    snes_srtc_reset();
    snes_epsonrtc_reset();
    snes_obc1_reset();
    snes_upd_reset();
    snes_cx4_reset();
    machine.dma_d = 0;
    machine.dram_done = 0;
    snes_reset();
}

/* BizHawk Libsnes samples one continuous, zero-seeded stream on power-on. */
void snes_power_ram_bsnes087(void) {
    uint32_t lfsr = 0;
    uint8_t *const domains[] = {machine.wram, machine.smp.ram};
    const size_t sizes[] = {sizeof machine.wram, sizeof machine.smp.ram};
    for (unsigned domain = 0; domain < sizeof sizes / sizeof *sizes; ++domain) {
        for (size_t i = 0; i < sizes[domain]; ++i) {
            lfsr = (lfsr >> 1) ^ ((lfsr & 1u) ? 0u : 0xedb88320u);
            domains[domain][i] = (uint8_t)lfsr;
        }
    }
    memset(machine.smp.ram + 0xf4, 0, 4);
}

void snes_set_joypad(uint16_t buttons) { machine.joypad = buttons & 0xfff0u; }
void snes_set_joypad2(uint16_t buttons) {
    machine.joy2_present = 1;
    machine.joypad2 = buttons & 0xfff0u;
}
static void auto_joypad_step_new(unsigned old_polarity, unsigned vcounter) {
    if (machine.auto_joypad_counter > 0 && machine.auto_joypad_counter <= 34) {
        if (!machine.auto_joypad_latch) {
            if (machine.auto_joypad_counter == 1) machine.auto_joypad_active = 1;
            if (machine.auto_joypad_counter == 34) machine.auto_joypad_active = 0;
        } else {
            if (machine.auto_joypad_counter == 1) machine.auto_joypad_active = 1;
            if (machine.auto_joypad_counter == 34) machine.auto_joypad_active = 0;
        }
        machine.auto_joypad_counter++;
    }
    if (vcounter >= machine.vblank_line && machine.auto_joypad_counter == 0 && !old_polarity) {
        machine.auto_joypad_latch = machine.joy_auto_enable;
        machine.auto_joypad_counter = 1;
    }
}
void snes_auto_joypad_sync(uint64_t master, unsigned vcounter, int32_t hcounter) {
    if (!machine.alt_poll_timings) return;
    const unsigned clk = (unsigned)((master + machine.auto_joypad_offset) & 0xFFu);
    if (!machine.auto_joypad_init) {
        machine.auto_joypad_init = 1;
        machine.auto_joypad_last_clock = (uint8_t)clk;
        return;
    }
    unsigned pos = machine.auto_joypad_last_clock;
    unsigned remaining = (clk - pos) & 0xFFu;
    while (remaining) {
        const unsigned to_boundary = 128u - (pos & 0x7Fu);
        if (remaining < to_boundary) break;
        const unsigned old_pol = (pos >> 7) & 1u;
        pos = (pos + to_boundary) & 0xFFu;
        remaining -= to_boundary;
        auto_joypad_step_new(old_pol, vcounter);
    }
    machine.auto_joypad_last_clock = (uint8_t)clk;
}

void snes_reset(void) {
    snes_cpu_t *c = &machine.cpu;
    stop_hold = 0;
    machine.frames = 0;
    machine.frame_phase = 0;
    machine.video_flags = machine.video_fraction = 0;
    machine.virt_line_pending = 0;
    machine.frame_start = 0;
    machine.scanline = 0;
    __asm__ volatile("" : : "r"(&snes_input_probe));
    c->a = c->x = c->y = 0;
    c->s = 0x01FF;
    c->d = 0;
    c->k = 0;
    c->dbr = 0;
    c->p = SNES_P_I | SNES_P_M | SNES_P_X;
    c->e = 1;
    c->cycles = 0;
    c->s9x_op_pc = 0;
    c->mdr = 0;
    c->slow = 0;
    machine.memsel = 0;
    machine.wrio = 0xFF; /* the port's outputs are released at reset */
    memset(machine.dma, 0xFF, sizeof machine.dma); /* $43xx comes up all ones */
    machine.apu_at = c->cycles;
    machine.rtc_at = c->cycles;
    machine.dma_stolen = machine.dma_total = machine.dma_frac = 0;
    snes_slice_phys_limit = 0;
    snes_slice_done = 0;
    machine.irq_arm_master = 0;
    machine.nmi_arm_master = 0;
    machine.mdma_mask = machine.mdma_phase = 0;
    machine.mdma_left = 0;
    machine.mdma_clocks = 0;
    machine.mdma_sp = 6;
    machine.mdma_prefetch = machine.mdma_prefetched = machine.mdma_fetch_pending = 0;
    machine.hdma_pending = machine.hdma_mode = 0;
    machine.hdma_init_triggered = machine.hdma_triggered = 0;
    for (unsigned hi_ = 0; hi_ < 8; hi_++) {
        machine.hdma_completed[hi_] = machine.hdma_do_transfer[hi_] = 0;
        machine.hdma_addr[hi_] = 0xffff;
        machine.hdma_line_counter[hi_] = 0xff;
        machine.hdma_indirect_addr[hi_] = 0;
    }
    c->nmi_enable = 0;
    c->vblank_flag = 0;
    c->nmi_pending = 0;
    c->nmi_delay = 0;
    c->nmi_write_delay = 0;
    c->irq_line = 0;
    c->irq_pending = c->irq_count = 0;
    c->halted = 0;
    c->waiting = 0;
    c->wram_addr = 0;
    machine.ppu1_mdr = machine.ppu2_mdr = 0xFF;
    machine.htime = machine.vtime = 0x1FF;
    machine.mpy_a = machine.div_l = machine.div_h = 0xFF;
    machine.rd_div = machine.rd_mpy = 0;
    machine.alu_mode = 0;
    machine.joy_next = machine.joy2_next = 0;
    machine.joypad = machine.joy_auto = machine.joy_shift = 0;
    machine.joy_strobe = machine.joy_count = machine.joy_auto_enable = machine.joy_busy = 0;
    machine.joypad2 = machine.joy2_auto = machine.joy2_shift = 0;
    machine.joy2_count = 0;
    machine.auto_joypad_active = machine.auto_joypad_latch = machine.auto_joypad_init = 0;
    machine.auto_joypad_counter = 0;
    machine.auto_joypad_last_clock = 0;
    memset(&machine.smp, 0, sizeof machine.smp);
    machine.smp.control = 0x80; /* the IPL ROM is mapped out of reset */
    snes_smp_ipl_start();
    snes_dsp_reset();
    snes_fx_reset();
    snes_sa1_reset();
    snes_sdd1_reset();
    snes_spc7110_reset();
    snes_srtc_reset();
    snes_epsonrtc_reset();
    snes_obc1_reset();
    snes_upd_reset();
    snes_cx4_reset();
    /* the reset vector, always of bank $00 in emulation mode */
    c->pc = (uint16_t)(snes_bus_read(0x00FFFC) | snes_bus_read(0x00FFFD) << 8);
}

/* the interrupt sequence shared by the dispatcher and the interpreter:
 * the B bit on the stack is clear (BRK/COP/PHP push it set), D is
 * cleared, S stays in page $01 in the emulation mode */
void snes_take_interrupt(snes_cpu_t *c, uint16_t vector) {
    if (!c->e) {
        snes_bus_write(c->s, c->k);
        c->s--;
    }
    snes_bus_write(0x000000u | c->s, (uint8_t)(c->pc >> 8));
    c->s = c->e ? (uint16_t)(0x0100u | ((c->s - 1) & 0xFF)) : (uint16_t)(c->s - 1);
    snes_bus_write(0x000000u | c->s, (uint8_t)c->pc);
    c->s = c->e ? (uint16_t)(0x0100u | ((c->s - 1) & 0xFF)) : (uint16_t)(c->s - 1);
    snes_bus_write(0x000000u | c->s, (uint8_t)(c->e ? (c->p | 0x20) & ~SNES_P_X : c->p));
    c->s = c->e ? (uint16_t)(0x0100u | ((c->s - 1) & 0xFF)) : (uint16_t)(c->s - 1);
    c->p |= SNES_P_I;
    c->p &= (uint8_t)~SNES_P_D;
    c->k = 0;
    if (c->e) c->s = (uint16_t)(0x0100u | (c->s & 0xFF));
    c->pc = (uint16_t)(snes_bus_read(0x000000u | vector) |
                       snes_bus_read(0x000000u | (uint32_t)(vector + 1)) << 8);
    /* the pushes go to low WRAM and the vector comes from the ROM: the
     * same accesses the interpreter's entry is charged for */
    if (!c->vec_custom) {
        if (machine.s9x_idle_skip)
            /* snes9x's S9xOpcode_NMI/IRQ bills full SLOW_ONE_CYCLE (8) per
             * stack push and vector fetch, not just the extra over 6. */
            c->slow += (c->e ? 3u : 4u) * 8u + 2u * 8u;
        else
            c->slow += (c->e ? 3u : 4u) * snes_speed_extra(c->s) +
                       2u * snes_speed_extra(vector);
    }
}

/* the H/V timer's IRQ: TIMEUP rises at the match and stays until the
 * $4211 read; the level is what the CPU samples */
static uint32_t h_target(void);
static void irq_fire(void) {
    machine.timeup = 1;
    if (!machine.s9x_idle_skip) {
        if (machine.h_match) {
            const uint32_t target = h_target();
            const int64_t off = 6LL * ((int64_t)machine.cpu.cycles +
                                       (int64_t)machine.dma_stolen -
                                       (int64_t)machine.line_start) +
                                (int64_t)machine.cpu.slow +
                                (int64_t)machine.dma_frac -
                                (int64_t)(video_line_master(machine.scanline) % 6u);
            const uint64_t now = 6ULL * ((uint64_t)machine.cpu.cycles +
                                         (uint64_t)machine.dma_total) +
                                 (uint64_t)machine.cpu.slow + machine.dma_frac;
            machine.irq_arm_master = (uint64_t)((int64_t)now - off) + target + 14u;
        } else machine.irq_arm_master = 0;
    }
    if (machine.s9x_idle_skip) {
        /* Snes9x S9xSetIRQ latches IRQ_PENDING_FLAG and waits three
         * main-loop iterations (IRQCycleCount) before dispatching. */
        machine.cpu.irq_pending = 1;
        /* Snes9x's S9xSetIRQ sets IRQCycleCount = 3, decremented once per
         * MainAsmLoop iteration before each instruction.  At the frame wrap
         * (V_Counter == 0) one iteration passes through the SCAN_KEYS exit
         * without an instruction, consuming one count; elsewhere it is 3. */
        machine.cpu.irq_count = machine.cpu.waiting ? 0
            : (machine.scanline == 0 ? 2 : 3);
    }
    machine.cpu.irq_line = 1;
}

/* Line-level approximation: line v's pixels (screen row v-1) go out at its
 * start, with the registers as the previous lines' code and HDMA left them;
 * the CPU runs the visible part, the HBlank flag rises and the rest of the
 * line runs.  VBlank and the NMI enter at line 225, or 240 with overscan
 * ($2133 bit 2: the screen then shows lines 8-231); the auto-read latches
 * there and its time is approximated at three lines.  The V match without H
 * fires at the line's start; the H match below dot 256 cuts the visible part
 * at its own dot, above it stays on the boundary after the HDMA.  The HDMA
 * runs on the lines before VBlank. General DMA advances to each scheduler
 * boundary before the CPU can resume. The S-SMP and the S-DSP keep the
 * line's full time: they run in parallel on hardware. */
static void sync_apu_at_clock(uint32_t clock) {
    /* clock is in the frame_start+offset cycle coordinate; convert to the
     * APU's global master-clock timeline. */
    const uint32_t master = (uint32_t)(6ULL * ((uint64_t)clock +
        (uint64_t)machine.dma_total - (uint64_t)machine.dma_stolen));
    apu_sync_master_to(master);
}

static void sync_coprocessors(uint32_t clock) {
    if (machine.s9x_idle_skip) apu_sync_to(clock);
    if (machine.spc7110_rtc_attached | machine.srtc_attached) {
        const int32_t rtc_delta = (int32_t)(clock - machine.rtc_at);
        if (rtc_delta > 0) {
            snes_rtc_tick((uint32_t)rtc_delta * 6u);
            machine.rtc_at = clock;
        }
    }
    if (machine.cx4_attached) snes_cx4_run(coprocessor_clock());
    if (machine.upd_attached) snes_upd_run(coprocessor_clock());
    snes_fx_run(6ULL * ((uint64_t)machine.cpu.cycles + machine.dma_total));
    if (machine.sa1_attached) snes_sa1_run(machine.cpu.cycles + machine.dma_total);
}

/* Keep the 40-clock bus stall within the visible slice. The scheduler
 * still rounds the refresh position to a six-clock CPU slice boundary. */
static uint32_t dram_refresh_clock(uint32_t start) {
    if (machine.s9x_idle_skip) return start + 536u / 6u;
    /* bsnes: position 530 + 8 - dma_counter() at the line start, in master clocks. */
    const unsigned phase = video_line_master(machine.scanline) % 6u;
    return start + (phase + 538u - machine.dma_d) / 6u;
}

/* the H position compared, in master clocks: (HTIME+1)*4, or 0 for V-only */
static uint32_t h_target(void) {
    return machine.h_irq_en ? ((uint32_t)machine.htime + 1u) * 4u : 0u;
}

static uint32_t h_compare_clock(uint32_t start, uint32_t end) {
    if (!machine.s9x_idle_skip) {
        /* bsnes matches hcounter(10) == (hirq_pos + 1) * 4; the interrupt
         * line latches on the 4-clock poll at hcounter = target + 10. */
        const uint32_t target = h_target();
        const uint32_t line_master = video_line_master(machine.scanline + 1u) -
                                     video_line_master(machine.scanline);
        if (target + 16u > line_master) return end + 1u;
        const int64_t need = (int64_t)target + 14 +
            (int64_t)(video_line_master(machine.scanline) % 6u) -
            (int64_t)machine.cpu.slow - (int64_t)machine.dma_frac;
        if (need <= 0) return start;
        return start + (uint32_t)((need + 5) / 6);
    }
    return start + (uint32_t)((uint64_t)machine.htime * (end - start) / 1368u);
}

/* Each phase is part of the snapshot so exploration can stop between CPU instructions. */
static void run_frame_impl(int single_step, unsigned stop_scanline, int draw) {
    int ran = 0;
    if (machine.wip_pending) {
        const uint32_t master_clocks = machine.wip_pending;
        const unsigned vc = machine.wip_pending_vc;
        machine.wip_pending = 0;
        snes_smp_wip_line(master_clocks, vc);
    }
    for (;;) {
        unsigned line = machine.scanline;
        uint32_t start = line_clock(line);
        uint32_t end = line_clock(line + 1);
        int v_match = line == machine.vtime;
        switch (machine.frame_phase) {
        case FRAME_START: {
            /* A large transfer can still occupy the bus in the next frame. */
            const unsigned lines = video_lines();
            const uint32_t prev_end = line_clock(lines);
            const uint32_t prior_stolen = machine.dma_stolen;
            const int32_t overrun = (int32_t)(machine.cpu.cycles + machine.dma_stolen -
                                              prev_end);
            if (overrun <= 0) machine.dma_stolen = 0;
            else if ((uint32_t)overrun < machine.dma_stolen) machine.dma_stolen = (uint32_t)overrun;
            /* In mdma_bulk mode, multi-frame DMAs advance cpu.cycles past
             * prev_end directly (like snes9x's CPU.Cycles += 8*(count+1));
             * keep prev_end as the next frame origin so the remaining DMA
             * scanlines carry into the next frame instead of being wiped. */
            if (!machine.s9x_idle_skip) {
                if (machine.video_flags & SNES_VIDEO_STARTED) {
                    machine.video_fraction = (uint8_t)(video_line_master(lines) % 6u);
                    machine.video_flags ^= SNES_VIDEO_ODD;
                    /* Keep the exact video frame origin in CPU cycles: do
                     * not snap it to the instruction that crossed the edge.
                     * CPU overshoot belongs to line 0 of the new frame. */
                    machine.frame_start = prev_end - prior_stolen;
                } else {
                    machine.video_flags = SNES_VIDEO_STARTED;
                    machine.frame_start = machine.cpu.cycles;
                }
                machine.dma_stolen = 0;
            } else if (machine.mdma_bulk && machine.frames > 0 &&
                (int32_t)(machine.cpu.cycles - prev_end) > 0)
                machine.frame_start = prev_end;
            else
                machine.frame_start = machine.cpu.cycles;
            snes_smp_frame_stats(machine.frames);
            /* Rebase from the previous frame's video clock to the CPU origin. */
            if (machine.s9x_idle_skip) machine.apu_at = machine.frame_start;
            machine.rtc_at = machine.frame_start;
            ++machine.frames;
            SNES_FRAME_FLIP();
            machine.scanline = 0;
            machine.vblank_line = 225;
            machine.vblank = machine.hblank = machine.cpu.vblank_flag = 0;
            memset(machine.hdma_run, 0, sizeof machine.hdma_run);
            memset(machine.hdma_done, 0, sizeof machine.hdma_done);
            if (machine.s9x_idle_skip && machine.hdma_enable) {
                /* S9xStartHDMA charges the setup at V_Counter wrap,
                 * before the first instruction of the new frame. */
                machine.cpu.slow += 18;
                for (unsigned ch = 0; ch < 8; ch++) {
                    if (machine.hdma_enable & (1u << ch))
                        machine.cpu.slow += (machine.dma[ch][0] & 0x40) ? 40 : 8;
                }
                machine.cpu.cycles += (uint32_t)snes_settle(&machine.cpu);
            }
            snes_ppu_frame_start();
            machine.frame_phase = LINE_START;
            break;
        }
        case LINE_START:
            /* S9xDoHBlankProcessing clears NMI_FLAG at V_Counter ==
             * FIRST_VISIBLE_LINE (1) every frame: a pending NMI that the
             * CPU did not take before the next visible frame (for example
             * while sleeping/WAI waiting for an IRQ) is dropped rather
             * than firing later in the visible frame. */
            if (machine.s9x_idle_skip && line == 1 && machine.cpu.nmi_pending) {
                machine.cpu.nmi_pending = 0;
                machine.cpu.nmi_delay = 0;
            }
            if (machine.virt_line_pending) {
                /* an instruction crossed the line boundary and already
                 * applied the new line's dma counter / HDMA state */
                machine.virt_line_pending = 0;
            } else {
                const int prev_short = !machine.pal && line == 241 &&
                    (machine.video_flags & (SNES_VIDEO_ODD | SNES_VIDEO_INTERLACE)) == SNES_VIDEO_ODD;
                /* bsnes scanline() does not run at the reset's initial
                 * line 0; only after a line wrap. */
                if (!(machine.frames == 1 && line == 0))
                    machine.dma_d = (uint8_t)((machine.dma_d + (prev_short ? 1360u : 1364u)) & 7u);
                snes_hdma_line_start(line);
            }
            machine.vline = (uint16_t)line;
            if (line == 0) machine.auto_joypad_counter = 0;
            if (!machine.s9x_idle_skip && line == 128) {
                machine.video_flags &= (uint8_t)~SNES_VIDEO_INTERLACE;
                if (machine.ppu_regs[0x33] & 1) machine.video_flags |= SNES_VIDEO_INTERLACE;
            }
            machine.line_start = start;
            machine.dram_done = 0;
            if (!machine.vblank) machine.vblank_line = (machine.ppu_regs[0x33] & 4) ? 240 : 225;
            machine.frame_phase = VISIBLE_START;
            if (line == machine.vblank_line) {
                snes_ppu_vblank();
                machine.vblank = 1;
                machine.cpu.vblank_flag = !(machine.video_flags & SNES_VIDEO_RDNMI_ACK);
                machine.video_flags &= (uint8_t)~SNES_VIDEO_RDNMI_ACK;
                if (machine.joy_auto_enable && !machine.joy_strobe) {
                    /* snes9x publishes at once; the hardware shifts the
                     * bits in until the busy flag falls */
                    const int shifting = SNES_TIMED && !machine.alt_poll_timings;
                    machine.joy_next = machine.joypad;
                    if (!shifting) machine.joy_auto = machine.joypad;
                    machine.joy_shift = 0;
                    machine.joy_count = 16;
                    if (!machine.alt_poll_timings) machine.joy_busy = 1;
                    if (machine.joy2_present) {
                        machine.joy2_next = machine.joypad2;
                        if (!shifting) machine.joy2_auto = machine.joypad2;
                        machine.joy2_shift = 0;
                        machine.joy2_count = 16;
                    }
                }
                if (machine.cpu.nmi_enable &&
                    (int32_t)(machine.cpu.cycles + machine.dma_stolen -
                              hblank_clock(start, end)) <= 0) {
                    const uint32_t cpu_start = machine.mdma_mask ? start - machine.dma_stolen
                                                                 : machine.cpu.cycles;
                    /* Snes9x keeps its historical phase; bsnes latches the NMI one
                     * poll after the edge whatever the frame number.  If a
                     * multi-line DMA has advanced CPU.Cycles past this line's
                     * HBlankStart, Snes9x first drains the overdue HBlanks
                     * (including their WIP timer ticks) inside S9xDoDMA
                     * before returning to MainAsmLoop to dispatch the NMI. */
                    machine.slice_end = cpu_start +
                        (machine.s9x_idle_skip ? 1u + (machine.frames & 7u) : 0u);
                    machine.frame_phase = NMI_DELAY;
                }
                break;
            }
            break;
        case VISIBLE_START: {
            if (line == (unsigned)machine.vblank_line + 3 && !machine.alt_poll_timings) {
                if (machine.joy_busy && !machine.s9x_idle_skip) {
                    machine.joy_auto = machine.joy_next;
                    if (machine.joy2_present) machine.joy2_auto = machine.joy2_next;
                }
                machine.joy_busy = 0;
            }
            machine.hblank = 0;
            machine.cpu.irq_line = machine.timeup || machine.fx_irq || machine.sa1_cpu_irq;
            if (machine.v_irq_en && v_match && !machine.h_irq_en && machine.s9x_idle_skip) irq_fire();
            unsigned top = machine.vblank_line == 240 ? 8 : 1;
            if (line < machine.vblank_line && line >= top && line < top + 224) {
#ifdef SNES_VIDEO_CAPTURE
                if (snes_video_capture_hook) {
                    /* sprite range/time flags stay on the CPU */
                    snes_render_line(line - 1, NULL);
                    snes_video_capture_hook(&machine, line - 1);
                } else
#endif
                snes_render_line(line - 1, draw ? machine.screen + (line - top) * 256u * 3u : NULL);
            }
            /* the hardware raises a V-only IRQ 10 clocks into the line
             * (fullsnes: H=2.5), through the H compare */
            machine.h_match = machine.h_irq_en ? !machine.v_irq_en || v_match
                : !machine.s9x_idle_skip && machine.v_irq_en && v_match;
            uint32_t compare = h_compare_clock(start, end);
            if (machine.h_match && compare > end) machine.h_match = 0;
            const int visible_compare = machine.h_match &&
                (int32_t)(compare - hblank_clock(start, end)) < 0;
            const uint32_t refresh = dram_refresh_clock(start);
            /* Snes9x 1.43 does not charge DRAM refresh. */
            if (!machine.s9x_idle_skip &&
                (!visible_compare || (int32_t)(compare - refresh) >= 0)) {
                machine.slice_end = refresh - machine.dma_stolen;
                machine.frame_phase = DRAM_REFRESH;
            } else if (visible_compare) {
                machine.slice_end = compare - machine.dma_stolen;
                machine.frame_phase = machine.s9x_idle_skip ? H_COMPARE : H_COMPARE_BEFORE_REFRESH;
            } else {
                machine.slice_end = hblank_clock(start, end) - machine.dma_stolen;
                machine.frame_phase = VISIBLE;
            }
            break;
        }
        default:
            if (machine.mdma_mask) {
                const uint32_t deadline = machine.slice_end + machine.dma_stolen;
                if (machine.mdma_bulk) {
                    /* snes9x transfers the whole channel at the $420B write
                     * with no hardware prefetch cycle or 18-cycle overhead;
                     * the charged time goes straight onto CPU.Cycles. */
                    machine.mdma_fetch_pending = 0;
                    snes_dma_run(0, 1);
                    /* S9xDoDMA processes its overdue HBlank events (advancing
                     * the scanline/frame and ticking the WIP timers) before
                     * returning to MainAsmLoop, where the SPC700 catches up
                     * at the next CPU instruction boundary.  Do not run the
                     * APU catch-up here: Star Ocean's big VRAM DMA spans
                     * ~192 lines and the SPC program reads timers meanwhile. */
                } else {
                    if (machine.mdma_fetch_pending && (int32_t)(machine.slice_end - machine.cpu.cycles) > 0)
                        snes_dma_prefetch();
                    if (!machine.mdma_fetch_pending) snes_dma_run(deadline, 0);
                }
                machine.slice_end = deadline - machine.dma_stolen;
            }
            const int32_t ticks_left = (int32_t)(machine.slice_end - machine.cpu.cycles);
            const unsigned fraction = snes_s9x_slice_fraction();
            if (!machine.mdma_mask && !stop_hold && (ticks_left > 0 ||
                    (ticks_left == 0 && machine.cpu.slow < fraction))) {
                if (single_step && ran) return;
                const int exact_stop = !single_step && stop_scanline &&
                    machine.scanline + 1u == stop_scanline &&
                    machine.frame_phase == HBLANK;
                int idle = machine.cpu.halted ||
                    (machine.cpu.waiting && !machine.cpu.nmi_pending && !machine.cpu.irq_line);
                const uint32_t until = single_step && !idle ? machine.cpu.cycles + 1 : machine.slice_end;
                if (exact_stop) {
                    stop_backup = machine;
                    const int quiet0 = snes_quiet;
                    snes_quiet = 1;
                    snes_slice_phys_limit = until + machine.dma_stolen;
                    snes_slice_done = 0;
                    const int n = snes_run_counted(&machine.cpu, until, -1);
                    snes_quiet = quiet0;
                    const int overshot = machine.cpu.cycles >= machine.slice_end;
                    machine = stop_backup;
                    snes_slice_phys_limit = until + machine.dma_stolen;
                    snes_slice_done = 0;
                    snes_run_counted(&machine.cpu, until, overshot ? n - 1 : -1);
                    if (overshot) stop_hold = 1;
                    ran = 1;
                    break;
                }
                snes_slice_phys_limit = until + machine.dma_stolen;
                snes_slice_done = 0;
                snes_run(&machine.cpu, until);
                if (machine.virt_line_pending && machine.cpu.cycles < machine.slice_end) {
                    const uint32_t dcyc = machine.slice_end - machine.cpu.cycles;
                    machine.cpu.cycles = machine.slice_end;
                    if (machine.cpu.slow >= 6u * dcyc) machine.cpu.slow -= 6u * dcyc;
                    else machine.cpu.slow = 0;
                }
                if (snes_slice_done) machine.slice_end = machine.cpu.cycles;
                /* snes9x's CPUShutdown jumps CPU.Cycles straight to NextEvent
                 * (slice_end); in single-step mode snes_run's `until` was only
                 * cycles + 1, so complete the jump here. */
                if (machine.s9x_idle_skip && (machine.smp_idle || machine.cpu.waiting || machine.cpu.halted)) {
                    machine.smp_idle = 0;
                    machine.cpu.cycles = machine.slice_end;
                    machine.cpu.slow = fraction;
                    snes_apu_compat_run(apu_compat_cpu_clock(), !machine.cpu.halted);
                }
                ran = 1;
                break;
            }
            switch (machine.frame_phase) {
            case NMI_DELAY:
                /* Native VBlank raises NMI here. Snes9x compatibility
                 * arms its delayed dispatch at the preceding HBlank end. */
                if (!machine.s9x_idle_skip && machine.cpu.nmi_enable) {
                    const int64_t off = 6LL * ((int64_t)machine.cpu.cycles +
                                               (int64_t)machine.dma_stolen -
                                               (int64_t)machine.line_start) +
                                        (int64_t)machine.cpu.slow +
                                        (int64_t)machine.dma_frac -
                                        (int64_t)(video_line_master(machine.scanline) % 6u);
                    const uint64_t now = 6ULL * ((uint64_t)machine.cpu.cycles +
                                                 (uint64_t)machine.dma_total) +
                                         (uint64_t)machine.cpu.slow + machine.dma_frac;
                    machine.nmi_arm_master = (uint64_t)((int64_t)now - off) + 6u;
                    machine.cpu.nmi_pending = 1;
                }
                machine.frame_phase = VISIBLE_START;
                break;
            case H_COMPARE:
            case H_COMPARE_BEFORE_REFRESH: {
                const uint32_t compare = h_compare_clock(start, end);
                const uint32_t refresh = dram_refresh_clock(start);
                sync_coprocessors(compare);
                irq_fire();
                if (machine.frame_phase == H_COMPARE_BEFORE_REFRESH) {
                    machine.slice_end = refresh - machine.dma_stolen;
                    machine.frame_phase = DRAM_REFRESH;
                } else {
                    machine.slice_end = hblank_clock(start, end) - machine.dma_stolen;
                    machine.frame_phase = VISIBLE;
                }
                break;
            }
            case DRAM_REFRESH: {
                /* the interpreter may already have charged the refresh at
                 * the exact bus chunk that crossed the position */
                if (!machine.dram_done) {
                    if (machine.mdma_mask) { machine.dram_done = 1; snes_dma_charge(40); }
                    else if (machine.cpu.halted || machine.cpu.waiting) { machine.dram_done = 1; machine.cpu.slow += 40u; }
                    /* otherwise a running instruction owns the exact bus
                     * chunk that crosses the refresh position */
                }
                const uint32_t compare = h_compare_clock(start, end);
                if (machine.h_match &&
                    (int32_t)(compare - hblank_clock(start, end)) < 0 &&
                    (int32_t)(compare - dram_refresh_clock(start)) >= 0) {
                    machine.slice_end = compare - machine.dma_stolen;
                    machine.frame_phase = H_COMPARE;
                } else {
                    machine.slice_end = hblank_clock(start, end) - machine.dma_stolen;
                    machine.frame_phase = VISIBLE;
                }
                break;
            }
            case VISIBLE:
                /* snes9x's S9xDoHBlankProcessing feeds the idle spin counter
                 * at each of the line's two event boundaries */
                if (machine.s9x_idle_skip) machine.cpu_wait_counter++;
                sync_coprocessors(hblank_clock(start, end));
                machine.hblank = 1;
                if (line < machine.vblank_line && machine.s9x_idle_skip) snes_hdma_line();
                if (machine.h_match &&
                    (int32_t)(h_compare_clock(start, end) - hblank_clock(start, end)) >= 0)
                    irq_fire();
                machine.slice_end = end - machine.dma_stolen;
                machine.frame_phase = HBLANK;
                break;
            case HBLANK:
                stop_hold = 0;
                if (machine.s9x_idle_skip) machine.cpu_wait_counter++;
                {   /* the per-scanline differential trace (diagnosis only) */
                    static FILE *tracef;
                    static int trace_tried;
                    if (!trace_tried) {
                        trace_tried = 1;
                        const char *path = getenv("DEEPEEL_SNES_LINE_TRACE");
                        if (path) tracef = fopen(path, "wb");
                    }
                    if (tracef) {
                        /* 5th word: the watched WRAM byte, sampled at the
                         * same instant, for write dating */
                        const uint32_t rec[6] = { machine.scanline,
                            (uint32_t)snes_billed_total, machine.cpu.pc,
                            machine.cpu.k,
                            snes_watch_addr < sizeof machine.wram ? machine.wram[snes_watch_addr] : 0,
                            machine.smp.pc };
                        fwrite(rec, 4, 6, tracef);
                    }
                }
                /* Finish the scanline's coprocessor slice before .hblank_end
                 * resets frozen APU.Cycles = 0 and ticks the WIP timers.
                 * MainAsmLoop's APU loop also catches the SPC700 up to the
                 * CPU's overshot clock before the hblank_end/movie hook. */
                sync_coprocessors(end);
                /* snes9x's .hblank_end runs the WIP timers after the
                 * V_Counter increment, so the block sees line + 1.  A movie
                 * boundary capture happens at V_Counter == 224 before that
                 * block (S9xUpdateJoypadButtons -> S9xMovieUpdate): defer the
                 * tick to the next call so the snapshot matches, still before
                 * the CPU resumes on line 224. */
                if (stop_scanline && machine.scanline + 1u == stop_scanline) {
                    machine.wip_pending = 6u * (end - start);
                    machine.wip_pending_vc = (uint16_t)(machine.scanline + 1u);
                } else {
                    snes_smp_wip_line(6u * (end - start), machine.scanline + 1u);
                }
                if (machine.scanline == machine.vblank_line - 1u) {
                    /* snes9x arms the NMI in S9xUpdateJoypads at
                     * V_Counter == ScreenHeight, i.e. this line's hblank,
                     * with NMICycleCount = NMITriggerPoint (cpuexec.cpp:351) */
                    if (machine.s9x_idle_skip) {
                        machine.cpu.nmi_pending = machine.cpu.nmi_enable;
                        machine.cpu.nmi_delay = 3;
                    }
                }
                if (++machine.scanline == video_lines()) {
                    if (!machine.s9x_idle_skip) sync_apu_at_clock(end);
                    machine.hblank = 0;
                    machine.frame_phase = FRAME_START;
                    return;
                }
                machine.frame_phase = LINE_START;
                if (machine.scanline == stop_scanline) {
                    if (!machine.s9x_idle_skip) sync_apu_at_clock(end);
                    return;
                }
                break;
            }
            break;
        }
    }
}

static void run_frame(int single_step, unsigned stop_scanline, int draw) {
    run_frame_impl(single_step, stop_scanline, draw);
    snes_dsp_flush_idle();
}

void snes_frame(void) { run_frame(0, 0, 1); }
void snes_step(void) { run_frame(1, 0, 1); }

void snes_step_to_scanline(unsigned line) { snes_step_to_scanline_render(line, 1); }
void snes_step_to_scanline_render(unsigned line, int draw) { run_frame(1, line, draw); }
void snes_run_to_scanline(unsigned line, int draw) { run_frame(0, line, draw); }

#include "m0_state_io.h"

void snes_state_io(M0StateIo io, void *ctx, int load) {
    static const M0HostField host[] = {
        M0_HOST(snes_t, cpu.rom), M0_HOST(snes_t, cpu.wram),
        M0_HOST(snes_t, sa1.cpu.rom), M0_HOST(snes_t, sa1.cpu.wram),
    };
    m0_state_struct(&machine, sizeof machine, host, sizeof host / sizeof *host, io, ctx);
#ifdef SNES_VIDEO_CAPTURE
    if (load) {
        memset(snes_vram_dirty, 1, sizeof snes_vram_dirty);
        memset(snes_cgram_dirty, 1, sizeof snes_cgram_dirty);
        memset(snes_oam_dirty, 1, sizeof snes_oam_dirty);
    }
#endif
    (void)load;
}
