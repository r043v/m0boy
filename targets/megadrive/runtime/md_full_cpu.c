/* The Mega Drive's 68000 -- the shared interpreter on MdFull (md_m68k.h) --
 * and the line scheduler. */
#include <stdio.h>
#include <stdlib.h>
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
    if (pc < md_rom_size && !(pc & 1u) && m0_cov_on("# m0boy Mega Drive coverage: PC\n") && m0_cov_fresh(pc))
        m0_cov_add(pc, "%x", (unsigned)pc);
#endif
    if (m->coverage && pc < m->coverage_bytes * 8u) {
        const uint8_t bit = (uint8_t)(1u << (pc & 7u));
        if (!(m->coverage[pc >> 3] & bit)) {
            m->coverage[pc >> 3] |= bit;
            m->coverage_locations++; /* the explorer's novelty */
        }
    }
}
#define M68K_SEEN md_seen
#define M68K_ADJUST(m, op, c) ((m)->mul_fixed && ((op) & 0xf1f8u) == 0x5048u ? 4u : (c))   /* MAME ALU profile: ADDQ.W #n,An costs 4, not the manual's 8 */
#define M68K_ROM md_rom
#define M68K_ROM_SIZE md_rom_size
#define M68K_IDLE_RAM 0xff0000u
#ifdef MD_NATIVE_BUS_STEP
#define M68K_NATIVE_STEP MD_NATIVE_BUS_STEP
#endif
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

static void run_slice(MdFull *m, uint32_t end, int native) {
    static int latency = -1;
    if (latency < 0) latency = getenv("MD_IRQ_IMMEDIATE") == NULL;   /* default: the reference latency */
    while (m->frame_cycles < end && !m->fault) {
        if (latency && !m->stopped) {
            const unsigned latched = irq_latched_level(m);
            if (latched) {
                /* Unmasked: a slice that is already over makes exactly one instruction run before the
                 * entry (a region leaves after it, no idle loop spins).  Masked: run on, the code leaves
                 * right after any instruction that lowers the mask. */
                m->slice_limit = latched > ((m->sr >> 8) & 7u) ? m->frame_cycles : end;
                if (native) md_full_step_native(m); else md_full_step_interp(m);
                if (m->fault) break;
                if (latched > ((m->sr >> 8) & 7u)) interrupt(m);
                continue;
            }
        } else interrupt(m);
        if (m->stopped) { m68k_spend(m, end - m->frame_cycles); break; }
        m->slice_limit = end;
        if (native) md_full_step_native(m); else md_full_step_interp(m);
        if (m->instructions > 2000000000u) { m->fault = 6; break; }
    }
}

enum { LINE_CYCLES = 488, FRAME_LINES = 262, ACTIVE_LINES = 224, VBLANK_LINES = 38 };
/* A frame starts at the vertical interrupt (line 0 here is VDP line 224), like the reference core's frame and
 * the way pads are latched: the game reads its input in the V-int that opens the frame. Active line n is slot 38+n. */

/* End of a line's slice.  Exact mode follows the reference: lines run 3419 master clocks in the blanking (38) and 3418 in the
 * active display (224), the frame ends at 895780, and the 68000 runs while 7 * time + carry < the target. */
static uint32_t md_line_end(const MdFull *m, unsigned line) {
    if (!m->exact_clock) return (line + 1u) * (m->line_master ? m->line_master : 3420u) / 7u;
    uint32_t t = line < 38u ? (line + 1u) * 3419u : 38u * 3419u + (line - 38u + 1u) * 3418u;
    if (line == 261u) t = 895780u;
    return (t - m->clock_off + 6u) / 7u;
}

static void md_frame_wrap(MdFull *m) {
    if (!m->exact_clock) { m->frame_cycles -= FRAME_LINES * (m->line_master ? m->line_master : 3420u) / 7u; return; }
    const uint32_t x = 7u * m->frame_cycles + m->clock_off - 895780u;
    m->frame_cycles = x / 7u; m->clock_off = (uint8_t)(x % 7u);
}

#ifdef MD_TRACE
/* resume: go on from the line a snapshot or a budget cut stopped in, without doing that line's start again */
void md_full_frame_from(MdFull *m, int native, int resume) {
    const unsigned first = resume ? m->line : 0;
#define MD_LINE_STARTS(line) (!(resume && (line) == first))
#else
void md_full_frame(MdFull *m, int native) {
    const unsigned first = 0;
#define MD_LINE_STARTS(line) 1
#endif
    for (unsigned line = first; line < FRAME_LINES && !m->fault; ++line) {
        m->line = (uint16_t)line;
        if (line == 0 && MD_LINE_STARTS(line)) m->irq_pending = !m->no_vint0;        /* vertical blank */
        if (m->gens_dma && m->gdma_rem && MD_LINE_STARTS(line)) { if (!md_full_gens_dmaph()) { const uint32_t st = md_full_gens_dma_line(m); m->cycles += st; m->frame_cycles += st; } }
        { static int vd = -1; if (vd < 0) vd = getenv("DP_MD_VINT_DELAY") ? atoi(getenv("DP_MD_VINT_DELAY")) : 0;
          if (vd && line == 0 && m->irq_pending) { m->irq_pending = 0; run_slice(m, (uint32_t)vd, native); if (!m->fault) m->irq_pending = 1; } }   /* Gens raises the V-int 128 cycles into its line */
        { static MdFrameSel vsel2; if (line == 0 && md_frame_sel(&vsel2, "DP_MD_VDBG2", m->frames)) fprintf(stderr, "F f=%u pc=%x sr=%x r1=%x pend=%d\n", (unsigned)m->frames, (unsigned)m->pc, (unsigned)m->sr, m->vdp_reg[1], m->irq_pending); }
        if (line == 0 && m->vint_drop && !(m->vdp_reg[1] & 0x20u)) m->irq_pending = 0;   /* Gens raises the request only while the VDP enables it */
        if (m->phase_hook && !m->phase_on_vint && line == m->phase_line) {   /* host sampling point: phase_cycle cycles into line phase_line */
            run_slice(m, (line ? md_line_end(m, line - 1u) : 0u) + (unsigned)m->phase_cycle, native);
            if (!m->fault) m->phase_hook(m->hook_user, m);
        }
        if (line == VBLANK_LINES && m->pend_set) { m->pad = m->pad_pend; m->pad2 = m->pad2_pend; m->pad2_on = m->pad2_on_pend; m->pend_set = 0; }
        int hint_done = 0;
        if (line == FRAME_LINES - 1u && !getenv("DP_MD_HINT_LATE")) {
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
          if (trip && m->frames && line >= VBLANK_LINES - 1u && m->gtrip_frame != m->frames + 1u && (uint32_t)trip < md_line_end(m, line)) {
              if (m->frame_cycles < (uint32_t)trip) run_slice(m, (uint32_t)trip, native);
              if (!m->fault) m->gtrip_frame = m->frames + 1u;
              if (!m->fault && m->frame_cycles > (uint32_t)trip) { const uint32_t o = m->frame_cycles - (uint32_t)trip; m->frame_cycles -= o; m->cycles -= o; m->insn_cycles -= o; if (getenv("DP_MD_TRIPLOG")) fprintf(stderr, "TRIP f=%u o=%u pc=%x\n", (unsigned)m->frames, o, (unsigned)m->pc); }
              if (!m->fault) md_full_gens_trip(m, (uint32_t)trip);
          } }
        if (m->gens_dma && md_full_gens_dmaph() && m->gdma_done != m->frames * FRAME_LINES + line + 1u) {
            run_slice(m, md_line_end(m, line) - 128u, native);
            if (!m->fault) { m->gdma_done = m->frames * FRAME_LINES + line + 1u;
                if (m->gdma_rem) { const uint32_t st = md_full_gens_dma_line(m); m->cycles += st; m->frame_cycles += st; } }
        }
        run_slice(m, md_line_end(m, line), native);
#ifdef MD_TRACE
        if (m->fault) break;   /* a budget cut inside the line: its end runs once, when it really finishes */
#endif
        { static int ld = -1; if (ld < 0) ld = getenv("DP_MD_LINEDELAY") ? atoi(getenv("DP_MD_LINEDELAY")) : 0;   /* diagnostic */
          if (ld && !m->fault) run_slice(m, md_line_end(m, line) + (unsigned)ld, native); }
        md_full_sound_line(m, line);
        if (line >= VBLANK_LINES) {
            /* the frontend hook first (the ESP32 one captures the line's
             * registers for its second core), then the reference row */
            if (m->line_hook) m->line_hook(m->hook_user, m, line - VBLANK_LINES);
            if (m->screen) md_full_render_line(m, line - VBLANK_LINES, m->screen + (line - VBLANK_LINES) * 320u);
        }
        /* The horizontal counter counts active lines (and the first blank
         * one) and is reloaded during the vertical blank. */
        if (!hint_done && (line == 0 || line >= VBLANK_LINES)) {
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
#ifdef MD_TRACE
void md_full_frame(MdFull *m, int native) { md_full_frame_from(m, native, 0); }
#endif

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

#ifdef MD_EXT_BUS
void md_full_ext_reset(MdFull *m) {
    m->fault = 0; m->stopped = 0;
    m->sr = 0x2700; m->usp = 0;
    m->a[7] = m68k_rd32(m, 0); m->pc = m68k_rd32(m, 4);
}
#if defined(MD_SOUND_NATIVE) && !defined(MD_TRACE)
// Native templates for command scans in writable sound RAM. Read the actual
// opcode and displacement every time, including after a partial slice.
static inline int md_sound_native(MdFull *m) {
    const uint32_t pc = m->pc;
    if (pc >= m->win_rom_len || m->wait.length || m68k_slow || md_star_time()) return 0;
    const uint8_t *p = m->win_rom + pc;
    const unsigned op = (unsigned)p[0] << 8 | p[1];
    if (op != 0x1010 && op != 0x6700 && op != 0x41e8 && op != 0x51cf) return 0;
    m->fault_pc = pc;
    m68k_spend(m, m->ext_rd_wait);
    m->insn_cycles = m->cycles;
    m->last_opcode = op;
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

/* The interrupt is taken between instructions at the level the bus reports; time is counted in m->cycles. */
void md_full_ext_run(MdFull *m, uint32_t cycles) {
    const uint32_t end = m->cycles + cycles;
    while ((int32_t)(end - m->cycles) > 0 && !m->fault) {
        const unsigned level = m->ext_level ? m->ext_level(m->ext_user) : 0;
        if (level && level > ((m->sr >> 8) & 7u)) {
            m68k_interrupt(m, level);
            if (m->ext_ack) m->ext_ack(m->ext_user, level);
            continue;
        }
        if (m->stopped) { m->frame_cycles += end - m->cycles; m->cycles = end; break; }
        m->slice_limit = m->frame_cycles + (end - m->cycles);
#if defined(MD_SOUND_NATIVE) && !defined(MD_TRACE)
        if (m->ext_native) {
            if (!m->wait.length && !m68k_slow && !md_star_time()) {   /* a wait loop being followed runs instruction by instruction */
                const int ran = m->ext_native(m);
                if (m->branch_at) {
                    if (m->wait_ram) m68k_wait_branch(m, m->branch_at);
                    m->branch_at = 0;
                }
                if (ran) continue;
            }
        } else if (md_sound_native(m)) continue;
#endif
        md_full_step_interp(m);
    }
}
#endif
