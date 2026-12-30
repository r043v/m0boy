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

/* --evlog: video writes in the format of `deepeel desync evdiff`. Their clock is
   the number of frames that read the keys, the same with and without lag. */
static FILE *evlog;
static size_t evlog_poll, evlog_from, evlog_to = SIZE_MAX;

static void log_video(uint32_t address, unsigned size, uint32_t value)
{
    if (evlog_poll >= evlog_from && evlog_poll <= evlog_to)
        fprintf(evlog, "ev f=%zu t=0 x=0 k=memw pc=00000000 a=%08" PRIx32 " b=%08x v=%08" PRIx32 "\n",
                evlog_poll, address, size, size == 4 ? value : value & ((1u << 8 * size) - 1));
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

static int readable(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (f) fclose(f);
    return f != NULL;
}

static int default_rom_path(const char *argv0, char *out, size_t size)
{
    const char *env = getenv("M0_GBA_ROM");
    if (env && *env) {
        snprintf(out, size, "%s", env);
        return 1;
    }
    char dir[4096];
    snprintf(dir, sizeof dir, "%s", argv0 ? argv0 : "");
    char *slash = strrchr(dir, '/');
    char *back = strrchr(dir, '\\');
    if (back && (!slash || back > slash)) slash = back;
    if (slash) *slash = 0;
    else snprintf(dir, sizeof dir, ".");
    if (!*dir) snprintf(dir, sizeof dir, "/");
    static const char *const from_exe[] = {"app/game.gba", "../app/game.gba", "../game.gba"};
    for (unsigned i = 0; i < sizeof from_exe / sizeof from_exe[0]; ++i) {
        snprintf(out, size, "%s/%s", dir, from_exe[i]);
        if (readable(out)) return 1;
    }
    static const char *const from_cwd[] = {"app/game.gba", "game.gba"};
    for (unsigned i = 0; i < sizeof from_cwd / sizeof from_cwd[0]; ++i) {
        if (readable(from_cwd[i])) {
            snprintf(out, size, "%s", from_cwd[i]);
            return 1;
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *bios_path = NULL, *input_path = NULL, *save_path = NULL, *picture = NULL;
    const char *trace_path = NULL, *code_path = NULL, *sound_path = NULL, *dump_path = NULL;
    const char *mgba_prefetch = NULL;
    const char *no_pixels = NULL;
    const char *polls_out = NULL, *polls_path = NULL, *evlog_path = NULL;
    const char *eeprom_cycles = NULL; /* old emulators stored at once: 0 replays their movies */
    const char *rom_path = NULL, *video_arg = NULL, *ppm_path = NULL;
    unsigned long frames = 600, every = 0;
    int play = 0, frames_given = 0, bad = 0, argi = 1;
    if (argc > 1 && argv[1][0] != '-') {
        rom_path = argv[1];
        argi = 2;
    }
    for (int i = argi; i < argc;) {
        const char *opt = argv[i];
        if (!strcmp(opt, "--play")) {
            play = 1;
            ++i;
            continue;
        }
        if (!strcmp(opt, "--interp")) { /* the recompiled code left aside */
            gba_interp_only = 1;
            ++i;
            continue;
        }
        if (i + 1 >= argc) { bad = 1; break; }
        const char *v = argv[i + 1];
        if (!strcmp(opt, "--bios")) bios_path = v;
        else if (!strcmp(opt, "--frames")) { frames = strtoul(v, NULL, 10); frames_given = 1; }
        else if (!strcmp(opt, "--input")) input_path = v;
        else if (!strcmp(opt, "--polls-out")) polls_out = v;
        else if (!strcmp(opt, "--polls")) polls_path = v;
        else if (!strcmp(opt, "--evlog")) evlog_path = v;
        else if (!strcmp(opt, "--evlog-polls")) {
            char *end;
            evlog_from = strtoull(v, &end, 10);
            evlog_to = *end == ':' ? strtoull(end + 1, NULL, 10) : evlog_from;
        }
        else if (!strcmp(opt, "--save")) save_path = v;
        else if (!strcmp(opt, "--picture")) picture = v;
        else if (!strcmp(opt, "--every")) every = strtoul(v, NULL, 10);
        else if (!strcmp(opt, "--trace")) trace_path = v;
        else if (!strcmp(opt, "--code") || !strcmp(opt, "--coverage")) code_path = v;
        else if (!strcmp(opt, "--sound")) sound_path = v;
        else if (!strcmp(opt, "--dump")) dump_path = v;
        else if (!strcmp(opt, "--eeprom-cycles")) eeprom_cycles = v;
        else if (!strcmp(opt, "--mgba-prefetch")) mgba_prefetch = v; /* 1 replays the movies of BizHawk */
        else if (!strcmp(opt, "--no-pixels")) no_pixels = v;
        else if (!strcmp(opt, "--video")) video_arg = v;
        else if (!strcmp(opt, "--ppm")) ppm_path = v;
        else { bad = 1; break; }
        i += 2;
    }
    char default_rom[4096];
    if (!rom_path && !bad) {
        if (default_rom_path(argv[0], default_rom, sizeof default_rom)) rom_path = default_rom;
        else bad = 1;
    }
    if (play && !frames_given) frames = 0;
#ifdef M0_GBA_SDL
    if (!play && (getenv("M0_FRAMES") || getenv("M0_PPM") || getenv("M0BOY_VIDEO") ||
                  video_arg || ppm_path))
        play = 1;
#endif
    if (!frames_given) {
        const char *e = getenv("M0_FRAMES");
        if (e) frames = strtoul(e, NULL, 10);
    }
    if (!ppm_path) ppm_path = getenv("M0_PPM");
    if (bad || !rom_path) {
        fprintf(stderr, "Usage: %s [ROM] [--play] [--interp] [--frames N] [--input MASKS] [--save FILE] [--bios FILE]\n"
                "  [--picture PREFIX [--every N]] [--trace FILE] [--sound FILE] [--dump FILE]\n"
                "  [--polls-out FILE] [--polls FILE]\n"
                "  [--evlog FILE] [--evlog-polls FIRST:LAST]\n"
                "  [--eeprom-cycles N] [--mgba-prefetch 1] [--no-pixels 1] [--video sdl|vulkan] [--ppm FILE]"
#ifdef M0_GBA_AOT
                " [--coverage MISSES]\n", argv[0]);
#else
                " [--coverage MAP]\n", argv[0]);
#endif
        return 1;
    }
    size_t rom_size, bios_size = 0, input_size = 0, save_size = 0;
    uint8_t *rom = read_file(rom_path, &rom_size);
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
        const char *dot = strrchr(rom_path, '.');
        int stem = dot && !strpbrk(dot, "/\\") ? (int)(dot - rom_path) : (int)strlen(rom_path);
        /* A movie starts from a blank backup and must not overwrite the
           player's: without --save it gets a file of its own, never read. */
        snprintf(beside, sizeof beside, input_path ? "%.*s.replay.sav" : "%.*s.sav",
                 stem, rom_path);
        save_path = beside;
    }
    if (mgba_prefetch) g->prefetch_mgba = *mgba_prefetch == '1';
    if (no_pixels) g->skip_pixels = *no_pixels == '1';
    if (eeprom_cycles) g->eeprom_cycles = (unsigned)strtoul(eeprom_cycles, NULL, 10);
    uint8_t *save = save_path && !(input_path && save_path == beside)
                        ? read_file(save_path, &save_size) : NULL;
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
    /* A movie holds one entry per video frame, lag frames included. A run
       without lag (--polls, the record of a faithful run) takes the next
       entry only after the game has read the keys. */
    FILE *polls = polls_out ? fopen(polls_out, "wb") : NULL;
    if (polls_path) {
        size_t polls_size = 0, kept = 0;
        uint8_t *record = read_file(polls_path, &polls_size);
        if (!record || (polls_out && !polls)) {
            fprintf(stderr, "Unable to read %s\n", polls_path);
            return 1;
        }
        for (size_t i = 0; i < polls_size && 2 * i + 1 < input_size; ++i)
            if (record[i]) {
                memmove(input + 2 * kept, input + 2 * i, 2);
                ++kept;
            }
        input_size = 2 * kept;
        free(record);
    }
#ifdef M0_GBA_SDL
    if (play) {
        char title[32];
        snprintf(title, sizeof title, "m0boy | %.12s", rom_size >= 0xac ? (char *)rom + 0xa0 : "GBA");
        played = gba_play(g, title, save_path, frames, input, input_size, polls_path != NULL,
                          video_arg, ppm_path);
        frames = 0;
    }
#else
    if (play) {
        fprintf(stderr, "This build has no window\n");
        return 1;
    }
#endif
    if (evlog_path) {
        evlog = fopen(evlog_path, "w");
        if (!evlog) {
            fprintf(stderr, "%s: not written\n", evlog_path);
            return 1;
        }
        fputs("#evlog v1 platform=gba\n#kind memw a=addr b=width v=value class=mem level=info\n", evlog);
        gba_video_log = log_video;
    }
    size_t entry = 0;
    clock_t begin = clock();
    for (unsigned long frame = 0; frame < frames; ++frame) {
        const size_t at = polls_path ? entry : frame;
        gba_keys(g, 2 * at + 1 < input_size ? number(input + 2 * at) & 1023 : 0);
        gba_keys_read = 0;
        evlog_poll = entry;
#ifndef M0_GBA_AOT
        while (code && !(g->attention & GBA_VBLANK)) {
            gba_code_add(code, g);
            gba_step(g);
        }
#endif
        gba_run_frame(g);
        entry += gba_keys_read;
        if (polls) fputc((int)gba_keys_read, polls);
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
    if (!play && ppm_path && !write_picture(g, ppm_path)) {
        fprintf(stderr, "%s: not written\n", ppm_path);
        played = 0;
    }
    if (polls) fclose(polls);
    if (evlog) {
        gba_video_log = NULL;
        fclose(evlog);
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
