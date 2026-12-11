#include "m0boy/machine.h"
#include "nes.h"
#include <stdlib.h>
#include <string.h>

static uint32_t pixels[240 * 256];
static uint8_t *image;

static void row(void *host, unsigned line, const uint16_t *src) {
    (void)host;
    if (line < 240)
        for (unsigned x = 0; x < 256; x++) pixels[line * 256 + x] = m0_rgb565(src[x + machine.ppu.x]);
}

static int load(const uint8_t *rom, size_t size, const char **why) {
    if (size < 16 || memcmp(rom, "NES\x1a", 4)) { *why = "not an iNES file"; return 0; }
    const unsigned mapper = (rom[6] >> 4) | (rom[7] & 0xF0);
    const size_t trainer = rom[6] & 4 ? 512 : 0, prg = rom[4] * 16384u, chr = rom[5] * 8192u;
    if (mapper != 0 && mapper != 2) { *why = "only mappers 0 (NROM) and 2 (UxROM) so far"; return 0; }
    if (!prg || 16 + trainer + prg + chr > size) { *why = "truncated iNES file"; return 0; }
    free(image);
    if (!(image = malloc(prg + chr))) { *why = "out of memory"; return 0; }
    memcpy(image, rom + 16 + trainer, prg + chr);
    nes_init(image, (uint32_t)prg, chr ? image + prg : 0, (uint32_t)chr, rom[6] & 1);
    machine.row = row;
    return 1;
}

static uint32_t map_pad(unsigned p) {
    return m0_map(p, M0_A, 1) | m0_map(p, M0_B, 2) | m0_map(p, M0_SELECT, 4) | m0_map(p, M0_START, 8) |
           m0_map(p, M0_UP, 16) | m0_map(p, M0_DOWN, 32) | m0_map(p, M0_LEFT, 64) | m0_map(p, M0_RIGHT, 128);
}

static void run_frame(uint32_t buttons) {
    machine.input = (uint8_t)buttons;
    nes_frame();
}

static M0Picture picture(void) { return (M0Picture){pixels, 256, 240, 256}; }

static void audio(int16_t *out, unsigned frames) {
    uint8_t mono[2048];
    if (frames > sizeof mono) frames = sizeof mono;
    nes_audio(mono, frames, 44100);
    m0_widen_u8(out, mono, frames, 1);
}

static const char *const buttons[] = {"a", "b", "select", "start", "up", "down", "left", "right"};
const M0Machine m0_machine_nes = {"nes", "NES", buttons, 8, 44100, 16639267,
                                  load, map_pad, run_frame, picture, audio, NULL, nes_state_io};
