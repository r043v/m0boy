#include "dos_hash.h"
#include "dos_le.h"
#include "dos_services.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef DOS_HOST_SDL
#define SDL_MAIN_HANDLED
#include "dos_window.h"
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
    if (video && !dos_window_open(&display)) {
        fprintf(stderr, "dos_host: SDL2: %s\n", SDL_GetError());
        dos_window_close(&display);
        free(ram);
        return 1;
    }
    if (video) host.audio = pc_audio_open(DOS_AUDIO_RATE);
#endif
    uint64_t step = 0;
    DosX86Result result = DOS_X86_OK;
    while (step < steps && result == DOS_X86_OK) {
        dos_services_timer(&bus, &cpu);
        uint64_t slice = dos_services_timer_slice(&services, &cpu, steps - step), done = 0;
#ifdef DOS_HOST_SDL
        if (video) slice = dos_window_slice(&display, &cpu, slice);
#endif
        result = dos_x86_run(&cpu, &bus, slice, DOS_AUDIO_CHUNK_STEPS, &done);
        step += done;
        if (result != DOS_X86_OK) break;
#ifdef DOS_HOST_SDL
        if (video && !dos_window_run(&display, &services, &bus, &cpu, ram)) break;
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
    if (video) dos_window_close(&display);
#endif
    free(ram);
    return result != DOS_X86_OK && result != DOS_X86_HALTED;
}
