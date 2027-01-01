/* The cartridge header's facts, shared by the harness and the generator.
 * `map` is the runtime's: 0 LoROM, 1 HiROM, 2 ExHiROM.  The header's bytes:
 * +$15 map mode ($20/$30 LoROM, $21/$31 HiROM, $23 SA-1, bit 4 FastROM),
 * +$16 chipset (high nibble: the coprocessor, low nibble >= 3: it is there),
 * +$18 SRAM size, +$19 destination. */
#ifndef SNES_HEADER_H
#define SNES_HEADER_H

#include <stddef.h>
#include <stdint.h>

static inline uint8_t snes_header_byte(const uint8_t *rom, uint32_t bytes, int map, unsigned field) {
    const size_t at = (size_t)(map == 0 ? 0x7FC0u : (map == 1 ? 0xFFC0u : 0x40FFC0u)) + field;
    return at < bytes ? rom[at] : 0;
}
/* The GSU's RAM: the expansion RAM size of the extended header ($FFBD, valid
 * with maker $33 at $FFDA; LoROM).  64 KiB when it says so, else 32 KiB. */
static inline uint32_t snes_header_fx_ram_size(const uint8_t *rom, uint32_t bytes) {
    return bytes > 0x7FDAu && rom[0x7FDA] == 0x33 && rom[0x7FBD] == 6 ? 0x10000u : 0x8000u;
}
/* Zero declares no SRAM; 2 KiB up to 128 KiB. */
static inline uint32_t snes_header_sram_size(uint8_t field) {
    return field >= 1 && field <= 7 ? 1024u << field : 0;
}

/* the cartridge title (the first 16 bytes of the header slot), copied as ASCII and zeroed */
static inline void snes_header_title(const uint8_t *rom, uint32_t bytes, int map, char out[17]) {
    const unsigned base = map == 0 ? 0x7FC0u : (map == 1 ? 0xFFC0u : 0x40FFC0u);
    for (unsigned i = 0; i < 16; i++) {
        const uint8_t c = base + i < bytes ? rom[base + i] : 0;
        out[i] = (c >= 0x20 && c < 0x7f) ? (char)c : ' ';
    }
    out[16] = 0;
}
static inline int snes_header_title_has(const char *title, const char *needle) {
    for (; *title; title++) {
        const char *a = title, *b = needle;
        while (*a && *b && *a == *b) { a++; b++; }
        if (!*b) return 1;
    }
    return 0;
}
/* chipset $2x: OBC1 (Metal Combat), but not the plain FastROM map types. */
static inline int snes_header_obc1(const uint8_t *rom, uint32_t bytes, int map) {
    const unsigned type = snes_header_byte(rom, bytes, map, 0x16);
    return (type & 0xF0u) == 0x20u && (type & 0x0Fu) >= 3;
}
/* chipset $5x, HiROM: S-RTC (Daikaijuu Monogatari II). */
static inline int snes_header_srtc(const uint8_t *rom, uint32_t bytes, int map) {
    const unsigned type = snes_header_byte(rom, bytes, map, 0x16);
    return (type & 0xF0u) == 0x50u && (type & 0x0Fu) >= 3;
}
/* chipset $03-$06: a DSP; kind 1 DSP-1(B), 2 DSP-2, 3 DSP-3, 4 DSP-4.
 * The map byte alone says nothing: $30/$31 are the plain FastROM cartridges. */
static inline int snes_header_dsp_kind(const uint8_t *rom, uint32_t bytes, int map) {
    const unsigned type = snes_header_byte(rom, bytes, map, 0x16);
    if ((type & 0xF0u) != 0 || (type & 0x0Fu) < 3) return 0;
    char title[17]; snes_header_title(rom, bytes, map, title);
    if (snes_header_title_has(title, "DUNGEON MASTER")) return 2;
    if (snes_header_title_has(title, "TOP GEAR 3000") ||
        snes_header_title_has(title, "TG3000")) return 4;
    if (snes_header_title_has(title, "SD GUNDAM GX") ||
        snes_header_title_has(title, "SD\x83K\x83\x93\x83_\x83\x80\x83\x80GX")) return 3;
    return 1;
}
static inline int snes_header_dsp1(const uint8_t *rom, uint32_t bytes, int map) {
    return snes_header_dsp_kind(rom, bytes, map) == 1;
}
/* chipset $13-$1A: SuperFX */
static inline int snes_header_fx(const uint8_t *rom, uint32_t bytes, int map) {
    const unsigned type = snes_header_byte(rom, bytes, map, 0x16);
    return (type & 0xF0u) == 0x10u && (type & 0x0Fu) >= 3;
}
/* chipset $32-$36: SA-1 */
static inline int snes_header_sa1(const uint8_t *rom, uint32_t bytes, int map) {
    const unsigned type = snes_header_byte(rom, bytes, map, 0x16);
    return (type & 0xF0u) == 0x30u && (type & 0x0Fu) >= 2;
}
/* chipset $4x: S-DD1 (Star Ocean, Street Fighter Alpha 2) */
static inline int snes_header_sdd1(const uint8_t *rom, uint32_t bytes, int map) {
    const unsigned type = snes_header_byte(rom, bytes, map, 0x16);
    return (type & 0xF0u) == 0x40u;
}
/* HiROM, chipset $Fx and a map speed nibble $0A: SPC7110; low nibble 9 adds RTC. */
static inline int snes_header_spc7110(const uint8_t *rom, uint32_t bytes, int map) {
    const unsigned type = snes_header_byte(rom, bytes, map, 0x16);
    const unsigned mapmode = snes_header_byte(rom, bytes, map, 0x15) & 0x0Fu;
    return map != 0 && (type & 0xF0u) == 0xF0u && mapmode == 0x0Au;
}
static inline int snes_header_spc7110_rtc(const uint8_t *rom, uint32_t bytes, int map) {
    const unsigned type = snes_header_byte(rom, bytes, map, 0x16);
    return snes_header_spc7110(rom, bytes, map) && (type & 0x0Fu) == 9;
}
/* Cx4 (Mega Man X2/X3): LoROM, chipset $Fx, title MEGAMAN/Rockman X. */
static inline int snes_header_cx4(const uint8_t *rom, uint32_t bytes, int map) {
    const unsigned type = snes_header_byte(rom, bytes, map, 0x16);
    if ((type & 0xF0u) != 0xF0u || snes_header_spc7110(rom, bytes, map)) return 0;
    char title[17]; snes_header_title(rom, bytes, map, title);
    return snes_header_title_has(title, "MEGAMAN X") || snes_header_title_has(title, "ROCKMAN X");
}
/* SETA ST010/ST011 (LoROM $Fx, type low 6) and ST018 (other LoROM $Fx). */
static inline int snes_header_st010(const uint8_t *rom, uint32_t bytes, int map) {
    const unsigned type = snes_header_byte(rom, bytes, map, 0x16);
    const unsigned low = type & 0x0Fu;
    if ((type & 0xF0u) != 0xF0u || snes_header_spc7110(rom, bytes, map) ||
        snes_header_cx4(rom, bytes, map)) return 0;
    return low == 6;
}
static inline int snes_header_st011(const uint8_t *rom, uint32_t bytes, int map) {
    if (!snes_header_st010(rom, bytes, map)) return 0;
    const unsigned base = map == 0 ? 0x7FC0u : (map == 1 ? 0xFFC0u : 0x40FFC0u);
    return base + 0x17 < bytes && rom[base + 0x17] == 0x09;
}
static inline int snes_header_st018(const uint8_t *rom, uint32_t bytes, int map) {
    const unsigned type = snes_header_byte(rom, bytes, map, 0x16);
    const unsigned low = type & 0x0Fu;
    if ((type & 0xF0u) != 0xF0u || snes_header_spc7110(rom, bytes, map) ||
        snes_header_cx4(rom, bytes, map)) return 0;
    return low != 5 && low != 6 && low != 9;
}

/* 0 LoROM, 1 HiROM, 2 ExHiROM: which of the header slots holds a header whose
 * map mode agrees */
static inline int snes_header_mode_at(const uint8_t *rom, uint32_t bytes, uint32_t at) {
    if (at + 0x40 > bytes) return -1;
    const unsigned mode = rom[at + 0x15] & 15;
    return mode <= 3 || mode == 5 || mode == 0xA ? (int)mode : -1;
}
static inline int snes_header_map(const uint8_t *rom, uint32_t bytes) {
    const int hi = snes_header_mode_at(rom, bytes, 0xFFC0), lo = snes_header_mode_at(rom, bytes, 0x7FC0);
    if (snes_header_mode_at(rom, bytes, 0x40FFC0) == 5) return 2;
    return hi == 1 || hi == 5 || hi == 0xA || (hi >= 0 && lo < 0);
}

#endif
