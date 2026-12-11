#include "m0boy/machine.h"
#include "ws.h"
#include "ws_bizhawk_boot.h" /* the state the boot ROM leaves, without the boot ROM */
#include <stdlib.h>
#include <string.h>

static Ws ws;
static uint8_t *image, *sram;
static uint32_t image_size;
static uint32_t pixels[WS_WIDTH * WS_HEIGHT];
static int16_t sound[2 * 2048];
static unsigned sound_frames;

static uint8_t read_rom(void *ctx, uint32_t offset) { (void)ctx; return offset < image_size ? image[offset] : 0xFF; }

static void audio_sink(void *context, uint8_t speaker, int16_t left, int16_t right) {
    (void)context; (void)speaker; /* the headphone mix */
    if (sound_frames == sizeof sound / sizeof *sound / 2) return;
    sound[2 * sound_frames] = left;
    sound[2 * sound_frames + 1] = right;
    sound_frames++;
}

static void line_sink(void *context, const Ws *w, unsigned line) {
    (void)context;
    if (line >= WS_HEIGHT) return;
    uint16_t row[WS_WIDTH];
    ws_render_line_rgb(w, line, row);
    for (unsigned x = 0; x < WS_WIDTH; x++)
        pixels[line * WS_WIDTH + x] = 0xff000000u | (uint32_t)(((row[x] >> 8) & 15) * 17) << 16 |
                                      (uint32_t)(((row[x] >> 4) & 15) * 17) << 8 | (row[x] & 15) * 17;
}

static int load(const uint8_t *rom, size_t size, const char **why) {
    free(image);
    free(sram);
    sram = NULL;
    if (!size || size > 0x1000000 || !(image = malloc(size))) { *why = "empty or too large"; return 0; }
    memcpy(image, rom, size);
    image_size = (uint32_t)size;
    if (!ws_boot_model(&ws, (WsRom){read_rom, NULL, image_size}, true, NULL)) { *why = "not a WonderSwan cartridge"; return 0; }
    ws_boot_bizhawk(&ws);
    /* a game that probes its battery RAM stops on a blank screen without it */
    if (ws.cart_sram_size && (!(sram = calloc(1, ws.cart_sram_size)) || !ws_attach_sram(&ws, sram, ws.cart_sram_size))) {
        *why = "out of memory for the cartridge RAM";
        return 0;
    }
    ws.audio.sink = audio_sink;
    return 1;
}

/* the arrows are the X pad, as held horizontally */
static uint32_t map_pad(unsigned p) {
    return m0_map(p, M0_UP, 0x010) | m0_map(p, M0_RIGHT, 0x020) | m0_map(p, M0_DOWN, 0x040) |
           m0_map(p, M0_LEFT, 0x080) | m0_map(p, M0_A, 0x004) | m0_map(p, M0_B, 0x008) | m0_map(p, M0_START, 0x002);
}

static void run_frame(uint32_t keys) {
    ws_set_keys(&ws, (uint16_t)keys);
    sound_frames = 0;
    const uint32_t frame = ws.frames;
    while (ws.frames == frame)
        if (ws_step_with_video(&ws, line_sink, NULL) != WS_STEP_OK) break;
}

static M0Picture picture(void) { return (M0Picture){pixels, WS_WIDTH, WS_HEIGHT, WS_WIDTH}; }

static void audio(int16_t *out, unsigned frames) {
    const unsigned have = sound_frames < frames ? sound_frames : frames;
    memcpy(out, sound, have * 4);
    memset(out + 2 * have, 0, (frames - have) * 4);
}

static void state_io(M0StateIo io, void *ctx, int load) { ws_state_io(&ws, io, ctx, load); }

static const char *const buttons[] = {"-", "start", "a", "b", "x1", "x2", "x3", "x4", "y1", "y2", "y3", "y4"};
const M0Machine m0_machine_ws = {"ws", "WonderSwan", buttons, 12, WS_AUDIO_RATE, 13250000,
                                 load, map_pad, run_frame, picture, audio, NULL, state_io};
