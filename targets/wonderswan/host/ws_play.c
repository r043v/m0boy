#include "ws.h"
#include "ws_bizhawk_boot.h"
#include "pc_frontend.h"
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint8_t *bytes; } Rom;
static uint8_t read_rom(void *ctx, uint32_t offset) { return ((Rom *)ctx)->bytes[offset]; }

// One video frame is 159 lines of 256 clocks at 3.072 MHz, and the audio chip
// produces one sample every 128 clocks: 318 stereo sample pairs per frame.
#define AUDIO_FRAME_PAIRS (WS_AUDIO_RATE * 40704 / 3072000)

// Samples accumulate here per frame and are queued on the common audio device once per presented frame.
static int16_t audio_buffer[AUDIO_FRAME_PAIRS * 4];
static unsigned audio_pairs;

static void audio_sink(void *context, uint8_t speaker, int16_t left, int16_t right)
{
    (void)context; (void)speaker;   // the watch plays the headphone mix, not the mono speaker
    if (audio_pairs < sizeof audio_buffer / sizeof audio_buffer[0] / 2) {
        audio_buffer[2 * audio_pairs] = left;
        audio_buffer[2 * audio_pairs + 1] = right;
        ++audio_pairs;
    }
}

// The frame buffer is filled line by line, at line entry — the BizHawk sampling point of
// the bizhawk-timing replay, so the window shows exactly the movie's aligned frame.
static uint32_t framebuffer[WS_HEIGHT][WS_WIDTH];

static void capture_line(void *context, const Ws *ws, unsigned line)
{
    (void)context;
    uint16_t row[WS_WIDTH];
    ws_render_line_rgb(ws, line, row);
    for (unsigned x = 0; x < WS_WIDTH; ++x)
        framebuffer[line][x] = 0xff000000u | (((row[x] >> 8) & 15) * 17u) << 16 |
                               (((row[x] >> 4) & 15) * 17u) << 8 | ((row[x] & 15) * 17u);
}

int main(int argc, char **argv)
{
    if (argc != 3) { fprintf(stderr, "usage: ws_play ROM keys.txt\n"); return 2; }
    FILE *rom_file = fopen(argv[1], "rb"), *keys_file = fopen(argv[2], "r");
    if (!rom_file || !keys_file) { perror("open"); return 2; }
    fseek(rom_file, 0, SEEK_END); long size = ftell(rom_file); rewind(rom_file);
    Rom rom = {malloc((size_t)size)};
    if (!rom.bytes || fread(rom.bytes, 1, (size_t)size, rom_file) != (size_t)size) return 2;
    fclose(rom_file);
    Ws ws;
    if (!ws_boot_model(&ws, (WsRom){read_rom, &rom, (uint32_t)size}, true, NULL)) return 2;
    ws.bizhawk_timing = true;
    ws.line = WS_HEIGHT + 1;
    memcpy(ws.ram + 0x75ac, "A_C1n_c1", 8);
    ws_boot_bizhawk(&ws);
    // Battery SRAM must back the cartridge's SRAM window: a game whose boot probes it
    // (Rockman & Forte) parks at FFFF:FEFF with a blank LCD when reads answer FF forever.
    uint8_t *sram = NULL;
    if (ws.cart_sram_size) {
        sram = calloc(1, ws.cart_sram_size);
        if (!sram || !ws_attach_sram(&ws, sram, ws.cart_sram_size)) {
            fprintf(stderr, "Could not allocate %u KiB of cartridge SRAM\n", ws.cart_sram_size / 1024);
            return 2;
        }
    }
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_TIMER) != 0) { fprintf(stderr, "%s\n", SDL_GetError()); return 2; }
    PcFrontend pc = {0};
    if (!pc_frontend_open(&pc, "m0boy WonderSwan TAS", WS_WIDTH, WS_HEIGHT)) { SDL_Quit(); return 2; }
    pc.nominal_hz = 3072000.0 / 40704.0; /* 75.47 Hz */
    const SDL_AudioDeviceID audio_device = pc_audio_open(WS_AUDIO_RATE);
    if (audio_device) ws.audio.sink = audio_sink;
    unsigned frame = 0, keys = 0;
    // Why the replay stopped (movie over, rejected input, core stop): the window keeps
    // rendering and stays responsive, the reason shows in the title and on stderr.
    const char *stopped = NULL;
    for (;;) {
        pc_frontend_poll(&pc, 1);
        if (pc.quit)
            break;
        if (!stopped) {
            if (fscanf(keys_file, "%x", &keys) != 1) {
                stopped = "movie over";
            } else if (keys & ~0xffeu) {
                // Not a ws_set_keys mask: most likely raw BizHawk buttons, not the host keys file.
                fprintf(stderr, "Invalid input 0x%0*x at frame %u (expected a 3-hex-digit ws_host keys file)\n",
                    keys > 0xfff ? 8 : 3, keys, frame + 1);
                stopped = "bad input";
            } else {
                ws_set_keys(&ws, keys);
            }
        }
        if (!stopped) {
            while (ws.frames == frame) {
                WsStep step = ws_step_with_video(&ws, capture_line, NULL);
                if (step != WS_STEP_OK) {
                    stopped = step == WS_STEP_HALTED ? "halted" : "unsupported opcode";
                    fprintf(stderr, "Replay stopped at frame %u: %s at %04X:%04X\n",
                        frame + 1, stopped, ws.cs, ws.ip);
                    break;
                }
            }
            if (!stopped)
                ++frame;
        }
        if (stopped)
            snprintf(pc.title, sizeof pc.title, "m0boy WonderSwan TAS — frame %u — %s", frame, stopped);
        else
            snprintf(pc.title, sizeof pc.title, "m0boy WonderSwan TAS — frame %u", frame);
        pc_audio_queue(audio_device, audio_buffer, audio_pairs * 2, WS_AUDIO_RATE);
        audio_pairs = 0;
        if (!pc_frontend_present(&pc, &framebuffer[0][0], WS_WIDTH, WS_HEIGHT, WS_WIDTH))
            break;
        pc_frontend_pace(&pc);
    }
    if (audio_device) SDL_CloseAudioDevice(audio_device);
    pc_frontend_close(&pc);
    SDL_Quit(); fclose(keys_file); free(sram); free(rom.bytes); return 0;
}
