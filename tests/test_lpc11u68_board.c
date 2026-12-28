/* The Pokitto board's devices (lpc11u68.c): panel, DAC, SD card, DMA, IAP and
 * EEPROM.  Register behaviour from NXP UM10732 (LPC11U6x: GPIO chapter 7, DMA
 * 10, SSP 17, CT32B 20, IAP 27); the panel and pin wiring from the drivers of
 * targets/consoles/pokitto.  Synthetic data only. */
#include "lpc11u68.h"
#include <stdio.h>
#include <string.h>

static int failures;
static void check(const char *what, uint32_t got, uint32_t want) {
    if (got != want) { fprintf(stderr, "FAIL %s: got %08x, want %08x\n", what, got, want); ++failures; }
}

static uint8_t firmware[0x200], flash[LPC11U68_FLASH_BYTES], media[8][512];
static uint16_t pixels[LPC11U68_LCD_W * LPC11U68_LCD_H];
static Lpc11u68 board;

static uint32_t rd(uint32_t a, unsigned n) { return m0_machine_read(&board.m, a, n); }
static void wr(uint32_t a, uint32_t v, unsigned n) { m0_machine_write(&board.m, a, v, n); }
static void run(uint32_t cycles) { board.m.cpu.cycles += cycles; m0_machine_sync(&board.m); }

#define GPIO 0xa0000000u
#define DIR(p) (GPIO + 0x2000u + 4u * (p))
#define PIN(p) (GPIO + 0x2100u + 4u * (p))
#define SET(p) (GPIO + 0x2200u + 4u * (p))
#define CLR(p) (GPIO + 0x2280u + 4u * (p))
#define SSP0 0x40040000u
#define DMA 0x50004000u
#define CT32B0 0x40014000u

static void fresh(void) {
    memset(firmware, 0, sizeof firmware);
    const uint32_t sp = 0x10008000u, reset = 0x101u;
    memcpy(firmware, &sp, 4);
    memcpy(firmware + 4, &reset, 4);
    firmware[0x100] = 0xfe; firmware[0x101] = 0xe7;           /* b . */
    check("init", (uint32_t)lpc11u68_init(&board, firmware, sizeof firmware), 0);
    lpc11u68_screen(&board, pixels);
}

static void strobe(int data, uint16_t v) {
    wr(data ? SET(0) : CLR(0), 1u << 2, 4);                   /* CD */
    wr(PIN(2), (uint32_t)v << 3, 4);
    wr(CLR(1), 1u << 12, 4);                                  /* WR low */
    wr(SET(1), 1u << 12, 4);                                  /* latched */
}
static void reg(uint8_t index, uint16_t v) { strobe(0, index); strobe(1, v); }

static void plls(void) {
    fresh();
    check("USB PLL off", rd(0x40048014u, 4), 0);
    wr(0x40048238u, rd(0x40048238u, 4) & ~(3u << 7), 4);      /* PDRUNCFG: both PLLs */
    check("system PLL lock", rd(0x4004800cu, 4), 1);
    check("USB PLL lock", rd(0x40048014u, 4), 1);
    wr(0x4001c000u, 1u << 30 | 0x8fu, 4);                     /* ADC CTRL: CALMODE */
    check("calibration over", rd(0x4001c000u, 4), 0x8fu);
    check("no conversion yet", rd(0x4001c010u, 4), 0);
    wr(0x4001c008u, 1u << 31 | 1u << 26 | 1u << 3, 4);        /* SEQA: channel 3, START */
    check("result", rd(0x4001c010u, 4), 1u << 31 | 3u << 26 | 0x8000u);
    check("read once", rd(0x4001c010u, 4), 0);
}

static void screen(void) {
    fresh();
    wr(DIR(0), 1u << 2, 4);
    wr(DIR(1), 1u << 12 | 1u, 4);
    wr(DIR(2), 0xffffu << 3, 4);
    wr(SET(1), 1u << 12 | 1u, 4);                             /* idle, out of reset */
    reg(0x03, 0x1038);                                        /* columns first */
    reg(0x36, 175); reg(0x37, 0); reg(0x38, 11); reg(0x39, 10);
    reg(0x20, 5); reg(0x21, 10);
    strobe(0, 0x22);
    for (unsigned i = 0; i < 5; ++i) strobe(1, (uint16_t)(0x100 + i));
    check("first", pixels[5 * LPC11U68_LCD_W + 10], 0x100);
    check("next column", pixels[5 * LPC11U68_LCD_W + 11], 0x101);
    check("window wraps to the next line", pixels[6 * LPC11U68_LCD_W + 10], 0x102);
    check("outside untouched", pixels[5 * LPC11U68_LCD_W + 12], 0);
    check("counted", board.lcd_pixels, 5);
}

static void sound(void) {
    fresh();
    wr(DIR(1), 15u << 28, 4);
    wr(DIR(2), 15u << 20, 4);
    wr(SET(1), 15u << 28, 4);
    wr(SET(2), 15u << 20, 4);                                 /* 255 */
    run(100000);
    uint8_t out[4];
    lpc11u68_audio(&board, 8000, out, 4);
    check("full scale, AC coupled", out[0] > 240, 1);
    check("byte on the ladder", board.dac, 255);
}

static int card_read(void *ctx, uint32_t s, uint8_t *out) { (void)ctx; memcpy(out, media[s], 512); return 1; }
static int card_write(void *ctx, uint32_t s, const uint8_t *in) { (void)ctx; memcpy(media[s], in, 512); return 1; }
static uint8_t spi(uint8_t v) {
    wr(SSP0 + 8, v, 1);
    return (uint8_t)rd(SSP0 + 8, 1);
}
static uint8_t sd_command(unsigned index, uint32_t arg) {
    spi(0xff);
    spi((uint8_t)(0x40 | index));
    for (int i = 3; i >= 0; --i) spi((uint8_t)(arg >> (8 * i)));
    spi(index == 0 ? 0x95 : 0x87);
    for (int i = 0; i < 8; ++i) { const uint8_t r = spi(0xff); if (!(r & 0x80)) return r; }
    return 0xff;
}
static void card(void) {
    fresh();
    for (unsigned i = 0; i < 512; ++i) media[3][i] = (uint8_t)(i * 7);
    lpc11u68_sd(&board, card_read, card_write, 0, 8);
    wr(DIR(0), 1u << 7, 4);
    wr(SET(0), 1u << 7, 4);
    wr(SSP0 + 0, 7, 4);                                       /* DSS: 8 bits */
    wr(SSP0 + 4, 2, 4);                                       /* SSE */
    check("not selected", sd_command(0, 0), 0xff);
    wr(CLR(0), 1u << 7, 4);
    check("CMD0", sd_command(0, 0), 0x01);
    sd_command(55, 0);
    check("ACMD41", sd_command(41, 0x40000000u), 0);
    check("CMD17", sd_command(17, 3), 0);
    uint8_t token = 0xff;
    for (int i = 0; i < 16 && token == 0xff; ++i) token = spi(0xff);
    check("token", token, 0xfe);
    int same = 1;
    for (unsigned i = 0; i < 512; ++i) same &= spi(0xff) == media[3][i];
    check("sector", (uint32_t)same, 1);
    spi(0xff); spi(0xff);
    /* 16-bit frames: two bytes, the high one first */
    check("CMD17 again", sd_command(17, 3), 0);
    for (int i = 0; i < 16 && spi(0xff) != 0xfe; ++i) {}
    wr(SSP0 + 0, 15, 4);
    wr(SSP0 + 8, 0xffffu, 2);
    check("16-bit frame", rd(SSP0 + 8, 2), 0x0007);
    wr(SSP0 + 0, 7, 4);
    check("receive empty", rd(SSP0 + 12, 4) & 4u, 0);
}

static void descriptor(uint32_t at, uint32_t cfg, uint32_t src_end, uint32_t dst_end, uint32_t link) {
    wr(at, cfg, 4); wr(at + 4, src_end, 4); wr(at + 8, dst_end, 4); wr(at + 12, link, 4);
}
/* XFERCFG: valid, reload, swtrig, INTA, width 4, both ends increment */
#define XFER(n, flags) (1u | (flags) | 2u << 8 | 1u << 12 | 1u << 14 | ((uint32_t)(n) - 1u) << 16)
static void dma(void) {
    fresh();
    const uint32_t table = 0x10000200u, src = 0x10000600u, dst = 0x10000700u, second = 0x10000400u;
    for (unsigned i = 0; i < 8; ++i) wr(src + 4 * i, 0x01010101u * (i + 1), 4);
    wr(DMA + 0x000, 1, 4);
    wr(DMA + 0x008, table, 4);
    wr(DMA + 0x020, 1u << 3, 4);
    wr(DMA + 0x048, 1u << 3, 4);
    wr(0xe000e100u, 1u << 28, 4);
    /* two linked blocks of four words */
    descriptor(second, XFER(4, 16u), src + 28, dst + 28, 0);
    descriptor(table + 48, 0, src + 12, dst + 12, second);
    wr(DMA + 0x438, XFER(4, 2u | 4u), 4);                     /* XFERCFG3: RELOAD, SWTRIG */
    run(64);
    run(64);
    check("first block", rd(dst + 12, 4), 0x04040404u);
    check("linked block", rd(dst + 28, 4), 0x08080808u);
    check("INTA", rd(DMA + 0x058, 4), 1u << 3);
    check("interrupt pending", board.m.nvic_pending >> 28 & 1u, 1);
    wr(DMA + 0x058, 1u << 3, 4);
    check("INTA cleared", rd(DMA + 0x058, 4), 0);

    /* channel 0 takes a beat per CT32B0 match 0 */
    wr(0x400280e0u, 4, 4);                                    /* INMUX 0: CT32B0 MAT0 */
    wr(DMA + 0x400, 2u, 4);                                   /* HWTRIGEN, edge */
    wr(DMA + 0x020, 1u, 4);
    descriptor(table, 0, src + 12, 0x10000800u + 12, 0);
    wr(DMA + 0x408, XFER(4, 0), 4);
    wr(CT32B0 + 0x18, 99, 4);                                 /* MR0 */
    wr(CT32B0 + 0x14, 2, 4);                                  /* reset on MR0 */
    wr(CT32B0 + 0x04, 1, 4);
    for (int i = 0; i < 2; ++i) run(100);
    check("two beats", rd(0x10000800u + 4, 4), 0x02020202u);
    check("not the third", rd(0x10000800u + 8, 4), 0);
    for (int i = 0; i < 3; ++i) run(100);
    check("all four", rd(0x10000800u + 12, 4), 0x04040404u);
}

static uint32_t command[5], result[5];
static void iap(uint32_t c, uint32_t a, uint32_t b, uint32_t n) {
    /* as the stand-in ROM posts them */
    const uint32_t at = 0x10000100u, out = 0x10000140u;
    command[0] = c; command[1] = a; command[2] = b; command[3] = n;
    for (unsigned i = 0; i < 5; ++i) wr(at + 4 * i, command[i], 4);
    wr(LPC11U68_IAP_TRAP, at, 4);
    wr(LPC11U68_IAP_TRAP + 4, out, 4);
    for (unsigned i = 0; i < 5; ++i) result[i] = rd(out + 4 * i, 4);
}
static void rom(void) {
    fresh();
    const uint32_t ram = 0x10001000u, back = 0x10002000u;
    for (unsigned i = 0; i < 256; i += 4) wr(ram + i, 0x11000000u + i, 4);
    iap(54, 0, 0, 0);
    check("part id status", result[0], 0);
    check("part id", result[1], 0x00007c08u);
    iap(61, 100, ram, 8);
    check("EEPROM write", result[0], 0);
    iap(62, 100, back, 8);
    check("EEPROM read back", rd(back + 4, 4), 0x11000004u);
    iap(61, 4096 - 64, ram, 4);
    check("reserved EEPROM", result[0], 5);
    iap(52, 24, 24, 0);
    check("no flash to write", result[0], 11);
    memset(flash, 0xff, sizeof flash);
    memcpy(flash, firmware, sizeof firmware);
    lpc11u68_flash(&board, flash, sizeof flash);
    iap(51, 0x20000, ram, 256);
    check("not prepared", result[0], 9);
    iap(50, 24, 24, 0);
    iap(51, 0x20000, ram, 256);
    check("sector 24 is sector 24 only", result[0], 9);
    iap(50, 25, 25, 0);
    iap(51, 0x20000, ram, 256);
    check("written", result[0], 0);
    check("flash holds it", rd(0x20004u, 4), 0x11000004u);
    iap(56, 0x20000, ram, 256);
    check("compare", result[0], 0);
    iap(53, 25, 25, 0);
    check("not blank", result[0], 8);
    check("at offset 0", result[1], 0);
    iap(50, 25, 25, 0);
    iap(52, 25, 25, 0);
    check("erased", rd(0x20004u, 4), 0xffffffffu);
    iap(50, 0, 0, 0);
    iap(59, 1, 1, 0);
    check("page erase", result[0], 0);
    iap(99, 0, 0, 0);
    check("unknown", result[0], 1);
    /* a Thumb program calls the ROM entry: status in result[0] */
    fresh();
    static const uint16_t code[] = {
        0x4803,         /* ldr r0, [pc, #12]  command */
        0x4904,         /* ldr r1, [pc, #16]  result  */
        0x4a04,         /* ldr r2, [pc, #16]  entry   */
        0x4790,         /* blx r2                     */
        0xe7fe          /* b .                        */
    };
    static const uint32_t words[] = {0x10000100u, 0x10000140u, LPC11U68_IAP | 1u};
    memcpy(firmware + 0x100, code, sizeof code);
    memcpy(firmware + 0x110, words, sizeof words);
    check("init", (uint32_t)lpc11u68_init(&board, firmware, sizeof firmware), 0);
    wr(0x10000100u, 54, 4);
    wr(0x10000140u, 0xdeadbeefu, 4);
    for (int i = 0; i < 40; ++i) m0_cpu_step(&board.m.cpu);
    check("call returns", board.m.cpu.r[15], 0x108u);
    check("status", rd(0x10000140u, 4), 0);
    check("answer", rd(0x10000144u, 4), 0x00007c08u);
    check("no fault", board.m.cpu.fault, 0);
}

int main(void) {
    plls();
    screen();
    sound();
    card();
    dma();
    rom();
    if (failures) return 1;
    puts("lpc11u68 board devices ok");
    return 0;
}
