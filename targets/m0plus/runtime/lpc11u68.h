#ifndef M0BOY_LPC11U68_H
#define M0BOY_LPC11U68_H
/* The Pokitto board: an NXP LPC11U68 (Cortex-M0+) on the common M0Machine
 * bus.  Register behaviour follows NXP UM10732; button wiring follows
 * targets/consoles/pokitto (switches to 3V3, pressed = 1).
 *
 * Modelled: main SRAM (32 KiB), SRAM1 and USB SRAM (2 KiB each), GPIO and
 * the IOCON pull resistors, CT32B0/1 (prescaler, four match registers,
 * interrupts 18/19), the system PLL and clock selection, SSP0/1 with an SD
 * card on SSP0 (chip select P0_7), the DMA controller (software triggers and
 * CT32B MAT0, interrupt 28), the boot ROM's IAP calls (flash and the 4 KiB
 * EEPROM), the 220x176 panel on port 2, the resistor-ladder DAC, SysTick and
 * the NVIC (m0_machine.c), the USB PLL lock and ADC sequences that convert
 * at once.
 *
 * Simplified: DMA transfers and IAP operations take no time, a DMA channel
 * moves one whole descriptor at once unless a hardware trigger paces it, and
 * peripheral requests never make it wait.  The panel is used as the Pokitto
 * drivers set it (register 0x01 with SS set, 16-bit bus); it is not read back.
 *
 * Not modelled: pin and group interrupts, CT16B0/1, SCT, USART, ADC inputs
 * (every conversion reads mid-scale) and interrupts, RTC,
 * USB, I2C (so the volume potentiometer), watchdog, the ROM drivers other
 * than IAP.  Their registers are stored or read 0. */
#include "m0_dac.h"
#include "m0_machine.h"
#include "m0_sdcard.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    LPC11U68_FLASH_BYTES = 0x40000,
    LPC11U68_SRAM_BASE = 0x10000000,
    LPC11U68_SRAM_BYTES = 0x8000,
    LPC11U68_SRAM1_BASE = 0x20000000,
    LPC11U68_USBSRAM_BASE = 0x20004000,
    LPC11U68_BANK_BYTES = 0x800,
    LPC11U68_IRQ_CT32B0 = 18,
    LPC11U68_IRQ_CT32B1 = 19,
    LPC11U68_IRQ_DMA = 28,
    LPC11U68_EEPROM_BYTES = 0x1000,
    LPC11U68_IAP = 0x1fff1ff0,        /* boot ROM entry, Thumb */
    LPC11U68_IAP_TRAP = 0x7f000000,   /* where the ROM stand-in posts r0, r1 */
    LPC11U68_LCD_W = 220,
    LPC11U68_LCD_H = 176,
    LPC11U68_DMA_CHANNELS = 16
};

/* Pad bits of lpc11u68_buttons, in the order of the m0boy input scripts. */
enum {
    LPC_BTN_DOWN = 1, LPC_BTN_LEFT = 2, LPC_BTN_RIGHT = 4, LPC_BTN_UP = 8,
    LPC_BTN_A = 16, LPC_BTN_B = 32, LPC_BTN_C = 64, LPC_BTN_D = 128
};

typedef struct {
    uint32_t ir, tcr, tc, pr, pc, mcr, mr[4];
    uint8_t reset_pending; /* the match that resets TC was reached */
    uint8_t mat0_wanted;   /* a DMA channel is triggered by MAT0 */
    uint32_t mat0;         /* MR0 matches since the DMA last looked */
} Lpc11u68Timer;

typedef struct {
    uint32_t reg[10];
    uint8_t rx;            /* frames waiting in the receive FIFO */
    uint8_t head;
    uint16_t fifo[8];
} Lpc11u68Ssp;

typedef struct {
    uint32_t cfg, xfercfg, src_end, dst_end, link, done;
    uint8_t loaded;        /* src_end.. read from the descriptor */
} Lpc11u68DmaChannel;

typedef struct Lpc11u68 {
    M0Machine m;           /* first member: CPU, flash, main SRAM, NVIC, SysTick */
    uint8_t sram1[LPC11U68_BANK_BYTES];
    uint8_t usbsram[LPC11U68_BANK_BYTES];
    uint32_t syscon[256];
    uint32_t iocon[88];
    Lpc11u68Timer ct32[2];
    Lpc11u68Ssp ssp[2];
    uint32_t usart0[19], adc[22], rtc[4], sct[2][64];
    uint32_t dir[3], mask[3], out[3];
    uint32_t isel, ienr, ienf, rise, fall, ist;
    uint8_t buttons;
    uint8_t main_sel;      /* MAINCLKSEL as latched by MAINCLKUEN */
    uint32_t frame_phase;  /* system clocks times 60, below the clock rate */
    uint64_t frames;       /* 1/60 s of emulated time elapsed */
    M0SdCard sd;           /* SSP0, chip select P0_7 */
    /* DMA controller */
    uint32_t dma_ctrl, dma_table, dma_enable, dma_inten, dma_inta, dma_intb;
    uint32_t dma_valid, dma_trig, itrig[LPC11U68_DMA_CHANNELS];
    Lpc11u68DmaChannel dma[LPC11U68_DMA_CHANNELS];
    /* boot ROM: flash_rw NULL: the flash cannot be written */
    uint8_t *flash_rw;
    uint32_t iap_command, iap_prepared, flash_writes, eeprom_writes;
    uint8_t eeprom[LPC11U68_EEPROM_BYTES];
    /* panel: RGB565, 220x176, borrowed, NULL: not kept */
    uint16_t *lcd;
    uint16_t lcd_index, lcd_entry, lcd_h, lcd_v, lcd_hs, lcd_he, lcd_vs, lcd_ve;
    uint32_t lcd_pixels;   /* pixels written so far */
    uint8_t adc_done;      /* sequences A, B holding a result */
    uint16_t dac;          /* byte on the resistor ladder */
    M0Dac audio;
} Lpc11u68;

/* Power-on state.  The flash image is borrowed, not copied.  0: done. */
int lpc11u68_init(Lpc11u68 *, const uint8_t *flash, size_t flash_size);
/* Sets the flash image and every internal pointer again after the structure
 * was copied (save states, forks).  The observers of an embedder (cpu.read,
 * cpu.write) are to be installed after this call. */
void lpc11u68_attach(Lpc11u68 *, const uint8_t *flash, size_t flash_size);
/* Clears the host pointers of a copy, so that two equal states are equal
 * byte for byte. */
void lpc11u68_detach(Lpc11u68 *copy);
void lpc11u68_buttons(Lpc11u68 *, uint8_t pressed);
/* The panel's picture goes to `pixels` (LPC11U68_LCD_W x _H), cleared here.
 * To be set again after a copy, like the observers. */
void lpc11u68_screen(Lpc11u68 *, uint16_t *pixels);
/* A card in the slot; write NULL: read only. */
void lpc11u68_sd(Lpc11u68 *, M0SdRead, M0SdWrite, void *context, uint32_t sectors);
/* Makes the flash writable by IAP: `image` (borrowed) holds the whole flash,
 * the firmware first.  Pages that differ from the image given to
 * lpc11u68_init are kept away from translated code. */
void lpc11u68_flash(Lpc11u68 *, uint8_t *image, size_t size);
/* The bytes the stand-in for the boot ROM answers at `address`, NULL outside. */
const uint8_t *lpc11u68_rom(uint32_t address, unsigned width);
/* Sound: a frame starts; samples of the frame just run, unsigned 8 bits. */
void lpc11u68_audio_frame(Lpc11u68 *);
void lpc11u68_audio(Lpc11u68 *, unsigned rate, uint8_t *out, unsigned n);
/* Core clock in Hz, from the PLL and clock registers. */
uint32_t lpc11u68_clock_hz(const Lpc11u68 *);
/* The bytes of one of the three SRAM banks, NULL elsewhere. */
uint8_t *lpc11u68_ram(Lpc11u68 *, uint32_t address, unsigned width);

#ifdef __cplusplus
}
#endif
#endif
