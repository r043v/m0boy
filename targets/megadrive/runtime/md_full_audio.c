#include <stdio.h>
#include <stdlib.h>
#include "md_full.h"
#include "m0_divide.h"
#if MD_AUDIO_THREAD
#include "md_audio_thread.h"
#endif
#ifdef MD_TRACE
#include "md_trace.h"
#else
#define md_trace_z80_begin(m, z) ((void)0)
#define md_trace_z80_end(m) ((void)0)
#define md_trace_z80_observed(m) 0
#define md_trace_z80_rom_read(m, a) ((void)0)
#define md_trace_sound_store(m, addr, value) ((void)0)
#endif
#include <string.h>
/* desktop only: the partial coverage writes a file */
#if !defined(MD_TRACE) && (defined(__linux__) || defined(_WIN32) || defined(__APPLE__)) && \
    __has_include("m0_partial_cov.h")
#include "m0_partial_cov.h"
#define MD_Z80_COV 1
#endif

/* Z80 accesses to the 68000 bus (banked $8000-$FFFF) and to the fixed VDP
 * window ($7F00-$7FFF) go through the bus arbiter (/ZWAIT until /BG, gen-hw
 * 2.3 and Sega Genesis Technical Overview 4); hardware captures report 2-5
 * Z80 wait states, about 3 on average (Kabuto hardware notes).  Keep the
 * deterministic average: each such access costs three extra Z80 T-states.
 * The 68000-side stall is not modelled here (the two clocks meet only at
 * catch-up boundaries; see docs/platform/REC... journal). */
#ifndef MD_Z80_BUS_WAIT
#define MD_Z80_BUS_WAIT 3u
#endif
/* Gens charges no wait for these accesses: its film profile turns them off
 * (DP_MD_GENS_Z80NOWAIT), else the sound driver drifts and the film with it. */
static unsigned bus_wait(void) {
    static int w = -1;
    if (w < 0) w = getenv("DP_MD_GENS_Z80NOWAIT") ? 0 : (int)MD_Z80_BUS_WAIT;
    return (unsigned)w;
}
/* One clock for every sound part: the master clock (NTSC or PAL). The 68000 and the
 * YM2612 run at master/7, the Z80 and the PSG at master/15. The YM2612 makes
 * one sample every 144 of its clocks, the PSG ticks every 16 of its own.
 * The chip functions and the output pipe live in md_audio_core.h, shared
 * with the journal replayer. */
enum {
    VINT_LENGTH = 228 * 15,
    FM_MASTER = MD_FM_SPAN, PSG_MASTER = MD_PSG_SPAN,
};

static inline uint32_t frame_master(const MdFull *m) { return md_frame_lines(m) * 3420u; }
static inline uint32_t master_hz(const MdFull *m) { return md_audio_hz(m->mul_fixed & MD_PAL); }

static uint64_t m68k_time(const MdFull *m) {
    return (uint64_t)m->frames * frame_master(m) + (uint64_t)m->frame_cycles * 7u;
}


/* ---- FM samples, mixing and resampling --------------------------------- */

/* Produces every FM sample that ends at or before master clock `until`.
 * Output frame k sits at k * master_hz (scaled by MD_AUDIO_RATE); that
 * position is tracked in audio.next, so a sample emits without any
 * division or 64-bit product — the FM step adds a constant span.  The FM
 * samples come from the chip (md_chip.h) in blocks, its dated writes
 * applied at their sample. */
static void audio_run(MdFull *m, uint64_t until) {
#if defined(MD_PERF)
    if (m->no_audio) return;
#endif
    while (m->audio.time + FM_MASTER <= until) {
        unsigned n = (unsigned)((until - m->audio.time) / FM_MASTER);
        if (n > 256u) n = 256u;
        int fm[2 * 256];
#if defined(MD_PERF)
        MD_PERF_ADD_N(m, p_ym, n);
        if (m->no_ym) md_chip_skip(&m->chip, n);
        else
#endif
        md_chip_render(&m->chip, n, fm);
        /* the whole block at once: the PSG spans, the 3/4 mix, the
         * resampler and the DC removal — the frame loop without a
         * division */
        unsigned psg_ticks = 0;
#if defined(MD_PERF)
        if (m->no_mix) {   /* the resampler keeps its schedule, the frames are dropped */
            for (unsigned i = 0; i < n; ++i) {
                if (!m->no_psg) MD_PERF_ADD_N(m, p_psg, md_audio_psg_ticks(&m->audio));
                const uint64_t start = m->audio.time * MD_AUDIO_RATE;
                for (; m->audio.next <= start + (uint64_t)FM_MASTER * MD_AUDIO_RATE; m->audio.next += master_hz(m))
                    ++m->p_mix;
                m->audio.time += FM_MASTER;
            }
        } else
            m->p_mix += md_audio_pipe_block(&m->audio, m->no_psg ? NULL : &m->psg, n, fm,
                                            master_hz(m), &psg_ticks);
#else
        md_audio_pipe_block(&m->audio, &m->psg, n, fm, master_hz(m), &psg_ticks);
#endif
        MD_PERF_ADD_N(m, p_psg, psg_ticks);
    }
}

/* ---- Z80 and its bus --------------------------------------------------- */

static unsigned z80tab_from = ~0u;   /* frame from which DP_MD_GENS_Z80TAB=<frame> applies (seamless: both timelines agree at a frame start) */
static uint64_t z80tab_now;
static int z80tab_on(void) { static int on = -1; if (on < 0) { on = getenv("DP_MD_GENS_Z80TAB") != NULL; if (on) z80tab_from = (unsigned)atoi(getenv("DP_MD_GENS_Z80TAB")); } return on && z80tab_now >= z80tab_from; }
/* DP_MD_GENS_Z80TAB: Gens' Z80 timeline, 228 Z80 cycles per 488-cycle 68000 line, the Z80 position being the line end less
 * (int)(remaining 68000 cycles * 7 / 15) (Z80_M68K_Cycle_Tab). */
/* DP_MD_GENS_Z80PHASE=<n>: the frame (V-int) starts n 68000 cycles into a Gens line (Gens: 128, the V-int line runs to
 * Cycles_M68K - 360); the Z80 count is rebased so that the frame start stays Z80 cycle 0. */
static uint32_t z80tab_phase(void) { static int ph = -1; if (ph < 0) ph = getenv("DP_MD_GENS_Z80PHASE") ? atoi(getenv("DP_MD_GENS_Z80PHASE")) : 0; return (uint32_t)ph; }
static uint32_t z80tab_base(void) {
    static int b = -1;
    if (b < 0) { const uint32_t ph = z80tab_phase(); b = ph ? (int)(228u - (488u - ph) * 7u / 15u) : 0; }
    return (uint32_t)b;
}
static uint64_t z80_target(uint64_t until, uint32_t fm) {
    if (!z80tab_on()) { static int rn = -1; if (rn < 0) rn = getenv("DP_MD_GENS_ZRND") ? atoi(getenv("DP_MD_GENS_ZRND")) : 0; return (until + (uint64_t)rn) / 15u; }   /* ZRND: rounding experiment */
    const uint64_t f = until / fm, r = until % fm;
    if (r == 0u) return f * (fm / 15u);
    if (r % 7u) return f * (fm / 15u) + r / 15u;
    const uint32_t ph = z80tab_phase(), fc = (uint32_t)(r / 7u) + ph, L = (fc - 1u) / 488u, rem = 488u * (L + 1u) - fc;
    return f * (fm / 15u) + 228u * (L + 1u) - (uint32_t)((uint64_t)rem * 7u / 15u) - z80tab_base();
}
static uint64_t z80_master(uint64_t c, uint32_t fm) {
    if (!z80tab_on()) return c * 15u;
    const uint64_t f = c / (fm / 15u); const uint32_t k = (uint32_t)(c % (fm / 15u));
    if (!k) return f * fm;
    const uint32_t ph = z80tab_phase(), kk = k + z80tab_base(), L = (kk - 1u) / 228u, kz = kk - 228u * L, q = 228u - kz, rem = (q * 15u + 6u) / 7u, fc = 488u * (L + 1u) - rem - ph;
    return f * fm + (uint64_t)fc * 7u;
}
static uint64_t z80_time(const MdFull *m) { return z80_master(m->sound_cpu.cycles, frame_master(m)); }

/* Gens (mdZ80) instruction lengths that differ from the Z80: the TAS
 * compatibility profile (DP_MD_GENS_Z80TIME) charges them as Gens does, the
 * hardware path keeps the real ones. DJNZ not taken 10 (8), RET cc taken
 * 17 (11), INC/DEC (IX+d) 26 (23), DDCB rotates and shifts 27 (23),
 * undocumented DDCB BIT on a register 12 (20), CPIR/CPDR leaving 18 (16),
 * undefined ED opcodes 4 (8). */
static int gens_z80time(void) { static int on = -1; if (on < 0) on = getenv("DP_MD_GENS_Z80TIME") != NULL; return on; }
static int ed_undefined(uint8_t op) {
    if (op < 0x40u || op >= 0xc0u) return 1;
    if (op < 0x80u) return op == 0x77u || op == 0x7fu;
    return op < 0xa0u || (op & 0x04u);
}
typedef struct { uint16_t pc, len; uint8_t op, b, ix; } GensStep;
static int gens_pre(const z80_t *z, GensStep *g) {
    if (!gens_z80time() || z->nmi || z->halted || (z->irq && z->iff1 && !z->ei_delay)) return 0;
    g->pc = z->pc; g->b = z->b; g->op = z->read(z->user, g->pc); g->len = 1u;
    g->ix = g->op == 0xddu || g->op == 0xfdu;
    if (g->ix) { g->op = z->read(z->user, (uint16_t)(g->pc + 1u)); g->len = 2u; }
    return 1;
}
static int ld_re;   /* diagnostic: chunk re-entries inside the running LDIR */
/* Clocks Gens charges beyond (or short of) the step that just ran. */
static int gens_post(z80_t *z, const GensStep *g) {
    int extra = 0;
    if (z->fault) return 0;
    if (g->op == 0x10u) { if (g->b == 1u) extra = 2; }
    else if ((g->op & 0xc7u) == 0xc0u) { if (z->pc != (uint16_t)(g->pc + g->len)) extra = 6; }
    else if (g->ix && (g->op == 0x34u || g->op == 0x35u)) extra = 3;
    else if (g->ix && g->op == 0xcbu) {
        const uint8_t o4 = z->read(z->user, (uint16_t)(g->pc + 3u));
        if (o4 < 0x40u) extra = 4; else if (o4 < 0x80u && (o4 & 7u) != 6u) extra = -8;
    } else if (!g->ix && g->op == 0xedu) {
        const uint8_t o2 = z->read(z->user, (uint16_t)(g->pc + 1u));
        { static int mn = -2, dl = 0;   /* DP_MD_GENS_Z80LDIR: an LDIR that spans two chunk re-entries finishes one iteration (21 clocks) early in Gens; DP_MD_LDRE=min:delta overrides (experiments) */
          if (mn == -2) { const char *e = getenv("DP_MD_LDRE"); mn = e ? atoi(e) : getenv("DP_MD_GENS_Z80LDIR") ? 2 : -1; const char *c = e ? strchr(e, ':') : NULL; dl = c ? atoi(c + 1) : -21; }
          if (mn >= 0 && o2 == 0xb0u && z->pc != g->pc && ld_re >= mn) extra += dl; }
        if ((o2 == 0xb1u || o2 == 0xb9u) && z->pc != g->pc) extra = 2;
        else if (ed_undefined(o2)) extra = -4;
    }
    { static int on = -1, nt = 0; static unsigned tk[8]; static int td[8], tf[8];   /* diagnostic: DP_MD_ZADJ=xxxx:delta[:f],... (xxxx = first two opcode bytes, f = only when the instruction completes) */
      if (on < 0) { on = 0; const char *e = getenv("DP_MD_ZADJ"); while (e && *e && nt < 8) { unsigned k; int d, f = 0, n = 0; if (sscanf(e, "%x:%d%n", &k, &d, &n) < 2) break; e += n; if (*e == ':') { f = 1; ++e; if (*e == 'f') ++e; } tk[nt] = k; td[nt] = d; tf[nt] = f; ++nt; on = 1; if (*e == ',') ++e; else break; } }
      if (on) { const unsigned k2 = ((unsigned)z->read(z->user, g->pc) << 8) | z->read(z->user, (uint16_t)(g->pc + 1u));
        static int fr = -2, fr2 = -3; if (fr == -2) { fr = getenv("DP_MD_ZADJ_FR") ? atoi(getenv("DP_MD_ZADJ_FR")) : -1; fr2 = getenv("DP_MD_ZADJ_FR2") ? atoi(getenv("DP_MD_ZADJ_FR2")) : -3; }
        for (int i = 0; i < nt; ++i) if ((tk[i] >= 0x10000u ? tk[i] == (0x10000u | g->pc) : tk[i] == k2) && (!tf[i] || z->pc != g->pc) && (fr < 0 || (int)z80tab_now == fr || (int)z80tab_now == fr2)) { extra += td[i]; if (getenv("DP_MD_ZADJ_V")) fprintf(stderr, "ZADJ fr=%u pc=%04x d=%d\n", (unsigned)z80tab_now, g->pc, td[i]); } } }
    z->cycles = (uint64_t)((int64_t)z->cycles + extra);
    return extra * 15;
}

/* DP_MD_GENS_Z80LATCH: mdZ80 latches /INT (IntLine) when Gens raises it, 60 Z80 cycles into the V-int line, and keeps it
 * until the Z80 takes it: through DI, a held bus or a stopped Z80; the Z80 itself only drops a one-line level. */
static int gens_latch(void) { static int on = -1; if (on < 0) on = getenv("DP_MD_GENS_Z80LATCH") != NULL; return on; }
static void int_latch(MdFull *m, uint64_t zc) {
    if (!gens_latch()) return;
    if (m->z80_int_at && zc < m->z80_int_at) return;
    if (m->z80_int_at) m->z80_int_latch = 1;
    m->z80_int_at = zc / (frame_master(m) / 15u) * (frame_master(m) / 15u) + 60u;
    if (m->z80_int_at <= zc) m->z80_int_at += frame_master(m) / 15u;
}

static uint8_t zread(void *user, uint16_t addr);
static void zwrite(void *user, uint16_t addr, uint8_t value);

/* The shared fast path, with the sound CPU's RAM read and written in place:
 * only an access outside it needs the machine's clock. */
static inline uint8_t z80_load(z80_t *z, uint16_t addr) {
    return addr < 0x4000u ? ((MdFull *)z->user)->zram[addr & 0x1fffu] : zread(z->user, addr);
}
static inline void z80_save(z80_t *z, uint16_t addr, uint8_t value) {
    static int logged = -1;
    if (__builtin_expect(logged < 0, 0)) logged = getenv("DP_MD_W2ELOG") != NULL;
    if (addr < 0x4000u && !logged) ((MdFull *)z->user)->zram[addr & 0x1fffu] = value;
    else zwrite(z->user, addr, value);
}
#define Z80_NATIVE_READ z80_load
#define Z80_NATIVE_WRITE z80_save
#define Z80_FAST_FETCH(a) z80_load(c, (a))
#include "z80_ops.h"
#include "z80_fast.h"

static void z80_note(MdFull *m) {
    z80_t *z = &m->sound_cpu;
    z80_decoded_t d;
    const uint16_t base = z->pc & 0x1fffu;
    if (z->pc >= 0x4000u || !z80_decode(z, &d) || d.length > 4 || base + d.length > 0x2000u) return;
    uint32_t h = z->pc;
    for (unsigned k = 0; k < d.length; k++) h = (h ^ m->zram[base + k]) * 0x01000193u;
    for (unsigned probe = 0; probe < 64; probe++) {
        struct MdZ80Seen *e = &m->z80_seen[(h + probe) % MD_Z80_SEEN];
        if (!e->length) {
            e->pc = z->pc;
            e->length = (uint8_t)d.length;
            memcpy(e->bytes, m->zram + base, d.length);
            return;
        }
        if (e->pc == z->pc && e->length == d.length && !memcmp(e->bytes, m->zram + base, d.length)) return;
    }
}

#ifdef MD_Z80_COV
/* An instruction the sound Z80 interprets from its RAM, in deepeel's v1:
 * the line names the RAM address and carries the instruction's bytes in ~. */
static void z80_cov_report(MdFull *m) {
    z80_t *z = &m->sound_cpu;
    const uint16_t pc = z->pc;
    const uint16_t base = pc & 0x1fffu;
    if (pc >= 0x4000u || z80_takes_interrupt(z) || !m0_cov_on("# deepeel md coverage v1: bank offset flags hits @address ~context\n")) return;
    z80_decoded_t d;
    if (!z80_decode(z, &d) || d.length < 1 || d.length > 4 || base + d.length > 0x2000u) return;
    uint64_t h = 1469598103934665603ull ^ pc;
    for (unsigned k = 0; k < d.length; k++) h = (h ^ m->zram[base + k]) * 1099511628211ull;
    if (!m0_cov_fresh(h | 1)) return;
    m0_cov_add_z80_v1(pc, 1u | 32u, m->zram + base, d.length);
}
#endif

static void z80_run(MdFull *m, uint64_t until) {
    z80_t *z = &m->sound_cpu;
#if defined(MD_PERF)
    if (m->no_z80) return;
#endif
    const uint32_t fm = frame_master(m);
    const uint64_t target = z80_target(until, frame_master(m));
    if (!m->z80_reset || m->z80_bus || z->fault) {
        if (z->cycles < target) z->cycles = target;
        int_latch(m, z->cycles);
        return;
    }
    /* /INT is held for about one line from the start of vertical blank;
     * the frame phase advances by each step's own clocks (a step is far
     * below one frame, so one conditional subtract keeps the modulo). */
    uint32_t at = (uint32_t)(z80_time(m) % fm);
    const uint32_t vint_master = m->gpgx_bus ? (md_active_lines(m) + 1u) * 3420u + 788u : 0u;
    static int irq_off = -1;   /* DP_MD_GENS_Z80IRQ: Gens raises /INT 168 Z80 cycles before the end of its V-int line (60 cycles in), not at its start */
    if (irq_off < 0) irq_off = getenv("DP_MD_GENS_Z80IRQ") ? 60 * 15 : 0;
    static int ldadj = -1, ldpend = 0; if (ldadj < 0) ldadj = getenv("DP_MD_LDIRADJ") ? atoi(getenv("DP_MD_LDIRADJ")) : 0;   /* diagnostic */
    if (ldpend) { ldpend = 0; z->cycles = (uint64_t)((int64_t)z->cycles + ldadj); }
    { const int nowld = z->read(z->user, z->pc) == 0xedu && z->read(z->user, (uint16_t)(z->pc + 1u)) == 0xb0u; if (nowld) ++ld_re; else ld_re = 0; }
    static int traced = -1;
    if (traced < 0) traced = gens_latch() || gens_z80time() || getenv("DP_MD_ZTRACE") != NULL;
#if !defined(MD_PERF)
    if (!traced && !md_trace_z80_observed(m))
        while (z->cycles < target && !z->fault) {
            z->irq = at >= vint_master + irq_off && at < vint_master + VINT_LENGTH;
            if (m->z80_native && !(z->nmi | z->halted | z->ei_delay) && !(z->irq && z->iff1)) {
                /* translated code, up to the run's end or the next /INT edge */
                const uint32_t edge = z->irq ? vint_master + VINT_LENGTH : vint_master + irq_off;
                uint64_t stop = z->cycles + ((at < edge ? edge - at : fm - at + edge) + 14u) / 15u;
                if (stop > target) stop = target;
                const uint64_t before = z->cycles;
                m->z80_native(z, m->zram, stop);
                if (z->cycles != before) {
                    at = (uint32_t)((at + (z->cycles - before) * 15u) % fm);
                    continue;
                }
            }
            if (__builtin_expect(m->z80_seen != NULL, 0)) z80_note(m);
#ifdef MD_Z80_COV
            z80_cov_report(m);
#endif
            const uint16_t from = z->pc;
            const uint64_t zc0 = z->cycles;
            (void)z80_step_fast(z);
            at += (uint32_t)((z->cycles - zc0) * 15u);
            if (at >= fm) at -= fm;
            if (z->pc > from || z->cycles >= target) continue;
            /* a waiting loop: nothing can change before the 68000 gets the
             * bus again (past `target`) or /INT rises */
            const uint32_t rise = vint_master + irq_off;
            if (at >= rise && at < vint_master + VINT_LENGTH) continue;
            uint64_t room = (at < rise ? rise - at : fm - at + rise) / 15u;
            if (room > target - z->cycles) room = target - z->cycles;
            z->irq = 0;
            at += z80_idle(z, (unsigned)room, 0x4000u) * 15u;
            if (at >= fm) at -= fm;
        }
#endif
    while (z->cycles < target && !z->fault) {
        int taken = 0;
        if (gens_latch()) { int_latch(m, z->cycles); z->irq = m->z80_int_latch; taken = z->irq && z->iff1 && !z->ei_delay && !z->nmi; }
        else z->irq = at >= vint_master + irq_off && at < vint_master + VINT_LENGTH;
        GensStep gs; const int gens = gens_pre(z, &gs);
        { static int zt = -1; if (zt < 0) zt = getenv("DP_MD_ZTRACE") ? atoi(getenv("DP_MD_ZTRACE")) : 0;   /* diagnostic: Z80 instruction trace of one frame */
          if (zt && m->frames == (unsigned)zt) fprintf(stderr, "ZT %llu %04x hl=%04x de=%04x bc=%04x\n", (unsigned long long)(z->cycles - (uint64_t)m->frames * 59736u), (unsigned)z->pc, (unsigned)z->hl, (unsigned)z->de, (unsigned)z->bc); }
        if (__builtin_expect(m->z80_seen != NULL, 0)) z80_note(m);
#ifdef MD_Z80_COV
        z80_cov_report(m);
#endif
        md_trace_z80_begin(m, z);
        { const uint64_t zc0 = z->cycles; (void)z80_step(z); md_trace_z80_end(m);
          at += (uint32_t)((z->cycles - zc0) * 15u); }
        if (taken) m->z80_int_latch = 0;
        if (gens) { const int32_t t = (int32_t)at + gens_post(z, &gs); at = (uint32_t)(t < 0 ? t + (int32_t)fm : t); }
        MD_PERF_ADD(m, p_z80);
        if (at >= fm) at -= fm;
    }
    if (ldadj && z->read(z->user, z->pc) == 0xedu && (z->read(z->user, (uint16_t)(z->pc + 1u)) & 0xf7u) == 0xb0u) ldpend = 1;
    z->irq = 0;
}

static void sound_store(MdFull *m, uint16_t addr, uint8_t value, uint64_t at) {
    md_trace_sound_store(m, addr, value);
    if (addr < 0x4000u) {
        { static int lg = -1; if (lg < 0) lg = getenv("DP_MD_W2ELOG") ? atoi(getenv("DP_MD_W2ELOG")) : 0;   /* diagnostic: Z80 writes of $2E/$1FFD */
          if (lg && (addr == 0x2eu || addr == 0x1ffdu) && m->frames >= (unsigned)lg && m->frames < (unsigned)lg + 3u)
            fprintf(stderr, "W2E f=%u zc=%llu a=%04x v=%02x\n", (unsigned)m->frames, (unsigned long long)m->sound_cpu.cycles, addr, value); }
        m->zram[addr & 0x1fffu] = value; return; }
    if (addr < 0x6000u) {
        uint64_t date = at / FM_MASTER;
#if MD_PORT
        /* the true port: the writes accumulate dated, nothing renders —
         * the frame-end block applies them at their samples.  A clock
         * that stepped back (the compatibility profiles' odometers) dates
         * at the renders, which is where the immediate path applied it. */
        if (date < m->audio.time / FM_MASTER) date = m->audio.time / FM_MASTER;
        const unsigned bank = (addr >> 1) & 1u;
        if (!(addr & 1u)) m->chip.ym.addr[bank] = value;
        else {
            if (m->ym_log) m->ym_log(m->ym_log_user, date, bank, m->chip.ym.addr[bank], value);
#if MD_AUDIO_THREAD
            /* the second core renders: the write joins the ring for the
             * audio task's chip, this one keeps the status stream */
            md_audio_thread_post_ym(date, bank, m->chip.ym.addr[bank], value);
            md_audio_thread_status_post(&m->chip, date, bank, m->chip.ym.addr[bank], value);
#else
            md_chip_post(&m->chip, date, bank, m->chip.ym.addr[bank], value);
#endif
            m->chip.ym.busy_until = at + 32u * 6u * 7u;   /* 32 internal clocks of fM/6 */
        }
        return;
#else
        audio_run(m, at);
        const unsigned bank = (addr >> 1) & 1u;
        if (!(addr & 1u)) m->chip.ym.addr[bank] = value;
        else {
            if (m->ym_log) m->ym_log(m->ym_log_user, date, bank, m->chip.ym.addr[bank], value);
            md_chip_write(&m->chip, date, bank, m->chip.ym.addr[bank], value);
            m->chip.ym.busy_until = at + 32u * 6u * 7u;   /* 32 internal clocks of fM/6 */
        }
        return;
#endif
    }
    if (addr < 0x6100u) {
        m->z80_bank = ((m->z80_bank >> 1) | ((uint32_t)(value & 1u) << 23)) & 0xff8000u;
        return;
    }
    if ((addr & 0xfff9u) == 0x7f11u) {
#if MD_PORT
        uint64_t pdate = at / FM_MASTER;
        if (pdate < m->audio.time / FM_MASTER) pdate = m->audio.time / FM_MASTER;
#if MD_AUDIO_THREAD
        md_audio_thread_post_psg_event(pdate, value);
#else
        md_audio_psg_post(&m->audio, &m->psg, pdate, value);
#endif
        if (m->snd_log) m->snd_log(m->snd_log_user, pdate, MD_SND_LOG_PSG, value);
#else
        audio_run(m, at);
        if (m->snd_log) m->snd_log(m->snd_log_user, at / FM_MASTER, MD_SND_LOG_PSG, value);
        md_psg_write(&m->psg, value);
#endif
    }
}

static uint8_t sound_load(MdFull *m, uint16_t addr, uint64_t at) {
    if (addr < 0x4000u) return m->zram[addr & 0x1fffu];
    if (addr < 0x6000u) {
#if !MD_PORT
        audio_run(m, at);
#endif
        /* The chip's writes dated this sample apply (the machine's did at
         * issue); the busy flag stays the machine's clock.  The date is
         * the clock's sample either way: the immediate path just rendered
         * to it, the port's reads compute there without rendering, the
         * accumulation stands. */
        const uint8_t status = md_chip_status(&m->chip, at / FM_MASTER);
        return (uint8_t)(status | (!m->gens_dma && !m->gpgx_bus && at < m->chip.ym.busy_until ? 0x80u : 0u));
    }
    return 0xff;
}

static uint8_t zread(void *user, uint16_t addr) {
    MdFull *m = (MdFull *)user;
    if (addr >= 0x8000u || (addr >= 0x7f00u && addr < 0x8000u)) m->sound_cpu.cycles += bus_wait();
    if (addr >= 0x8000u) {
        const uint32_t a = (m->z80_bank | (addr & 0x7fffu)) & 0xffffffu;
        const uint32_t at = md_rom_at(m, a);
        if (at < md_rom_size) { md_trace_z80_rom_read(m, a); return md_rom[at]; }
        if (a >= 0xff0000u) return m->ram[a & 0xffffu];
        return 0xff;
    }
#if MD_PORT
    /* the writes are taken at once: the driver does not wait on the chip
     * (the 68000 keeps the flag, its waits pace the game) */
    if (addr >= 0x4000u && addr < 0x6000u) return (uint8_t)(sound_load(m, addr, z80_time(m)) & 0x7fu);
#endif
    return sound_load(m, addr, z80_time(m));
}
static void zwrite(void *user, uint16_t addr, uint8_t value) {
    MdFull *m = (MdFull *)user;
    if (addr >= 0x8000u || (addr >= 0x7f00u && addr < 0x8000u)) m->sound_cpu.cycles += bus_wait();
    if (addr >= 0x8000u) {
        const uint32_t a = (m->z80_bank | (addr & 0x7fffu)) & 0xffffffu;
        if (a >= 0xff0000u) m->ram[a & 0xffffu] = value;
        else if ((a & 0xffffe0u) == 0xc00000u && (a & 0x19u) == 0x11u) sound_store(m, 0x7f11u, value, z80_time(m));
        return;
    }
    sound_store(m, addr, value, z80_time(m));
}
static uint8_t zin(void *user, uint16_t port) { (void)user; (void)port; return 0xff; }
static void zout(void *user, uint16_t port, uint8_t value) { (void)user; (void)port; (void)value; }

void md_full_audio_reset(MdFull *m) {
    m->sound_cpu.user = m;
    m->sound_cpu.read = zread;
    m->sound_cpu.write = zwrite;
    m->sound_cpu.in = zin;
    m->sound_cpu.out = zout;
    z80_reset(&m->sound_cpu);
    m->sound_cpu.cycles = 0;
    m->z80_reset = 0;
    md_chip_reset(&m->chip);
    md_psg_reset(&m->psg);
    md_audio_pipe_reset(&m->audio, m->mul_fixed & MD_PAL);
}

/* 68000 side: the Z80 and the sound chips first catch up with its clock. */
void md_full_sound_write(MdFull *m, uint32_t addr, uint8_t value) {
    const uint64_t now = m68k_time(m);
    { static int lz = -1; if (lz < 0) lz = getenv("DP_MD_GENS_ZLAZYW") != NULL;   /* Gens does not run the Z80 before a 68000 write to Z80 RAM */
      if (!(lz && (addr & 0xffffu) < 0x4000u)) z80_run(m, now); }
    sound_store(m, (uint16_t)addr, value, now);
}
uint8_t md_full_sound_read(MdFull *m, uint32_t addr) {
    const uint64_t now = m68k_time(m);
    z80_run(m, now);
    { static FILE *fa = (FILE *)1; static unsigned lf = ~0u;   /* diagnostic: DP_MD_FFDALL=<file>, flag and $2E at each 68000 read of $A01FFD, one line per V-int */
      if (fa == (FILE *)1) fa = getenv("DP_MD_FFDALL") ? fopen(getenv("DP_MD_FFDALL"), "w") : NULL;
      if (fa && (addr & 0xffffu) == 0x1ffdu) { if (m->frames != lf) { fprintf(fa, "%s%u", lf == ~0u ? "" : "\n", (unsigned)m->frames - 294u); lf = m->frames; } fprintf(fa, " %02x%02x:%x", m->zram[0x1ffd], m->zram[0x2e], (unsigned)m->pc); } }
    { static int nf = -1, k = 0; if (nf < 0) nf = getenv("DP_MD_FFDN") ? atoi(getenv("DP_MD_FFDN")) : 0;   /* diagnostic: first N reads of $A01FFD */
      if (nf && (addr & 0xffffu) == 0x1ffdu && k < nf) { fprintf(stderr, "FN %d fr=%u line=%u fc=%u zpc=%04x zc=%llu fl=%02x 2e=%02x sp=%06x r0=%08x r1=%08x ", k++, (unsigned)m->frames, (unsigned)m->line, (unsigned)m->frame_cycles, (unsigned)m->sound_cpu.pc,
          (unsigned long long)m->sound_cpu.cycles, m->zram[0x1ffd], m->zram[0x2e], (unsigned)m->a[7], (unsigned)md_full_read32(m, m->a[7]), (unsigned)md_full_read32(m, m->a[7] + 4u)); for (unsigned a = 0x1ff0u; a < 0x2000u; a++) fprintf(stderr, "%02x", m->zram[a]); fprintf(stderr, "\n"); } }
    { static int zd = -1; if (zd < 0) zd = getenv("DP_MD_ZDUMP") ? atoi(getenv("DP_MD_ZDUMP")) : 0;   /* diagnostic: Z80 RAM at the first $A01FFD read of frame N */
      if (zd > 0 && m->frames == (unsigned)zd) { FILE *f = fopen("zram.bin", "wb"); if (f) { fwrite(m->zram, 1, 0x2000, f); fclose(f); } zd = 0; } }
    { static int lg = -1; if (lg < 0) lg = getenv("DP_MD_FFDLOG") ? atoi(getenv("DP_MD_FFDLOG")) : 0;   /* diagnostic */
      if (lg && (addr & 0xffffu) == 0x1ffdu && m->frames >= (unsigned)lg && m->frames < (unsigned)lg + 3u)
        fprintf(stderr, "FFD f=%u line=%u fc=%u zc=%llu zpc=%04x v=%02x 2e=%02x\n", (unsigned)m->frames, (unsigned)m->line, (unsigned)m->frame_cycles,
                (unsigned long long)(m->sound_cpu.cycles - (uint64_t)m->frames * 59736u), (unsigned)m->sound_cpu.pc, m->zram[0x1ffd], m->zram[0x2e]); }
    return sound_load(m, (uint16_t)addr, now);
}

/* reset_line 0: bus request (A11100), 1: reset (A11200, 1 = running). */
void md_full_sound_control(MdFull *m, unsigned reset_line, uint8_t value) {
    uint64_t now = m68k_time(m);
    static int gstart = -1;   /* DP_MD_GENS_Z80START: Starscream's odometer in a write is the instruction's start; a skip sets the Z80 odometer exactly (may go back) */
    if (gstart < 0) { const char *e = getenv("DP_MD_GENS_Z80START"); gstart = !e || strcmp(e, "0") == 0 ? 0 : *e == 's' ? 2 : *e == 'e' ? 3 : 1; }
    if (gstart) {   /* diagnostic modes: 's' only the skip (Set_Odo) uses the instruction start, 'e' only the catch-up (Exec) */
        const uint32_t spent = (uint32_t)(m->cycles - m->insn_cycles);
        const int skip = !m->z80_reset || m->z80_bus || m->sound_cpu.fault;
        if (gstart == 1 || (gstart == 2 && skip) || (gstart == 3 && !skip)) now -= (uint64_t)spent * 7u;
        { static int rb = -1; if (rb < 0) rb = getenv("DP_MD_RELBACK") ? atoi(getenv("DP_MD_RELBACK")) : 0;   /* diagnostic: a release sets the Z80 clock N 68000 cycles earlier */
          if (rb && skip && !reset_line && !value && !(getenv("DP_MD_RELBACK_FR") && m->frames != (unsigned)atoi(getenv("DP_MD_RELBACK_FR")))) now -= (uint64_t)rb * 7u; }
        { static int qb = 0, qi = 0; if (!qi) { qi = 1; qb = getenv("DP_MD_REQBACK") ? atoi(getenv("DP_MD_REQBACK")) : 0; }   /* diagnostic: a bus request catches the Z80 up to a clock N 68000 cycles earlier (N may be negative) */
          if (qb && !skip && !reset_line && value) now -= (uint64_t)((int64_t)qb * 7); }
        if (skip) { m->sound_cpu.cycles = z80_target(now, frame_master(m)); int_latch(m, m->sound_cpu.cycles); }
        else z80_run(m, now);
    } else { static int rb = -1; if (rb < 0) rb = getenv("DP_MD_RELBACK") ? atoi(getenv("DP_MD_RELBACK")) : 0;   /* diagnostic: release sets the Z80 clock N 68000 cycles earlier (may go back) */
        const int rel = !reset_line && !value && rb && !(getenv("DP_MD_RELBACK_FR") && m->frames != (unsigned)atoi(getenv("DP_MD_RELBACK_FR")));
        z80_run(m, now);
        if (getenv("DP_MD_RELBACK_V") && m->frames >= 12760u && m->frames < 12770u) fprintf(stderr, "CTL rl=%u v=%u rb=%d rel=%d\n", reset_line, (unsigned)value, rb, rel);
        if (rel && getenv("DP_MD_RELBACK_V")) fprintf(stderr, "REL f=%u zc=%llu\n", (unsigned)m->frames, (unsigned long long)m->sound_cpu.cycles);
        if (rel && !m->sound_cpu.fault) { m->sound_cpu.cycles = z80_target(now - (uint64_t)rb * 7u, frame_master(m)); int_latch(m, m->sound_cpu.cycles); } }
    { static int zd2 = -1, zn = 0, zk = 0; if (zd2 < 0) { zd2 = getenv("DP_MD_ZDUMPREQ") ? atoi(getenv("DP_MD_ZDUMPREQ")) : 0; zn = getenv("DP_MD_ZDUMPN") ? atoi(getenv("DP_MD_ZDUMPN")) : 0; }   /* diagnostic: Z80 RAM at the Nth bus request of frame */
      if (zd2 > 0 && !reset_line && value && m->frames == (unsigned)zd2 && zk++ == zn) { FILE *f = fopen("zramreq.bin", "wb"); if (f) { fwrite(m->zram, 1, 0x2000, f); fclose(f); } } }
    { static int lg = -1; if (lg < 0) lg = getenv("DP_MD_FFDLOG") ? atoi(getenv("DP_MD_FFDLOG")) : 0;   /* diagnostic */
      static unsigned ln = 0; if (!ln) ln = getenv("DP_MD_FFDLOG_N") ? (unsigned)atoi(getenv("DP_MD_FFDLOG_N")) : 2u;
      if (lg && m->frames >= (unsigned)lg && m->frames < (unsigned)lg + ln)
        fprintf(stderr, "BUS f=%u line=%u fc=%u ins=%u sp=%u r=%u v=%u zc=%llu zpc=%04x pc=%06x\n", (unsigned)m->frames, (unsigned)m->line, (unsigned)m->frame_cycles, (unsigned)m->insn_cycles, (unsigned)(m->cycles - m->insn_cycles), reset_line, value,
                (unsigned long long)(m->sound_cpu.cycles - (uint64_t)m->frames * 59736u), (unsigned)m->sound_cpu.pc, (unsigned)m->pc); }
    if (!reset_line) {
        if (value) { m->busreq_st = !m->z80_bus; m->busreq_cnt = m->insn_cycles; }   /* Gens: bus granted CYCLE_FOR_TAKE_Z80_BUS_GENESIS (16) cycles after the request */
        m->z80_bus = value;
        return;
    }
    if (value && !m->z80_reset) {
        const uint64_t cycles = m->sound_cpu.cycles;
        z80_reset(&m->sound_cpu);
        m->sound_cpu.cycles = cycles;
        m->z80_int_latch = 0;
    } else if (!value && m->z80_reset) {
        /* The YM2612 shares the Z80 reset line: the writes still queued
         * apply first (the machine's did at issue), then the chip resets. */
#if MD_AUDIO_THREAD
        /* the audio core renders the queued writes to the clock, then
         * resets at the rendered position; this chip replays the render's
         * flush and pull at the same target, then restarts its own status
         * stream there */
        const uint64_t began = m->audio.time;   /* where the render starts */
        m->audio.time = now / FM_MASTER * FM_MASTER;
        md_audio_thread_publish(m->audio.time, m->chip.timed);
        md_audio_thread_post_reset_event(m->audio.time);
        md_chip_flush(&m->chip, began / FM_MASTER);
        md_chip_timers_to(&m->chip, m->audio.time / FM_MASTER);
        md_chip_ym_reset_at(&m->chip, m->audio.time / FM_MASTER);
        if (m->snd_log) m->snd_log(m->snd_log_user, m->audio.time / FM_MASTER, MD_SND_LOG_YM_RESET, 0);
#else
        audio_run(m, now);
        if (m->snd_log) m->snd_log(m->snd_log_user, m->audio.time / FM_MASTER, MD_SND_LOG_YM_RESET, 0);
        md_chip_ym_reset(&m->chip, m->audio.time / FM_MASTER);
#endif
    }
    m->z80_reset = value;
}

/* Gens runs the Z80 up to the end of every line (when running), whatever the 68000 touched.  DP_MD_GENS_Z80LINE=1. */
void md_full_sound_line(MdFull *m, unsigned line) {
    static int on = -1;
    if (on < 0) on = getenv("DP_MD_GENS_Z80LINE") != NULL;
    if (on) z80_run(m, (uint64_t)m->frames * frame_master(m) + (uint64_t)(line + 1u) * 3420u);
    { static int zl = -1; if (zl < 0) zl = getenv("DP_MD_ZLL") ? atoi(getenv("DP_MD_ZLL")) : 0;   /* diagnostic: Z80 state after each line run */
      if (zl && m->frames == (unsigned)zl) fprintf(stderr, "ZLL line=%u zc=%llu pc=%04x\n", line, (unsigned long long)(m->sound_cpu.cycles - (uint64_t)m->frames * 59736u), (unsigned)m->sound_cpu.pc); }
}

/* Gens starts its frame at active line 0 (fc `at` here): Cycles_Z80 = 0, z80_Clear_Odo and Last_BUS_REQ_Cnt = -1000, so the Z80's
 * overshoot past its last line end is dropped (the 68000's is dropped by the caller, main68k_tripOdometer). */
void md_full_gens_trip(MdFull *m, uint32_t at) {
    const uint64_t now = (uint64_t)m->frames * frame_master(m) + (uint64_t)at * 7u;
    z80_run(m, now);
    if (!m->sound_cpu.fault) m->sound_cpu.cycles = z80_target(now, frame_master(m));
    m->busreq_cnt = m->insn_cycles - 1000u;
}

void md_full_sound_frame(MdFull *m) {
    z80tab_now = m->frames;
    const uint64_t end = (uint64_t)m->frames * frame_master(m);
    z80_run(m, end);
#if MD_AUDIO_THREAD
    /* the second core renders: publish the clock with the reads done, and
     * walk this chip through the render's own flush and pull (the single
     * core's stream), keeping the rendered position the clamps use */
    const uint64_t began = m->audio.time;   /* where the render starts */
    m->audio.time = end / FM_MASTER * FM_MASTER;
    md_audio_thread_publish(end, m->chip.timed);
    md_chip_flush(&m->chip, began / FM_MASTER);
    md_chip_timers_to(&m->chip, m->audio.time / FM_MASTER);
#else
    audio_run(m, end);
#endif
}

unsigned md_full_audio_read(MdFull *m, int16_t *samples, unsigned max) {
    return md_audio_pipe_read(&m->audio, samples, max);
}
