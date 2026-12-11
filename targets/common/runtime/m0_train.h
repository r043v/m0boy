/* Profile training from deepeel's snapshots, shared by the PC builds.
 *
 * M0_TRAIN_STATES names a file listing one machine state per line.  Each is the
 * blob the runtime's own *_state_io streams (deepeel writes the same, followed
 * by bytes of its own that are ignored).  The build loads a state, plays
 * M0_TRAIN_FRAMES frames (default 120) with a random pad, loads the next, and
 * exits after the last: the profile then covers the game as deep as the
 * exploration went.
 *
 * A platform calls m0_train_frame() once a frame and, when it returns a file,
 * streams it into its state with m0_train_read, then restarts from there.
 * m0_train_pad is the buttons to hold: a=1 b=2 select=4 start=8 right=16
 * left=32 up=64 down=128. */
#ifndef M0_TRAIN_H
#define M0_TRAIN_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t m0_train_pad;

static inline void m0_train_read(void *data, uint32_t bytes, void *ctx) {
    /* a short file leaves the rest of the machine as it was */
    if (fread(data, 1, bytes, (FILE *)ctx) != bytes) clearerr((FILE *)ctx);
}

static inline int m0_training(void) {
    static int on = -1;
    if (on < 0) on = getenv("M0_TRAIN_STATES") != NULL;
    return on;
}

/* NULL while the current state plays; the next one to load when it is time. */
static inline FILE *m0_train_frame(void) {
    static FILE *list;
    static unsigned left, every, hold, seed = 0x9E3779B9u;
    if (!m0_training()) return NULL;
    if (!list) {
        const char *n = getenv("M0_TRAIN_FRAMES");
        every = n ? (unsigned)strtoul(n, NULL, 10) : 120;
        list = fopen(getenv("M0_TRAIN_STATES"), "r");
        if (!list) exit(1);
        left = every; /* the boot plays first */
    }
    if (!hold--) {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        hold = 4 + (seed >> 8 & 15);
        m0_train_pad = (uint8_t)seed;
        if (seed & 0x70000u) m0_train_pad &= (uint8_t)~12u; /* start/select are rare */
    }
    if (left--) return NULL;
    left = every;
    char path[4096];
    while (fgets(path, sizeof path, list)) {
        path[strcspn(path, "\r\n")] = 0;
        FILE *f = fopen(path, "rb");
        if (f) return f;
    }
    exit(0); /* every state played: the profile is written on the way out */
}

#endif
