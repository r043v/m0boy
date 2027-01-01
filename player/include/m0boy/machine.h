/* One console as the player sees it.  Each machine is linked as a single object
 * whose only global symbol is its descriptor, so runtimes that share names
 * (`machine`, the Z80...) live side by side in one program. */
#ifndef M0BOY_MACHINE_H
#define M0BOY_MACHINE_H
#include <stddef.h>
#include <stdint.h>

/* the host's pad, the bit order of the PC frontend */
enum {
    M0_UP = 1u << 0, M0_DOWN = 1u << 1, M0_LEFT = 1u << 2, M0_RIGHT = 1u << 3,
    M0_A = 1u << 4, M0_B = 1u << 5, M0_C = 1u << 6, M0_START = 1u << 7, M0_SELECT = 1u << 8,
    M0_D = 1u << 9, M0_L = 1u << 10, M0_R = 1u << 11
};

typedef struct {
    const uint32_t *pixels;            /* XRGB8888 */
    unsigned width, height, stride;    /* stride in pixels */
} M0Picture;

typedef void (*M0StateIo)(void *data, uint32_t bytes, void *ctx);

typedef struct M0Machine {
    const char *id, *name;
    const char *const *buttons;        /* names of the console's buttons, bit 0 first */
    unsigned button_count;
    unsigned audio_rate;
    unsigned frame_ns;                 /* duration of one video frame */
    /* The ROM file's bytes; the machine keeps its own copy.  0: refused, with the reason. */
    int (*load)(const uint8_t *rom, size_t size, const char **why);
    uint32_t (*map_pad)(unsigned pad); /* M0_* bits -> the console's bits */
    void (*run_frame)(uint32_t buttons);
    M0Picture (*picture)(void);        /* the last completed frame */
    void (*audio)(int16_t *stereo, unsigned frames); /* the sound of the last frame */
    /* instead of load, for a cartridge that is not one flat file */
    int (*load_path)(const char *path, const char **why);
    /* Streams the machine through io, between two frames: the same blocks in the
     * same order to save (load 0) and to load.  NULL: no save states yet. */
    void (*state_io)(M0StateIo io, void *ctx, int load);
    /* the loaded cartridge's frame duration, when it differs from frame_ns (PAL); NULL: frame_ns */
    unsigned (*loaded_frame_ns)(void);
} M0Machine;

/* M0_* bit -> console bit, for map_pad */
static inline uint32_t m0_map(unsigned pad, unsigned from, uint32_t to) { return pad & from ? to : 0; }

static inline uint32_t m0_rgb565(uint16_t c) {
    uint32_t r = c >> 11, g = (c >> 5) & 63u, b = c & 31u;
    return 0xff000000u | ((r << 3 | r >> 2) << 16) | ((g << 2 | g >> 4) << 8) | (b << 3 | b >> 2);
}

/* unsigned 8-bit samples, `channels` 1 or 2, to signed 16-bit stereo */
static inline void m0_widen_u8(int16_t *out, const uint8_t *in, unsigned frames, unsigned channels) {
    for (unsigned i = 0; i < frames; i++) {
        out[2 * i] = (int16_t)((in[channels * i] - 128) * 256);
        out[2 * i + 1] = (int16_t)((in[channels * i + channels - 1] - 128) * 256);
    }
}

#endif
