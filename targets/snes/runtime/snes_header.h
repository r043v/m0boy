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
/* Zero declares no SRAM. The runtime supports up to 32 KiB of battery RAM. */
static inline uint32_t snes_header_sram_size(uint8_t field) {
    return field >= 1 && field <= 5 ? 1024u << field : 0;
}

/* chipset $03-$06: a DSP.  The map byte alone says nothing: $30/$31 are the
 * plain FastROM cartridges. */
static inline int snes_header_dsp1(const uint8_t *rom, uint32_t bytes, int map) {
    const unsigned type = snes_header_byte(rom, bytes, map, 0x16);
    return (type & 0xF0u) == 0 && (type & 0x0Fu) >= 3;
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

/* 0 LoROM, 1 HiROM, 2 ExHiROM: which of the header slots holds a header whose
 * map mode agrees */
static inline int snes_header_mode_at(const uint8_t *rom, uint32_t bytes, uint32_t at) {
    if (at + 0x40 > bytes) return -1;
    const unsigned mode = rom[at + 0x15] & 15;
    return mode <= 3 || mode == 5 ? (int)mode : -1;
}
static inline int snes_header_map(const uint8_t *rom, uint32_t bytes) {
    const int hi = snes_header_mode_at(rom, bytes, 0xFFC0), lo = snes_header_mode_at(rom, bytes, 0x7FC0);
    if (snes_header_mode_at(rom, bytes, 0x40FFC0) == 5) return 2;
    return hi == 1 || hi == 5 || (hi >= 0 && lo < 0);
}

#endif
