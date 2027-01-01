/* 5A22 (65C816) interpreter, after the HuC6280 core's model: one loop, one
 * instruction per turn, the budget signed so an instruction may run past
 * `until`.  The opcode set is the WDC manual's — every byte decodes, $42
 * WDM is a two-byte NOP.  The flags live in p_ as N V M X D I Z C; the B
 * bit exists only on the stack (PHP/BRK/COP push it set, interrupts clear,
 * PLP and RTI read it back as the X flag).  The E flag is a separate local:
 * XCE moves it, RTI keeps it (the emulation mode's RTI pulls bit 5 of P,
 * which is always set), everything else preserves it; the emulation mode
 * forces M and X, clamps S into page $01 and zeroes the index registers'
 * high bytes.  The cycle counts carry the WDC matrix's penalties: the
 * direct page's low byte, the 16-bit widths, and the page crossings of the
 * indexed reads (the 16-bit index takes one cycle instead).  The
 * recompiled code (snes_gen.c) computes the same penalties as constants
 * from its context — the two must stay word for word the same. */
#if __has_include("snes_config.h") /* a generated project's: SNES_NATIVE */
#include "snes_config.h"
#endif
#include "snes.h"
/* the debug tracer's per-instruction hook (the harness builds with
 * -DSNES_TRACE and provides snes_trace_step); the dyn hook marks the
 * addresses a dynamic transfer (RTS, RTL, RTI, a jump through a pointer,
 * an interrupt) landed on.  Both name the processor (the SA-1 runs the same
 * interpreter), and the step hook gets the context from the live registers:
 * `cpu` holds them only between two runs. */
#if defined(SNES_NATIVE) || defined(SNES_TRACE)
#include "m0_partial_cov.h"
#endif
#ifdef M0_COV_AVAILABLE
#include "snes_gen.h" /* snes_gen_covers */
#define SNES_COV_HEADER "# deepeel snes coverage v1: bank offset flags hits @address ~context\n"
/* the instruction about to be interpreted, in snes_host's --coverage format;
 * `d`: not reached by falling from the previous one, so it needs an entry */
static void snes_cov_report(uint32_t at, uint64_t ctx, int entry) {
    const int32_t rom = snes_rom_index(at);
    if (rom < 0) return;
#ifdef SNES_NATIVE
    /* translated: interpreted only around a bus event */
    if (snes_gen_covers(at, ctx)) return;
#endif
    if (!m0_cov_fresh(((ctx * 0x9E3779B97F4A7C15ull) ^ (uint64_t)at << 1 ^ (unsigned)entry) >> 2)) return;
    m0_cov_add_v1((unsigned long)rom, 1u | 32u | (entry ? 2u : 0u), 1, at, 6, ctx, 10);
}
#ifdef SNES_TRACE
#ifdef SNES_NATIVE
int snes_gen_covers(uint32_t pc24, uint64_t ctx);
#endif
static void snes_cov_trace(uint32_t at, uint64_t ctx) {
    static __thread uint32_t last;
    if (!m0_cov_on(SNES_COV_HEADER)) return;
#ifdef SNES_NATIVE
    /* the interpreter also takes timing-edge steps of translated code:
     * a covered instruction is not a miss */
    if (snes_gen_covers(at, ctx)) { last = at; return; }
#endif
    snes_cov_report(at, ctx, at - last - 1u > 3u);
    last = at;
}
#endif
#endif
#ifdef SNES_TRACE
#define SNES_TRACE_HOOK(pc24) snes_trace_step(cpu, pc24, snes_ctx_pack(k_, dbr_, d_, p_, e_))
#define SNES_DYN_HOOK(pc24) snes_trace_dyn(cpu, pc24)
#else
#define SNES_TRACE_HOOK(pc24) ((void)0)
#define SNES_DYN_HOOK(pc24) ((void)0)
#endif

/* the hot state — K, PC, the stack pointer, the registers, the banks —
 * lives in snes_interp's locals.  The macros' locals carry prefixes so an
 * argument never shadows them. */
/* the data accesses, charged their memory's speed; the fetches are
 * charged once an instruction (CHARGE_FETCH), the operand macros may read a
 * byte twice */
/* snes9x marks BlockIsRAM reads and the two status reads in S9xGetCPU. */
static int s9x_wait_read(uint32_t at) {
    const unsigned bank = at >> 16, off = at & 0xFFFF;
    if (bank == 0x7E || bank == 0x7F) return 1;
    if (!(bank & 0x40) && (off == 0x4210 || off == 0x4212)) return 1;
    if (off < 0x2000 && (bank <= 0x3F || (bank >= 0x80 && bank <= 0xBF))) return 1;
    if (machine.sram_bytes && off >= 0x6000 && off < 0x8000 &&
        (bank <= 0x3F || (bank >= 0x80 && bank <= 0xBF))) return 1;
    return 0;
}

void snes_s9x_mark_data_read(uint32_t address) {
    if (s9x_wait_read(address)) machine.cpu_wait_addr = machine.cpu.s9x_op_pc;
}
/* the snes9x 1.43 addressing charge per opcode (the fork's i386 ASM core:
 * cpuops.S + asmaddr.h + asmops.h), regenerated mechanically — the
 * addressing macro's MemSpeed units plus every handler- and
 * macro-embedded `addl $6/$12, CYCLES` (the first port had missed the
 * macro-embedded ONE_CYCLEs of the shift, increment, transfer and
 * pull/push handlers, and a handful of immediate entries).  The opcode
 * fetch adds one more MemSpeed unit at run time, and the immediate A/X
 * forms one unit more when the flag says two bytes.  WAI/STP charge the
 * fetch only: snes9x's Shutdown path jumps the clock instead.  The
 * hardware matrix stays the WDC one: only this compatibility mirror
 * tracks snes9x's charges. */
static const uint8_t s9x_ms[256] = {
 0,  1,  0,  1,  1,  1,  1,  1,  0,  1,  0,  0,  2,  2,  2,  3,
 1,  1,  1,  1,  1,  1,  1,  1,  0,  2,  0,  0,  2,  2,  2,  3,
 2,  1,  3,  1,  1,  1,  1,  1,  0,  1,  0,  0,  2,  2,  2,  3,
 1,  1,  1,  1,  1,  1,  1,  1,  0,  2,  0,  0,  2,  2,  2,  3,
 0,  1,  0,  1,  2,  1,  1,  1,  0,  1,  0,  0,  2,  2,  2,  3,
 1,  1,  1,  1,  2,  1,  1,  1,  0,  2,  0,  0,  3,  2,  2,  3,
 0,  1,  2,  1,  1,  1,  1,  1,  0,  1,  0,  0,  2,  2,  2,  3,
 1,  1,  1,  1,  1,  1,  1,  1,  0,  2,  0,  0,  2,  2,  2,  3,
 1,  1,  2,  1,  1,  1,  1,  1,  0,  1,  0,  0,  2,  2,  2,  3,
 1,  1,  1,  1,  1,  1,  1,  1,  0,  2,  0,  0,  2,  2,  2,  3,
 1,  1,  1,  1,  1,  1,  1,  1,  0,  1,  0,  0,  2,  2,  2,  3,
 1,  1,  1,  1,  1,  1,  1,  1,  0,  2,  0,  0,  2,  2,  2,  3,
 1,  1,  1,  1,  1,  1,  1,  1,  0,  1,  0,  0,  2,  2,  2,  3,
 1,  1,  1,  1,  1,  1,  1,  1,  0,  2,  0,  0,  2,  2,  2,  3,
 1,  1,  1,  1,  1,  1,  1,  1,  0,  1,  0,  0,  2,  2,  2,  3,
 1,  1,  1,  1,  2,  1,  1,  1,  0,  2,  0,  0,  2,  2,  2,  3,
 };

static const uint8_t s9x_c6[256] = {
 2,  1,  2,  1,  1,  0,  1,  0,  1,  0,  1,  1,  1,  0,  1,  0,
 1,  0,  0,  2,  1,  1,  2,  0,  1,  0,  1,  1,  1,  0,  1,  0,
 1,  1,  0,  1,  0,  0,  1,  0,  2,  0,  1,  2,  0,  0,  1,  0,
 1,  0,  0,  2,  1,  1,  2,  0,  1,  0,  1,  1,  0,  0,  1,  0,
 2,  1,  3,  1,  2,  0,  1,  0,  1,  0,  1,  1,  0,  0,  1,  0,
 1,  0,  0,  2,  2,  1,  2,  0,  1,  0,  1,  1,  0,  0,  1,  0,
 3,  1,  1,  1,  0,  0,  1,  0,  2,  0,  1,  2,  0,  0,  1,  0,
 1,  0,  0,  2,  1,  1,  2,  0,  1,  0,  2,  1,  1,  0,  1,  0,
 1,  1,  1,  1,  0,  0,  0,  0,  1,  0,  1,  1,  0,  0,  0,  0,
 1,  0,  0,  2,  1,  1,  1,  0,  1,  0,  1,  1,  0,  0,  0,  0,
 0,  1,  0,  1,  0,  0,  0,  0,  1,  0,  1,  2,  0,  0,  0,  0,
 1,  0,  0,  2,  1,  1,  1,  0,  1,  0,  1,  1,  0,  0,  0,  0,
 0,  1,  1,  1,  0,  0,  1,  0,  1,  0,  1,  4,  0,  0,  1,  0,
 1,  0,  0,  2,  0,  1,  2,  0,  1,  0,  1,  0,  2,  0,  1,  0,
 0,  1,  1,  1,  0,  0,  1,  0,  1,  0,  1,  2,  0,  0,  1,  0,
 1,  0,  0,  2,  0,  1,  2,  0,  1,  0,  2,  1,  1,  0,  1,  0,
 };
unsigned snes_s9x_c6_cycles(uint8_t op) { return (unsigned)s9x_c6[op] * 6u; }


/* snes9x 1.43's MemorySpeed (memmap.cpp ResetSpeedMap/FixROMSpeed): the
 * master-clock cost of one byte in the four-kilobyte blocks of the map.
 * The fixed regions ($2000-$7FFF of banks $00-$3F and $80-$BF) take one
 * cycle, the ROM of banks $80-$FF and the whole of $C0-$FF take the
 * fast-ROM speed ($420D.0), everything else (WRAM, its mirrors, the slow
 * ROM) two.  The getset layer charges it per data byte and S9xSetPCBase
 * copies it into CPU.MemSpeed, the operand-fetch unit below. */
static uint32_t s9x_memory_speed(uint32_t at) {
    const unsigned bank = at >> 16, n = (at >> 12) & 0xF;
    const uint32_t fast = machine.memsel ? 6u : 8u;
    if (n >= 8) return bank >= 0x80 ? fast : 8u;
    if (n >= 2 && n <= 5 && (bank <= 0x3F || (bank >= 0x80 && bank <= 0xBF))) return 6u;
    return bank >= 0xC0 ? fast : 8u;
}
/* snes9x's CPUShutdown (cpuops.cpp, asmops.h CPUShutdown): a taken branch
 * onto the last RAM reader spends the spin counter, and at zero — no
 * interrupt pending — the CPU's clock jumps to the slice's end (until),
 * where the frame loop's boundary sync runs the S-SMP.  Returns 1 when the
 * slice ends here: the branch's own cost then completes the budget. */
static int snes_cpu_shutdown(uint32_t target, int32_t *budget) {
    if (!machine.s9x_idle_skip || machine.cpu_wait_addr != target) return 0;
    if (machine.cpu_wait_counter == 0 && !machine.cpu.nmi_pending &&
        !machine.cpu.irq_line) {
        machine.cpu_wait_addr = 0;
        machine.smp_idle = 1; /* the S-SMP catches up at the boundary sync */
        *budget = 0;
        return 1;
    }
    if (machine.cpu_wait_counter >= 2) {
        /* snes9x i386/asmops.h:893 historical typo: `jp .NoCPUShutdown` tests
         * even parity of the low byte of (WaitCounter - 2) instead of `jmp`,
         * so odd parity falls through to `decl WaitCounter` (setting it to 0). */
        const uint8_t diff = (uint8_t)(machine.cpu_wait_counter - 2u);
        machine.cpu_wait_counter = __builtin_parity(diff) ? 0u : 1u;
    } else
        machine.cpu_wait_counter--;
    return 0;
}
static uint32_t snes_cur_fetch_master;
static uint32_t snes_cur_bus_master;
static uint32_t snes_cur_last_op_master;
static int32_t snes_virt_hc;
static int32_t snes_virt_line_cur;
static int snes_virt_active;
static int snes_virt_ops;
static uint64_t snes_virt_master;
static int snes_refresh_in_insn;
/* The interpreter keeps the bus position of the previous instruction of its slice, and an interrupt entry charges
 * the DRAM refresh against it.  Set by the recompiled loop when that previous instruction ran before this call. */
static int snes_virt_carry;
static int32_t snes_wrap_len;
static int mdma_prefetch_interrupt;
uint32_t snes_slice_phys_limit;
int snes_slice_done;
int32_t snes_cpu_virt_hc(void) { return snes_virt_active ? (snes_virt_hc - (machine.virt_line_pending ? snes_wrap_len : 0)) : -0x7fffffff; }
int32_t snes_cpu_virt_line(void) { return snes_virt_active ? (machine.virt_line_pending ? 0 : snes_virt_line_cur) : (int32_t)machine.scanline; }
uint64_t snes_cpu_virt_master(void) { return snes_virt_active ? snes_virt_master : 0; }
static inline int32_t snes_virt_eff_hc(void) { return snes_virt_hc - (machine.virt_line_pending ? snes_wrap_len : 0); }
static inline unsigned snes_virt_line_len(unsigned line) {
    if (__builtin_expect(!machine.pal && line != 240u, 1)) return 1364u;
    return snes_scanline_length(line);
}
static inline void snes_virt_joypad(void) {
    if (__builtin_expect(machine.alt_poll_timings, 0))
        snes_auto_joypad_sync(snes_virt_master, (unsigned)snes_cpu_virt_line(), snes_virt_eff_hc());
}
/* snes_hdma_bus_op without the call when both trigger points of this line
 * are already past and no HDMA transfer is pending. */
static inline void snes_virt_hdma(int32_t hc, unsigned clk) {
    if (!machine.s9x_idle_skip && !machine.hdma_pending) {
        const int32_t vline = snes_virt_active
            ? (machine.virt_line_pending ? 0 : (int32_t)snes_virt_line_cur)
            : (int32_t)machine.scanline;
        const int init_done = machine.hdma_init_triggered || vline != 0 ||
                              hc < 12 + (int32_t)machine.dma_d;
        const int trig_done = machine.hdma_triggered ||
                              vline >= (int32_t)machine.vblank_line || hc < 1104;
        if (init_done && trig_done) { snes_hdma_last_clocks = 0; return; }
    }
    snes_hdma_bus_op(hc, clk);
}
static inline void snes_virt_line_wrap(void) {
    const unsigned oldlen = snes_virt_line_len((unsigned)snes_virt_line_cur);
    snes_wrap_len = (int32_t)oldlen;
    snes_virt_line_cur = 0;
    machine.dma_d = (uint8_t)((machine.dma_d + oldlen) & 7u);
    machine.hdma_init_triggered = 0;
    for (unsigned i = 0; i < 8; i++) {
        machine.hdma_completed[i] = 0;
        machine.hdma_do_transfer[i] = 0;
    }
    machine.hdma_triggered = 0;
    machine.hdma_pending = 0;
    machine.dram_done = 0;
    machine.auto_joypad_counter = 0;
    machine.virt_line_pending = 1;
}
/* bsnes checks the 40-clock DRAM refresh after each add_clocks() chunk:
 * one chunk for writes and op_io, two (clk-4 then 4) for reads. */
static inline void snes_virt_refresh_check(void) {
    if (machine.dram_done || !snes_virt_active) return;
    const int32_t H = 538 - (int32_t)(machine.dma_d & 7u);
    const int32_t ehc = snes_virt_eff_hc();
    const unsigned vlen = snes_virt_line_len(machine.virt_line_pending ? 0u : (unsigned)snes_virt_line_cur);
    if (ehc >= H && ehc < (int32_t)vlen) {
        machine.dram_done = 1;
        snes_virt_hc += 40;
        snes_virt_master += 40;
        machine.cpu.slow += 40u;
        snes_refresh_in_insn = 1;
    }
}
static inline void snes_virt_advance(unsigned clk) {
    snes_virt_hc += (int32_t)clk;
    snes_virt_master += clk;
    const unsigned vline = (unsigned)snes_virt_line_cur;
    const unsigned vlen = snes_virt_line_len(vline);
    if (!machine.virt_line_pending && snes_virt_hc >= (int32_t)vlen &&
        vline + 1u >= snes_scanline_count())
        snes_virt_line_wrap();
    snes_virt_refresh_check();
}
static inline void snes_virt_after_hdma(void) {
    if (snes_virt_active && snes_hdma_last_clocks) {
        const unsigned hc = snes_hdma_last_clocks;
        snes_hdma_last_clocks = 0;
        snes_virt_hc += (int32_t)hc;
        snes_virt_master += hc;
        const unsigned vline = (unsigned)snes_virt_line_cur;
        const unsigned vlen = snes_virt_line_len(vline);
        if (!machine.virt_line_pending && snes_virt_hc >= (int32_t)vlen &&
            vline + 1u >= snes_scanline_count())
            snes_virt_line_wrap();
            snes_virt_refresh_check();
    }
}
static inline void snes_virt_read_begin(snes_cpu_t *c, uint32_t at, unsigned clk) {
    (void)at;
    if (c == &machine.cpu && !machine.s9x_idle_skip && snes_virt_active) {
        snes_virt_hdma(snes_virt_eff_hc(), clk);
        snes_virt_after_hdma();
        snes_virt_ops++;
        snes_cur_last_op_master = clk;
        snes_virt_advance(clk - 4u);
        snes_virt_joypad();
    }
}
static inline void snes_virt_read_end(snes_cpu_t *c, unsigned clk) {
    (void)clk;
    if (c == &machine.cpu && !machine.s9x_idle_skip && snes_virt_active) {
        snes_virt_advance(4u);
        snes_virt_joypad();
    }
}
static inline void snes_virt_write(snes_cpu_t *c, uint32_t at, unsigned clk) {
    (void)at;
    if (c == &machine.cpu && !machine.s9x_idle_skip && snes_virt_active) {
        snes_virt_hdma(snes_virt_eff_hc(), clk);
        snes_virt_after_hdma();
        snes_virt_ops++;
        snes_cur_last_op_master = clk;
        snes_virt_advance(clk);
        snes_virt_joypad();
    }
}
static inline void virt_io(void) {
    if (!machine.s9x_idle_skip && snes_virt_active) {
        snes_virt_hdma(snes_virt_eff_hc(), 6u);
        snes_virt_after_hdma();
        snes_virt_ops++;
        if (machine.s9x_idle_skip || 1) snes_cur_last_op_master = 6u;
        snes_virt_advance(6u);
        snes_virt_joypad();
    }
}
#define VIO() virt_io()
uint32_t snes_cpu_access_ticks(int write) {
    return snes_cur_fetch_master + snes_cur_bus_master + (write ? 6u : 2u);
}
void (*snes_io_trace)(uint32_t access); /* register << 8 | value */

/* the main CPU's register writes, without their times (the values read back
 * depend on the time, which a port does not keep) */
static inline void io_trace(const snes_cpu_t *c, uint32_t at, uint8_t v) {
    const uint32_t reg = at & 0xFFFFu;
    if (snes_io_trace && c == &machine.cpu && !(at & 0x400000u) && reg >= 0x2100u && reg < 0x4400u)
        snes_io_trace(reg << 8 | v);
}

static inline uint8_t timed_read(snes_cpu_t *c, uint32_t at) {
    snes_virt_read_begin(c, at, 6u + snes_speed_extra(at));
    if (!c->vec_custom)
        c->slow += machine.s9x_idle_skip ? s9x_memory_speed(at) : snes_speed_extra(at);
    const uint8_t v = snes_bus_read_fast(at);
    snes_virt_read_end(c, 6u + snes_speed_extra(at));
    if (c == &machine.cpu) {
        snes_cur_bus_master += 6u;
        if (!machine.s9x_idle_skip) snes_cur_last_op_master = 6u + snes_speed_extra(at);
    }
    if (machine.s9x_idle_skip && c == &machine.cpu)
        snes_s9x_mark_data_read(at);
    return v;
}
/* Direct reads have no intervening bus operation between the operand
 * fetches and the data cycle. Fetch wait states have already been paid. */
static inline uint8_t direct_read(snes_cpu_t *c, uint32_t at, unsigned fetches) {
    if (c == &machine.cpu && !machine.s9x_idle_skip && !machine.sa1.active) {
        const uint32_t io = at & 0x40ffffu;
        if (io == 0x4210) {
            snes_virt_read_begin(c, at, 6u + snes_speed_extra(at));
            const uint8_t v = snes_read_rdnmi_timed(fetches * 6u + 2u);
            snes_virt_read_end(c, 6u + snes_speed_extra(at));
            return v;
        }
        if (io == 0x4212) {
            snes_virt_read_begin(c, at, 6u + snes_speed_extra(at));
            const uint8_t v = snes_read_4212_timed(fetches * 6u + 2u);
            snes_virt_read_end(c, 6u + snes_speed_extra(at));
            return v;
        }
    }
    return timed_read(c, at);
}

static inline void timed_write(snes_cpu_t *c, uint32_t at, uint8_t v) {
    snes_virt_write(c, at, 6u + snes_speed_extra(at));
    /* S9xSetByteWrapped and S9xSetWordWrapped invalidate the wait address. */
    if (machine.s9x_idle_skip && c == &machine.cpu)
        machine.cpu_wait_addr = 0;
    if (!c->vec_custom)
        c->slow += machine.s9x_idle_skip ? s9x_memory_speed(at) : snes_speed_extra(at);
    io_trace(c, at, v);
    snes_bus_write(at, v);
    if (c == &machine.cpu) {
        snes_cur_bus_master += 6u;
        if (!machine.s9x_idle_skip) snes_cur_last_op_master = 6u + snes_speed_extra(at);
    }
}
#define rd(at) timed_read(cpu, (uint32_t)(at))
#define wr(at, v) timed_write(cpu, (uint32_t)(at), (v))
static inline uint8_t fetch8(uint32_t at, int opcode) {
    (void)opcode;
    if (machine.sa1.active) { SNES_SA1_MARK_FETCH(); }
    else { SNES_ACCESS(opcode ? SNES_ROM_OPCODE : SNES_ROM_FETCH); }
    return snes_bus_read_fast(at);
}
/* After MDMAEN the S-CPU gets one bus cycle. At an instruction
 * boundary, that cycle fetches the opcode without executing it. */
static inline unsigned fetch_length(unsigned op, unsigned m8, unsigned x8);
void snes_dma_prefetch(void) {
    snes_cpu_t *cpu = &machine.cpu;
    const uint32_t addr = (uint32_t)cpu->k << 16 | cpu->pc;
    /* CPU::enter tests interrupts before the next opcode fetch: a pending
     * NMI/IRQ takes the vector first and its first op_read runs this DMA.
     * Keep the opcode fetch for the interrupt sequence and align the DMA at
     * the current hcounter, exactly like CPU::op_read's dma_edge. */
    {
        const uint64_t now_p = 6ULL * ((uint64_t)machine.cpu.cycles + (uint64_t)machine.dma_total) +
                               (uint64_t)cpu->slow + machine.dma_frac;
        const uint64_t sample_p = now_p - (uint64_t)snes_cur_last_op_master;
        const int nmi_due = cpu->nmi_pending && cpu->nmi_write_delay == 0 &&
            (!machine.nmi_arm_master || sample_p >= machine.nmi_arm_master);
        const int irq_due = cpu->irq_line && !(cpu->p & SNES_P_I) &&
            (!machine.irq_arm_master || sample_p >= machine.irq_arm_master);
        mdma_prefetch_interrupt = nmi_due || irq_due;
    }
    if (!machine.s9x_idle_skip && mdma_prefetch_interrupt) {
        const unsigned slow0 = cpu->slow;
        const int64_t rem_line = (int64_t)(snes_ppu_line_master(machine.scanline) % 6u);
        const int64_t hc_num = 6LL * ((int64_t)cpu->cycles + (int64_t)machine.dma_stolen -
                                      (int64_t)machine.line_start) +
                               (int64_t)slow0 + (int64_t)machine.dma_frac - rem_line;
        const unsigned dc = (machine.dma_d + (unsigned)(hc_num & 7)) & 7u;
        const unsigned align = 8u - dc;
        snes_dma_charge(align + 8u);
        machine.mdma_clocks = align + 8u;
        machine.mdma_sp = 6u;
        machine.mdma_fetch_pending = 0;
        return;
    }
    machine.mdma_prefetch = fetch8(addr, 1);
    const unsigned slow0 = cpu->slow;
    const unsigned fetch_charge = slow0 + 6u + snes_speed_extra(addr);
    if (!machine.s9x_idle_skip) {
        /* bsnes runs the DMA at the next memory operation of this
         * instruction: the opcode fetch completes first, then the operand
         * fetch (or an internal op_io cycle) synchronises the DMA. */
        snes_dma_charge(fetch_charge);
        cpu->slow = 0;
        const uint8_t op = machine.mdma_prefetch;
        const unsigned len = fetch_length(op, cpu->p & SNES_P_M, cpu->p & SNES_P_X);
        const unsigned second_speed = len > 1u
            ? 6u + snes_speed_extra((uint32_t)cpu->k << 16 | (uint16_t)(cpu->pc + 1u))
            : 6u;
        const int64_t rem_line = (int64_t)(snes_ppu_line_master(machine.scanline) % 6u);
        const int64_t hc_num = 6LL * ((int64_t)cpu->cycles + (int64_t)machine.dma_stolen -
                                      (int64_t)machine.line_start) +
                               (int64_t)machine.dma_frac - rem_line;
        const unsigned dma_counter = (machine.dma_d + (unsigned)(hc_num & 7)) & 7u;
        const unsigned align = 8u - dma_counter;
        snes_dma_charge(align + 8u);
        machine.mdma_clocks = align + 8u;
        machine.mdma_sp = (uint8_t)second_speed;
    } else {
        snes_dma_charge(fetch_charge);
        cpu->slow = 0;
        snes_dma_charge(18);
    }
    ++cpu->pc;
    machine.mdma_prefetched = 1;
    machine.mdma_fetch_pending = 0;
}

/* an instruction's bytes: a nibble pattern's length, the immediates' by M
 * and X */
static inline unsigned fetch_length(unsigned op, unsigned m8, unsigned x8) {
    switch (op & 15u) {
    case 0x0: /* BRK JSR RTI RTS, the branches, LDY/CPY/CPX # */
        if (op & 0x10 || op == 0x00 || op == 0x80) return 2u;
        if (op == 0x20) return 3u;
        if (op == 0x40 || op == 0x60) return 1u;
        return x8 ? 2u : 3u;
    case 0x2: return op == 0x22 ? 4u : (op == 0x62 || op == 0x82) ? 3u : op == 0xA2 ? (x8 ? 2u : 3u) : 2u;
    case 0x4: return (op == 0x44 || op == 0x54 || op == 0xF4) ? 3u : 2u;
    case 0x8: case 0xA: case 0xB: return 1u;
    case 0x9: return op & 0x10 ? 3u : (m8 ? 2u : 3u);
    case 0xC: return op == 0x5C ? 4u : 3u;
    case 0xD: case 0xE: return 3u;
    case 0xF: return 4u;
    default: return 2u; /* 1, 3, 5, 6, 7 */
    }
}

unsigned snes_instruction_length(uint8_t op, uint8_t p) {
    return fetch_length(op, p & SNES_P_M, p & SNES_P_X);
}

#define MF (p_ & SNES_P_M)
#define XF (p_ & SNES_P_X)
#define DPPEN ((d_ & 0xFF) ? 1 : 0)
/* opcodes whose final L marker runs op_io_irq(): the internal cycle turns
 * into a read at the current PC while an interrupt is pending */
static inline int snes_io_irq_opcode(unsigned op) {
    switch (op) {
    case 0x18: case 0x38: case 0x58: case 0x78: case 0xB8: case 0xD8: case 0xF8:
    case 0xAA: case 0xA8: case 0x8A: case 0x98: case 0x9A: case 0x9B:
    case 0xBA: case 0xBB: case 0x5B: case 0x7B: case 0x1B: case 0x3B:
    case 0xEA: case 0xFB: case 0x1A: case 0x3A:
    case 0xE8: case 0xCA: case 0xC8: case 0x88:
    case 0x0A: case 0x2A: case 0x4A: case 0x6A:
        return 1;
    default: return 0;
    }
}

/* the instruction's bytes at k_:pc_ (the operands are always literal
 * offsets: 1, 2, 3) */
#define OP8(i) (__extension__({ uint32_t a_ = (uint32_t)k_ << 16 | (uint16_t)(pc_ + (i)); \
    snes_virt_read_begin(cpu, a_, 6u + snes_speed_extra(a_)); \
    const uint8_t op8_v_ = fetch8(a_, (i) == 0); \
    snes_virt_read_end(cpu, 6u + snes_speed_extra(a_)); op8_v_; }))
#define OP16(i) (unsigned)(OP8(i) | OP8((i) + 1) << 8)
#define OP24(i) ((uint32_t)OP8(i) | (uint32_t)OP8((i) + 1) << 8 | (uint32_t)OP8((i) + 2) << 16)

/* the second byte of a 16-bit access wraps inside the bank; a long
 * access's carries into the next one */
#define WRAP16(e_) ((uint32_t)(((e_) & 0xFF0000u) | (uint16_t)((e_) + 1)))
#define RDW(ea) (__extension__({ const uint32_t rdw_addr_ = (ea); \
    (unsigned)(rd(rdw_addr_) | rd(WRAP16(rdw_addr_)) << 8); }))
#define RD24(ea) (__extension__({ const uint32_t rd24_addr_ = (ea); \
    const uint8_t rd24_lo_ = rd(rd24_addr_ & 0xFFFFFFu); \
    (unsigned)(rd24_lo_ | rd((rd24_addr_ + 1) & 0xFFFFFFu) << 8); }))
#define WRW(ea, v) do { const uint32_t wrw_addr_ = (ea); wr(wrw_addr_, (uint8_t)(v)); \
    wr(WRAP16(wrw_addr_), (uint8_t)((v) >> 8)); } while (0)
#define WR24(ea, v) do { const uint32_t wr24_addr_ = (ea); wr(wr24_addr_ & 0xFFFFFFu, (uint8_t)(v)); \
    wr((wr24_addr_ + 1) & 0xFFFFFFu, (uint8_t)((v) >> 8)); } while (0)

/* A native word RMW has both an extra read and an extra write. The
 * 65816 writes the result high byte first. Keep the legacy replay path. */
#define RMW_WIDTH_CYCLES (MF ? 0 : (machine.s9x_idle_skip ? 1 : 2))
#define RMW_WRW(ea, v) do { \
    if (machine.s9x_idle_skip) { WRW(ea, v); } \
    else { wr(WRAP16(ea), (uint8_t)((v) >> 8)); wr(ea, (uint8_t)(v)); } \
} while (0)
#define RMW_WR24(ea, v) do { \
    if (machine.s9x_idle_skip) { WR24(ea, v); } \
    else { wr(((ea) + 1) & 0xFFFFFFu, (uint8_t)((v) >> 8)); \
           wr((ea) & 0xFFFFFFu, (uint8_t)(v)); } \
} while (0)

/* addressing: the direct page lives in bank $00, its index wraps at 8
 * bits while the X flag is set. Absolute indexing adds to the full
 * 24-bit data address so the effective address can cross a bank. */
#define CROSS(base, idx) (XF ? ((((base) & 0xFFu) + ((idx) & 0xFFu)) > 0xFFu ? 1 : 0) : 1)
#define A_DP(i) (__extension__({ const unsigned o_ = OP8(i); if (d_ & 0xFF) VIO(); (uint32_t)(uint16_t)(d_ + o_); }))
#define A_DPX(i) (__extension__({ const unsigned o_ = OP8(i); if (d_ & 0xFF) VIO(); VIO(); (uint32_t)(uint16_t)(d_ + ((e_ && !(d_ & 0xFF)) ? (uint8_t)(o_ + x_) : (o_ + x_))); }))
#define A_DPY(i) (__extension__({ const unsigned o_ = OP8(i); if (d_ & 0xFF) VIO(); VIO(); (uint32_t)(uint16_t)(d_ + ((e_ && !(d_ & 0xFF)) ? (uint8_t)(o_ + y_) : (o_ + y_))); }))
#define BASE_X(b_, idx_) (__extension__({ const uint32_t a_ = ((((uint32_t)dbr_ << 16) + (b_) + ((XF) ? ((idx_) & 0xFF) : (idx_))) & 0xFFFFFFu); if (CROSS((b_), (idx_))) VIO(); a_; }))
#define BASE_Y(b_, idx_) (__extension__({ const uint32_t a_ = ((((uint32_t)dbr_ << 16) + (b_) + ((XF) ? ((idx_) & 0xFF) : (idx_))) & 0xFFFFFFu); if (CROSS((b_), (idx_))) VIO(); a_; }))
#define W_ABSX(i) (__extension__({ const uint32_t b_ = OP16(i); VIO(); ((((uint32_t)dbr_ << 16) + b_ + ((XF) ? (x_ & 0xFF) : x_)) & 0xFFFFFFu); }))
#define W_ABSY(i) (__extension__({ const uint32_t b_ = OP16(i); VIO(); ((((uint32_t)dbr_ << 16) + b_ + ((XF) ? (y_ & 0xFF) : y_)) & 0xFFFFFFu); }))
#define A_INDP(i) (__extension__({ const uint32_t q_ = A_DP(i); \
    (uint32_t)dbr_ << 16 | (rd(q_) | rd(WRAP16(q_)) << 8); }))
#define A_INDPX(i) (__extension__({ const uint32_t q_ = A_DPX(i); \
    (uint32_t)dbr_ << 16 | (rd(q_) | rd(WRAP16(q_)) << 8); }))
#define A_INDPY(i) (__extension__({ const uint32_t q_ = A_DP(i); \
    const unsigned w_ = rd(q_) | rd(WRAP16(q_)) << 8; \
    VIO(); (uint32_t)dbr_ << 16 | (uint16_t)(w_ + y_); }))
#define A_INDLP(i) (__extension__({ const uint32_t q_ = A_DP(i); \
    (uint32_t)rd(q_) | (uint32_t)rd(WRAP16(q_)) << 8 | (uint32_t)rd((uint32_t)(uint16_t)(q_ + 2)) << 16; }))
#define A_INDLPY(i) (A_INDLP(i) + y_)
/* a pointer already read (the page-cross penalty looks at it first), plus Y */
#define A_PTRY(w_) ((uint32_t)dbr_ << 16 | (uint16_t)((w_) + y_))
#define A_ABS(i) ((uint32_t)dbr_ << 16 | OP16(i))
#define A_ABSX(i) ((((uint32_t)dbr_ << 16) + OP16(i) + (XF ? (x_ & 0xFF) : x_)) & 0xFFFFFFu)
#define A_ABSY(i) ((((uint32_t)dbr_ << 16) + OP16(i) + (XF ? (y_ & 0xFF) : y_)) & 0xFFFFFFu)
#define A_LONG(i) OP24(i)
#define A_LONGX(i) ((OP24(i) + (XF ? (x_ & 0xFF) : x_)) & 0xFFFFFFu)
#define A_LONGY(i) ((OP24(i) + (XF ? (y_ & 0xFF) : y_)) & 0xFFFFFFu)
#define A_SR(i) ((uint32_t)(uint16_t)(s_ + OP8(i)))
#define A_SRIY(i) (__extension__({ const uint32_t q_ = A_SR(i); VIO(); \
    const unsigned w_ = rd(q_) | rd(WRAP16(q_)) << 8; VIO(); \
    (uint32_t)dbr_ << 16 | (uint16_t)(w_ + y_); }))

/* the page-cross penalty of an indexed read: the 8-bit index pays one
 * cycle when the page crosses, the 16-bit index pays one always */

#define set_zn8(v) do { const uint8_t zn_v_ = (v); \
    p_ = (uint8_t)((p_ & ~(SNES_P_Z | SNES_P_N)) | (zn_v_ ? (zn_v_ & 0x80u ? SNES_P_N : 0) : SNES_P_Z)); } while (0)
#define set_zn16(v) do { const uint16_t zn_v_ = (v); \
    p_ = (uint8_t)((p_ & ~(SNES_P_Z | SNES_P_N)) | (zn_v_ ? (zn_v_ & 0x8000u ? SNES_P_N : 0) : SNES_P_Z)); } while (0)

/* the stack: bank $00, S; the emulation mode wraps it inside page $01 */
#define PUSH(v) do { wr((uint32_t)s_, (v)); \
    s_ = e_ ? (uint16_t)(0x0100u | ((s_ - 1) & 0xFF)) : (uint16_t)(s_ - 1); } while (0)
#define POP() (__extension__({ s_ = e_ ? (uint16_t)(0x0100u | ((s_ + 1) & 0xFF)) : (uint16_t)(s_ + 1); \
    rd((uint32_t)s_); }))
#define PUSH16(w_) do { const unsigned w16_ = (w_); PUSH((uint8_t)(w16_ >> 8)); PUSH((uint8_t)w16_); } while (0)
#define POP16() (__extension__({ const unsigned lo_ = POP(); (unsigned)(lo_ | POP() << 8); }))

/* register writes respect the widths: the 8-bit accumulator writes A's
 * low byte, an 8-bit index write leaves the high byte zero */
#define WR_A8(v_) do { a_ = (uint16_t)((a_ & 0xFF00u) | (uint8_t)(v_)); set_zn8((uint8_t)a_); } while (0)
#define WR_A16(v_) do { a_ = (uint16_t)(v_); set_zn16(a_); } while (0)
#define WR_X(v_) do { x_ = XF ? (uint16_t)((v_) & 0xFF) : (uint16_t)(v_); \
    if (XF) set_zn8((uint8_t)x_); else set_zn16(x_); } while (0)
#define WR_Y(v_) do { y_ = XF ? (uint16_t)((v_) & 0xFF) : (uint16_t)(v_); \
    if (XF) set_zn8((uint8_t)y_); else set_zn16(y_); } while (0)

/* ADC/SBC: binary and decimal compose, the decimal only in 8 bits (the
 * 16-bit forms are always binary); the formulas are the HuC6280 core's */
#define ADC8(m_) do { const uint8_t adc_m_ = (m_); \
    if (p_ & SNES_P_D) { \
        const unsigned adc_v_ = (a_ & 0xFF) + adc_m_ + (p_ & 1); \
        unsigned adc_t_ = (a_ & 0x0F) + (adc_m_ & 0x0F) + (p_ & 1); \
        if (adc_t_ >= 0x0A) adc_t_ = ((adc_t_ + 0x06) & 0x0F) + 0x10; \
        adc_t_ += (a_ & 0xF0) + (adc_m_ & 0xF0); \
        if (adc_t_ >= 0xA0) adc_t_ += 0x60; \
        p_ = (uint8_t)((p_ & ~SNES_P_C) | (adc_t_ >> 8 ? SNES_P_C : 0) \
            | (((((a_ ^ adc_m_) & 0x80u) ^ 0x80u) & ((a_ ^ adc_v_) & 0x80u)) >> 1)); \
        a_ = (uint16_t)((a_ & 0xFF00u) | (uint8_t)adc_t_); set_zn8((uint8_t)adc_t_); \
    } else { const unsigned adc_l_ = (a_ & 0xFF) + adc_m_ + (p_ & 1); \
        p_ = (uint8_t)((p_ & ~(SNES_P_Z | SNES_P_C | SNES_P_N | SNES_P_V)) \
            | (((((a_ ^ adc_m_) & 0x80u) ^ 0x80u) & ((a_ ^ adc_l_) & 0x80u)) >> 1) \
            | ((adc_l_ >> 8) & 1)); \
        a_ = (uint16_t)((a_ & 0xFF00u) | (uint8_t)adc_l_); set_zn8((uint8_t)adc_l_); } } while (0)
#define SBC8(m_) do { const uint8_t sbc_m_ = (m_); \
    if (p_ & SNES_P_D) { \
        uint8_t sbc_lo_ = (uint8_t)((a_ & 0xF) - (sbc_m_ & 0xF) - ((p_ & 1) ^ 1)); \
        uint8_t sbc_hi_ = (uint8_t)((a_ >> 4) - (sbc_m_ >> 4) - ((sbc_lo_ >> 4) & 1)); \
        uint8_t sbc_res_ = (uint8_t)((sbc_hi_ << 4) | (sbc_lo_ & 0xF)); \
        /* V is the binary subtraction's, in decimal mode too */ \
        const unsigned sbc_v_ = (a_ & 0xFF) - sbc_m_ - ((p_ & 1) ^ 1); \
        p_ = (uint8_t)((p_ & ~(SNES_P_Z | SNES_P_N | SNES_P_C | SNES_P_V)) \
            | (((a_ ^ sbc_v_) & (a_ ^ sbc_m_) & 0x80u) >> 1)); \
        if (sbc_lo_ & 0x10u) sbc_res_ -= 0x06; \
        if (sbc_hi_ & 0x10u) sbc_res_ -= 0x60; \
        a_ = (uint16_t)((a_ & 0xFF00u) | sbc_res_); \
        p_ |= (uint8_t)(((sbc_hi_ >> 4) & 1) ^ 1); set_zn8(sbc_res_); \
    } else { const unsigned sbc_l_ = (a_ & 0xFF) - sbc_m_ - ((p_ & 1) ^ 1); \
        p_ = (uint8_t)((p_ & ~(SNES_P_Z | SNES_P_C | SNES_P_N | SNES_P_V)) \
            | ((((a_ ^ sbc_l_) & (a_ ^ sbc_m_) & 0x80u)) >> 1) \
            | ((((sbc_l_ >> 8) & 1) ^ 1))); \
        a_ = (uint16_t)((a_ & 0xFF00u) | (uint8_t)sbc_l_); set_zn8((uint8_t)sbc_l_); } } while (0)
/* the decimal modes: the 65C816's BCD add, nibble by nibble with the
 * carry chained — N and Z from the BCD result, C from its carry, V from
 * the plain binary sum (the WDC behaviour the test ROMs check) */
#define ADC_DEC_BYTE(x_, y_, c_, out_, carry_) do { \
    unsigned adc_t_ = ((x_) & 0x0F) + ((y_) & 0x0F) + (c_); \
    if (adc_t_ >= 0x0A) adc_t_ = ((adc_t_ + 0x06) & 0x0F) + 0x10; \
    adc_t_ += ((x_) & 0xF0) + ((y_) & 0xF0); \
    if (adc_t_ >= 0xA0) adc_t_ += 0x60; \
    (out_) = (unsigned)(adc_t_ & 0xFF); (carry_) = (adc_t_ >> 8) & 1; \
} while (0)
#define ADC16(m_) do { const unsigned adc_m_ = (m_); \
    const unsigned adc_l_ = a_ + adc_m_ + (p_ & 1); \
    unsigned adc_c_ = 0, adc_r_; \
    if (p_ & SNES_P_D) { unsigned adc_lo_, adc_hi_; \
        ADC_DEC_BYTE(a_ & 0xFF, adc_m_ & 0xFF, p_ & 1, adc_lo_, adc_c_); \
        ADC_DEC_BYTE(a_ >> 8, adc_m_ >> 8, adc_c_, adc_hi_, adc_c_); \
        adc_r_ = (adc_hi_ << 8) | adc_lo_; \
    } else adc_r_ = adc_l_; \
    p_ = (uint8_t)((p_ & ~(SNES_P_Z | SNES_P_C | SNES_P_N | SNES_P_V)) \
        | (((((a_ ^ adc_m_) & 0x8000u) ^ 0x8000u) & ((a_ ^ adc_l_) & 0x8000u)) >> 9) \
        | (p_ & SNES_P_D ? (uint8_t)(adc_c_ ? SNES_P_C : 0) : (uint8_t)((adc_l_ >> 16) & 1))); \
    a_ = (uint16_t)adc_r_; set_zn16(a_); } while (0)
/* the BCD subtract: the borrow chained the same way (the NMOS algorithm
 * the 8-bit form already follows) */
#define SBC_DEC_BYTE(x_, y_, borrow_, out_, bout_) do { \
    unsigned sbc_t_ = ((x_) & 0x0F) - ((y_) & 0x0F) - (borrow_); \
    unsigned sbc_b_ = 0; \
    if (sbc_t_ & 0x10u) { sbc_b_ = 1; sbc_t_ = ((sbc_t_ - 0x06) & 0x0F) - 0x10; } \
    sbc_t_ += ((x_) & 0xF0) - ((y_) & 0xF0); \
    if (sbc_t_ & 0x100u) { sbc_b_ = 1; sbc_t_ -= 0x60; } \
    (out_) = (unsigned)(sbc_t_ & 0xFF); (bout_) = sbc_b_; \
} while (0)
#define SBC16(m_) do { const unsigned sbc_m_ = (m_); \
    const unsigned sbc_l_ = a_ - sbc_m_ - ((p_ & 1) ^ 1); \
    unsigned sbc_r_, sbc_nb_; \
    if (p_ & SNES_P_D) { unsigned sbc_lo_, sbc_hi_, sbc_b_ = (p_ & 1) ^ 1; \
        SBC_DEC_BYTE(a_ & 0xFF, sbc_m_ & 0xFF, sbc_b_, sbc_lo_, sbc_b_); \
        SBC_DEC_BYTE(a_ >> 8, sbc_m_ >> 8, sbc_b_, sbc_hi_, sbc_b_); \
        sbc_r_ = (sbc_hi_ << 8) | sbc_lo_; sbc_nb_ = sbc_b_ ^ 1; \
    } else { sbc_r_ = sbc_l_; sbc_nb_ = ((sbc_l_ >> 16) & 1) ^ 1; } \
    p_ = (uint8_t)((p_ & ~(SNES_P_Z | SNES_P_C | SNES_P_N | SNES_P_V)) \
        | ((((a_ ^ sbc_l_) & (a_ ^ sbc_m_) & 0x8000u)) >> 9) \
        | (sbc_nb_ ? SNES_P_C : 0)); \
    a_ = (uint16_t)sbc_r_; set_zn16(a_); } while (0)
#define CMP8(r_, m_) do { const unsigned t_ = ((r_) & 0xFF) - ((m_) & 0xFF); set_zn8((uint8_t)t_); \
    p_ = (uint8_t)((p_ & ~SNES_P_C) | (((t_ >> 8) & 1) ^ 1)); } while (0)
#define CMP16(r_, m_) do { const unsigned t_ = (r_) - (m_); set_zn16((uint16_t)t_); \
    p_ = (uint8_t)((p_ & ~SNES_P_C) | (((t_ >> 16) & 1) ^ 1)); } while (0)

/* BIT: the Z from the and, the N and V from the operand's own top bits */
#define BITW(m_, w_) do { const unsigned bit_m_ = (m_); \
    p_ = (uint8_t)((p_ & ~(SNES_P_Z | SNES_P_V | SNES_P_N)) \
        | ((a_ & bit_m_) ? 0 : SNES_P_Z) \
        | (w_ ? ((bit_m_ >> 8) & 0xC0u) : ((bit_m_ & 0x80u) ? SNES_P_N : 0) | ((bit_m_ & 0x40u) ? SNES_P_V : 0))); \
    } while (0)

/* shifts, on the accumulator or in memory, 8 or 16 bits wide */
#define ASL8(m_) (__extension__({ unsigned r_ = (m_) & 0xFF; p_ = (uint8_t)((p_ & ~SNES_P_C) | (r_ >> 7)); \
    (uint8_t)(r_ << 1); }))
#define LSR8(m_) (__extension__({ unsigned r_ = (m_) & 0xFF; p_ = (uint8_t)((p_ & ~SNES_P_C) | (r_ & 1)); \
    (uint8_t)(r_ >> 1); }))
#define ROL8(m_) (__extension__({ const unsigned c_ = p_ & SNES_P_C; unsigned r_ = (m_) & 0xFF; \
    p_ = (uint8_t)((p_ & ~SNES_P_C) | (r_ >> 7)); (uint8_t)((r_ << 1) | c_); }))
#define ROR8(m_) (__extension__({ const unsigned c_ = p_ & SNES_P_C; unsigned r_ = (m_) & 0xFF; \
    p_ = (uint8_t)((p_ & ~SNES_P_C) | (r_ & 1)); (uint8_t)((r_ >> 1) | (c_ ? 0x80 : 0)); }))
#define ASL16(m_) (__extension__({ unsigned r_ = (m_) & 0xFFFF; p_ = (uint8_t)((p_ & ~SNES_P_C) | (r_ >> 15)); \
    (uint16_t)(r_ << 1); }))
#define LSR16(m_) (__extension__({ unsigned r_ = (m_) & 0xFFFF; p_ = (uint8_t)((p_ & ~SNES_P_C) | (r_ & 1)); \
    (uint16_t)(r_ >> 1); }))
#define ROL16(m_) (__extension__({ const unsigned c_ = p_ & SNES_P_C; unsigned r_ = (m_) & 0xFFFF; \
    p_ = (uint8_t)((p_ & ~SNES_P_C) | (r_ >> 15)); (uint16_t)((r_ << 1) | c_); }))
#define ROR16(m_) (__extension__({ const unsigned c_ = p_ & SNES_P_C; unsigned r_ = (m_) & 0xFFFF; \
    p_ = (uint8_t)((p_ & ~SNES_P_C) | (r_ & 1)); (uint16_t)((r_ >> 1) | (c_ ? 0x8000 : 0)); }))

/* the interrupt sequence, in the interpreter's locals (the dispatcher has
 * its own, on the machine's fields) */
#define INTERRUPT(vector) do { \
    if (cpu == &machine.cpu && !machine.s9x_idle_skip) \
        cpu->slow += snes_speed_extra((uint32_t)k_ << 16 | pc_); \
    if (!e_) PUSH(k_); \
    PUSH((uint8_t)(pc_ >> 8)); PUSH((uint8_t)pc_); \
    PUSH((uint8_t)(e_ ? ((p_ | 0x20u) & ~SNES_P_X) : p_)); \
    p_ |= SNES_P_I; p_ &= (uint8_t)~SNES_P_D; \
    k_ = 0; \
    if (e_) s_ = (uint16_t)(0x0100u | (s_ & 0xFF)); \
    pc_ = (uint16_t)(rd((uint32_t)(vector)) | rd((uint32_t)(vector) + 1) << 8); \
} while (0)

/* BRK and COP push the past-signature address and the B bit set */
#define SOFTWARE(vector) do { \
    if (!e_) PUSH(k_); \
    PUSH((uint8_t)(pc_ >> 8)); PUSH((uint8_t)pc_); \
    PUSH((uint8_t)(e_ ? (p_ | 0x30u) : p_)); \
    p_ |= SNES_P_I; p_ &= (uint8_t)~SNES_P_D; \
    k_ = 0; \
    if (e_) s_ = (uint16_t)(0x0100u | (s_ & 0xFF)); \
    pc_ = (uint16_t)(rd((uint32_t)(vector)) | rd((uint32_t)(vector) + 1) << 8); \
} while (0)

void (*snes_sync_trace)(uint32_t pc24, uint32_t cycles, uint32_t slow);
void (*snes_sync_stop_trace)(uint32_t pc24, uint32_t cycles, uint32_t slow);
static void snes_sync_stop(const snes_cpu_t *cpu) {
    if (cpu != &machine.cpu) return;
    const uint32_t at = (uint32_t)cpu->k << 16 | cpu->pc;
    if (snes_sync_trace) snes_sync_trace(at, cpu->cycles, cpu->slow);
    if (snes_sync_stop_trace) snes_sync_stop_trace(at, cpu->cycles, cpu->slow);
}
#ifdef SNES_NATIVE
static void snes_interp(snes_cpu_t *cpu, uint32_t until);
void snes_interp_run(snes_cpu_t *cpu, uint32_t until) { snes_interp(cpu, until); }
#define SNES_INTERP_FN static void snes_interp
#else
#define SNES_INTERP_FN void snes_interp_run
void snes_run(snes_cpu_t *cpu, uint32_t until) { snes_interp_run(cpu, until); snes_sync_stop(cpu); }
#endif
static int snes_count_active;
static int snes_count_limit = -1;
static int snes_insn_count;
void snes_interp_run(snes_cpu_t *cpu, uint32_t until);
int snes_run_counted(snes_cpu_t *cpu, uint32_t until, int limit) {
    snes_count_active = 1;
    snes_count_limit = limit;
    snes_insn_count = 0;
    snes_interp_run(cpu, until);
    const int n = snes_insn_count;
    snes_count_active = 0;
    return n;
}
SNES_INTERP_FN(snes_cpu_t *cpu, uint32_t until) {
    int32_t budget = (int32_t)(until - cpu->cycles);
    uint16_t pc_ = cpu->pc;
    uint16_t a_ = cpu->a, x_ = cpu->x, y_ = cpu->y;
    uint16_t s_ = cpu->s, d_ = cpu->d;
    uint8_t k_ = cpu->k, dbr_ = cpu->dbr, p_ = cpu->p;
    uint8_t e_ = cpu->e;
    uint32_t left;
    int pc_set;
    /* a Shutdown fire ended the slice: the op's cost is discarded, like
     * snes9x's Cycles = NextEvent (a single-instruction step also arrives
     * at the tail with budget spent, so the fire needs its own mark) */
    int fired_; /* the case put an address in pc_ by itself: the step below
        must not move it */
    const unsigned fraction = cpu == &machine.cpu && until == machine.slice_end
        ? snes_s9x_slice_fraction() : 0;
    while (budget > 0 || (budget == 0 && cpu->slow < fraction)) {
        if (cpu == &machine.cpu && !machine.s9x_idle_skip && snes_slice_phys_limit) {
            const uint32_t cyc_now_ = until - (uint32_t)budget;
            if (cyc_now_ + machine.dma_stolen >= snes_slice_phys_limit) {
                snes_slice_done = 1;
                break;
            }
        }
        if (snes_count_active) {
            if (snes_count_limit >= 0 && snes_insn_count >= snes_count_limit) break;
            snes_insn_count++;
        }
        const int prefetched = cpu == &machine.cpu && machine.mdma_prefetched;
        if (cpu->halted) {
            if (cpu == &machine.cpu && !machine.s9x_idle_skip) {
                const uint32_t cyc0_ = until - (uint32_t)budget;
                const int64_t off_ = 6LL * ((int64_t)cyc0_ + (int64_t)machine.dma_stolen -
                                            (int64_t)machine.line_start) +
                                     (int64_t)cpu->slow + (int64_t)machine.dma_frac -
                                     (int64_t)(snes_ppu_line_master(machine.scanline) % 6u);
                snes_virt_hc = (int32_t)off_;
                snes_virt_master = 6ULL * ((uint64_t)cyc0_ + (uint64_t)machine.dma_total) +
                                   (uint64_t)cpu->slow + machine.dma_frac;
                snes_virt_active = 1;
                while (budget > 0) {
                    if (snes_slice_phys_limit &&
                        (uint32_t)(until - (uint32_t)budget) + machine.dma_stolen >= snes_slice_phys_limit) {
                        snes_slice_done = 1;
                        break;
                    }
                    snes_virt_hdma(snes_virt_eff_hc(), 6u);
                    if (snes_virt_active && snes_hdma_last_clocks) { snes_virt_hc += (int32_t)snes_hdma_last_clocks; snes_virt_master += snes_hdma_last_clocks; snes_hdma_last_clocks = 0; }
                    snes_virt_hc += 6;
                    snes_virt_master += 6;
                    snes_virt_joypad();
                    budget--;
                }
                if (!snes_slice_done) cpu->slow = 0;
                break;
            }
            budget = 0; cpu->slow = 0; break;
        }
        if (cpu->waiting) {
            if (!cpu->nmi_pending && !cpu->irq_line) {
                if (cpu == &machine.cpu && !machine.s9x_idle_skip) {
                    const uint32_t cyc0_ = until - (uint32_t)budget;
                    const int64_t off_ = 6LL * ((int64_t)cyc0_ + (int64_t)machine.dma_stolen -
                                                (int64_t)machine.line_start) +
                                         (int64_t)cpu->slow + (int64_t)machine.dma_frac -
                                         (int64_t)(snes_ppu_line_master(machine.scanline) % 6u);
                    snes_virt_hc = (int32_t)off_;
                    snes_virt_master = 6ULL * ((uint64_t)cyc0_ + (uint64_t)machine.dma_total) +
                                       (uint64_t)cpu->slow + machine.dma_frac;
                    snes_virt_active = 1;
                    while (budget > 0) {
                        if (snes_slice_phys_limit &&
                            (uint32_t)(until - (uint32_t)budget) + machine.dma_stolen >= snes_slice_phys_limit) {
                            snes_slice_done = 1;
                            break;
                        }
                        snes_virt_hdma(snes_virt_eff_hc(), 6u);
                        if (snes_virt_active && snes_hdma_last_clocks) { snes_virt_hc += (int32_t)snes_hdma_last_clocks; snes_virt_master += snes_hdma_last_clocks; snes_hdma_last_clocks = 0; }
                        snes_virt_hc += 6;
                        snes_virt_master += 6;
                        snes_virt_joypad();
                        budget--;
                    }
                    if (!snes_slice_done) cpu->slow = 0;
                    break;
                }
                budget = 0; cpu->slow = 0; break;
            }
            cpu->waiting = 0;
        }
        /* snes9x 1.43 (i386/cpuexec.S:99): APU_EXECUTE runs at the top of
         * MainAsmLoop before each 65816 instruction whenever APUExecuting is
         * set, rather than mid-instruction inside S9xGetPPU/S9xSetPPU. */
        if (machine.s9x_idle_skip && cpu == &machine.cpu && !machine.smp_frozen) {
            cpu->cycles = (uint32_t)(until - budget);
            snes_apu_sync();
        }
        /* the S-SMP's fast-forward ends this slice at the boundary */
        if (cpu == &machine.cpu && machine.smp_idle) {
            machine.smp_idle = 0;
            budget = 0;
            break;
        }
        pc_set = 0;
        fired_ = 0;
        if (snes_virt_carry) {
            snes_virt_carry = 0;
            if (cpu == &machine.cpu && !machine.s9x_idle_skip && !snes_virt_active &&
                (cpu->nmi_pending || cpu->irq_line)) {
                const uint32_t cyc_now_ = until - (uint32_t)budget;
                const int64_t off_ = 6LL * ((int64_t)cyc_now_ + (int64_t)machine.dma_stolen -
                                            (int64_t)machine.line_start) +
                                     (int64_t)cpu->slow + (int64_t)machine.dma_frac -
                                     (int64_t)(snes_ppu_line_master(machine.scanline) % 6u);
                snes_virt_hc = (int32_t)off_;
                if (!machine.virt_line_pending) snes_virt_line_cur = (int32_t)machine.scanline;
                snes_virt_master = 6ULL * ((uint64_t)cyc_now_ + (uint64_t)machine.dma_total) +
                                   (uint64_t)cpu->slow + machine.dma_frac;
                snes_virt_active = 1;
            }
        }
        if (prefetched) --pc_;
        if ((!prefetched || mdma_prefetch_interrupt) && cpu->nmi_pending) {
            /* snes9x holds the dispatch for NMITriggerPoint main-loop
             * iterations (cpuexec.cpp:127); the compat profile replays it */
            int take_nmi = 1;
            if (!machine.s9x_idle_skip && cpu == &machine.cpu && cpu->nmi_write_delay > 0) {
                cpu->nmi_write_delay--;
                take_nmi = 0;
            }
            if (!machine.s9x_idle_skip && cpu == &machine.cpu && machine.nmi_arm_master) {
                const uint32_t cyc_now = until - (uint32_t)budget;
                const uint64_t now = 6ULL * ((uint64_t)cyc_now +
                                             (uint64_t)machine.dma_total) +
                                     (uint64_t)cpu->slow + machine.dma_frac;
                if (now - snes_cur_last_op_master < machine.nmi_arm_master) take_nmi = 0;
            }
            if (take_nmi) {
                if (machine.s9x_idle_skip && cpu->nmi_delay > 0) {
                    cpu->nmi_delay--;
                } else {
                    cpu->nmi_pending = 0;
                    cpu->nmi_delay = 0;
                    if (cpu == &machine.cpu) machine.nmi_arm_master = 0;
                    INTERRUPT(cpu->vec_custom ? cpu->vec_nmi : (e_ ? 0xFFFA : 0xFFEA));
                    snes_refresh_in_insn = 0; /* the entry's own refresh does not end the slice */
                    if (machine.s9x_idle_skip) { cpu->slow += e_ ? 6u : 12u; budget -= snes_settle(cpu); }
                    else budget -= e_ ? 7 : 8;
                    if (prefetched) { machine.mdma_prefetch = machine.mdma_prefetched = 0; mdma_prefetch_interrupt = 0; }
                    SNES_DYN_HOOK((uint32_t)k_ << 16 | pc_);
                    /* MainAsmLoop fetches the first handler opcode without
                     * another APU catch-up or event check after NMI. */
                    if (!machine.s9x_idle_skip || cpu != &machine.cpu) continue;
                }
            }
        }
        {
            int take_irq = 0;
            if (!prefetched || mdma_prefetch_interrupt) {
                if (machine.s9x_idle_skip && cpu == &machine.cpu) {
                    if (cpu->irq_pending) {
                        if (cpu->irq_count > 0) {
                            cpu->irq_count--;
                            if (cpu->irq_count == 0 && (p_ & SNES_P_I)) cpu->irq_count = 1;
                        } else if (cpu->irq_line && !(p_ & SNES_P_I)) {
                            take_irq = 1;
                        }
                    }
                } else if (cpu->irq_line && !(p_ & SNES_P_I)) {
                    if (cpu == &machine.cpu && !machine.s9x_idle_skip && machine.irq_arm_master) {
                        const uint32_t cyc_now = until - (uint32_t)budget;
                        const uint64_t now = 6ULL * ((uint64_t)cyc_now +
                                                     (uint64_t)machine.dma_total) +
                                             (uint64_t)cpu->slow + machine.dma_frac;
                        if (now - snes_cur_last_op_master >= machine.irq_arm_master) take_irq = 1;
                    } else take_irq = 1;
                }
            }
            if (take_irq) {
                if (prefetched) { machine.mdma_prefetch = machine.mdma_prefetched = 0; mdma_prefetch_interrupt = 0; }
                INTERRUPT(cpu->vec_custom ? cpu->vec_irq : (e_ ? 0xFFFE : 0xFFEE));
                snes_refresh_in_insn = 0; /* the entry's own refresh does not end the slice */
                if (machine.s9x_idle_skip) { cpu->slow += e_ ? 6u : 12u; budget -= snes_settle(cpu); }
                else budget -= e_ ? 7 : 8;
                SNES_DYN_HOOK((uint32_t)k_ << 16 | pc_);
                if (!machine.s9x_idle_skip || cpu != &machine.cpu) continue;
            }
        }
        const uint16_t pc0 = pc_;
        if (snes_sync_trace)
            snes_sync_trace((uint32_t)k_ << 16 | pc_, until - (uint32_t)budget, cpu->slow);
        if (machine.sa1.active) {
            SNES_SA1_SINK(step, (uint32_t)k_ << 16 | pc_, snes_ctx_pack(k_, dbr_, d_, p_, e_));
        } else {
            SNES_TRACE_HOOK((uint32_t)k_ << 16 | pc_);
#if defined(SNES_TRACE) && defined(M0_COV_AVAILABLE)
            if (cpu == &machine.cpu) snes_cov_trace((uint32_t)k_ << 16 | pc_, snes_ctx_pack(k_, dbr_, d_, p_, e_));
#endif
        }
        /* the coprocessors' register accesses sync on cpu->cycles, so the
         * count must be current mid-slice, not committed at the exit */
        snes_refresh_in_insn = 0;
        if (cpu == &machine.cpu && !machine.s9x_idle_skip) {
            const uint32_t cyc_now_ = until - (uint32_t)budget;
            const int64_t off_ = 6LL * ((int64_t)cyc_now_ + (int64_t)machine.dma_stolen -
                                        (int64_t)machine.line_start) +
                                 (int64_t)cpu->slow + (int64_t)machine.dma_frac -
                                 (int64_t)(snes_ppu_line_master(machine.scanline) % 6u);
            snes_virt_hc = (int32_t)off_;
            if (!machine.virt_line_pending) snes_virt_line_cur = (int32_t)machine.scanline;
            snes_virt_master = 6ULL * ((uint64_t)cyc_now_ + (uint64_t)machine.dma_total) +
                               (uint64_t)cpu->slow + machine.dma_frac;
            snes_virt_active = 1;
            snes_virt_ops = 0;
        } else { snes_virt_active = 0; }
        const unsigned op_ = prefetched ? machine.mdma_prefetch : OP8(0);
        if (cpu == &machine.cpu) {
            snes_cur_fetch_master = fetch_length(op_, MF, XF) * 6u;
            snes_cur_bus_master = 0;
        }
        if (machine.s9x_idle_skip && cpu == &machine.cpu) cpu->s9x_cur_op = (uint8_t)op_;
        if (machine.s9x_idle_skip && cpu == &machine.cpu)
            cpu->s9x_op_pc = (uint32_t)k_ << 16 | pc0;
#ifdef SNES_TRACE
        if (cpu == &machine.cpu && !machine.s9x_idle_skip) snes_cur_last_op_master = 6u;
        if (cpu == &machine.cpu && snes_sinks.cpu_timing)
            SNES_SINK(cpu_timing, (uint32_t)k_ << 16 | pc_, op_,
                      6 * (int32_t)(until - budget + machine.dma_stolen - machine.line_start) +
                      (int32_t)cpu->slow, a_, x_, y_, s_);
#endif
        if (prefetched) { machine.mdma_prefetch = machine.mdma_prefetched = 0; mdma_prefetch_interrupt = 0; }
        /* MemSpeed, the operand-fetch unit: snes9x copies the PC block's
         * speed at every S9xSetPCBase, and a same-bank value never moves */
        const uint32_t ms_ = machine.s9x_idle_skip
            ? s9x_memory_speed((uint32_t)k_ << 16 | pc0) : 0;
        int fetch_cost_ = 0;
        if (!cpu->vec_custom) {
            const uint32_t pc24_ = (uint32_t)k_ << 16 | pc_;
            cpu->slow += machine.s9x_idle_skip
                ? ms_
                : snes_speed_extra(pc24_) * (fetch_length(op_, MF, XF) - prefetched);
            fetch_cost_ = snes_settle(cpu);
            budget -= fetch_cost_;
        }
        cpu->cycles = (uint32_t)(until - budget);
        if (machine.s9x_idle_skip && cpu == &machine.cpu) {
            unsigned units = s9x_ms[op_];
            if (op_ == 0x09 || op_ == 0x29 || op_ == 0x49 || op_ == 0x69 ||
                op_ == 0x89 || op_ == 0xA9 || op_ == 0xC9 || op_ == 0xE9)
                units += MF ? 0u : 1u;
            if (op_ == 0xA0 || op_ == 0xA2 || op_ == 0xC0 || op_ == 0xE0)
                units += XF ? 0u : 1u;
            int32_t rest = (int32_t)(units * ms_);
            if (!((op_ & 0x1F) == 0x10 || op_ == 0x80)) rest += (int32_t)s9x_c6[op_] * 6;
            cpu->s9x_rest_clock = rest;
        }
        left = 2;
        switch (op_) {
        /* ---- ORA/AND/EOR/ADC/SBC/LDA/CMP, the A operand ---- */
        /* ORA */
        case 0x09: left = 2 + (MF ? 0 : 1); if (MF) WR_A8(a_ | OP8(1)); else WR_A16(a_ | OP16(1)); pc_ += MF ? 2 : 3; break;
        case 0x05: left = 3 + (MF ? 0 : 1) + DPPEN; if (MF) WR_A8(a_ | rd(A_DP(1))); else WR_A16(a_ | RDW(A_DP(1))); pc_ += 2; break;
        case 0x15: left = 4 + (MF ? 0 : 1) + DPPEN; if (MF) WR_A8(a_ | rd(A_DPX(1))); else WR_A16(a_ | RDW(A_DPX(1))); pc_ += 2; break;
        case 0x0D: left = 4 + (MF ? 0 : 1); if (MF) WR_A8(a_ | rd(A_ABS(1))); else WR_A16(a_ | RD24(A_ABS(1))); pc_ += 3; break;
        case 0x1D: { const unsigned b_ = OP16(1); left = 4 + (MF ? 0 : 1) + CROSS(b_, x_);
            if (MF) WR_A8(a_ | rd(BASE_X(b_, x_))); else WR_A16(a_ | RD24(BASE_X(b_, x_))); pc_ += 3; break; }
        case 0x19: { const unsigned b_ = OP16(1); left = 4 + (MF ? 0 : 1) + CROSS(b_, y_);
            if (MF) WR_A8(a_ | rd(BASE_Y(b_, y_))); else WR_A16(a_ | RD24(BASE_Y(b_, y_))); pc_ += 3; break; }
        case 0x12: left = 5 + (MF ? 0 : 1) + DPPEN; if (MF) WR_A8(a_ | rd(A_INDP(1))); else WR_A16(a_ | RDW(A_INDP(1))); pc_ += 2; break;
        case 0x01: left = 6 + (MF ? 0 : 1) + DPPEN; if (MF) WR_A8(a_ | rd(A_INDPX(1))); else WR_A16(a_ | RDW(A_INDPX(1))); pc_ += 2; break;
        case 0x11: { const unsigned w_ = RDW(A_DP(1)); left = 5 + (MF ? 0 : 1) + DPPEN + CROSS(w_, y_);
            if (CROSS(w_, y_)) VIO();
            if (MF) WR_A8(a_ | rd(A_PTRY(w_))); else WR_A16(a_ | RDW(A_PTRY(w_))); pc_ += 2; break; }
        case 0x07: left = 6 + (MF ? 0 : 1) + DPPEN; if (MF) WR_A8(a_ | rd(A_INDLP(1))); else WR_A16(a_ | RD24(A_INDLP(1))); pc_ += 2; break;
        case 0x17: left = 6 + (MF ? 0 : 1) + DPPEN; if (MF) WR_A8(a_ | rd(A_INDLPY(1))); else WR_A16(a_ | RD24(A_INDLPY(1))); pc_ += 2; break;
        case 0x03: { const uint32_t ea_ = A_SR(1); left = 4 + (MF ? 0 : 1); VIO();
            if (MF) WR_A8(a_ | rd(ea_)); else WR_A16(a_ | RDW(ea_)); pc_ += 2; break; }

        case 0x13: { const uint32_t base_ = (uint32_t)(uint16_t)(s_ + OP8(1)); VIO();
            const unsigned w_ = rd(base_) | rd(WRAP16(base_)) << 8; VIO();
            left = 7 + (MF ? 0 : 1);
            if (MF) WR_A8(a_ | rd(A_PTRY(w_))); else WR_A16(a_ | RDW(A_PTRY(w_))); pc_ += 2; break; }
        /* ---- the long forms: the operand itself is the 24-bit address ---- */
        case 0x0F: left = 5 + (MF ? 0 : 1); if (MF) WR_A8(a_ | rd(A_LONG(1))); else WR_A16(a_ | RD24(A_LONG(1))); pc_ += 4; break;
        case 0x1F: left = 5 + (MF ? 0 : 1); if (MF) WR_A8(a_ | rd(A_LONGX(1))); else WR_A16(a_ | RD24(A_LONGX(1))); pc_ += 4; break;
        case 0x2F: left = 5 + (MF ? 0 : 1); if (MF) WR_A8(a_ & rd(A_LONG(1))); else WR_A16(a_ & RD24(A_LONG(1))); pc_ += 4; break;
        case 0x3F: left = 5 + (MF ? 0 : 1); if (MF) WR_A8(a_ & rd(A_LONGX(1))); else WR_A16(a_ & RD24(A_LONGX(1))); pc_ += 4; break;
        case 0x4F: left = 5 + (MF ? 0 : 1); if (MF) WR_A8(a_ ^ rd(A_LONG(1))); else WR_A16(a_ ^ RD24(A_LONG(1))); pc_ += 4; break;
        case 0x5F: left = 5 + (MF ? 0 : 1); if (MF) WR_A8(a_ ^ rd(A_LONGX(1))); else WR_A16(a_ ^ RD24(A_LONGX(1))); pc_ += 4; break;
        case 0x6F: left = 5 + (MF ? 0 : 1); if (MF) ADC8(rd(A_LONG(1))); else ADC16(RD24(A_LONG(1))); pc_ += 4; break;
        case 0x7F: left = 5 + (MF ? 0 : 1); if (MF) ADC8(rd(A_LONGX(1))); else ADC16(RD24(A_LONGX(1))); pc_ += 4; break;
        case 0xEF: left = 5 + (MF ? 0 : 1); if (MF) SBC8(rd(A_LONG(1))); else SBC16(RD24(A_LONG(1))); pc_ += 4; break;
        case 0xFF: left = 5 + (MF ? 0 : 1); if (MF) SBC8(rd(A_LONGX(1))); else SBC16(RD24(A_LONGX(1))); pc_ += 4; break;
        case 0xCF: left = 5 + (MF ? 0 : 1); if (MF) CMP8(a_, rd(A_LONG(1))); else CMP16(a_, RD24(A_LONG(1))); pc_ += 4; break;
        case 0xDF: left = 5 + (MF ? 0 : 1); if (MF) CMP8(a_, rd(A_LONGX(1))); else CMP16(a_, RD24(A_LONGX(1))); pc_ += 4; break;
        case 0xAF: {
            left = 5 + (MF ? 0 : 1);
            const uint32_t address = A_LONG(1);
            const uint8_t low = direct_read(cpu, address, 4u - prefetched);
            if (MF) WR_A8(low);
            else WR_A16(low | rd((address + 1) & 0xFFFFFFu) << 8);
            pc_ += 4; break;
        }
        case 0xBF: left = 5 + (MF ? 0 : 1); if (MF) WR_A8(rd(A_LONGX(1))); else WR_A16(RD24(A_LONGX(1))); pc_ += 4; break;
        case 0x8F: left = 5 + (MF ? 0 : 1); if (MF) wr(A_LONG(1), (uint8_t)a_); else WR24(A_LONG(1), a_); pc_ += 4; break;
        case 0x9F: left = 5 + (MF ? 0 : 1); if (MF) wr(A_LONGX(1), (uint8_t)a_); else WR24(A_LONGX(1), a_); pc_ += 4; break;
        /* AND */
        case 0x29: left = 2 + (MF ? 0 : 1); if (MF) WR_A8(a_ & OP8(1)); else WR_A16(a_ & OP16(1)); pc_ += MF ? 2 : 3; break;
        case 0x25: left = 3 + (MF ? 0 : 1) + DPPEN; if (MF) WR_A8(a_ & rd(A_DP(1))); else WR_A16(a_ & RDW(A_DP(1))); pc_ += 2; break;
        case 0x35: left = 4 + (MF ? 0 : 1) + DPPEN; if (MF) WR_A8(a_ & rd(A_DPX(1))); else WR_A16(a_ & RDW(A_DPX(1))); pc_ += 2; break;
        case 0x2D: left = 4 + (MF ? 0 : 1); if (MF) WR_A8(a_ & rd(A_ABS(1))); else WR_A16(a_ & RD24(A_ABS(1))); pc_ += 3; break;
        case 0x3D: { const unsigned b_ = OP16(1); left = 4 + (MF ? 0 : 1) + CROSS(b_, x_);
            if (MF) WR_A8(a_ & rd(BASE_X(b_, x_))); else WR_A16(a_ & RD24(BASE_X(b_, x_))); pc_ += 3; break; }
        case 0x39: { const unsigned b_ = OP16(1); left = 4 + (MF ? 0 : 1) + CROSS(b_, y_);
            if (MF) WR_A8(a_ & rd(BASE_Y(b_, y_))); else WR_A16(a_ & RD24(BASE_Y(b_, y_))); pc_ += 3; break; }
        case 0x32: left = 5 + (MF ? 0 : 1) + DPPEN; if (MF) WR_A8(a_ & rd(A_INDP(1))); else WR_A16(a_ & RDW(A_INDP(1))); pc_ += 2; break;
        case 0x21: left = 6 + (MF ? 0 : 1) + DPPEN; if (MF) WR_A8(a_ & rd(A_INDPX(1))); else WR_A16(a_ & RDW(A_INDPX(1))); pc_ += 2; break;
        case 0x31: { const unsigned w_ = RDW(A_DP(1)); left = 5 + (MF ? 0 : 1) + DPPEN + CROSS(w_, y_);
            if (CROSS(w_, y_)) VIO();
            if (MF) WR_A8(a_ & rd(A_PTRY(w_))); else WR_A16(a_ & RDW(A_PTRY(w_))); pc_ += 2; break; }
        case 0x27: left = 6 + (MF ? 0 : 1) + DPPEN; if (MF) WR_A8(a_ & rd(A_INDLP(1))); else WR_A16(a_ & RD24(A_INDLP(1))); pc_ += 2; break;
        case 0x37: left = 6 + (MF ? 0 : 1) + DPPEN; if (MF) WR_A8(a_ & rd(A_INDLPY(1))); else WR_A16(a_ & RD24(A_INDLPY(1))); pc_ += 2; break;
        case 0x23: { const uint32_t ea_ = A_SR(1); left = 4 + (MF ? 0 : 1); VIO();
            if (MF) WR_A8(a_ & rd(ea_)); else WR_A16(a_ & RDW(ea_)); pc_ += 2; break; }

        case 0x33: { const uint32_t base_ = (uint32_t)(uint16_t)(s_ + OP8(1)); VIO();
            const unsigned w_ = rd(base_) | rd(WRAP16(base_)) << 8; VIO();
            left = 7 + (MF ? 0 : 1);
            if (MF) WR_A8(a_ & rd(A_PTRY(w_))); else WR_A16(a_ & RDW(A_PTRY(w_))); pc_ += 2; break; }
        /* EOR */
        case 0x49: left = 2 + (MF ? 0 : 1); if (MF) WR_A8(a_ ^ OP8(1)); else WR_A16(a_ ^ OP16(1)); pc_ += MF ? 2 : 3; break;
        case 0x45: left = 3 + (MF ? 0 : 1) + DPPEN; if (MF) WR_A8(a_ ^ rd(A_DP(1))); else WR_A16(a_ ^ RDW(A_DP(1))); pc_ += 2; break;
        case 0x55: left = 4 + (MF ? 0 : 1) + DPPEN; if (MF) WR_A8(a_ ^ rd(A_DPX(1))); else WR_A16(a_ ^ RDW(A_DPX(1))); pc_ += 2; break;
        case 0x4D: left = 4 + (MF ? 0 : 1); if (MF) WR_A8(a_ ^ rd(A_ABS(1))); else WR_A16(a_ ^ RD24(A_ABS(1))); pc_ += 3; break;
        case 0x5D: { const unsigned b_ = OP16(1); left = 4 + (MF ? 0 : 1) + CROSS(b_, x_);
            if (MF) WR_A8(a_ ^ rd(BASE_X(b_, x_))); else WR_A16(a_ ^ RD24(BASE_X(b_, x_))); pc_ += 3; break; }
        case 0x59: { const unsigned b_ = OP16(1); left = 4 + (MF ? 0 : 1) + CROSS(b_, y_);
            if (MF) WR_A8(a_ ^ rd(BASE_Y(b_, y_))); else WR_A16(a_ ^ RD24(BASE_Y(b_, y_))); pc_ += 3; break; }
        case 0x52: left = 5 + (MF ? 0 : 1) + DPPEN; if (MF) WR_A8(a_ ^ rd(A_INDP(1))); else WR_A16(a_ ^ RDW(A_INDP(1))); pc_ += 2; break;
        case 0x41: left = 6 + (MF ? 0 : 1) + DPPEN; if (MF) WR_A8(a_ ^ rd(A_INDPX(1))); else WR_A16(a_ ^ RDW(A_INDPX(1))); pc_ += 2; break;
        case 0x51: { const unsigned w_ = RDW(A_DP(1)); left = 5 + (MF ? 0 : 1) + DPPEN + CROSS(w_, y_);
            if (CROSS(w_, y_)) VIO();
            if (MF) WR_A8(a_ ^ rd(A_PTRY(w_))); else WR_A16(a_ ^ RDW(A_PTRY(w_))); pc_ += 2; break; }
        case 0x47: left = 6 + (MF ? 0 : 1) + DPPEN; if (MF) WR_A8(a_ ^ rd(A_INDLP(1))); else WR_A16(a_ ^ RD24(A_INDLP(1))); pc_ += 2; break;
        case 0x57: left = 6 + (MF ? 0 : 1) + DPPEN; if (MF) WR_A8(a_ ^ rd(A_INDLPY(1))); else WR_A16(a_ ^ RD24(A_INDLPY(1))); pc_ += 2; break;
        case 0x43: { const uint32_t ea_ = A_SR(1); left = 4 + (MF ? 0 : 1); VIO();
            if (MF) WR_A8(a_ ^ rd(ea_)); else WR_A16(a_ ^ RDW(ea_)); pc_ += 2; break; }

        case 0x53: { const uint32_t base_ = (uint32_t)(uint16_t)(s_ + OP8(1)); VIO();
            const unsigned w_ = rd(base_) | rd(WRAP16(base_)) << 8; VIO();
            left = 7 + (MF ? 0 : 1);
            if (MF) WR_A8(a_ ^ rd(A_PTRY(w_))); else WR_A16(a_ ^ RDW(A_PTRY(w_))); pc_ += 2; break; }
        /* ADC */
        case 0x69: left = 2 + (MF ? 0 : 1); if (MF) ADC8(OP8(1)); else ADC16(OP16(1)); pc_ += MF ? 2 : 3; break;
        case 0x65: left = 3 + (MF ? 0 : 1) + DPPEN; if (MF) ADC8(rd(A_DP(1))); else ADC16(RDW(A_DP(1))); pc_ += 2; break;
        case 0x75: left = 4 + (MF ? 0 : 1) + DPPEN; if (MF) ADC8(rd(A_DPX(1))); else ADC16(RDW(A_DPX(1))); pc_ += 2; break;
        case 0x6D: left = 4 + (MF ? 0 : 1); if (MF) ADC8(rd(A_ABS(1))); else ADC16(RD24(A_ABS(1))); pc_ += 3; break;
        case 0x7D: { const unsigned b_ = OP16(1); left = 4 + (MF ? 0 : 1) + CROSS(b_, x_);
            if (MF) ADC8(rd(BASE_X(b_, x_))); else ADC16(RD24(BASE_X(b_, x_))); pc_ += 3; break; }
        case 0x79: { const unsigned b_ = OP16(1); left = 4 + (MF ? 0 : 1) + CROSS(b_, y_);
            if (MF) ADC8(rd(BASE_Y(b_, y_))); else ADC16(RD24(BASE_Y(b_, y_))); pc_ += 3; break; }
        case 0x72: left = 5 + (MF ? 0 : 1) + DPPEN; if (MF) ADC8(rd(A_INDP(1))); else ADC16(RDW(A_INDP(1))); pc_ += 2; break;
        case 0x61: left = 6 + (MF ? 0 : 1) + DPPEN; if (MF) ADC8(rd(A_INDPX(1))); else ADC16(RDW(A_INDPX(1))); pc_ += 2; break;
        case 0x71: { const unsigned w_ = RDW(A_DP(1)); left = 5 + (MF ? 0 : 1) + DPPEN + CROSS(w_, y_);
            if (CROSS(w_, y_)) VIO();
            if (MF) ADC8(rd(A_PTRY(w_))); else ADC16(RDW(A_PTRY(w_))); pc_ += 2; break; }
        case 0x67: left = 6 + (MF ? 0 : 1) + DPPEN; if (MF) ADC8(rd(A_INDLP(1))); else ADC16(RD24(A_INDLP(1))); pc_ += 2; break;
        case 0x77: left = 6 + (MF ? 0 : 1) + DPPEN; if (MF) ADC8(rd(A_INDLPY(1))); else ADC16(RD24(A_INDLPY(1))); pc_ += 2; break;
        case 0x63: { const uint32_t ea_ = A_SR(1); left = 4 + (MF ? 0 : 1); VIO();
            if (MF) ADC8(rd(ea_)); else ADC16(RDW(ea_)); pc_ += 2; break; }

        case 0x73: { const uint32_t base_ = (uint32_t)(uint16_t)(s_ + OP8(1)); VIO();
            const unsigned w_ = rd(base_) | rd(WRAP16(base_)) << 8; VIO();
            left = 7 + (MF ? 0 : 1);
            if (MF) ADC8(rd(A_PTRY(w_))); else ADC16(RDW(A_PTRY(w_))); pc_ += 2; break; }
        /* SBC */
        case 0xE9: left = 2 + (MF ? 0 : 1); if (MF) SBC8(OP8(1)); else SBC16(OP16(1)); pc_ += MF ? 2 : 3; break;
        case 0xE5: left = 3 + (MF ? 0 : 1) + DPPEN; if (MF) SBC8(rd(A_DP(1))); else SBC16(RDW(A_DP(1))); pc_ += 2; break;
        case 0xF5: left = 4 + (MF ? 0 : 1) + DPPEN; if (MF) SBC8(rd(A_DPX(1))); else SBC16(RDW(A_DPX(1))); pc_ += 2; break;
        case 0xED: left = 4 + (MF ? 0 : 1); if (MF) SBC8(rd(A_ABS(1))); else SBC16(RD24(A_ABS(1))); pc_ += 3; break;
        case 0xFD: { const unsigned b_ = OP16(1); left = 4 + (MF ? 0 : 1) + CROSS(b_, x_);
            if (MF) SBC8(rd(BASE_X(b_, x_))); else SBC16(RD24(BASE_X(b_, x_))); pc_ += 3; break; }
        case 0xF9: { const unsigned b_ = OP16(1); left = 4 + (MF ? 0 : 1) + CROSS(b_, y_);
            if (MF) SBC8(rd(BASE_Y(b_, y_))); else SBC16(RD24(BASE_Y(b_, y_))); pc_ += 3; break; }
        case 0xF2: left = 5 + (MF ? 0 : 1) + DPPEN; if (MF) SBC8(rd(A_INDP(1))); else SBC16(RDW(A_INDP(1))); pc_ += 2; break;
        case 0xE1: left = 6 + (MF ? 0 : 1) + DPPEN; if (MF) SBC8(rd(A_INDPX(1))); else SBC16(RDW(A_INDPX(1))); pc_ += 2; break;
        case 0xF1: { const unsigned w_ = RDW(A_DP(1)); left = 5 + (MF ? 0 : 1) + DPPEN + CROSS(w_, y_);
            if (CROSS(w_, y_)) VIO();
            if (MF) SBC8(rd(A_PTRY(w_))); else SBC16(RDW(A_PTRY(w_))); pc_ += 2; break; }
        case 0xE7: left = 6 + (MF ? 0 : 1) + DPPEN; if (MF) SBC8(rd(A_INDLP(1))); else SBC16(RD24(A_INDLP(1))); pc_ += 2; break;
        case 0xF7: left = 6 + (MF ? 0 : 1) + DPPEN; if (MF) SBC8(rd(A_INDLPY(1))); else SBC16(RD24(A_INDLPY(1))); pc_ += 2; break;
        case 0xE3: { const uint32_t ea_ = A_SR(1); left = 4 + (MF ? 0 : 1); VIO();
            if (MF) SBC8(rd(ea_)); else SBC16(RDW(ea_)); pc_ += 2; break; }

        case 0xF3: { const uint32_t base_ = (uint32_t)(uint16_t)(s_ + OP8(1)); VIO();
            const unsigned w_ = rd(base_) | rd(WRAP16(base_)) << 8; VIO();
            left = 7 + (MF ? 0 : 1);
            if (MF) SBC8(rd(A_PTRY(w_))); else SBC16(RDW(A_PTRY(w_))); pc_ += 2; break; }
        /* CMP */
        case 0xC9: left = 2 + (MF ? 0 : 1); if (MF) CMP8(a_, OP8(1)); else CMP16(a_, OP16(1)); pc_ += MF ? 2 : 3; break;
        case 0xC5: left = 3 + (MF ? 0 : 1) + DPPEN; if (MF) CMP8(a_, rd(A_DP(1))); else CMP16(a_, RDW(A_DP(1))); pc_ += 2; break;
        case 0xD5: left = 4 + (MF ? 0 : 1) + DPPEN; if (MF) CMP8(a_, rd(A_DPX(1))); else CMP16(a_, RDW(A_DPX(1))); pc_ += 2; break;
        case 0xCD: left = 4 + (MF ? 0 : 1); if (MF) CMP8(a_, rd(A_ABS(1))); else CMP16(a_, RD24(A_ABS(1))); pc_ += 3; break;
        case 0xDD: { const unsigned b_ = OP16(1); left = 4 + (MF ? 0 : 1) + CROSS(b_, x_);
            if (MF) CMP8(a_, rd(BASE_X(b_, x_))); else CMP16(a_, RD24(BASE_X(b_, x_))); pc_ += 3; break; }
        case 0xD9: { const unsigned b_ = OP16(1); left = 4 + (MF ? 0 : 1) + CROSS(b_, y_);
            if (MF) CMP8(a_, rd(BASE_Y(b_, y_))); else CMP16(a_, RD24(BASE_Y(b_, y_))); pc_ += 3; break; }
        case 0xD2: left = 5 + (MF ? 0 : 1) + DPPEN; if (MF) CMP8(a_, rd(A_INDP(1))); else CMP16(a_, RDW(A_INDP(1))); pc_ += 2; break;
        case 0xC1: left = 6 + (MF ? 0 : 1) + DPPEN; if (MF) CMP8(a_, rd(A_INDPX(1))); else CMP16(a_, RDW(A_INDPX(1))); pc_ += 2; break;
        case 0xD1: { const unsigned w_ = RDW(A_DP(1)); left = 5 + (MF ? 0 : 1) + DPPEN + CROSS(w_, y_);
            if (CROSS(w_, y_)) VIO();
            if (MF) CMP8(a_, rd(A_PTRY(w_))); else CMP16(a_, RDW(A_PTRY(w_))); pc_ += 2; break; }
        case 0xC7: left = 6 + (MF ? 0 : 1) + DPPEN; if (MF) CMP8(a_, rd(A_INDLP(1))); else CMP16(a_, RD24(A_INDLP(1))); pc_ += 2; break;
        case 0xD7: left = 6 + (MF ? 0 : 1) + DPPEN; if (MF) CMP8(a_, rd(A_INDLPY(1))); else CMP16(a_, RD24(A_INDLPY(1))); pc_ += 2; break;
        case 0xC3: { const uint32_t ea_ = A_SR(1); left = 4 + (MF ? 0 : 1); VIO();
            if (MF) CMP8(a_, rd(ea_)); else CMP16(a_, RDW(ea_)); pc_ += 2; break; }

        case 0xD3: { const uint32_t base_ = (uint32_t)(uint16_t)(s_ + OP8(1)); VIO();
            const unsigned w_ = rd(base_) | rd(WRAP16(base_)) << 8; VIO();
            left = 7 + (MF ? 0 : 1);
            if (MF) CMP8(a_, rd(A_PTRY(w_))); else CMP16(a_, RDW(A_PTRY(w_))); pc_ += 2; break; }
        /* ---- LDA ---- */
        case 0xA9: left = 2 + (MF ? 0 : 1); if (MF) WR_A8(OP8(1)); else WR_A16(OP16(1)); pc_ += MF ? 2 : 3; break;
        case 0xA5: left = 3 + (MF ? 0 : 1) + DPPEN; if (MF) WR_A8(rd(A_DP(1))); else WR_A16(RDW(A_DP(1))); pc_ += 2; break;
        case 0xB5: left = 4 + (MF ? 0 : 1) + DPPEN; if (MF) WR_A8(rd(A_DPX(1))); else WR_A16(RDW(A_DPX(1))); pc_ += 2; break;
        case 0xAD: {
            left = 4 + (MF ? 0 : 1);
            const uint32_t address = A_ABS(1);
            const uint8_t low = direct_read(cpu, address, 3u - prefetched);
            if (MF) WR_A8(low);
            else WR_A16(low | rd((address + 1) & 0xFFFFFFu) << 8);
            pc_ += 3; break;
        }
        case 0xBD: { const unsigned b_ = OP16(1); left = 4 + (MF ? 0 : 1) + CROSS(b_, x_);
            if (MF) WR_A8(rd(BASE_X(b_, x_))); else WR_A16(RD24(BASE_X(b_, x_))); pc_ += 3; break; }
        case 0xB9: { const unsigned b_ = OP16(1); left = 4 + (MF ? 0 : 1) + CROSS(b_, y_);
            if (MF) WR_A8(rd(BASE_Y(b_, y_))); else WR_A16(RD24(BASE_Y(b_, y_))); pc_ += 3; break; }
        case 0xB2: left = 5 + (MF ? 0 : 1) + DPPEN; if (MF) WR_A8(rd(A_INDP(1))); else WR_A16(RDW(A_INDP(1))); pc_ += 2; break;
        case 0xA1: left = 6 + (MF ? 0 : 1) + DPPEN; if (MF) WR_A8(rd(A_INDPX(1))); else WR_A16(RDW(A_INDPX(1))); pc_ += 2; break;
        case 0xB1: { const unsigned w_ = RDW(A_DP(1)); left = 5 + (MF ? 0 : 1) + DPPEN + CROSS(w_, y_);
            if (CROSS(w_, y_)) VIO();
            if (MF) WR_A8(rd(A_PTRY(w_))); else WR_A16(RDW(A_PTRY(w_))); pc_ += 2; break; }
        case 0xA7: left = 6 + (MF ? 0 : 1) + DPPEN; if (MF) WR_A8(rd(A_INDLP(1))); else WR_A16(RD24(A_INDLP(1))); pc_ += 2; break;
        case 0xB7: left = 6 + (MF ? 0 : 1) + DPPEN; if (MF) WR_A8(rd(A_INDLPY(1))); else WR_A16(RD24(A_INDLPY(1))); pc_ += 2; break;
        case 0xA3: { const uint32_t ea_ = A_SR(1); left = 4 + (MF ? 0 : 1); VIO();
            if (MF) WR_A8(rd(ea_)); else WR_A16(RDW(ea_)); pc_ += 2; break; }

        case 0xB3: { const uint32_t base_ = (uint32_t)(uint16_t)(s_ + OP8(1)); VIO();
            const unsigned w_ = rd(base_) | rd(WRAP16(base_)) << 8; VIO();
            left = 7 + (MF ? 0 : 1);
            if (MF) WR_A8(rd(A_PTRY(w_))); else WR_A16(RDW(A_PTRY(w_))); pc_ += 2; break; }
        /* ---- STA ---- */
        case 0x85: left = 3 + (MF ? 0 : 1) + DPPEN; if (MF) wr(A_DP(1), (uint8_t)a_); else WRW(A_DP(1), a_); pc_ += 2; break;
        case 0x95: left = 4 + (MF ? 0 : 1) + DPPEN; if (MF) wr(A_DPX(1), (uint8_t)a_); else WRW(A_DPX(1), a_); pc_ += 2; break;
        case 0x8D: left = 4 + (MF ? 0 : 1); if (MF) wr(A_ABS(1), (uint8_t)a_); else WR24(A_ABS(1), a_); pc_ += 3; break;
        case 0x9D: left = 5 + (MF ? 0 : 1); if (MF) wr(W_ABSX(1), (uint8_t)a_); else WR24(W_ABSX(1), a_); pc_ += 3; break;
        case 0x99: left = 5 + (MF ? 0 : 1); if (MF) wr(W_ABSY(1), (uint8_t)a_); else WR24(W_ABSY(1), a_); pc_ += 3; break;
        case 0x92: left = 5 + (MF ? 0 : 1) + DPPEN; if (MF) wr(A_INDP(1), (uint8_t)a_); else WRW(A_INDP(1), a_); pc_ += 2; break;
        case 0x81: left = 6 + (MF ? 0 : 1) + DPPEN; if (MF) wr(A_INDPX(1), (uint8_t)a_); else WRW(A_INDPX(1), a_); pc_ += 2; break;
        case 0x91: left = 6 + (MF ? 0 : 1) + DPPEN; if (MF) wr(A_INDPY(1), (uint8_t)a_); else WRW(A_INDPY(1), a_); pc_ += 2; break;
        case 0x87: left = 6 + (MF ? 0 : 1) + DPPEN; if (MF) wr(A_INDLP(1), (uint8_t)a_); else WR24(A_INDLP(1), a_); pc_ += 2; break;
        case 0x97: left = 6 + (MF ? 0 : 1) + DPPEN; if (MF) wr(A_INDLPY(1), (uint8_t)a_); else WR24(A_INDLPY(1), a_); pc_ += 2; break;
        case 0x83: { const uint32_t ea_ = A_SR(1); left = 4 + (MF ? 0 : 1); VIO();
            if (MF) wr(ea_, (uint8_t)a_); else WRW(ea_, a_); pc_ += 2; break; }
        case 0x93: { const uint32_t ea_ = A_SRIY(1); left = 7 + (MF ? 0 : 1);
            if (MF) wr(ea_, (uint8_t)a_); else WRW(ea_, a_); pc_ += 2; break; }
        /* ---- LDX/LDY/STX/STY/CPX/CPY ---- */
        case 0xA2: left = 2 + (XF ? 0 : 1); WR_X(XF ? OP8(1) : OP16(1)); pc_ += XF ? 2 : 3; break;
        case 0xA6: left = 3 + (XF ? 0 : 1) + DPPEN; WR_X(XF ? rd(A_DP(1)) : RDW(A_DP(1))); pc_ += 2; break;
        case 0xB6: left = 4 + (XF ? 0 : 1) + DPPEN; WR_X(XF ? rd(A_DPY(1)) : RDW(A_DPY(1))); pc_ += 2; break;
        case 0xAE: left = 4 + (XF ? 0 : 1); WR_X(XF ? rd(A_ABS(1)) : RD24(A_ABS(1))); pc_ += 3; break;
        case 0xBE: { const unsigned b_ = OP16(1); left = 4 + (XF ? 0 : 1) + CROSS(b_, y_);
            WR_X(XF ? rd(BASE_Y(b_, y_)) : RD24(BASE_Y(b_, y_))); pc_ += 3; break; }
        case 0xA0: left = 2 + (XF ? 0 : 1); WR_Y(XF ? OP8(1) : OP16(1)); pc_ += XF ? 2 : 3; break;
        case 0xA4: left = 3 + (XF ? 0 : 1) + DPPEN; WR_Y(XF ? rd(A_DP(1)) : RDW(A_DP(1))); pc_ += 2; break;
        case 0xB4: left = 4 + (XF ? 0 : 1) + DPPEN; WR_Y(XF ? rd(A_DPX(1)) : RDW(A_DPX(1))); pc_ += 2; break;
        case 0xAC: left = 4 + (XF ? 0 : 1); WR_Y(XF ? rd(A_ABS(1)) : RD24(A_ABS(1))); pc_ += 3; break;
        case 0xBC: { const unsigned b_ = OP16(1); left = 4 + (XF ? 0 : 1) + CROSS(b_, x_);
            WR_Y(XF ? rd(BASE_X(b_, x_)) : RD24(BASE_X(b_, x_))); pc_ += 3; break; }
        case 0x86: left = 3 + (XF ? 0 : 1) + DPPEN; if (XF) wr(A_DP(1), (uint8_t)x_); else WRW(A_DP(1), x_); pc_ += 2; break;
        case 0x96: left = 4 + (XF ? 0 : 1) + DPPEN; if (XF) wr(A_DPY(1), (uint8_t)x_); else WRW(A_DPY(1), x_); pc_ += 2; break;
        case 0x8E: left = 4 + (XF ? 0 : 1); if (XF) wr(A_ABS(1), (uint8_t)x_); else WR24(A_ABS(1), x_); pc_ += 3; break;
        case 0x84: left = 3 + (XF ? 0 : 1) + DPPEN; if (XF) wr(A_DP(1), (uint8_t)y_); else WRW(A_DP(1), y_); pc_ += 2; break;
        case 0x94: left = 4 + (XF ? 0 : 1) + DPPEN; if (XF) wr(A_DPX(1), (uint8_t)y_); else WRW(A_DPX(1), y_); pc_ += 2; break;
        case 0x8C: left = 4 + (XF ? 0 : 1); if (XF) wr(A_ABS(1), (uint8_t)y_); else WR24(A_ABS(1), y_); pc_ += 3; break;
        case 0xE0: left = 2 + (XF ? 0 : 1); if (XF) CMP8(x_, OP8(1)); else CMP16(x_, OP16(1)); pc_ += XF ? 2 : 3; break;
        case 0xE4: left = 3 + (XF ? 0 : 1) + DPPEN; if (XF) CMP8(x_, rd(A_DP(1))); else CMP16(x_, RDW(A_DP(1))); pc_ += 2; break;
        case 0xEC: left = 4 + (XF ? 0 : 1); if (XF) CMP8(x_, rd(A_ABS(1))); else CMP16(x_, RD24(A_ABS(1))); pc_ += 3; break;
        case 0xC0: left = 2 + (XF ? 0 : 1); if (XF) CMP8(y_, OP8(1)); else CMP16(y_, OP16(1)); pc_ += XF ? 2 : 3; break;
        case 0xC4: left = 3 + (XF ? 0 : 1) + DPPEN; if (XF) CMP8(y_, rd(A_DP(1))); else CMP16(y_, RDW(A_DP(1))); pc_ += 2; break;
        case 0xCC: left = 4 + (XF ? 0 : 1); if (XF) CMP8(y_, rd(A_ABS(1))); else CMP16(y_, RD24(A_ABS(1))); pc_ += 3; break;
        /* ---- STZ ---- */
        case 0x64: left = 3 + (MF ? 0 : 1) + DPPEN; if (MF) wr(A_DP(1), 0); else WRW(A_DP(1), 0); pc_ += 2; break;
        case 0x74: left = 4 + (MF ? 0 : 1) + DPPEN; if (MF) wr(A_DPX(1), 0); else WRW(A_DPX(1), 0); pc_ += 2; break;
        case 0x9C: left = 4 + (MF ? 0 : 1); if (MF) wr(A_ABS(1), 0); else WR24(A_ABS(1), 0); pc_ += 3; break;
        case 0x9E: left = 5 + (MF ? 0 : 1); if (MF) wr(W_ABSX(1), 0); else WR24(W_ABSX(1), 0); pc_ += 3; break;
        /* ---- BIT ---- */
        case 0x89: { const unsigned m_ = MF ? OP8(1) : OP16(1); left = 2 + (MF ? 0 : 1);
            p_ = (uint8_t)((p_ & ~SNES_P_Z) | ((a_ & m_) ? 0 : SNES_P_Z)); pc_ += MF ? 2 : 3; break; }
        case 0x24: left = 3 + (MF ? 0 : 1) + DPPEN; BITW(MF ? rd(A_DP(1)) : RDW(A_DP(1)), !MF); pc_ += 2; break;
        case 0x34: left = 4 + (MF ? 0 : 1) + DPPEN; BITW(MF ? rd(A_DPX(1)) : RDW(A_DPX(1)), !MF); pc_ += 2; break;
        case 0x2C: left = 4 + (MF ? 0 : 1); BITW(MF ? rd(A_ABS(1)) : RD24(A_ABS(1)), !MF); pc_ += 3; break;
        case 0x3C: { const unsigned b_ = OP16(1); left = 4 + (MF ? 0 : 1) + CROSS(b_, x_);
            BITW(MF ? rd(BASE_X(b_, x_)) : RD24(BASE_X(b_, x_)), !MF); pc_ += 3; break; }
        /* ---- shifts and RMW, in memory ---- */
        case 0x06: { const uint32_t e_ = A_DP(1); left = 5 + RMW_WIDTH_CYCLES + DPPEN;
            if (MF) { const uint8_t r_ = ASL8(rd(e_)); VIO(); wr(e_, r_); set_zn8(r_); }
            else { const uint16_t r_ = ASL16(RDW(e_)); VIO(); RMW_WRW(e_, r_); set_zn16(r_); } pc_ += 2; break; }
        case 0x16: { const uint32_t addr = A_DPX(1); left = 6 + RMW_WIDTH_CYCLES + DPPEN;
            if (MF) { const uint8_t r_ = ASL8(rd(addr)); VIO(); wr(addr, r_); set_zn8(r_); }
            else { const uint16_t r_ = ASL16(RDW(addr)); VIO(); RMW_WRW(addr, r_); set_zn16(r_); } pc_ += 2; break; }
        case 0x0E: { const uint32_t e_ = A_ABS(1); left = 6 + RMW_WIDTH_CYCLES;
            if (MF) { const uint8_t r_ = ASL8(rd(e_)); VIO(); wr(e_, r_); set_zn8(r_); }
            else { const uint16_t r_ = ASL16(RD24(e_)); VIO(); RMW_WR24(e_, r_); set_zn16(r_); } pc_ += 3; break; }
        case 0x1E: { const uint32_t e_ = A_ABSX(1); VIO(); left = 7 + RMW_WIDTH_CYCLES;
            if (MF) { const uint8_t r_ = ASL8(rd(e_)); VIO(); wr(e_, r_); set_zn8(r_); }
            else { const uint16_t r_ = ASL16(RD24(e_)); VIO(); RMW_WR24(e_, r_); set_zn16(r_); } pc_ += 3; break; }
        case 0x46: { const uint32_t e_ = A_DP(1); left = 5 + RMW_WIDTH_CYCLES + DPPEN;
            if (MF) { const uint8_t r_ = LSR8(rd(e_)); VIO(); wr(e_, r_); set_zn8(r_); }
            else { const uint16_t r_ = LSR16(RDW(e_)); VIO(); RMW_WRW(e_, r_); set_zn16(r_); } pc_ += 2; break; }
        case 0x56: { const uint32_t addr = A_DPX(1); left = 6 + RMW_WIDTH_CYCLES + DPPEN;
            if (MF) { const uint8_t r_ = LSR8(rd(addr)); VIO(); wr(addr, r_); set_zn8(r_); }
            else { const uint16_t r_ = LSR16(RDW(addr)); VIO(); RMW_WRW(addr, r_); set_zn16(r_); } pc_ += 2; break; }
        case 0x4E: { const uint32_t e_ = A_ABS(1); left = 6 + RMW_WIDTH_CYCLES;
            if (MF) { const uint8_t r_ = LSR8(rd(e_)); VIO(); wr(e_, r_); set_zn8(r_); }
            else { const uint16_t r_ = LSR16(RD24(e_)); VIO(); RMW_WR24(e_, r_); set_zn16(r_); } pc_ += 3; break; }
        case 0x5E: { const uint32_t e_ = A_ABSX(1); VIO(); left = 7 + RMW_WIDTH_CYCLES;
            if (MF) { const uint8_t r_ = LSR8(rd(e_)); VIO(); wr(e_, r_); set_zn8(r_); }
            else { const uint16_t r_ = LSR16(RD24(e_)); VIO(); RMW_WR24(e_, r_); set_zn16(r_); } pc_ += 3; break; }
        case 0x26: { const uint32_t e_ = A_DP(1); left = 5 + RMW_WIDTH_CYCLES + DPPEN;
            if (MF) { const uint8_t r_ = ROL8(rd(e_)); VIO(); wr(e_, r_); set_zn8(r_); }
            else { const uint16_t r_ = ROL16(RDW(e_)); VIO(); RMW_WRW(e_, r_); set_zn16(r_); } pc_ += 2; break; }
        case 0x36: { const uint32_t addr = A_DPX(1); left = 6 + RMW_WIDTH_CYCLES + DPPEN;
            if (MF) { const uint8_t r_ = ROL8(rd(addr)); VIO(); wr(addr, r_); set_zn8(r_); }
            else { const uint16_t r_ = ROL16(RDW(addr)); VIO(); RMW_WRW(addr, r_); set_zn16(r_); } pc_ += 2; break; }
        case 0x2E: { const uint32_t e_ = A_ABS(1); left = 6 + RMW_WIDTH_CYCLES;
            if (MF) { const uint8_t r_ = ROL8(rd(e_)); VIO(); wr(e_, r_); set_zn8(r_); }
            else { const uint16_t r_ = ROL16(RD24(e_)); VIO(); RMW_WR24(e_, r_); set_zn16(r_); } pc_ += 3; break; }
        case 0x3E: { const uint32_t e_ = A_ABSX(1); VIO(); left = 7 + RMW_WIDTH_CYCLES;
            if (MF) { const uint8_t r_ = ROL8(rd(e_)); VIO(); wr(e_, r_); set_zn8(r_); }
            else { const uint16_t r_ = ROL16(RD24(e_)); VIO(); RMW_WR24(e_, r_); set_zn16(r_); } pc_ += 3; break; }
        case 0x66: { const uint32_t e_ = A_DP(1); left = 5 + RMW_WIDTH_CYCLES + DPPEN;
            if (MF) { const uint8_t r_ = ROR8(rd(e_)); VIO(); wr(e_, r_); set_zn8(r_); }
            else { const uint16_t r_ = ROR16(RDW(e_)); VIO(); RMW_WRW(e_, r_); set_zn16(r_); } pc_ += 2; break; }
        case 0x76: { const uint32_t addr = A_DPX(1); left = 6 + RMW_WIDTH_CYCLES + DPPEN;
            if (MF) { const uint8_t r_ = ROR8(rd(addr)); VIO(); wr(addr, r_); set_zn8(r_); }
            else { const uint16_t r_ = ROR16(RDW(addr)); VIO(); RMW_WRW(addr, r_); set_zn16(r_); } pc_ += 2; break; }
        case 0x6E: { const uint32_t e_ = A_ABS(1); left = 6 + RMW_WIDTH_CYCLES;
            if (MF) { const uint8_t r_ = ROR8(rd(e_)); VIO(); wr(e_, r_); set_zn8(r_); }
            else { const uint16_t r_ = ROR16(RD24(e_)); VIO(); RMW_WR24(e_, r_); set_zn16(r_); } pc_ += 3; break; }
        case 0x7E: { const uint32_t e_ = A_ABSX(1); VIO(); left = 7 + RMW_WIDTH_CYCLES;
            if (MF) { const uint8_t r_ = ROR8(rd(e_)); VIO(); wr(e_, r_); set_zn8(r_); }
            else { const uint16_t r_ = ROR16(RD24(e_)); VIO(); RMW_WR24(e_, r_); set_zn16(r_); } pc_ += 3; break; }
        /* INC/DEC drop the wait mark (cpumacro.h INC8/DEC8/A_INC8...) */
        #define CLEAR_WAIT() do { if (machine.s9x_idle_skip) machine.cpu_wait_addr = 0; } while (0)
        case 0xE6: { const uint32_t e_ = A_DP(1); left = 5 + RMW_WIDTH_CYCLES + DPPEN; CLEAR_WAIT();
            if (MF) { const uint8_t r_ = (uint8_t)(rd(e_) + 1); VIO(); wr(e_, r_); set_zn8(r_); }
            else { const uint16_t r_ = (uint16_t)(RDW(e_) + 1); VIO(); RMW_WRW(e_, r_); set_zn16(r_); } pc_ += 2; break; }
        case 0xF6: { const uint32_t addr = A_DPX(1); left = 6 + RMW_WIDTH_CYCLES + DPPEN; CLEAR_WAIT();
            if (MF) { const uint8_t r_ = (uint8_t)(rd(addr) + 1); VIO(); wr(addr, r_); set_zn8(r_); }
            else { const uint16_t r_ = (uint16_t)(RDW(addr) + 1); VIO(); RMW_WRW(addr, r_); set_zn16(r_); } pc_ += 2; break; }
        case 0xEE: { const uint32_t e_ = A_ABS(1); left = 6 + RMW_WIDTH_CYCLES; CLEAR_WAIT();
            if (MF) { const uint8_t r_ = (uint8_t)(rd(e_) + 1); VIO(); wr(e_, r_); set_zn8(r_); }
            else { const uint16_t r_ = (uint16_t)(RD24(e_) + 1); VIO(); RMW_WR24(e_, r_); set_zn16(r_); } pc_ += 3; break; }
        case 0xFE: { const uint32_t e_ = A_ABSX(1); VIO(); left = 7 + RMW_WIDTH_CYCLES; CLEAR_WAIT();
            if (MF) { const uint8_t r_ = (uint8_t)(rd(e_) + 1); VIO(); wr(e_, r_); set_zn8(r_); }
            else { const uint16_t r_ = (uint16_t)(RD24(e_) + 1); VIO(); RMW_WR24(e_, r_); set_zn16(r_); } pc_ += 3; break; }
        case 0xC6: { const uint32_t e_ = A_DP(1); left = 5 + RMW_WIDTH_CYCLES + DPPEN; CLEAR_WAIT();
            if (MF) { const uint8_t r_ = (uint8_t)(rd(e_) - 1); VIO(); wr(e_, r_); set_zn8(r_); }
            else { const uint16_t r_ = (uint16_t)(RDW(e_) - 1); VIO(); RMW_WRW(e_, r_); set_zn16(r_); } pc_ += 2; break; }
        case 0xD6: { const uint32_t addr = A_DPX(1); left = 6 + RMW_WIDTH_CYCLES + DPPEN; CLEAR_WAIT();
            if (MF) { const uint8_t r_ = (uint8_t)(rd(addr) - 1); VIO(); wr(addr, r_); set_zn8(r_); }
            else { const uint16_t r_ = (uint16_t)(RDW(addr) - 1); VIO(); RMW_WRW(addr, r_); set_zn16(r_); } pc_ += 2; break; }
        case 0xCE: { const uint32_t e_ = A_ABS(1); left = 6 + RMW_WIDTH_CYCLES; CLEAR_WAIT();
            if (MF) { const uint8_t r_ = (uint8_t)(rd(e_) - 1); VIO(); wr(e_, r_); set_zn8(r_); }
            else { const uint16_t r_ = (uint16_t)(RD24(e_) - 1); VIO(); RMW_WR24(e_, r_); set_zn16(r_); } pc_ += 3; break; }
        case 0xDE: { const uint32_t e_ = A_ABSX(1); VIO(); left = 7 + RMW_WIDTH_CYCLES; CLEAR_WAIT();
            if (MF) { const uint8_t r_ = (uint8_t)(rd(e_) - 1); VIO(); wr(e_, r_); set_zn8(r_); }
            else { const uint16_t r_ = (uint16_t)(RD24(e_) - 1); VIO(); RMW_WR24(e_, r_); set_zn16(r_); } pc_ += 3; break; }
        /* TSB/TRB */
        case 0x04: { const uint32_t e_ = A_DP(1); left = 5 + RMW_WIDTH_CYCLES + DPPEN;
            if (MF) { const uint8_t m_ = rd(e_); p_ = (uint8_t)((p_ & ~(SNES_P_Z)) | ((m_ & a_) ? 0 : SNES_P_Z));
                VIO(); wr(e_, (uint8_t)(m_ | (uint8_t)a_)); }
            else { const uint16_t m_ = RDW(e_); p_ = (uint8_t)((p_ & ~(SNES_P_Z)) | ((m_ & a_) ? 0 : SNES_P_Z));
                VIO(); RMW_WRW(e_, (uint16_t)(m_ | a_)); } pc_ += 2; break; }
        case 0x0C: { const uint32_t e_ = A_ABS(1); left = 6 + RMW_WIDTH_CYCLES;
            if (MF) { const uint8_t m_ = rd(e_); p_ = (uint8_t)((p_ & ~(SNES_P_Z)) | ((m_ & a_) ? 0 : SNES_P_Z));
                VIO(); wr(e_, (uint8_t)(m_ | (uint8_t)a_)); }
            else { const uint16_t m_ = RD24(e_); p_ = (uint8_t)((p_ & ~(SNES_P_Z)) | ((m_ & a_) ? 0 : SNES_P_Z));
                VIO(); RMW_WR24(e_, (uint16_t)(m_ | a_)); } pc_ += 3; break; }
        case 0x14: { const uint32_t e_ = A_DP(1); left = 5 + RMW_WIDTH_CYCLES + DPPEN;
            if (MF) { const uint8_t m_ = rd(e_); p_ = (uint8_t)((p_ & ~(SNES_P_Z)) | ((m_ & a_) ? 0 : SNES_P_Z));
                VIO(); wr(e_, (uint8_t)(m_ & (uint8_t)~a_)); }
            else { const uint16_t m_ = RDW(e_); p_ = (uint8_t)((p_ & ~(SNES_P_Z)) | ((m_ & a_) ? 0 : SNES_P_Z));
                VIO(); RMW_WRW(e_, (uint16_t)(m_ & (uint16_t)~a_)); } pc_ += 2; break; }
        case 0x1C: { const uint32_t e_ = A_ABS(1); left = 6 + RMW_WIDTH_CYCLES;
            if (MF) { const uint8_t m_ = rd(e_); p_ = (uint8_t)((p_ & ~(SNES_P_Z)) | ((m_ & a_) ? 0 : SNES_P_Z));
                VIO(); wr(e_, (uint8_t)(m_ & (uint8_t)~a_)); }
            else { const uint16_t m_ = RD24(e_); p_ = (uint8_t)((p_ & ~(SNES_P_Z)) | ((m_ & a_) ? 0 : SNES_P_Z));
                VIO(); RMW_WR24(e_, (uint16_t)(m_ & (uint16_t)~a_)); } pc_ += 3; break; }
        /* ---- the accumulator's own shifts, INC/DEC A ---- */
        case 0x0A: left = 2 + (machine.s9x_idle_skip && !MF); if (MF) { const uint8_t r_ = ASL8(a_); a_ = (a_ & 0xFF00u) | r_; set_zn8(r_); }
            else { a_ = ASL16(a_); set_zn16(a_); } break;
        case 0x4A: left = 2 + (machine.s9x_idle_skip && !MF); if (MF) { const uint8_t r_ = LSR8(a_); a_ = (a_ & 0xFF00u) | r_; set_zn8(r_); }
            else { a_ = LSR16(a_); set_zn16(a_); } break;
        case 0x2A: left = 2 + (machine.s9x_idle_skip && !MF); if (MF) { const uint8_t r_ = ROL8(a_); a_ = (a_ & 0xFF00u) | r_; set_zn8(r_); }
            else { a_ = ROL16(a_); set_zn16(a_); } break;
        case 0x6A: left = 2 + (machine.s9x_idle_skip && !MF); if (MF) { const uint8_t r_ = ROR8(a_); a_ = (a_ & 0xFF00u) | r_; set_zn8(r_); }
            else { a_ = ROR16(a_); set_zn16(a_); } break;
        case 0x1A: left = 2 + (machine.s9x_idle_skip && !MF); CLEAR_WAIT(); if (MF) WR_A8((uint8_t)(a_ + 1)); else WR_A16((uint16_t)(a_ + 1)); break;
        case 0x3A: left = 2 + (machine.s9x_idle_skip && !MF); CLEAR_WAIT(); if (MF) WR_A8((uint8_t)(a_ - 1)); else WR_A16((uint16_t)(a_ - 1)); break;
        case 0xE8: left = 2; CLEAR_WAIT(); if (XF) { x_ = (uint16_t)((x_ + 1) & 0xFF); set_zn8((uint8_t)x_); }
            else { x_++; set_zn16(x_); } break;
        case 0xCA: left = 2; CLEAR_WAIT(); if (XF) { x_ = (uint16_t)((x_ - 1) & 0xFF); set_zn8((uint8_t)x_); }
            else { x_--; set_zn16(x_); } break;
        case 0xC8: left = 2; CLEAR_WAIT(); if (XF) { y_ = (uint16_t)((y_ + 1) & 0xFF); set_zn8((uint8_t)y_); }
            else { y_++; set_zn16(y_); } break;
        case 0x88: left = 2; CLEAR_WAIT(); if (XF) { y_ = (uint16_t)((y_ - 1) & 0xFF); set_zn8((uint8_t)y_); }
            else { y_--; set_zn16(y_); } break;
        #undef CLEAR_WAIT
        /* ---- transfers, XBA ---- */
        /* the index width alone: an 8-bit A still hands over B */
        case 0xAA: left = 2; WR_X(a_); break;
        case 0xA8: left = 2; WR_Y(a_); break;
        case 0x8A: left = 2; if (MF) WR_A8(x_); else { a_ = x_; set_zn16(a_); } break;
        case 0x98: left = 2; if (MF) WR_A8(y_); else { a_ = y_; set_zn16(a_); } break;
        case 0xBA: left = 2; WR_X(s_); break;
        case 0x9A: left = 2; s_ = XF ? (uint16_t)((s_ & 0xFF00u) | (x_ & 0xFF)) : x_;
            if (e_) s_ = (uint16_t)(0x0100u | (s_ & 0xFF)); break;
        case 0x5B: left = 2; d_ = a_; set_zn16(d_); break;                       /* TCD */
        case 0x7B: left = 2; a_ = d_; set_zn16(a_); break;                       /* TDC */
        case 0x1B: left = 2; s_ = a_; if (e_) s_ = (uint16_t)(0x0100u | (s_ & 0xFF)); break; /* TCS */
        case 0x3B: left = 2; a_ = s_; set_zn16(a_); break;                       /* TSC */
        case 0x9B: left = 2; WR_Y(x_); break; /* TXY */
        case 0xBB: left = 2; WR_X(y_); break; /* TYX */
        case 0xEB: left = 3; a_ = (uint16_t)((a_ >> 8) | (a_ << 8)); set_zn8((uint8_t)a_); break; /* XBA */
        /* ---- flags ---- */
        case 0x18: left = 2; p_ &= (uint8_t)~SNES_P_C; break;
        case 0x38: left = 2; p_ |= SNES_P_C; break;
        case 0x58: left = 2; p_ &= (uint8_t)~SNES_P_I; break;
        case 0x78: left = 2; p_ |= SNES_P_I; break;
        case 0xB8: left = 2; p_ &= (uint8_t)~SNES_P_V; break;
        case 0xD8: left = 2; p_ &= (uint8_t)~SNES_P_D; break;
        case 0xF8: left = 2; p_ |= SNES_P_D; break;
        case 0xC2: { const uint8_t m_ = OP8(1); left = 3; pc_ += 2; /* REP */
            p_ &= (uint8_t)~m_; if (e_) p_ |= SNES_P_M | SNES_P_X; break; }
        case 0xE2: { const uint8_t m_ = OP8(1); left = 3; pc_ += 2; /* SEP */
            p_ |= m_; if (e_) p_ |= SNES_P_M | SNES_P_X;
            if (m_ & SNES_P_X) { x_ &= 0xFF; y_ &= 0xFF; } break; }
        case 0xFB: { const unsigned c_ = p_ & SNES_P_C; left = 2; /* XCE */
            p_ = (uint8_t)((p_ & ~SNES_P_C) | (e_ ? SNES_P_C : 0));
            e_ = c_ ? 1 : 0;
            if (e_) { p_ |= SNES_P_M | SNES_P_X; x_ &= 0xFF; y_ &= 0xFF;
                s_ = (uint16_t)(0x0100u | (s_ & 0xFF)); }
            break; }
        case 0xEA: break; /* NOP */
        case 0x42: (void)OP8(1); pc_ += 2; break; /* WDM: the reserved byte, a two-byte NOP */
        /* ---- stack ---- */
        case 0x48: left = 3 + (MF ? 0 : 1); VIO(); if (MF) PUSH((uint8_t)a_); else { PUSH((uint8_t)(a_ >> 8)); PUSH((uint8_t)a_); } break;
        case 0xDA: left = 3 + (XF ? 0 : 1); VIO(); if (XF) PUSH((uint8_t)x_); else PUSH16(x_); break;
        case 0x5A: left = 3 + (XF ? 0 : 1); VIO(); if (XF) PUSH((uint8_t)y_); else PUSH16(y_); break;
        case 0x08: left = 3; VIO(); PUSH(p_); break; /* PHP: the register as it is — in the
            emulation mode its M and X bits stand in for the pushed 1s */
        case 0x8B: left = 3; VIO(); PUSH(dbr_); break;  /* PHB */
        case 0x0B: left = 4; VIO(); PUSH((uint8_t)(d_ >> 8)); PUSH((uint8_t)d_); break; /* PHD */
        case 0x4B: left = 3; VIO(); PUSH(k_); break;    /* PHK */
        case 0x68: left = 4 + (MF ? 0 : 1); VIO(); VIO(); if (MF) WR_A8(POP());
            else { const unsigned w_ = POP16(); a_ = (uint16_t)w_; set_zn16(a_); } break; /* PLA */
        case 0xFA: left = 4 + (XF ? 0 : 1); VIO(); VIO(); if (XF) WR_X(POP()); else { x_ = (uint16_t)POP16(); set_zn16(x_); } break; /* PLX */
        case 0x7A: left = 4 + (XF ? 0 : 1); VIO(); VIO(); if (XF) WR_Y(POP()); else { y_ = (uint16_t)POP16(); set_zn16(y_); } break; /* PLY */
        case 0x28: { VIO(); VIO(); const uint8_t v_ = POP(); left = 4; p_ = e_ ? (uint8_t)(v_ | 0x30u) : v_; /* PLP */
            if (XF) { x_ &= 0xFF; y_ &= 0xFF; } break; }
        case 0xAB: VIO(); VIO(); left = 4; dbr_ = POP(); set_zn8((uint8_t)dbr_); break; /* PLB */
        case 0x2B: VIO(); VIO(); left = 5; d_ = (uint16_t)POP16(); set_zn16(d_); break; /* PLD */
        case 0xF4: left = 5; PUSH16(OP16(1)); pc_ += 3; break; /* PEA */
        case 0xD4: left = 6 + DPPEN; { const uint32_t q_ = A_DP(1); PUSH16(rd(q_) | rd(WRAP16(q_)) << 8); } pc_ += 2; break; /* PEI */
        case 0x62: left = 6; { const unsigned t_ = OP16(1); VIO(); PUSH16((uint16_t)(pc_ + 3 + (int16_t)t_)); } pc_ += 3; break; /* PER */
        /* ---- jumps, calls, returns ---- */
        case 0x4C: pc_ = (uint16_t)OP16(1); left = 3; pc_set = 1; break;
        case 0x6C: { const uint16_t ptr_ = (uint16_t)OP16(1); /* the pointer in bank 0, the 6502's page-wrap bug kept */
            pc_ = (uint16_t)(rd(ptr_) |
                             rd((uint16_t)((ptr_ & 0xFF00u) | ((ptr_ + 1) & 0xFFu))) << 8);
            left = 5; pc_set = 1; SNES_DYN_HOOK((uint32_t)k_ << 16 | pc_); break; }
        case 0x7C: { const uint16_t ptr_ = (uint16_t)(OP16(1) + (XF ? (x_ & 0xFF) : x_));
            VIO();
            pc_ = (uint16_t)(rd((uint32_t)k_ << 16 | ptr_) |
                             rd((uint32_t)k_ << 16 | (uint16_t)(ptr_ + 1)) << 8);
            left = 6; pc_set = 1; SNES_DYN_HOOK((uint32_t)k_ << 16 | pc_); break; }
        case 0xDC: { const uint16_t ptr_ = (uint16_t)OP16(1);
            const unsigned lo_ = rd(ptr_),
                           hi_ = rd((uint16_t)(ptr_ + 1));
            k_ = rd((uint16_t)(ptr_ + 2));
            pc_ = (uint16_t)(lo_ | hi_ << 8); /* JMP [abs], the pointer in bank 0 */
            left = 6; pc_set = 1; SNES_DYN_HOOK((uint32_t)k_ << 16 | pc_); break; }
        case 0x5C: { const uint32_t dest_ = OP24(1); k_ = (uint8_t)(dest_ >> 16); pc_ = (uint16_t)dest_; /* JML */
            left = 4; pc_set = 1; SNES_DYN_HOOK((uint32_t)k_ << 16 | pc_); break; }
        case 0x20: { const unsigned lo_ = OP8(1); const unsigned hi_ = OP8(2); VIO();
            PUSH((uint8_t)((pc_ + 2) >> 8)); PUSH((uint8_t)(pc_ + 2));
            pc_ = (uint16_t)(lo_ | hi_ << 8); left = 6; pc_set = 1; break; }
        case 0xFC: {
            const unsigned alo_ = OP8(1);
            PUSH((uint8_t)((pc_ + 2) >> 8));
            PUSH((uint8_t)(pc_ + 2));
            const unsigned ahi_ = OP8(2);
            VIO();
            const uint16_t ptr_ = (uint16_t)((alo_ | ahi_ << 8) + (XF ? (x_ & 0xFF) : x_));
            const unsigned lo_ = rd((uint32_t)k_ << 16 | ptr_);
            pc_ = (uint16_t)(lo_ | rd((uint32_t)k_ << 16 | (uint16_t)(ptr_ + 1)) << 8);
            left = 8; pc_set = 1; SNES_DYN_HOOK((uint32_t)k_ << 16 | pc_); break; }
        case 0x22: { const unsigned dlo_ = OP8(1); const unsigned dhi_ = OP8(2); /* JSL */
            PUSH(k_); VIO(); const unsigned dbk_ = OP8(3);
            PUSH((uint8_t)((pc_ + 3) >> 8)); PUSH((uint8_t)(pc_ + 3));
            k_ = (uint8_t)dbk_; pc_ = (uint16_t)(dlo_ | dhi_ << 8); left = 8; pc_set = 1; break; }
        case 0x60: { VIO(); VIO(); const unsigned w_ = POP16(); VIO();
            pc_ = (uint16_t)(w_ + 1); left = 6; pc_set = 1;
            SNES_DYN_HOOK((uint32_t)k_ << 16 | pc_); break; } /* RTS */
        case 0x6B: { VIO(); VIO(); const unsigned w_ = POP16(); k_ = POP();
            pc_ = (uint16_t)(w_ + 1); left = 6; pc_set = 1;
            SNES_DYN_HOOK((uint32_t)k_ << 16 | pc_); break; } /* RTL */
        case 0x40: { VIO(); VIO(); const uint8_t v_ = POP(); left = e_ ? 6 : 7; /* RTI */
            p_ = e_ ? (uint8_t)(v_ | 0x30u) : v_;
            if (XF) { x_ &= 0xFF; y_ &= 0xFF; }
            const unsigned w_ = POP16(); pc_ = (uint16_t)w_;
            if (!e_) k_ = POP();
            pc_set = 1; SNES_DYN_HOOK((uint32_t)k_ << 16 | pc_); break; }
        case 0x00: { (void)OP8(1); pc_ += 2; left = e_ ? 7 : 8; SOFTWARE(e_ ? 0xFFFE : 0xFFE6); /* BRK */
            pc_set = 1; SNES_DYN_HOOK((uint32_t)k_ << 16 | pc_); break; }
        case 0x02: { (void)OP8(1); pc_ += 2; left = e_ ? 7 : 8; SOFTWARE(e_ ? 0xFFF4 : 0xFFE4); /* COP */
            pc_set = 1; SNES_DYN_HOOK((uint32_t)k_ << 16 | pc_); break; }
        case 0x80: { const int8_t off_ = (int8_t)OP8(1); /* BRA */
            const uint16_t t80_ = (uint16_t)(pc_ + 2 + off_);
            if (machine.s9x_idle_skip) {
                cpu->slow += 6u;
                pc_ = t80_; left = 0; pc_set = 1; break;
            }
            if (e_) { const uint16_t t_ = (uint16_t)(pc_ + 2 + off_);
                left = 3 + (((pc_ + 2) & 0xFF00u) != (t_ & 0xFF00u) ? 1 : 0); }
            else left = 3;
            pc_ = (uint16_t)(pc_ + 2 + off_); pc_set = 1; break; }
        /* The i386 core omits CPUShutdown from BRA, BCC and BCS. */
        #define BRANCH(take, shutdown) do { const int8_t off_ = (int8_t)OP8(1); \
            if (take) { const uint16_t t_ = (uint16_t)(pc_ + 2 + off_); \
                left = e_ ? 3 + (((pc_ + 2) & 0xFF00u) != (t_ & 0xFF00u) ? 1 : 0) : 3; \
                pc_ = t_; \
                if ((shutdown) && snes_cpu_shutdown((uint32_t)k_ << 16 | t_, &budget)) \
                    fired_ = 1; \
                else if (machine.s9x_idle_skip) cpu->slow += 6u; } \
            else { left = 2; pc_ = (uint16_t)(pc_ + 2); } \
            pc_set = 1; } while (0)
        case 0x10: BRANCH(!(p_ & SNES_P_N), 1); break;
        case 0x30: BRANCH(p_ & SNES_P_N, 1); break;
        case 0x50: BRANCH(!(p_ & SNES_P_V), 1); break;
        case 0x70: BRANCH(p_ & SNES_P_V, 1); break;
        case 0x90: BRANCH(!(p_ & SNES_P_C), 0); break;
        case 0xB0: BRANCH(p_ & SNES_P_C, 0); break;
        case 0xD0: BRANCH(!(p_ & SNES_P_Z), 1); break;
        case 0xF0: BRANCH(p_ & SNES_P_Z, 1); break;
        #undef BRANCH
        case 0x82: { const unsigned t_ = OP16(1); VIO();
            pc_ = (uint16_t)(pc_ + 3 + (int16_t)t_);
            left = 4; pc_set = 1; break; } /* BRL */
        /* ---- the block moves: X to Y, A bytes plus one ---- */
        case 0x54: case 0x44: { /* MVN, MVP */
            const uint8_t db_ = OP8(1), sb_ = OP8(2);
            const int step_ = op_ == 0x44 ? -1 : 1;
            dbr_ = db_;
            wr((uint32_t)db_ << 16 | y_, rd((uint32_t)sb_ << 16 | x_));
            x_ = XF ? (uint8_t)(x_ + step_) : (uint16_t)(x_ + step_);
            y_ = XF ? (uint8_t)(y_ + step_) : (uint16_t)(y_ + step_);
            /* Each byte is interruptible. Resume at the opcode until A wraps. */
            if (--a_ == 0xffff) pc_ += 3;
            pc_set = 1;
            left = 7;
            break; }
        /* ---- sleeps ---- */
        case 0xCB: /* WAI: wakes on the next interrupt; nothing pending, the
            rest of the slice is spent here (the frame's NMI lands at its
            end, the boundary check takes it next slice) */
            pc_ += 1; pc_set = 1; left = 3; cpu->waiting = 1;
            break;
        case 0xDB: /* STP: stopped until the next reset */
            pc_ += 1; pc_set = 1; left = 3; cpu->halted = 1;
            break;
        default: break;
        }
        if (!pc_set && pc_ == pc0) pc_ = (uint16_t)(pc0 + 1);
        if (cpu == &machine.cpu && !machine.s9x_idle_skip && snes_virt_active) {
            int internal_ = (int)(left - (unsigned)prefetched) - snes_virt_ops;
            if (internal_ > 0 && snes_io_irq_opcode(op_)) {
                int pending_irq = cpu->nmi_pending || (cpu->irq_line && !(p_ & SNES_P_I));
                if (!pending_irq && snes_irq_compare_pending()) {
                    /* bsnes tests the transition at the L marker, just before
                     * the final internal cycle: poll_interrupts raises the
                     * line at htime compare +10 and the transition is taken
                     * four clocks later (poll history / interrupt hold). */
                    const uint32_t target = ((uint32_t)machine.htime + 1u) * 4u + 14u;
                    if ((int32_t)snes_virt_eff_hc() >= (int32_t)target) pending_irq = 1;
                }
                if (pending_irq) {
                    (void)timed_read(cpu, (uint32_t)k_ << 16 | pc_);
                    internal_--;
                }
            }
            while (internal_-- > 0) {
                snes_virt_hdma(snes_virt_eff_hc(), 6u);
                snes_virt_after_hdma();
                snes_cur_last_op_master = 6u;
                snes_virt_advance(6u);
                snes_virt_joypad();
            }
        }
        if (machine.s9x_idle_skip && !cpu->vec_custom) {
            if (fired_) {
                cpu->slow = 0;
                break;
            }
            /* the addressing charge: MemSpeed units (one more when the
             * A/X immediate runs wide) and the op's whole cycles; the
             * branch ops' taken cycle is added where the branch is
             * taken, and WAI/STP keep the fetch only */
            unsigned units_ = s9x_ms[op_];
            if (op_ == 0x09 || op_ == 0x29 || op_ == 0x49 || op_ == 0x69 ||
                op_ == 0x89 || op_ == 0xA9 || op_ == 0xC9 || op_ == 0xE9)
                units_ += MF ? 0u : 1u;
            if (op_ == 0xA0 || op_ == 0xA2 || op_ == 0xC0 || op_ == 0xE0)
                units_ += XF ? 0u : 1u;
            if ((op_ & 0x1F) == 0x10 || op_ == 0x80)
                ; /* the branches: the taken cycle went in at the branch */
            else
                cpu->slow += s9x_c6[op_] * 6u;
            cpu->slow += units_ * ms_;
            {   /* the per-instruction cost actually billed (env-gated) */
                const int cost_ = snes_settle(cpu);
                budget -= cost_;
                snes_billed_total += (unsigned)(cost_ + fetch_cost_);
                FILE *tf = snes_cpu_trace_file();
                if (tf) fprintf(tf, "C pc=%02x%04x op=%02x c=%d\n",
                                (unsigned)k_, (unsigned)pc0, op_, cost_ + fetch_cost_);
            }
        } else
            budget -= left - prefetched;
        if (snes_refresh_in_insn) break;
        if (cpu == &machine.cpu && machine.mdma_mask) break;
    }
    cpu->pc = pc_;
    cpu->a = a_;
    cpu->x = x_;
    cpu->y = y_;
    cpu->s = s_;
    cpu->d = d_;
    cpu->k = k_;
    cpu->dbr = dbr_;
    cpu->p = p_;
    cpu->e = e_;
    cpu->cycles = until - (uint32_t)budget;
    snes_virt_active = 0;
    snes_slice_phys_limit = 0;
}

#ifdef SNES_NATIVE
/* Recompiled code (snes_gen.c) in front of the interpreter.  The loop is
 * the interpreter's own — the interrupt lines, then one step — except
 * that a step is a call into the recompiled entry at (K:PC, context)
 * when there is one: it runs until the slice is spent (precisely: after
 * the instruction that spends it; otherwise at its next check), or until
 * a transfer it cannot follow.  The context check makes a changed flag or
 * bank fall back instead of running the wrong bytes.  Anything else —
 * what the budget left out — is interpreted one instruction at a time.
 * snes_native = 0 is the reference (--interp). */
#include "snes_gen.h"

int snes_native = 1;
unsigned snes_gen_fetches, snes_gen_accesses;

/* the virtual bus position of the running recompiled instruction, rebuilt
 * as the interpreter keeps it */
static void snes_gen_virt_begin(void) {
    const uint32_t clocks = (snes_gen_fetches + snes_gen_accesses) * 6u;
    const uint32_t cycles = machine.cpu.cycles;
    snes_virt_hc = (int32_t)(6LL * ((int64_t)cycles + (int64_t)machine.dma_stolen - (int64_t)machine.line_start) +
                             (int64_t)machine.cpu.slow + (int64_t)machine.dma_frac -
                             (int64_t)(snes_ppu_line_master(machine.scanline) % 6u) + clocks);
    if (!machine.virt_line_pending) snes_virt_line_cur = (int32_t)machine.scanline;
    snes_virt_master = 6ULL * ((uint64_t)cycles + (uint64_t)machine.dma_total) +
                       (uint64_t)machine.cpu.slow + machine.dma_frac + clocks;
    snes_cur_fetch_master = snes_gen_fetches * 6u;
    snes_cur_bus_master = snes_gen_accesses * 6u;
    snes_virt_active = 1;
}
/* A port access counts no fake time any more (plan étape 3): measured on
 * Actraiser, the wall-paced S-SMP consumes every exchange to the byte
 * without it — the +36 had become pure over-compensation once étape 2's
 * yield marks and cycle lengths were exact.  The wake machinery behind
 * DEEPEEL_SNES_SPC_PARK keeps the no-outrun property for the drivers that
 * park on a port (snes_smp.c). */
uint8_t snes_gen_io_read(uint32_t at) {
    snes_gen_virt_begin();
    const uint8_t v = direct_read(&machine.cpu, at, snes_gen_fetches);
    snes_virt_active = 0;
    ++snes_gen_accesses;
    return v;
}
void snes_gen_io_write(uint32_t at, uint8_t v) {
    snes_gen_virt_begin();
    timed_write(&machine.cpu, at, v);
    snes_virt_active = 0;
    ++snes_gen_accesses;
}


#if defined(SNES_PORT) && defined(SNES_SMP_NATIVE)
unsigned snes_sound_sends, snes_sound_polls, snes_sound_matches;
uint8_t snes_gen_sound_access(uint32_t at, int send, uint8_t value, uint32_t *slow) {
    if (machine.s9x_idle_skip || machine.sa1.active || machine.cpu.vec_custom ||
        snes_apu_trace_file() || snes_watch_file || snes_io_trace) {
        if (!send) return snes_gen_port_rd_s(at, slow);
        snes_gen_port_wr_s(at, value, slow);
        return 0;
    }
    machine.cpu.slow = *slow;
    snes_gen_virt_begin();
    const unsigned clocks = 6u + snes_speed_extra(at);
    if (send) snes_virt_write(&machine.cpu, at, clocks);
    else snes_virt_read_begin(&machine.cpu, at, clocks);
    machine.cpu.slow += clocks - 6u;
    if (send) machine.cpu.mdr = value;
    const uint8_t reply = snes_sound_exchange(at & 3u, send, value);
    if (send) {
        SNES_SINK(io, (uint16_t)at, value, 1);
        ++snes_sound_sends;
    } else {
        machine.cpu.mdr = reply;
        SNES_SINK(io, (uint16_t)at, reply, 0);
        snes_virt_read_end(&machine.cpu, clocks);
        ++snes_sound_polls;
        snes_sound_matches += reply == value;
    }
    snes_cur_bus_master += 6u;
    snes_cur_last_op_master = clocks;
    snes_virt_active = 0;
    ++snes_gen_accesses;
    *slow = machine.cpu.slow;
    return reply;
}
#endif

/* BRA/JMP to themselves in a ROM window, a game waiting for its
 * interrupt: the rest of the slice in laps at once (m0_idle.h), left with
 * pc on the loop as the interpreter would */
static inline int rom_at(const snes_cpu_t *c, uint32_t at, uint8_t *out) {
    const unsigned bank = at >> 16, off = at & 0xFFFF;
    if (bank == 0x7E || bank == 0x7F) return 0;
    if (off < 0x2000 || (off >= 0x2000 && off < 0x8000)) return 0;
    if ((bank >= 0x40 && bank <= 0x7D) || bank >= 0xC0) {
        if (!c->hirom && !c->exhirom) return 0;
    }
    uint32_t fo;
    if (c->exhirom)
        fo = bank >= 0x80 ? (uint32_t)(bank & 0x3F) * 0x10000u + off
                          : 0x400000u + (uint32_t)(bank & 0x3F) * 0x10000u + off;
    else if (c->hirom)
        fo = (uint32_t)(bank & 0x3F) * 0x10000u + off;
    else
        fo = snes_lorom_offset(at, c->rom_bytes);
    if (fo >= c->rom_bytes) return 0;
    *out = c->rom[fo];
    return 1;
}

/* The interpreter does per bus cycle what recompiled code does not: it
 * charges the DRAM refresh where the line crosses it, starts the HDMA and
 * wraps the frame's last line.  Recompiled code therefore runs only in the
 * window before the next of these events and before the slice's end, short
 * of them by more than one instruction's master clocks; what remains is
 * interpreted.  Returns that window in CPU cycles (<= 0: interpret). */
static int32_t snes_native_window(const snes_cpu_t *cpu, int32_t budget, unsigned margin) {
    const uint32_t cycles = cpu->until - (uint32_t)budget;
    const int64_t hc = 6LL * ((int64_t)cycles + (int64_t)machine.dma_stolen - (int64_t)machine.line_start) +
                       (int64_t)cpu->slow + (int64_t)machine.dma_frac -
                       (int64_t)(snes_ppu_line_master(machine.scanline) % 6u);
    int64_t room = 6LL * budget - (int64_t)cpu->slow;
#define SNES_EVENT(at_) do { const int64_t left_ = (int64_t)(at_) - hc; if (left_ < room) room = left_; } while (0)
    if (!machine.dram_done) SNES_EVENT(538 - (int)(machine.dma_d & 7u));
    if (!machine.hdma_triggered && machine.scanline < machine.vblank_line) SNES_EVENT(1104);
    if (!machine.hdma_init_triggered && machine.scanline == 0) SNES_EVENT(12 + machine.dma_d);
    if (machine.scanline + 1u >= snes_scanline_count()) SNES_EVENT(snes_virt_line_len(machine.scanline));
    /* about to raise the H/V interrupt: the interpreter replaces an instruction's last internal cycle by a read
     * of the next opcode once the comparator has matched */
    if (snes_irq_compare_pending()) SNES_EVENT(((int)machine.htime + 1) * 4 + 14);
#undef SNES_EVENT
    int64_t window = (room - (int64_t)margin) / 6;
    /* HDMA that stole cycles earlier in the slice ends it at a physical limit, which the interpreter tests before
     * each instruction: no recompiled instruction may start at or after it */
    if (snes_slice_phys_limit) {
        const int64_t left = (int64_t)snes_slice_phys_limit - (int64_t)machine.dma_stolen - (int64_t)cycles;
        if (left < window) window = left;
    }
    return (int32_t)window;
}

/* One iteration of a BRA/JMP-to-itself wait loop that falls inside the
 * interpreter margin before an event: same fetches, virtual bus cycles and
 * event checks as the interpreter's path, without setting up its full
 * opcode loop for a single instruction. */
static void __attribute__((noinline)) snes_self_branch_step(snes_cpu_t *cpu, uint32_t until, uint32_t at,
                                  uint8_t opcode, uint8_t o1, uint8_t o2) {
    (void)at; (void)o1; (void)o2;
    int32_t budget = (int32_t)(until - cpu->cycles);
    if (!machine.s9x_idle_skip && snes_slice_phys_limit) {
        const uint32_t cyc_now_ = until - (uint32_t)budget;
        if (cyc_now_ + machine.dma_stolen >= snes_slice_phys_limit) {
            snes_slice_done = 1;
            return;
        }
    }
    const uint32_t cyc_now = until - (uint32_t)budget;
    const int64_t off = 6LL * ((int64_t)cyc_now + (int64_t)machine.dma_stolen -
                               (int64_t)machine.line_start) +
                        (int64_t)cpu->slow + (int64_t)machine.dma_frac -
                        (int64_t)(snes_ppu_line_master(machine.scanline) % 6u);
    snes_virt_hc = (int32_t)off;
    if (!machine.virt_line_pending) snes_virt_line_cur = (int32_t)machine.scanline;
    snes_virt_master = 6ULL * ((uint64_t)cyc_now + (uint64_t)machine.dma_total) +
                       (uint64_t)cpu->slow + machine.dma_frac;
    snes_virt_active = 1;
    snes_virt_ops = 0;
    snes_refresh_in_insn = 0;
    const uint8_t k_ = cpu->k;
    const uint16_t pc_ = cpu->pc;
    const uint32_t a0 = (uint32_t)k_ << 16 | pc_;
    snes_virt_read_begin(cpu, a0, 6u + snes_speed_extra(a0));
    (void)fetch8(a0, 1);
    snes_virt_read_end(cpu, 6u + snes_speed_extra(a0));
    const unsigned len = opcode == 0x80 ? 2u : 3u;
    snes_cur_fetch_master = fetch_length(opcode, cpu->p & SNES_P_M, cpu->p & SNES_P_X) * 6u;
    snes_cur_bus_master = 0;
    cpu->slow += snes_speed_extra(a0) * len;
    budget -= snes_settle(cpu);
    cpu->cycles = until - (uint32_t)budget;
    unsigned left = 3;
    if (opcode == 0x80) {
        const uint32_t a1 = (uint32_t)k_ << 16 | (uint16_t)(pc_ + 1);
        snes_virt_read_begin(cpu, a1, 6u + snes_speed_extra(a1));
        const uint8_t offb = fetch8(a1, 0);
        snes_virt_read_end(cpu, 6u + snes_speed_extra(a1));
        const uint16_t target = (uint16_t)(pc_ + 2 + (int8_t)offb);
        if (cpu->e) left = 3 + (((pc_ + 2) & 0xFF00u) != (target & 0xFF00u) ? 1 : 0);
        cpu->pc = target;
    } else {
        const uint32_t a1 = (uint32_t)k_ << 16 | (uint16_t)(pc_ + 1);
        snes_virt_read_begin(cpu, a1, 6u + snes_speed_extra(a1));
        const uint8_t lo = fetch8(a1, 0);
        snes_virt_read_end(cpu, 6u + snes_speed_extra(a1));
        const uint32_t a2 = (uint32_t)k_ << 16 | (uint16_t)(pc_ + 2);
        snes_virt_read_begin(cpu, a2, 6u + snes_speed_extra(a2));
        const uint8_t hi = fetch8(a2, 0);
        snes_virt_read_end(cpu, 6u + snes_speed_extra(a2));
        cpu->pc = (uint16_t)(lo | hi << 8);
    }
    if (!machine.s9x_idle_skip && snes_virt_active) {
        int internal_ = (int)left - snes_virt_ops;
        while (internal_-- > 0) {
            snes_virt_hdma(snes_virt_eff_hc(), 6u);
            snes_virt_after_hdma();
            snes_cur_last_op_master = 6u;
            snes_virt_advance(6u);
            snes_virt_joypad();
        }
    }
    budget -= (int32_t)left;
    cpu->cycles = until - (uint32_t)budget;
    snes_virt_active = 0;
    snes_slice_phys_limit = 0;
}

#ifdef SNES_GEN_STATS
uint32_t snes_gen_calls, snes_gen_steps, snes_gen_ram_steps; /* the harness prints them */
#endif

int snes_port_wait_pending;
int snes_port_step_pending;
unsigned snes_port_turns = 0x10000u;

void snes_run(snes_cpu_t *cpu, uint32_t until) {
    /* the recompiled code has no wait-mark hook: the idle-skip profile
     * runs the interpreter */
    if (!snes_native || machine.s9x_idle_skip) { snes_interp(cpu, until); snes_sync_stop(cpu); return; }
    int32_t budget = (int32_t)(until - cpu->cycles);
    const int32_t whole = budget; /* less than this: an instruction of the slice has run */
    cpu->until = until;
#ifdef M0_COV_AVAILABLE
    const int report = m0_cov_on(SNES_COV_HEADER);
    uint32_t cov_last = 0; /* the last interpreted address, 0 after native code */
#endif
    while (budget > 0) {
        const int prefetched = machine.mdma_prefetched;
        /* asleep (STP, WAI with no line up) or the S-SMP's fast-forward:
         * the interpreter spends the whole slice its own way */
        if (cpu->halted || machine.smp_idle ||
            (cpu->waiting && !cpu->nmi_pending && !cpu->irq_line)) {
            cpu->cycles = until - (uint32_t)budget;
            snes_interp(cpu, until);
            snes_sync_stop(cpu);
            return;
        }
        const uint32_t at = (uint32_t)cpu->k << 16 | cpu->pc;
        /* interrupts, DMA hand-over and pending HDMA are the interpreter's */
        if (!prefetched && !cpu->waiting && !cpu->nmi_pending && !machine.hdma_pending &&
            !machine.alt_poll_timings && !(cpu->irq_line && !(cpu->p & SNES_P_I))) {
            uint8_t op = 0xFF;
            /* a branch or jump to itself: only these two opcodes need their
             * operands read; its single lap sets the window margin */
            int self = 0;
            unsigned extra = 0;
            if (rom_at(cpu, at, &op) && (op == 0x80 || op == 0x4C)) {
                uint8_t o1 = 0, o2 = 0;
                rom_at(cpu, at + 1, &o1);
                rom_at(cpu, at + 2, &o2);
                if ((op == 0x80 && o1 == 0xFEu) ||
                    (op == 0x4C && (uint16_t)(o1 | o2 << 8) == cpu->pc)) {
                    self = 1;
                    extra = snes_speed_extra(at) * (op == 0x80 ? 2u : 3u);
                    const int32_t window = snes_native_window(cpu, budget, 18u + extra);
                    if (window > 0) {
                        if (snes_sync_trace) snes_sync_trace(at, until - (uint32_t)budget, cpu->slow);
                        cpu->mdr = op == 0x80 ? o1 : o2;
                        budget -= window - snes_spin(cpu, window, extra);
                        continue;
                    }
                    if (snes_sync_trace) snes_sync_trace(at, until - (uint32_t)budget, cpu->slow);
                    const uint32_t limit = snes_slice_phys_limit;
                    cpu->cycles = until - (uint32_t)budget;
                    snes_self_branch_step(cpu, cpu->cycles + 1u, at, op, o1, o2);
                    snes_slice_phys_limit = limit;
                    cpu->until = until;
                    budget = (int32_t)(until - cpu->cycles);
                    if (machine.mdma_mask || snes_slice_done || snes_refresh_in_insn) break;
                    continue;
                }
            }
            if (!self) {
                const int entry = snes_gen_lookup(at, snes_ctx_pack(cpu->k, cpu->dbr, cpu->d, cpu->p, cpu->e));
                if (entry >= 0) {
                    int32_t window = snes_native_window(cpu, budget, snes_gen_margin(entry));
                    if (window <= 0 && snes_gen_precise) {
                        /* Too narrow for the worst instruction in the region,
                         * but this instruction alone may still fit before the
                         * event: a one-cycle budget runs exactly it. */
                        /* The generated margin carries 2 clocks of slack:
                         * a window of one cycle is safe when the room clears
                         * the entry margin minus the window function's 6. */
                        if (snes_native_window(cpu, budget, snes_gen_entry_margin(entry) - 6u) > 0)
                            window = 1;
                    }
                    if (window > 0) {
                        if (snes_sync_trace) snes_sync_trace(at, until - (uint32_t)budget, cpu->slow);
                        /* SNES_NOW counts from `until`: the window's end */
                        cpu->until = until - (uint32_t)(budget - window);
                        const int32_t left = snes_gen_enter(entry, window);
                        budget -= window - left;
                        if (snes_port_wait_pending) { snes_port_wait_pending = 0; budget -= left; }
#ifdef SNES_GEN_STATS
                        snes_gen_calls++;
#endif
                        cpu->until = until;
#ifdef M0_COV_AVAILABLE
                        cov_last = 0;
#endif
                        if (machine.mdma_mask) break;
                        /* A timed port instruction too close to a bus event
                         * needs one interpreter step, not a spin or wait. */
                        if (!snes_port_step_pending) continue;
                        snes_port_step_pending = 0;
                    }
                }
#ifdef M0_COV_AVAILABLE
                else if (report) {
                    const uint64_t cov_ctx = snes_ctx_pack(cpu->k, cpu->dbr, cpu->d, cpu->p, cpu->e);
                    snes_cov_report(at, cov_ctx, !cov_last || at - cov_last - 1u > 3u);
                    cov_last = at;
                }
#endif
            }
        }
#ifdef SNES_GEN_STATS
        snes_gen_steps++;
        if ((cpu->k & 0xFEu) == 0x7Eu || (!(cpu->k & 0x40u) && cpu->pc < 0x2000u))
            snes_gen_ram_steps++; /* code in WRAM: never translated */
#endif
        /* one instruction: a budget of one cycle is spent by any of them */
        const uint32_t limit = snes_slice_phys_limit;
        cpu->cycles = until - (uint32_t)budget;
        snes_virt_carry = budget != whole;
        snes_interp(cpu, cpu->cycles + 1u);
        snes_slice_phys_limit = limit;
        cpu->until = until;
        budget = (int32_t)(until - cpu->cycles);
        /* the interpreter ends its slice after the instruction that paid the DRAM refresh */
        if (machine.mdma_mask || snes_slice_done || snes_refresh_in_insn) break;
    }
    cpu->cycles = until - (uint32_t)budget;
    snes_sync_stop(cpu);
    snes_slice_phys_limit = 0;
}
#endif
