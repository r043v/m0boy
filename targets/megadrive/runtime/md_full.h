#ifndef M0BOY_MD_FULL_H
#define M0BOY_MD_FULL_H

/* The true port flag (md_config.h comes with --md-port projects only). */
#if __has_include("md_config.h")
#include "md_config.h"
#endif
#ifndef MD_PORT
#define MD_PORT 0
#endif
/* The AKA's second core renders the sound (md_audio_thread.h): the machine
 * accumulates and posts, the audio task owns the chip.  It needs the true
 * port's accumulation. */
#ifndef MD_AUDIO_THREAD
#define MD_AUDIO_THREAD 0
#endif
#if MD_AUDIO_THREAD && !MD_PORT
#error "MD_AUDIO_THREAD renders on the audio core: the machine must accumulate (MD_PORT)"
#endif
#include <stddef.h>
#include <stdint.h>
#include "z80.h"
#include "md_ym2612.h"
#include "md_audio_core.h"
#include "md_chip.h"
#if __has_include("m68k_cpu.h")   /* a generated project: every file in one directory */
#include "m68k_cpu.h"
#else
#include "../../m68k/runtime/m68k_cpu.h"
#endif

/* The profile of the sound Z80: one instruction executed from its RAM
 * (length 0: empty slot of the hash table). */
#define MD_Z80_SEEN 65536u
struct MdZ80Seen { uint16_t pc; uint8_t length, bytes[4]; };
void z80_ram_run(z80_t *cpu, uint8_t *ram, uint64_t stop); /* md_full_z80.c, generated */

typedef M68kWait MdWait;

/* PC reference machine for the 68000 recompiler. ROM instructions can be
 * dispatched from generated C; uncovered addresses use md_full_step_interp. */
typedef struct MdFull {
    uint32_t d[8], a[8], pc, usp;
    uint16_t sr, last_opcode;
    /* Neo Geo: the MAME ALU profile.  Mega Drive: bit 0 a PAL console (313 lines, set by md_full_reset from the
     * header's region), bit 1 set by a host whose `screen` holds 240 rows (else V30 is cut at 224). */
    uint8_t mul_fixed;
    uint8_t ram[65536], vram[65536], vsram[80];
    uint16_t cram[64], vdp_reg[24];
    /* CRAM as colours, built once per write (no per-pixel or per-line
     * conversion): ARGB for the reference renderer, RGB565 for the panel. */
    uint32_t cram_argb[64];
    uint16_t cram_565[64];
    uint32_t vdp_addr, vdp_first;
    uint8_t vdp_code, vdp_pending, dma_fill;
    uint8_t pad, pad_th, pad_control, z80_bus, z80_reset;
    /* Gens-style Z80 bus grant delay (DP_MD_GENS_BUSREQ): cycle count at the start of the current instruction, and of the last bus request. */
    uint32_t insn_cycles, busreq_cnt; uint8_t busreq_st;
    /* Gens-style latched Z80 /INT (DP_MD_GENS_Z80LATCH): next raise in Z80 cycles, and the pending latch. */
    uint64_t z80_int_at; uint8_t z80_int_latch;
    /* Six-button pad: pad_ext bit 7 = a six-button pad is plugged in, bits 0-3 = Z,Y,X,Mode
     * (1 = pressed); pad_cnt counts TH rising edges (0-3).  pad_ext == 0 keeps the
     * three-button behaviour exactly. */
    uint8_t pad_ext, pad_cnt;
    /* Second port: pad2_on = a three-button pad is plugged in (otherwise every read is $7F, nothing plugged). */
    uint8_t pad2, pad2_th, pad2_on;
    /* Pads latched at the start of the active display (Gens-rr film semantics): the host stores the next input in *_pend,
     * the frame loop applies it at line 38 (first active line) when pend_set. */
    uint8_t pad_pend, pad2_pend, pad2_on_pend, pend_set, pad_line0;
    /* Cartridge SRAM ($200000-$20FFFF), enabled by a write to $A130F1;
     * bit 1 of that write protects it.  Volatile across a reset;
     * sram_dirty: written since the frontend last stored it. */
    uint8_t sram[65536], sram_enable, sram_protect, sram_dirty;
    /* SSF2 mapper (md_rom_mapped()): the 512 KiB ROM bank each of the eight windows of the cartridge space shows,
     * written at $A130F3-$A130FF for windows 1-7; window 0 is always bank 0.  Unused below 4 MiB. */
    uint8_t ssf_bank[8];
    uint8_t zram[8192];
    uint32_t z80_bank;
    z80_t sound_cpu;
    /* The YM2612 as a library chip (md_chip.h): state, dated write queue,
     * sample clock.  The PSG stays a plain member until its own step. */
    MdChip chip;
    MdPsg psg;
    /* The sound chips' shared pipe (md_audio_core.h): FM sample clock,
     * 44.1 kHz resampler, DC filters, output ring, audio hash. */
    MdAudioPipe audio;
    /* Optional: every YM2612 data write, with the FM sample it precedes. */
    void (*ym_log)(void *user, uint64_t sample, unsigned bank, uint8_t reg, uint8_t value);
    void *ym_log_user;
    /* Optional: the other dated sound events, with the FM sample they
     * precede — kind MD_SND_LOG_PSG carries a PSG register write,
     * MD_SND_LOG_YM_RESET the YM2612 reset of the Z80 reset line. */
    void (*snd_log)(void *user, uint64_t sample, unsigned kind, uint8_t value);
    void *snd_log_user;
    uint8_t exact_clock, clock_off;        /* Exact ClownMDEmu mode and master-clock carry shared with GPGX */
    void (*phase_hook)(void *user, const struct MdFull *m); uint16_t phase_line, phase_cycle; uint8_t phase_on_vint; /* optional: called once per frame, phase_cycle cycles into line phase_line */
    uint16_t line_master;                  /* master clocks per line (3420; 3419 with DP_MD_CLOWN_CLOCK, the reference core's 60 Hz frame) */
    uint32_t gdma_rem, gtrip_frame, gdma_done; uint8_t gdma_type, gens_dma;   /* DP_MD_GENS_DMA: Gens' per-line DMA drain (words left, destination type) */
    uint8_t vint_drop;                     /* DP_MD_VINT_DROP: a V-int raised while reg 1 disables it is dropped, not latched (Gens) */
    uint8_t no_vint0;                      /* power-on phase: the first frame's opening V-int never happened */
    uint8_t stopped, fault, irq_pending;   /* irq_pending: vertical interrupt */
    uint8_t hint_pending, hint_counter;
    uint16_t line;
    /* The CPU runs in slices that end with a line; a generated region stops
     * once frame_cycles reaches slice_limit, which events that may let an
     * interrupt in (SR, VDP interrupt enables, STOP) set to zero. */
    uint32_t slice_limit;
    uint32_t cycles, frame_cycles, frames, instructions;
    uint32_t fifo_ready[4], fifo_frame, fifo_slots;
    uint8_t fifo_count, fifo_word_access;
    uint8_t fifo_head, gpgx_bus, zram_phase;
    uint32_t native_hits, fallback_hits;
    uint32_t fault_pc;
    /* Bench-only counters of an MD_PERF build (never hashed; bench variants
     * are the only consumers): Z80 instructions stepped, FM chip samples,
     * PSG ticks, 44.1 kHz frames emitted, tile-run spans, sprite-table
     * entries examined, sprite pixels written.  The runs' ratio, host
     * instructions per unit, feed the split estimates in
     * docs/MEGADRIVE.fr.md; nothing else reads them.  no_* short-circuits
     * of the bench itself (MDPERF_NOAUDIO/NOZ80/NOYM/NOPSG/NOMIX envs, cost
     * models only): a sound part or the Z80 catch-up gets skipped. */
#if defined(MD_PERF)
    uint32_t p_z80, p_ym, p_psg, p_mix, p_span, p_sat, p_sprite_px;
    uint8_t no_audio, no_z80, no_ym, no_psg, no_mix;
#endif
    /* distinct PCs the interpreter started, the explorer's novelty
     * (m0_explore.h); moves with the coverage bitmap, host only */
    uint32_t coverage_locations;
    uint8_t *coverage;
    size_t coverage_bytes;
    /* Optional tail after the ROM bitmap: first fetch at each even WRAM PC.
     * A 68000 instruction occupies at most ten bytes. */
#define MD_WRAM_SAMPLE 11u
#define MD_WRAM_SAMPLES (32768u * MD_WRAM_SAMPLE)
    /* The sound Z80's code translated from a profile (z80_ram_run of
     * md_full_z80.c), NULL: all interpreted.  z80_seen, when set, collects
     * the instructions the interpreter runs from Z80 RAM: the profile. */
    void (*z80_native)(z80_t *cpu, uint8_t *ram, uint64_t stop);
    struct MdZ80Seen *z80_seen; /* MD_Z80_SEEN entries */
    uint32_t *screen;   /* 320x224 ARGB (320x240 with mul_fixed bit 1), drawn line by line when set */
    /* per-line hook (the ESP32 frontend renders its RGB565 ring with it);
     * called at the end of every active line, before the ARGB row write */
    void (*line_hook)(void *user, const struct MdFull *m, unsigned line);
    void *hook_user;
    /* Wait loops (m68k_wait.h).  A platform opts in with wait_ram: the host pointer of `size` bytes of RAM (68000
     * byte order) that only this CPU writes while it waits, NULL elsewhere.  wait_horizon gives the cycles during which
     * no interrupt can arrive (0: do not skip); without it, what is left of the slice. */
    uint8_t *(*wait_ram)(void *user, uint32_t addr, unsigned size);
    uint32_t (*wait_horizon)(void *user);
    void *wait_user;
    /* Of these the Mega Drive uses none (branch_at belongs to the shared runtime); they keep the layout of saved states. */
    uint32_t chain_end, chain_at, branch_at;
    uint8_t chained;
    uint64_t wait_skipped;   /* instructions accounted without being run */
    MdWait wait;
} MdFull;
/* The state as blocks through io (m0_state_io.h); host pointers stay. */
void md_full_state_io(MdFull *m, void (*io)(void *data, uint32_t bytes, void *ctx), void *ctx, int load);

#ifdef MD_ROM_EXTERNAL   /* PC build whose ROM is loaded at run time (md_rom_ext.c) */
extern const uint8_t *md_rom;
extern uint32_t md_rom_size;
int md_rom_load(const char *path);
#else
extern const uint8_t md_rom[];
extern const uint32_t md_rom_size;
#endif
/* ---- Cartridge space ($000000-$3FFFFF) ----
 * Up to 4 MiB the ROM appears as it is.  A larger one is banked (SSF2 mapper): the CPU address and the ROM offset
 * differ, and everything that reads or names ROM goes through md_rom_at(). */
#define MD_CART_SPACE 0x400000u
#define MD_WINDOW_SHIFT 19u                                  /* 512 KiB windows */
static inline int md_rom_mapped(void) { return md_rom_size > MD_CART_SPACE; }
/* Where CPU address `a` reads in the ROM; md_rom_size or more: nothing there. */
static inline uint32_t md_rom_at(const MdFull *m, uint32_t a) {
    if (__builtin_expect(!md_rom_mapped(), 1)) return a;
    if (a >= MD_CART_SPACE) return UINT32_MAX;
    return (uint32_t)m->ssf_bank[a >> MD_WINDOW_SHIFT] << MD_WINDOW_SHIFT | (a & ((1u << MD_WINDOW_SHIFT) - 1u));
}
/* The window of `a` shows the bank the reset shows: the only view translated code is made for. */
static inline int md_rom_identity(const MdFull *m, uint32_t a) {
    return !md_rom_mapped() || a >= MD_CART_SPACE || m->ssf_bank[a >> MD_WINDOW_SHIFT] == a >> MD_WINDOW_SHIFT;
}

void md_full_reset(MdFull *m);
/* Rebuilds the CRAM palette LUTs (after an external state load). */
void md_full_cram_sync(MdFull *m);
/* What one line's render needs besides VRAM: the registers, VSRAM and the
 * CRAM RGB565 LUT as they were at the end of that line.  The ESP32
 * frontend captures one per active line and has the second core render the
 * line later; VRAM itself is read at render time, so a write during active
 * display can show through — the registers and the palette cannot. */
typedef struct {
    uint16_t reg[24];
    uint8_t vsram[80];
    uint16_t cram[64];
    uint16_t cram_raw[64];   /* the 12-bit CRAM words, for the GPU capture */
} MdLineCtx;
void md_full_line_ctx(const MdFull *m, MdLineCtx *c);
void md_full_render_line565_ctx(const MdFull *m, const MdLineCtx *c, unsigned y, uint16_t *row);
static inline int md_gpgx_clock(const MdFull *m) {
    return m->gpgx_bus && !m->exact_clock && m->line_master == 3420u;
}

#define MD_PAL 1u
#define MD_SCREEN_240 2u
static inline unsigned md_frame_lines(const MdFull *m) { return m->mul_fixed & MD_PAL ? 313u : 262u; }
/* V30 (register 1 bit 3) exists on PAL consoles only (Genesis Technical Overview, mode set register 2). */
static inline unsigned md_active_lines(const MdFull *m) {
    return (m->mul_fixed & MD_PAL) && (m->vdp_reg[1] & 8u) ? 240u : 224u;
}
/* lines of a frame before its active display: the frame starts at the V-int */
static inline unsigned md_blank_lines(const MdFull *m) { return md_frame_lines(m) - md_active_lines(m); }
static inline unsigned md_screen_rows(const MdFull *m) { return m->mul_fixed & MD_SCREEN_240 ? 240u : 224u; }
uint8_t md_full_read8(MdFull *m, uint32_t addr);
uint16_t md_full_read16(MdFull *m, uint32_t addr);
uint32_t md_full_read32(MdFull *m, uint32_t addr);
void md_full_write8(MdFull *m, uint32_t addr, uint8_t value);
void md_full_write16(MdFull *m, uint32_t addr, uint16_t value);
void md_full_write32(MdFull *m, uint32_t addr, uint32_t value);
void md_full_execute(MdFull *m, uint16_t op);
void md_full_step_interp(MdFull *m);
void md_full_step_native(MdFull *m);
void md_full_idle(MdFull *m, unsigned a, unsigned b, uint32_t test_pc, uint32_t branch_pc);
uint32_t md_full_gens_dma_line(MdFull *m);
void md_full_frame(MdFull *m, int native);
void md_full_frame_from(MdFull *m, int native, int resume);
void md_full_render(const MdFull *m, uint32_t *pixels, unsigned stride);
void md_full_render_line(const MdFull *m, unsigned y, uint32_t *row);
void md_full_render_line565(const MdFull *m, unsigned y, uint16_t *row);
/* Xtensa-vs-C check of the tile runs (built under MD_VIDEO_ASM only). */
int md_span_selftest(MdFull *scratch);
void md_full_audio_reset(MdFull *m);
void md_full_sound_write(MdFull *m, uint32_t addr, uint8_t value);
uint8_t md_full_sound_read(MdFull *m, uint32_t addr);
void md_full_sound_control(MdFull *m, unsigned reset_line, uint8_t value);
void md_full_sound_frame(MdFull *m);
void md_full_sound_line(MdFull *m, unsigned line);
void md_full_gens_trip(MdFull *m, uint32_t at);
int md_full_gens_dmaph(void);
/* Moves up to max stereo frames (44.1 kHz, L then R) into samples. */
unsigned md_full_audio_read(MdFull *m, int16_t *samples, unsigned max);
/* Bench counters (MD_PERF builds only). */
#if defined(MD_PERF)
#define MD_PERF_ADD(m, n) (++((MdFull *)(m))->n)
#define MD_PERF_ADD_N(m, n, k) (((MdFull *)(m))->n += (uint32_t)(k))
#else
#define MD_PERF_ADD(m, n) ((void)0)
#define MD_PERF_ADD_N(m, n, k) ((void)0)
#endif
/* The sound events snd_log reports. */
enum { MD_SND_LOG_PSG, MD_SND_LOG_YM_RESET };
uint32_t md_full_hash(const MdFull *m);
#ifdef MD_VIDEO_CAPTURE
/* A GPU compositor (../video/md_capture.h): every VRAM writer marks its
 * 256-byte block; the capture clears the marks. */
extern uint8_t md_vram_dirty[65536 >> 8];
extern void (*md_video_capture_hook)(const MdFull *m, unsigned line, const MdLineCtx *ctx);
#endif
#endif
