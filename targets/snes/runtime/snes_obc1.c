/* OBC1, the OBJ controller of Metal Combat, after fullsnes' "SNES Cart OBC1".
 * It owns no memory: its ports are a second view of the cartridge's 8 KiB
 * battery RAM, addressed by an object number instead of a byte address. */
#include "snes.h"
#include <string.h>

enum { OBC1_LOW_BANK = 0x1c00, OBC1_HIGH_BANK = 0x1800, OBC1_SIZE_TABLE = 0x200 };

void snes_obc1_reset(void) { memset(&machine.obc1, 0, sizeof machine.obc1); }

int snes_obc1_window(uint32_t at) {
    return machine.obc1_attached && !(at & 0x400000u) && (at & 0xe000u) == 0x6000u;
}

/* The RAM byte behind an address of the window, -1 for the three registers
 * the chip keeps to itself. */
int32_t snes_obc1_offset(uint32_t at) {
    const uint32_t off = at & 0x1fffu;
    if (off < 0x1ff0u || off > 0x1ff7u) return (int32_t)off;
    const uint32_t list = (machine.obc1.base & 1) ? OBC1_HIGH_BANK : OBC1_LOW_BANK;
    const uint32_t object = machine.obc1.index & 0x7fu;
    if (off < 0x1ff4u) return (int32_t)(list + object * 4u + (off & 3u));
    if (off == 0x1ff4u) return (int32_t)(list + OBC1_SIZE_TABLE + (object >> 2));
    return -1;
}

uint8_t snes_obc1_read(uint32_t at) {
    const int32_t offset = snes_obc1_offset(at);
    if (offset >= 0) return machine.sram[offset];
    switch (at & 7u) {
    case 5: return machine.obc1.base;
    case 6: return machine.obc1.index;
    default: return machine.obc1.mode;
    }
}

void snes_obc1_write(uint32_t at, uint8_t v) {
    const int32_t offset = snes_obc1_offset(at);
    if (offset < 0) {
        switch (at & 7u) {
        case 5: machine.obc1.base = v; break;
        case 6: machine.obc1.index = v; break;
        default: machine.obc1.mode = v; break;
        }
        return;
    }
    if ((at & 0x1fffu) == 0x1ff4u) { /* two bits of a byte four objects share */
        const unsigned shift = (machine.obc1.index & 3u) * 2u;
        v = (uint8_t)((machine.sram[offset] & ~(3u << shift)) | (v & 3u) << shift);
    }
    if (machine.sram[offset] != v) machine.sram_dirty = 1;
    machine.sram[offset] = v;
}
