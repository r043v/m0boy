// The Saturn sound CPU: a MC68EC000 at 11.2896 MHz on the 512 KiB sound RAM, with the SCSP registers at $100000.  The 68000
// is the shared runtime (targets/m68k/runtime) on the bus of saturn_m68k_cpu.h.
// Modelled from the SCSP registers (memory map m68k.h): timers A/B/C (+$418/41A/41C, counted in 44.1 kHz samples through a
// 2^TACTL prescaler), the interrupt enable/pending/reset/level registers of both CPUs (SCIEB/SCIPD/SCIRE/SCILV0-2 for the 68K,
// MCIEB/MCIPD/MCIRE for the SH-2, source 5 = the other CPU, 6-8 = timers).  The optional audio sink receives a direct PCM mix.
#include <stdint.h>
static uint32_t window = 0x7ffffu;   // 0 under DEEPEEL_SAT_SNDDBG: the interpreter sends every access to the bus, which logs them
#define SAT68K_WINDOW window
#include "saturn_m68k_cpu.h"
#include "m68k_interp.h"
#include "saturn_devices.h"
#include "saturn_hle.h"
#include "saturn_scsp_sound.h"
#include <stdio.h>
#include <string.h>

static __thread M68kCpu core;   // scratch: the registers live in the machine state
static int dbg(void) { static int f = -1; if (f < 0) f = getenv("DEEPEEL_SAT_SNDDBG") != NULL; return f; }

static uint32_t reg16(const Saturn *s, unsigned r) { return (uint32_t)s->state.scsp[r] << 8 | s->state.scsp[r + 1]; }
static void set16(Saturn *s, unsigned r, uint32_t v) { s->state.scsp[r] = (uint8_t)(v >> 8); s->state.scsp[r + 1] = (uint8_t)v; }

/* KYONEX ($100000 + 32 n, bit 12): every slot takes its KYONB; the bit is write only, so it does not stay.  The
 * main CPU writes the same registers. */
void saturn_scsp_key_execute(Saturn *s, unsigned reg)
{
    saturn_sound_settle(s);
    for (unsigned n = 0; n < 32; n++) {
        if ((s->state.scsp[n * 0x20u] & 8u) != 0)
            saturn_scsp_sound_key_on(s, n);
        else
            saturn_scsp_sound_key_off(s, n);
    }
    s->state.scsp[reg] &= (uint8_t)~0x10u;
}

uint32_t sat68k_bus_read(M68kCpu *m, uint32_t a, unsigned size)
{
    Saturn *s = m->user;
    // Fetch live 68000 code and data directly inside either sound RAM mirror.
    // Keep byte dispatch for wraparound, MMIO and diagnostic reads.
    const uint32_t x24 = a & 0xffffffu;
    const unsigned off = x24 & 0x7ffffu;
    if (x24 < 0x100000u && off <= 0x80000u - size && !dbg()) {
        const uint8_t *p = s->state.sound + off;
        if (size == 2) return (uint32_t)p[0] << 8 | p[1];
        if (size == 1) return p[0];
        if (size == 4) return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
                              (uint32_t)p[2] << 8 | p[3];
    }
    /* the voices' registers (a finished sound clears its key), the monitor, the DSP outputs */
    if (x24 >= 0x100000u && (off < 0x410u || off >= 0x430u)) saturn_sound_settle(s);
    uint32_t v = 0;
    for (unsigned i = 0; i < size; i++) {
        const uint32_t x = (a + i) & 0xffffffu;
        if ((x & ~1u) == 0x100408u) {   // MSLC / CA monitor: the current address of the selected slot, in 4096-sample units
            const unsigned slot = s->state.scsp[0x408] >> 3 & 31;
            const uint32_t w = (uint32_t)slot << 11 | ((s->state.snd.slot_pos[slot] >> 22) & 15u) << 7;
            v = v << 8 | (x & 1u ? w & 0xffu : w >> 8);
            continue;
        }
        if (dbg() && x >= 0x700u && x < 0x7b0u && (x & 1u) == 0 && s->state.frame == 330) fprintf(stderr, "snd68kr: f330 R %05x cyc=%u pc=%06x\n", x, (unsigned)m->cycles, (unsigned)m->pc);
        if (dbg() && x >= 0x700u && x < 0x7b0u && m->pc >= 0x1000u) { static unsigned n; if (n++ < 40) fprintf(stderr, "snd68k: f%llu R %05x pc=%06x\n", (unsigned long long)s->state.frame, x, m->pc); }
        const uint8_t b = x < 0x100000u ? s->state.sound[x & 0x7ffffu] : x < 0x101000u ? s->state.scsp[x & 0xfffu] : 0;
        v = v << 8 | b;
    }
    return v;
}

/* SCSP internal DMA (ST-077 4.4, figure 4.66): words between the sound RAM and the registers ($100000-$100EE3), both
 * addresses increasing.  DMEA[19:1] is in $412 and in the top bits of $414, DRGA[11:1] in $414, DGATE/DDIR/DEXE and
 * DTLG[11:1] in $416.  DGATE writes zeroes; DDIR=1 goes from the registers to the memory.  DEXE clears itself and
 * the end of transfer raises bit 4 of SCIPD and MCIPD.  The transfer is instantaneous; the DMA registers
 * themselves are never touched by it. */
void saturn_scsp_dma(Saturn *s)
{
    const uint32_t ctl = reg16(s, 0x416);
    if (!(ctl & 0x1000u)) return;
    saturn_sound_settle(s);
    const uint32_t hi = reg16(s, 0x414);
    uint32_t mem = (reg16(s, 0x412) & 0xfffeu) | (hi & 0xf000u) << 4;
    uint32_t reg = hi & 0x0ffeu;
    for (unsigned n = (ctl & 0x0ffeu) >> 1; n; n--, mem += 2, reg = (reg + 2) & 0xffeu) {
        const int dma_reg = reg >= 0x412u && reg < 0x418u;
        uint8_t *ram = s->state.sound + (mem & 0x7fffeu);
        if (ctl & 0x2000u) {
            const uint32_t w = ctl & 0x4000u || reg >= 0xee4u ? 0u : reg16(s, reg);
            ram[0] = (uint8_t)(w >> 8); ram[1] = (uint8_t)w;
        } else if (!dma_reg && reg < 0xee4u) {
            const uint32_t w = ctl & 0x4000u ? 0u : (uint32_t)ram[0] << 8 | ram[1];
            set16(s, reg, w);
            if (reg < 0x400u && (reg & 0x1fu) == 0 && (w & 0x1000u)) saturn_scsp_key_execute(s, reg);
        }
    }
    set16(s, 0x416, ctl & ~0x1000u);
    set16(s, 0x420, reg16(s, 0x420) | 0x10u);
    set16(s, 0x42c, reg16(s, 0x42c) | 0x10u);
}

void sat68k_bus_write(M68kCpu *m, uint32_t a, unsigned size, uint32_t v)
{
    Saturn *s = m->user;
    /* all but the timers and the interrupts ($410-$42F) shapes the samples due */
    if ((a & 0xffffffu) + size > 0x100000u && ((a & 0xfffu) < 0x410u || (a & 0xfffu) + size > 0x430u)) saturn_sound_settle(s);
    for (unsigned i = 0; i < size; i++) {
        const uint32_t x = (a + i) & 0xffffffu;
        const uint8_t b = (uint8_t)(v >> (8 * (size - 1 - i)));
        if (dbg() && x >= 0x100000u && x < 0x101000u) fprintf(stderr, "snd68kr: f%llu W %05x <- %02x cyc=%u\n", (unsigned long long)s->state.frame, x, b, (unsigned)m->cycles);
        if (dbg() && x >= 0x700u && x < 0x7b0u) fprintf(stderr, "snd68k: f%llu W %05x <- %02x cyc=%u pc=%06x phase=%u budget=%d\n", (unsigned long long)s->state.frame, x, b, (unsigned)m->cycles, m->pc, (unsigned)s->state.video_phase, (int)s->state.snd.budget);
        if (x < 0x100000u) s->state.sound[x & 0x7ffffu] = b;
        else if (x < 0x101000u) {
            const unsigned r = x & 0xfffu;
            m->slice_limit = 0;   // the interrupt level may change: compiled code hands back
            if (r == 0x422u || r == 0x423u || r == 0x42eu || r == 0x42fu) {   // SCIRE / MCIRE: writing a 1 clears the pending bit
                const unsigned pd = r < 0x428u ? 0x420u : 0x42cu;
                if (r & 1u) s->state.scsp[pd + 1] &= (uint8_t)~b; else s->state.scsp[pd] &= (uint8_t)~b;
            } else if (r == 0x418u || r == 0x41au || r == 0x41cu || r == 0x419u || r == 0x41bu || r == 0x41du) {
                s->state.scsp[r] = b;
                s->state.snd.timer_div[(r - 0x418u) >> 1] = 0;   // a timer write restarts its prescaler
            } else if (r == 0x421u || r == 0x420u) {
                // SCIPD: the 68K can only set bit 5 (the other CPU's request); the others are read-only
                if (r == 0x420u) s->state.scsp[r] |= (uint8_t)(b & 0x00u); else s->state.scsp[r] |= (uint8_t)(b & 0x20u);
            } else if (r == 0x42cu || r == 0x42du) {
                // MCIPD: the 68K sets bit 5 to call the SH-2
                if (r == 0x42du) s->state.scsp[r] |= (uint8_t)(b & 0x20u);
            } else {
                s->state.scsp[r] = b;
                if (r < 0x400u && (r & 0x1fu) == 0 && (b & 0x10u)) saturn_scsp_key_execute(s, r);
            }
        }
    }
    const uint32_t first = a & 0xffffffu;
    if (first <= 0x100416u && first + size > 0x100416u) saturn_scsp_dma(s);   // the whole access is in: DTLG follows DEXE
}

static unsigned irq_level(const Saturn *s)
{
    // Saturnus scsp.inc RecalcSoundInt: SCILV0-2 are 8-bit; the pending sources 8-10 (timer C, MIDI, sample) share bit 7's level;
    // the line carries the highest level among the pending enabled sources.
    uint32_t pend = reg16(s, 0x420) & reg16(s, 0x41e) & 0x7ffu;
    if (!pend) return 0;
    if (pend & ~0xffu) pend = (pend & 0xffu) | 0x80u;
    unsigned level = 0;
    for (unsigned src = 0; src < 8; src++) {
        if (!(pend >> src & 1u)) continue;
        const unsigned l = (reg16(s, 0x424) >> src & 1u) | (reg16(s, 0x426) >> src & 1u) << 1 | (reg16(s, 0x428) >> src & 1u) << 2;
        if (l > level) level = l;
    }
    return level;
}

// Wait loops of the 68000 (m68k_wait.h): during a slice it alone writes the sound RAM; interrupts only follow its
// own register writes or what happens between slices.
static uint8_t *wait_ram(void *user, uint32_t a, unsigned size)
{
    Saturn *s = user;
    return a < 0x100000u && (a & 0x7ffffu) + size <= 0x80000u ? s->state.sound + (a & 0x7ffffu) : NULL;
}

static void load_core(Saturn *s)
{
    memcpy(core.d, s->state.snd.d, sizeof core.d);
    memcpy(core.a, s->state.snd.a, sizeof core.a);
    core.pc = s->state.snd.pc; core.usp = s->state.snd.usp; core.sr = s->state.snd.sr;
    core.stopped = s->state.snd.stopped; core.fault = 0;
    core.user = s;
    if (dbg()) window = 0;
    core.frame_cycles = 0;   // only differences count, and compiled code compares it without a sign
    static __thread int counted = -1;
    if (counted < 0) counted = getenv("SATURN_SND_COUNTED") != NULL || dbg();
    core.wait_ram = counted ? NULL : wait_ram; core.wait_user = s;
    core.wait.length = 0;   // the scratch core serves every machine of the thread
}

static void store_core(Saturn *s)
{
    memcpy(s->state.snd.d, core.d, sizeof core.d);
    memcpy(s->state.snd.a, core.a, sizeof core.a);
    s->state.snd.pc = core.pc; s->state.snd.usp = core.usp; s->state.snd.sr = core.sr;
    s->state.snd.stopped = core.stopped;
}

#ifdef SATURN_PORT
// The compiled sound programs (port_sound.c); what they do not hold is noted for the next generation.
int sat68k_native(M68kCpu *m);
static inline int compiled(M68kCpu *m)
{
    if (!window) return 0;
    if (sat68k_native(m)) return 1;
    if (m->pc + 16u <= window) saturn_port_sound_missed(m->pc, sat68k_ram(m) + m->pc);
    return 0;
}
#else
// Native templates for command scans in writable sound RAM. Read the actual
// opcode and displacement every time, including after a partial slice.
static inline int compiled(M68kCpu *m)
{
    const uint32_t pc = m->pc;
    if (pc >= window) return 0;
    const uint8_t *p = sat68k_ram(m) + pc;
    const unsigned op = (unsigned)p[0] << 8 | p[1];
    if (op != 0x1010 && op != 0x6700 && op != 0x41e8 && op != 0x51cf) return 0;
    m->fault_pc = pc;
    m68k_spend(m, M68K_READ_WAIT(m));
    m->insn_cycles = m->cycles;
    m->last_opcode = (uint16_t)op;
    ++m->native_hits;
    ++m->instructions;
    m->pc = pc + 2u;
    if (op == 0x1010) { // MOVE.B (A0),D0
        m68k_spend(m, m68k_cycles(0x1010));
        const uint8_t v = m68k_rd8(m, m->a[0]);
        m68k_setd(m, 0, v, 1);
        m68k_logic(m, v, 1);
    } else {
        const int32_t disp = (int16_t)m68k_fetch16(m);
        if (op == 0x6700) { // BEQ.W
            m68k_spend(m, m68k_cycles(0x6700));
            if (m->sr & M68K_Z) {
                m68k_spend(m, (unsigned)m68k_branch_taken(0x6700));
                m->pc = pc + 2u + (uint32_t)disp;
            }
        } else if (op == 0x41e8) { // LEA d16(A0),A0
            m68k_spend(m, m68k_cycles(0x41e8));
            m->a[0] += (uint32_t)disp;
        } else { // DBF D7
            const uint16_t v = (uint16_t)(m->d[7] - 1u);
            m68k_setd(m, 7, v, 2);
            m68k_spend(m, m68k_cycles(0x51cf) + (v == 0xffffu ? M68K_DBCC_EXPIRED : M68K_DBCC_LOOP));
            if (v != 0xffffu) m->pc = pc + 2u + (uint32_t)disp;
        }
    }
    return 1;
}
#endif

// Runs about `cycles` cycles, whole instructions; a STOP idles the rest.  An interrupt is taken between two instructions.
static void run_core(Saturn *s, uint32_t cycles)
{
    M68kCpu *const m = &core;
    const uint32_t end = m->cycles + cycles;
    while ((int32_t)(end - m->cycles) > 0) {
        const unsigned level = irq_level(s);
        if (level > ((m->sr >> 8) & 7u)) {
            m68k_interrupt(m, level);
            saturn_irqlog_add(s, 2, level, 24u + level, level, sat68k_bus_read(m, m->a[7] + 2u, 4u));   // the stacked pc is the interrupted instruction
            continue;
        }
        if (m->stopped) { m->frame_cycles += end - m->cycles; m->cycles = end; break; }
        m->slice_limit = m->frame_cycles + (end - m->cycles);
        if (!m->wait.length && !m68k_slow) {   // a wait loop being followed runs instruction by instruction
            // BRA.S -2 in live RAM cannot change the IRQ line. Only the next
            // sample or a master write between slices can wake this CPU.
            // Finish the last whole branch even if it overruns the budget.
            const uint32_t pc = m->pc;
            if (m->wait_ram && pc < window && !(pc & 1u) &&
                s->state.sound[pc] == 0x60 && s->state.sound[pc + 1] == 0xfe) {
                const unsigned period = m68k_cycles(0x60fe) + 2u * M68K_READ_WAIT(m);
                const unsigned laps = 1u + (end - m->cycles - 1u) / period;
                m68k_spend(m, laps * period);
                m->instructions += laps;
                m->wait_skipped += laps;
                break;
            }
            const int ran = compiled(m);
            if (m->branch_at) {
                if (m->wait_ram) m68k_wait_branch(m, m->branch_at);
                m->branch_at = 0;
            }
            if (ran) continue;
        }
        m68k_step_interp(m);
    }
}

void saturn_snd_command(Saturn *s, int on)
{
    if (dbg()) fprintf(stderr, "snd: SND%s at frame %llu\n", on ? "ON" : "OFF", (unsigned long long)s->state.frame);
    saturn_sound_settle(s);
    if (!on) { s->state.snd.on = 0; return; }
    saturn_hle_sound_started(s);
    load_core(s);
    core.stopped = 0;
    core.sr = 0x2700; core.usp = 0;
    core.a[7] = m68k_rd32(&core, 0); core.pc = m68k_rd32(&core, 4);
    store_core(s);
    s->state.snd.on = 1; s->state.snd.budget = 0;
}

// Direct send levels are spaced 6 dB apart. Pan attenuates only the far channel.
static int pan_gain(unsigned pan)
{
    return pan == 15 ? 0 : ((pan & 1u) ? 181 : 256) >> (pan >> 1);
}

/* value / 2^shift, towards zero as the division is */
static inline int send_level(int value, unsigned shift)
{
    return (value + ((value >> 31) & ((1 << shift) - 1))) >> shift;
}

static int16_t clip_pcm(int x)
{
    return x < -32768 ? -32768 : x > 32767 ? 32767 : (int16_t)x;
}

#ifdef SATURN_DEVICE_PROFILE
#include <time.h>
static uint64_t device_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + t.tv_nsec;
}
#define COUNT(field) (++s->device_stats.field)
#define START_CLOCK() uint64_t stamp = device_now()
#define CHARGE(field) do { uint64_t now = device_now(); s->device_stats.field += now - stamp; stamp = now; } while (0)
#else
#define COUNT(field) ((void)0)
#define START_CLOCK() ((void)0)
#define CHARGE(field) ((void)0)
#endif

/* One output added to both channels: `send` is DISDL or EFSDL, `pan` the byte that holds DIPAN or EFPAN. */
static void mix_block(int *left, int *right, const int16_t *value, unsigned stride, unsigned send, unsigned pan, unsigned count)
{
    int *const near = pan & 0x10u ? left : right, *const far = pan & 0x10u ? right : left;
    const unsigned shift = 7u - send;
    const int gain = pan_gain(pan & 15u);
    for (unsigned k = 0; k < count; k++) {
        const int v = send_level(value[k * stride], shift);
        near[k] += v;
        far[k] += v * gain / 256;
    }
}

/* The samples due: the voices one after the other, then the DSP and the output, sample by sample.  Nothing they read has
 * changed since the first of them was due, but for the sound RAM: the 68000 stores there without passing here. */
void saturn_sound_render(Saturn *s)
{
    const unsigned count = s->sound_due.count;
    s->sound_due.count = 0;
    if (!count) return;
    int16_t voice[32][SATURN_SOUND_BLOCK], efreg[SATURN_SOUND_BLOCK][16];
    int32_t mixs[SATURN_SOUND_BLOCK][16];
    int left[SATURN_SOUND_BLOCK] = {0}, right[SATURN_SOUND_BLOCK] = {0};
    START_CLOCK();
    const uint32_t playing = saturn_scsp_sound_render(s, voice, count);
    CHARGE(slots_ns);
#if defined(SATURN_PORT_SCOUT) && !defined(SATURN_FAITHFUL)
    /* A scout has no sound output: the voices went on (the driver reads where they are), nothing is mixed. */
    if (!s->audio) return;
#endif
    memset(mixs, 0, count * sizeof mixs[0]);
    memcpy(mixs[0], s->state.scsp_dsp.mixs, sizeof mixs[0]);
    for (uint32_t active = playing; active; active &= active - 1u) {
        const unsigned n = (unsigned)__builtin_ctz(active);
        const uint8_t *sl = s->state.scsp + n * 0x20u;
        /* Direct/DAC path: slot register $16 DISDL[7:5] / DIPAN[4:0]. */
        if (sl[0x16] >> 5 && s->audio) mix_block(left, right, voice[n], 1, sl[0x16] >> 5, sl[0x16], count);
        /* DSP input mixer: slot register $15 ISEL[6:3] / IMXL[2:0] (ST-077 figure 4.2). */
        const unsigned imxl = sl[0x15] & 7u;
        if (imxl) saturn_scsp_dsp_add_mix(mixs, (sl[0x15] >> 3) & 0x0fu, voice[n], imxl, count);
    }
    CHARGE(mix_ns);
    saturn_scsp_dsp_block(s, mixs, s->sound_due.cd, efreg, count);
    CHARGE(dsp_ns);
    if (!s->audio) return;

    /* DSP output mixer: EFREG0..15 are routed by slot 0..15 register $17;
       EXTS0/1 by slots 16/17. */
    for (unsigned n = 0; n < 18u; n++) {
        const uint8_t route = s->state.scsp[n * 0x20u + 0x17u];
        if (!(route >> 5)) continue;
        if (n < 16u) mix_block(left, right, &efreg[0][n], 16, route >> 5, route, count);
        else mix_block(left, right, &s->sound_due.cd[0][n - 16u], 2, route >> 5, route, count);
    }
    const int volume = s->state.scsp[0x401] & 15u, synthesis = s->hle && saturn_hle_active(s);
    for (unsigned k = 0; k < count; k++) {
        int l = clip_pcm(left[k] * volume / 15), r = clip_pcm(right[k] * volume / 15);
        if (synthesis) saturn_hle_sound_dsp(s, &l, &r);
        s->audio(s->user, (int16_t)l, (int16_t)r);
    }
    CHARGE(mix_ns);
}

/* One more sample is due.  The port renders them together: whoever touches what a sample reads settles them first
 * (saturn_sound_settle).  The synthesis that stands in for the BIOS driver writes the voices at any time: one by one. */
static void sound_sample(Saturn *s)
{
    int16_t *const cd = s->sound_due.cd[s->sound_due.count++];
    /* CD audio enters by EXTS0/1, at the sample clock both share */
    cd[0] = cd[1] = 0;
    s->cdda.playing = s->cdda.count && (s->cdda.playing || s->cdda.count > 1);   // a sector ahead: both clocks run at one rate
    if (s->cdda.playing) {
        memcpy(cd, s->cdda.pcm[s->cdda.head] + s->cdda.at * 2u, 2u * sizeof *cd);
        if (++s->cdda.at == 588u) { s->cdda.at = 0; s->cdda.head = (s->cdda.head + 1u) & 3u; s->cdda.count--; }
    }
#ifdef SATURN_PORT
    if (s->sound_due.count < SATURN_SOUND_BLOCK && !saturn_hle_sound_synthesis(s)) return;
#endif
    saturn_sound_render(s);
}

// The 68K runs at 11.2896 MHz whatever the master clock: 26.874 or 28.636 MHz in NTSC, 26.6875 or 28.4375 MHz in
// PAL (ST-169 table 1.1).  Millionths of a sound CPU cycle per master cycle.
static unsigned sound_clock_ratio(const Saturn *s)
{
    if (saturn_is_pal(s)) return s->state.smpc_dot352 ? 396998u : 423029u;   // 11289600 / 28437500, / 26687500
    return s->state.smpc_dot352 ? 394240u : 420092u;   // 11289600 * divisor (61, 65) / 1746818182 in millionths, as Saturnus smpc.cpp
}

// The 68K slice, in thousandths of a sound cycle (SATURN_SND_SLICE, in sound cycles, 64 by default): the master runs
// up to one slice between two sound ticks, so a short slice ends most instruction batches on the sound.
static int64_t snd_slice(void)
{
    static int64_t slice;
    if (!slice) {
        const long asked = getenv("SATURN_SND_SLICE") ? atol(getenv("SATURN_SND_SLICE")) : 64;
        slice = (asked > 0 && asked <= 65536 ? asked : 64) * 1000000;
    }
    return slice;
}

unsigned saturn_snd_deadline(const Saturn *s)
{
    if (!s->state.snd.on) return UINT32_MAX;
    if (reg16(s, 0x42c) & reg16(s, 0x42a) & 0x7ff) return 1;   // the interrupt line is asserted: raised again after every instruction
    const int64_t budget = (int64_t)s->state.snd.budget;   // negative: cycles the last slice ran over
    const unsigned ratio = sound_clock_ratio(s);
    return budget >= snd_slice() ? 1u : (unsigned)((uint64_t)(snd_slice() - budget) + ratio - 1) / ratio;
}

int saturn_snd_tick(Saturn *s, unsigned cycles)
{
    { static long at = -2; static int done; if (at == -2) at = getenv("DEEPEEL_SAT_SNDDUMP") ? atol(getenv("DEEPEEL_SAT_SNDDUMP")) : -1;
      if (at >= 0 && !done && (long)s->state.frame >= at) { done = 1; FILE *f = fopen(getenv("DEEPEEL_SAT_SNDDUMP_FILE") ? getenv("DEEPEEL_SAT_SNDDUMP_FILE") : "snd.bin", "wb"); if (f) { fwrite(s->state.sound, 1, sizeof s->state.sound, f); fclose(f); } } }
    if (!s->state.snd.on) return 0;
    COUNT(ticks);
    s->state.snd.budget += (int64_t)cycles * sound_clock_ratio(s);
    if (s->state.snd.budget < snd_slice()) return (reg16(s, 0x42c) & reg16(s, 0x42a) & 0x7ff) != 0;
    COUNT(slices);
    START_CLOCK();
    load_core(s);
    uint32_t before = core.cycles;
    if (dbg()) { static uint8_t prev; if (s->state.sound[0x700] != prev) { fprintf(stderr, "snd68kr: f%llu cmd700=%02x seen cyc=%u\n", (unsigned long long)s->state.frame, s->state.sound[0x700], before); prev = s->state.sound[0x700]; } }
    /* Slice by slice, each cut at the next sample: the sound CPU runs to the sample, then the sample is made.
     * A whole slice ran past it before, so the order of a register write and a sample depended on how the master's
     * ticks were cut (a wait loop skipped in one tick drew a different sound). */
    while (s->state.snd.budget >= snd_slice()) {   /* slice by slice, each cut at the next sample: the sound CPU runs to it, then the sample */
    uint32_t want = (uint32_t)(s->state.snd.budget / 1000000);
    if (want > (uint32_t)(snd_slice() / 1000000)) want = (uint32_t)(snd_slice() / 1000000);
    if (want > 256u - s->state.snd.sample_acc) want = 256u - s->state.snd.sample_acc;
    if (!want) want = 1;
    before = core.cycles;   /* each turn owes its own cycles only: a long tick made the sound CPU pay for all the turns before */
    run_core(s, want);
    const uint32_t run = core.cycles - before;   // whole instructions: the excess is owed by the next slice
    s->state.snd.budget -= (int64_t)run * 1000000;
    store_core(s);
    CHARGE(cpu_ns);
    if (dbg() && (s->state.frame & 63) == 0 && !(s->state.snd.budget & 1023)) fprintf(stderr, "snd: f%llu pc=%06x sr=%04x stopped=%d\n", (unsigned long long)s->state.frame, core.pc, core.sr, core.stopped);
    // one SCSP sample every 256 cycles: timers count samples through their 2^TxCTL prescalers and overflow into SCIPD/MCIPD
    s->state.snd.sample_acc += run;
    if (s->state.snd.sample_acc >= 256u) {
        s->state.snd.sample_acc -= 256u;
        COUNT(samples);
        sound_sample(s);
#ifdef SATURN_DEVICE_PROFILE
        stamp = device_now();   /* the render charged its own time */
#endif
        set16(s, 0x420, reg16(s, 0x420) | 0x400u);   // the sample interval interrupt (SCIPD/MCIPD bit 10) is raised every sample
        set16(s, 0x42c, reg16(s, 0x42c) | 0x400u);
        for (unsigned t = 0; t < 3; t++) {
            const unsigned r = 0x418u + 2 * t, ctl = s->state.scsp[r] & 7u;
            if (++s->state.snd.timer_div[t] < (1u << ctl)) continue;
            s->state.snd.timer_div[t] = 0;
            if (++s->state.scsp[r + 1] == 0) {
                COUNT(timers);
                if (dbg()) fprintf(stderr, "snd68kr: f%llu T%u hit cyc=%u pc=%06x\n", (unsigned long long)s->state.frame, t, (unsigned)core.cycles, (unsigned)core.pc);
                set16(s, 0x420, reg16(s, 0x420) | 1u << (6 + t));
                set16(s, 0x42c, reg16(s, 0x42c) | 1u << (6 + t));
            }
        }
        CHARGE(timer_ns);
    }
    }
    return (reg16(s, 0x42c) & reg16(s, 0x42a) & 0x7ff) != 0;
}
