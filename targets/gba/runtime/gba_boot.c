/* Host of the GBA: plays in a window, or replays inputs and reports the final state. */
#define _GNU_SOURCE
#include "gba_core.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#ifdef M0_GBA_AOT
#include "gba_aot.h"
#endif
#include "gba_scout.h"
#ifdef M0_GBA_SDL
#include "gba_play.h"
#define write_file gba_write_file
#else
static int write_file(const char *path, const void *data, size_t size);
#endif

static uint8_t *read_file(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long length = ftell(f);
    rewind(f);
    uint8_t *data = length > 0 ? malloc((size_t)length) : NULL;
    if (data && fread(data, 1, (size_t)length, f) != (size_t)length) {
        free(data);
        data = NULL;
    }
    fclose(f);
    *size = (size_t)length;
    return data;
}

int write_file(const char *path, const void *data, size_t size)
{
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    size_t done = fwrite(data, 1, size, f);
    return !fclose(f) && done == size;
}

static uint64_t hash(uint64_t h, const void *data, size_t size)
{
    const uint8_t *p = data;
    while (size--) h = (h ^ *p++) * UINT64_C(0x100000001b3);
    return h;
}

static int write_picture(const GbaBus *g, const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    fputs("P6\n240 160\n255\n", f);
    for (unsigned i = 0; i < 160 * 240; ++i) {
        unsigned c = g->pixels[i / 240][i % 240];
        for (unsigned s = 0; s < 15; s += 5) {
            unsigned v = (c >> s) & 31;
            fputc((int)(v << 3 | v >> 2), f);
        }
    }
    return !fclose(f);
}

static unsigned number(const uint8_t *p) { return p[0] | p[1] << 8; }

int main(int argc, char **argv)
{
    const char *bios_path = NULL, *input_path = NULL, *save_path = NULL, *picture = NULL;
    const char *trace_path = NULL, *code_path = NULL, *sound_path = NULL, *dump_path = NULL;
    const char *mgba_prefetch = NULL;
    const char *no_pixels = NULL;
    const char *eeprom_cycles = NULL; /* old emulators stored at once: 0 replays their movies */
    unsigned long frames = 600, every = 0;
    int play = 0;
    if (argc > 2 && !strcmp(argv[2], "--play")) { /* or for --frames N */
        play = 1;
        frames = 0;
    }
    for (int i = 2 + play; i + 1 < argc; i += 2) {
        const char *v = argv[i + 1];
        if (!strcmp(argv[i], "--bios")) bios_path = v;
        else if (!strcmp(argv[i], "--frames")) frames = strtoul(v, NULL, 10);
        else if (!strcmp(argv[i], "--input")) input_path = v;
        else if (!strcmp(argv[i], "--save")) save_path = v;
        else if (!strcmp(argv[i], "--picture")) picture = v;
        else if (!strcmp(argv[i], "--every")) every = strtoul(v, NULL, 10);
        else if (!strcmp(argv[i], "--trace")) trace_path = v;
        else if (!strcmp(argv[i], "--code")) code_path = v;
        else if (!strcmp(argv[i], "--sound")) sound_path = v;
        else if (!strcmp(argv[i], "--dump")) dump_path = v;
        else if (!strcmp(argv[i], "--eeprom-cycles")) eeprom_cycles = v;
        else if (!strcmp(argv[i], "--mgba-prefetch")) mgba_prefetch = v; /* 1 replays the movies of BizHawk */
        else if (!strcmp(argv[i], "--no-pixels")) no_pixels = v;
        else argc = 0;
    }
    if (argc < 2 || (argc & 1) != play) {
        fprintf(stderr, "Usage: %s ROM [--play] [--frames N] [--input MASKS] [--save FILE] [--bios FILE]\n"
                "  [--picture PREFIX [--every N]] [--trace FILE] [--sound FILE] [--dump FILE]\n  [--eeprom-cycles N] [--mgba-prefetch 1] [--no-pixels 1]"
#ifdef M0_GBA_AOT
                " [--code MISSES]\n", argv[0]);
#else
                " [--code MAP]\n", argv[0]);
#endif
        return 1;
    }
    size_t rom_size, bios_size = 0, input_size = 0, save_size = 0;
    uint8_t *rom = read_file(argv[1], &rom_size);
    uint8_t *bios = bios_path ? read_file(bios_path, &bios_size) : NULL;
    uint8_t *input = input_path ? read_file(input_path, &input_size) : NULL;
    GbaBus *g = malloc(sizeof *g);
    if (!rom || !g || (bios_path && !bios) || (input_path && !input) ||
        !gba_init(g, bios, bios_size, rom, rom_size)) {
        fprintf(stderr, "Unable to start this image\n");
        return 1;
    }
    char beside[4096];
    if (play && !save_path) {
        const char *dot = strrchr(argv[1], '.');
        int stem = dot && !strpbrk(dot, "/\\") ? (int)(dot - argv[1]) : (int)strlen(argv[1]);
        snprintf(beside, sizeof beside, "%.*s.sav", stem, argv[1]);
        save_path = beside;
    }
    if (mgba_prefetch) g->prefetch_mgba = *mgba_prefetch == '1';
    if (no_pixels) g->skip_pixels = *no_pixels == '1';
    if (eeprom_cycles) g->eeprom_cycles = (unsigned)strtoul(eeprom_cycles, NULL, 10);
    uint8_t *save = save_path ? read_file(save_path, &save_size) : NULL;
    if (save) memcpy(g->save, save, save_size < gba_save_size(g) ? save_size : gba_save_size(g));
    free(save);
    FILE *trace = trace_path ? fopen(trace_path, "w") : NULL;
    FILE *sound = sound_path ? fopen(sound_path, "wb") : NULL;
    /* The code reached, or only what the recompiled program lacked. */
    const int reports = m0_cov_on(GBA_COV_HEADER);
    GbaCode *code = code_path || reports ? calloc(1, sizeof *code) : NULL;
    if (code && reports) code->found = scout_found;
#ifdef M0_GBA_AOT
    gba_aot_missed = code;
#endif
    if (m0_scout_fd() >= 0 || m0_training()) return !gba_scout(g, code, input, input_size);
    uint64_t images = UINT64_C(0xcbf29ce484222325), samples = images, state = images;
    int played = 1;
#ifdef M0_GBA_SDL
    if (play) {
        char title[32];
        snprintf(title, sizeof title, "m0boy | %.12s", rom_size >= 0xac ? (char *)rom + 0xa0 : "GBA");
        played = gba_play(g, title, save_path, frames, input, input_size);
        frames = 0;
    }
#else
    if (play) {
        fprintf(stderr, "This build has no window\n");
        return 1;
    }
#endif
    clock_t begin = clock();
    for (unsigned long frame = 0; frame < frames; ++frame) {
        gba_keys(g, 2 * frame + 1 < input_size ? number(input + 2 * frame) & 1023 : 0);
#ifndef M0_GBA_AOT
        while (code && !(g->attention & GBA_VBLANK)) {
            gba_code_add(code, g);
            gba_step(g);
        }
#endif
        gba_run_frame(g);
        images = hash(images, g->pixels, sizeof g->pixels);
        samples = hash(samples, g->audio.out, g->audio.count * sizeof *g->audio.out);
        if (sound) fwrite(g->audio.out, sizeof *g->audio.out, g->audio.count, sound);
        g->audio.count = 0;
        if (trace)
            fprintf(trace, "%lu %" PRIu64 " %08" PRIx32 " %08" PRIx32 " %08" PRIx32 " %016" PRIx64
                    " %016" PRIx64 " %016" PRIx64 "\n", frame, g->steps, g->now, g->cpu.r[15],
                    g->cpu.cpsr, images, samples, hash(images, g->iwram, sizeof g->iwram));
        if (picture && (every ? !((frame + 1) % every) : frame + 1 == frames)) {
            char path[4096];
            snprintf(path, sizeof path, "%s%05lu.ppm", picture, frame + 1);
            if (!write_picture(g, path)) fprintf(stderr, "%s: not written\n", path);
        }
    }
    double seconds = (double)(clock() - begin) / CLOCKS_PER_SEC;
    const uint32_t scalars[] = {g->now, g->cpu.cpsr, g->ie, g->pending, g->ime, g->vcount,
                                g->dispcnt, g->dispstat, g->waitcnt};
    state = hash(state, g->cpu.r, sizeof g->cpu.r);
    state = hash(state, g->cpu.bank, sizeof g->cpu.bank);
    state = hash(state, scalars, sizeof scalars);
    state = hash(state, g->io, sizeof g->io);
    state = hash(state, g->ewram, sizeof g->ewram);
    state = hash(state, g->iwram, sizeof g->iwram);
    state = hash(state, g->palette, sizeof g->palette);
    state = hash(state, g->vram, sizeof g->vram);
    state = hash(state, g->oam, sizeof g->oam);
    state = hash(state, g->save, sizeof g->save);
    printf("frames=%" PRIu64 " steps=%" PRIu64 " state=%016" PRIx64 " images=%016" PRIx64
           " sound=%016" PRIx64 "\n", g->frames, g->steps, state, images, samples);
    if (g->hle_missing || g->hle_lost)
        printf("BIOS services missing=%08" PRIx32 " lost=%u\n", g->hle_missing, g->hle_lost);
    fprintf(stderr, "%.2f s, %.0f frames/s\n", seconds, seconds > 0 ? frames / seconds : 0);
#ifdef M0_GBA_AOT
    gba_aot_report(stdout, g);
#endif
    if (code_path && !gba_code_save(code, code_path)) {
        fprintf(stderr, "Unable to write %s\n", code_path);
        return 1;
    }
    gba_code_free(code);
    int ok = played && (!trace || !fclose(trace)) && (!sound || !fclose(sound));
    if (dump_path) ok &= write_file(dump_path, g->iwram, sizeof g->iwram);
    if (save_path && g->save_dirty) ok &= write_file(save_path, g->save, gba_save_size(g));
    free(g);
    free(rom);
    free(bios);
    free(input);
    return !ok;
}
