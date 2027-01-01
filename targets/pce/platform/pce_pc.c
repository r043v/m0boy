/* PC display, controller and audio for the PCE runtime: the HuCard is
 * embedded in the project (pce_rom), SDL2 supplies the window and the
 * sound.  The run fingerprint follows the host harness's recipe, so a
 * scripted session here prints the harness's run_hash.  Keyboard:
 * arrows, X = I, Z = II, Enter = RUN, Shift = SELECT, Esc quits.
 * --input plays a session script ("<frame> <buttons>", the harness's
 * dialect), --record-input writes one: a line per frame the game
 * receives buttons on, replayable by the harness untouched. */
#include "pce.h"
#include "pce_gen.h"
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
#include "pce_capture.h"
#include "pce_vdc_spirv.h"
static M0VCapture pce_capture;
static int gpu_on, gpu_last;
static unsigned gpu_w, gpu_h;
static uint32_t gpu_pixels[512 * 262];
#endif

#ifdef PCE_EMBEDDED
#include "pce_config.h"
#ifdef M0_ROM_EXTERNAL
#include "m0_rom_ext.h"
#include "pce_rom_id.h"
extern const uint8_t *pce_rom; /* loaded at start-up */
#else
extern const uint8_t pce_rom[];
#endif
#endif

#define AUDIO_RATE 11025u

static uint16_t rows[262][512];
static void on_row(void *host, unsigned line, const uint16_t *pixels, unsigned width) {
    (void)host;
    if (line < 262 && width <= 512)
        memcpy(rows[line], pixels, width * sizeof rows[0][0]);
}

static uint32_t fnv(const void *data, size_t n, uint32_t h) {
    const uint8_t *p = data;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

#ifndef PCE_CD
/* Profile training and scouting: the next of the explorer's snapshots and
 * random buttons. */
static uint8_t pc_train(uint8_t input) {
    if (!m0_training()) return input;
    FILE *f = m0_train_frame();
    if (f) {
        pce_bridge_state_io(m0_train_read, f, 1);
        m0_train_loaded(f); /* closes it */
    } else {
        FILE *out = m0_scout_due();
        if (out) {
            pce_bridge_state_io(m0_train_write, out, 0);
            m0_scout_saved(out);
        }
    }
    /* a b select start right left up down -> I II Select Run Right Left Up Down */
    static const uint8_t bits[8] = { PCE_BTN_I, PCE_BTN_II, PCE_BTN_SELECT, PCE_BTN_RUN,
                                     PCE_BTN_RIGHT, PCE_BTN_LEFT, PCE_BTN_UP, PCE_BTN_DOWN };
    input = 0;
    for (unsigned i = 0; i < 8; i++) if (m0_train_pad & (1u << i)) input |= bits[i];
    return input;
}
#else
static uint8_t pc_train(uint8_t input) { return input; }
#endif

int main(int argc, char **argv) {
#ifdef M0_ROM_EXTERNAL
    m0_romx_args(&argc, argv);
    if (!(pce_rom = m0_romx_load(PCE_ROM_EXPECT_SIZE, PCE_ROM_EXPECT_CRC32, PCE_ROM_NAME))) return 2;
#endif
    unsigned limit = 0;
    const char *ppm = NULL, *input_path = NULL, *record_path = NULL, *video_arg = NULL, *load_path = NULL;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--frames") && i + 1 < argc)
            limit = (unsigned)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--ppm") && i + 1 < argc) ppm = argv[++i];
        else if (!strcmp(argv[i], "--input") && i + 1 < argc) input_path = argv[++i];
        else if (!strcmp(argv[i], "--record-input") && i + 1 < argc) record_path = argv[++i];
        else if (!strcmp(argv[i], "--video") && i + 1 < argc) video_arg = argv[++i];
        /* one of the explorer's snapshots */
        else if (!strcmp(argv[i], "--load-state") && i + 1 < argc) load_path = argv[++i];
        else if (!strcmp(argv[i], "--interp")) pce_native = 0;
        else {
            fprintf(stderr, "usage: pce_pc [--frames N] [--ppm shot.ppm] [--input f] [--record-input f] [--video sdl|vulkan] [--load-state f] [--interp]\n");
            return 2;
        }
    }
    static const char *const pce_pad_names[8] = {
        "i", "ii", "select", "run", "up", "right", "down", "left"};
    if (!limit) { const char *e = getenv("M0_FRAMES"); if (e) limit = (unsigned)strtoul(e, NULL, 10); }
    if (!ppm) ppm = getenv("M0_PPM");
    pc_input_t script = {0};
    if (input_path && !pc_input_load(&script, input_path, pce_pad_names, 8)) return 2;
    FILE *record = NULL;
    if (record_path) {
        record = fopen(record_path, "w");
        if (!record) { perror(record_path); return 2; }
        fprintf(record, "# PCE input recording: <frame> <buttons>\n");
    }
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS | SDL_INIT_TIMER)) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    PcFrontend pc = {0};
    pc.video = video_arg;
    if (!pc_frontend_open(&pc, "m0boy PC Engine", 256, 240)) {
        SDL_Quit();
        return 1;
    }
    /* the sound: the frame's samples queued as 16-bit signed PCM */
    SDL_AudioDeviceID audio = pc_audio_open(AUDIO_RATE);

    pce_init(pce_rom, PCE_ROM_SIZE);
    machine.row = on_row;
    if (load_path) {
#ifndef PCE_CD
        FILE *f = fopen(load_path, "rb");
        if (!f) { perror(load_path); return 2; }
        pce_bridge_state_io(m0_train_read, f, 1);
        fclose(f);
        if (limit) limit += machine.frames; /* --frames counts from the state */
#else
        fprintf(stderr, "pce_pc: no snapshot loading on a CD build\n");
        return 2;
#endif
    }

    int running = 1;
    unsigned carry = 0;
    static int16_t pcm[4096];
    pc.nominal_hz = 7159090.0 / (455.0 * 263.0); /* the HuC6270 frame */
    while (running && (!limit || machine.frames < limit)) {
        pc_frontend_poll(&pc, 1);
        if (pc.quit) break;
        pc_frontend_states(&pc, argv[0], "pce", pce_state_io);
        const uint16_t b = pc_frontend_buttons(&pc);
        machine.input = (uint8_t)((b & PC_UP ? PCE_BTN_UP : 0) |
            (b & PC_DOWN ? PCE_BTN_DOWN : 0) | (b & PC_LEFT ? PCE_BTN_LEFT : 0) |
            (b & PC_RIGHT ? PCE_BTN_RIGHT : 0) | (b & PC_A ? PCE_BTN_I : 0) |
            (b & PC_B ? PCE_BTN_II : 0) | (b & PC_START ? PCE_BTN_RUN : 0) |
            (b & PC_SELECT ? PCE_BTN_SELECT : 0));
        machine.input |= (uint8_t)pc_input_keys(&script, machine.frames);
        pc_record_buttons(record, machine.frames, machine.input, pce_pad_names, 8);
        machine.input = pc_train(machine.input);
        pce_frame();
        if (audio) {
            carry += AUDIO_RATE * 119210u;
            unsigned count = carry / 7159090u;
            carry %= 7159090u;
            if (count > sizeof pcm / sizeof pcm[0] / 2)
                count = sizeof pcm / sizeof pcm[0] / 2;
            uint8_t samples[sizeof pcm / sizeof pcm[0]];
            psg_render_stereo(&machine.psg, samples, count, AUDIO_RATE);
            for (unsigned i = 0; i < count * 2; i++)
                pcm[i] = (int16_t)(((int)samples[i] - 128) * 256);
            pc_audio_queue(audio, pcm, count * 2, AUDIO_RATE);
        }
        /* a training shows one picture in 32: nobody watches it */
        if (machine.have_frame && (!m0_training() || !(machine.frames & 31))) {
            const unsigned w = machine.vdc.active_width, h = machine.vdc.active_height;
#ifdef M0BOY_PC_VULKAN
            if (!gpu_on && pc.vk && w && h && w <= 512 && h <= 262) {
                if (pce_capture_init(&pce_capture, h) &&
                    m0_vk_compositor(pc.vk, pce_vdc_spirv, sizeof pce_vdc_spirv, w, h,
                                     PCE_CAPTURE_MEMORY, PCE_CAPTURE_REG_WORDS)) {
                    gpu_w = w; gpu_h = h;
                    pce_capture_attach(&pce_capture);
                    gpu_on = 1;
                }
            }
            if (gpu_on && (w != gpu_w || h != gpu_h)) {
                pce_capture_detach();
                m0_vc_invalidate(&pce_capture);
                gpu_on = 0;
                gpu_last = 0;
            }
            if (gpu_on) {
                if (pc_frontend_present_gpu(&pc, &pce_capture, w, h)) gpu_last = 1;
                else { m0_vc_invalidate(&pce_capture); gpu_last = 0; }
            } else
#endif
            /* the VDC's own RGB565 rows: the front end widens them as the Vulkan compositor does */
            if (!pc_frontend_present_as(&pc, rows[machine.first_active_line], PC_PIX_RGB565, w, h, 512)) {
                running = 0;
                break;
            }
        }
        /* the scout's picture for the campaign's window */
        if (m0_train_draw()) {
            /* black while the game shows nothing: the campaign still hears from its scout */
            static uint32_t shown[262 * 512];
            unsigned w = machine.vdc.active_width, h = machine.vdc.active_height;
            const int seen = machine.have_frame && w && w <= 512 && h && h <= 262;
            if (!seen) { w = 256; h = 224; }
            for (unsigned y = 0; y < h; y++)
                for (unsigned x = 0; x < w; x++) {
                    const uint16_t c = seen ? rows[machine.first_active_line + y][x] : 0;
                    shown[y * w + x] = 0xff000000u | (uint32_t)(c >> 8 & 0xF8) << 16 |
                                       (uint32_t)(c >> 3 & 0xFC) << 8 | (uint8_t)(c << 3);
                }
            m0_train_screen(w, h, shown);
        }
        if (!m0_training()) pc_frontend_pace(&pc);
    }
    const int saved = !ppm || (machine.have_frame && ({
        FILE *file = fopen(ppm, "wb");
        int ok = file != NULL;
        if (file) {
            fprintf(file, "P6\n%u %u\n255\n", machine.vdc.active_width, machine.vdc.active_height);
#ifdef M0BOY_PC_VULKAN
            if (gpu_last && pc.vk && gpu_w == machine.vdc.active_width && gpu_h == machine.vdc.active_height &&
                m0_vk_read(pc.vk, gpu_pixels)) {
                for (unsigned i = 0; i < gpu_w * gpu_h && ok; i++) {
                    const uint32_t p = gpu_pixels[i];
                    const uint8_t px[3] = {(uint8_t)(p >> 16), (uint8_t)(p >> 8), (uint8_t)p};
                    ok = fwrite(px, 1, 3, file) == 3;
                }
            } else
#endif
            for (unsigned y = 0; y < machine.vdc.active_height && ok; y++)
                for (unsigned x = 0; x < machine.vdc.active_width && ok; x++) {
                    const uint16_t c = rows[machine.first_active_line + y][x];
                    const uint8_t px[3] = {(uint8_t)(c >> 8 & 0xF8),
                                           (uint8_t)(c >> 3 & 0xFC), (uint8_t)(c << 3 & 0xF8)};
                    ok = fwrite(px, 1, 3, file) == 3;
                }
            ok &= fclose(file) == 0;
        }
        ok;
    }));
    uint32_t h = 2166136261u;
    const uint8_t regs[12] = {
        machine.cpu.a, machine.cpu.x, machine.cpu.y, machine.cpu.s, machine.cpu.p,
        (uint8_t)machine.cpu.pc, (uint8_t)(machine.cpu.pc >> 8),
        (uint8_t)machine.cpu.cycles, (uint8_t)(machine.cpu.cycles >> 8),
        (uint8_t)(machine.cpu.cycles >> 16), (uint8_t)(machine.cpu.cycles >> 24),
        (uint8_t)(machine.frames & 0xFFu),
    };
    h = fnv(regs, sizeof regs, h);
    h = fnv(machine.wram, sizeof machine.wram, h);
    h = fnv(machine.vdc.vram, sizeof machine.vdc.vram, h);
    h = fnv(machine.vdc.sat, sizeof machine.vdc.sat, h);
    h = fnv(machine.vce_colors, sizeof machine.vce_colors, h);
    if (machine.have_frame) {
#ifdef M0BOY_PC_VULKAN
        if (gpu_last && pc.vk && gpu_w == machine.vdc.active_width && gpu_h == machine.vdc.active_height &&
            m0_vk_read(pc.vk, gpu_pixels)) {
            for (unsigned y = 0; y < gpu_h; y++)
                for (unsigned x = 0; x < gpu_w; x++) {
                    const uint32_t p = gpu_pixels[y * gpu_w + x];
                    const uint16_t c = (uint16_t)((((p >> 16) & 0xffu) >> 3) << 11 |
                                                  (((p >> 8) & 0xffu) >> 2) << 5 |
                                                  ((p & 0xffu) >> 3));
                    h = fnv(&c, sizeof c, h);
                }
        } else
#endif
        for (unsigned y = 0; y < machine.vdc.active_height; y++)
            h = fnv(rows[machine.first_active_line + y],
                    machine.vdc.active_width * sizeof rows[0][0], h);
    }
    printf("frames=%u pc=%04x run_hash=%08x\n", machine.frames, machine.cpu.pc, h);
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
