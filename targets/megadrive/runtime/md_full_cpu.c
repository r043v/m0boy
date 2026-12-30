/* The Mega Drive's 68000 -- the shared interpreter on MdFull (md_m68k.h) --
 * and the line scheduler. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "md_m68k.h"
#include "md_dbg.h"

#ifdef MD_TRACE
MD_THREAD_LOCAL MdTrace md_trace;
#endif

/* Diagnostics of the environment (DP_MD_PCLOG, DP_MD_PCWATCH, DP_MD_PCFIRST): read once.
 * Returns 0 when none is on, and is then not called again (M68K_DIAG). */
static __attribute__((noinline, cold)) int md_diag_trace(MdFull *m, uint32_t start) {
    static int pl = -2;
    if (pl == -2) pl = getenv("DP_MD_PCLOG") ? atoi(getenv("DP_MD_PCLOG")) : -1;
    static unsigned pw = 0;
    if (!pw) pw = getenv("DP_MD_PCWATCH") ? (unsigned)strtoul(getenv("DP_MD_PCWATCH"), NULL, 16) : 1u;
    static int pf = -1;
    static uint8_t *seen;
    if (pf < 0) { pf = getenv("DP_MD_PCFIRST") ? atoi(getenv("DP_MD_PCFIRST")) : 0; if (pf) seen = calloc(1, 1u << 23); }   /* first execution of each PC up to frame N */
    if (pl >= 0 && m->frames == (unsigned)pl) fprintf(stderr, "PC %u %06x\n", (unsigned)m->frame_cycles, (unsigned)start);
    if (pw > 1u && start == pw) fprintf(stderr, "PW f=%u fc=%u\n", (unsigned)m->frames, (unsigned)m->frame_cycles);
    if (pf && seen && m->frames <= (unsigned)pf && start < (1u << 23) && !seen[start]) { seen[start] = 1; fprintf(stderr, "PF %u %u %06x\n", (unsigned)m->frames, (unsigned)m->frame_cycles, (unsigned)start); }
    return pl >= 0 || pw > 1u || (pf && seen);
}
#define M68K_DIAG md_diag_trace

/* A generated binary's own report (an instrumented build records its own). */
#if !defined(MD_TRACE) && __has_include("m0_partial_cov.h")
#include "m0_partial_cov.h"
#endif

/* Every interpreted instruction: the files of coverage and the explorer's map. */
static inline void md_seen(MdFull *m, uint32_t pc) {
#ifdef M0_COV_AVAILABLE
    /* the recompiler's --coverage format: one even PC per line */
    const uint32_t at = md_rom_at(m, pc);   /* the ROM offset: what a coverage line names */
    if (at < md_rom_size && !(pc & 1u) && m0_cov_on("# deepeel md coverage v1: bank offset flags hits @address ~context\n") && m0_cov_fresh(at))
        m0_cov_add_v1(at, 1u | 32u, 1, pc, 6, 0, 1);
#endif
    const uint32_t off = md_rom_at(m, pc);   /* the map is by ROM offset (RAM code: past the ROM, by address) */
    const uint32_t key = off == UINT32_MAX ? pc : off;
    if (!m->coverage) return;
    const size_t bitmap = (md_rom_size + 7u) / 8u;
    if (m->coverage_bytes == bitmap + MD_WRAM_SAMPLES && pc >= 0xff0000u && pc <= 0xfffffeu && !(pc & 1u)) {
        uint8_t *sample = m->coverage + bitmap + ((pc & 0xffffu) >> 1) * MD_WRAM_SAMPLE;
        if (!sample[0]) {
            sample[0] = (uint8_t)(pc > 0xfffff6u ? 0x1000000u - pc : 10u);
            memcpy(sample + 1, m->ram + (pc & 0xffffu), sample[0]);
            m->coverage_locations++;
        }
        return;
    }
    if (key < m->coverage_bytes * 8u && (m->coverage_bytes != bitmap + MD_WRAM_SAMPLES || key < md_rom_size)) {
        const uint8_t bit = (uint8_t)(1u << (key & 7u));
        if (!(m->coverage[key >> 3] & bit)) {
            m->coverage[key >> 3] |= bit;
            m->coverage_locations++; /* the explorer's novelty */
        }
    }
}
#define M68K_SEEN md_seen
#define M68K_ROM md_rom
#define M68K_ROM_SIZE md_rom_size
/* idle loops are found by reading the ROM flat: with a mapper only window 0 is flat (the recompiler does the same) */
#define M68K_ROM_FLAT(pc) (!md_rom_mapped() || (pc) < 1u << MD_WINDOW_SHIFT)
#define M68K_IDLE_RAM 0xff0000u
#if __has_include("m68k_interp.h")   /* a generated project: every file in one directory */
#include "m68k_interp.h"
#else
#include "../../m68k/runtime/m68k_interp.h"
#endif

static int interrupt(MdFull *m) {
    const unsigned mask = (m->sr >> 8) & 7u;
    unsigned level;
    if (m->irq_pending && (m->vdp_reg[1] & 0x20u) && mask < 6u) { level = 6; m->irq_pending = 0; { static MdFrameSel vsel; if (md_frame_sel(&vsel, "DP_MD_VDBG", m->frames)) fprintf(stderr, "VINT f=%u line=%u pc=%x r1=%x\n", (unsigned)m->frames, (unsigned)m->line, (unsigned)m->pc, m->vdp_reg[1]); } }
    else if (m->hint_pending && (m->vdp_reg[0] & 0x10u) && mask < 4u) { level = 4; m->hint_pending = 0; }
    else return 0;
    m68k_interrupt(m, level);
    if (level == 6u && m->phase_on_vint && m->phase_hook) m->phase_hook(m->hook_user, m);   /* sample at the V-int vector, like a Gens exec hook */
    return 1;
}

/* One slice: until frame_cycles reaches `end`.  Interrupts are looked at
 * before each instruction (interpreter) or each region entry (generated
 * code, which leaves its region whenever one could become possible). */
/* Reference-core interrupt latency (Clown68000): the pending level is latched before an instruction and
 * entered after it, so one more instruction runs between the request and the stacked return address. */
static unsigned irq_latched_level(const MdFull *m) {
    if (m->irq_pending && (m->vdp_reg[1] & 0x20u)) return 6;
    if (m->hint_pending && (m->vdp_reg[0] & 0x10u)) return 4;
    return 0;
}

/* --lockstep: every native step is replayed by the interpreter from the same
 * state up to the same cycle; the first difference is reported once. */
int md_lockstep;
static void step_checked(MdFull *m) {
    static MdFull *before, *after;
    if (!before) { before = malloc(sizeof *before); after = malloc(sizeof *after); }
    if (md_lockstep != 1 || !before || !after) { md_full_step_native(m); return; }
    memcpy(before, m, sizeof *m);
    md_full_step_native(m);
    memcpy(after, m, sizeof *m);
    memcpy(m, before, sizeof *m);
    while (!m->fault && m->frame_cycles < after->frame_cycles) md_full_step_interp(m);
    const char *what = NULL;
    if (m->pc != after->pc) what = "pc";
    /* the CCR may differ where the translator proved the flags dead */
    else if ((m->sr ^ after->sr) & 0xff00u) what = "sr";
    else if (memcmp(m->d, after->d, sizeof m->d)) what = "d";
    else if (memcmp(m->a, after->a, sizeof m->a)) what = "a";
    else if (m->frame_cycles != after->frame_cycles) what = "cycles";
    else if (memcmp(m->ram, after->ram, sizeof m->ram)) what = "ram";
    else if (memcmp(m->vram, after->vram, sizeof m->vram)) what = "vram";
    else if (memcmp(m->vdp_reg, after->vdp_reg, sizeof m->vdp_reg)) what = "vdp_reg";
    else if (memcmp(m->cram, after->cram, sizeof m->cram)) what = "cram";
    else if (memcmp(m->vsram, after->vsram, sizeof m->vsram)) what = "vsram";
    else if (memcmp(m->zram, after->zram, sizeof m->zram)) what = "zram";
    /* CCR: only when the next instruction reads it (Bcc, Scc, DBcc) */
    if (!what && m->sr != after->sr && m->pc < 0x400000u && m->pc + 1u < md_rom_size && !(m->pc & 1u)) {
        const unsigned op = (unsigned)md_rom[m->pc] << 8 | md_rom[m->pc + 1u];
        if (((op >> 12) == 6 && ((op >> 8) & 15u) >= 2u) || ((op >> 12) == 5 && (op & 0xc0u) == 0xc0u && (op & 0x0f00u) >= 0x0200u))
            what = "ccr";
    }
    if (what) {
        md_lockstep = 2;
        fprintf(stderr, "lockstep: frame %u entry %06x: %s differs\n", (unsigned)before->frames, (unsigned)before->pc, what);
        fprintf(stderr, "  native pc %06x sr %04x cycles %u\n  interp pc %06x sr %04x cycles %u\n",
                (unsigned)after->pc, (unsigned)after->sr, (unsigned)after->frame_cycles,
                (unsigned)m->pc, (unsigned)m->sr, (unsigned)m->frame_cycles);
        for (unsigned i = 0; i < 8; i++) {
            if (m->d[i] != after->d[i]) fprintf(stderr, "  d%u native %08x interp %08x\n", i, (unsigned)after->d[i], (unsigned)m->d[i]);
            if (m->a[i] != after->a[i]) fprintf(stderr, "  a%u native %08x interp %08x\n", i, (unsigned)after->a[i], (unsigned)m->a[i]);
        }
        for (unsigned i = 0; i < sizeof m->ram; i++)
            if (m->ram[i] != after->ram[i]) { fprintf(stderr, "  ram %06x native %02x interp %02x\n", 0xff0000u + i, after->ram[i], m->ram[i]); break; }
    }
    memcpy(m, after, sizeof *m);
}

/* M0_SYNCPOINTS=FILE writes what `deepeel desync syncpoints` reads: one line
 * per step of this run (a region entry when native, an instruction when
 * interpreted), then the registers it can be checked against.  The CCR is left
 * out: native code skips flags nothing reads.  M0_SYNCPOINTS_FRAMES=A:B
 * limits the frames written. */
static void sync_point(const MdFull *m) {
    static FILE *out;
    static unsigned first = 0, last = ~0u;
    static int opened;
    if (!opened) {
        const char *path = getenv("M0_SYNCPOINTS"), *window = getenv("M0_SYNCPOINTS_FRAMES");
        opened = 1;
        if (window) sscanf(window, "%u:%u", &first, &last);
        if (path && !(out = fopen(path, "w"))) perror(path);
    }
    if (!out || m->frames < first || m->frames > last) return;
    fprintf(out, "sp %llu %06x\nsr %02x d", (unsigned long long)m->cycles, (unsigned)m->pc, (unsigned)(m->sr >> 8));
    for (unsigned i = 0; i < 8; i++) fprintf(out, " %08x", (unsigned)m->d[i]);
    fputs(" a", out);
    for (unsigned i = 0; i < 8; i++) fprintf(out, " %08x", (unsigned)m->a[i]);
    fputc('\n', out);
}

static void step(MdFull *m, int native) {
    sync_point(m);
    if (!native) md_full_step_interp(m);
    else if (md_lockstep) step_checked(m);
    else md_full_step_native(m);
}

static void run_until(MdFull *m, uint32_t end, int native, uint32_t master_end) {
    static int latency = -1;
    if (latency < 0) latency = getenv("MD_IRQ_IMMEDIATE") == NULL;   /* default: the reference latency */
    while (!m->fault) {
        if (master_end) end = (master_end + 6u - m->clock_off) / 7u;
        if (m->frame_cycles >= end) break;
        if (latency && !m->stopped) {
            const unsigned latched = irq_latched_level(m);
            if (latched) {
                /* Unmasked: a slice that is already over makes exactly one instruction run before the
                 * entry (a region leaves after it, no idle loop spins).  Masked: run on, the code leaves
                 * right after any instruction that lowers the mask. */
                m->slice_limit = latched > ((m->sr >> 8) & 7u) ? m->frame_cycles : end;
                step(m, native);
                if (m->fault) break;
                if (latched > ((m->sr >> 8) & 7u)) interrupt(m);
                continue;
            }
        } else interrupt(m);
        if (m->stopped) { m68k_spend(m, end - m->frame_cycles); break; }
        m->slice_limit = end;
        step(m, native);
        if (m->instructions > 2000000000u) { m->fault = 6; break; }
    }
}

static void run_slice(MdFull *m, uint32_t end, int native) {
    run_until(m, end, native, 0);
}

enum { LINE_CYCLES = 488 };
/* A frame starts at the vertical interrupt (line 0 here is VDP line 224), like the reference core's frame and
 * the way pads are latched: the game reads its input in the V-int that opens the frame. Active line n is slot 38+n. */

/* End of a line's slice.  Exact mode follows the reference: lines run 3419 master clocks in the blanking (38) and 3418 in the
 * active display (224), the frame ends at 895780, and the 68000 runs while 7 * time + carry < the target. */
/* GPGX counts master clocks continuously. Round only the CPU deadline. */
static uint32_t md_line_end(const MdFull *m, unsigned line) {
    if (md_gpgx_clock(m)) return ((line + 1u) * 3420u + 6u - m->clock_off) / 7u;
    if (!m->exact_clock || (m->mul_fixed & MD_PAL)) return (line + 1u) * (m->line_master ? m->line_master : 3420u) / 7u;
    uint32_t t = line < 38u ? (line + 1u) * 3419u : 38u * 3419u + (line - 38u + 1u) * 3418u;
    if (line == 261u) t = 895780u;
    return (t - m->clock_off + 6u) / 7u;
}

static void md_frame_wrap(MdFull *m) {
    if (!md_gpgx_clock(m) && (!m->exact_clock || (m->mul_fixed & MD_PAL))) { m->frame_cycles -= md_frame_lines(m) * (m->line_master ? m->line_master : 3420u) / 7u; return; }
    const uint32_t duration = md_gpgx_clock(m) ? md_frame_lines(m) * 3420u : 895780u;
    const uint32_t x = 7u * m->frame_cycles + m->clock_off - duration;
    m->frame_cycles = x / 7u; m->clock_off = (uint8_t)(x % 7u);
}

/* resume: go on from the line a snapshot or a budget cut stopped in, without doing that line's start again.
 * Inlined in both entries: a whole frame keeps a loop compiled for resume == 0. */
static inline __attribute__((always_inline)) void md_frame_run(MdFull *m, int native, int resume) {
    const unsigned first = resume ? m->line : 0;
#define MD_LINE_STARTS(line) (!(resume && (line) == first))
    /* the height is taken at the frame's start */
    const unsigned lines = md_frame_lines(m), vblank = md_blank_lines(m);
    /* BizHawk 2.9.1 starts on the last overscan line, then line zero. */
    const unsigned start = m->gpgx_bus ? 1u : vblank;
    const unsigned vint = m->gpgx_bus ? 1u + lines - vblank : 0u;
    for (unsigned line = first; line < lines && !m->fault; ++line) {
        m->line = (uint16_t)line;
        if (line == vint && MD_LINE_STARTS(line)) m->irq_pending = !m->no_vint0;        /* vertical blank */
        if (m->gens_dma && m->gdma_rem && MD_LINE_STARTS(line)) { if (!md_full_gens_dmaph()) { const uint32_t st = md_full_gens_dma_line(m); m->cycles += st; m->frame_cycles += st; } }
        { static int vd = -1; if (vd < 0) vd = getenv("DP_MD_VINT_DELAY") ? atoi(getenv("DP_MD_VINT_DELAY")) : 0;
          if (line == vint && m->irq_pending && (vd || m->gpgx_bus)) {
              m->irq_pending = 0;
              if (md_gpgx_clock(m)) run_until(m, 0, native, vint * 3420u + 788u);
              else run_slice(m, m->gpgx_bus ? (vint * 3420u + 788u + 6u) / 7u : (uint32_t)vd, native);
              m->irq_pending = 1;   /* Re-enter the delay on a budget cut. */
          } }   /* Gens raises the V-int 128 cycles into its line */
        { static MdFrameSel vsel2; if (line == 0 && md_frame_sel(&vsel2, "DP_MD_VDBG2", m->frames)) fprintf(stderr, "F f=%u pc=%x sr=%x r1=%x pend=%d\n", (unsigned)m->frames, (unsigned)m->pc, (unsigned)m->sr, m->vdp_reg[1], m->irq_pending); }
        if (line == vint && m->vint_drop && !(m->vdp_reg[1] & 0x20u)) m->irq_pending = 0;   /* Gens raises the request only while the VDP enables it */
        if (m->phase_hook && !m->phase_on_vint && line == m->phase_line) {   /* host sampling point: phase_cycle cycles into line phase_line */
            run_slice(m, (line ? md_line_end(m, line - 1u) : 0u) + (unsigned)m->phase_cycle, native);
            if (!m->fault) m->phase_hook(m->hook_user, m);
        }
        if (line == start && m->pend_set) { m->pad = m->pad_pend; m->pad2 = m->pad2_pend; m->pad2_on = m->pad2_on_pend; m->pend_set = 0; }
        int hint_done = 0;
        if (!m->gpgx_bus && line == lines - 1u && !getenv("DP_MD_HINT_LATE")) {
            /* Gens raises the H-int 404 cycles before the end of each active line, so the last line's H-int is served before the V-int of the
             * next line (it would otherwise run after the V-int handler's palette DMA and leave the next frame with the H-int palette) */
            run_slice(m, md_line_end(m, line) - 404u, native);
            if (!m->fault) { if (m->hint_counter == 0) { m->hint_counter = (uint8_t)m->vdp_reg[10]; m->hint_pending = 1; } else --m->hint_counter; m->slice_limit = 0; }
            hint_done = 1;
        }
        { static int trip = -1; if (trip < 0) trip = getenv("DP_MD_GENS_TRIP") ? atoi(getenv("DP_MD_GENS_TRIP")) : 0;
          /* DP_MD_GENS_TRIP=<fc>: Gens' frame starts <fc> cycles after ours (its active line 0, 18418 here), where it drops the 68000's
           * overshoot (main68k_tripOdometer) and the Z80's (z80_Clear_Odo) */
          /* once per frame (gtrip_frame = frames + 1), also when a DMA stall already carried the 68000 past that point */
          if (trip && m->frames && line >= vblank - 1u && m->gtrip_frame != m->frames + 1u && (uint32_t)trip < md_line_end(m, line)) {
              if (m->frame_cycles < (uint32_t)trip) run_slice(m, (uint32_t)trip, native);
              if (!m->fault) m->gtrip_frame = m->frames + 1u;
              if (!m->fault && m->frame_cycles > (uint32_t)trip) { const uint32_t o = m->frame_cycles - (uint32_t)trip; m->frame_cycles -= o; m->cycles -= o; m->insn_cycles -= o; if (getenv("DP_MD_TRIPLOG")) fprintf(stderr, "TRIP f=%u o=%u pc=%x\n", (unsigned)m->frames, o, (unsigned)m->pc); }
              if (!m->fault) md_full_gens_trip(m, (uint32_t)trip);
          } }
        if (m->gens_dma && md_full_gens_dmaph() && m->gdma_done != m->frames * lines + line + 1u) {
            run_slice(m, md_line_end(m, line) - 128u, native);
            if (!m->fault) { m->gdma_done = m->frames * lines + line + 1u;
                if (m->gdma_rem) { const uint32_t st = md_full_gens_dma_line(m); m->cycles += st; m->frame_cycles += st; } }
        }
        if (md_gpgx_clock(m)) run_until(m, 0, native, (line + 1u) * 3420u);
        else run_slice(m, md_line_end(m, line), native);
#ifdef MD_TRACE
        if (m->fault) break;   /* a budget cut inside the line: its end runs once, when it really finishes */
#endif
        { static int ld = -1; if (ld < 0) ld = getenv("DP_MD_LINEDELAY") ? atoi(getenv("DP_MD_LINEDELAY")) : 0;   /* diagnostic */
          if (ld && !m->fault) run_slice(m, md_line_end(m, line) + (unsigned)ld, native); }
        md_full_sound_line(m, line);
        if (line >= start && line - start < lines - vblank && line - start < md_screen_rows(m)) {
            /* the frontend hook first (the ESP32 one captures the line's
             * registers for its second core), then the reference row */
            if (m->line_hook) m->line_hook(m->hook_user, m, line - start);
#ifdef MD_VIDEO_CAPTURE
            if (md_video_capture_hook) {
                MdLineCtx ctx;
                md_full_line_ctx(m, &ctx);
                md_video_capture_hook(m, line - start, &ctx);
            } else
#endif
            if (m->screen) md_full_render_line(m, line - start, m->screen + (line - start) * 320u);
        }
        /* The horizontal counter counts active lines (and the first blank
         * one) and is reloaded during the vertical blank. */
        if (!hint_done && (line == vint || (line >= start && line - start < lines - vblank))) {
            if (m->hint_counter == 0) { m->hint_counter = (uint8_t)m->vdp_reg[10]; m->hint_pending = 1; }
            else --m->hint_counter;
        } else m->hint_counter = (uint8_t)m->vdp_reg[10];
    }
#ifdef MD_TRACE
    if (m->fault) return;
#endif
    md_frame_wrap(m);
    m->no_vint0 = 0;
    ++m->frames;
    md_full_sound_frame(m);
}
void md_full_frame(MdFull *m, int native) { md_frame_run(m, native, 0); }
void md_full_frame_from(MdFull *m, int native, int resume) { md_frame_run(m, native, resume); }

uint32_t md_full_hash(const MdFull *m) {
    uint32_t h = 2166136261u;
    const uint8_t *data[] = {(const uint8_t *)m->d, (const uint8_t *)m->a,
        (const uint8_t *)m->ram, (const uint8_t *)m->vram, (const uint8_t *)m->cram};
    const size_t sizes[] = {sizeof m->d, sizeof m->a, sizeof m->ram, sizeof m->vram, sizeof m->cram};
    for (unsigned j = 0; j < 5; ++j)
        for (size_t i = 0; i < sizes[j]; ++i) h = (h ^ data[j][i]) * 16777619u;
    for (unsigned i = 0; i < 4; ++i) h = (h ^ ((m->pc >> (i * 8)) & 255u)) * 16777619u;
    return h;
}
