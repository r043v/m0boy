#include "m0boy/machine.h"
#include "md_full.h"
#include <stdlib.h>
#include <string.h>

/* the cartridge is loaded at run time (MD_ROM_EXTERNAL) */
const uint8_t *md_rom;
uint32_t md_rom_size;
/* what a recompiled build would supply */
void md_full_step_native(MdFull *m) { md_full_step_interp(m); }

enum { W = 320, H = 240, RATE = 44100 };
extern M0Machine m0_machine_md;
static MdFull *md;
static uint8_t *image;
static uint32_t pixels[W * H];

static int load(const uint8_t *rom, size_t size, const char **why) {
    free(image);
    free(md);
    md = NULL;
    if (size < 0x200 || size > 0x1000000 || !(image = malloc(size)) || !(md = calloc(1, sizeof *md))) {
        *why = "not a Mega Drive cartridge";
        return 0;
    }
    memcpy(image, rom, size);
    md_rom = image;
    md_rom_size = (uint32_t)size;
    md_full_reset(md);
    md->mul_fixed |= MD_SCREEN_240;
    /* 50 Hz: 313 lines of 3420 master clocks at 53.203424 MHz */
    m0_machine_md.frame_ns = md->mul_fixed & MD_PAL ? 20120133 : 16688155;
    return 1;
}

static uint32_t map_pad(unsigned p) {
    return m0_map(p, M0_UP, 1) | m0_map(p, M0_DOWN, 2) | m0_map(p, M0_LEFT, 4) | m0_map(p, M0_RIGHT, 8) |
           m0_map(p, M0_A, 16) | m0_map(p, M0_B, 32) | m0_map(p, M0_C, 64) | m0_map(p, M0_START, 128);
}

static void run_frame(uint32_t buttons) {
    md->pad = (uint8_t)buttons;
    md->screen = pixels;
    md_full_frame(md, 0); /* the interpreter: no recompiled code here */
}

/* 240 rows on a PAL console, where the game may select V30 */
static M0Picture picture(void) { return (M0Picture){pixels, W, md->mul_fixed & MD_PAL ? 240u : 224u, W}; }

static void audio(int16_t *out, unsigned frames) {
    const unsigned got = md_full_audio_read(md, out, frames);
    if (got < frames) memset(out + 2 * got, 0, (frames - got) * 4);
}

static void state_io(M0StateIo io, void *ctx, int load) { md_full_state_io(md, io, ctx, load); }

static const char *const buttons[] = {"up", "down", "left", "right", "a", "b", "c", "start"};
M0Machine m0_machine_md = {"md", "Mega Drive", buttons, 8, RATE, 16688155,
                                 load, map_pad, run_frame, picture, audio, NULL, state_io};
