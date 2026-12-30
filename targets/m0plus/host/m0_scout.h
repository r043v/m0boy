/* The explorer's runs of a recompiled M0+ firmware (deepeel scout-run,
 * m0_train.h): no window; deepeel's snapshots of the board are played with a
 * random pad, the code never translated is reported, and the states that
 * found some go back.  Included by both hosts, which restore the board. */
#ifndef M0_SCOUT_H
#define M0_SCOUT_H

#define M0_TRAIN_NO_TAIL 1
#include "m0_train.h"

/* m0_train.h buttons to the board's lib order (down 1, left 2, right 4, up 8,
 * A 16, B 32, C 64); select is HOME, which leaves the game: never pressed. */
static inline uint8_t m0_scout_buttons(void) {
    const unsigned t = m0_train_pad;
    return (uint8_t)((t & 128 ? 1 : 0) | (t & 32 ? 2 : 0) | (t & 16 ? 4 : 0) | (t & 64 ? 8 : 0) |
                     (t & 1 ? 16 : 0) | (t & 2 ? 32 : 0) | (t & 8 ? 64 : 0));
}

/* Whether the file holds a whole board (another file is not a snapshot). */
static inline int m0_scout_whole(FILE *f, size_t bytes) {
    const long n = !fseek(f, 0, SEEK_END) ? ftell(f) : -1;
    return n >= 0 && (size_t)n >= bytes && !fseek(f, 0, SEEK_SET);
}

/* The explorer's live tile, from an RGB565 picture. */
static inline void m0_scout_picture(const uint16_t *pix, unsigned w, unsigned h) {
    static uint32_t shown[320 * 240];
    if (w * h > 320 * 240 || !m0_train_draw()) return;
    for (unsigned i = 0; i < w * h; ++i) {
        const uint32_t c = pix[i];
        shown[i] = 0xff000000u | (c >> 11) << 19 | ((c >> 5) & 63u) << 10 | (c & 31u) << 3;
    }
    m0_train_screen(w, h, shown);
}

#endif
