/* Run loop of the machine, built with or without recompiled code. */
#include "gba_core.h"
#ifdef M0_GBA_AOT
#include "gba_aot.h"
#endif

int gba_interp_only;

void gba_run_frame(GbaBus *g)
{
    while (!(g->attention & GBA_VBLANK)) {
#ifdef M0_GBA_AOT
        /* Waking and fetching belong to one step. If the wake delay
           crossed VBlank, finish that step before yielding the frame. */
        if (g->halted && !gba_wake(g)) continue;
        if (!gba_interp_only && !(g->attention & GBA_VBLANK)) {
            gba_aot_run(g);
            if (g->attention & GBA_VBLANK) break;
            if (g->halted) continue;
        }
#endif
        gba_step(g);
    }
    gba_frame_end(g);
}
