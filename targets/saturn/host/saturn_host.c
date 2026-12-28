#include "saturn_uses.h"
#include "saturn_image.h"
#include "saturn_devices.h"
#if __has_include("m0_native_code.h")
#include "m0_native_code.h"
#else
#include "../../common/host/m0_native_code.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint32_t pc, hits; uint8_t code[16]; } BlockSample;
static BlockSample *samples;
static FILE *block_file;
static unsigned long long dropped_samples;

static void sample_block(uint32_t pc, const uint8_t *code)
{
    // Mix the first words too: overlays can share a logical PC.
    uint32_t word;
    memcpy(&word, code, sizeof word);
    unsigned i = ((pc ^ word) * 2654435761u) >> 16;
    for (unsigned j = 0; j < 32; ++j) {
        BlockSample *b = &samples[(i + j) & 65535];
        if (!b->hits) { b->pc = pc; memcpy(b->code, code, 16); }
        if (b->pc == pc && !memcmp(b->code, code, 16)) {
            if (b->hits != UINT32_MAX) ++b->hits;
            return;
        }
    }
    ++dropped_samples;
}

static void save_blocks(void)
{
    fprintf(block_file, "# deepeel saturn coverage v1: bank offset flags hits @address ~context\n");
    for (unsigned i = 0; i < 65536; ++i) {
        BlockSample *b = &samples[i];
        if (!b->hits) continue;
        unsigned long long hi = 0, lo = 0;
        for (unsigned j = 0; j < 8; ++j) { hi = hi << 8 | b->code[j]; lo = lo << 8 | b->code[8 + j]; }
        fprintf(block_file, "%02x %04x 21 %u @%08x ~%016llx ~%016llx\n",
                b->pc >> 14, b->pc & 0x3fff, b->hits, b->pc, hi, lo);
    }
    if (dropped_samples) fprintf(stderr, "block profile: %llu samples dropped (collisions)\n", dropped_samples);
    fclose(block_file);
    free(samples);
}

static uint8_t seen[65536], saved[65536];
static const char *code_profile_path;

void saturn_code_flush(void)
{
    if (!code_profile_path || !memcmp(saved, seen, sizeof seen)) return;
    char tmp[4120];
    int n = snprintf(tmp, sizeof tmp, "%s.new", code_profile_path);
    if (n < 0 || (size_t)n >= sizeof tmp) return;
    FILE *f = fopen(tmp, "w");
    if (!f) { fprintf(stderr, "Cannot merge code profile: %s\n", code_profile_path); return; }
    fprintf(f, "# deepeel saturn coverage v1: bank offset flags hits @address ~context\n");
    for (unsigned op = 0; op < 65536; op++)
        if (seen[op]) fprintf(f, "00 %04x 121 1 @00000000\n", op);
    int ok = !ferror(f) && fclose(f) == 0;
#ifdef _WIN32
    if (ok) ok = MoveFileExA(tmp, code_profile_path, MOVEFILE_REPLACE_EXISTING) != 0;
#else
    if (ok) ok = rename(tmp, code_profile_path) == 0;
#endif
    if (ok) memcpy(saved, seen, sizeof seen);
    else { remove(tmp); fprintf(stderr, "Cannot merge code profile: %s\n", code_profile_path); }
}
#include "saturn_vdp.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include "saturn_hle.h"
#include "saturn_nvram.h"
#include "saturn_pack.h"
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif
#ifdef SATURN_HOST_SDL
#include "saturn_window.h"
#include "saturn_ticks.h"
#include "saturn_desync.h"
#endif

static int read_number(const char *arg, uint32_t *value)
{
    char *end;
    errno = 0;
    const unsigned long v = strtoul(arg, &end, 0);
    if (errno || *end || end == arg || v > UINT32_MAX) return 0;
    *value = (uint32_t)v;
    return 1;
}

static uint32_t getenv_pc_from(void) { return 0; }
static unsigned g_watch_addr;
static void watch_access(void *user, SaturnAccess access, uint32_t addr, uint8_t value)
{
    const Saturn *s = user;
    static unsigned snd_seen, snd_shown;
    if (getenv("SATURN_WATCH_SND")) {   // sound RAM / SCSP accesses after the first N: the handshake the game polls
        const uint32_t p = saturn_physical(addr);
        if (p >= 0x05a00000u && p < 0x05c00000u && snd_seen++ > (unsigned)strtoul(getenv("SATURN_WATCH_SND"), NULL, 0) && snd_shown++ < 40)
            printf("snd %s %08x = %02x at pc=%08x\n", access == SATURN_READ ? "R" : "W", (unsigned)p, value, (unsigned)s->sh->cpu.pc);
    }
    static unsigned abus_seen;
    if (access == SATURN_READ && getenv("SATURN_WATCH_ABUS")) {   // A-bus (cartridge / NetLink modem) reads: first 40
        const uint32_t p = saturn_physical(addr);
        if (p >= 0x02000000u && p < 0x05000000u && abus_seen++ < 40) printf("A-bus read %08x at pc=%08x\n", (unsigned)addr, (unsigned)s->sh->cpu.pc);
    }
    if (getenv("SATURN_WATCH_UART")) {   // CS2 reads above the CD registers (the NetLink UART window): count and PCs
        const uint32_t p = saturn_physical(addr);
        static unsigned uart_n;
        if (p - 0x05895000u < 0x100u && (uart_n++ & 0x3f) == 0) printf("uart #%u %s %08x=%02x pc=%08x\n", uart_n, access == SATURN_READ ? "R" : "W", (unsigned)p, value, (unsigned)s->sh->cpu.pc);
    }
    if (access == SATURN_WRITE && g_watch_addr && saturn_physical(addr) - g_watch_addr < 2)
        printf("write %08x <- %02x at pc=%08x\n", (unsigned)addr, value, (unsigned)s->sh->cpu.pc);
}

static void report_traces(const Saturn *s)
{
#ifdef SATURN_TRACE_PROFILE
#define STAT(field) fprintf(stderr, " " #field "=%" PRIu64, s->trace_stats.field)
    fputs("master_traces", stderr);
    STAT(entries); STAT(candidates); STAT(potential); STAT(accepted); STAT(executed);
    STAT(budget); STAT(timing); STAT(deadline); STAT(slave); STAT(operands); STAT(changed);
    fputc('\n', stderr);
#undef STAT
#else
    (void)s;
#endif
}

// The disc of a delivered game: inside the executable, or next to it under its name.  `base` names the files written
// beside the player (saves, coverage).
static const char *own_disc(const char *argv0, char *base, size_t size)
{
    static char path[4096];
    size_t n = 0;
#ifdef _WIN32
    n = GetModuleFileNameA(NULL, path, sizeof path);
#else
    const ssize_t got = readlink("/proc/self/exe", path, sizeof path - 1);
    if (got > 0) n = (size_t)got;
#endif
    if (!n || n >= sizeof path - 16) n = (size_t)snprintf(path, sizeof path - 16, "%s", argv0);
    if (n >= sizeof path - 16) return NULL;
    path[n] = 0;
    const int inside = saturn_pack_probe(path);
    size_t stem = n;
    if (n > 4 && (!strcmp(path + n - 4, ".exe") || !strcmp(path + n - 4, ".EXE"))) stem -= 4;
    snprintf(base, size, "%.*s", (int)stem, path);
    if (inside) return path;
    static const char *const suffix[] = { ".satpack", ".cue", ".chd" };
    for (unsigned i = 0; i < sizeof suffix / sizeof *suffix; i++) {
        strcpy(path + stem, suffix[i]);
        FILE *f = fopen(path, "rb");
        if (f) { fclose(f); return path; }
    }
    return NULL;
}

/* --wav FILE: the machine's stereo output, 44.1 kHz 16-bit, of a run without a window. */
static void wav_sample(void *user, int16_t left, int16_t right)
{
    const uint8_t b[4] = { (uint8_t)left, (uint8_t)((uint16_t)left >> 8), (uint8_t)right, (uint8_t)((uint16_t)right >> 8) };
    fwrite(b, 1, sizeof b, user);
}

static void put32le(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}

/* The header is written over its place once the length is known. */
static int wav_header(FILE *f, uint32_t bytes)
{
    uint8_t h[44] = "RIFF....WAVEfmt \x10\0\0\0\1\0\2\0........\4\0\x10\0data";
    put32le(h + 4, bytes + 36u);
    put32le(h + 24, 44100u);
    put32le(h + 28, 176400u);
    put32le(h + 40, bytes);
    return fwrite(h, 1, sizeof h, f) == sizeof h;
}

/* The discs of the game, --disc adding to the first: F9 opens the lid, F9 again puts the next one in and closes it. */
#define MAX_DISCS 8
static struct { SaturnImage *image; const char *path[MAX_DISCS]; unsigned count, in; } discs;

static void lid(Saturn *s)
{
    if (!saturn_cd_lid_open(s)) {
        saturn_cd_open_lid(s);
        fprintf(stderr, "lid open (F9 closes it with disc %u of %u)\n", (discs.in + 1) % discs.count + 1, discs.count);
        return;
    }
    const unsigned next = (discs.in + 1) % discs.count;
    char error[256];
    if (next == discs.in || saturn_change_disc(s, discs.image, discs.path[next], error, sizeof error)) discs.in = next;
    else fprintf(stderr, "saturn_host: %s\n", error);
    saturn_cd_close_lid(s);
    fprintf(stderr, "lid closed: disc %u of %u\n", discs.in + 1, discs.count);
}

int main(int argc, char **argv)
{
    uint32_t addr = 0, entry = 0, steps = 100000;
    const char *ppm = NULL, *dump = NULL, *bios_path = NULL, *nvram = NULL, *pads_path = NULL, *wav_path = NULL, *cart_rom_path = NULL;
    int window = 0, interp_only = 0, sound = 1, headless = 0, cart_ram = 0, hle_auto = 0;
    SaturnBiosProfile profile = SATURN_BIOS_DEFAULT;
    static char own_base[4096];
    const int given = argc > 1 && strncmp(argv[1], "--", 2);
    const char *disc = given ? argv[1] : own_disc(argv[0], own_base, sizeof own_base);
    const char *base = given ? disc : own_base;
    if (!disc) goto usage;
    for (int i = given ? 2 : 1; i < argc; i += 2) {
        if (!strcmp(argv[i], "--interp")) { interp_only = 1; i--; continue; }
        if (!strcmp(argv[i], "--window")) { window = 1; i--; continue; }
        if (!strcmp(argv[i], "--mute")) { sound = 0; i--; continue; }
        if (!strcmp(argv[i], "--cart-ram-4m")) { cart_ram = SATURN_CART_RAM_32M; i--; continue; }
        if (!strcmp(argv[i], "--cart-ram-1m")) { cart_ram = SATURN_CART_RAM_8M; i--; continue; }   // a title that wants ID $5A
        if (i + 1 == argc) goto usage;
        if (!strcmp(argv[i], "--nvram")) { nvram = argv[i + 1]; continue; }
        if (!strcmp(argv[i], "--bios-hle")) {
            if (!strcmp(argv[i + 1], "auto") || !strcmp(argv[i + 1], "default")) hle_auto = 1;
            else if (saturn_hle_profile_exists(argv[i + 1])) profile = saturn_hle_profile_parse(argv[i + 1]);
            else {
                fprintf(stderr, "saturn_host: unknown HLE revision %s (", argv[i + 1]);
                for (unsigned k = 0; k < saturn_hle_profile_count(); k++)
                    fprintf(stderr, "%s%s", k ? ", " : "", saturn_hle_profile_desc_name(saturn_hle_profile_at(k)));
                fprintf(stderr, ", auto)\n");
                return 2;
            }
            continue;
        }
        if (!strcmp(argv[i], "--steps") || !strcmp(argv[i], "--ppm") || !strcmp(argv[i], "--dump")) headless = 1;
        if (!strcmp(argv[i], "--dump")) { dump = argv[i + 1]; continue; }
        if (!strcmp(argv[i], "--display")) {   // fit, fill, crop, integer (pc_frontend.h)
#ifdef _WIN32
            _putenv_s("M0BOY_DISPLAY", argv[i + 1]);
#else
            setenv("M0BOY_DISPLAY", argv[i + 1], 1);
#endif
            continue;
        }
        if (!strcmp(argv[i], "--bios")) { bios_path = argv[i + 1]; continue; }
        if (!strcmp(argv[i], "--cart-rom")) { cart_rom_path = argv[i + 1]; continue; }
        if (!strcmp(argv[i], "--disc")) {   // another disc of the game (F9 in the window)
            if (discs.count + 1 >= MAX_DISCS) goto usage;
            discs.path[++discs.count] = argv[i + 1];
            continue;
        }
        if (!strcmp(argv[i], "--wav")) { wav_path = argv[i + 1]; headless = 1; continue; }
        if (!strcmp(argv[i], "--ppm")) { ppm = argv[i + 1]; continue; }
        if (!strcmp(argv[i], "--pads")) { pads_path = argv[i + 1]; headless = 1; continue; }   // --pads FILE: replay a recorded pad timeline, frame by frame
        uint32_t *value = NULL;
        if (!strcmp(argv[i], "--load")) value = &addr;
        else if (!strcmp(argv[i], "--entry")) value = &entry;
        else if (!strcmp(argv[i], "--steps")) value = &steps;
        if (!value || !read_number(argv[i + 1], value)) goto usage;
    }

    SaturnImage image;
    char error[256];
    if (!saturn_image_open(&image, disc, addr, entry, error, sizeof error)) {
        fprintf(stderr, "%s\n", error);
        return 2;
    }
    image.cart_ram_enabled = cart_ram;
    if (cart_rom_path && !saturn_image_set_cart_rom(&image, cart_rom_path, error, sizeof error)) {
        fprintf(stderr, "saturn_host: %s\n", error);
        saturn_image_close(&image);
        return 2;
    }
    Saturn *s = malloc(sizeof *s);
    if (s) memset(s, 0, sizeof *s);
    if (s && bios_path) {   // optional real BIOS: boots through it, the disc image is the CD block's data
        FILE *bf = fopen(bios_path, "rb");
        uint8_t *bios = bf ? malloc(0x80000) : NULL;
        const size_t n = bios ? fread(bios, 1, 0x80000, bf) : 0;
        if (bf) fclose(bf);
        if (!n) { fprintf(stderr, "cannot read BIOS %s\n", bios_path); return 2; }
        s->bios = bios; s->bios_size = n;
    }
    if (!s || !saturn_boot(s, &image)) {
        fprintf(stderr, "cannot initialize Saturn\n");
        saturn_image_close(&image);
        free(s);
        return 2;
    }
    s->interp_only = interp_only;
    s->native_stats = getenv("SATURN_NATIVE_STATS") != NULL;
    // the mapped disc stays open for the whole run: the CD block reads its sectors from it
    uint32_t done = 0;
    // M0_PADS=file.pads: the pad timeline of a recorded run even without --pads (a window play, a measured run)
    if (!pads_path && getenv("M0_PADS")) pads_path = getenv("M0_PADS");
    // Formatted by default (the BIOS formats an empty backup RAM at power-on; the HLE answers the game's BUP calls on it);
    // SATURN_BACKUP_FORMAT=0 keeps it blank.
    const char *bfmt = getenv("SATURN_BACKUP_FORMAT");
    if (!bfmt || bfmt[0] != '0') {   // what the real BIOS leaves in the internal backup RAM
    // The BIOS formats an empty internal backup RAM at power-on: the even bytes read $FF, the data sits on the odd bytes
    // and the first 64 bytes spell "BackUpRam Format" four times (matches an empty Yabause save file).  A game that
    // finds it unformatted takes its first-run path.
    static const char tag[17] = "BackUpRam Format";
    for (unsigned i = 0; i < sizeof s->state.backup; i += 2) { s->state.backup[i] = 0xff; s->state.backup[i + 1] = 0; }
    for (unsigned i = 0; i < 64; i++) s->state.backup[i * 2 + 1] = (uint8_t)tag[i & 15];
    }
    if (profile || hle_auto) {
        if (hle_auto) {
            const char *chosen = NULL; int warning = 0;
            profile = saturn_hle_select_profile(&image, NULL, &chosen, &warning);
        }
        if (!image.sector_size || !image.disc) { fprintf(stderr, "--bios-hle needs a disc image\n"); return 2; }
        if (!saturn_hle_boot(s, &image, profile)) { fprintf(stderr, "--bios-hle boot failed\n"); return 2; }
    } else if (!bios_path) {   // no BIOS: the state it would have left
        if (image.sector_size && image.disc) {
            const char *chosen = NULL; int warning = 0;
            profile = saturn_hle_select_profile(&image, NULL, &chosen, &warning);
            if (!saturn_hle_boot(s, &image, profile)) { fprintf(stderr, "saturn_hle: boot failed\n"); return 2; }
        } else {
            saturn_hle_seed(s, NULL);
            s->sh->cpu.vbr = 0x06000000u;
            s->sh->cpu.sr = 0;
        }

    } else {
        s->state.smpc_time_set = 1;   // a set clock: no language or date dialog
    }
#ifdef SATURN_HOST_PLAYER
    // the player: a window unless a headless run was asked for, and saves kept next to the disc
    if (!headless) window = 1;
    char default_nvram[4096];
    if (window && !nvram && snprintf(default_nvram, sizeof default_nvram, "%s.nvram", base) < (int)sizeof default_nvram)
        nvram = default_nvram;
#else
    (void)headless;
#endif
#ifdef SATURN_PORT
    char found[4096];   // what the port meets untranslated, for its next generation
    if (snprintf(found, sizeof found, "%s.found.code", base) < (int)sizeof found) saturn_port_coverage(found);
#endif
    const char *blocks = getenv("SATURN_BLOCK_PROFILE");
    int profile_blocks = blocks && *blocks;
#ifdef SATURN_TRACE_PROFILE
    profile_blocks = 1;
#endif
    if (profile_blocks) {
        const char *cpu = getenv("SATURN_BLOCK_CPU");
        const char *first = getenv("SATURN_BLOCK_FIRST"), *end = getenv("SATURN_BLOCK_END");
        uint32_t lo = 0, hi = 0;
        if ((cpu && strcmp(cpu, "master") && strcmp(cpu, "slave")) ||
            (first && (!*first || !read_number(first, &lo))) || (end && (!read_number(end, &hi) || hi <= lo))) {
            fprintf(stderr, "block profile: expected master or slave and a nonempty frame interval\n");
            return 2;
        }
        s->block_cpu = cpu && !strcmp(cpu, "slave");
        s->block_first = lo;
        s->block_end = hi;
    }
    if (blocks && *blocks) {
        samples = calloc(65536, sizeof *samples);
        block_file = fopen(blocks, "w");
        if (!samples || !block_file || atexit(save_blocks)) return 2;
        s->block_sample = sample_block;
    }
    static char code_path[4096];
    code_profile_path = getenv("M0_CODE");
    if (!code_profile_path && window) {
        int n = snprintf(code_path, sizeof code_path, "%s-found.code", base);
        if (n < 0 || (size_t)n >= sizeof code_path) return 2;
        code_profile_path = code_path;
    }
    if (code_profile_path && *code_profile_path) {
        FILE *prior = fopen(code_profile_path, "r");
        if (prior) {
            char line[64];
            if (fgets(line, sizeof line, prior) && strstr(line, "coverage v1") && strstr(line, "saturn")) {
                while (fgets(line, sizeof line, prior)) {
                    unsigned bank, off, flags, hits;
                    if (sscanf(line, "%x %x %x %u", &bank, &off, &flags, &hits) == 4 && (flags & 0x100u) && off < 65536u)
                        seen[off] = 1;
                }
            }
            fclose(prior);
        }
        memcpy(saved, seen, sizeof seen);
        s->code_seen = seen;
        atexit(saturn_code_flush);
        fprintf(stderr, "Code profile: %s\n", code_profile_path);
    } else code_profile_path = NULL;
#ifdef SATURN_CODE_PROFILE
    // diagnostic build: every executed instruction of both SH-2, merged into one file for m0recomp
    const char *code_rows = getenv("SATURN_CODE_PROFILE");
    if (code_rows && *code_rows) {
        saturn_code_profile(code_rows);
        fprintf(stderr, "Code recompilation profile: %s\n", code_rows);
    }
#endif
    if (nvram && !saturn_nvram_load(s, nvram, !bios_path && !profile)) { perror(nvram); return 2; }
#ifdef SATURN_HOST_SDL
    if (window) {   // the image stays mapped: the CD block reads from it
        const char *name = strrchr(base, '/');
#ifdef _WIN32
        const char *back = strrchr(base, '\\');
        if (!name || (back && back > name)) name = back;
#endif
        discs.image = &image; discs.path[0] = disc; discs.count++;
        const int status = saturn_window_play(s, name ? name + 1 : base, sound, image.sector_size ? lid : NULL);
        if (nvram && !saturn_nvram_save(s, nvram)) { perror(nvram); return 2; }
        report_traces(s);
        return status;
    }
#else
    if (window) { fprintf(stderr, "saturn_host: built without SDL2\n"); return 2; }
#endif
    if (getenv("SATURN_WATCH_ADDR") || getenv("SATURN_WATCH_SND") || getenv("SATURN_WATCH_UART")) { g_watch_addr = getenv("SATURN_WATCH_ADDR") ? (unsigned)strtoul(getenv("SATURN_WATCH_ADDR"), NULL, 16) : 0; s->observe = watch_access; s->user = s; }
    if (getenv("SATURN_BOOT_SR")) s->state.sh2[0].cpu.sr = (uint32_t)strtoul(getenv("SATURN_BOOT_SR"), NULL, 16);
    if (getenv("SATURN_BOOT_IMS")) { const uint32_t v = (uint32_t)strtoul(getenv("SATURN_BOOT_IMS"), NULL, 16); for (int i = 0; i < 4; i++) saturn_poke(s, 0x25fe00a0u + i, v >> (24 - 8 * i)); }
    const int watch_sr = getenv("SATURN_WATCH_SR") != NULL;
    uint32_t last_sr = 0, shown = 0;
    const int pc_hist = getenv("SATURN_PC_HIST") != NULL, trace_ring = getenv("SATURN_TRACE_LAST") != NULL;
    const uint32_t pc_break = getenv("SATURN_PC_BREAK") ? (uint32_t)strtoul(getenv("SATURN_PC_BREAK"), NULL, 16) : 0; unsigned pb_shown = 0;
    const unsigned pc_from = getenv("SATURN_PC_FROM") ? (unsigned)strtoul(getenv("SATURN_PC_FROM"), NULL, 0) : 0;
    const unsigned pc_pages = getenv("SATURN_PC_PAGES") ? (unsigned)strtoul(getenv("SATURN_PC_PAGES"), NULL, 0) : 0; uint32_t last_pg = 0; unsigned pages_shown = 0;
    uint32_t ring_pc[64] = {0}, ring_pr[64] = {0}, ring_i = 0;
    static uint32_t hist_pc[4096], hist_n[4096]; unsigned nh = 0;
    const char *vdp1_thread = getenv("SATURN_VDP1_THREAD");   // "0": the VDP1 draws on the machine's own thread
    // the trials of SATURN_TICK_PADS run in forked copies, which do not have the thread
    saturn_vdp1_thread(s, !s->observe && !getenv("SATURN_TICK_PADS") && (!vdp1_thread || strcmp(vdp1_thread, "0")));
    FILE *wav = wav_path ? fopen(wav_path, "wb") : NULL;
    if (wav_path && (!wav || !wav_header(wav, 0))) { perror(wav_path); return 2; }
    if (wav) {
        if (s->observe) { fprintf(stderr, "saturn_host: --wav cannot run with SATURN_WATCH_*\n"); return 2; }
        s->user = wav;
        s->audio = wav_sample;
    }
    // SATURN_SCOUTS=DIR[:N]: the machine of a pad timeline every N frames (default 600), starting states for `deepeel saturn explore --scouts DIR`
    char scouts_dir[1024];
    const char *scouts = getenv("SATURN_SCOUTS");
    unsigned scout_every = 600;
    if (scouts) {
        snprintf(scouts_dir, sizeof scouts_dir, "%s", scouts);
        scouts = scouts_dir;
        char *colon = strrchr(scouts_dir, ':');
        if (colon && atoi(colon + 1) > 0) { scout_every = (unsigned)atoi(colon + 1); *colon = 0; }
    }
    // SATURN_FILE_USES=OUT[:EVERY]: where the files of the disc went during the pad timeline, sampled every 30 frames
    char uses_path[1024];
    unsigned uses_every = 30;
    SaturnUses *uses = NULL;
    if (getenv("SATURN_FILE_USES") && *getenv("SATURN_FILE_USES")) {
        snprintf(uses_path, sizeof uses_path, "%s", getenv("SATURN_FILE_USES"));
        char *colon = strrchr(uses_path, ':');
        if (colon && atoi(colon + 1) > 0) { uses_every = (unsigned)atoi(colon + 1); *colon = 0; }
        if (!pads_path) fprintf(stderr, "SATURN_FILE_USES needs --pads\n");
        else if (!(uses = saturn_uses_new())) { perror("SATURN_FILE_USES"); return 2; }
    }
    if (pads_path) {   // a recorded pad timeline: one record per video frame
        FILE *f = fopen(pads_path, "rb");
        if (!f) { perror(pads_path); return 2; }
        if (fseek(f, 0, SEEK_END)) return 2;
        const long bytes = ftell(f);
        rewind(f);
        if (bytes < 0 || bytes % 8) { fprintf(stderr, "saturn_host: %s is not a pad timeline (8 bytes per frame: mask, X, Y, R, L)\n", pads_path); return 2; }
        const uint64_t count = (uint64_t)bytes / 8, first = s->state.frame, started = time(NULL);
        fprintf(stderr, "pad timeline: %s, %" PRIu64 " frames\n", pads_path, count);
        Ticks ticks;
        if (!ticks_open(&ticks, s)) { fprintf(stderr, "saturn_host: SATURN_TICK_*: no time or scene address, or unreadable file\n"); return 2; }
        SaturnDesync desync;
        if (!saturn_desync_open(&desync)) { perror("saturn_host: DEEPEEL_REF_PIPE"); return 2; }
        for (uint64_t frame = 0; frame < count && s->state.frame == first + frame; frame++) {
            uint8_t record[8];
            if (fread(record, 1, 8, f) != 8 || !ticks_frame(&ticks, s, record, &done)) break;
            if (!saturn_desync_frame(&desync, s, ticks.pads ? ticks.given + 1 : (uint32_t)s->state.frame)) { fprintf(stderr, "saturn_host: the desync reader left\n"); break; }
            if (scouts && (frame + 1) % scout_every == 0) {
                char path[1200];
                snprintf(path, sizeof path, "%s/%08" PRIu64 ".scout", scouts, frame + 1);
                if (!saturn_scout_write(s, path)) { perror(path); return 2; }
            }
            if (uses && (frame + 1) % uses_every == 0 && !saturn_uses_sample(uses, s)) { perror("SATURN_FILE_USES"); return 2; }
            if ((frame + 1) % 3000 == 0)
                fprintf(stderr, "pads frame %" PRIu64 "/%" PRIu64 " steps=%" PRIu32 " %lds\n", frame + 1, count, done, (long)(time(NULL) - started));
        }
        saturn_desync_close(&desync);
        ticks_close(&ticks);
        if (uses) {
            FILE *o = fopen(uses_path, "w");
            if (!o || !saturn_uses_report(uses, &image, o) || fclose(o)) { perror(uses_path); return 2; }
            saturn_uses_free(uses);
        }
        fclose(f);
        steps = done;
    } else     if (!watch_sr && !pc_hist && !trace_ring && !pc_break && !pc_pages)   // nothing looks at each step
        done = saturn_run(s, steps, UINT64_MAX);
    else
    while (done < steps) {
        if (watch_sr && shown < 40 && s->state.sh2[0].cpu.sr != last_sr) {
            printf("step %u pc=%08x sr %08x -> %08x\n", done, (unsigned)s->state.sh2[0].cpu.pc, (unsigned)last_sr, (unsigned)s->state.sh2[0].cpu.sr);
            last_sr = s->state.sh2[0].cpu.sr; shown++;
        }
        if (pc_hist && done + 3000000u > steps && !(done % 97)) { const uint32_t k = s->state.sh2[0].cpu.pc; unsigned j = 0; while (j < nh && hist_pc[j] != k) j++; if (j == nh && nh < 4096) hist_pc[nh++] = k; if (j < nh) hist_n[j]++; }
        if (pc_break && s->state.sh2[0].cpu.pc == pc_break && pb_shown++ < 6) {   // SATURN_PC_BREAK=hex: registers and stack at each hit
            printf("hit step %u pc=%08x pr=%08x", done, (unsigned)s->state.sh2[0].cpu.pc, (unsigned)s->state.sh2[0].cpu.pr);
            for (unsigned k = 0; k < 16; k++) printf(" r%u=%08x", k, (unsigned)s->state.sh2[0].cpu.r[k]);
            printf("\n stack"); for (unsigned k = 0; k < 8; k++) { const uint32_t a = s->state.sh2[0].cpu.r[15] + 4 * k; printf(" %08x", (unsigned)((saturn_peek(s, a) << 24) | (saturn_peek(s, a + 1) << 16) | (saturn_peek(s, a + 2) << 8) | saturn_peek(s, a + 3))); } printf("\n");
        }
        if (pc_pages) { const uint32_t pg = s->state.sh2[0].cpu.pc >> 8; if (pg != last_pg) { last_pg = pg; if (done >= pc_from && (s->state.sh2[0].cpu.pc >= getenv_pc_from() && pages_shown++ < pc_pages)) printf("page step %u pc=%08x\n", done, (unsigned)s->state.sh2[0].cpu.pc); } }   // SATURN_PC_PAGES=N: first N page changes
        if (trace_ring) { ring_pc[ring_i & 63] = s->state.sh2[0].cpu.pc; ring_pr[ring_i & 63] = s->state.sh2[0].cpu.pr; ring_i++; }
        if (!saturn_step(s)) break;
        done++;
    }
    for (unsigned a = 0; pc_hist && a < nh; a++) for (unsigned b = a + 1; b < nh; b++) if (hist_n[b] > hist_n[a]) { uint32_t t = hist_n[a]; hist_n[a] = hist_n[b]; hist_n[b] = t; t = hist_pc[a]; hist_pc[a] = hist_pc[b]; hist_pc[b] = t; }
    for (unsigned k = 0; trace_ring && k < s->state.ev_n && k < 64; k++) printf("irq cycle=%u src=%u vec=%02x from=%08x\n", (unsigned)s->state.ev[k][0], (unsigned)s->state.ev[k][1], (unsigned)s->state.ev[k][2], (unsigned)s->state.ev[k][3]);
    for (unsigned k = 0; trace_ring && k < 64; k++) { const unsigned j = (ring_i + k) & 63; printf("trace pc=%08x pr=%08x\n", (unsigned)ring_pc[j], (unsigned)ring_pr[j]); }
    if (pc_hist) { printf("regs"); for (unsigned k = 0; k < 16; k++) printf(" r%u=%08x", k, (unsigned)s->state.sh2[0].cpu.r[k]); printf("\n");
        const uint32_t b = s->state.sh2[0].cpu.r[9]; for (uint32_t o = 0; o < 0x200; o++) printf("%s%02x", (o & 15) == 0 ? "\ntab " : " ", saturn_peek(s, b + o)); printf("\n"); }
    if (pc_hist) { printf("stack"); for (unsigned k = 0; k < 16; k++) { const uint32_t a = s->state.sh2[0].cpu.r[15] + 4 * k; printf(" %08x", (unsigned)((saturn_peek(s, a) << 24) | (saturn_peek(s, a + 1) << 16) | (saturn_peek(s, a + 2) << 8) | saturn_peek(s, a + 3))); } printf("\n"); }
    if (pc_hist && nh) { for (uint32_t a = 0x06054970u; a < 0x060549c0u; a += 2) printf("%s%04x", (a & 15) == 0 ? "\ncode " : " ", (unsigned)((saturn_peek(s, a) << 8) | saturn_peek(s, a + 1))); printf("\n"); }
    for (unsigned a = 0; pc_hist && a < nh && a < 12; a++) printf("hot pc %08x x%u\n", (unsigned)hist_pc[a], (unsigned)hist_n[a]);
    saturn_flush(s);
    if (wav) {
        s->audio = NULL;
        const long end = ftell(wav);
        if (end < 44 || fseek(wav, 0, SEEK_SET) || !wav_header(wav, (uint32_t)end - 44u) || fclose(wav)) { perror(wav_path); return 2; }
    }
    SaturnHleStats hle;
    saturn_hle_stats(s, &hle);
    if (hle.unknown_reads) fprintf(stderr, "Saturn HLE: %" PRIu64 " bytes read where nothing is published\n", hle.unknown_reads);
    printf("clock cycles=%" PRIu64 " frame=%" PRIu64 " hash=%016" PRIx64 " vphase=%u irqs=%u cd=%u slave_cycles=%" PRIu64 "\n", s->state.cycles, s->state.frame,
           s->state.memory_hash, (unsigned)s->state.video_phase, (unsigned)s->state.irqlog_total[0], (unsigned)s->state.cdb.commands, s->state.slave_cycles);
    if (getenv("SATURN_STATE_DUMP")) {   // the exchange layout (SaturnStateDump), not the live arrangement of the state
        FILE *o = fopen(getenv("SATURN_STATE_DUMP"), "wb");
        if (o) { SaturnStateDump *dump = malloc(sizeof *dump); if (dump) { saturn_state_dump(s, dump); fwrite(dump, 1, sizeof *dump, o); free(dump); } fclose(o); }
    }
    if (getenv("SATURN_BATCH_STATS")) fprintf(stderr, "batched steps=%" PRIu64 " flushes=%" PRIu64 "\n", s->batched_steps, s->flushes);
    const SaturnCpu *c = &s->state.sh2[0].cpu;
    printf("steps=%" PRIu32 " pc=%08" PRIx32 " r0=%08" PRIx32
           " stop=%s fault_pc=%08" PRIx32 " opcode=%04x\n",
           done, c->pc, c->r[0], saturn_stop_name(c->stop), c->fault_pc, c->fault_opcode);
    printf("sr=%08x vbr=%08x irq_pending=%x hold=%d scu_ims=%08x scu_ist=%08x\n", (unsigned)c->sr, (unsigned)c->vbr, (unsigned)s->state.sh2[0].irq_pending, s->state.sh2[0].irq_hold,
           (unsigned)((saturn_peek(s, 0x25fe00a0) << 24) | (saturn_peek(s, 0x25fe00a1) << 16) | (saturn_peek(s, 0x25fe00a2) << 8) | saturn_peek(s, 0x25fe00a3)),
           (unsigned)((saturn_peek(s, 0x25fe00a4) << 24) | (saturn_peek(s, 0x25fe00a5) << 16) | (saturn_peek(s, 0x25fe00a6) << 8) | saturn_peek(s, 0x25fe00a7)));
    printf("r1=%08x r5=%08x\n", (unsigned)c->r[1], (unsigned)c->r[5]);
    printf("slave_on=%d slave_wait=%d slave_pc=%08x slave_sr=%08x\n", s->state.slave_on, s->state.slave_wait, (unsigned)s->state.sh2[1].cpu.pc, (unsigned)s->state.sh2[1].cpu.sr);
    if (getenv("SATURN_VDP2_VRAM")) {
        for (unsigned blk = 0; blk < 0x80000; blk += 0x8000) { unsigned nz = 0; for (unsigned i = 0; i < 0x8000; i++) nz += saturn_peek(s, 0x25e00000u + blk + i) != 0; if (nz) printf("vram %05x: %u nonzero\n", blk, nz); }
        printf("cram:"); for (unsigned i = 0; i < 32; i += 2) printf(" %04x", (saturn_peek(s, 0x25f00000u + i) << 8) | saturn_peek(s, 0x25f00000u + i + 1)); printf("\n");
    }
    if (getenv("SATURN_VDP1_CMDS")) {
        uint32_t a = 0;
        for (int i = 0; i < 2000; i++) {
            uint16_t w[16];
            for (int k = 0; k < 16; k++) w[k] = (saturn_peek(s, 0x25c00000u + a + k * 2) << 8) | saturn_peek(s, 0x25c00000u + a + k * 2 + 1);
            if ((w[0] & 15) != 6 || w[6] != 0x2328) { printf("%05x:", a); for (int k = 0; k < 16; k++) printf(" %04x", w[k]); printf("\n"); }
            if (w[0] & 0x8000) break;
            const unsigned jm = (w[0] >> 12) & 7;
            if (jm == 1) a = w[1] * 8u; else if (jm == 0) a += 32; else break;
        }
        printf("PTMR/FBCR etc: "); for (unsigned r = 0; r < 0x12; r += 2) printf(" %04x", (saturn_peek(s, 0x25d00000u + r) << 8) | saturn_peek(s, 0x25d00000u + r + 1)); printf("\n");
    }
    if (getenv("SATURN_VDP2_REGS")) {
        for (unsigned a = 0; a < 0x120; a += 2) { if (!(a & 15)) printf("\n%03x:", a);
            printf(" %04x", (saturn_peek(s, 0x25f80000u + a) << 8) | saturn_peek(s, 0x25f80000u + a + 1)); }
        printf("\n");
    }
    if (dump) {   // --dump FILE: work RAM $06000000.. as raw bytes (for disassembly)
        FILE *o = fopen(dump, "wb");
        if (o) { for (uint32_t a = 0; a < 0x100000; a++) fputc(saturn_peek(s, 0x06000000u + a), o); fclose(o); }
    }
    if (getenv("SATURN_VDP2_REGS")) {   // every VDP2 register, 16 per line
        for (unsigned r = 0; r < 0x120; r += 2) { if (!(r & 0x1e)) printf("\nvdp2 %03x:", r); printf(" %02x%02x", s->state.vdp2_regs[r], s->state.vdp2_regs[r + 1]); }
        printf("\n");
        { const unsigned bk = (((s->state.vdp2_regs[0xad] & 7) << 16) | (s->state.vdp2_regs[0xae] << 8 | s->state.vdp2_regs[0xaf])) * 2;
          printf("back screen word at %05x: %02x%02x; CRAM[0..3] %02x%02x %02x%02x %02x%02x %02x%02x\n", bk, s->state.vdp2[bk & 0x7ffff], s->state.vdp2[(bk + 1) & 0x7ffff],
                 s->state.cram[0], s->state.cram[1], s->state.cram[2], s->state.cram[3], s->state.cram[4], s->state.cram[5], s->state.cram[6], s->state.cram[7]); }
    }
    if (getenv("SATURN_LOAD_VRAM")) { FILE *o = fopen(getenv("SATURN_LOAD_VRAM"), "rb"); if (o) { if (fread(((Saturn *)s)->state.vdp2, 1, sizeof s->state.vdp2, o)) {} fclose(o); } }   // oracle overlay: big-endian VRAM image
    if (getenv("SATURN_LOAD_CRAM")) { FILE *o = fopen(getenv("SATURN_LOAD_CRAM"), "rb"); if (o) { if (fread(((Saturn *)s)->state.cram, 1, sizeof s->state.cram, o)) {} fclose(o); } }   // big-endian CRAM image
    if (getenv("SATURN_DUMP_WRAM")) { FILE *o = fopen(getenv("SATURN_DUMP_WRAM"), "wb"); if (o) { fwrite(s->state.wram, 1, sizeof s->state.wram, o); fclose(o); } }   // raw work RAM (LWRAM then HWRAM)
    if (getenv("SATURN_DUMP_VRAM")) { FILE *o = fopen(getenv("SATURN_DUMP_VRAM"), "wb"); if (o) { fwrite(s->state.vdp2, 1, sizeof s->state.vdp2, o); fclose(o); } }   // raw VDP2 VRAM
    if (getenv("SATURN_CRAM")) for (unsigned i = 0; i < 1024; i++) { const unsigned w = s->state.cram[i * 2] << 8 | s->state.cram[i * 2 + 1]; if (w) printf("cram %03x: %04x\n", i, w); }
    if (ppm) {   // the current frame as drawn by the on-demand VDP renderer
        uint32_t *px = malloc(SATURN_VDP_MAX_W * SATURN_VDP_MAX_H * sizeof *px);
        unsigned w, h;
        const int off = px ? saturn_render((Saturn *)s, px, &w, &h) : 0;
        FILE *o = px ? fopen(ppm, "wb") : NULL;
        if (o) {
            fprintf(o, "P6\n%u %u\n255\n", w, h);
            for (unsigned i = 0; i < w * h; i++) { const uint8_t rgb[3] = { px[i] >> 16, px[i] >> 8, px[i] }; fwrite(rgb, 1, 3, o); }
            fclose(o);
        }
        printf("VDP2 TVMD %04x EXTEN %04x RAMCTL %04x BGON %04x SPCTL %04x BKTA %04x%04x CRAM0-3 %04x %04x %04x %04x\n",
               (unsigned)s->state.vdp2_regs[0] << 8 | s->state.vdp2_regs[1], (unsigned)s->state.vdp2_regs[2] << 8 | s->state.vdp2_regs[3],
               (unsigned)s->state.vdp2_regs[0xe] << 8 | s->state.vdp2_regs[0xf], (unsigned)s->state.vdp2_regs[0x20] << 8 | s->state.vdp2_regs[0x21],
               (unsigned)s->state.vdp2_regs[0xe0] << 8 | s->state.vdp2_regs[0xe1],
               (unsigned)s->state.vdp2_regs[0xac] << 8 | s->state.vdp2_regs[0xad], (unsigned)s->state.vdp2_regs[0xae] << 8 | s->state.vdp2_regs[0xaf],
               (unsigned)s->state.cram[0] << 8 | s->state.cram[1], (unsigned)s->state.cram[2] << 8 | s->state.cram[3],
               (unsigned)s->state.cram[4] << 8 | s->state.cram[5], (unsigned)s->state.cram[6] << 8 | s->state.cram[7]);
        printf("back word %02x%02x  VDP1 TVMR/FBCR/EWDR %02x%02x %02x%02x %02x%02x\n", s->state.vdp2[0x3fffe], s->state.vdp2[0x3ffff], s->state.vdp1_regs[0], s->state.vdp1_regs[1], s->state.vdp1_regs[2], s->state.vdp1_regs[3], s->state.vdp1_regs[4], s->state.vdp1_regs[5]);
        if (getenv("SATURN_VDP_INFO")) {
            const uint8_t *r = s->state.vdp2_regs;
            for (unsigned a = 0; a < 0x100; a += 2) { if (!(a & 15)) printf("\nreg%02x:", a); printf(" %04x", r[a] << 8 | r[a + 1]); }
            for (unsigned a = 0; a < 0x100; a += 2) { if (!(a & 31)) printf("\ncram%03x:", a); printf(" %04x", s->state.cram[a] << 8 | s->state.cram[a + 1]); }
            printf("\nvram0:"); for (unsigned a = 0; a < 48; a++) printf(" %02x", s->state.vdp2[a]);
            unsigned hist[256] = {0}; for (unsigned a = 0; a < 0x80000; a++) hist[s->state.vdp2[a]]++;
            printf("\nvram histogram:"); for (unsigned i = 0; i < 256; i++) if (hist[i] > 3000) printf(" %02x:%u", i, hist[i]);
            printf("\n");
        }
        printf("frame %llu display %s\n", (unsigned long long)s->state.frame, off < 0 ? "off" : "on");
        free(px);
    }
    report_traces(s);
    if (s->native_stats) {
        static const char *const names[2] = { "master", "slave" };
        fprintf(stderr, "native SH-2 words=%" PRIu64 "\n", s->native_steps);
        for (unsigned cpu = 0; cpu < 2; cpu++) {
            fprintf(stderr, "run stats %s: native_words=%" PRIu64 " native_region=%" PRIu64 " native_op=%" PRIu64
                    " interpreted=%" PRIu64 " region_calls=%" PRIu64 " restarts=%" PRIu64
                    " exits=%" PRIu64 " stops=%" PRIu64 " guard_misses=%" PRIu64
                    " fallback_no_region=%" PRIu64 " fallback_variant=%" PRIu64 " fallback_chain=%" PRIu64 "\n",
                    names[cpu], s->run_stats.native_words[cpu], s->run_stats.native_region[cpu], s->run_stats.native_op[cpu],
                    s->run_stats.interpreted[cpu], s->run_stats.region_calls[cpu], s->run_stats.region_restarts[cpu],
                    s->run_stats.region_exits[cpu], s->run_stats.region_stops[cpu], s->run_stats.guard_misses[cpu],
                    s->run_stats.fallback_no_region[cpu], s->run_stats.fallback_variant[cpu], s->run_stats.fallback_chain[cpu]);
        }
    }
    const int ok = c->stop == SATURN_RUNNING || c->stop == SATURN_SLEEP;
    saturn_vdp1_thread(s, 0);   // its thread still reads the machine
    free(s);
    return ok ? 0 : 1;
usage:
    fprintf(stderr, "usage: saturn_host [IMAGE] [--bios F | --bios-hle jp-1.00|us-1.00a|eu-1.00|...|auto] [--nvram F] [--cart-ram-4m|--cart-ram-1m] [--cart-rom F] [--disc F]... [--mute] [--interp] [--window] [--display fit|fill|crop|integer] [--load ADDR] [--entry ADDR] [--steps N] [--pads F] [--wav F]\n");
    return 2;
}
