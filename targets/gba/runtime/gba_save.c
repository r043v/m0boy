/* Backup memories of the cartridges: SRAM, Flash and serial EEPROM. */
#include "gba_core.h"

enum { FLASH_READY, FLASH_FIRST, FLASH_COMMAND, FLASH_ERASE = 4, FLASH_WRITE = 8,
       FLASH_BANK = 16 };

/* The save libraries leave their name in the image, aligned on a word. */
void gba_save_detect(GbaBus *g)
{
    static const struct { const char *name; uint8_t kind; } known[] = {
        {"EEPROM_V", GBA_SAVE_EEPROM}, {"SRAM_V", GBA_SAVE_SRAM}, {"SRAM_F_V", GBA_SAVE_SRAM},
        {"FLASH1M_V", GBA_SAVE_FLASH128}, {"FLASH512_V", GBA_SAVE_FLASH64},
        {"FLASH_V", GBA_SAVE_FLASH64}};
    memset(g->save, 255, sizeof g->save);
    for (size_t a = 0; a + 12 <= g->rom_size; a += 4) {
        uint8_t c = g->rom[a];
        if (c != 'E' && c != 'S' && c != 'F') continue;
        for (unsigned i = 0; i < sizeof known / sizeof *known; ++i)
            if (!memcmp(g->rom + a, known[i].name, strlen(known[i].name))) {
                g->save_kind = known[i].kind;
                return;
            }
    }
}

size_t gba_save_size(const GbaBus *g)
{
    switch (g->save_kind) {
    case GBA_SAVE_SRAM: return 0x8000;
    case GBA_SAVE_FLASH64: return 0x10000;
    case GBA_SAVE_FLASH128: return 0x20000;
    case GBA_SAVE_EEPROM: return 0x2000;
    default: return 0;
    }
}

uint32_t gba_save_read(GbaBus *g, uint32_t address)
{
    unsigned a = address & 0xffff;
    switch (g->save_kind) {
    case GBA_SAVE_SRAM: return g->save[a & 0x7fff];
    case GBA_SAVE_FLASH64: case GBA_SAVE_FLASH128:
        /* Maker then device: chips the save libraries know for each size. */
        if (g->flash_id && a < 2)
            return g->save_kind == GBA_SAVE_FLASH64 ? (a ? 0x1b : 0x32) : (a ? 0x13 : 0x62);
        return g->save[g->flash_bank << 16 | a];
    default: return 255;
    }
}

static void flash_write(GbaBus *g, unsigned a, uint8_t value)
{
    unsigned base = g->flash_bank << 16, step = g->flash_state & 3;
    if (g->flash_state & FLASH_WRITE) {
        g->save[base | a] &= value; /* programming only clears bits */
        g->save_dirty = 1;
        g->flash_state = 0;
    } else if (g->flash_state & FLASH_BANK) {
        if (!a) g->flash_bank = value & (g->save_kind == GBA_SAVE_FLASH128);
        g->flash_state = 0;
    } else if (step == FLASH_READY && a == 0x5555 && value == 0xaa) {
        g->flash_state |= FLASH_FIRST;
    } else if (step == FLASH_FIRST && a == 0x2aaa && value == 0x55) {
        g->flash_state = (g->flash_state & ~3u) | FLASH_COMMAND;
    } else if (step == FLASH_COMMAND) {
        unsigned erase = g->flash_state & FLASH_ERASE;
        g->flash_state = 0;
        if (erase && value == 0x30) {
            memset(g->save + (base | (a & 0xf000)), 255, 0x1000);
            g->save_dirty = 1;
        } else if (a != 0x5555) {
            return;
        } else if (erase && value == 0x10) {
            memset(g->save, 255, gba_save_size(g));
            g->save_dirty = 1;
        } else if (value == 0x80) g->flash_state = FLASH_ERASE;
        else if (value == 0x90) g->flash_id = 1;
        else if (value == 0xf0) g->flash_id = 0;
        else if (value == 0xa0) g->flash_state = FLASH_WRITE;
        else if (value == 0xb0) g->flash_state = FLASH_BANK;
    } else if (value == 0xf0) {
        g->flash_state = g->flash_id = 0;
    }
}

void gba_save_write(GbaBus *g, uint32_t address, uint8_t value)
{
    unsigned a = address & 0xffff;
    if (g->save_kind == GBA_SAVE_SRAM) {
        g->save[a & 0x7fff] = value;
        g->save_dirty = 1;
    } else if (g->save_kind == GBA_SAVE_FLASH64 || g->save_kind == GBA_SAVE_FLASH128) {
        flash_write(g, a, value);
    }
}

/* The serial chip answers on the last bank, or on its end for a large image. */
int gba_eeprom_selected(const GbaBus *g, uint32_t a)
{
    return g->save_kind == GBA_SAVE_EEPROM && a >> 24 == 13 &&
           (g->rom_size <= 0x1000000 || (a & 0xffffff) >= 0xffff00);
}

unsigned gba_eeprom_read(GbaBus *g)
{
    if (!g->eeprom_read) {
        if (g->eeprom_busy && (int32_t)(g->now - g->eeprom_ready) >= 0) g->eeprom_busy = 0;
        return !g->eeprom_busy;
    }
    unsigned left = --g->eeprom_read;
    if (left >= 64) return 0; /* four bits precede the data */
    unsigned byte = 63 - left;
    return g->save[(g->eeprom_address << 3 | byte >> 3) & 0x1fff] >> (7 - (byte & 7)) & 1;
}

void gba_eeprom_write(GbaBus *g, unsigned bit)
{
    unsigned width = g->eeprom_width ? g->eeprom_width : 14;
    unsigned n = g->eeprom_count++;
    if (!n) {
        g->eeprom_bits = 0;
        g->eeprom_read = 0;
        if (!bit) g->eeprom_count = 0; /* a command begins with a one */
        return;
    }
    if (n == 1) {
        g->eeprom_address = bit << 31; /* one: read, zero: write */
        return;
    }
    if (n < 2 + width) {
        uint32_t kind = g->eeprom_address & 0x80000000u;
        g->eeprom_address = kind | ((g->eeprom_address << 1 | bit) & 0x3fff);
        return;
    }
    if (g->eeprom_address >> 31) {
        g->eeprom_address &= 0x3ff;
        g->eeprom_read = 68;
        g->eeprom_count = 0;
    } else if (n < 66 + width) {
        g->eeprom_bits = g->eeprom_bits << 1 | bit;
    } else {
        unsigned a = (g->eeprom_address & 0x3ff) << 3;
        for (unsigned i = 0; i < 8; ++i) g->save[a + i] = (uint8_t)(g->eeprom_bits >> (56 - 8 * i));
        g->save_dirty = 1;
        g->eeprom_count = 0;
        g->eeprom_busy = g->eeprom_cycles != 0; /* polled by the program */
        g->eeprom_ready = g->now + g->eeprom_cycles;
    }
}
