/* The PC Engine machine: the HuC6280, the VDC, the VCE's palette, the
 * PSG, the timer and the pad around 8 KiB of WRAM and the cartridge.  A
 * frame runs line by line — the CPU gets its 455 cycles (1365 master
 * clocks at 7.16 MHz), then the VDC's line work runs — so a mid-frame
 * register write applies from the next line's latches.  One machine per
 * firmware (as the other runtimes' own machine): the runtime owns it, the
 * host feeds machine.input (the standard button bit order) and draws
 * through machine.row(). */
#ifndef PCE_RUNTIME_H
#define PCE_RUNTIME_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h>
#include <stdint.h>

#if defined(__has_include)
#if __has_include("pce_config.h")
#include "pce_config.h"
#endif
#endif
#include "huc6280.h"
#include "vdc.h"
#include "psg.h"

/* pce.input: bit 0 I, 1 II, 2 Select, 3 Run, 4 Up, 5 Right, 6 Down, 7 Left */
#define PCE_BTN_I      0x01
#define PCE_BTN_II     0x02
#define PCE_BTN_SELECT 0x04
#define PCE_BTN_RUN    0x08
#define PCE_BTN_UP     0x10
#define PCE_BTN_RIGHT  0x20
#define PCE_BTN_DOWN   0x40
#define PCE_BTN_LEFT   0x80

typedef struct {
    huc6280_t cpu;
    vdc_t vdc;
    psg_t psg;
    uint8_t wram[8192];
    uint16_t vce_colors[512]; /* the 9-bit words */
    uint16_t vce_lut[512];    /* RGB565 */
    uint16_t vce_final[512];  /* what a pixel reads: the color-0 entries
                               * already aliased to entry 0, so the pixel
                               * path takes the table without a test */
    uint8_t vce_cr;
    unsigned vce_address;
    /* the timer: 1024 CPU cycles a tick, the IRQ latched to the ack */
    uint8_t timer_load;
    int timer_value;   /* -1 during the reload gap (reads as $FF) */
    uint8_t timer_enable;
    uint8_t timer_reload;
    uint8_t timer_irq;
    uint32_t timer_clock;
    /* the pad: the host's byte, the port's SEL latch */
    uint8_t input;
    uint8_t pad_sel, pad_clr, pad_idx;   /* SEL / CLR and the multitap's port counter (the reference core enables the tap) */
    uint32_t frames;
    /* VDC wait states (the reference core stalls a VRAM access while the SATB DMA holds the bus) */
    uint64_t line_master;   /* master clocks at the current line's start */
    uint32_t line_cycles;   /* cpu.cycles at that moment */
    uint64_t sat_end;       /* master clock the SATB DMA ends */
    uint8_t vdc_pending;    /* a VRAM access is parked behind the DMA */
    /* what the display showed this frame (the harness's window) */
    unsigned active_width, active_height, first_active_line;
    uint8_t have_frame;
    uint16_t rowbuf[1024];
#ifdef PCE_CD
    /* PC Engine CD RAM: MPR pages $68-$87 (256 KiB) and, per 2 KiB chunk,
     * the disc offset whose bytes were loaded there (-1 when not from disc) */
    uint8_t cd_ram[0x40000];
    int32_t cd_source[0x40000 / 2048];
#endif
    /* row_raw: the row callback takes the VDC's linebuf (9-bit palette
     * indices) instead of the rowbuf's RGB565 — the two-core frontends
     * apply the VCE on the render core */
    unsigned row_raw;
    void (*row)(void *host, unsigned line, const uint16_t *pixels, unsigned width);
    void *host;
} pce_t;

/* rom must live as long as the machine; its size is padded to 8 KiB
 * pages by the project generator */
#ifndef M0_TL
#define M0_TL
#endif
extern M0_TL pce_t machine;
#ifdef PCE_VIDEO_CAPTURE
extern uint8_t pce_vram_dirty[65536 >> 8];
extern uint8_t pce_sat_dirty[512 >> 8];
extern uint8_t pce_pal_dirty[1024 >> 8];
extern int pce_video_capture_active;
extern void (*pce_video_capture_hook)(const pce_t *p, unsigned row);
#endif
/* The state as blocks through io (m0_state_io.h); host pointers stay. */
void pce_state_io(void (*io)(void *data, uint32_t bytes, void *ctx), void *ctx, int load);
#ifndef PCE_CD
/* The explorer's snapshots (pce_bridge_state.h). */
void pce_bridge_state_io(void (*io)(void *data, uint32_t bytes, void *ctx), void *ctx, int load);
#endif
void pce_init(const uint8_t *rom, uint32_t rom_bytes);
void pce_reset(void);
/* an in-process snapshot: the machine and the frame loop's clocks (host
 * pointers included, so it does not outlive the run) */
size_t pce_snapshot_size(void);
void pce_snapshot_save(void *state);
void pce_snapshot_load(const void *state);
/* one frame (262 lines): emulation, then the row callback has drawn the
 * frame's lines (256 or 352 pixels wide).  Call once per frame. */
void pce_frame(void);
extern unsigned pce_frame_start_line;
extern int pce_sat_offset;
extern unsigned pce_scale_permille;
/* the frame's sound: n samples of unsigned PCM at rate Hz */
void pce_audio(uint8_t *dst, unsigned n, unsigned rate);
/* the consoles' drivers' entry points (fixed 11025 Hz) */
void pce_audio_set_rate(unsigned rate);
void pce_audio_render(uint8_t *buffer, unsigned n);

#ifdef __cplusplus
}
#endif
#endif
