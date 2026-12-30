/* What a Game Boy cartridge header asks of the runtime.  A build of the runtime
 * serves one "shape" (GBL_MBC, GBL_ERAM_SIZE); the bank count and the MBC1M
 * wiring are then variables, set per ROM. */
#ifndef GBL_CART_H
#define GBL_CART_H
#include <stdint.h>
#include <string.h>

/* header: the ROM's first 0x150 bytes.  0: a mapper no build implements.
 * MBC6, MBC7, the camera and HuC1/HuC3 are served by the MBC with the same
 * ROM banking; their extra devices are not modelled. */
static inline int gbl_cart_shape(const uint8_t *header, unsigned *mbc, uint32_t *eram) {
    static const struct { uint8_t lo, hi, mbc; } map[] = {
        {0x00, 0x00, 0}, {0x08, 0x09, 0}, {0x01, 0x03, 1}, {0x05, 0x06, 2}, {0x0F, 0x13, 3}, {0x19, 0x1E, 5},
        {0x20, 0x20, 5}, {0x22, 0x22, 5}, {0xFC, 0xFC, 5}, {0xFE, 0xFE, 5}, {0xFF, 0xFF, 6},
    };
    static const uint32_t ram_of[] = {0, 0x800, 0x2000, 0x8000, 0x20000, 0x10000};
    for (unsigned k = 0; k < sizeof map / sizeof map[0]; k++) {
        if (header[0x147] < map[k].lo || header[0x147] > map[k].hi) continue;
        *mbc = map[k].mbc;
        *eram = header[0x149] < 6 ? ram_of[header[0x149]] : 0;
        if (header[0x147] == 0x00) *eram = 0; /* $08/$09 carry RAM without a mapper */
        if (*mbc == 2) *eram = 0x200; /* fixed 512x4-bit */
        if (*mbc == 1 && *eram > 0x8000) *eram = 0x8000; /* MBC1 banks 32 KiB at most */
        if (*mbc == 6 && *eram > 0x8000) *eram = 0x8000; /* HuC1: four banks */
        return 1;
    }
    return 0;
}

/* the mapper wraps bank numbers at the cartridge's real size (gbl_rom_banks) */
static inline uint32_t gbl_cart_banks(uint32_t size) {
    uint32_t banks = 2;
    while (banks * 0x4000u < size) banks <<= 1;
    return banks;
}

/* MBC1M (gbl_mbc1m): a 1 MiB cartridge carrying the Nintendo logo in two or more
 * of its 256 KiB sub-games (banks 0x10, 0x20, 0x30) is wired as a multicart */
static inline int gbl_cart_is_mbc1m(const uint8_t *rom, uint32_t size) {
    static const uint8_t logo[4] = {0xCE, 0xED, 0x66, 0x66};
    int games = 0;
    if (size == 0x100000)
        for (int g = 1; g < 4; g++)
            if (!memcmp(rom + (size_t)g * 0x40000 + 0x104, logo, 4)) games++;
    return games >= 2;
}

#endif
