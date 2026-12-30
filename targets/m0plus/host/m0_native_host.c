/* PC host of a recompiled Pokitto firmware: the translated Thumb code, the
 * CPU and the LPC11U68 board (lpc11u68.c).
 *
 *   m0_firmware_pc [--frames N] [--window] [--interp] [--input FILE]
 *                  [--sd card.img] [--eeprom FILE] [--flash FILE]
 *                  [--ppm FILE] [--wav FILE] [--rate HZ]
 *   m0_native_pc   the same without a window (--frames or --steps required)
 *
 * The window is the one every m0boy program opens.  A frame is 1/60 s of
 * emulated time.  --steps N runs N instructions instead of frames.  FILE of
 * --input holds "frame mask" lines (mask in hex, LPC_BTN_*): the pad from
 * that frame on.  --sd (or a bare file name) puts a raw card image in the
 * slot, written in place; --eeprom and --flash keep what the firmware writes
 * there.  The last line is a hash of the state, the pictures and the sound.
 * --capture FILE [--capture-every N] writes a DRP1 stream of the board's state
 * every N instructions, for `deepeel desync ingest --aligned`. */
#include "lpc11u68.h"
#include "m0_domains.h"
#include "m0_host_files.h"
#include "m0_scout.h"
#ifndef M0_NO_SDL
#include "m0_window.h"
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const uint8_t m0_rom[];
extern const uint32_t m0_rom_size;
extern uint32_t m0_native_run(M0Cpu *, uint32_t);
extern int m0_native_emitted(uint32_t pc);

static Lpc11u68 board, final_state;
static uint16_t pixels[LPC11U68_LCD_W * LPC11U68_LCD_H];
static uint8_t flash[LPC11U68_FLASH_BYTES];

static uint32_t hash_bytes(uint32_t h, const void *data, size_t size) {
    const uint8_t *p = data;
    while (size--) h = (h ^ *p++) * 0x01000193u;
    return h;
}
static void capture_frame(FILE *f, uint32_t frame) {
    M0Domain d[M0_DOMAINS_MAX];
    m0_machine_sync(&board.m);
    m0_drp_frame(f, frame, d, m0_board_domains(&board.m, &board, NULL, d));
}
#define HASH(field) (hash = hash_bytes(hash, &final_state.field, sizeof final_state.field))

/* Never returns: m0_train.h ends the program. */
static void scout(void) {
    static Lpc11u68 booted;
    static uint8_t booted_flash[sizeof flash];
    booted = board;
    memcpy(booted_flash, flash, sizeof flash);
    for (;;) {
        FILE *f = m0_train_frame();
        if (f && !m0_scout_whole(f, sizeof board)) fclose(f);
        else if (f) {
            const Lpc11u68 keep = board;
            m0_train_read(&board, sizeof board, f);
            lpc11u68_attach(&board, keep.m.flash, keep.m.flash_size);
            board.lcd = keep.lcd;
            board.flash_rw = keep.flash_rw;
            board.sd.read = keep.sd.read;
            board.sd.write = keep.sd.write;
            board.sd.context = keep.sd.context;
            m0_train_loaded(f); /* closes it */
        } else if (m0_train_over || board.m.cpu.fault) {
            m0_train_over = 0;
            board = booted; /* no snapshot to start over from, or a path that stops */
            memcpy(flash, booted_flash, sizeof flash);
        }
        lpc11u68_buttons(&board, m0_scout_buttons());
        lpc11u68_audio_frame(&board);
        const uint64_t frame = board.frames;
        while (board.frames == frame && !board.m.cpu.fault)
            if (!m0_native_run(&board.m.cpu, UINT32_MAX)) m0_cpu_step(&board.m.cpu);
        m0_scout_picture(pixels, LPC11U68_LCD_W, LPC11U68_LCD_H);
        FILE *out = m0_scout_due();
        if (out) {
            static Lpc11u68 saved;
            saved = board;
            lpc11u68_detach(&saved);
            m0_train_write(&saved, sizeof saved, out);
            m0_scout_saved(out);
        }
    }
}

static int usage(const char *name) {
    fprintf(stderr, "usage: %s [--frames N | --steps N] [--window] [--interp] [--input FILE] [--sd card.img]\n"
                    "       [--eeprom FILE] [--flash FILE] [--ppm FILE] [--wav FILE] [--rate HZ]\n"
                    "       [--capture FILE [--capture-every N]]\n", name);
    return 2;
}

int main(int argc, char **argv) {
    uint64_t steps = 0, frames = 0, every = 1;
    FILE *capture = 0;
    int interpret = 0, keep_window = 0;
    unsigned rate = 22050;
    FILE *input = 0, *wf = 0, *image_file = 0;
    const char *card = 0, *eeprom_path = 0, *flash_path = 0, *ppm = 0;
    for (int i = 1; i < argc; ++i) {
        const int more = i + 1 < argc;
        if (!strcmp(argv[i], "--interp")) interpret = 1;
        else if (!strcmp(argv[i], "--window")) keep_window = 1;
        else if (!strcmp(argv[i], "--steps") && more) steps = strtoull(argv[++i], 0, 0);
        else if (!strcmp(argv[i], "--frames") && more) frames = strtoull(argv[++i], 0, 0);
        else if (!strcmp(argv[i], "--capture") && more) {
            if (!(capture = fopen(argv[++i], "wb"))) { perror(argv[i]); return 2; }
            fputs("DRP1", capture);
        } else if (!strcmp(argv[i], "--capture-every") && more) every = strtoull(argv[++i], 0, 0);
        else if (!strcmp(argv[i], "--sd") && more) card = argv[++i];
        else if (!strcmp(argv[i], "--eeprom") && more) eeprom_path = argv[++i];
        else if (!strcmp(argv[i], "--flash") && more) flash_path = argv[++i];
        else if (!strcmp(argv[i], "--ppm") && more) ppm = argv[++i];
        else if (!strcmp(argv[i], "--rate") && more) rate = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--wav") && more) {
            if (!(wf = fopen(argv[++i], "wb"))) { perror(argv[i]); return 2; }
        } else if (!strcmp(argv[i], "--input") && more) {
            if (!(input = fopen(argv[++i], "r"))) { perror(argv[i]); return 2; }
        } else if (argv[i][0] != '-') card = argv[i];
        else return usage(argv[0]);
    }
    const int window = !m0_training() && (keep_window || (!steps && !frames));
    if (!every || !rate || rate > 96000) return usage(argv[0]);
    if (lpc11u68_init(&board, m0_rom, m0_rom_size)) { fputs("cannot start the board\n", stderr); return 1; }
    lpc11u68_screen(&board, pixels);
    memset(flash, 0xff, sizeof flash);
    memcpy(flash, m0_rom, m0_rom_size);
    const uint32_t firmware_id = hash_bytes(0x811c9dc5u, m0_rom, m0_rom_size);
    if (flash_path && m0_save_load(flash_path, firmware_id, flash, sizeof flash) < 0) {
        fprintf(stderr, "%s is not the save of this firmware\n", flash_path); return 1;
    }
    lpc11u68_flash(&board, flash, sizeof flash);
    if (eeprom_path && m0_save_load(eeprom_path, firmware_id, board.eeprom, sizeof board.eeprom) < 0) {
        fprintf(stderr, "%s is not the EEPROM of this firmware\n", eeprom_path); return 1;
    }
    if (card) {
        uint32_t sectors = 0;
        int (*write)(void *, uint32_t, const uint8_t *) = 0;
        if (!(image_file = m0_card_open(card, &sectors, &write))) {
            fprintf(stderr, "cannot open the card image %s\n", card); return 1;
        }
        lpc11u68_sd(&board, m0_card_read, write, image_file, sectors);
    }
    if (m0_training()) scout();
#ifdef M0_NO_SDL
    if (window) { fputs("built without SDL: give --frames N or --steps N\n", stderr); return 2; }
#else
    static M0Window shown_in;
    if (window && !m0_window_open(&shown_in, "Pokitto", LPC11U68_LCD_W, LPC11U68_LCD_H, 60.0, rate)) return 1;
#endif
    unsigned long long at = 0;
    unsigned mask = 0;
    int scripted = input && fscanf(input, "%llu %x", &at, &mask) == 2;
    uint8_t held = 0;
    uint64_t done = 0, native = 0;
    /* why an instruction went to the interpreter: code outside flash, flash the
     * firmware rewrote, an address never translated, or too little room */
    uint64_t in_ram = 0, rewritten = 0, unknown = 0, budget = 0;
    uint32_t image = 0x811c9dc5u, sound = 0x811c9dc5u, phase = 0, drawn = 0;
    while (!board.m.cpu.fault && (!steps || done < steps) && (!frames || board.frames < frames)) {
        const uint64_t frame = board.frames;
        while (scripted && at <= frame) {
            held = (uint8_t)mask;
            scripted = fscanf(input, "%llu %x", &at, &mask) == 2;
        }
        uint8_t pressed = held;
#ifndef M0_NO_SDL
        if (window) {
            const int pad = m0_window_input(&shown_in, held, frame);
            if (pad < 0) break;
            pressed = (uint8_t)pad;
        }
#endif
        lpc11u68_buttons(&board, pressed);
        lpc11u68_audio_frame(&board);
        while (board.frames == frame && !board.m.cpu.fault && (!steps || done < steps)) {
            uint64_t left = steps ? steps - done : UINT32_MAX;
            if (capture && every - done % every < left) left = every - done % every;
            const uint32_t ran = interpret ? 0 : m0_native_run(&board.m.cpu, left > UINT32_MAX ? UINT32_MAX : (uint32_t)left);
            if (ran) { native += ran; done += ran; }
            else {
                const uint32_t at = board.m.cpu.r[15] - M0_FLASH_BASE;
                if (interpret) {}
                else if (at >= m0_rom_size) ++in_ram;
                else if (m0_flash_dirty(&board.m, at)) ++rewritten;
                else if (!m0_native_emitted(board.m.cpu.r[15])) ++unknown;
                else ++budget;
                m0_cpu_step(&board.m.cpu);
                ++done;
            }
            if (capture && done % every == 0) capture_frame(capture, (uint32_t)(done / every));
        }
        if (board.frames == frame) break;       /* the step budget ran out */
        phase += rate;
        unsigned n = phase / 60u;
        phase %= 60u;
        static uint8_t samples[2048];
        if (n > sizeof samples) n = sizeof samples;
        lpc11u68_audio(&board, rate, samples, n);
        sound = hash_bytes(sound, samples, n);
        if (wf) fwrite(samples, 1, n, wf);
        if (board.lcd_pixels != drawn) {        /* only the pictures that changed */
            drawn = board.lcd_pixels;
            image = hash_bytes(image, pixels, sizeof pixels);
        }
#ifndef M0_NO_SDL
        if (window) m0_window_show(&shown_in, pixels, LPC11U68_LCD_W, LPC11U68_LCD_H, samples, n);
#endif
    }
    m0_machine_sync(&board.m);
    memcpy(&final_state, &board, sizeof board);
    lpc11u68_detach(&final_state);
    uint32_t hash = 0x811c9dc5u;
    HASH(m.cpu.r); HASH(m.cpu.cycles); HASH(m.cpu.n); HASH(m.cpu.z); HASH(m.cpu.c); HASH(m.cpu.v);
    HASH(m.cpu.primask); HASH(m.cpu.exception); HASH(m.ram); HASH(m.nvic_enable); HASH(m.nvic_pending);
    HASH(m.systick_ctrl); HASH(m.systick_load); HASH(m.systick_val);
    HASH(sram1); HASH(usbsram); HASH(syscon); HASH(iocon); HASH(dir); HASH(mask); HASH(out);
    for (unsigned i = 0; i < 2; ++i) {
        HASH(ct32[i].ir); HASH(ct32[i].tcr); HASH(ct32[i].tc); HASH(ct32[i].pc);
        HASH(ssp[i].rx);
    }
    HASH(dma_inta); HASH(dma_intb); HASH(eeprom); HASH(flash_writes); HASH(lcd_pixels);
    HASH(frames); HASH(frame_phase);
    hash = hash_bytes(hash, flash, sizeof flash);
    if (ppm) {
        FILE *f = fopen(ppm, "wb");
        if (f) {
            fprintf(f, "P6\n%d %d\n255\n", LPC11U68_LCD_W, LPC11U68_LCD_H);
            for (unsigned i = 0; i < LPC11U68_LCD_W * LPC11U68_LCD_H; ++i) {
                const uint16_t c = pixels[i];
                fputc(((c >> 11) & 31u) << 3, f); fputc(((c >> 5) & 63u) << 2, f); fputc((c & 31u) << 3, f);
            }
            fclose(f);
        }
    }
    if (flash_path && board.flash_writes && !m0_save_store(flash_path, firmware_id, flash, sizeof flash))
        fprintf(stderr, "cannot write %s\n", flash_path);
    if (eeprom_path && board.eeprom_writes &&
        !m0_save_store(eeprom_path, firmware_id, board.eeprom, sizeof board.eeprom))
        fprintf(stderr, "cannot write %s\n", eeprom_path);
    if (input) fclose(input);
    if (wf) fclose(wf);
    if (capture && fclose(capture)) { perror("capture"); return 1; }
    if (image_file) fclose(image_file);
    printf("run_hash=%08x steps=%llu native=%llu pc=%08x fault=%u bus_fault=%u frames=%llu "
           "image_hash=%08x audio_hash=%08x "
           "fallback_ram=%llu fallback_rewritten=%llu fallback_unknown=%llu fallback_budget=%llu\n",
           hash, (unsigned long long)done, (unsigned long long)native, board.m.cpu.r[15], board.m.cpu.fault,
           board.m.bus_fault, (unsigned long long)board.frames, image, sound,
           (unsigned long long)in_ram, (unsigned long long)rewritten, (unsigned long long)unknown,
           (unsigned long long)budget);
#ifndef M0_NO_SDL
    if (window) m0_window_close(&shown_in);
#endif
    return board.m.cpu.fault ? 1 : 0;
}
