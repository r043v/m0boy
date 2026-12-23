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

// The VDP1 walks its command list over the bus clock, like Saturnus: each command costs its 16-cycle fetch plus
// the time its rasteriser spends, and the Draw End interrupt follows the END command.  The drawing lands in the
// framebuffer the VDP1 draws into (big-endian bytes, as the CPUs see them through the $05C80000 window); the
// display shows the other buffer until the next framebuffer exchange.
void saturn_vdp1_start(Saturn *s);                  /* begin a command-list walk (PTMR or VBlank exchange) */
int saturn_vdp1_walk(Saturn *s, unsigned cycles);   /* advance the walk: 1 = END reached, -1 = invalid command, 0 = still drawing */
void saturn_vdp1_erase(Saturn *s, unsigned buffer); /* the automatic erase: the window latched at the last exchange */
/* Draws on a second thread from now on (0: no more).  Returns whether it does.  The pixels, the timing and the memory a
 * command reads are the ones of the drawing without it.  Stop it before the machine goes away. */
int saturn_vdp1_thread(Saturn *s, int on);

/* A device that draws for the thread.  The thread hands it everything in the order of the machine: the pages of VDP1
 * memory a command reads, the shapes, the automatic erases.  `shape` and the calls after it run on the thread, `read`
 * and `write` on the caller's, while the thread has nothing left to do. */
enum { SATURN_VDP1_SHAPE_WORDS = 16, SATURN_VDP1_TEXTURED = 0, SATURN_VDP1_PLAIN = 1, SATURN_VDP1_LINE = 2 };
/* One quad or line, clipped by the words that say so:
 *  0-3  four corners, x | y << 16, origin applied (a line: the first two)
 *  4    CMDCTRL | CMDPMOD << 16          5  CMDCOLR | kind << 16
 *  6    texture address | EOS << 31      7  texture width | height << 16
 *  8-9  the four Gouraud shades         10  system clip x | y << 16
 * 11-12 user clip x0 | y0 << 16, x1 | y1 << 16
 * 13-14 smallest and largest x | y << 16 of the corners */
typedef struct {
    void *user;
    void (*memory)(void *user, uint32_t at, const uint8_t *bytes, uint32_t count);
    void (*shape)(void *user, unsigned buffer, const uint32_t shape[SATURN_VDP1_SHAPE_WORDS]);
    void (*erase)(void *user, unsigned buffer, unsigned y0, unsigned y1, unsigned x0, unsigned x1, unsigned rot8, unsigned fill);
    void (*flush)(void *user);                                             /* start drawing what was handed over */
    void (*read)(void *user, unsigned buffer, uint8_t *framebuffer);       /* the pixels drawn so far, waited for */
    void (*write)(void *user, unsigned buffer, const uint8_t *framebuffer);/* the CPU's pixels replace them */
    int margin;                                                            /* the dots it also wants on both sides of the screen */
} SaturnVdp1Device;
int saturn_vdp1_device(Saturn *s, const SaturnVdp1Device *device);         /* the thread with this device; NULL: without one */
int saturn_vdp1_on_device(const Saturn *s, unsigned buffer);               /* 1: the device holds this frame buffer, everything drawn so far handed over */
void saturn_vdp1_execute(Saturn *s);                /* synchronously run a walk to its end (tests, one-shot callers) */
/* Report one composed VDP2 frame (host time in microseconds) to the processing callback or diagnostic log. */
void saturn_vdp2_report(Saturn *s, unsigned width, unsigned height, double host_us);

#endif
