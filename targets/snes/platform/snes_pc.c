/* PC display, controller and audio for the SNES runtime: the cartridge is
 * embedded in the project (snes_rom), SDL2 supplies the window and the
 * sound.  The window plays at the source's native 256x224; the audio is
 * the S-DSP's own 32000 Hz stereo.  The run fingerprint follows the
 * harness's recipe (snes_hash.h), so a scripted session here prints the
 * harness's run_hash.  Keyboard: arrows, Z = B, X = A, A = Y, S = X,
 * Q/E = L/R, Enter = Start, Shift = Select, Esc quits; the gamepad maps
 * its A/B/X/Y and the shoulders the same way.  --input plays a session
 * script ("<frame> <buttons>", the harness's dialect), --record-input
 * writes one, replayable by the harness untouched. */
#include "pc_frontend.h"
#include "pc_input.h"
#include "snes.h"
#include "snes_hash.h"
#include "snes_gen.h"
#include "snes_firmware.h"
#include "m0_desync.h"
#include "m0_train.h"
#include <SDL.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef M0BOY_PC_VULKAN
#include "m0_vk.h"
#include "snes_capture.h"
#include "snes_ppu_spirv.h"
static M0VCapture snes_capture;
static int snes_gpu_on, snes_gpu_last;
#endif

#ifdef SNES_EMBEDDED
#include "snes_config.h"
#ifdef M0_ROM_EXTERNAL
#include "m0_rom_ext.h"
#include "snes_rom_id.h"
extern const uint8_t *snes_rom; /* loaded at start-up */
#else
extern const uint8_t snes_rom[];
#endif
#endif

#define AUDIO_RATE 32000u

/* the shared frontend's bits to the controller report's BYsS UDLR AXLR */
static uint16_t snes_report(uint16_t b) {
    return (uint16_t)((b & PC_B ? 0x8000u : 0) |      /* B */
                      (b & PC_C ? 0x4000u : 0) |      /* Y */
                      (b & PC_SELECT ? 0x2000u : 0) | /* select */
                      (b & PC_START ? 0x1000u : 0) |  /* start */
                      (b & PC_UP ? 0x0800u : 0) |
                      (b & PC_DOWN ? 0x0400u : 0) |
                      (b & PC_LEFT ? 0x0200u : 0) |
                      (b & PC_RIGHT ? 0x0100u : 0) |
                      (b & PC_A ? 0x0080u : 0) |      /* A */
                      (b & PC_D ? 0x0040u : 0) |      /* X */
                      (b & PC_L ? 0x0020u : 0) |
                      (b & PC_R ? 0x0010u : 0));
}

static const char *const snes_pad_names[12] = {
    "b", "y", "select", "start", "up", "down", "left", "right", "a", "x", "l", "r"
};

/* the sound reference (DEEPEEL_REF_PIPE, m0_desync.h): one DRP1 record per
 * frame, the same blocks as the harness (snes_host.c), so a played session
 * compares with a capture by `deepeel desync audible` */
#define TRACE_BLOCK 16384
static uint8_t trace_audio[TRACE_BLOCK], trace_events[TRACE_BLOCK];
static uint32_t audio_fill, events_fill, trace_lost;
static int trace_on;

static void trace_append(uint8_t *block, uint32_t *fill, const void *data, unsigned n) {
    if (*fill + n > TRACE_BLOCK) { ++trace_lost; return; }
    memcpy(block + *fill, data, n);
    *fill += n;
}

#ifdef SNES_TRACE /* the sinks only exist in such a build; without it the capture holds the audio alone */
static void trace_dsp_write(void *ctx, uint8_t reg, uint8_t value) {
    (void)ctx;
    uint8_t e[16] = {0};
    e[4] = 4u;              /* kind 4 = a register write; the register rides the argument half */
    e[6] = reg;
    e[12] = value;
    trace_append(trace_events, &events_fill, e, sizeof e);
}
#endif

static void trace_frame(const int16_t *pcm, unsigned slots) {
    if (!trace_on) return;
    if (slots) trace_append(trace_audio, &audio_fill, pcm, slots * (unsigned)sizeof *pcm);
    const m0_block blocks[] = {
        {"audio", trace_audio, audio_fill},
        {"events", trace_events, events_fill},
    };
    m0_desync_frame(machine.frames, blocks, sizeof blocks / sizeof *blocks);
    audio_fill = events_fill = 0;
}

/* The battery as .srm files hold it: the header's SRAM, an SA-1 board's
 * BW-RAM, or a battery SuperFX board's RAM (chipset $15/$1A, its size in the
 * expanded header at $FFBD).  Changes are told by comparison. */
static uint8_t *battery, *battery_saved;
static size_t battery_bytes;

static void find_battery(void) {
    battery = machine.sram;
    battery_bytes = machine.sram_bytes;
    if (machine.sa1.active) {
        battery = machine.sa1.bwram;
        if (battery_bytes > sizeof machine.sa1.bwram) battery_bytes = sizeof machine.sa1.bwram;
    } else if (machine.fx_attached) {
        const unsigned chipset = snes_rom[0x7FD6], size = snes_rom[0x7FBD];
        battery = machine.fx_ram;
        battery_bytes = (chipset == 0x15 || chipset == 0x1A) && size >= 1 && size <= 6 ? 1024u << size : 0;
    }
}

static void load_battery(const char *path) {
    FILE *file = fopen(path, "rb");
    if (file) { /* else a new cartridge */
        const size_t got = fread(battery, 1, battery_bytes, file);
        fclose(file);
        fprintf(stderr, "battery: %zu bytes from %s\n", got, path);
    }
    battery_saved = malloc(battery_bytes);
    if (battery_saved) memcpy(battery_saved, battery, battery_bytes);
}

/* through a temporary file: an interrupted write keeps the previous one */
static int save_battery(const char *path) {
    if (battery_saved && !memcmp(battery, battery_saved, battery_bytes)) return 1;
    char part[1040];
    snprintf(part, sizeof part, "%s.part", path);
    FILE *file = fopen(part, "wb");
    int ok = file && fwrite(battery, 1, battery_bytes, file) == battery_bytes;
    if (file && fclose(file)) ok = 0;
    if (ok && rename(part, path)) ok = 0;
    if (!ok) fprintf(stderr, "%s: battery save failed\n", path);
    else if (battery_saved) memcpy(battery_saved, battery, battery_bytes);
    return ok;
}

/* Profile training and scouting: the next of the explorer's snapshots (the
 * machine state, then bytes of its own) and random buttons. */
static uint16_t pc_train(uint16_t report) {
    if (!m0_training()) return report;
    FILE *f = m0_train_frame();
    if (f) {
        snes_state_io(m0_train_read, f, 1);
        m0_train_loaded(f); /* closes it */
    } else {
        FILE *out = m0_scout_due();
        if (out) {
            snes_state_io(m0_train_write, out, 0);
            m0_scout_saved(out);
        }
    }
    /* a b select start right left up down -> the SNES report */
    static const uint16_t bits[8] = { 0x0080, 0x8000, 0x2000, 0x1000, 0x0100, 0x0200, 0x0800, 0x0400 };
    report = 0;
    for (unsigned i = 0; i < 8; i++) if (m0_train_pad & (1u << i)) report |= bits[i];
    /* Y, X and the shoulders follow, over other stretches of frames */
    static const uint16_t more[4] = { 0x4000, 0x0040, 0x0020, 0x0010 };
    const unsigned turn = (unsigned)(m0_train_frames >> 5) * 2654435761u >> 28;
    if (turn < 4) report |= more[turn];
    return report;
}

int main(int argc, char **argv) {
#ifdef M0_ROM_EXTERNAL
    m0_romx_args(&argc, argv);
    if (!(snes_rom = m0_romx_load(SNES_ROM_EXPECT_SIZE, SNES_ROM_EXPECT_CRC32, SNES_ROM_NAME))) return 2;
#endif
    unsigned limit = 0;
    const char *ppm = NULL, *input_path = NULL, *record_path = NULL, *wav_path = NULL, *video_arg = NULL, *save_path = NULL, *load_path = NULL;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--frames") && i + 1 < argc)
            limit = (unsigned)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--ppm") && i + 1 < argc) ppm = argv[++i];
        else if (!strcmp(argv[i], "--wav") && i + 1 < argc) wav_path = argv[++i];
        else if (!strcmp(argv[i], "--input") && i + 1 < argc) input_path = argv[++i];
        else if (!strcmp(argv[i], "--record-input") && i + 1 < argc) record_path = argv[++i];
        else if (!strcmp(argv[i], "--video") && i + 1 < argc) video_arg = argv[++i];
        else if (!strcmp(argv[i], "--save") && i + 1 < argc) save_path = argv[++i];
        /* a state of this machine (the explorer's snapshots open too) */
        else if (!strcmp(argv[i], "--load-state") && i + 1 < argc) load_path = argv[++i];
        else if (!strcmp(argv[i], "--interp")) snes_native = 0;
        else {
            fprintf(stderr, "usage: snes_pc [--frames N] [--ppm f] [--wav f] [--input f] [--record-input f] [--video sdl|vulkan] [--save f] [--load-state f] [--interp]\n");
            return 2;
        }
    }
    if (!limit) { const char *e = getenv("M0_FRAMES"); if (e) limit = (unsigned)strtoul(e, NULL, 10); }
    if (!ppm) ppm = getenv("M0_PPM");
    pc_input_t script = {0};
    if (input_path && !pc_input_load(&script, input_path, snes_pad_names, 12)) return 2;
    FILE *record = NULL;
    if (record_path) {
        record = fopen(record_path, "w");
        if (!record) { perror(record_path); return 2; }
        fprintf(record, "# SNES input recording: <frame> <buttons>\n");
    }
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS | SDL_INIT_TIMER)) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    PcFrontend pc = {0};
    pc.video = video_arg;
    if (!pc_frontend_open(&pc, "m0boy Super NES", 256, 224)) {
        SDL_Quit();
        return 1;
    }
    /* the sound: the ring's samples at the DSP's own rate */
    const SDL_AudioDeviceID audio = pc_audio_open(AUDIO_RATE);

    snes_init(snes_rom, SNES_ROM_SIZE, SNES_MAP, SNES_SRAM_BYTES, SNES_DSP1, SNES_SA1, SNES_FX, SNES_SDD1);
    snes_firmware_load(0, argv[0]);
    if (load_path) {
        FILE *f = fopen(load_path, "rb");
        if (!f) { perror(load_path); return 2; }
        snes_state_io(m0_train_read, f, 1);
        fclose(f);
        if (limit) limit += machine.frames; /* --frames counts from the state */
    }
    trace_on = m0_desync_on();
#ifdef SNES_TRACE
    if (trace_on) snes_sinks.dsp_write = trace_dsp_write;
#endif
    /* a played session keeps its battery beside the program; a bounded or
     * scripted run starts blank unless --save names a file */
    static char default_save[1024];
    if (!save_path && !limit && !input_path && !m0_training()) {
        snprintf(default_save, sizeof default_save, "%s.srm", argv[0]);
        save_path = default_save;
    }
    find_battery();
    if (!battery_bytes) save_path = NULL;
    if (save_path) load_battery(save_path);
    unsigned flushed = 0;
#ifdef M0BOY_PC_VULKAN
    if (pc.vk && snes_capture_init(&snes_capture) &&
        m0_vk_compositor(pc.vk, snes_ppu_spirv, sizeof snes_ppu_spirv, 256, 224,
                         SNES_CAPTURE_MEMORY, SNES_CAPTURE_REG_WORDS)) {
        snes_capture_attach(&snes_capture);
        snes_gpu_on = 1;
    }
#endif

    int running = 1;
    static int16_t pcm[4096];
    static uint32_t pixels[224 * 256];
    int16_t *captured = 0;
    size_t captured_n = 0, captured_cap = 0;
    pc.nominal_hz = machine.pal ? 50.007 : 60.0988;
    while (running && (!limit || machine.frames < limit)) {
        pc_frontend_poll(&pc, 1);
        pc_frontend_states(&pc, argv[0], "snes", snes_state_io);
        if (pc.quit) break;
        uint16_t report = snes_report(pc_frontend_buttons(&pc));
        const unsigned keys = pc_input_keys(&script, machine.frames);
        for (unsigned i = 0; i < 12; i++) if (keys & (1u << i)) report |= (uint16_t)(0x8000u >> i);
        snes_set_joypad(pc_train(report));
        pc_record_buttons(record, machine.frames, keys, snes_pad_names, 12);
        snes_frame();
        /* every two seconds of play, and once at the end */
        if (save_path && machine.frames - flushed >= 120u) {
            save_battery(save_path);
            flushed = machine.frames;
        }
        /* the ring's rendered samples of the frame: to the device and to
         * the captured buffer (for --wav and the audio_hash); the ring
         * holds interleaved slots, the harness drains the same way */
        const unsigned fill = (unsigned)((machine.dsp.ring_w - machine.dsp.ring_r) & 8191);
        if (captured_n + fill > captured_cap) {
            captured_cap = (captured_n + fill + 8192u) & ~(size_t)8191u;
            captured = realloc(captured, captured_cap * sizeof *captured);
        }
        unsigned n = 0;
        for (; n < fill; n++) {
            const int16_t s = machine.dsp.ring[machine.dsp.ring_r];
            machine.dsp.ring_r = (machine.dsp.ring_r + 1) & 8191;
            captured[captured_n++] = s;
            if (n < sizeof pcm / sizeof pcm[0]) pcm[n] = s;
        }
        pc_audio_queue(audio, pcm, n < sizeof pcm / sizeof pcm[0] ? n : sizeof pcm / sizeof pcm[0], AUDIO_RATE);
        trace_frame(fill ? captured + captured_n - fill : pcm, fill);
#ifdef M0BOY_PC_VULKAN
        if (snes_gpu_on) {
            if (pc_frontend_present_gpu(&pc, &snes_capture, 256, 224)) snes_gpu_last = 1;
            else { m0_vc_invalidate(&snes_capture); snes_capture_detach(); snes_gpu_on = 0; snes_gpu_last = 0; }
        } else
#endif
        /* a training shows one picture in 32: nobody watches it */
        if (!m0_training() || !(machine.frames & 31)) {
        /* the frame the lines displayed, native 256x224 */
        for (unsigned y = 0; y < 224; y++)
            for (unsigned x = 0; x < 256; x++) {
                const uint8_t *p = machine.screen + (y * 256u + x) * 3u;
                pixels[y * 256 + x] = 0xff000000u | (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
            }
        if (!pc_frontend_present(&pc, pixels, 256, 224, 256)) { running = 0; break; }
        }
        /* the scout's picture for the campaign's window */
        if (m0_train_draw()) {
            static uint32_t shown[224 * 256];
            for (unsigned i = 0; i < 224 * 256; i++) {
                const uint8_t *p = machine.screen + i * 3u;
                shown[i] = 0xff000000u | (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
            }
            m0_train_screen(256, 224, shown);
        }
        if (!m0_training()) pc_frontend_pace(&pc);
    }
    int ok = 1;
    if (save_path) ok = save_battery(save_path);
#ifdef M0BOY_PC_VULKAN
    if (snes_gpu_last && pc.vk && m0_vk_read(pc.vk, pixels)) {
        for (unsigned y = 0; y < 224; y++)
            for (unsigned x = 0; x < 256; x++) {
                const uint32_t p = pixels[y * 256 + x];
                uint8_t *d = machine.screen + (y * 256u + x) * 3u;
                d[0] = (uint8_t)(p >> 16); d[1] = (uint8_t)(p >> 8); d[2] = (uint8_t)p;
            }
    }
#endif
    if (ppm) {
        FILE *file = fopen(ppm, "wb");
        ok = file != NULL;
        if (file) {
            fprintf(file, "P6\n256 224\n255\n");
            ok &= fwrite(machine.screen, 1, sizeof machine.screen, file) == sizeof machine.screen;
            ok &= fclose(file) == 0;
        }
    }
    if (wav_path && captured_n) {
        FILE *file = fopen(wav_path, "wb");
        ok = ok && file != NULL;
        if (file) {
            const uint32_t data_bytes = (uint32_t)(captured_n * sizeof *captured);
            const uint8_t header[] = {
                'R','I','F','F', 0,0,0,0, 'W','A','V','E', 'f','m','t',' ',
                16,0,0,0, 1,0, 2,0, 0x80,0x7d,0,0, 0,0x25,3,0, 4,0, 16,0,
                'd','a','t','a', (uint8_t)data_bytes, (uint8_t)(data_bytes >> 8),
                (uint8_t)(data_bytes >> 16), (uint8_t)(data_bytes >> 24),
            };
            uint8_t hdr[44];
            memcpy(hdr, header, sizeof header);
            const uint32_t riff = data_bytes + 36;
            hdr[4] = (uint8_t)riff; hdr[5] = (uint8_t)(riff >> 8);
            hdr[6] = (uint8_t)(riff >> 16); hdr[7] = (uint8_t)(riff >> 24);
            ok &= fwrite(hdr, 1, 44, file) == 44;
            ok &= fwrite(captured, sizeof *captured, captured_n, file) == captured_n;
            ok &= fclose(file) == 0;
        }
    }
    printf("frames=%u pc=%04x run_hash=%08x image_hash=%08x audio_hash=%08x\n",
           machine.frames, machine.cpu.pc, snes_run_hash(), snes_image_hash(),
           snes_audio_hash(captured, captured_n));
    if (trace_lost) fprintf(stderr, "trace: %u sound rows lost (block full)\n", trace_lost);
    free(captured);
    if (record) {
        if (fflush(record) | pc_record_close(record))
            perror(record_path);
        else
            fprintf(stderr, "recording: %s (%u frames)\n", record_path, machine.frames);
    }
    if (audio) SDL_CloseAudioDevice(audio);
    pc_frontend_close(&pc);
    SDL_Quit();
    return !ok;
}
