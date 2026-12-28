/* The META board's devices (samd21.c): ST7735 through SERCOM4, DAC, SD card
 * on the same bus (polled and by DMA), NVMCTRL, DMAC, RAM size.  Register
 * behaviour from the SAM D21 datasheet (DS40001882: DMAC chapter 20, NVMCTRL
 * 22, SERCOM SPI 27, PORT 23); pin wiring from targets/consoles/meta.
 * Synthetic data only. */
#include "samd21.h"
#include <stdio.h>
#include <string.h>

static int failures;
static void check(const char *what, uint32_t got, uint32_t want) {
    if (got != want) { fprintf(stderr, "FAIL %s: got %08x, want %08x\n", what, got, want); ++failures; }
}

static uint8_t firmware[0x200], flash[SAMD21_FLASH_BYTES], media[8][512];
static uint16_t pixels[SAMD21_W * SAMD21_H];
static Samd21 board;

static uint32_t rd(uint32_t a, unsigned n) { return m0_machine_read(&board.m, a, n); }
static void wr(uint32_t a, uint32_t v, unsigned n) { m0_machine_write(&board.m, a, v, n); }
static void run(uint32_t cycles) { board.m.cpu.cycles += cycles; m0_machine_sync(&board.m); }

#define PORT_A 0x41004400u
#define PORT_B 0x41004480u
#define DIRSET 0x08u
#define OUTCLR 0x14u
#define OUTSET 0x18u
#define SPI 0x42001800u
#define DMAC 0x41004800u
#define NVM 0x41004000u

static void fresh(void) {
    memset(firmware, 0, sizeof firmware);
    const uint32_t sp = 0x20008000u, reset = 0x4101u;
    memcpy(firmware, &sp, 4);
    memcpy(firmware + 4, &reset, 4);
    firmware[0x100] = 0xfe; firmware[0x101] = 0xe7;           /* b . */
    check("init", (uint32_t)samd21_init(&board, firmware, sizeof firmware, 0x4000u, pixels), 0);
    /* every chip select an output, high; D/C (PB23) too */
    wr(PORT_A + DIRSET, 1u << 27 | 1u << 25, 4);
    wr(PORT_B + DIRSET, 1u << 22 | 1u << 23 | 1u << 3, 4);
    wr(PORT_A + OUTSET, 1u << 27 | 1u << 25, 4);
    wr(PORT_B + OUTSET, 1u << 22 | 1u << 23 | 1u << 3, 4);
    wr(SPI + 0x0c, 1, 1);                                     /* BAUD */
    wr(SPI + 0x00, 2, 4);                                     /* ENABLE */
}
static uint8_t spi(uint8_t v) {
    wr(SPI + 0x28, v, 1);
    run(4000);
    return (uint8_t)rd(SPI + 0x28, 1);
}

static void screen(void) {
    fresh();
    wr(PORT_B + OUTCLR, 1u << 22, 4);                         /* panel selected */
    static const uint8_t setup[] = {0x3a, 5, 0x2a, 0, 2, 0, 3, 0x2b, 0, 1, 0, 1, 0x2c};
    for (unsigned i = 0; i < sizeof setup; ++i) {
        const int command = setup[i] == 0x3a || setup[i] == 0x2a || setup[i] == 0x2b || setup[i] == 0x2c;
        wr(PORT_B + (command ? OUTCLR : OUTSET), 1u << 23, 4);
        spi(setup[i]);
    }
    wr(PORT_B + OUTSET, 1u << 23, 4);
    spi(0xf8); spi(0x00); spi(0x07); spi(0xe0);               /* two RGB565 pixels */
    /* MADCTL untouched: the panel is in RGB order, kept as BGR565 */
    check("first pixel", pixels[1 * SAMD21_W + 2], 0x001f);
    check("second pixel", pixels[1 * SAMD21_W + 3], 0x07e0);
    check("window edge", pixels[1 * SAMD21_W + 4], 0);
}

static void sound(void) {
    fresh();
    samd21_audio_rate(&board, 8000);
    wr(0x42004808u, 1023, 2);                                 /* DAC DATA */
    run(12000);
    uint8_t out[2];
    samd21_audio(&board, out, 2);
    check("DAC full scale, AC coupled", out[0] > 240, 1);
}

static int card_read(void *ctx, uint32_t s, uint8_t *out) { (void)ctx; memcpy(out, media[s], 512); return 1; }
static int card_write(void *ctx, uint32_t s, const uint8_t *in) { (void)ctx; memcpy(media[s], in, 512); return 1; }
static uint8_t sd_command(unsigned index, uint32_t arg) {
    spi(0xff);
    spi((uint8_t)(0x40 | index));
    for (int i = 3; i >= 0; --i) spi((uint8_t)(arg >> (8 * i)));
    spi(index == 0 ? 0x95 : 0x87);
    for (int i = 0; i < 8; ++i) { const uint8_t r = spi(0xff); if (!(r & 0x80)) return r; }
    return 0xff;
}
static void descriptor(uint32_t at, uint16_t btctrl, uint16_t count, uint32_t src, uint32_t dst) {
    wr(at, btctrl, 2); wr(at + 2, count, 2); wr(at + 4, src, 4); wr(at + 8, dst, 4); wr(at + 12, 0, 4);
}
static void channel(unsigned ch, unsigned trigger) {
    wr(DMAC + 0x3f, ch, 1);                                   /* CHID */
    wr(DMAC + 0x40, 1, 1);                                    /* SWRST */
    wr(DMAC + 0x44, (uint32_t)trigger << 8 | 2u << 22, 4);    /* TRIGSRC, TRIGACT beat */
    wr(DMAC + 0x40, 2, 1);                                    /* ENABLE */
}

static void card(void) {
    fresh();
    for (unsigned i = 0; i < 512; ++i) media[2][i] = (uint8_t)(i * 3);
    samd21_sd(&board, card_read, card_write, 0, 8);
    wr(PORT_A + OUTCLR, 1u << 27, 4);                         /* card selected */
    check("CMD0", sd_command(0, 0), 0x01);
    sd_command(55, 0);
    check("ACMD41", sd_command(41, 0x40000000u), 0x00);
    check("CMD17", sd_command(17, 2), 0x00);
    uint8_t token = 0xff;
    for (int i = 0; i < 16 && token == 0xff; ++i) token = spi(0xff);
    check("token", token, 0xfe);
    /* the block by DMA: channel 0 takes SERCOM4 RX, channel 1 clocks 0xFF */
    const uint32_t table = 0x20000100u, wrb = 0x20000200u, buffer = 0x20001000u, ones = 0x20000300u;
    wr(ones, 0xff, 1);
    wr(DMAC + 0x34, table, 4);
    wr(DMAC + 0x38, wrb, 4);
    descriptor(table, 0x0001 | 1u << 11, 512, SPI + 0x28, buffer + 512);       /* DSTINC: end address */
    descriptor(table + 16, 0x0001, 512, ones, SPI + 0x28);
    channel(0, 0x09);
    channel(1, 0x0a);
    run(200000);
    check("DMA moved the sector", rd(buffer + 511, 1), media[2][511]);
    check("first byte", rd(buffer, 1), media[2][0]);
    check("middle", rd(buffer + 100, 1), media[2][100]);
    wr(DMAC + 0x3f, 0, 1);
    check("receive channel complete", rd(DMAC + 0x4e, 1) & 2u, 2);
    spi(0xff); spi(0xff);                                     /* CRC */
    /* a written sector, polled */
    check("CMD24", sd_command(24, 4), 0x00);
    spi(0xff); spi(0xfe);
    for (unsigned i = 0; i < 512; ++i) spi((uint8_t)(i ^ 0x5a));
    spi(0xff); spi(0xff);
    check("data accepted", spi(0xff) & 0x1f, 0x05);
    check("written", media[4][7], 7 ^ 0x5a);
    wr(PORT_A + OUTSET, 1u << 27, 4);
    check("deselected card drives nothing", spi(0x40) == 0x00, 0);
}

static void nvm_command(uint32_t address, unsigned cmd) {
    wr(NVM + 0x1c, address >> 1, 4);
    wr(NVM + 0x00, 0xa500u | cmd, 2);
}
static void memory(void) {
    fresh();
    wr(0x20007ffcu, 0x12345678u, 4);
    check("last word of the 32 KiB", rd(0x20007ffcu, 4), 0x12345678u);
    wr(0x20008000u, 0x9abcdef0u, 4);
    check("nothing past them", rd(0x20008000u, 4), 0);
    check("not a bus fault of the CPU", board.m.cpu.fault, 0);
}
static void nvmctrl(void) {
    fresh();
    check("MANW set at reset", rd(NVM + 0x04, 4) & 0x80u, 0x80);
    wr(0x4400u, 0, 4);
    nvm_command(0x4400u, 0x04);
    check("read-only without samd21_flash", rd(0x4400u, 4), 0xffffffffu);
    memset(flash, 0xff, sizeof flash);
    memcpy(flash, firmware, sizeof firmware);
    samd21_flash(&board, flash, sizeof flash);
    check("same image, no page set aside", board.m.flash_dirty[0], 0);
    const uint32_t at = 0x3ff00u;                             /* the last row */
    for (unsigned i = 0; i < 64; i += 4) wr(at + i, 0x0f0f0f0fu + i, 4);
    check("buffered only", rd(at, 4), 0xffffffffu);
    wr(NVM + 0x00, 0x0004u, 2);                               /* no key: nothing */
    check("no key", rd(at, 4), 0xffffffffu);
    nvm_command(at, 0x04);
    check("page written", rd(at + 60, 4), 0x0f0f0f0fu + 60);
    wr(at, 0xfffffff0u, 4);
    nvm_command(at, 0x04);
    check("programming only clears bits", rd(at, 4), 0x0f0f0f00u);
    nvm_command(at, 0x02);
    check("row erased", rd(at, 4), 0xffffffffu);
    check("its page is kept from translated code", (uint32_t)m0_flash_dirty(&board.m, at - 0x4000u), 1);
    wr(NVM + 0x04, 0, 4);                                     /* automatic page writes */
    for (unsigned i = 0; i < 64; i += 4) wr(at + i, i, 4);
    check("last word writes the page", rd(at + 4, 4), 4);
    wr(at, 0, 1);
    check("8-bit writes fault", board.m.cpu.fault, 1);
}

static void dmac_memory(void) {
    fresh();
    const uint32_t table = 0x20000100u, src = 0x20000400u, dst = 0x20000500u;
    for (unsigned i = 0; i < 16; i += 4) wr(src + i, 0x01010101u * (i + 1), 4);
    wr(DMAC + 0x34, table, 4);
    wr(DMAC + 0x38, 0x20000200u, 4);
    descriptor(table + 32, 0x0001 | 2u << 8 | 1u << 10 | 1u << 11, 4, src + 16, dst + 16);
    channel(2, 0);
    check("memory to memory", rd(dst + 12, 4), 0x01010101u * 13);
    wr(DMAC + 0x3f, 2, 1);
    check("TCMPL", rd(DMAC + 0x4e, 1) & 2u, 2);
}

int main(void) {
    screen();
    sound();
    card();
    memory();
    nvmctrl();
    dmac_memory();
    if (failures) return 1;
    puts("samd21 board ok");
    return 0;
}
