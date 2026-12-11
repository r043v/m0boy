#include "m0boy/machine.h"
#include "neogeo.h"
#include "neogeo_bios_hle.h"
#include "neogeo_rom.h"
#include <stdio.h>
#include <string.h>

static NgRoms roms;
static NgMachine *ng;
static int16_t sound[2 * 2048];
static unsigned sound_frames;

static void collect(void *user, int16_t left, int16_t right) {
    (void)user;
    if (sound_frames == sizeof sound / sizeof *sound / 2) return;
    sound[2 * sound_frames] = left;
    sound[2 * sound_frames + 1] = right;
    sound_frames++;
}

/* the cartridge is a MAME set read by path; the BIOS is simulated, so no BIOS
 * code runs */
static int load_path(const char *path, const char **why) {
    static char error[256];
    if (!ng_cart_load(&roms, path, NULL, NULL, NULL, error, sizeof error)) { *why = error; return 0; }
    const NgBiosVariant *bios = ng_bios_variant("euro");
    if (!(ng = ng_create(&roms)) || !bios || !ng_bios_hle_enable(ng, bios) || !ng_bios_hle_boot(ng)) {
        *why = "no simulated BIOS start for this cartridge";
        return 0;
    }
    ng_scanout(ng, 1);
    ng_pcm(ng, collect, NULL);
    return 1;
}

/* A B C D on the low nibble above the directions, then coin and start */
static uint32_t map_pad(unsigned p) {
    return (p & 0x7f) | m0_map(p, M0_D, 0x80) | m0_map(p, M0_SELECT | M0_L, 0x100) | m0_map(p, M0_START, 0x200);
}

static void run_frame(uint32_t buttons) {
    NgInputs *in = &ng_state(ng)->input;
    in->p1 = (uint8_t)buttons;
    in->coins = !!(buttons & 0x100);
    in->starts = !!(buttons & 0x200);
    sound_frames = 0;
    ng_frame(ng);
}

static M0Picture picture(void) {
    static const uint32_t black[NG_WIDTH * NG_HEIGHT];
    const uint32_t *p = ng ? ng_picture(ng) : NULL;
    return (M0Picture){p ? p : black, NG_WIDTH, NG_HEIGHT, NG_WIDTH};
}

static void audio(int16_t *out, unsigned frames) {
    const unsigned have = sound_frames < frames ? sound_frames : frames;
    memcpy(out, sound, have * 4);
    memset(out + 2 * have, 0, (frames - have) * 4);
}

static const char *const buttons[] = {"up", "down", "left", "right", "a", "b", "c", "d", "coin", "start"};
const M0Machine m0_machine_neogeo = {"neogeo", "Neo Geo", buttons, 10, NG_PCM_RATE,
                                     (unsigned)(NG_FRAME_CYCLES * 1000000000ull / 12000000),
                                     NULL, map_pad, run_frame, picture, audio, load_path};
