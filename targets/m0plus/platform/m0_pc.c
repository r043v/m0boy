/* Desktop frontend of a recompiled META firmware: the translated Thumb code
 * (m0_native.c), the CPU (m0_cpu.c) and the SAMD21 board (samd21.c).
 *
 *   m0_firmware_pc [--frames N] [--window] [--ppm f] [--wav f] [--input f]
 *                  [--random SEED] [--profile prefix] [--interp] [--rate hz]
 *                  [--sd card.img] [--flash save.bin] [--capture f]
 *
 * --sd (or a bare file name) puts a raw card image in the slot, written in
 * place.  --flash keeps what the firmware writes in its own flash (saves).
 *
 * The window is the one every m0boy program opens (pc_frontend.c): display
 * modes, filters, full screen, pads, screenshots, snapshots, M0BOY_RECORD and
 * M0BOY_REPLAY (2 bytes a frame, the META's button bits).  --window keeps it
 * with --frames.  With --frames the run is headless and prints run_hash/image_hash/audio_hash
 * (the same line whatever the SDL driver).  --profile writes <prefix>.cov
 * (executed instructions, the coverage a regeneration reads), <prefix>.mmio
 * (register accesses, UNMODELLED where the board has no model) and
 * <prefix>.hot (cycles per instruction, the poll loops first).  --capture
 * writes a DRP1 stream of the board's state after each frame, for `deepeel
 * desync ingest --aligned`: compare a run with its --interp one. */
#include "m0_domains.h"
#include "samd21.h"
#include "m0_host_files.h"
#include "m0_scout.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef M0_NO_SDL
#include "m0_window.h"
#endif

extern const uint8_t m0_rom[];
extern const uint32_t m0_rom_size;
extern int m0_native_step(M0Cpu *);

static Samd21 board;
static uint16_t pixels[SAMD21_W * SAMD21_H];
static uint32_t *hits, *spent;

static uint32_t fnv(uint32_t h, const void *data, size_t n) {
    const uint8_t *p = data;
    while (n--) h = (h ^ *p++) * 0x01000193u;
    return h;
}
static uint16_t rgb565(uint16_t c) { /* the board keeps the panel's BGR565 */
    return (uint16_t)((c >> 11) | (c & 0x07e0u) | ((c & 31u) << 11));
}
static void on_step(void *ctx, uint32_t pc, uint32_t cycles) {
    (void)ctx;
    uint32_t i = (pc - 0x4000u) >> 1;
    if (pc >= 0x4000u && i < m0_rom_size / 2) { hits[i]++; spent[i] += cycles; }
}
static void write_profile(const char *prefix) {
    char path[1024];
    snprintf(path, sizeof path, "%s.cov", prefix);
    FILE *f = fopen(path, "w");
    if (f) {
        fprintf(f, "# deepeel m0plus coverage v1: bank offset flags hits @address ~context\n");
        for (uint32_t i = 0; i < m0_rom_size / 2; ++i)
            if (hits[i]) {
                const uint32_t idx = i * 2u;
                fprintf(f, "%02x %04x 21 %u @%08x ~0\n", idx >> 14, idx & 0x3fffu,
                        hits[i], 0x4000u + idx);
            }
        fclose(f);
    }
    snprintf(path, sizeof path, "%s.mmio", prefix);
    if ((f = fopen(path, "w"))) { samd21_profile_mmio(&board, f); fclose(f); }
    snprintf(path, sizeof path, "%s.hot", prefix);
    if ((f = fopen(path, "w"))) {
        uint64_t total = 0;
        for (uint32_t i = 0; i < m0_rom_size / 2; ++i) total += spent[i];
        fprintf(f, "# cycles per instruction, > 0.5%% of %llu; * = poll loop candidate\n",
                (unsigned long long)total);
        for (uint32_t i = 0; i < m0_rom_size / 2; ++i)
            if (total && spent[i] * 200ull > total)
                fprintf(f, "%x cycles=%u hits=%u share=%.1f%%\n", 0x4000u + i * 2u, spent[i], hits[i],
                        100.0 * spent[i] / (double)total);
        fclose(f);
    }
}
/* a script line "frame mask" (hex): the pad from that frame on */
static uint8_t scripted(const char *path, int frame, uint8_t held) {
    static FILE *f; static int loaded, at = -1; static unsigned mask;
    if (!loaded) { loaded = 1; f = fopen(path, "r"); if (f && fscanf(f, "%d %x", &at, &mask) != 2) at = -1; }
    while (f && at >= 0 && at <= frame) {
        held = (uint8_t)mask;
        if (fscanf(f, "%d %x", &at, &mask) != 2) at = -1;
    }
    return held;
}

/* Never returns: m0_train.h ends the program. */
static void scout(uint8_t *flash) {
    static Samd21 booted;
    static uint8_t booted_flash[SAMD21_FLASH_BYTES];
    booted = board;
    memcpy(booted_flash, flash, sizeof booted_flash);
    for (;;) {
        FILE *f = m0_train_frame();
        if (f && !m0_scout_whole(f, sizeof board)) fclose(f);
        else if (f) {
            const Samd21 keep = board;
            m0_train_read(&board, sizeof board, f);
            board.m.flash = keep.m.flash;
            board.m.flash_size = keep.m.flash_size;
            board.m.peripheral = keep.m.peripheral;
            board.m.peripheral_read = keep.m.peripheral_read;
            board.m.peripheral_write = keep.m.peripheral_write;
            board.m.peripheral_tick = keep.m.peripheral_tick;
            board.m.peripheral_room = keep.m.peripheral_room;
            board.m.cpu.board = keep.m.cpu.board;
            board.m.cpu.read = keep.m.cpu.read;
            board.m.cpu.write = keep.m.cpu.write;
            board.m.cpu.event = keep.m.cpu.event;
            board.m.cpu.code = keep.m.cpu.code;
            board.m.cpu.code_base = keep.m.cpu.code_base;
            board.m.cpu.code_size = keep.m.cpu.code_size;
            board.pix = keep.pix;
            board.step_hook = keep.step_hook;
            board.hook_ctx = keep.hook_ctx;
            board.mmio = keep.mmio;
            board.sd.read = keep.sd.read;
            board.sd.write = keep.sd.write;
            board.sd.context = keep.sd.context;
            board.flash_rw = keep.flash_rw;
            m0_train_loaded(f); /* closes it */
        } else if (m0_train_over || board.m.cpu.fault) {
            m0_train_over = 0;
            board = booted; /* no snapshot to start over from, or a path that stops */
            memcpy(flash, booted_flash, sizeof booted_flash);
        }
        samd21_buttons(&board, m0_scout_buttons());
        samd21_frame(&board, m0_native_step);
        m0_scout_picture(pixels, SAMD21_W, SAMD21_H);
        FILE *out = m0_scout_due();
        if (out) {
            static Samd21 saved; /* no address of this process goes out */
            saved = board;
            saved.m.flash = NULL;
            saved.m.peripheral = NULL;
            saved.m.peripheral_read = NULL;
            saved.m.peripheral_write = NULL;
            saved.m.peripheral_tick = NULL;
            saved.m.peripheral_room = NULL;
            saved.m.cpu.board = NULL;
            saved.m.cpu.read = NULL;
            saved.m.cpu.write = NULL;
            saved.m.cpu.event = NULL;
            saved.m.cpu.code = NULL;
            saved.pix = NULL;
            saved.step_hook = NULL;
            saved.hook_ctx = NULL;
            saved.mmio = NULL;
            saved.sd.read = NULL;
            saved.sd.write = NULL;
            saved.sd.context = NULL;
            saved.flash_rw = NULL;
            m0_train_write(&saved, sizeof saved, out);
            m0_scout_saved(out);
        }
    }
}

/* M0BOY_SYNC_LOG=file, M0BOY_SYNC_FRAMES=FIRST-LAST: one `sp <clock> <pc>` line
 * and the registers before each instruction (--interp) or translated chain, for
 * `deepeel desync syncpoints interp.log native.log` */
static FILE *sync_log;
static int sync_first, sync_last = 1 << 30, sync_frame;
static void sync_point(Samd21 *b)
{
    const M0Cpu *c = &b->m.cpu;
    if (sync_frame < sync_first || sync_frame > sync_last) return;
    fprintf(sync_log, "sp %llu %x\n", (unsigned long long)c->cycles, (unsigned)c->r[15]);
    for (int i = 0; i < 15; i++) fprintf(sync_log, "%x ", (unsigned)c->r[i]);
    fprintf(sync_log, "nzcv=%d%d%d%d\n", c->n, c->z, c->c, c->v);
}

int main(int argc, char **argv) {
    int frames = -1, interp = 0, window = 0, keep_window = 0;
    const char *ppm = 0, *wav = 0, *input = 0, *profile = 0;
    unsigned seed = 0, rate = 22050;
    const char *card = 0, *save = 0;
    FILE *capture = 0;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--window")) keep_window = 1;
        else if (!strcmp(argv[i], "--ppm") && i + 1 < argc) ppm = argv[++i];
        else if (!strcmp(argv[i], "--wav") && i + 1 < argc) wav = argv[++i];
        else if (!strcmp(argv[i], "--input") && i + 1 < argc) input = argv[++i];
        else if (!strcmp(argv[i], "--random") && i + 1 < argc) seed = (unsigned)strtoul(argv[++i], 0, 0);
        else if (!strcmp(argv[i], "--profile") && i + 1 < argc) profile = argv[++i];
        else if (!strcmp(argv[i], "--rate") && i + 1 < argc) rate = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--interp")) interp = 1;
        else if (!strcmp(argv[i], "--capture") && i + 1 < argc) {
            if (!(capture = fopen(argv[++i], "wb"))) { perror(argv[i]); return 2; }
            fputs("DRP1", capture);
        }
        else if (!strcmp(argv[i], "--sd") && i + 1 < argc) card = argv[++i];
        else if (!strcmp(argv[i], "--flash") && i + 1 < argc) save = argv[++i];
        else if (argv[i][0] != '-') card = argv[i];
        else { fprintf(stderr, "usage: %s [--frames N] [--window] [--ppm f] [--wav f] [--input f] [--random SEED] "
                               "[--profile prefix] [--interp] [--sd card.img] [--flash save.bin] [--capture f]\n", argv[0]); return 2; }
    }
    const char *log_path = getenv("M0BOY_SYNC_LOG"), *log_frames = getenv("M0BOY_SYNC_FRAMES");
    window = !m0_training() && (frames < 0 || keep_window);
    if (samd21_init(&board, m0_rom, m0_rom_size, 0x4000u, pixels)) { fputs("cannot start the board\n", stderr); return 1; }
    if (log_path && (sync_log = fopen(log_path, "w"))) {
        if (log_frames) sscanf(log_frames, "%d-%d", &sync_first, &sync_last);
        board.sync_hook = sync_point;
    }
    static uint8_t flash[SAMD21_FLASH_BYTES];
    memset(flash, 0xff, sizeof flash);
    memcpy(flash, m0_rom, m0_rom_size < sizeof flash ? m0_rom_size : sizeof flash);
    const uint32_t firmware_id = fnv(0x811c9dc5u, m0_rom, m0_rom_size);
    if (save && m0_save_load(save, firmware_id, flash, sizeof flash) < 0) {
        fprintf(stderr, "%s is not the save of this firmware\n", save); return 1;
    }
    samd21_flash(&board, flash, sizeof flash);
    FILE *image_file = 0;
    if (card) {
        uint32_t sectors = 0;
        int (*write)(void *, uint32_t, const uint8_t *) = 0;
        image_file = m0_card_open(card, &sectors, &write);
        if (!image_file) { fprintf(stderr, "cannot open the card image %s\n", card); return 1; }
        samd21_sd(&board, m0_card_read, write, image_file, sectors);
    }
    if (profile) {
        hits = calloc(m0_rom_size / 2, 4); spent = calloc(m0_rom_size / 2, 4);
        samd21_profile_start(&board);
        board.step_hook = on_step;
    }
    if (m0_training()) scout(flash);
#ifdef M0_NO_SDL
    if (window) { fputs("built without SDL: give --frames N\n", stderr); return 2; }
#else
    static M0Window shown_in;
    if (window && !m0_window_open(&shown_in, "META", SAMD21_W, SAMD21_H, 59.7275, rate)) return 1;
#endif
    samd21_audio_rate(&board, rate);
    FILE *wf = wav ? fopen(wav, "wb") : 0;
    uint32_t image = 0x811c9dc5u, audio = 0x811c9dc5u, frac = 0, rng = seed ? seed : 1u;
    uint8_t held = 0, random_held = 0;
    unsigned total_samples = 0;
    for (int frame = 0; frames < 0 || frame < frames; ++frame) {
        uint8_t pressed = held;
        if (input) pressed = scripted(input, frame, held), held = pressed;
        if (seed && frame % 12 == 0) {                      /* a random pad, held for a few frames */
            rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
            random_held = (rng & 3u) ? (uint8_t)((rng >> 8) & 0x3fu) : 0u;
        }
        if (seed) pressed |= random_held;
#ifndef M0_NO_SDL
        if (window) {
            const int pad = m0_window_input(&shown_in, pressed, (uint64_t)frame);
            if (pad < 0) break;
            pressed = (uint8_t)pad;
        }
#endif
        samd21_buttons(&board, pressed);
        sync_frame = frame;
        samd21_frame(&board, interp || profile ? 0 : m0_native_step);
        if (board.m.cpu.fault) { fprintf(stderr, "CPU fault at frame %d, pc=%08x\n", frame, board.m.cpu.r[15]); break; }
        if (capture) {
            M0Domain d[M0_DOMAINS_MAX];
            m0_machine_sync(&board.m);
            m0_drp_frame(capture, (uint32_t)frame + 1u, d, m0_board_domains(&board.m, NULL, &board, d));
        }
        frac += rate * 10000u;
        unsigned n = frac / 597275u; frac %= 597275u;
        uint8_t samples[2048];
        if (n > sizeof samples) n = sizeof samples;
        samd21_audio(&board, samples, n);
        total_samples += n;
        audio = fnv(audio, samples, n);
        if (wf) fwrite(samples, 1, n, wf);
        if (frames >= 0) image = fnv(image, pixels, sizeof pixels);
#ifndef M0_NO_SDL
        if (window) {
            static uint16_t shown[SAMD21_W * SAMD21_H];
            for (unsigned i = 0; i < SAMD21_W * SAMD21_H; ++i) shown[i] = rgb565(pixels[i]);
            m0_window_show(&shown_in, shown, SAMD21_W, SAMD21_H, samples, n);
        }
#endif
    }
    if (wf) fclose(wf);
    if (capture && fclose(capture)) { perror("capture"); return 1; }
    if (image_file) fclose(image_file);
    if (save && board.flash_writes && !m0_save_store(save, firmware_id, flash, sizeof flash))
        fprintf(stderr, "cannot write %s\n", save);
    if (ppm) {
        FILE *f = fopen(ppm, "wb");
        if (f) {
            fprintf(f, "P6\n%d %d\n255\n", SAMD21_W, SAMD21_H);
            for (unsigned i = 0; i < SAMD21_W * SAMD21_H; ++i) {
                uint16_t c = rgb565(pixels[i]);
                fputc(((c >> 11) & 31u) << 3, f); fputc(((c >> 5) & 63u) << 2, f); fputc((c & 31u) << 3, f);
            }
            fclose(f);
        }
    }
    if (profile) write_profile(profile);
    uint32_t run = fnv(0x811c9dc5u, board.m.cpu.r, sizeof board.m.cpu.r);
    run = fnv(run, board.m.ram, sizeof board.m.ram);
    printf("run_hash=%08x image_hash=%08x audio_hash=%08x cycles=%llu samples=%u idle_skipped=%llu pc=%08x fault=%u\n",
           run, image, audio, (unsigned long long)board.m.cpu.cycles, total_samples,
           (unsigned long long)board.idle_skipped, board.m.cpu.r[15], board.m.cpu.fault);
#ifndef M0_NO_SDL
    if (window) {
        m0_window_close(&shown_in);
    }
#endif
    return board.m.cpu.fault ? 1 : 0;
}
