/* Run loop of the machine, built with or without recompiled code. */
#include "gba_core.h"
#ifdef M0_GBA_AOT
#include "gba_aot.h"
#endif

void gba_run_frame(GbaBus *g)
{
    while (!(g->attention & GBA_VBLANK)) {
#ifdef M0_GBA_AOT
        if (!(g->attention & GBA_HALT)) gba_aot_run(g);
        if (g->attention & GBA_VBLANK) break;
#endif
        gba_step(g);
    }
    g->attention &= ~(unsigned)GBA_VBLANK;
}
