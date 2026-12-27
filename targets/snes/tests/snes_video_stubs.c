/* Stubs for the PPU renderer's non-render entry points in the standalone
 * compositor test/bench (the whole runtime provides the real ones). */
#include <stdio.h>
#include "snes.h"
uint32_t snes_cpu_access_ticks(int write) { (void)write; return 0; }
uint32_t snes_cpu_refresh_extra(int write) { (void)write; return 0; }
void snes_ppu_latch_at_master(int64_t m) { (void)m; }
FILE *snes_watch_file;
unsigned snes_watch_addr;
