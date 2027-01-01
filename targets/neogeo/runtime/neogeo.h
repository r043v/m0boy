#ifndef M0BOY_NEOGEO_H
#define M0BOY_NEOGEO_H

#include <stddef.h>
#include <stdint.h>
#include "z80.h"
#include "neogeo_audio.h"

enum { NG_LINE_CYCLES = 768, NG_LINES = 264, NG_FRAME_CYCLES = NG_LINE_CYCLES * NG_LINES };
enum { NG_WIDTH = 320, NG_HEIGHT = 224, NG_PCM_RATE = 55556 };

typedef enum {
    NG_NONE, NG_P, NG_BIOS, NG_M, NG_SM1, NG_WRAM, NG_SRAM, NG_ZRAM,
    NG_PALETTE, NG_VRAM, NG_IO, NG_ZPORT, NG_S, NG_SFIX, NG_C, NG_V, NG_LO, NG_LSPC
} NgDomain;
typedef enum { NG_READ, NG_WRITE, NG_EXEC, NG_IRQ, NG_BANK, NG_FRAME, NG_RESET, NG_SCANLINE, NG_IRQ_RAISE, NG_ANIMATION, NG_EVENT_COUNT } NgEventKind;
typedef enum { NG_MAIN, NG_SOUND, NG_VIDEO, NG_BOARD } NgDevice;

typedef struct {
    NgEventKind kind;
    NgDevice device;
    NgDomain domain;
    uint32_t address, offset, value, size;
    uint64_t cycle; /* 12 MHz main CPU clock */
} NgEvent;
typedef void (*NgPcm)(void *user, int16_t left, int16_t right);
typedef void (*NgObserve)(void *user, const NgEvent *event);

typedef struct { const uint8_t *bytes; uint32_t size; } NgRom;
typedef struct { NgRom p, bios, m, sm1, s, sfix, c, v, lo; } NgRoms;

typedef struct {
    uint8_t p1, p2, starts, coins, dips;
    uint8_t test;
} NgInputs; /* pressed switches are set, except dips (raw byte) */

typedef struct {
    uint32_t address;
    uint16_t value;
    uint8_t size;
} NgVideoWrite;

typedef struct {
    uint8_t wram[0x10000], sram[0x10000], zram[0x800];
    uint16_t palette[2][0x1000], vram[0x8800];
    uint64_t cycle, frame, raster_at, watchdog_at, ym_at[2], zcycle;
    uint64_t rtc_shift, rtc_pulse_origin, rtc_data_origin;
    uint32_t timer_reload, p_bank, rtc_epoch, rtc_half_period, rtc_data_period;
    uint32_t armed_addr, main_pending, frame_phase;
    uint8_t armed_read, armed_value, irq_delay[3], irq_late;
    uint16_t vaddr, vmod, vmode, vread;
    uint8_t anim, anim_timer, irq, sys, sound_command, sound_reply, sound_pending, nmi_enable;
    uint8_t m_bank[4], ym_addr[2], ym_status;   /* the YM register file lives in the chip (audio.regs) */
    uint8_t board_io[128], rtc_pins, rtc_command, rtc_serial, rtc_tp, rtc_data, rtc_mame_tp;
    NgInputs input;
    NgInputs input_vblank;   /* switches as latched at the VBlank that drives the BIOS poll */
    NgAudioState audio;
    NgVideoWrite video_writes[2];
    uint8_t video_write_count;
} NgState;

typedef struct {
    uint32_t d[8], a[8], pc, usp, cycles, instructions;
    uint16_t sr, opcode;
    uint8_t stopped, fault;
} NgMainState;

typedef struct {
    NgState board;
    NgMainState main;
    uint8_t sound[offsetof(z80_t, user)];
} NgSnapshot;

typedef struct NgBiosHle NgBiosHle;
typedef struct NgMachine NgMachine;
/* Watchdog refresh window written by every BIOS IRQ entry ($300001 poke). */
enum { NG_WATCHDOG_CYCLES = 1622015 };

/* internals shared with neogeo_bios_hle.c (the struct itself stays private) */
void ng_bios_hle_set_rom(NgMachine *m, NgRom synthetic);
NgRom ng_bios_hle_current_rom(const NgMachine *m); /* the BIOS window mapped now */
void ng_bios_hle_return(NgMachine *m);          /* pop the game's return address into PC */
void ng_bios_hle_spend(NgMachine *m, unsigned cycles);
void ng_bios_hle_invalidate_picture(NgMachine *m);
/* HLE service helpers: the game's registers, the BIOS stack frame (RTE:
 * restore SR and PC from the exception frame), the video registers as a BIOS
 * word write would reach them, and the work the replaced instructions would
 * have been charged (cycles and executed-instruction count). */
void ng_bios_hle_regs(const NgMachine *m, uint32_t d[8], uint32_t a[8]);
/* Write back a register file (the d/a arrays from ng_bios_hle_regs, possibly
 * modified): a service that reproduces the caller-visible register residue of
 * a BIOS routine needs the exact d/a left behind, not just the return PC. */
void ng_bios_hle_set_regs(NgMachine *m, const uint32_t d[8], const uint32_t a[8]);
void ng_bios_hle_palette_write(NgMachine *m, unsigned index, uint16_t value);
void ng_bios_hle_video_write(NgMachine *m, unsigned reg, uint16_t value);
/* A board-bus byte/word read (the sound reply $320000), observer silenced like ng_poke. */
uint32_t ng_bios_hle_peek(NgMachine *m, uint32_t address, unsigned n);
void ng_bios_hle_rte(NgMachine *m);
void ng_bios_hle_set_opcode(NgMachine *m, uint16_t opcode);
void ng_bios_hle_work(NgMachine *m, unsigned cycles, unsigned instructions);
/* HLE BIOS state owned by neogeo_bios_hle.c (one per machine, NULL by default) */
NgBiosHle *ng_bios_hle_state(NgMachine *m);
void ng_set_bios_hle_state(NgMachine *m, NgBiosHle *h);

NgMachine *ng_create(const NgRoms *rom);
/* A memory card in the slot: 2 KiB, 8 bits wide, as the original one.  The host owns and stores `data`; NULL takes
 * the card out (the power-on state).  The card is not part of NgState: it is a medium, like a disk. */
enum { NG_CARD_SIZE = 0x800 };
void ng_card_insert(NgMachine *m, uint8_t *data, int write_protected);
void ng_destroy(NgMachine *m);
const uint8_t *ng_dac_table(const NgMachine *m);
void ng_render_line(NgMachine *m, unsigned line, uint32_t pixels[NG_WIDTH]);
void ng_prepare_line_list(NgMachine *m, unsigned line);
/* The loaded cartridge/BIOS regions (borrowed, not copied). */
void ng_cart_roms(const NgMachine *m, NgRoms *out);
void ng_pcm(NgMachine *m, NgPcm sink, void *user);
void ng_observe(NgMachine *m, NgObserve observe, void *user);
NgState *ng_state(NgMachine *m);
void ng_main_state(const NgMachine *m, NgMainState *cpu);
/* Main native/interpreted, then sound native/interpreted. */
/* 68000 instructions of wait loops accounted without being run. */
uint64_t ng_wait_skipped(const NgMachine *m);
void ng_code_stats(const NgMachine *m, uint64_t count[4]);
const z80_t *ng_sound_state(const NgMachine *m);
void ng_set_sound_pc(NgMachine *m, uint16_t pc);
int ng_invert_sound_condition(NgMachine *m, int condition);
void ng_seed_sound(NgMachine *m, uint8_t a, uint16_t sp);
void ng_save(const NgMachine *m, NgSnapshot *out);
void ng_load(NgMachine *m, const NgSnapshot *in);
/* FNV-1a over the board, main CPU and sound CPU state. */
uint64_t ng_state_hash(const NgMachine *m);
void ng_set_pc(NgMachine *m, uint32_t pc);
void ng_bios_hle_set_a7(NgMachine *m, uint32_t a7);
void ng_bios_hle_set_a5(NgMachine *m, uint32_t a5);
/* Boot construction helpers: set the supervisor status register and place the
 * machine on a given frame/cycle timeline (board and CPU counters together). */
uint16_t ng_bios_hle_sr(const NgMachine *m);
void ng_bios_hle_set_sr(NgMachine *m, uint16_t sr);
int ng_bios_hle_euro_sound(NgMachine *m);
void ng_bios_hle_set_timeline(NgMachine *m, uint64_t frame, uint64_t cycle);
/* RTC epoch in seconds since 1970 (uPD4990A calendar). */
void ng_set_rtc_epoch(NgMachine *m, uint32_t seconds);
int ng_invert_condition(NgMachine *m, int condition);
unsigned ng_irq_ready(const NgMachine *m);
void ng_irq_delay(NgMachine *m, unsigned source, unsigned steps);
/* Interpreter fallbacks reported in deepeel's coverage v1: the 68000 at
 * `pc` and the sound Z80 at `pc` in its ROM domain (M or SM1 at `off`). */
void ng_cov_main(const NgMachine *m, uint32_t pc);
void ng_cov_sound(const NgMachine *m, uint16_t pc, NgDomain domain, uint32_t off, const z80_decoded_t *d);
int ng_arm_read(NgMachine *m, uint32_t address, uint8_t value);
void ng_poke(NgMachine *m, uint32_t address, uint8_t value);
void ng_poke16(NgMachine *m, uint32_t address, uint16_t value);  /* same, one word access */
void ng_reset(NgMachine *m);
/* One main CPU instruction, interrupt or idle period, plus elapsed peripheral cycles. */
extern int ng_native_off; /* --interp: both CPUs run the reference interpreter */
int ng_step(NgMachine *m);
int ng_step_sound(NgMachine *m);
int ng_frame(NgMachine *m);
void ng_bios_hle_frame(NgMachine *m);
/* Inspect the current VRAM without generating device bus events. */
void ng_render(NgMachine *m, uint32_t pixels[NG_WIDTH * NG_HEIGHT]);
/* Enable visible raster fetches and retain the last complete scanned frame. */
void ng_scanout(NgMachine *m, int enabled);
const uint32_t *ng_picture(const NgMachine *m);
#ifdef NG_VIDEO_CAPTURE
/* A GPU compositor (../video/neogeo_capture.h): every VRAM and palette
 * writer marks its 256-byte block; the capture clears the marks. */
extern uint8_t ng_vram_dirty[0x11000 / 256];
extern uint8_t ng_pal_dirty[0x4000 / 256];
extern void (*ng_video_capture_hook)(NgMachine *m, unsigned line);
#endif
uint16_t ng_peek16(const NgMachine *m, uint32_t address);
/* uPD4990A calendar at the machine's current cycle, BCD packed: year<<40 |
 * (month<<4|weekday)<<32 | day<<24 | hour<<16 | minute<<8 | second. */
uint64_t ng_rtc_calendar(const NgMachine *m);
NgDomain ng_main_rom(const NgMachine *m, uint32_t address, uint32_t *offset);
NgDomain ng_sound_rom(const NgMachine *m, uint16_t address, uint32_t *offset);

/* Internal YM2610 synthesis interface. */
typedef unsigned (*NgSampleRead)(void *user, NgAdpcm *channel, unsigned bank);
void ng_ym_reset(NgAudioState *audio, uint64_t cycle);
/* The chip interface: a write dated at OPNB samples (one in flight), its
 * application, the render entry.  busy_until stays the board's: it needs
 * the write's exact cycle, a sample date does not carry it. */
void ng_chip_write(NgAudioState *a, uint64_t date, unsigned bank, unsigned reg, uint8_t value);
void ng_chip_apply(NgAudioState *a);
void ng_ym_write(NgAudioState *a, unsigned bank, unsigned reg, uint8_t value);
void ng_ym_sample(NgAudioState *a, NgSampleRead read, void *user, NgPcm sink, void *sink_user);
/* Measurement only: advance the sample clock without synthesizing (host --no-audio). */
extern int ng_skip_audio;

#endif
