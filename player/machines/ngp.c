#include "m0boy/machine.h"
#include "ngp.h"
#include <stdlib.h>
#include <string.h>

static uint32_t pixels[NGP_SCREEN_W * NGP_SCREEN_H];
static uint8_t *image;

static int load(const uint8_t *rom, size_t size, const char **why) {
    free(image);
    if (!size || !(image = malloc(size))) { *why = "empty or too large"; return 0; }
    memcpy(image, rom, size); /* the cartridge is flash: writes land here */
    if (!machine.bios) machine.bios = malloc(NGP_BIOS_BYTES);
    ngp_bios_install();
    if (!ngp_load_rom(image, (uint32_t)size)) { *why = "not a Neo Geo Pocket cartridge"; return 0; }
    ngp_reset();
    return 1;
}

static uint32_t map_pad(unsigned p) {
    return m0_map(p, M0_UP, NGP_BTN_UP) | m0_map(p, M0_DOWN, NGP_BTN_DOWN) | m0_map(p, M0_LEFT, NGP_BTN_LEFT) |
           m0_map(p, M0_RIGHT, NGP_BTN_RIGHT) | m0_map(p, M0_B, NGP_BTN_A) | m0_map(p, M0_A, NGP_BTN_B) |
           m0_map(p, M0_START, NGP_BTN_OPTION);
}

static void run_frame(uint32_t buttons) {
    machine.buttons = (uint8_t)buttons;
    ngp_run_frame();
}

static M0Picture picture(void) {
    const uint16_t *src = ngp_frame();
    for (unsigned i = 0; i < NGP_SCREEN_W * NGP_SCREEN_H; i++) pixels[i] = m0_rgb565(src[i]);
    return (M0Picture){pixels, NGP_SCREEN_W, NGP_SCREEN_H, NGP_SCREEN_W};
}

static void audio(int16_t *out, unsigned frames) {
    unsigned got = ngp_audio(out, frames, 44100);
    if (got < frames) memset(out + 2 * got, 0, (frames - got) * 4);
}

/* the runtime saves into one block: stream it as one */
static void state_io(M0StateIo io, void *ctx, int load) {
    const uint32_t bytes = ngp_state_bytes();
    uint8_t *block = malloc(bytes);
    if (!block) return;
    if (!load) ngp_state_io(block, bytes, 0);
    io(block, bytes, ctx);
    if (load) ngp_state_io(block, bytes, 1);
    free(block);
}

static const char *const buttons[] = {"up", "down", "left", "right", "a", "b", "option"};
const M0Machine m0_machine_ngp = {"ngp", "Neo Geo Pocket", buttons, 7, 44100, 16601000,
                                  load, map_pad, run_frame, picture, audio, NULL, state_io};
