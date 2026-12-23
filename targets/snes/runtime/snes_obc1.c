/* OBC-1: the 8 KiB sprite/coordinate RAM window of Metal Combat. */
#include "snes.h"
#include <string.h>

static snes_obc1_t *const o = &machine.obc1;

int snes_obc1_window(uint32_t at) {
    if (!machine.obc1_attached) return 0;
    const unsigned bank = at >> 16, off = at & 0xffff;
    if ((bank <= 0x3f || (bank >= 0x80 && bank <= 0xbf)) && off >= 0x6000 && off < 0x8000) return 1;
    if ((bank == 0x70 || bank == 0x71 || bank == 0xf0 || bank == 0xf1) &&
        (off < 0x8000 || off >= 0xe000)) return 1;
    return 0;
}

static uint8_t obc1_ram_read(uint16_t a) { return o->ram[a & 0x1fff]; }
static void obc1_ram_write(uint16_t a, uint8_t v) { o->ram[a & 0x1fff] = v; }

void snes_obc1_reset(void) {
    memset(o, 0, sizeof *o);
    o->baseptr = (obc1_ram_read(0x1ff5) & 1) ? 0x1800 : 0x1c00;
    o->address = obc1_ram_read(0x1ff6) & 0x7f;
    o->shift = (uint16_t)((obc1_ram_read(0x1ff6) & 3) << 1);
}

uint8_t snes_obc1_read(uint32_t at) {
    const uint16_t a = (uint16_t)at & 0x1fff;
    switch (a) {
    case 0x1ff0: return obc1_ram_read((uint16_t)(o->baseptr + (o->address << 2) + 0));
    case 0x1ff1: return obc1_ram_read((uint16_t)(o->baseptr + (o->address << 2) + 1));
    case 0x1ff2: return obc1_ram_read((uint16_t)(o->baseptr + (o->address << 2) + 2));
    case 0x1ff3: return obc1_ram_read((uint16_t)(o->baseptr + (o->address << 2) + 3));
    case 0x1ff4: return obc1_ram_read((uint16_t)(o->baseptr + (o->address >> 2) + 0x200));
    default: return obc1_ram_read(a);
    }
}

void snes_obc1_write(uint32_t at, uint8_t v) {
    const uint16_t a = (uint16_t)at & 0x1fff;
    switch (a) {
    case 0x1ff0: obc1_ram_write((uint16_t)(o->baseptr + (o->address << 2) + 0), v); return;
    case 0x1ff1: obc1_ram_write((uint16_t)(o->baseptr + (o->address << 2) + 1), v); return;
    case 0x1ff2: obc1_ram_write((uint16_t)(o->baseptr + (o->address << 2) + 2), v); return;
    case 0x1ff3: obc1_ram_write((uint16_t)(o->baseptr + (o->address << 2) + 3), v); return;
    case 0x1ff4: {
        const uint16_t ea = (uint16_t)(o->baseptr + (o->address >> 2) + 0x200);
        uint8_t t = obc1_ram_read(ea);
        t = (uint8_t)((t & ~(3u << o->shift)) | ((v & 3u) << o->shift));
        obc1_ram_write(ea, t);
        return;
    }
    case 0x1ff5:
        o->baseptr = (v & 1) ? 0x1800 : 0x1c00;
        obc1_ram_write(a, v);
        return;
    case 0x1ff6:
        o->address = (uint16_t)(v & 0x7f);
        o->shift = (uint16_t)((v & 3) << 1);
        obc1_ram_write(a, v);
        return;
    case 0x1ff7:
        obc1_ram_write(a, v);
        return;
    default:
        obc1_ram_write(a, v);
        return;
    }
}
