/* Profile training from deepeel's snapshots, shared by the PC builds.
 *
 * M0_TRAIN_STATES names a file listing one machine state per line.  Each is the
 * blob the runtime's own *_state_io streams (deepeel writes the same, followed
 * by bytes of its own that are ignored).  The build loads a state, plays
 * M0_TRAIN_FRAMES frames (default 120) with a random pad, loads the next, and
 * exits after the last: the profile then covers the game as deep as the
 * exploration went.
 *
 * With M0_SCOUT_PADS a film is replayed instead (m0_movie_pad).
 *
 * A platform calls m0_train_frame() once a frame and, when it returns a file,
 * streams it into its state with m0_train_read, then restarts from there.
 * m0_train_pad is the buttons to hold: a=1 b=2 select=4 start=8 right=16
 * left=32 up=64 down=128.
 *
 * Scouting (deepeel explores with the built game): with M0_SCOUT_FD set the
 * list is played over and over for M0_SCOUT_SECS seconds, and when new code
 * has been found the machine state goes down the pipe (m0_partial_cov.h), for
 * deepeel to explore from.  A platform
 * calls m0_train_loaded after loading a state and, when m0_scout_due returns a
 * file, streams its state out with m0_train_write, then m0_scout_saved. */
#ifndef M0_TRAIN_H
#define M0_TRAIN_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __linux__
#include <signal.h>
#include <unistd.h>
#endif

#include "m0_partial_cov.h"

static uint8_t m0_train_pad;
static unsigned long m0_train_frames;
/* Set when a scout has no state to start over from: the platform picks one. */
static int m0_train_over;
/* The bytes deepeel keeps after the machine state: given back when saving. */
static unsigned char *m0_train_tail;
static size_t m0_train_tail_bytes, m0_train_tail_room;
static char *m0_scout_state;
static size_t m0_scout_bytes;

/* A film replayed by the built game: M0_SCOUT_PADS names a file of one byte of
 * buttons (the m0_train_pad bits) per frame.  The buttons of the frame about to
 * run, or -1 without a film; the program ends with the film's last frame. */
static inline int m0_movie_pad(unsigned long frame) {
    static unsigned char *pads;
    static long count = -1;
    if (count < 0) {
        const char *path = getenv("M0_SCOUT_PADS");
        count = 0;
        if (path && *path) {
            FILE *f = fopen(path, "rb");
            const long n = f && !fseek(f, 0, SEEK_END) ? ftell(f) : -1;
            if (n <= 0 || fseek(f, 0, SEEK_SET) || !(pads = (unsigned char *)malloc((size_t)n)) ||
                fread(pads, 1, (size_t)n, f) != (size_t)n) {
                fprintf(stderr, "scout: cannot read the film %s\n", path);
                exit(2);
            }
            fclose(f);
            count = n;
        }
    }
    if (!count) return -1;
    if (frame >= (unsigned long)count) {
        fprintf(stderr, "scout: film played, %ld frames\n", count);
        exit(0);
    }
    return pads[frame];
}

static inline void m0_train_read(void *data, uint32_t bytes, void *ctx) {
    /* a short file leaves the rest of the machine as it was */
    if (fread(data, 1, bytes, (FILE *)ctx) != bytes) clearerr((FILE *)ctx);
}

static inline void m0_train_write(void *data, uint32_t bytes, void *ctx) {
    fwrite(data, 1, bytes, (FILE *)ctx);
}

static inline void m0_train_loaded(FILE *f) {
    m0_train_tail_bytes = 0;
    if (m0_scout_fd() >= 0)
        for (;;) {
            if (m0_train_tail_bytes == m0_train_tail_room) {
                const size_t room = m0_train_tail_room ? m0_train_tail_room * 2 : 65536;
                unsigned char *grown = (unsigned char *)realloc(m0_train_tail, room);
                if (!grown) break;
                m0_train_tail = grown;
                m0_train_tail_room = room;
            }
            const size_t n = fread(m0_train_tail + m0_train_tail_bytes, 1,
                                   m0_train_tail_room - m0_train_tail_bytes, f);
            if (!n) break;
            m0_train_tail_bytes += n;
        }
    fclose(f);
}

/* Once a frame: somewhere to save the state when new code was just found. */
static inline FILE *m0_scout_due(void) {
#if defined(__linux__) || defined(_WIN32)
    static unsigned long seen;
    static time_t last;
    if (m0_scout_fd() < 0 || m0_train_frames % 64 || m0_cov_found == seen) return NULL;
#ifndef M0_TRAIN_NO_TAIL /* the explorer's snapshots of this console are the machine state alone */
    if (!m0_train_tail_bytes) return NULL;
#endif
    if (time(NULL) == last) return NULL; /* one a second */
    seen = m0_cov_found;
    last = time(NULL);
#ifdef _WIN32
    return tmpfile();
#else
    free(m0_scout_state);
    m0_scout_state = NULL;
    return open_memstream(&m0_scout_state, &m0_scout_bytes);
#endif
#else
    return NULL;
#endif
}

static inline void m0_scout_saved(FILE *f) {
#ifdef _WIN32
    const long n = ftell(f);
    if (n > 0 && n < (64L << 20) && !fseek(f, 0, SEEK_SET)) {
        unsigned char *buf = (unsigned char *)malloc((size_t)n);
        if (buf && fread(buf, 1, (size_t)n, f) == (size_t)n)
            m0_scout_send('S', buf, (size_t)n, m0_train_tail, m0_train_tail_bytes);
        free(buf);
    }
    fclose(f);
#elif defined(__linux__)
    if (!fclose(f))
        m0_scout_send('S', m0_scout_state, m0_scout_bytes, m0_train_tail, m0_train_tail_bytes);
#else
    fclose(f);
#endif
}

/* The shared scout tile and the UDLRAB button layout of the 68000 hosts. */
static inline unsigned m0_train_udlrab(void) {
    unsigned p = m0_train_pad;
    return (p >> 6) | ((p & 32) >> 3) | ((p & 16) >> 1) | ((p & 3) << 4);
}

static inline int m0_train_draw(void) {
    static time_t last;
    if (m0_scout_fd() < 0 || m0_train_frames % 64) return 0;
    time_t now = time(NULL);
    if (last == now) return 0;
    last = now;
    return 1;
}

static inline void m0_train_screen(unsigned w, unsigned h, const uint32_t *pixels) {
    uint32_t head[5] = {w, h, (uint32_t)m0_train_frames, 0, 0};
    m0_scout_send('F', head, sizeof head, pixels, w * h * sizeof *pixels);
}

static inline int m0_training(void) {
    static int on = -1;
    if (on < 0) on = getenv("M0_TRAIN_STATES") != NULL;
    return on;
}

#ifdef __linux__
/* A state that stops producing frames (a crashed game, the screen off for
 * good) would train for ever: end there, keeping the profile of what ran. */
static void m0_train_stuck(int sig) {
    static const char msg[] = "pgo: no frame for a minute, training ends here\n";
    (void)sig;
    if (write(2, msg, sizeof msg - 1) < 0) {}
    exit(0);
}
#endif

/* NULL while the current state plays; the next one to load when it is time. */
static inline FILE *m0_train_frame(void) {
    static FILE *list;
    static unsigned left, every, hold, seed = 0x9E3779B9u;
    static int seeded;
    if (!seeded) {
        const char *s = getenv("M0_TRAIN_SEED");
        if (s) seed ^= (unsigned)strtoul(s, NULL, 10) * 2654435761u;
        if (!seed) seed = 1;
        seeded = 1;
    }
    if (!m0_training()) return NULL;
    if (!list) {
        const char *n = getenv("M0_TRAIN_FRAMES");
        every = n ? (unsigned)strtoul(n, NULL, 10) : 120;
        list = fopen(getenv("M0_TRAIN_STATES"), "r");
        if (!list) exit(1);
        left = every; /* the boot plays first */
#ifdef __linux__
        signal(SIGALRM, m0_train_stuck);
        alarm(60);
#endif
    }
    m0_train_frames++;
    if (m0_scout_fd() >= 0 && !(m0_train_frames % 64)) {
        static time_t until;
        if (!until) {
            const char *s = getenv("M0_SCOUT_SECS");
            until = time(NULL) + (s ? atoi(s) : 300);
        }
        if (time(NULL) >= until) exit(0);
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
#ifdef __linux__
    alarm(60); /* the next state has as long */
#endif
    char path[4096];
    for (int pass = 0; pass < 2; pass++) {
        while (fgets(path, sizeof path, list)) {
            path[strcspn(path, "\r\n")] = 0;
            FILE *f = fopen(path, "rb");
            if (f) return f;
        }
        if (m0_scout_fd() < 0) break;
        rewind(list); /* a scout starts over, with other buttons */
    }
    if (m0_scout_fd() >= 0) {
        m0_train_over = 1;
        return NULL;
    }
    exit(0); /* every state played: the profile is written on the way out */
}

#endif
