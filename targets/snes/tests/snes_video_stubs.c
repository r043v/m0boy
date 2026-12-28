/* Stubs for the PPU renderer's non-render entry points in the standalone
 * compositor test/bench (the whole runtime provides the real ones). */
#include <stdio.h>
#include "snes.h"
uint32_t snes_cpu_access_ticks(int write) { (void)write; return 0; }
uint32_t snes_cpu_refresh_extra(int write) { (void)write; return 0; }
void snes_ppu_latch_at_master(int64_t m) { (void)m; }
FILE *snes_watch_file;
unsigned snes_watch_addr;
/* HDMA goes through the bus and the CPU line: the standalone renderer runs
 * without HDMA, so an empty bus on line 0 is enough to link. */
uint8_t snes_bus_read(uint32_t at) { (void)at; return 0; }
void snes_bus_write(uint32_t at, uint8_t v) { (void)at; (void)v; }
int32_t snes_cpu_virt_line(void) { return 0; }
int32_t snes_cpu_virt_hc(void) { return -0x7fffffff; }                      /* no virtual CPU time */
uint32_t snes_ppu_line_master(unsigned line) { return line * 1364u; }        /* NTSC line in master clocks */
void snes_auto_joypad_sync(uint64_t master, unsigned vcounter, int32_t hcounter) { (void)master; (void)vcounter; (void)hcounter; }
void snes_s9x_mark_data_read(uint32_t at) { (void)at; }
