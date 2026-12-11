/* One loop for every console: window, sound, pad, pacing, input scripts. */
#include "m0boy/machine.h"
#include "m0boy/play.h"
#include "pc_frontend.h"
#include "pc_input.h"
#include "gbl_cart.h"
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

extern const M0Machine m0_machine_nes, m0_machine_pce, m0_machine_ngp, m0_machine_gg, m0_machine_sms,
    m0_machine_sg1000, m0_machine_msx, m0_machine_snes, m0_machine_ws, m0_machine_md,
    m0_machine_neogeo;
#include "gb_shapes.h"

static const struct { const char *extension; const M0Machine *machine; } machines[] = {
    {".nes", &m0_machine_nes}, {".pce", &m0_machine_pce},  {".ngp", &m0_machine_ngp},
    {".ngc", &m0_machine_ngp}, {".gg", &m0_machine_gg},    {".sms", &m0_machine_sms},
    {".sg", &m0_machine_sg1000},  {".gb", NULL},                {".gbc", NULL}, /* by cartridge header */
    {".sfc", &m0_machine_snes},   {".smc", &m0_machine_snes},   {".ws", &m0_machine_ws},
    {".wsc", &m0_machine_ws},     {".md", &m0_machine_md},      {".gen", &m0_machine_md},
    {".rom", &m0_machine_msx},    {".mx1", &m0_machine_msx},    {".zip", &m0_machine_neogeo},
};

static int extension_index(const char *path) {
    const char *dot = strrchr(path, '.');
    for (size_t i = 0; dot && i < sizeof machines / sizeof *machines; i++)
        if (!strcasecmp(dot, machines[i].extension)) return (int)i;
    return -1;
}

int m0boy_can_play(const char *path) { return extension_index(path) >= 0; }

static const M0Machine *gb_machine_for(const uint8_t *rom, size_t size) {
    unsigned mbc;
    uint32_t eram;
    if (size < 0x150 || !gbl_cart_shape(rom, &mbc, &eram)) return NULL;
    for (size_t i = 0; i < sizeof gb_shapes / sizeof *gb_shapes; i++)
        if (gb_shapes[i].mbc == mbc && gb_shapes[i].eram == eram) return gb_shapes[i].machine;
    return NULL;
}

static uint8_t *read_file(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    uint8_t *data = NULL;
    long n = fseek(f, 0, SEEK_END) ? -1 : ftell(f);
    if (n > 0 && n <= 64 << 20 && !fseek(f, 0, SEEK_SET) && (data = malloc((size_t)n)) &&
        fread(data, 1, (size_t)n, f) != (size_t)n) {
        free(data);
        data = NULL;
    }
    fclose(f);
    *size = data ? (size_t)n : 0;
    return data;
}

static int write_ppm(const char *path, M0Picture p) {
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    fprintf(f, "P6\n%u %u\n255\n", p.width, p.height);
    for (unsigned y = 0; y < p.height; y++)
        for (unsigned x = 0; x < p.width; x++) {
            const uint32_t c = p.pixels[y * p.stride + x];
            const uint8_t rgb[3] = {(uint8_t)(c >> 16), (uint8_t)(c >> 8), (uint8_t)c};
            fwrite(rgb, 1, 3, f);
        }
    return fclose(f) == 0;
}

/* A state file: the magic, the machine's id, then what state_io streams. */
typedef struct { FILE *f; size_t bytes; int failed; } StateFile;

static void state_count(void *data, uint32_t bytes, void *ctx) {
    (void)data;
    ((StateFile *)ctx)->bytes += bytes;
}
static void state_write(void *data, uint32_t bytes, void *ctx) {
    StateFile *s = ctx;
    s->failed |= fwrite(data, 1, bytes, s->f) != bytes;
}
static void state_read(void *data, uint32_t bytes, void *ctx) {
    StateFile *s = ctx;
    s->failed |= fread(data, 1, bytes, s->f) != bytes;
}

static void state_header(const M0Machine *m, char header[16]) {
    memset(header, 0, 16);
    snprintf(header, 16, "M0ST %s", m->id);
}

static int state_save(const M0Machine *m, const char *path) {
    StateFile s = {m->state_io ? fopen(path, "wb") : NULL, 0, 0};
    if (!s.f) return 0;
    char header[16];
    state_header(m, header);
    state_write(header, sizeof header, &s);
    m->state_io(state_write, &s, 0);
    return !(fclose(s.f) | s.failed);
}

/* the file is checked whole before the machine is touched */
static int state_load(const M0Machine *m, const char *path) {
    StateFile s = {m->state_io ? fopen(path, "rb") : NULL, 0, 0};
    if (!s.f) return 0;
    char header[16], found[16];
    state_header(m, header);
    m->state_io(state_count, &s, 0);
    const int ok = !fseek(s.f, 0, SEEK_END) && ftell(s.f) == (long)(sizeof header + s.bytes) &&
                   !fseek(s.f, 0, SEEK_SET) && fread(found, 1, sizeof found, s.f) == sizeof found &&
                   !memcmp(found, header, sizeof header);
    if (ok) m->state_io(state_read, &s, 1);
    fclose(s.f);
    return ok && !s.failed;
}

int m0boy_play(int argc, char **argv) {
    const char *rom_path = NULL, *ppm = NULL, *input_path = NULL;
    const char *load_state = NULL, *save_state = NULL;
    unsigned limit = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--frames") && i + 1 < argc) limit = (unsigned)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--ppm") && i + 1 < argc) ppm = argv[++i];
        else if (!strcmp(argv[i], "--input") && i + 1 < argc) input_path = argv[++i];
        else if (!strcmp(argv[i], "--load-state") && i + 1 < argc) load_state = argv[++i];
        else if (!strcmp(argv[i], "--save-state") && i + 1 < argc) save_state = argv[++i];
        else if (argv[i][0] != '-' && !rom_path) rom_path = argv[i];
        else rom_path = "", i = argc;
    }
    if (!rom_path || !*rom_path) {
        fprintf(stderr, "usage: m0boy ROM [--frames N] [--ppm FILE] [--input FILE]\n"
                        "       [--load-state FILE] [--save-state FILE]\n"
                        "in the window: F5 saves, F6 next slot, F7 loads, F8 filter, F11 full screen,\n"
                        "F12 screenshot, P pause, Tab fast forward\n");
        return 2;
    }
    const int kind = extension_index(rom_path);
    if (kind < 0) {
        fprintf(stderr, "m0boy: cannot play %s yet; to recompile it: deepeel ROM\n", rom_path);
        return 2;
    }
    const M0Machine *m = machines[kind].machine;
    const char *why = "refused";
    int loaded;
    if (m && m->load_path) loaded = m->load_path(rom_path, &why);
    else {
        size_t size;
        uint8_t *rom = read_file(rom_path, &size);
        if (!rom) { perror(rom_path); return 1; }
        if (!m) m = gb_machine_for(rom, size);
        if (!m) { fprintf(stderr, "m0boy: %s: unsupported cartridge mapper\n", rom_path); free(rom); return 1; }
        loaded = m->load(rom, size, &why);
        free(rom);
    }
    if (!loaded) { fprintf(stderr, "m0boy: %s: %s\n", rom_path, why); return 1; }
    if (load_state && !state_load(m, load_state)) {
        fprintf(stderr, "m0boy: %s: not a state of this %s game\n", load_state, m->name);
        return 1;
    }
    pc_input_t script = {0};
    if (input_path && !pc_input_load(&script, input_path, m->buttons, m->button_count)) return 2;

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS | SDL_INIT_TIMER)) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    char title[64];
    snprintf(title, sizeof title, "m0boy %s", m->name);
    M0Picture p = m->picture();
    PcFrontend pc = {0};
    if (!pc_frontend_open(&pc, title, p.width ? p.width : 256, p.height ? p.height : 224)) {
        SDL_Quit();
        return 1;
    }
    SDL_AudioSpec want = {.freq = (int)m->audio_rate, .format = AUDIO_S16SYS, .channels = 2, .samples = 1024};
    SDL_AudioDeviceID audio = SDL_OpenAudioDevice(NULL, 0, &want, NULL, 0);
    if (audio) SDL_PauseAudioDevice(audio, 0);

    static int16_t pcm[8192];
    uint64_t samples_due = 0, deadline_ns = SDL_GetTicks64() * 1000000u;
    for (unsigned frame = 0; !limit || frame < limit; frame++) {
        pc_frontend_poll(&pc, 1);
        if (pc.quit) break;
        const unsigned commands = pc_frontend_take_commands(&pc);
        if (commands) { /* slot 0 is ROM.state, slot N is ROM.stateN */
            char path[4096];
            snprintf(path, sizeof path, pc.slot ? "%s.state%u" : "%s.state", rom_path, pc.slot);
            if (commands & PC_CMD_SAVE)
                fprintf(stderr, "m0boy: %s %s\n", state_save(m, path) ? "saved" : "cannot save", path);
            if (commands & PC_CMD_LOAD)
                fprintf(stderr, "m0boy: %s %s\n", state_load(m, path) ? "loaded" : "cannot load", path);
        }
        m->run_frame(m->map_pad(pc_frontend_buttons(&pc)) | pc_input_keys(&script, frame));
        /* the fraction of a sample carries over, so the rate is exact */
        samples_due += (uint64_t)m->audio_rate * m->frame_ns;
        unsigned count = (unsigned)(samples_due / 1000000000u);
        samples_due %= 1000000000u;
        if (count > sizeof pcm / sizeof *pcm / 2) count = sizeof pcm / sizeof *pcm / 2;
        m->audio(pcm, count);
        /* never more than a few frames of sound waiting */
        if (audio && SDL_GetQueuedAudioSize(audio) < m->audio_rate / 5 * 4) SDL_QueueAudio(audio, pcm, count * 4);
        p = m->picture();
        if (!pc_frontend_present(&pc, p.pixels, p.width, p.height, p.stride)) break;
        if (limit) continue; /* a bounded run is a test: as fast as it goes */
        if (pc.fast) {
            deadline_ns = SDL_GetTicks64() * 1000000u;
            continue;
        }
        deadline_ns += m->frame_ns;
        const uint64_t now_ns = SDL_GetTicks64() * 1000000u;
        if (deadline_ns > now_ns) SDL_Delay((uint32_t)((deadline_ns - now_ns) / 1000000u));
        else if (now_ns - deadline_ns > 100000000u) deadline_ns = now_ns;
    }
    int ok = !ppm || write_ppm(ppm, m->picture());
    if (save_state && !state_save(m, save_state)) {
        fprintf(stderr, "m0boy: cannot save %s\n", save_state);
        ok = 0;
    }
    if (audio) SDL_CloseAudioDevice(audio);
    pc_frontend_close(&pc);
    SDL_Quit();
    return !ok;
}
