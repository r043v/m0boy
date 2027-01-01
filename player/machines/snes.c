#include "m0boy/machine.h"
#include "snes.h"
#include "snes_header.h"
#include <stdlib.h>
#include <string.h>

enum { W = 256, H = 224, RATE = 32000 };
static uint32_t pixels[W * H];
static uint8_t *image;

static int load(const uint8_t *rom, size_t size, const char **why) {
    if (size % 1024 == 512) rom += 512, size -= 512; /* a copier header */
    free(image);
    image = NULL;
    if (size < 0x8000 || size > 0x800000 || !(image = malloc(size))) { *why = "not a Super NES cartridge"; return 0; }
    memcpy(image, rom, size);
    const int map = snes_header_map(image, (uint32_t)size);
    snes_init(image, (uint32_t)size, map, snes_header_sram_size(snes_header_byte(image, (uint32_t)size, map, 0x18)),
              snes_header_dsp1(image, (uint32_t)size, map), snes_header_sa1(image, (uint32_t)size, map),
              snes_header_fx(image, (uint32_t)size, map), snes_header_sdd1(image, (uint32_t)size, map));
    return 1;
}

/* the controller report: B Y select start up down left right A X L R, from bit 15 down */
static uint32_t map_pad(unsigned p) {
    return m0_map(p, M0_B, 0x8000) | m0_map(p, M0_C, 0x4000) | m0_map(p, M0_SELECT, 0x2000) |
           m0_map(p, M0_START, 0x1000) | m0_map(p, M0_UP, 0x0800) | m0_map(p, M0_DOWN, 0x0400) |
           m0_map(p, M0_LEFT, 0x0200) | m0_map(p, M0_RIGHT, 0x0100) | m0_map(p, M0_A, 0x0080) | m0_map(p, M0_D, 0x0040) |
           m0_map(p, M0_L, 0x0020) | m0_map(p, M0_R, 0x0010);
}

static void run_frame(uint32_t buttons) {
    snes_set_joypad((uint16_t)buttons);
    snes_frame();
}

static M0Picture picture(void) {
    for (unsigned i = 0; i < W * H; i++) {
        const uint8_t *p = machine.screen + i * 3u;
        pixels[i] = 0xff000000u | (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
    }
    return (M0Picture){pixels, W, H, W};
}

/* the DSP's ring holds interleaved samples; silence once it is empty */
static void audio(int16_t *out, unsigned frames) {
    for (unsigned i = 0; i < 2 * frames; i++) {
        if (machine.dsp.ring_r == (machine.dsp.ring_w & 8191)) { out[i] = 0; continue; }
        out[i] = machine.dsp.ring[machine.dsp.ring_r];
        machine.dsp.ring_r = (machine.dsp.ring_r + 1) & 8191;
    }
}

static unsigned loaded_frame_ns(void) { return machine.pal ? 19997200u : 16639267u; }

static void state_io(M0StateIo io, void *ctx, int load) { snes_state_io(io, ctx, load); }

static const char *const buttons[] = {"-", "-", "-", "-", "r", "l", "x", "a",
                                      "right", "left", "down", "up", "start", "select", "y", "b"};
const M0Machine m0_machine_snes = {"snes", "Super NES", buttons, 16, RATE, 16639267,
                                   load, map_pad, run_frame, picture, audio, NULL, state_io, loaded_frame_ns};
