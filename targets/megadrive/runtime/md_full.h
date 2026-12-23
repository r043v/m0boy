#ifndef M0BOY_MD_FULL_H
#define M0BOY_MD_FULL_H
#include <stddef.h>
#include <stdint.h>
#include "z80.h"
#include "md_ym2612.h"

typedef struct {
    uint16_t tone[3], counter[4], lfsr;
    uint8_t volume[4], noise, latch, high[4];
} MdPsg;

/* A wait loop being followed (md_m68k_wait.h): host side only, never machine state. */
#define MD_WAIT_MAX 8
typedef struct {
    uint32_t pc[MD_WAIT_MAX];                         /* its instructions, in order */
    struct { uint8_t *at; uint8_t size, step; } add[4];   /* the RAM counters one lap advances */
    uint32_t head_cycles, head_instructions;
    uint32_t rejected[16];                            /* backward branches already found not to close a wait loop */
    uint8_t length, adds, next;                       /* length 0: none followed */
} MdWait;

/* PC reference machine for the 68000 recompiler. ROM instructions can be
 * dispatched from generated C; uncovered addresses use md_step_interp. */
typedef struct MdFull {
    uint32_t d[8], a[8], pc, usp;
    uint16_t sr, last_opcode;
    /* Recorder compatibility: MAME's fixed 54-clock MULU/MULS instead of the
     * MC68000's 38+2n (set by the Neo Geo runtime from NG_MAME_ALU_TIMING). */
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
    uint8_t zram[8192];
    uint32_t z80_bank;
    z80_t sound_cpu;
    MdYm2612 ym;
    MdPsg psg;
    /* Audio time in master clocks (68000 x7, Z80 x15, one FM sample per
     * 1008); output frames wait in audio_out until the frontend takes them. */
    uint64_t audio_time;
    /* master-clock position (x AUDIO_RATE) of the next 44.1 kHz output
     * frame; runs between FM samples so no emitter keeps a division */
    uint64_t audio_next;
    uint32_t psg_rest;
    int32_t audio_last[2], audio_dc[2];
    /* one frame of 44.1 kHz stereo is 735-736 frames */
    int16_t audio_out[2 * 768];
    uint32_t audio_frames, audio_hash;
    /* Optional: every YM2612 data write, with the FM sample it precedes. */
    void (*ym_log)(void *user, uint64_t sample, unsigned bank, uint8_t reg, uint8_t value);
    void *ym_log_user;
    uint8_t exact_clock, clock_off;        /* DP_MD_CLOWN_CLOCK=exact: master-clock bookkeeping of the reference (frame 895780, carry in master units) */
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
    uint32_t native_hits, fallback_hits;
    uint32_t fault_pc;
    /* Bench-only counters of an MD_PERF build (never hashed; bench variants
     * are the only consumers): Z80 instructions stepped, FM chip samples,
     * PSG ticks, tile-run spans, sprite-table entries examined, sprite
     * pixels written.  The runs' ratio, host instructions per unit, feed
     * the split estimates in docs/MEGADRIVE.fr.md; nothing else reads them.
     * no_* short-circuits of the bench itself (MDPERF_NOAUDIO/NOZ80 envs,
     * cost models only): the audio chip or the Z80 catch-up gets skipped. */
#if defined(MD_PERF)
    uint32_t p_z80, p_ym, p_psg, p_span, p_sat, p_sprite_px;
    uint8_t no_audio, no_z80;
#endif
    /* distinct PCs the interpreter started, the explorer's novelty
     * (m0_explore.h); moves with the coverage bitmap, host only */
    uint32_t coverage_locations;
    uint8_t *coverage;
    size_t coverage_bytes;
    uint32_t *screen;   /* 320x224 ARGB, drawn line by line when set */
    /* per-line hook (the ESP32 frontend renders its RGB565 ring with it);
     * called at the end of every active line, before the ARGB row write */
    void (*line_hook)(void *user, const struct MdFull *m, unsigned line);
    void *hook_user;
    /* Wait loops (md_m68k_wait.h).  A platform opts in with wait_ram: the host pointer of `size` bytes of RAM (68000
     * byte order) that only this CPU writes while it waits, NULL elsewhere.  wait_horizon gives the cycles during which
     * no interrupt can arrive (0: do not skip); without it, what is left of the slice. */
    uint8_t *(*wait_ram)(void *user, uint32_t addr, unsigned size);
    uint32_t (*wait_horizon)(void *user);
    void *wait_user;
    /* Chained compiled code (Neo Geo): an instruction may start without going
     * back to the runtime while `cycles` is before `chain_end`.  `chain_at` is
     * where the current one started, `branch_at` the short backward branch
     * that ended a chain. */
    uint32_t chain_end, chain_at, branch_at;
    uint8_t chained;
    uint64_t wait_skipped;   /* instructions accounted without being run */
    MdWait wait;
#ifdef MD_EXT_BUS
    /* Sound-CPU use (Saturn SCSP, any 68000 whose bus is not a Mega Drive's): when ext_rd is set every access of the CPU goes through
     * ext_rd/ext_wr (24-bit address, size 1/2/4 -> 1/2/4 bytes of the access), ext_level gives the interrupt level (0-7, autovector) and
     * ext_ack is told when one is taken.  md_full_ext_reset / md_full_ext_run (md_full_cpu.c) drive it. */
    uint32_t (*ext_rd)(void *user, uint32_t addr, unsigned size);
    void (*ext_wr)(void *user, uint32_t addr, unsigned size, uint32_t value);
    unsigned (*ext_level)(void *user);
    void (*ext_ack)(void *user, unsigned level);
    void *ext_user;
    uint32_t ext_rd_wait;   /* wait cycles of every read bus cycle (instruction words included) */
    /* Direct windows around ext_rd/ext_wr, for accesses with nothing to do but
     * move bytes.  A platform opens them only while no observer wants those
     * accesses; all zero means closed.  Reads at win_rom_lo .. +win_rom_len-1
     * come from win_rom[address] (both bytes of a word are readable there);
     * the megabyte numbered win_ram_tag-1 is a 64 KiB RAM, mirrored. */
    const uint8_t *win_rom;
    uint32_t win_rom_lo, win_rom_len, win_ram_tag;
    uint8_t *win_ram;
    /* MD_SOUND_NATIVE only: the window of win_rom as writable memory (NULL: writes there go through ext_wr), and the
     * compiled code of the program in it: 1 when it ran, 0 when the instruction at pc is the interpreter's. */
    uint8_t *win_rom_w;
    int (*ext_native)(struct MdFull *m);
#endif
} MdFull;
/* The state as blocks through io (m0_state_io.h); host pointers stay. */
void md_full_state_io(MdFull *m, void (*io)(void *data, uint32_t bytes, void *ctx), void *ctx, int load);
#ifdef MD_EXT_BUS
void md_full_ext_reset(MdFull *m);               /* SSP and PC from the vectors at 0 and 4, supervisor, mask 7 */
void md_full_ext_run(MdFull *m, uint32_t cycles); /* runs about `cycles` 68000 cycles (a STOP idles the rest) */
#endif

#ifdef MD_ROM_EXTERNAL   /* PC build whose ROM is loaded at run time (md_rom_ext.c) */
extern const uint8_t *md_rom;
extern uint32_t md_rom_size;
int md_rom_load(const char *path);
#else
extern const uint8_t md_rom[];
extern const uint32_t md_rom_size;
#endif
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
} MdLineCtx;
void md_full_line_ctx(const MdFull *m, MdLineCtx *c);
void md_full_render_line565_ctx(const MdFull *m, const MdLineCtx *c, unsigned y, uint16_t *row);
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
#else
#define MD_PERF_ADD(m, n) ((void)0)
#endif
uint32_t md_full_hash(const MdFull *m);
#endif
