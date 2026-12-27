/* Game Gear and Master System: one runtime, two descriptors. */
#include "m0boy/machine.h"
#include "gg.h"
#include <stdlib.h>
#include <string.h>

static uint32_t pixels[256 * 240];
static unsigned width, height, top;
static uint8_t *image, cart_ram[GG_CART_RAM_SIZE];

/* the runtime runs until the host stops it: stop it at each frame's end */
static void end_frame(void *host) {
    (void)host;
    machine.stop = 1;
}

/* the runtime only asks for lines when a row sink exists; the picture is drawn
 * in line(), which then declines, so the sink is never fed */
static uint16_t unused_row[GG_ROW_STRIDE];
static void no_row(void *host, unsigned y, uint16_t *p) { (void)host; (void)y; (void)p; }

static int line(void *host, unsigned y) {
    (void)host;
    top = GG_WIN_TOP; /* the extended heights (224, 240) move the window */
    height = GG_WIN_LINES;
    if (y - top >= height) return 0;
    uint32_t *out = pixels + (y - top) * 256;
    if (machine.sms) {
        uint8_t index[256];
        gg_render_indices(y, index);
        for (unsigned x = 0; x < 256; x++) out[x] = m0_rgb565(machine.pal[index[x] & 31]);
    } else {
        uint16_t row[GG_ROW_STRIDE];
        gg_render_line(y, row + GG_ROW_PAD);
        for (unsigned x = 0; x < GG_WIDTH; x++) out[x] = m0_rgb565(row[GG_ROW_PAD + x]);
    }
    return 0;
}

static int load_system(const uint8_t *rom, size_t size, const char **why, int sms) {
    const size_t header = (size & 0x3FFF) == 512 ? 512 : 0;
    size -= header;
    const size_t padded = (size + 0x3FFF) & ~(size_t)0x3FFF;
    free(image);
    if (!size || !(image = malloc(padded))) { *why = "empty or too large"; return 0; }
    memset(image, 0xFF, padded);
    memcpy(image, rom + header, size);
    memset(cart_ram, 0, sizeof cart_ram);
    gg_init_system(image, size, cart_ram, sms);
    machine.draw_line = line;
    machine.row = no_row;
    machine.row_out = unused_row;
    machine.frame = end_frame;
    width = sms ? 256 : GG_WIDTH;
    height = sms ? 192 : GG_HEIGHT;
    top = sms ? 0 : 24;
    return 1;
}
static int load_gg(const uint8_t *r, size_t n, const char **why) { return load_system(r, n, why, 0); }
static int load_sms(const uint8_t *r, size_t n, const char **why) { return load_system(r, n, why, 1); }

static uint32_t map_gg(unsigned p) {
    return m0_map(p, M0_UP, GG_UP) | m0_map(p, M0_DOWN, GG_DOWN) | m0_map(p, M0_LEFT, GG_LEFT_KEY) |
           m0_map(p, M0_RIGHT, GG_RIGHT_KEY) | m0_map(p, M0_B, GG_B1) | m0_map(p, M0_A, GG_B2) |
           m0_map(p, M0_START, GG_START);
}
static uint32_t map_sms(unsigned p) {
    return (map_gg(p) & ~(uint32_t)GG_START) | m0_map(p, M0_START, GG_PAUSE);
}

static void run_frame(uint32_t buttons) {
    gg_buttons((uint8_t)buttons);
    machine.stop = 0;
    gg_run();
}

static M0Picture picture(void) { return (M0Picture){pixels, width, height, 256}; }

static void audio(int16_t *out, unsigned frames) {
    uint8_t mono[2048];
    if (frames > sizeof mono) frames = sizeof mono;
    gg_audio_rate(44100);
    gg_audio_catchup();
    gg_audio_render(mono, frames);
    m0_widen_u8(out, mono, frames, 1);
}

static const char *const buttons[] = {"up", "down", "left", "right", "1", "2", "start", "pause"};
const M0Machine m0_machine_gg = {"gg", "Game Gear", buttons, 8, 44100, 16688000,
                                 load_gg, map_gg, run_frame, picture, audio, NULL, gg_state_io};
const M0Machine m0_machine_sms = {"sms", "Master System", buttons, 8, 44100, 16688000,
                                  load_sms, map_sms, run_frame, picture, audio, NULL, gg_state_io};
