/* The NES machine: the 6502, the PPU and the APU around 2 KiB of RAM and
 * an NROM cartridge (16 or 32 KiB of PRG mirrored per its size, 8 KiB of
 * CHR ROM).  A frame runs line by line — the CPU gets its 341/3 cycles,
 * then the PPU renders the line — so a mid-frame register write applies
 * from the next line, which is when Super Mario Bros makes its own.
 * One machine per firmware (as the Z80 runtime's own machine): the runtime
 * owns it, the host feeds machine.input (the standard controller bit order)
 * and takes the 160x128 picture through machine.ppu.panel/panel_out (ppu.h),
 * machine.ppu.skip leaving a frame out. */

/* the generated project's config first: NES_PPU_REFERENCE gates struct
 * fields (ppu.h, the row callback below) every translation unit must agree
 * on; the checkout has no nes_config.h, the harness passes the define. */
#if __has_include("nes_config.h")
#include "nes_config.h"
#endif
#ifndef NES_PORT
#define NES_PORT 0
#endif
#ifndef NES_RUNTIME_H
#define NES_RUNTIME_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

#include "6502.h"
#include "apu.h"
#include "ppu.h"

/* nes.input: bit 0 A, 1 B, 2 Select, 3 Start, 4 Up, 5 Down, 6 Left, 7 Right */
#define NES_A 0x01
#define NES_B 0x02
#define NES_SELECT 0x04
#define NES_START 0x08
#define NES_UP 0x10
#define NES_DOWN 0x20
#define NES_LEFT 0x40
#define NES_RIGHT 0x80

void nes_mmc1_write(uint16_t at, uint8_t value);

typedef struct {
    nes6502_t cpu;
    nes_ppu_t ppu;
    nes_apu_t apu;
    uint8_t ram[2048];
    uint8_t oam[256];
#ifndef NES_NO_PRG_RAM
#define NES_NO_PRG_RAM 0
#endif
#if !NES_NO_PRG_RAM
    uint8_t wram[8192];    /* cartridge PRG-RAM, $6000-$7FFF (MMC1/MMC3 boards) */
#endif
    uint8_t chr_ram[8192]; /* CHR-RAM cartridges': the PPU writes it through
                            * $2007 (ROM cartridges leave the board's) */
    const uint8_t *prg;
    uint32_t prg_size;
    const uint8_t *chr;     /* the 8 KiB the PPU sees */
    const uint8_t *chr_base; /* CHR-ROM; over 8 KiB, CNROM switches it */
    uint8_t chr_banks, chr_bank;
    uint8_t mmc_shift, mmc_count, mmc_ctrl, mmc_chr0, mmc_chr1, mmc_prg; /* MMC1 */
#if NES_MMC3_ABLE
    uint8_t mmc3_select, mmc3_reg[8], mmc3_latch, mmc3_count, mmc3_irq_on;
#endif
    uint8_t input;         /* the host writes it before each frame */
    uint8_t input2;        /* the second controller, same bit order (0: nothing pressed) */
    uint8_t shift[2];      /* the controllers' serial shifters */
    uint8_t strobe;
    uint32_t arm_at;       /* C14: address + 1 whose next CPU read returns arm_val, once (0: none) */
    uint8_t arm_val;
    uint8_t pad_reads;     /* $4016/$4017 reads since the latch: bit0 pad1, bit1 pad2,
                            * 4-bit counters (the ninth read onward reports 1) */
    uint32_t dots;         /* PPU dots into the current line's CPU slice */
    uint32_t line;
    uint32_t line_left;    /* CPU cycles a line cut by an observer still owes, 0 between lines */
    uint32_t line_until;   /* cpu.cycles at which the current line ends: absolute, so
                            * an instruction or DMA overrun is taken off the next one */
    uint32_t frames;       /* completed nes_frame calls (the m0input probe) */
#ifdef NES_PPU_REFERENCE
    /* the reference renderer's lines (the host harness), 264 pixels in
     * fetch order: screen pixel c at c + ppu.x */
    void (*row)(void *host, unsigned line, const uint16_t *pixels);
#endif
    void *host;
} nes_t;

/* The iNES mapper number, set before nes_init (NES_MAPPER by default): the
 * sizes alone do not tell AxROM from UxROM. */
#ifndef M0_TL
#define M0_TL   /* -DM0_TL=__thread: one machine per worker thread */
#endif
extern M0_TL unsigned nes_mapper;
/* cpu.irq_line is the wired OR of its sources */
#define NES_IRQ_MAPPER 1u
#define NES_IRQ_APU    2u
/* the UxROM bank a written value selects among `banks` 16 KiB ones: the address lines of the next power of two,
 * the unpopulated banks mirroring the first ones (a 48 KiB image) */
static inline unsigned nes_uxrom_bank(uint8_t value, unsigned banks) {
    unsigned mask = 1;
    while (mask < banks) mask <<= 1;
    const unsigned bank = value & (mask - 1u);
    return bank < banks ? bank : bank - banks;
}
void nes_axrom_write(uint8_t value);

/* NROM: prg 16 or 32 KiB, chr 8 KiB, vertical_mirror from iNES flags 6. */
#ifndef M0_TL
#define M0_TL
#endif
extern M0_TL nes_t machine;

/* the APU's share of the IRQ line */
static inline void nes_apu_irq_line(nes_t *nes) {
    nes->cpu.irq_line = (uint8_t)((nes->cpu.irq_line & ~NES_IRQ_APU) |
                                  (nes->apu.frame_irq | nes->apu.dmc_irq ? NES_IRQ_APU : 0u));
}
uint8_t nes_bus_read(uint16_t at);
/* hands the DMC the byte it asks for; 1 if one was fetched */
static inline int nes_apu_dmc_feed(nes_t *nes) {
    if (!nes_apu_dmc_wants(&nes->apu)) return 0;
    nes_apu_dmc_fill(&nes->apu, nes_bus_read(nes_apu_dmc_address(&nes->apu)));
    return 1;
}
/* after a write to an APU register: a sample just started is fetched at once
 * (without the stolen cycles, which a translated region could not see) */
static inline void nes_apu_written(nes_t *nes) {
    nes_apu_dmc_feed(nes);
    nes_apu_irq_line(nes);
}
/* a line's CPU time to the frame sequencer, once line_until and dots have
 * moved past it: 113 or 114 cycles (PAL 106 or 107), as the thirds fell */
static inline void nes_apu_tick_line(nes_t *nes) {
    nes_apu_line(&nes->apu, nes->ppu.pal ? (nes->dots < 9u ? 107u : 106u) : (nes->dots == 2u ? 113u : 114u));
    if (nes_apu_dmc_feed(nes)) nes6502_stall(&nes->cpu, 4); /* the DMA */
    nes_apu_irq_line(nes);
}
void nes_init(const uint8_t *prg, uint32_t prg_bytes,
              const uint8_t *chr, uint32_t chr_bytes, int vertical_mirror);
void nes_reset(void);
/* the television system, after nes_init (which selects NTSC): 2A07/2C07
 * with its 312 lines, 106.5625 CPU cycles a line and its own APU tables */
void nes_set_pal(int pal);
#define NES_LINES(pal) ((pal) ? 312u : 262u)
/* one frame (262 lines, PAL 312): emulation, the panel rows as their lines are
 * done.  Call once per frame. */
void nes_frame(void);
/* the current frame's remaining lines (an observer stopped the frame
 * mid-way: machine.line holds the next un-run line). */
void nes_frame_rest(void);
#if NES_PORT
/* true-port frame event driver (generated projects with NES_PORT) */
void nes_port_frame(void);
#endif
/* the frame's sound: n samples of unsigned PCM at rate Hz */
void nes_audio(uint8_t *dst, unsigned n, unsigned rate);
/* the consoles' drivers' entry points (the rate set, 11025 Hz until then) */
void nes_audio_set_rate(unsigned rate);
void nes_audio_render(uint8_t *buffer, unsigned n);
/* A frame-boundary save state; pointers and renderer caches are rebuilt on load. */
uint32_t nes_state_bytes(void);
void nes_state_io(void (*io)(void *data, uint32_t bytes, void *ctx), void *ctx, int load);
uint32_t nes_state_frame(void);
uint32_t nes_state_identity(void);

#ifdef __cplusplus
}
#endif

#endif
