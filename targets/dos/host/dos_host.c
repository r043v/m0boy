#include "dos_hash.h"
#include "dos_le.h"
#include "dos_services.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef DOS_HOST_SDL
#define SDL_MAIN_HANDLED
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
    if (host->queue && host->audio && SDL_GetQueuedAudioSize(host->audio) < DOS_AUDIO_RATE * 4 / 8)
        SDL_QueueAudio(host->audio, samples, frames * 4);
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
typedef struct {
    SDL_Window *window;
    SDL_Renderer *renderer;
    SDL_Texture *texture;
    uint8_t keyboard[64];
    unsigned keyboard_read, keyboard_write;
    uint32_t mouse_buttons;
    uint64_t deadline, frequency, frame_duration;
    uint32_t frame_remainder, frame_fraction;
} DosDisplay;

static bool display_open(DosDisplay *display) {
    SDL_SetMainReady();
    if (SDL_Init(SDL_INIT_VIDEO) != 0) return false;
    display->window = SDL_CreateWindow("m0boy DOS", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                       960, 600, SDL_WINDOW_RESIZABLE);
    if (!display->window) return false;
    display->renderer = SDL_CreateRenderer(display->window, -1, 0);
    if (!display->renderer) return false;
    SDL_RenderSetLogicalSize(display->renderer, 320, 200);
    display->texture = SDL_CreateTexture(display->renderer, SDL_PIXELFORMAT_ARGB8888,
                                         SDL_TEXTUREACCESS_STREAMING, 320, 200);
    display->frequency = SDL_GetPerformanceFrequency();
    display->frame_duration = display->frequency * 1000 / DOS_VGA_MILLIHZ;
    display->frame_remainder = display->frequency * 1000 % DOS_VGA_MILLIHZ;
    display->deadline = SDL_GetPerformanceCounter();
    return display->texture != NULL;
}

static void display_pace(DosDisplay *display) {
    display->deadline += display->frame_duration;
    display->frame_fraction += display->frame_remainder;
    if (display->frame_fraction >= DOS_VGA_MILLIHZ) {
        display->frame_fraction -= DOS_VGA_MILLIHZ;
        ++display->deadline;
    }
    uint64_t now = SDL_GetPerformanceCounter();
    if (now > display->deadline + 3 * display->frame_duration) display->deadline = now;
    while (now < display->deadline) {
        unsigned ms = (display->deadline - now) * 1000 / display->frequency;
        SDL_Delay(ms > 1 ? ms - 1 : 0);
        now = SDL_GetPerformanceCounter();
    }
}


static void audio_open(DosHost *host) {
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
        fprintf(stderr, "dos_host: SDL audio: %s\n", SDL_GetError());
        return;
    }
    SDL_AudioSpec format = { .freq = DOS_AUDIO_RATE, .format = AUDIO_S16SYS,
        .channels = 2, .samples = 512 };
    host->audio = SDL_OpenAudioDevice(NULL, 0, &format, NULL, 0);
    if (!host->audio) {
        fprintf(stderr, "dos_host: SDL audio: %s\n", SDL_GetError());
        return;
    }
    // Prime the queue with one VGA frame so the audio thread can start immediately.
    int16_t silence[2 * (DOS_AUDIO_RATE * 1000 / DOS_VGA_MILLIHZ)] = {0};
    SDL_QueueAudio(host->audio, silence, sizeof silence);
    SDL_PauseAudioDevice(host->audio, 0);
}

static void display_close(DosDisplay *display) {
    SDL_DestroyTexture(display->texture);
    SDL_DestroyRenderer(display->renderer);
    SDL_DestroyWindow(display->window);
    SDL_Quit();
}

static void queue_key(DosDisplay *display, uint8_t code) {
    unsigned next = (display->keyboard_write + 1) % sizeof display->keyboard;
    if (next == display->keyboard_read) return;
    display->keyboard[display->keyboard_write] = code;
    display->keyboard_write = next;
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
    if (code & 0x80) queue_key(display, 0xe0);
    queue_key(display, (code & 0x7f) | (pressed ? 0 : 0x80));
}

static bool display_frame(DosDisplay *display, DosServices *services, const uint8_t *ram) {
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        if (event.type == SDL_QUIT) return false;
        if ((event.type == SDL_KEYDOWN || event.type == SDL_KEYUP) && !event.key.repeat)
            display_key(display, event.key.keysym.scancode, event.type == SDL_KEYDOWN);
        if (event.type == SDL_MOUSEMOTION || event.type == SDL_MOUSEBUTTONDOWN ||
            event.type == SDL_MOUSEBUTTONUP) {
            int x = event.type == SDL_MOUSEMOTION ? event.motion.x : event.button.x;
            int y = event.type == SDL_MOUSEMOTION ? event.motion.y : event.button.y;
            if (event.type == SDL_MOUSEMOTION) display->mouse_buttons = event.motion.state;
            else if (event.button.button >= 1 && event.button.button <= SDL_BUTTON_X2) {
                unsigned mask = SDL_BUTTON(event.button.button);
                if (event.type == SDL_MOUSEBUTTONDOWN) display->mouse_buttons |= mask;
                else display->mouse_buttons &= ~mask;
            }
            uint32_t buttons = display->mouse_buttons;
            unsigned dos_buttons = (buttons & SDL_BUTTON_LMASK ? 1 : 0) |
                (buttons & SDL_BUTTON_RMASK ? 2 : 0) | (buttons & SDL_BUTTON_MMASK ? 4 : 0);
            dos_services_mouse(services, x < 0 ? 0 : x * 2, y < 0 ? 0 : y, dos_buttons);
        }
    }
    SDL_RenderClear(display->renderer);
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
        void *pixels;
        int pitch;
        if (SDL_LockTexture(display->texture, NULL, &pixels, &pitch) == 0) {
            for (unsigned y = 0; y < 200; ++y) {
                uint32_t *row = (uint32_t *)((uint8_t *)pixels + y * pitch);
                for (unsigned x = 0; x < 320; ++x) row[x] = palette[ram[0xa0000 + y * 320 + x]];
            }
            SDL_UnlockTexture(display->texture);
            SDL_RenderCopy(display->renderer, display->texture, NULL, NULL);
        }
    }
    SDL_RenderPresent(display->renderer);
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
    if (video) audio_open(&host);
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
            display_pace(&display);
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
