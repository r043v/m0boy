/* every boot variant runs or says why; MGB differs from DMG by A alone, DMG0 by registers */
#include <stdio.h>
#include <string.h>
#include "gbl.h"
#include "gbl_boot_hle.h"

static uint8_t cart[0x8000];
const uint8_t *gbl_rom = cart;
const uint32_t gbl_rom_size = sizeof cart;
const gbl_bank_table gbl_tables[2] = {{0, 0, 0, 0}, {0, 0, 0, 0}};
const uint16_t gbl_table_count = 2;

uint16_t *gbl_platform_line_begin(uint8_t ly) { (void)ly; return 0; }
void gbl_platform_line_end(uint8_t ly) { (void)ly; }
int gbl_platform_line_check(uint8_t ly, uint32_t sig) { (void)ly; (void)sig; return 1; }
void gbl_platform_vblank(void) {}

int main(void) {
    static const uint8_t logo[48] = {
        0xCE,0xED,0x66,0x66,0xCC,0x0D,0x00,0x0B,0x03,0x73,0x00,0x83,0x00,0x0C,0x00,0x0D,
        0x00,0x08,0x11,0x1F,0x88,0x89,0x00,0x0E,0xDC,0xCC,0x6E,0xE6,0xDD,0xDD,0xD9,0x99,
        0xBB,0xBB,0x67,0x63,0x6E,0x0E,0xEC,0xCC,0xDD,0xDC,0x99,0x9F,0xBB,0xB9,0x33,0x3E };
    unsigned sum = 0;
    memcpy(cart + 0x104, logo, sizeof logo);
    for (unsigned a = 0x134; a < 0x14d; a++) sum = sum - cart[a] - 1;
    cart[0x14d] = (uint8_t)sum;
    for (int v = 0; v < GBL_BOOT_COUNT; v++) {
        const char *why = gbl_boot_hle_reason(v);
        gbl_power_on();
        const int rc = gbl_boot_hle(v, &(GblBootInput){0}, 0);
        if ((why == 0) != (rc >= 0)) { printf("variant %d: rc %d, reason %s\n", v, rc, why ? why : "(none)"); return 1; }
    }
    GblBootInfo d, p;
    gbl_power_on();
    if (gbl_boot_hle(GBL_BOOT_DMG1, &(GblBootInput){0}, &d)) return 1;
    const unsigned a = gbr.a, pc = gbr.pc, hl = gbr.hl;
    gbl_power_on();
    if (gbl_boot_hle(GBL_BOOT_MGB, &(GblBootInput){0}, &p)) return 1;
    if (a != 1 || gbr.a != 0xff || gbr.pc != pc || gbr.hl != hl || d.cycles != p.cycles) {
        printf("MGB: a %u/%u cycles %u/%u\n", a, gbr.a, d.cycles, p.cycles);
        return 1;
    }
    gbl_power_on();
    if (gbl_boot_hle(GBL_BOOT_DMG0, &(GblBootInput){0}, &p)) return 1;
    if (gbr.a != 1 || gbr.bc != 0xff13 || gbr.de != 0x00c1 || gbr.hl != 0x8403 || !gbr.zr || d.cycles != p.cycles) {
        printf("DMG0 registers\n");
        return 1;
    }
    printf("boot variants ok\n");
    return 0;
}
