/* The SPI-mode SD card of the M0+ boards (m0_sdcard.c), driven byte by byte as
 * the SD Physical Layer Simplified Specification, chapter 7, describes the
 * exchanges.  The card content is generated here. */
#include "m0_sdcard.h"
#include <stdio.h>
#include <string.h>

static int failures;
static void check(const char *what, uint32_t got, uint32_t want) {
    if (got != want) { fprintf(stderr, "FAIL %s: got %08x, want %08x\n", what, got, want); ++failures; }
}

enum { SECTORS = 2048 };
static uint8_t media[16][512];
static int card_read(void *ctx, uint32_t s, uint8_t *out) {
    (void)ctx;
    if (s < 16) memcpy(out, media[s], 512); else memset(out, 0, 512);
    return 1;
}
static int card_write(void *ctx, uint32_t s, const uint8_t *in) {
    (void)ctx;
    if (s >= 16) return 0;
    memcpy(media[s], in, 512);
    return 1;
}
static M0SdCard card;
static uint8_t x(uint8_t v) { return m0_sdcard_xfer(&card, v); }
/* sends a command and returns R1, at most 8 bytes later (N_CR) */
static uint8_t cmd(unsigned index, uint32_t arg) {
    x(0xff);
    x((uint8_t)(0x40 | index));
    x((uint8_t)(arg >> 24)); x((uint8_t)(arg >> 16)); x((uint8_t)(arg >> 8)); x((uint8_t)arg);
    x(index == 0 ? 0x95 : index == 8 ? 0x87 : 0x01);
    if (index == 12) x(0xff); /* stuff byte */
    for (int i = 0; i < 8; ++i) { const uint8_t r = x(0xff); if (!(r & 0x80)) return r; }
    return 0xff;
}
static uint8_t wait_token(void) {
    for (int i = 0; i < 64; ++i) { const uint8_t r = x(0xff); if (r != 0xff) return r; }
    return 0xff;
}
static uint16_t receive(uint8_t *out) {
    check("data token", wait_token(), 0xfe);
    for (int i = 0; i < 512; ++i) out[i] = x(0xff);
    const uint16_t hi = x(0xff);
    return (uint16_t)(hi << 8 | x(0xff));
}

int main(void) {
    uint8_t buf[512];
    memset(buf, 0xff, sizeof buf);
    check("CRC16 of 512 bytes of 0xFF (specification 4.5)", m0_sdcard_crc16(buf, 512), 0x7fa1);

    m0_sdcard_insert(&card, 0, 0, 0, 0);
    check("empty slot reads high", cmd(0, 0), 0xff);

    for (unsigned s = 0; s < 16; ++s)
        for (unsigned i = 0; i < 512; ++i) media[s][i] = (uint8_t)(s * 7 + i);
    m0_sdcard_insert(&card, card_read, card_write, 0, SECTORS);
    check("CMD0: idle", cmd(0, 0), 0x01);
    check("CMD8", cmd(8, 0x1aa), 0x01);
    x(0xff); x(0xff);
    check("CMD8 voltage", x(0xff), 0x01);
    check("CMD8 pattern", x(0xff), 0xaa);
    check("CMD55", cmd(55, 0), 0x01);
    check("ACMD41 leaves idle", cmd(41, 0x40000000u), 0x00);
    check("CMD58", cmd(58, 0), 0x00);
    check("OCR: powered up and high capacity", x(0xff) & 0xc0, 0xc0);
    for (int i = 0; i < 3; ++i) x(0xff);

    check("CMD9", cmd(9, 0), 0x00);
    check("CSD token", wait_token(), 0xfe);
    uint8_t csd[16];
    for (int i = 0; i < 16; ++i) csd[i] = x(0xff);
    x(0xff); x(0xff);
    check("CSD version 2", csd[0] >> 6, 1);
    check("C_SIZE", ((uint32_t)(csd[7] & 63) << 16 | (uint32_t)csd[8] << 8 | csd[9]) + 1u, SECTORS / 1024);

    check("CMD17", cmd(17, 3), 0x00);
    uint16_t crc = receive(buf);
    check("sector 3", (uint32_t)memcmp(buf, media[3], 512), 0);
    check("its CRC", crc, m0_sdcard_crc16(media[3], 512));

    check("CMD18", cmd(18, 1), 0x00);
    for (unsigned s = 1; s < 4; ++s) {
        receive(buf);
        check("multiple read", (uint32_t)memcmp(buf, media[s], 512), 0);
    }
    check("CMD12 stops it", cmd(12, 0), 0x00);
    for (int i = 0; i < 8; ++i) x(0xff);
    check("nothing after the stop", x(0xff), 0xff);

    check("CMD24", cmd(24, 5), 0x00);
    x(0xff); x(0xfe);
    for (int i = 0; i < 512; ++i) x((uint8_t)(255 - i));
    x(0xff); x(0xff);
    check("data accepted", x(0xff) & 0x1f, 0x05);
    check("busy", x(0xff), 0x00);
    for (int i = 0; i < 4; ++i) x(0xff);
    check("ready", x(0xff), 0xff);
    check("sector 5 written", media[5][1], 254);

    check("CMD25", cmd(25, 8), 0x00);
    for (unsigned s = 8; s < 10; ++s) {
        x(0xff); x(0xfc);
        for (int i = 0; i < 512; ++i) x((uint8_t)s);
        x(0xff); x(0xff);
        check("block accepted", x(0xff) & 0x1f, 0x05);
        for (int i = 0; i < 4; ++i) x(0xff);
    }
    x(0xfd);
    for (int i = 0; i < 4; ++i) x(0xff);
    check("two sectors written", (uint32_t)(media[8][511] == 8 && media[9][0] == 9), 1);
    check("CMD13 after the stop", cmd(13, 0), 0x00);
    check("status", x(0xff), 0x00);

    check("out of range", cmd(17, SECTORS), 0x40);
    check("unknown command is illegal", cmd(5, 0), 0x04);
    check("CMD0 again returns to idle", cmd(0, 0), 0x01);

    if (failures) return 1;
    puts("m0 sdcard ok");
    return 0;
}
