#ifndef M0_GBA_BUS_H
#define M0_GBA_BUS_H
#include "../../common/runtime/armv4t_bus.h"

typedef struct { uint16_t counter, reload, control, phase; } GbaTimer;
typedef struct {
    uint32_t source, destination, read, write;
    uint16_t count, control;
} GbaDma;

typedef struct {
    GbaTimer timer[4];
    GbaDma dma[4];
    unsigned dma_active, dma_pending, halted;
    uint16_t keys, keycnt, pixels[160][240];
    Armv4tState cpu;
    const uint8_t *bios, *rom;
    size_t rom_size;
    uint8_t ewram[0x40000], iwram[0x8000];
    uint8_t palette[1024], vram[0x18000], oam[1024];
    uint32_t bios_latch, open_bus;
    uint16_t dispcnt, green_swap;
    uint16_t dispstat, vcount, line_cycle;
    uint16_t ie, pending, ime;
    unsigned irq_age;
    uint64_t bus_cycles, internal_cycles;
    uint32_t last_fetch, next_fetch;
    uint16_t waitcnt;
    unsigned sequential;
} GbaBus;

/* Images remain owned by the caller for the lifetime of the machine. */
int gba_init(GbaBus *, const uint8_t *bios, size_t bios_size,
             const uint8_t *rom, size_t rom_size);
int gba_access(void *, uint32_t, unsigned, unsigned, uint32_t *);
void gba_keys(GbaBus *, unsigned pressed);
void gba_lcd_advance(GbaBus *, unsigned cycles);
Armv4tExit gba_step(GbaBus *);
#endif
