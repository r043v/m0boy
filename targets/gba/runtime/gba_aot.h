/* Recompiled code of one cartridge, written by m0recomp. */
#ifndef M0_GBA_AOT_H
#define M0_GBA_AOT_H
#include <stdio.h>
#include "gba_bus.h"

/* Run recompiled instructions until gba_step has something to do. */
void gba_aot_run(GbaBus *);
/* Where to note the instructions the program lacked, or NULL. */
extern GbaCode *gba_aot_missed;
void gba_aot_report(FILE *, const GbaBus *);
#endif
