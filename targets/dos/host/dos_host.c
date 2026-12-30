#include "dos_hash.h"
#include "dos_le.h"
#include "dos_services.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef DOS_HOST_SDL
#define SDL_MAIN_HANDLED
#include "pc_frontend.h"
#include <SDL.h>
#endif

enum { RAM_SIZE = 16 << 20 };

typedef struct {
    uint8_t *ram;
    uint64_t audio_hash;
    uint64_t audio_frames;
#ifdef DOS_HOST_SDL
    SDL_AudioDeviceID audio;
    bool queue;
#endif
} DosHost;

static void host_audio(void *context, const int16_t *samples, unsigned frames)
{
    DosHost *host = context;
    host->audio_hash = dos_hash64(host->audio_hash, samples, (size_t)frames * 4u);
    host->audio_frames += frames;
#ifdef DOS_HOST_SDL
    if (host->queue) pc_audio_queue(host->audio, samples, frames * 2, DOS_AUDIO_RATE);
#endif
}

static uint8_t read_ram(void *context, uint32_t linear) {
    return linear < RAM_SIZE ? ((const DosHost *)context)->ram[linear] : 0;
}

static void write_ram(void *context, uint32_t linear, uint8_t value) {
    if (linear < RAM_SIZE) ((DosHost *)context)->ram[linear] = value;
}

static uint8_t *read_file(const char *path, size_t *size) {
    FILE *file = fopen(path, "rb");
    if (!file) return NULL;
    long end = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
    uint8_t *data = NULL;
    if (end > 0 && (unsigned long)end <= UINT32_MAX && fseek(file, 0, SEEK_SET) == 0) {
        data = malloc((size_t)end);
        if (data && fread(data, 1, (size_t)end, file) == (size_t)end) *size = (size_t)end;
        else { free(data); data = NULL; }
    }
    fclose(file);
    return data;
}

#ifdef DOS_HOST_SDL
/* One video frame of input: the unit M0BOY_RECORD and M0BOY_REPLAY keep. */
typedef struct {
    uint8_t count, mouse_moved, mouse_buttons, reserved;
    uint16_t mouse_x, mouse_y;
    uint8_t codes[24];
} DosInput;

typedef struct {
    PcFrontend pc;
    DosInput input;
    uint8_t keyboard[64];
    unsigned keyboard_read, keyboard_write;
    uint32_t mouse_buttons;
    uint32_t picture[200][320];
} DosDisplay;

static void queue_key(DosDisplay *display, uint8_t code) {
    unsigned next = (display->keyboard_write + 1) % sizeof display->keyboard;
    if (next == display->keyboard_read) return;
    display->keyboard[display->keyboard_write] = code;
    display->keyboard_write = next;
}

static void input_code(DosDisplay *display, uint8_t code) {
    if (display->input.count < sizeof display->input.codes)
        display->input.codes[display->input.count++] = code;
}

static void display_key(DosDisplay *display, SDL_Scancode key, bool pressed) {
    static const uint8_t codes[SDL_NUM_SCANCODES] = {
        [SDL_SCANCODE_A] = 0x1e, [SDL_SCANCODE_B] = 0x30, [SDL_SCANCODE_C] = 0x2e,
        [SDL_SCANCODE_D] = 0x20, [SDL_SCANCODE_E] = 0x12, [SDL_SCANCODE_F] = 0x21,
        [SDL_SCANCODE_G] = 0x22, [SDL_SCANCODE_H] = 0x23, [SDL_SCANCODE_I] = 0x17,
        [SDL_SCANCODE_J] = 0x24, [SDL_SCANCODE_K] = 0x25, [SDL_SCANCODE_L] = 0x26,
        [SDL_SCANCODE_M] = 0x32, [SDL_SCANCODE_N] = 0x31, [SDL_SCANCODE_O] = 0x18,
        [SDL_SCANCODE_P] = 0x19, [SDL_SCANCODE_Q] = 0x10, [SDL_SCANCODE_R] = 0x13,
        [SDL_SCANCODE_S] = 0x1f, [SDL_SCANCODE_T] = 0x14, [SDL_SCANCODE_U] = 0x16,
        [SDL_SCANCODE_V] = 0x2f, [SDL_SCANCODE_W] = 0x11, [SDL_SCANCODE_X] = 0x2d,
        [SDL_SCANCODE_Y] = 0x15, [SDL_SCANCODE_Z] = 0x2c,
        [SDL_SCANCODE_1] = 0x02, [SDL_SCANCODE_2] = 0x03, [SDL_SCANCODE_3] = 0x04,
        [SDL_SCANCODE_4] = 0x05, [SDL_SCANCODE_5] = 0x06, [SDL_SCANCODE_6] = 0x07,
        [SDL_SCANCODE_7] = 0x08, [SDL_SCANCODE_8] = 0x09, [SDL_SCANCODE_9] = 0x0a,
        [SDL_SCANCODE_0] = 0x0b, [SDL_SCANCODE_ESCAPE] = 0x01, [SDL_SCANCODE_TAB] = 0x0f,
        [SDL_SCANCODE_SPACE] = 0x39, [SDL_SCANCODE_RETURN] = 0x1c, [SDL_SCANCODE_BACKSPACE] = 0x0e,
        [SDL_SCANCODE_LCTRL] = 0x1d, [SDL_SCANCODE_RCTRL] = 0x9d,
        [SDL_SCANCODE_LSHIFT] = 0x2a, [SDL_SCANCODE_RSHIFT] = 0x36,
        [SDL_SCANCODE_LALT] = 0x38, [SDL_SCANCODE_RALT] = 0xb8,
        [SDL_SCANCODE_UP] = 0xc8, [SDL_SCANCODE_DOWN] = 0xd0,
        [SDL_SCANCODE_LEFT] = 0xcb, [SDL_SCANCODE_RIGHT] = 0xcd,
        [SDL_SCANCODE_F1] = 0x3b, [SDL_SCANCODE_F2] = 0x3c, [SDL_SCANCODE_F3] = 0x3d,
        [SDL_SCANCODE_F4] = 0x3e, [SDL_SCANCODE_F5] = 0x3f, [SDL_SCANCODE_F6] = 0x40,
        [SDL_SCANCODE_F7] = 0x41, [SDL_SCANCODE_F8] = 0x42, [SDL_SCANCODE_F9] = 0x43,
        [SDL_SCANCODE_F10] = 0x44, [SDL_SCANCODE_F11] = 0x57, [SDL_SCANCODE_F12] = 0x58
    };
    if ((unsigned)key >= SDL_NUM_SCANCODES || !codes[key]) return;
    uint8_t code = codes[key];
    if (code & 0x80) input_code(display, 0xe0);
    input_code(display, (code & 0x7f) | (pressed ? 0 : 0x80));
}

/* The keyboard and the mouse are the program's; quit, F8, F11, F12 and Pause stay the window's. */
static int display_event(void *context, const SDL_Event *event) {
    DosDisplay *display = context;
    if (event->type == SDL_KEYDOWN || event->type == SDL_KEYUP) {
        SDL_Scancode key = event->key.keysym.scancode;
        if (key == SDL_SCANCODE_F8 || key == SDL_SCANCODE_F11 || key == SDL_SCANCODE_F12 ||
            key == SDL_SCANCODE_PAUSE) return 0;
        if (!event->key.repeat) display_key(display, key, event->type == SDL_KEYDOWN);
        return 1;
    }
    if (event->type != SDL_MOUSEMOTION && event->type != SDL_MOUSEBUTTONDOWN &&
        event->type != SDL_MOUSEBUTTONUP) return 0;
    int x = event->type == SDL_MOUSEMOTION ? event->motion.x : event->button.x;
    int y = event->type == SDL_MOUSEMOTION ? event->motion.y : event->button.y;
    if (event->type == SDL_MOUSEMOTION) display->mouse_buttons = event->motion.state;
    else if (event->button.button >= 1 && event->button.button <= SDL_BUTTON_X2) {
        unsigned mask = SDL_BUTTON(event->button.button);
        if (event->type == SDL_MOUSEBUTTONDOWN) display->mouse_buttons |= mask;
        else display->mouse_buttons &= ~mask;
    }
    int width, height;
    SDL_GetWindowSize(display->pc.window, &width, &height);
    SDL_Rect place = pc_display_place(display->pc.display, width, height, 320, 200, 320.0 / 200.0);
    x = place.w > 0 ? (x - place.x) * 640 / place.w : 0;
    y = place.h > 0 ? (y - place.y) * 200 / place.h : 0;
    uint32_t buttons = display->mouse_buttons;
    display->input.mouse_moved = 1;
    display->input.mouse_x = x < 0 ? 0 : x > 639 ? 639 : x;
    display->input.mouse_y = y < 0 ? 0 : y > 199 ? 199 : y;
    display->input.mouse_buttons = (buttons & SDL_BUTTON_LMASK ? 1 : 0) |
        (buttons & SDL_BUTTON_RMASK ? 2 : 0) | (buttons & SDL_BUTTON_MMASK ? 4 : 0);
    return 1;
}

static bool display_open(DosDisplay *display) {
    SDL_SetMainReady();
    if (SDL_Init(SDL_INIT_VIDEO) != 0 || !pc_frontend_open(&display->pc, "m0boy DOS", 320, 200)) return false;
    display->pc.nominal_hz = DOS_VGA_MILLIHZ / 1000.0;
    display->pc.event_sink = display_event;
    display->pc.event_context = display;
    return true;
}

static void display_close(DosDisplay *display) {
    pc_frontend_close(&display->pc);
    SDL_Quit();
}

static bool display_frame(DosDisplay *display, DosServices *services, const uint8_t *ram) {
    display->input = (DosInput){0};
    pc_frontend_poll(&display->pc, 0);
    if (display->pc.quit) return false;
    DosInput taped;
    if (pc_tape_replay(&display->pc.tape, &taped, sizeof taped)) display->input = taped;
    else pc_tape_record(&display->pc.tape, &display->input, sizeof display->input);
    for (unsigned i = 0; i < display->input.count && i < sizeof display->input.codes; ++i)
        queue_key(display, display->input.codes[i]);
    if (display->input.mouse_moved)
        dos_services_mouse(services, display->input.mouse_x, display->input.mouse_y,
                           display->input.mouse_buttons);
    if (services->video_mode == 0x13) {
        uint32_t palette[256];
        for (unsigned i = 0; i < 256; ++i) {
            uint32_t color = 0xff000000;
            for (unsigned channel = 0; channel < 3; ++channel) {
                unsigned value = services->dac[i][channel];
                color |= ((value << 2) | (value >> 4)) << (16 - 8 * channel);
            }
            palette[i] = color;
        }
        for (unsigned y = 0; y < 200; ++y)
            for (unsigned x = 0; x < 320; ++x) display->picture[y][x] = palette[ram[0xa0000 + y * 320 + x]];
    } else memset(display->picture, 0, sizeof display->picture);
    if (!pc_frontend_present(&display->pc, &display->picture[0][0], 320, 200, 320)) return false;
    pc_frontend_pace(&display->pc);
    return true;
}
#endif

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: dos_host PROGRAM.EXE [STEPS|--video] [--ram-dump FILE]\n");
        return 2;
    }
    bool video = false;
    const char *mode = NULL, *ram_dump = NULL;
    for (int i = 2; i < argc; ++i) {
        if (!strcmp(argv[i], "--video")) video = true;
        else if (!strcmp(argv[i], "--ram-dump") && i + 1 < argc) ram_dump = argv[++i];
        else if (!mode && !video) mode = argv[i];
        else {
            fprintf(stderr, "usage: dos_host PROGRAM.EXE [STEPS|--video] [--ram-dump FILE]\n");
            return 2;
        }
    }
#ifndef DOS_HOST_SDL
    if (video) {
        fprintf(stderr, "dos_host: SDL2 video is unavailable in this build\n");
        return 2;
    }
#endif
    uint64_t steps = video ? UINT64_MAX : 0;
    if (mode) {
        char *end;
        steps = strtoul(mode, &end, 10);
        if (!steps || *end || steps > UINT32_MAX) return 2;
    }
    size_t size = 0;
    uint8_t *image = read_file(argv[1], &size);
    uint8_t *ram = calloc(RAM_SIZE, 1);
    DosLeEntry entry;
    DosLeResult loaded = image && ram ? dos_le_load(image, size, ram, NULL, RAM_SIZE, &entry)
                                     : DOS_LE_NO_MEMORY;
    if (loaded != DOS_LE_OK) {
        fprintf(stderr, "dos_host: LE load failed (%d): %s\n", loaded, argv[1]);
        free(image);
        free(ram);
        return 1;
    }
    free(image);
    printf("EIP=%08x ESP=%08x fixups=%u\n", entry.entry, entry.stack, entry.fixups);
    DosX86 cpu;
    DosServices services;
    if (!dos_services_start(&services, &cpu, ram, RAM_SIZE, &entry, argv[1])) {
        fprintf(stderr, "dos_host: no room for DOS startup environment\n");
        free(ram);
        return 1;
    }
    DosHost host = { .ram = ram, .audio_hash = UINT64_C(14695981039346656037) };
#ifdef DOS_HOST_SDL
    host.queue = video;
#endif
    const DosX86Bus bus = {
        .read = read_ram, .write = write_ram, .interrupt = dos_services_interrupt,
        .direct = ram, .direct_size = RAM_SIZE,
        .audio = host_audio,
        .port = dos_services_port, .clock = dos_services_clock, .program_path = argv[1], .context = &host, .device = &services
    };
#ifdef DOS_HOST_SDL
    DosDisplay display = {0};
    if (video && !display_open(&display)) {
        fprintf(stderr, "dos_host: SDL2: %s\n", SDL_GetError());
        display_close(&display);
        free(ram);
        return 1;
    }
    if (video) host.audio = pc_audio_open(DOS_AUDIO_RATE);
#endif
    uint64_t step = 0;
    DosX86Result result = DOS_X86_OK;
    while (step < steps && result == DOS_X86_OK) {
        uint64_t slice = steps - step, done = 0;
#ifdef DOS_HOST_SDL
        if (video) {
            /* stop at the next frame; one instruction at a time while a key waits */
            uint64_t frame_left = DOS_FRAME_STEPS - (cpu.ticks & (DOS_FRAME_STEPS - 1));
            if (frame_left < slice) slice = frame_left;
            if (display.keyboard_read != display.keyboard_write) slice = 1;
        }
#endif
        result = dos_x86_run(&cpu, &bus, slice, DOS_AUDIO_CHUNK_STEPS, &done);
        step += done;
        if (result != DOS_X86_OK) break;
#ifdef DOS_HOST_SDL
        if (video && (cpu.ticks & (DOS_FRAME_STEPS - 1)) == 0) {
            if (!display_frame(&display, &services, ram)) break;
        }
        if (video && display.keyboard_read != display.keyboard_write &&
            dos_services_key(&bus, &cpu, display.keyboard[display.keyboard_read]))
            display.keyboard_read = (display.keyboard_read + 1) % sizeof display.keyboard;
#endif
    }
    if (steps) {
        const uint32_t run_hash = dos_hash_u32_32(dos_image_hash(&services, ram, RAM_SIZE), (uint32_t)host.audio_hash)
                                  ^ (uint32_t)(host.audio_hash >> 32);
        printf("steps=%llu EIP=%08x opcode=%02x status=%d video=%02x run_hash=%08x state_hash=%016llx audio_hash=%016llx\n",
               (unsigned long long)step, cpu.eip, read_ram(&host, cpu.eip), result, services.video_mode,
               run_hash, (unsigned long long)dos_state_hash(&cpu, ram, RAM_SIZE),
               (unsigned long long)host.audio_hash);
        if (ram_dump) {
            FILE *f = fopen(ram_dump, "wb");
            if (!f || fwrite(ram, 1, RAM_SIZE, f) != RAM_SIZE) {
                if (f) fclose(f);
                fprintf(stderr, "dos_host: cannot write %s\n", ram_dump);
                free(ram);
                return 1;
            }
            fclose(f);
        }
    }
    if (result != DOS_X86_OK && result != DOS_X86_HALTED)
        fprintf(stderr, "EAX=%08x EBX=%08x ECX=%08x EDX=%08x ESP=%08x\n",
                cpu.reg[X86_EAX], cpu.reg[X86_EBX], cpu.reg[X86_ECX],
                cpu.reg[X86_EDX], cpu.reg[X86_ESP]);
#ifdef DOS_HOST_SDL
    if (host.audio) SDL_CloseAudioDevice(host.audio);
    if (video) display_close(&display);
#endif
    free(ram);
    return result != DOS_X86_OK && result != DOS_X86_HALTED;
}
