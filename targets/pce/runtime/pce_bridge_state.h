/* The explorer's snapshot of this machine (deepeel, src/mach/pcemach.c): the
 * machine and the clocks of its line-by-line frame loop.  A HuCard snapshot
 * file holds this structure, then the explorer's own 8-byte frame count. */
#ifndef PCE_BRIDGE_STATE_H
#define PCE_BRIDGE_STATE_H
#include "pce.h"
typedef struct {
    pce_t m;
    unsigned carry;     // master clocks carried between lines
    unsigned line;      // 0..261
    int line_left;      // CPU cycles left in this line
    unsigned line_budget;
    int vb;             // the VCE vblank flag and the master clocks to its edge (the TurboNyma model)
    int vb_left;
    unsigned vft;       // the frame's line count (sampled at the last vblank end)
    unsigned vft2;      // and the staged one (applied at the next frame boundary)
    int first_frame;    // the VCE model's boot frame is still running
    int irq_defer;      // CPU cycles IRQ1 is still held back
} PceBridgeState;
#endif
