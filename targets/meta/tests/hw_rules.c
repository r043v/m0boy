/*
 * Cases written from the hardware notes (Pan Docs).  Built twice: on a
 * colour cartridge with an MBC3, its battery RAM and its clock (the state
 * the colour boot ROM leaves, cartridge RAM next to the clock registers,
 * the serial port with nothing plugged in), and on a cartridge with RAM and
 * no mapper.
 */
#include "gbl.h"
#include "gbl_cart.h"
#include "gbl_internal.h"

#include <stdio.h>

/* A colour cartridge the boot program accepts: the header logo and checksum
 * (gbl_reset locks the console otherwise, as the hardware does). */
const uint8_t gbl_rom[0x8000] = {[0x104] =
    0xCE, 0xED, 0x66, 0x66, 0xCC, 0x0D, 0x00, 0x0B, 0x03, 0x73, 0x00, 0x83,
    0x00, 0x0C, 0x00, 0x0D, 0x00, 0x08, 0x11, 0x1F, 0x88, 0x89, 0x00, 0x0E,
    0xDC, 0xCC, 0x6E, 0xE6, 0xDD, 0xDD, 0xD9, 0x99, 0xBB, 0xBB, 0x67, 0x63,
    0x6E, 0x0E, 0xEC, 0xCC, 0xDD, 0xDC, 0x99, 0x9F, 0xBB, 0xB9, 0x33, 0x3E,
    [0x143] = 0x80, [0x147] = 0x10, [0x14D] = 0x57};
const uint32_t gbl_rom_size = sizeof(gbl_rom);
const gbl_bank_table gbl_tables[2] = {{0, 0, 0, 0}, {0, 0, 0, 0}};
const uint16_t gbl_table_count = 2;

static uint16_t line[160] __attribute__((aligned(4)));
uint16_t *gbl_platform_line_begin(uint8_t ly) { (void)ly; return line; }
void gbl_platform_line_end(uint8_t ly) { (void)ly; }
void gbl_platform_vblank(void) {}
int gbl_platform_line_check(uint8_t ly, uint32_t sig) { (void)ly; (void)sig; return 1; }
int gbl_platform_save_read(uint32_t sector, uint8_t *dst) { (void)sector; (void)dst; return 0; }
int gbl_platform_save_write(uint32_t sector, const uint8_t *src) { (void)sector; (void)src; return 1; }

static int failures;
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); failures++; } } while (0)

#if GBL_MBC == 6
int main(void) {
    static const uint8_t header[0x150] = {[0x147] = 0xFF, [0x149] = 0x03};
    unsigned mbc_type;
    uint32_t eram;
    CHECK(gbl_cart_shape(header, &mbc_type, &eram) && mbc_type == 6 && eram == 0x8000);
    gbl_reset();
    /* no enable register: the RAM answers from reset, $00 does not close it */
    gbl_wr(0xA123, 0x5A);
    gbl_wr(0x0000, 0x00);
    CHECK(gbl_rd(0xA123) == 0x5A);
    gbl_wr(0x4000, 0x01);
    gbl_wr(0xA123, 0x21);
    gbl_wr(0x4000, 0x00);
    CHECK(gbl_rd(0xA123) == 0x5A);
    /* infrared mode: no light, and the RAM is left alone */
    gbl_wr(0x0000, 0x0E);
    CHECK(gbl_rd(0xA123) == 0xC0);
    gbl_wr(0xA123, 0x01);
    gbl_wr(0x0000, 0x0A);
    CHECK(gbl_rd(0xA123) == 0x5A);
    return failures != 0;
}
#elif GBL_MBC == 0
int main(void) {
    static const uint8_t header[0x150] = {[0x147] = 0x09, [0x149] = 0x02};
    unsigned mbc_type;
    uint32_t eram;
    CHECK(gbl_cart_shape(header, &mbc_type, &eram) && mbc_type == 0 && eram == 0x2000);
    /* no enable register: the RAM answers from reset */
    gbl_reset();
    gbl_wr(0xA123, 0x5A);
    CHECK(gbl_rd(0xA123) == 0x5A);
    gbl_wr(0x0000, 0x00);
    CHECK(gbl_rd(0xA123) == 0x5A);
    return failures != 0;
}
#else
static void run(uint32_t ticks) {
    gbr.cyc += ticks;
    gbl_sync();
}

int main(void) {
    gbl_reset();
    /* AF=$1180 at $0100: Z alone */
    CHECK(gbr.a == 0x11 && gbr.zr == 0 && !gbr.nf && !gbr.hf && !gbr.cf);

    /* cartridge RAM beside the clock: banks read and write, registers
     * $08-$0C leave the RAM alone */
    gbl_wr(0x0000, 0x0A);
    gbl_wr(0x4000, 0x00);
    gbl_wr(0xA123, 0x5A);
    CHECK(gbl_rd(0xA123) == 0x5A);
    gbl_wr(0x4000, 0x08);
    gbl_wr(0xA123, 0x21);
    gbl_wr(0x4000, 0x00);
    CHECK(gbl_rd(0xA123) == 0x5A);

    /* SB shifts one bit per clock, a released line reading 1 */
    gbl_wr(0xFF0F, 0);
    gbl_wr(0xFF01, 0x00);
    gbl_wr(0xFF02, 0x81);
    run(512u * 2u);
    CHECK(gbl_rd(0xFF01) == 0x03);
    run(512u * 6u);
    CHECK(gbl_rd(0xFF01) == 0xFF && !(gbl_rd(0xFF02) & 0x80) && (gbl_rd(0xFF0F) & 8));
    /* clearing bit 7 stops the transfer */
    gbl_wr(0xFF0F, 0);
    gbl_wr(0xFF01, 0x00);
    gbl_wr(0xFF02, 0x81);
    run(512u * 2u);
    gbl_wr(0xFF02, 0x01);
    run(512u * 8u);
    CHECK(gbl_rd(0xFF01) == 0x03 && !(gbl_rd(0xFF0F) & 8));
    /* colour mode: bit 1 reads back and selects the fast clock */
    gbl_wr(0xFF02, 0x00);
    CHECK(gbl_rd(0xFF02) == 0x7C);
    gbl_wr(0xFF01, 0x00);
    gbl_wr(0xFF02, 0x83);
    run(16u * 8u);
    CHECK(gbl_rd(0xFF01) == 0xFF && (gbl_rd(0xFF0F) & 8));

    return failures != 0;
}
#endif
