/* PC display, controller and audio for the Neo Geo Pocket runtime: the
 * cartridge is embedded in the project (ngp_rom_data), SDL2 supplies the
 * window and the sound.  The run fingerprint follows the host harness's
 * recipe, so a scripted session here prints the harness's run_hash.
 * Keyboard: arrows, X = A, Z = B, Enter = Option, Esc quits.
 * --input plays a session script ("<frame> <buttons>", the harness's
 * dialect), --record-input writes one. */
#include "ngp.h"
#include "ngp_hash.h"
#include "m0_train.h"
#include "pc_frontend.h"
#include "pc_input.h"
#include <SDL.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef M0BOY_PC_VULKAN
#include "m0_vk.h"
#include "ngp_capture.h"
#include "ngp_k2ge_spirv.h"
static M0VCapture ngp_capture;
static int ngp_gpu_on, ngp_gpu_last;
static uint32_t ngp_gpu_pixels[NGP_SCREEN_W * NGP_SCREEN_H];
#endif

#ifdef NGP_EMBEDDED
#ifdef M0_ROM_EXTERNAL
#include "m0_rom_ext.h"
#include "ngp_rom_id.h"
extern const uint8_t *ngp_rom_data; /* loaded at start-up */
#else
extern const uint8_t ngp_rom_data[];
#endif
extern const unsigned ngp_rom_size;
#endif

#define AUDIO_RATE 44100u

/* the flash saves: <program>.ngpflash beside the executable (or --ram-out/
 * --ram-in), the same file shape as the desktop harness writes */
static void pc_put(void *ctx, const void *data, uint32_t n) { fwrite(data, 1, n, (FILE *)ctx); }
static int pc_get(void *ctx, void *data, uint32_t n) { return fread(data, 1, n, (FILE *)ctx) == n; }

static int pc_flash_write(const char *path) {
    FILE *f = fopen(path, "wb");
    if (!f) { fprintf(stderr, "flash save %s\n", path); return 0; }
    const uint32_t bytes = ngp_flash_bytes();
    int ok = fwrite(&bytes, 4, 1, f) == 1;
    ngp_flash_io(f, pc_put, NULL);
    ok &= fclose(f) == 0;
    return ok;
}

static void pc_flash_load(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return;
    uint32_t bytes = 0;
    if (fread(&bytes, 4, 1, f) == 1 && bytes == ngp_flash_bytes()) ngp_flash_io(f, NULL, pc_get);
    fclose(f);
}

/* The runtime saves into one block: stream it as one (the player's format). */
static void pc_ngp_state(PcBlockIo io, void *ctx, int load) {
    const uint32_t bytes = ngp_state_bytes();
    uint8_t *block = malloc(bytes);
    if (!block) return;
    if (!load) ngp_state_io(block, bytes, 0);
    io(block, bytes, ctx);
    if (load) ngp_state_io(block, bytes, 1);
    free(block);
}

/* A profile training: the next of the explorer's snapshots, and the buttons. */
static void pc_train(void) {
    FILE *f = m0_train_frame();
    if (f) {
        const uint32_t n = ngp_state_bytes();
        void *state = malloc(n);
        if (state && fread(state, 1, n, f) == n) ngp_state_io(state, n, 1);
        free(state);
        m0_train_loaded(f); /* closes it */
    }
    const uint8_t t = m0_train_pad;
    machine.buttons = (uint8_t)((t & 1 ? NGP_BTN_A : 0) | (t & 2 ? NGP_BTN_B : 0) |
        (t & 8 ? NGP_BTN_OPTION : 0) | (t & 16 ? NGP_BTN_RIGHT : 0) | (t & 32 ? NGP_BTN_LEFT : 0) |
        (t & 64 ? NGP_BTN_UP : 0) | (t & 128 ? NGP_BTN_DOWN : 0));
}

int main(int argc, char **argv) {
#ifdef M0_ROM_EXTERNAL
    m0_romx_args(&argc, argv);
    if (!(ngp_rom_data = m0_romx_load(NGP_ROM_EXPECT_SIZE, NGP_ROM_EXPECT_CRC32, NGP_ROM_NAME))) return 2;
#endif
    unsigned limit = 0;
    const char *ppm = NULL, *input_path = NULL, *record_path = NULL, *ram_out = NULL, *ram_in = NULL;
    const char *video_arg = NULL;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--frames") && i + 1 < argc)
            limit = (unsigned)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--ppm") && i + 1 < argc) ppm = argv[++i];
        else if (!strcmp(argv[i], "--input") && i + 1 < argc) input_path = argv[++i];
        else if (!strcmp(argv[i], "--record-input") && i + 1 < argc) record_path = argv[++i];
        else if (!strcmp(argv[i], "--ram-out") && i + 1 < argc) ram_out = argv[++i];
        else if (!strcmp(argv[i], "--ram-in") && i + 1 < argc) ram_in = argv[++i];
        else if (!strcmp(argv[i], "--video") && i + 1 < argc) video_arg = argv[++i];
        else {
            fprintf(stderr, "usage: ngp_pc [--frames N] [--ppm shot.ppm] [--input f] [--record-input f] [--video sdl|vulkan]\n");
            return 2;
        }
    }
    if (!limit) { const char *e = getenv("M0_FRAMES"); if (e) limit = (unsigned)strtoul(e, NULL, 10); }
    if (!ppm) ppm = getenv("M0_PPM");
    static const char *const ngp_pad_names[7] = {
        "up", "down", "left", "right", "a", "b", "option"};
    pc_input_t script = {0};
    if (input_path && !pc_input_load(&script, input_path, ngp_pad_names, 7)) return 2;
    FILE *record = NULL;
    if (record_path) {
        record = fopen(record_path, "w");
        if (!record) { perror(record_path); return 2; }
        fprintf(record, "# NGP input recording: <frame> <buttons>\n");
    }
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS | SDL_INIT_TIMER)) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    PcFrontend pc = {0};
    pc.video = video_arg;
    if (!pc_frontend_open(&pc, "m0boy Neo Geo Pocket", NGP_SCREEN_W, NGP_SCREEN_H)) {
        SDL_Quit();
        return 1;
    }
    SDL_AudioSpec want, have;
    memset(&want, 0, sizeof want);
    want.freq = AUDIO_RATE;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 1024;
    SDL_AudioDeviceID audio = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (audio) SDL_PauseAudioDevice(audio, 0);

    {
        uint8_t *rom = malloc(ngp_rom_size);
        memcpy(rom, ngp_rom_data, ngp_rom_size); /* the flash writes land here */
        machine.bios = malloc(NGP_BIOS_BYTES);
        ngp_bios_install();
        ngp_load_rom(rom, ngp_rom_size);
        ngp_reset();
    }
    {
        char default_flash[1024];
        const char *b = strrchr(argv[0], '/');
        snprintf(default_flash, sizeof default_flash, "%s.ngpflash", b ? b + 1 : argv[0]);
        if (ram_in) pc_flash_load(ram_in);
        else pc_flash_load(default_flash);
    }
#ifdef M0BOY_PC_VULKAN
    if (pc.vk && ngp_capture_init(&ngp_capture) &&
        m0_vk_compositor(pc.vk, ngp_k2ge_spirv, sizeof ngp_k2ge_spirv, NGP_SCREEN_W, NGP_SCREEN_H,
                         NGP_CAPTURE_MEMORY, NGP_CAPTURE_REG_WORDS)) {
        ngp_capture_attach(&ngp_capture);
        ngp_gpu_on = 1;
    }
#endif

    int running = 1;
    static int16_t pcm[44100 / 50 * 4];
    static uint32_t pixels[NGP_SCREEN_H * NGP_SCREEN_W];
    /* the frame is rgb565: 5-bit red and blue, 6-bit green */
    static uint32_t lut_r[32], lut_g[64], lut_b[32];
    if (!lut_b[31]) {
        for (unsigned i = 0; i < 32; i++) {
            lut_r[i] = 0xff000000u | (i * 255u / 31u) << 16;
            lut_b[i] = i * 255u / 31u;
        }
        for (unsigned i = 0; i < 64; i++) lut_g[i] = (i * 255u / 63u) << 8;
    }
    pc.nominal_hz = 6144000.0 / (515.0 * 198.0);
    uint64_t deadline = SDL_GetTicks64();
    while (running && (!limit || machine.frames < limit)) {
        pc_frontend_poll(&pc, 1);
        if (pc.quit) break;
        pc_frontend_states(&pc, argv[0], "ngp", pc_ngp_state);
        const uint16_t b = pc_frontend_buttons(&pc);
        machine.buttons = (uint8_t)((b & PC_UP ? NGP_BTN_UP : 0) |
            (b & PC_DOWN ? NGP_BTN_DOWN : 0) | (b & PC_LEFT ? NGP_BTN_LEFT : 0) |
            (b & PC_RIGHT ? NGP_BTN_RIGHT : 0) | (b & PC_B ? NGP_BTN_A : 0) |
            (b & PC_A ? NGP_BTN_B : 0) | (b & PC_START ? NGP_BTN_OPTION : 0));
        machine.buttons |= (uint8_t)pc_input_keys(&script, machine.frames);
        if (record) pc_record_buttons(record, machine.frames, machine.buttons, ngp_pad_names, 7);
        if (m0_training()) pc_train();
        ngp_run_frame();
        if (audio) {
            unsigned count = ngp_audio(pcm, sizeof pcm / sizeof pcm[0] / 2, AUDIO_RATE);
            SDL_QueueAudio(audio, pcm, count * 2 * sizeof pcm[0]);
        }
        /* a training shows one picture in 32: nobody watches it */
#ifdef M0BOY_PC_VULKAN
        if (ngp_gpu_on) {
            if (!m0_training() || !(machine.frames & 31)) {
                if (pc_frontend_present_gpu(&pc, &ngp_capture, NGP_SCREEN_W, NGP_SCREEN_H)) ngp_gpu_last = 1;
                else { m0_vc_invalidate(&ngp_capture); ngp_gpu_last = 0; }
            } else {
                m0_vc_reset(&ngp_capture);
            }
        } else
#endif
        if (!m0_training() || !(machine.frames & 31)) {
            const uint16_t *src = ngp_frame();
            for (unsigned i = 0; i < NGP_SCREEN_W * NGP_SCREEN_H; i++) {
                const uint16_t c = src[i];
                pixels[i] = lut_r[c >> 11] | lut_g[(c >> 5) & 63u] | lut_b[c & 31u];
            }
            if (!pc_frontend_present(&pc, pixels, NGP_SCREEN_W, NGP_SCREEN_H, NGP_SCREEN_W)) {
                running = 0;
                break;
            }
        }
        if (m0_training() || pc.fast) { /* as fast as it goes */
            deadline = SDL_GetTicks64();
            continue;
        }
        deadline += 1000u / 60u; /* ~60.2 Hz: 198 lines of 515 ticks at 6.144 MHz */
        uint64_t now = SDL_GetTicks64();
        if (deadline > now) pc_frontend_sleep(&pc, (uint32_t)(deadline - now));
        else if (now - deadline > 100u) deadline = now;
    }
    const int saved = !ppm || ({
        FILE *file = fopen(ppm, "wb");
        int ok = file != NULL;
        if (file) {
            fprintf(file, "P6\n%u %u\n255\n", NGP_SCREEN_W, NGP_SCREEN_H);
#ifdef M0BOY_PC_VULKAN
            if (ngp_gpu_last && pc.vk && m0_vk_read(pc.vk, ngp_gpu_pixels)) {
                for (unsigned i = 0; i < NGP_SCREEN_W * NGP_SCREEN_H && ok; i++) {
                    const uint32_t p = ngp_gpu_pixels[i];
                    const uint8_t px[3] = {(uint8_t)(p >> 16), (uint8_t)(p >> 8), (uint8_t)p};
                    ok = fwrite(px, 1, 3, file) == 3;
                }
            } else
#endif
            {
            const uint16_t *src = ngp_frame();
            for (unsigned i = 0; i < NGP_SCREEN_W * NGP_SCREEN_H && ok; i++) {
                const uint16_t c = src[i];
                const uint8_t px[3] = {
                    (uint8_t)(((c >> 11) & 0x1F) * 255 / 31),
                    (uint8_t)(((c >> 5) & 0x3F) * 255 / 63),
                    (uint8_t)((c & 0x1F) * 255 / 31)};
                ok = fwrite(px, 1, 3, file) == 3;
            }
            }
            ok &= fclose(file) == 0;
        }
        ok;
    });
    {
        char default_flash[1024];
        const char *b = strrchr(argv[0], '/');
        snprintf(default_flash, sizeof default_flash, "%s.ngpflash", b ? b + 1 : argv[0]);
        if (ram_out) { if (!pc_flash_write(ram_out)) return 1; }
        else if (!pc_flash_write(default_flash)) return 1;
    }
#ifdef M0BOY_PC_VULKAN
    if (ngp_gpu_last && pc.vk && m0_vk_read(pc.vk, ngp_gpu_pixels)) {
        static uint16_t back[NGP_SCREEN_W * NGP_SCREEN_H];
        for (unsigned i = 0; i < NGP_SCREEN_W * NGP_SCREEN_H; i++) {
            const uint32_t p = ngp_gpu_pixels[i];
            const unsigned r8 = (p >> 16) & 255u, g8 = (p >> 8) & 255u, b8 = p & 255u;
            unsigned r5 = 0, g6 = 0, b5 = 0;
            while (r5 < 31 && (r5 + 1) * 255u / 31u <= r8) r5++;
            while (g6 < 63 && (g6 + 1) * 255u / 63u <= g8) g6++;
            while (b5 < 31 && (b5 + 1) * 255u / 31u <= b8) b5++;
            back[i] = (uint16_t)((r5 << 11) | (g6 << 5) | b5);
        }
        printf("frames=%u pc=%06x run_hash=%08x\n", machine.frames, machine.cpu.pc,
               ngp_run_hash(back));
    } else
#endif
    printf("frames=%u pc=%06x run_hash=%08x\n", machine.frames, machine.cpu.pc,
           ngp_run_hash(ngp_frame()));
    if (record) {
        if (fflush(record) | pc_record_close(record))
            perror(record_path);
        else
            fprintf(stderr, "recording: %s (%u frames)\n", record_path, machine.frames);
    }
    if (audio) SDL_CloseAudioDevice(audio);
    pc_frontend_close(&pc);
    SDL_Quit();
    return !saved;
}
