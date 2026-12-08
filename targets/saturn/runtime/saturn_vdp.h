// On-demand software renderer for the Saturn video chips.  It reads the machine's VDP1/VDP2 memories and registers and
// draws one frame into a caller buffer; it never modifies the emulated state (no erase, no frame-buffer swap, no
// status bits), so calling it cannot change what the game observes.
#ifndef SATURN_VDP_H
#define SATURN_VDP_H

#include "saturn.h"

#define SATURN_VDP_MAX_W 704u
#define SATURN_VDP_MAX_H 512u

// Draws the current frame as 0xFFRRGGBB pixels, row-major with a pitch of *w.  `argb` must hold
// SATURN_VDP_MAX_W * SATURN_VDP_MAX_H entries.  Returns 0, or -1 when the display is off (frame filled with black).
// Modelled: VDP2 back screen, NBG0-NBG3 (cell and bitmap modes, 16/256/2048/RGB555/RGB888 colours, 1- and 2-word
// pattern names, flips, line scroll and pattern-name bank access), CRAM modes, priorities, VDP1 command list (sprites, polygons,
// lines, clipping, local coordinates) as the sprite layer.  Not modelled: RBG0/RBG1, vertical cell scroll, full VRAM cycle timing, windows,
// colour calculation, shadows, mosaic, interlace, 640/704-wide modes (drawn at half width), VDP1 8 bpp frame buffer.
int saturn_render(const Saturn *s, uint32_t *argb, unsigned *w, unsigned *h);

// Runs the VDP1 command list now, into the framebuffer the VDP1 draws into (big-endian bytes, as the CPUs see it
// through the $05C80020 window).  The display shows the other buffer until the next framebuffer exchange, which is
// what the "draw during the black frames, then flip" pacing of games is built on.
void saturn_vdp1_execute(Saturn *s);

#endif
