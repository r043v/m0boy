#include "m0boy/machine.h"
#include "sg1000.h"
#include <stdlib.h>
#include <string.h>

static uint32_t pixels[SG_WIDTH * SG_HEIGHT];
static uint8_t *image, cart_ram[SG_CART_RAM_SIZE];

/* the runtime runs until the host stops it: stop it at each frame's end */
static void end_frame(void *host) {
    (void)host;
    machine.stop = 1;
}

/* the runtime only asks for lines when a row sink exists; the picture is drawn
 * in line(), which then declines, so the sink is never fed */
static uint16_t unused_row[SG_WIDTH + 32];
static void no_row(void *host, unsigned y, uint16_t *p) { (void)host; (void)y; (void)p; }

static int line(void *host, unsigned y) {
    (void)host;
    if (y < SG_HEIGHT) {
        uint8_t index[SG_WIDTH];
        sg1000_render_line(y, index);
        for (unsigned x = 0; x < SG_WIDTH; x++) pixels[y * SG_WIDTH + x] = 0xff000000u | sg1000_palette[index[x] & 15];
    }
    return 0;
}

static int load(const uint8_t *rom, size_t size, const char **why) {
    free(image);
    if (!size || !(image = malloc(size))) { *why = "empty or too large"; return 0; }
    memcpy(image, rom, size);
    memset(cart_ram, 0, sizeof cart_ram);
    sg1000_init(image, size, cart_ram);
    machine.draw_line = line;
    machine.row = no_row;
    machine.row_out = unused_row;
    machine.frame = end_frame;
    return 1;
}

static uint32_t map_pad(unsigned p) {
    return m0_map(p, M0_UP, 1) | m0_map(p, M0_DOWN, 2) | m0_map(p, M0_LEFT, 4) | m0_map(p, M0_RIGHT, 8) |
           m0_map(p, M0_B, 16) | m0_map(p, M0_A, 32) | m0_map(p, M0_START, 64);
}

static void run_frame(uint32_t buttons) {
    sg1000_buttons(0, (uint8_t)(buttons & 63));
    sg1000_pause((buttons & 64) != 0);
    machine.stop = 0;
    sg1000_run();
}

static M0Picture picture(void) { return (M0Picture){pixels, SG_WIDTH, SG_HEIGHT, SG_WIDTH}; }

static void audio(int16_t *out, unsigned frames) {
    uint8_t mono[2048];
    if (frames > sizeof mono) frames = sizeof mono;
    sg1000_audio_rate(44100);
    sg1000_audio_catchup();
    sg1000_audio_render(mono, frames);
    m0_widen_u8(out, mono, frames, 1);
}

static const char *const buttons[] = {"up", "down", "left", "right", "1", "2", "pause"};
#if SG_MSX /* the same board and video chip, with the MSX's own sound and cartridge */
const M0Machine m0_machine_msx = {"msx", "MSX", buttons, 7,
#else
const M0Machine m0_machine_sg1000 = {"sg1000", "SG-1000", buttons, 7,
#endif
                                     44100, 16688000,
                                     load, map_pad, run_frame, picture, audio, NULL, sg_state_io};
