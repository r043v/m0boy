#include "neogeo_rom.h"
#include "neogeo_bios_hle.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#ifdef NEOGEO_HOST_SDL
#include "pc_frontend.h"
#endif

/* ---- HLE BIOS freeze and differential check ---------------------------- */

/* NGB3: whole-machine snapshot at the game's first instruction, the state the
 * official BIOS leaves at game start (the HLE boot source and its reference). */
static int write_freeze(NgMachine *m, const char *path)
{
    NgSnapshot snap;
    ng_save(m, &snap);
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    int ok = fwrite("NGB3", 1, 4, f) == 4;
    const uint64_t fields[] = {ng_state(m)->cycle, ng_state(m)->frame,
                               ng_state(m)->frame_phase};
    for (unsigned i = 0; i < 3; ++i) {
        uint64_t v = fields[i];
        uint8_t le[8];
        for (unsigned k = 0; k < 8; ++k) le[k] = (uint8_t)(v >> (8 * k));
        ok = ok && fwrite(le, 1, 8, f) == 8;
    }
    ok = ok && fwrite(&snap, sizeof snap, 1, f) == 1;
    ok = !fclose(f) && ok;
    fprintf(stderr, "neogeo_host: freeze %s at frame %llu (cycle %llu)\n", path,
            (unsigned long long)ng_state(m)->frame, (unsigned long long)ng_state(m)->cycle);
    return ok;
}

typedef struct { int armed; uint32_t entry_pc; NgMachine *m; const char *entry_dump; } FreezeWatch;

static void freeze_observe(void *user, const NgEvent *e)
{
    FreezeWatch *w = user;
    if (w->armed || e->kind != NG_EXEC || e->device != NG_MAIN || e->domain != NG_P) return;
    if (e->address < 0x80) return;
    w->armed = 1;   /* the BIOS jumped into the game: first cart instruction */
    w->entry_pc = e->address;
    if (w->entry_dump && w->m) {   /* debug: dump the state at the hand-off */
        NgSnapshot snap;
        ng_save(w->m, &snap);
        FILE *f = fopen(w->entry_dump, "wb");
        if (f) { fwrite(&snap, sizeof snap, 1, f); fclose(f); }
        fprintf(stderr, "neogeo_host: entry dump %s pc=%06x frame=%llu cycle=%llu\n",
                w->entry_dump, e->address,
                (unsigned long long)ng_state(w->m)->frame,
                (unsigned long long)ng_state(w->m)->cycle);
    }
}

/* divergence forensics: which machine writes the contested WRAM bytes, when */
typedef struct { FILE *f; char tag; } ProbeCtx;

static void wram_probe(void *user, const NgEvent *e)
{
    ProbeCtx *p = user;
    if (e->kind == NG_IRQ_RAISE && e->device == NG_VIDEO)
        fprintf(p->f, "%c irq-raise cycle %llu src %u\n", p->tag,
                (unsigned long long)e->cycle, e->address);
    if (e->kind != NG_WRITE || e->address < 0x10F200 || e->address >= 0x10FF00) return;
    fprintf(p->f, "%c frame? cycle %llu %06x <- %0*x (%u b)\n", p->tag,
            (unsigned long long)e->cycle, e->address, e->size * 2, e->value, e->size);
}

/* the first differing byte of two snapshots, described */
static int snapshot_diff(const NgSnapshot *a, const NgSnapshot *b, uint32_t *at)
{
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    size_t size = offsetof(NgSnapshot, sound) + sizeof a->sound;
    for (size_t i = 0; i < size; ++i)
        if (x[i] != y[i]) {
            *at = (uint32_t)i;
            return 1;
        }
    return 0;
}

static int bios_check(NgRoms *roms, const NgBiosVariant *v, unsigned frames, const char *profile)
{
    fprintf(stderr, "neogeo_host: cart p-crc %08x (%u bytes)\n",
            (unsigned)crc32(0, roms->p.bytes, roms->p.size), roms->p.size);
    NgMachine *real = ng_create(roms);
    NgMachine *hle = ng_create(roms);
    int ok = real && hle;
    /* NG_HLE_BOOT_LATE=1: enable/boot the HLE only after the real arm, to
     * bisect whether the pre-boot perturbs the real machine's timing */
    int late = getenv("NG_HLE_BOOT_LATE") != NULL;
    if (profile) {
        /* compare from a captured post-menu game state instead of the reset
         * boot: both machines load the same NGB2 profile, only the HLE
         * services differ from the real BIOS for the frames that follow */
        if (ok && !ng_bios_hle_enable(hle, v)) ok = 0;
        if (ok && (!ng_boot_profile(real, profile, NULL) ||
                   !ng_boot_profile(hle, profile, NULL))) {
            fprintf(stderr, "neogeo_host: cannot load check profile %s\n", profile);
            ok = 0;
        }
        if (ok) fprintf(stderr, "neogeo_host: check from profile %s\n", profile);
    } else if (ok && !late && (!ng_bios_hle_enable(hle, v) || !ng_bios_hle_boot(hle))) {
        fprintf(stderr, "neogeo_host: no HLE boot state for %s\n", v->name);
        ok = 0;
    }
    /* both machines start on the game's first instruction: the real one by
     * booting the BIOS from reset (deterministic, no input), the HLE one from
     * its frozen state */
    if (ok && !profile) {
        FreezeWatch watch = {0};
        ng_observe(real, freeze_observe, &watch);
        while (!watch.armed && ng_frame(real)) ;
        ng_observe(real, NULL, NULL);
        ok = watch.armed;
        if (!ok) fprintf(stderr, "neogeo_host: the BIOS never reached the game\n");
    }
    /* NG_PROBE_WRAM: log every WRAM write in 0x10F200-0x10F400 from both
     * machines over the compared frames (divergence forensics, not a feature) */
    FILE *probe = getenv("NG_PROBE_WRAM") ? fopen(getenv("NG_PROBE_WRAM"), "w") : NULL;
    ProbeCtx pr = {probe, 'R'}, ph = {probe, 'H'};
    if (probe) {
        ng_observe(real, wram_probe, &pr);
        ng_observe(hle, wram_probe, &ph);
    }
    if (late && !profile && (!ng_bios_hle_enable(hle, v) || !ng_bios_hle_boot(hle))) {
        fprintf(stderr, "neogeo_host: no HLE boot state for %s\n", v->name);
        ok = 0;
    }
    if (probe)
        fprintf(probe, "# arm real cycle %llu frame %u | hle cycle %llu frame %u\n",
                (unsigned long long)ng_state(real)->cycle, (unsigned)ng_state(real)->frame,
                (unsigned long long)ng_state(hle)->cycle, (unsigned)ng_state(hle)->frame);
    if (getenv("NG_CHECK_INIT")) {   /* initial states after arming: are they the same point? */
        NgSnapshot a, b;
        ng_save(real, &a); ng_save(hle, &b);
        unsigned n = 0;
        for (uint32_t i = 0; i < sizeof a; ++i)
            if (((uint8_t *)&a)[i] != ((uint8_t *)&b)[i]) {
                if (n++ < 12) fprintf(stderr, "NG_CHECK_INIT diff +%06x real %02x hle %02x\n",
                                      i, ((uint8_t *)&a)[i], ((uint8_t *)&b)[i]);
            }
        fprintf(stderr, "NG_CHECK_INIT %u differing bytes (real cycle %llu frame %u, hle cycle %llu frame %u)\n",
                n, (unsigned long long)a.board.cycle, (unsigned)a.board.frame,
                (unsigned long long)b.board.cycle, (unsigned)b.board.frame);
    }
    for (unsigned f = 0; ok && f < frames; ++f) {
        if (!ng_frame(real) || !ng_frame(hle)) { fprintf(stderr, "frame %u: a machine halted\n", f); ok = 0; break; }
        if (probe)
            fprintf(probe, "# frame %u real cycle %llu hle cycle %llu (drift %lld)\n", f,
                    (unsigned long long)ng_state(real)->cycle, (unsigned long long)ng_state(hle)->cycle,
                    (long long)(ng_state(hle)->cycle - ng_state(real)->cycle));
        NgSnapshot a, b;
        ng_save(real, &a);
        ng_save(hle, &b);
        uint32_t at = 0;
        int d = snapshot_diff(&a, &b, &at);
        if (getenv("NG_CHECK_DRIFT"))
            fprintf(stderr, "NG_CHECK_DRIFT frame %u real %llu hle %llu drift %lld pc %06x/%06x\n",
                    f, (unsigned long long)a.board.cycle, (unsigned long long)b.board.cycle,
                    (long long)(b.board.cycle - a.board.cycle), a.main.pc, b.main.pc);
        if (getenv("NG_PROBE_STATE")) {
            fprintf(stderr, "frame %u:", f);
            for (unsigned i = 0xFD94; i < 0xFDB0; ++i) fprintf(stderr, " %02x/%02x", a.board.wram[i], b.board.wram[i]);
            fprintf(stderr, " | fee8:");
            for (unsigned i = 0xFEE8; i < 0xFEF8; ++i) fprintf(stderr, " %02x/%02x", a.board.wram[i], b.board.wram[i]);
            fprintf(stderr, " | sram14: %02x/%02x d=%d at=%u\n", a.board.sram[0x14], b.board.sram[0x14], d, at);
        }
        if (d) {
            unsigned shown = 0;
            fprintf(stderr, "neogeo_host: bios-check diverged at frame %u\n", f);
            for (uint32_t i = 0; i < sizeof a && shown < 8; ++i)
                if (((uint8_t *)&a)[i] != ((uint8_t *)&b)[i]) {
                    const char *area = i < 0x10000 ? "wram" : i < 0x20000 ? "sram"
                                     : i < 0x20800 ? "zram" : i < 0x22000 ? "palette"
                                     : i < 0x2D000 ? "vram" : "cpu/board";
                    uint32_t off = i < 0x10000 ? i : i < 0x20000 ? i - 0x10000
                                 : i < 0x20800 ? i - 0x20000 : i < 0x22000 ? (i - 0x22000) / 2
                                 : i < 0x2D000 ? (i - 0x22000 - 0x10000) / 2 : i;
                    fprintf(stderr, "  %s+%06x real %02x hle %02x\n", area, off,
                            ((uint8_t *)&a)[i], ((uint8_t *)&b)[i]);
                    ++shown;
                }
            ok = 0;
            break;
        }
    }
    if (ok) fprintf(stderr, "neogeo_host: bios-check %s: %u frames bit-identical\n", v->name, frames);
    if (probe) { ng_observe(real, NULL, NULL); ng_observe(hle, NULL, NULL); fclose(probe); }
    ng_destroy(real);
    ng_destroy(hle);
    return ok;
}

static int write_picture(NgMachine *m, const char *path)
{
    uint32_t *pixels = malloc(NG_WIDTH * NG_HEIGHT * sizeof *pixels);
    FILE *f = pixels ? fopen(path, "wb") : NULL;
    if (!f) { free(pixels); return 0; }
    const uint32_t *picture = ng_picture(m);
    if (picture) memcpy(pixels, picture, NG_WIDTH * NG_HEIGHT * sizeof *pixels);
    else ng_render(m, pixels);
    fprintf(f, "P6\n%d %d\n255\n", NG_WIDTH, NG_HEIGHT);
    for (unsigned i = 0; i < NG_WIDTH * NG_HEIGHT; ++i) {
        uint32_t p = pixels[i];
        uint8_t rgb[] = {(uint8_t)(p >> 16), (uint8_t)(p >> 8), (uint8_t)p};
        if (fwrite(rgb, 1, 3, f) != 3) break;
    }
    int ok = !ferror(f);
    if (fclose(f)) ok = 0;
    free(pixels);
    return ok;
}

#ifdef NEOGEO_HOST_SDL
enum { PCM_FRAME_SAMPLES = NG_FRAME_CYCLES / 216 + 2 };

typedef struct {
    int16_t samples[PCM_FRAME_SAMPLES * 2];
    unsigned count;
} NgPcmFrame;

static void collect_pcm(void *user, int16_t left, int16_t right)
{
    NgPcmFrame *frame = user;
    if (frame->count + 2 > sizeof frame->samples / sizeof frame->samples[0]) return;
    frame->samples[frame->count++] = left;
    frame->samples[frame->count++] = right;
}

static int play(NgMachine *m, unsigned *frame, unsigned limit, int input_trace)
{
    PcFrontend pc = {0};
#ifdef __linux__
    /* Prefer the kernel input mapping, including the 8BitDo D-input mode. */
    SDL_SetHintWithPriority(SDL_HINT_JOYSTICK_HIDAPI, "0", SDL_HINT_DEFAULT);
#endif
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER) != 0) {
        fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return 0;
    }
    if (!pc_frontend_open(&pc, "m0boy | Top Hunter (Neo Geo MVS)", NG_WIDTH, NG_HEIGHT)) {
        SDL_Quit();
        return 0;
    }
    SDL_AudioDeviceID device = 0;
    NgPcmFrame pcm = {0};
    int audio_started = 0;
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) == 0) {
        SDL_AudioSpec format = {.freq = NG_PCM_RATE, .format = AUDIO_S16SYS,
                               .channels = 2, .samples = 1024};
        device = SDL_OpenAudioDevice(NULL, 0, &format, NULL, 0);
    }
    if (device) ng_pcm(m, collect_pcm, &pcm);
    else fprintf(stderr, "SDL audio: %s\n", SDL_GetError());
    SDL_GameController *previous_pad = NULL;
    SDL_Joystick *previous_joystick = NULL;
    uint64_t deadline = SDL_GetPerformanceCounter();
    uint64_t interval = SDL_GetPerformanceFrequency() * NG_FRAME_CYCLES / 12000000;
    int ok = 1;
    while ((!limit || *frame < limit) && ok) {
        pc_frontend_poll(&pc, 1);
        if (pc.quit) break;
        if (pc.pad && pc.pad != previous_pad)
            fprintf(stderr, "Gamepad: %s\n", SDL_GameControllerName(pc.pad));
        else if (!pc.pad && pc.joystick && pc.joystick != previous_joystick)
            fprintf(stderr, "Joystick: %s\n", SDL_JoystickName(pc.joystick));
        previous_pad = pc.pad;
        previous_joystick = pc.joystick;
        uint16_t buttons = pc_frontend_buttons(&pc);
        NgInputs *in = &ng_state(m)->input;
        uint8_t pad = (uint8_t)(buttons & 0x7f) | ((buttons & PC_D) ? 0x80 : 0);
        uint8_t coin = !!(buttons & (PC_SELECT | PC_L));
        uint8_t start = !!(buttons & PC_START);
        if (input_trace && (pad != in->p1 || coin != in->coins || start != in->starts))
            fprintf(stderr, "frame=%u pad=%02x coin=%u start=%u\n", *frame, pad, coin, start);
        in->p1 = pad;
        in->coins = coin;
        in->starts = start;
        pcm.count = 0;
        if (!(ok = ng_frame(m))) break;
        if (device && pcm.count) {
            if (SDL_QueueAudio(device, pcm.samples, pcm.count * sizeof pcm.samples[0]) < 0) {
                fprintf(stderr, "SDL audio: %s\n", SDL_GetError());
                ng_pcm(m, NULL, NULL);
                SDL_CloseAudioDevice(device);
                device = 0;
            } else if (!audio_started && SDL_GetQueuedAudioSize(device) >= 4096 * 4) {
                SDL_PauseAudioDevice(device, 0);
                audio_started = 1;
            }
        }
        ++*frame;
        const uint32_t *picture = ng_picture(m);
        if (picture) ok = pc_frontend_present(&pc, picture, NG_WIDTH, NG_HEIGHT, NG_WIDTH);
        deadline += interval;
        uint64_t now = SDL_GetPerformanceCounter();
        if (now < deadline)
            SDL_Delay((Uint32)((deadline - now) * 1000 / SDL_GetPerformanceFrequency()));
        else if (now - deadline > interval)
            deadline = now;
    }
    ng_pcm(m, NULL, NULL);
    if (device) SDL_CloseAudioDevice(device);
    pc_frontend_close(&pc);
    SDL_Quit();
    return ok;
}
#endif

int main(int argc, char **argv)
{
    const char *bios_entry = NULL, *picture = NULL, *boot_profile = NULL;
    const char *bios_key = NULL, *freeze_path = NULL, *hle_variant = NULL;
    const char *check_profile = NULL;
    unsigned frames = 0, check_frames = 0;
    int interactive = 0, input_trace = 0;
    if (argc < 3) goto usage;
    for (int i = 3; i < argc; ++i) {
        if (!strcmp(argv[i], "--bios-entry") && i + 1 < argc) bios_entry = argv[++i];
        else if (!strcmp(argv[i], "--bios-key") && i + 1 < argc) bios_key = argv[++i];
        else if (!strcmp(argv[i], "--boot-profile") && i + 1 < argc) boot_profile = argv[++i];
        else if (!strcmp(argv[i], "--play")) interactive = 1;
        else if (!strcmp(argv[i], "--input-trace")) input_trace = 1;
        else if (!strcmp(argv[i], "--ppm") && i + 1 < argc) picture = argv[++i];
        else if (!strcmp(argv[i], "--bios-freeze") && i + 1 < argc) freeze_path = argv[++i];
        else if (!strcmp(argv[i], "--check-profile") && i + 1 < argc) check_profile = argv[++i];
        else if (!strcmp(argv[i], "--bios-check") && i + 1 < argc) {
            char *end;
            errno = 0;
            unsigned long n = strtoul(argv[++i], &end, 10);
            if (errno || *end || !n || n > 100000) goto usage;
            check_frames = (unsigned)n;
        }
        else if (!strncmp(argv[i], "--bios-hle", 10) && (!argv[i][10] || argv[i][10] == '=')) {
            hle_variant = argv[i][10] == '=' ? argv[i] + 11 : "";
        }
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) {
            char *end;
            errno = 0;
            unsigned long n = strtoul(argv[++i], &end, 10);
            if (errno || *end || !n || n > UINT32_MAX) goto usage;
            frames = (unsigned)n;
        } else goto usage;
    }
    if (input_trace && !interactive) goto usage;
#ifndef NEOGEO_HOST_SDL
    if (interactive) {
        fprintf(stderr, "neogeo_host: --play requires an SDL2 build\n");
        return 2;
    }
#endif
    if (!interactive && !frames && !freeze_path && !check_frames) frames = 300;
    NgRoms rom;
    char error[256];
    if (!ng_cart_load(&rom, argv[1], argv[2], bios_key, bios_entry, error, sizeof error)) {
        fprintf(stderr, "neogeo_host: %s\n", error);
        return 1;
    }
    if (check_frames) {
        const NgBiosVariant *v = ng_bios_variant(hle_variant);
        if (!v) { fprintf(stderr, "neogeo_host: unknown BIOS variant %s\n", hle_variant); ng_roms_free(&rom); return 2; }
        int ok = bios_check(&rom, v, check_frames, check_profile);
        ng_roms_free(&rom);
        return ok ? 0 : 1;
    }
    NgMachine *m = ng_create(&rom);
    if (!m) { ng_roms_free(&rom); return 1; }
    if (freeze_path) {   /* boot the real BIOS, freeze at the game's first instruction */
        fprintf(stderr, "neogeo_host: cart p-crc %08x (%u bytes)\n",
                (unsigned)crc32(0, rom.p.bytes, rom.p.size), rom.p.size);
        FreezeWatch watch = {0};
        watch.m = m;
        watch.entry_dump = getenv("NG_FREEZE_ENTRY");
        if (getenv("NG_DUMP_RESET")) {
            NgSnapshot snap;
            ng_save(m, &snap);
            FILE *rf = fopen(getenv("NG_DUMP_RESET"), "wb");
            if (rf) { fwrite(&snap, sizeof snap, 1, rf); fclose(rf); }
            fprintf(stderr, "neogeo_host: reset dump %s\n", getenv("NG_DUMP_RESET"));
        }
        ng_observe(m, freeze_observe, &watch);
        unsigned f = 0;
        while (!watch.armed && f < 600 && ng_frame(m)) ++f;
        int ok = watch.armed && write_freeze(m, freeze_path);
        if (watch.armed) fprintf(stderr, "neogeo_host: game entry pc %06x\n", watch.entry_pc);
        ng_destroy(m);
        ng_roms_free(&rom);
        return ok ? 0 : 1;
    }
    if (hle_variant || getenv("NG_BIOS_HLE")) {   /* delivery path: no BIOS image executes */
        const NgBiosVariant *v = ng_bios_variant(hle_variant);
        if (!v) {
            fprintf(stderr, "neogeo_host: unknown BIOS variant %s\n", hle_variant);
            ng_destroy(m);
            ng_roms_free(&rom);
            return 2;
        }
        if (!ng_bios_hle_enable(m, v) || !ng_bios_hle_boot(m)) {
            fprintf(stderr, "neogeo_host: no frozen boot state for %s yet\n", v->name);
            ng_destroy(m);
            ng_roms_free(&rom);
            return 2;
        }
        /* the timing the HLE gained over the real BIOS boot: a movie runner
         * schedules movie frame F on machine frame F - boot_frames */
        uint32_t boot_frames; uint64_t boot_cycle;
        fprintf(stderr, "neogeo_host: hle bios variant: %s\n", ng_bios_hle_variant_name(m));
        if (ng_bios_hle_offset(m, &boot_frames, &boot_cycle))
            fprintf(stderr, "neogeo_host: hle boot offset: %u frames (cycle %llu) — schedule movie frame F on machine frame F-%u\n",
                    boot_frames, (unsigned long long)boot_cycle, boot_frames);
    }
    if (boot_profile && ((bios_entry && strcmp(bios_entry, "sp1-u2")) ||
                         !ng_boot_profile(m, boot_profile, NULL))) {
        fprintf(stderr, "neogeo_host: invalid US MVS v2 boot profile %s\n", boot_profile);
        ng_destroy(m);
        ng_roms_free(&rom);
        return 2;
    }
    unsigned f = 0;
    ng_scanout(m, interactive || picture);
    int ok;
#ifdef NEOGEO_HOST_SDL
    if (interactive) ok = play(m, &f, frames, input_trace);
    else
#endif
    {
        while (f < frames && ng_frame(m)) ++f;
        ok = f == frames;
    }
    NgMainState c;
    ng_main_state(m, &c);
    const z80_t *z = ng_sound_state(m);
    printf("frames=%u m68k_pc=%06" PRIx32 " z80_pc=%04x m68k_instructions=%" PRIu32
           " cycles=%" PRIu64 " faults=%u,%u\n",
           f, c.pc, z->pc, c.instructions, ng_state(m)->cycle, c.fault, z->fault);
    ok = ok && (!picture || write_picture(m, picture));
    ng_destroy(m);
    ng_roms_free(&rom);
    return ok ? 0 : 1;
usage:
    fprintf(stderr, "usage: neogeo_host cart.zip neogeo.zip [--bios-entry NAME] [--boot-profile FILE]\n"
                    "  [--bios-key NAME] [--bios-hle[=VARIANT]] [--bios-freeze FILE] [--bios-check FRAMES]\n"
                    "  [--check-profile FILE]\n"
                    "  [--play [--input-trace]] [--frames N] [--ppm FILE]\n");
    return 2;
}
