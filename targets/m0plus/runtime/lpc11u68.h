#ifndef M0BOY_LPC11U68_H
#define M0BOY_LPC11U68_H
/* The Pokitto board: an NXP LPC11U68 (Cortex-M0+) on the common M0Machine
 * bus.  Register behaviour follows NXP UM10732; button wiring follows
 * targets/consoles/pokitto (switches to 3V3, pressed = 1).
 *
 * Modelled: main SRAM (32 KiB), SRAM1 and USB SRAM (2 KiB each), GPIO and
 * the IOCON pull resistors, CT32B0/1 (prescaler, four match registers,
 * interrupts 18/19), the system PLL and clock selection, SSP0/1 without any
 * device on the bus, SysTick and the NVIC (m0_machine.c).
 *
 * Not modelled: the LCD, the DAC/audio output, the SD card, the EEPROM and
 * the boot ROM calls, pin and group interrupts, CT16B0/1, SCT, USART, ADC,
 * RTC, USB, I2C, DMA, watchdog.  Their registers are stored or read 0. */
#include "m0_machine.h"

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
    LPC11U68_IRQ_CT32B1 = 19
};

/* Pad bits of lpc11u68_buttons, in the order of the m0boy input scripts. */
enum {
    LPC_BTN_DOWN = 1, LPC_BTN_LEFT = 2, LPC_BTN_RIGHT = 4, LPC_BTN_UP = 8,
    LPC_BTN_A = 16, LPC_BTN_B = 32, LPC_BTN_C = 64, LPC_BTN_D = 128
};

typedef struct {
    uint32_t ir, tcr, tc, pr, pc, mcr, mr[4];
    uint8_t reset_pending; /* the match that resets TC was reached */
} Lpc11u68Timer;

typedef struct {
    uint32_t reg[10];
    uint8_t rx;            /* frames waiting in the receive FIFO */
} Lpc11u68Ssp;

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
/* Core clock in Hz, from the PLL and clock registers. */
uint32_t lpc11u68_clock_hz(const Lpc11u68 *);
/* The bytes of one of the three SRAM banks, NULL elsewhere. */
uint8_t *lpc11u68_ram(Lpc11u68 *, uint32_t address, unsigned width);

#ifdef __cplusplus
}
#endif
#endif
