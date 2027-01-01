/* PC backend, SDL2: the window plays the panel, keyboard/gamepad play the pad,
 * SDL_QueueAudio plays the speaker.  One C file behind the m0_lcd/m0_clock/
 * m0_audio/m0_watchdog interfaces the shared frontends call, after the model
 * of espboy_hw.cpp.  The panel geometry comes from the project's config
 * (PC_COLS/PC_ROWS: 160x144 Game Boy and Game Gear, 256x192 SG-1000/SMS). */
#include "pc_hw.h"
#include "pc_frontend.h"
#if __has_include("gbl.h") /* Game Boy frontend; the Sega ones have sg_audio.h */
#include "gbl.h"
#define PC_AUDIO_SET_RATE(r) gbl_apu_set_rate(r)
#define PC_AUDIO_RENDER(p, n) gbl_apu_render(p, n)
#else
#include "sg_audio.h"
#define PC_AUDIO_SET_RATE(r) sg_platform_audio_rate(r)
#define PC_AUDIO_RENDER(p, n) sg_platform_audio_render(p, n)
#endif
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "m0_audio.h"
#include "m0_clock.h"
#include "m0_lcd.h"
#include "m0_menu.h" /* M0_MB_*: the button bits pc_buttons returns */
#if __has_include("sg_config.h") /* SG/GG/SMS/MSX: PC_COLS/PC_ROWS live there */
#include "sg_config.h"
#elif __has_include("nes_config.h") /* NES: the native 256x240's config */
#include "nes_config.h"
#endif
#include "m0_target.h" /* PC_COLS/PC_ROWS: this project's panel geometry */
#if __has_include("m0_partial_cov.h")
#include "m0_partial_cov.h" /* a scout's pipe */
#endif
#ifdef M0BOY_PC_VULKAN
#include "m0_vk.h"
#include "m0_vcapture.h"
#endif

/* The panel geometry comes from the project's config through m0_target.h
 * (PC_COLS/PC_ROWS: 160x128 Game Boy, 256x192 SG-1000/SMS, 160x144 Game
 * Gear) — never from defaults of our own. */
#define PC_AUDIO_RATE 11025u

/* the window's name: a generated project may define its own */
__attribute__((weak)) const char m0_pc_title[] = "m0boy";

static PcFrontend frontend;
static uint16_t frame_pixels[PC_ROWS * PC_COLS]; /* RGB565, as the machine sends it */
static uint32_t lcd_seq;
static unsigned frames_left;    /* M0_FRAMES: exit after that many frames */
static unsigned frames_limit;   /* fixed bound for the stuck-boot poll guard */
static unsigned polls;          /* button reads while frames_left runs */
static const char *ppm_path;    /* M0_PPM: dump the last frame there */
static const char *video_choice; /* --video sdl|vulkan; NULL: M0BOY_VIDEO */
static unsigned frames_arg;      /* --frames N (0: M0_FRAMES) */
static const char *save_arg;     /* --save FILE */
static uint8_t *battery, *battery_saved;
static size_t battery_bytes;
static char battery_path[1024];
static void dump_ppm(void);
#ifdef M0BOY_PC_VULKAN
static PcGpuConfig gpu;
static int gpu_enabled, gpu_last;
#endif
/* Unattended runs (a profile training): pc_set_pad holds buttons, and M0_TURBO
 * jumps over the waits between frames instead of sleeping. */
static uint8_t pad_now;
static int two_players; /* a console with two pads asked for the second one */
static uint8_t pad_second;
/* The MSX keyboard: as held now, and as the frame's input has it (recorded and replayed with the pads). */
static uint8_t keys_held[11], keys_frame[11];
static uint64_t keys_taped; /* 1 + the frame keys_frame is for */
static int turbo;
static int scout; /* M0_SCOUT_FD: explored for deepeel, nobody watches or listens */

void m0_watchdog_feed(void) {}
uint32_t millis(void) { return m0_micros() / 1000u; }
void delay(uint32_t ms) {
    struct timespec ts = {(time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L};
    nanosleep(&ts, NULL);
}

/* ---- clock --------------------------------------------------------------- */
static uint64_t clock_base;
void m0_clock_init(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    clock_base = (uint64_t)ts.tv_sec * 1000000u + ts.tv_nsec / 1000u;
}
uint8_t m0_clock_set(uint8_t mhz) { return mhz; } /* one rate on the PC */
uint8_t m0_clock_mhz(void) { return 240; }
uint32_t m0_micros(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000000u + ts.tv_nsec / 1000u - clock_base);
}

/* ---- pad and events ------------------------------------------------------ */
void pc_set_pad(uint8_t pad) { pad_now = pad; }

/* The M0_MB_* bits of a common front end pad. */
static uint8_t pad_bits(uint16_t k) {
    uint8_t b = 0;
    if (k & PC_DOWN) b |= M0_MB_DOWN;
    if (k & PC_LEFT) b |= M0_MB_LEFT;
    if (k & PC_RIGHT) b |= M0_MB_RIGHT;
    if (k & PC_UP) b |= M0_MB_UP;
    if (k & PC_A) b |= M0_MB_A;
    if (k & PC_B) b |= M0_MB_B;
    if (k & PC_START) b |= M0_MB_MENU;
    if (k & PC_SELECT) b |= M0_MB_HOME;
    return b;
}

uint8_t pc_buttons_second(void) {
    two_players = 1;
    return pad_second;
}

static int keyboard_event(void *context, const SDL_Event *event) {
    (void)context;
    unsigned row, bit;
    if ((event->type != SDL_KEYDOWN && event->type != SDL_KEYUP) ||
        !pc_msx_key(event->key.keysym.scancode, event->key.keysym.sym, &row, &bit)) return 0;
    if (event->type == SDL_KEYDOWN) keys_held[row] |= (uint8_t)(1u << bit);
    else keys_held[row] &= (uint8_t)~(1u << bit);
    return 1;
}

const uint8_t *pc_keyboard_matrix(void) {
    frontend.keyboard = 1;
    frontend.event_sink = keyboard_event;
    return keys_frame;
}

static void keyboard_frame(void) {
    PcTape *tape = &frontend.tape;
    if (!tape->replay && !tape->record) { memcpy(keys_frame, keys_held, sizeof keys_frame); return; }
    if (keys_taped == frontend.frames + 1u) return;
    keys_taped = frontend.frames + 1u;
    if (!pc_tape_replay(tape, keys_frame, sizeof keys_frame)) memcpy(keys_frame, keys_held, sizeof keys_frame);
    pc_tape_record(tape, keys_frame, sizeof keys_frame);
}

uint8_t pc_buttons(void) {
    pc_frontend_poll(&frontend, 0);
    if (frontend.quit) exit(0);
    /* The boot-error loops never draw frames; under M0_FRAMES the run then
     * ends here instead, so a stuck firmware still exits on the CI. */
    if (frames_limit && ++polls > frames_limit * 10) {
        dump_ppm();
        exit(0);
    }
    uint8_t b;
    if (two_players) {
        uint16_t pads[4];
        pc_frontend_players(&frontend, pads);
        b = pad_bits(pads[0]);
        pad_second = pad_bits(pads[1]);
    } else b = pad_bits(pc_frontend_buttons(&frontend));
    if (frontend.keyboard) keyboard_frame();
    if (pad_now & 1) b |= M0_MB_A;
    if (pad_now & 2) b |= M0_MB_B;
    if (pad_now & 4) b |= M0_MB_HOME;
    if (pad_now & 8) b |= M0_MB_MENU;
    if (pad_now & 16) b |= M0_MB_RIGHT;
    if (pad_now & 32) b |= M0_MB_LEFT;
    if (pad_now & 64) b |= M0_MB_UP;
    if (pad_now & 128) b |= M0_MB_DOWN;
    return b;
}

unsigned pc_state_command(unsigned *slot) {
    const unsigned commands = pc_frontend_take_commands(&frontend);
    *slot = frontend.slot;
    return commands;
}
void pc_state_report(const char *message, unsigned slot) {
    fprintf(stderr, "m0boy: %s (slot %u)\n", message, slot);
}

/* ---- options ------------------------------------------------------------- */
void pc_hw_args(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--video") && i + 1 < argc) video_choice = argv[++i];
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames_arg = (unsigned)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--ppm") && i + 1 < argc) ppm_path = argv[++i];
        else if (!strcmp(argv[i], "--save") && i + 1 < argc) save_arg = argv[++i];
    }
}

/* ---- battery ------------------------------------------------------------- */
/* through a temporary file: an interrupted write keeps the previous one */
static void battery_flush(void) {
    if (!battery || !memcmp(battery, battery_saved, battery_bytes)) return;
    char part[1040];
    snprintf(part, sizeof part, "%s.part", battery_path);
    FILE *file = fopen(part, "wb");
    int ok = file && fwrite(battery, 1, battery_bytes, file) == battery_bytes;
    if (file && fclose(file)) ok = 0;
    if (ok && rename(part, battery_path)) ok = 0;
    if (ok) memcpy(battery_saved, battery, battery_bytes);
    else fprintf(stderr, "%s: battery save failed\n", battery_path);
}

void pc_battery(void *data, size_t bytes, const char *program) {
    const char *path = save_arg ? save_arg : getenv("M0_SAVE");
    if (path) snprintf(battery_path, sizeof battery_path, "%s", path);
    else if (!frames_limit && !getenv("M0_INPUT"))
        snprintf(battery_path, sizeof battery_path, "%s.srm", program);
    else return;
    battery = data;
    battery_bytes = bytes;
    FILE *file = fopen(battery_path, "rb");
    if (file) {
        const size_t got = fread(battery, 1, bytes, file);
        fclose(file);
        fprintf(stderr, "battery: %zu bytes from %s\n", got, battery_path);
    }
    battery_saved = malloc(bytes);
    if (!battery_saved) { battery = 0; return; }
    memcpy(battery_saved, battery, bytes);
    atexit(battery_flush);
}

/* ---- display ------------------------------------------------------------- */
static void dump_ppm(void) {
    if (!ppm_path) return;
    FILE *f = fopen(ppm_path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%u %u\n255\n", (unsigned)PC_COLS, (unsigned)PC_ROWS);
    static uint32_t wide[PC_ROWS * PC_COLS];
#ifdef M0BOY_PC_VULKAN
    if (gpu_last && frontend.vk && gpu.width == PC_COLS && gpu.height == PC_ROWS && m0_vk_read(frontend.vk, wide)) {
        for (unsigned i = 0; i < PC_ROWS * PC_COLS; i++) {
            uint8_t px[3] = {(uint8_t)(wide[i] >> 16), (uint8_t)(wide[i] >> 8), (uint8_t)wide[i]};
            fwrite(px, 1, 3, f);
        }
        fclose(f);
        return;
    }
#endif
    pc_widen(wide, frame_pixels, PC_PIX_RGB565, PC_COLS, PC_ROWS, PC_COLS);
    for (unsigned i = 0; i < PC_ROWS * PC_COLS; i++) {
        uint8_t px[3] = {(uint8_t)(wide[i] >> 16), (uint8_t)(wide[i] >> 8), (uint8_t)wide[i]};
        fwrite(px, 1, 3, f);
    }
    fclose(f);
}

#ifdef M0BOY_PC_VULKAN
int pc_hw_gpu_start(const PcGpuConfig *config) {
    if (!frontend.vk || !config || !config->capture) return 0;
    if (!m0_vk_compositor(frontend.vk, config->spirv, config->spirv_size, config->width, config->height,
                          config->memory_size, config->reg_words))
        return 0;
    gpu = *config;
    gpu_enabled = 1;
    gpu_last = 0;
    if (gpu.activate) gpu.activate(1);
    return 1;
}
#endif

void m0_lcd_init(void) {
    SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS);
    frontend.video = video_choice;
    if (!pc_frontend_open(&frontend, m0_pc_title, PC_COLS, PC_ROWS)) exit(1);
    frontend.emu_us = m0_micros; /* the machine paces itself on it: its advance against the real clock is the speed */
    const char *frames = frames_arg ? NULL : getenv("M0_FRAMES");
    if (frames_arg) frames_left = frames_limit = frames_arg;
    else if (frames) frames_left = frames_limit = (unsigned)strtoul(frames, NULL, 10);
    if (!ppm_path) ppm_path = getenv("M0_PPM");
    turbo = getenv("M0_TURBO") != NULL;
    scout = getenv("M0_SCOUT_FD") != NULL;
}
/* Native RGB565 rows (M0_COLOR keeps the host order), kept as they come. */
uint32_t m0_lcd_send_rows(const void *buf, uint8_t row0, uint8_t rows) {
    if (row0 < PC_ROWS) {
        const unsigned n = row0 + (unsigned)rows > PC_ROWS ? PC_ROWS - row0 : rows;
        memcpy(frame_pixels + row0 * PC_COLS, buf, n * PC_COLS * sizeof *frame_pixels);
    }
    return ++lcd_seq;
}
uint32_t m0_lcd_done_seq(void) { return lcd_seq; }
int m0_lcd_busy(void) { return 0; }
int m0_lcd_release(void) { return 1; }
void m0_lcd_wait(void) {}
void m0_lcd_fill(uint16_t color) {
    uint16_t line[PC_COLS];
    for (unsigned x = 0; x < PC_COLS; x++) line[x] = color;
    for (unsigned y = 0; y < PC_ROWS; y++) m0_lcd_send_rows(line, (uint8_t)y, 1);
}
/* A scout is watched, not played: its screen goes down the pipe twice a
 * second, for deepeel's live tiles, and nothing is presented. */
static void publish_frame(void) {
#ifdef M0_COV_AVAILABLE
#if defined(__linux__) || defined(_WIN32)
    static uint64_t count;
    static struct timespec last;
    struct timespec now; /* the real clock: m0_micros runs ahead in turbo */
    if (++count % 16) return;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if ((now.tv_sec - last.tv_sec) * 1000000000ll + now.tv_nsec - last.tv_nsec < 500000000ll) return;
    last = now;
    struct {
        uint32_t size[2];
        uint32_t frame[2];
        uint32_t total;
    } head = {{PC_COLS, PC_ROWS}, {(uint32_t)count, (uint32_t)(count >> 32)}, 0};
    static uint32_t wide[PC_ROWS * PC_COLS];
    pc_widen(wide, frame_pixels, PC_PIX_RGB565, PC_COLS, PC_ROWS, PC_COLS);
    m0_scout_send('F', &head, sizeof head, wide, sizeof wide);
#endif
#endif
}

void m0_lcd_end_frame(void) {
    int presented = 0;
#ifdef M0BOY_PC_VULKAN
    if (gpu_enabled) {
        if (pc_frontend_present_gpu(&frontend, gpu.capture, gpu.width, gpu.height)) {
            gpu_last = 1;
            presented = 1;
        } else {
            m0_vc_invalidate(gpu.capture);
            fprintf(stderr, "video: compositor failed, software rendering\n");
            if (gpu.activate) gpu.activate(0);
            gpu_enabled = 0;
            gpu_last = 0;
        }
    }
#endif
    if (!presented) {
        if (scout) publish_frame();
        else {
            static unsigned unshown; /* in turbo nobody watches: one picture in 32 */
            if (!turbo || !(unshown++ & 31)) pc_frontend_present_as(&frontend, frame_pixels, PC_PIX_RGB565, PC_COLS, PC_ROWS, PC_COLS);
            else pc_frontend_count(&frontend);
        }
    }
    static unsigned since_flush;
    if (++since_flush >= 60) { since_flush = 0; battery_flush(); }
    if (frames_left && !--frames_left) {
        dump_ppm();
        exit(0);
    }
}

/* ---- audio ---------------------------------------------------------------
 * The frontends render unsigned 8-bit mono at 11025 Hz; the common window's
 * device takes 16-bit stereo, the volume applied on the way (the ESPboy's
 * ring in a queue's clothing). */
static SDL_AudioDeviceID audio;
static uint8_t volume = 4;
static uint32_t audio_frac;
static int paused;
void m0_audio_init(void) {
    audio = pc_audio_open(PC_AUDIO_RATE);
    PC_AUDIO_SET_RATE(PC_AUDIO_RATE);
}
void m0_audio_frame(void) {
    uint8_t samples[192];
    int16_t pcm[2 * sizeof samples];
    if (scout) return;
    if (frontend.fast) SDL_ClearQueuedAudio(audio); /* else it piles up */
    unsigned n = m0_audio_frame_samples(PC_AUDIO_RATE, &audio_frac);
    if (n > sizeof samples) n = sizeof samples;
    PC_AUDIO_RENDER(samples, n);
    if (paused || !audio) return;
    for (unsigned i = 0; i < n; i++)
        pcm[2 * i] = pcm[2 * i + 1] = (int16_t)(((int)samples[i] - 128) * volume * 32);
    pc_audio_queue(audio, pcm, 2 * n, PC_AUDIO_RATE);
}
/* The frame pacing calls this until the next frame is due: sleep, or the
 * wait would burn a whole core reading the clock. */
void m0_audio_idle(void) {
    if (turbo || frontend.fast) {
        clock_base -= 500; /* the clock reads 500 us later, at once */
        return;
    }
    const struct timespec slice = {0, 500000L};
    const uint64_t start = SDL_GetPerformanceCounter();
    nanosleep(&slice, NULL);
    frontend.meter_idle += SDL_GetPerformanceCounter() - start;
}
void m0_audio_set_volume(uint8_t v) { volume = v > 8 ? 8 : v; }
uint8_t m0_audio_volume(void) { return volume; }
void m0_audio_stop(void) {
    if (audio) SDL_PauseAudioDevice(audio, 1);
}
void m0_audio_pause(int on) {
    paused = on;
    if (audio) SDL_PauseAudioDevice(audio, on ? 1 : 0);
}
