#include "m0boy/machine.h"
#include "pce.h"
#include <stdlib.h>
#include <string.h>

static uint16_t rows[262][512];
static uint32_t pixels[262 * 512];
static uint8_t *image;

static void row(void *host, unsigned line, const uint16_t *src, unsigned width) {
    (void)host;
    if (line < 262 && width <= 512) memcpy(rows[line], src, width * sizeof *src);
}

static int load(const uint8_t *rom, size_t size, const char **why) {
    const size_t header = size & 0x1FFF; /* 512-byte copier header */
    if (header && header != 512) { *why = "not a HuCard image"; return 0; }
    size -= header;
    free(image);
    if (!size || !(image = malloc(size))) { *why = "empty or too large"; return 0; }
    memcpy(image, rom + header, size);
    pce_init(image, (uint32_t)size);
    machine.row = row;
    return 1;
}

static uint32_t map_pad(unsigned p) {
    return m0_map(p, M0_A, PCE_BTN_I) | m0_map(p, M0_B, PCE_BTN_II) | m0_map(p, M0_SELECT, PCE_BTN_SELECT) |
           m0_map(p, M0_START, PCE_BTN_RUN) | m0_map(p, M0_UP, PCE_BTN_UP) | m0_map(p, M0_DOWN, PCE_BTN_DOWN) |
           m0_map(p, M0_LEFT, PCE_BTN_LEFT) | m0_map(p, M0_RIGHT, PCE_BTN_RIGHT);
}

static void run_frame(uint32_t buttons) {
    machine.input = (uint8_t)buttons;
    pce_frame();
}

static M0Picture picture(void) {
    static unsigned w = 256, h = 224;
    if (machine.have_frame) {
        w = machine.vdc.active_width;
        h = machine.vdc.active_height;
        for (unsigned y = 0; y < h && machine.first_active_line + y < 262; y++)
            for (unsigned x = 0; x < w; x++)
                pixels[y * 512 + x] = m0_rgb565(rows[machine.first_active_line + y][x]);
    }
    return (M0Picture){pixels, w, h, 512};
}

static void audio(int16_t *out, unsigned frames) {
    uint8_t stereo[4096];
    if (frames > sizeof stereo / 2) frames = sizeof stereo / 2;
    psg_render_stereo(&machine.psg, stereo, frames, 44100);
    m0_widen_u8(out, stereo, frames, 2);
}

static void state_io(M0StateIo io, void *ctx, int load) { pce_state_io(io, ctx, load); }

static const char *const buttons[] = {"i", "ii", "select", "run", "up", "right", "down", "left"};
const M0Machine m0_machine_pce = {"pce", "PC Engine", buttons, 8, 44100, 16651000,
                                  load, map_pad, run_frame, picture, audio, NULL, state_io};
