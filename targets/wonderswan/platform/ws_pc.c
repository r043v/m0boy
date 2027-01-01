/* PC display, controller and audio for the WonderSwan runtime: the cartridge
 * is embedded in the project (ws_rom_data), SDL2 supplies the window and the
 * sound.  Keyboard: arrows = Y pad, X = A, Z = B, Enter = Start, Esc quits.
 * --frames N and --ppm shot.ppm give a headless run; --input plays a script
 * ("<frame> <buttons>"), --record-input records one.  Under `deepeel
 * scout-run` (m0_train.h) there is no window: the explorer's snapshots are
 * played with random buttons, the code still interpreted goes down the pipe
 * with the states where it was found. */
#include "ws.h"
#include "ws_bizhawk_boot.h"
#define M0_TRAIN_NO_TAIL 1
#include "m0_train.h"
#include "pc_frontend.h"
#include "pc_input.h"
#include <SDL.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef M0BOY_PC_VULKAN
/* --video vulkan: the console's compositor draws from a capture instead of ws_render_line_rgb */
#include "m0_vk.h"
#include "ws_capture.h"
#include "ws_comp_spirv.h"
static M0VCapture video_capture;
static int composed;        /* the picture is the GPU's */
#endif

#ifdef M0_ROM_EXTERNAL
#include "m0_rom_ext.h"
#include "ws_rom_id.h"
extern const uint8_t *ws_rom_data;
#else
extern const uint8_t ws_rom_data[];
#endif
extern const unsigned ws_rom_size;
#ifdef WS_GEN_NATIVE
extern int ws_native;
#endif

/* one video frame: 159 lines of 256 clocks at 3.072 MHz; one audio pair every 128 clocks */
#define AUDIO_FRAME_PAIRS (WS_AUDIO_RATE * 40704 / 3072000)

static Ws ws;
static int16_t pcm[AUDIO_FRAME_PAIRS * 4];
static unsigned pcm_pairs;
static SDL_AudioDeviceID audio;
static uint32_t pixels[WS_HEIGHT * WS_WIDTH];

static uint8_t read_rom(void *ctx, uint32_t offset) { (void)ctx; return ws_rom_data[offset]; }

static void audio_sink(void *ctx, uint8_t speaker, int16_t left, int16_t right) {
    (void)ctx; (void)speaker;
    if (pcm_pairs < sizeof pcm / sizeof pcm[0] / 2) {
        pcm[2 * pcm_pairs] = left;
        pcm[2 * pcm_pairs + 1] = right;
        pcm_pairs++;
    }
}

static void capture_line(void *ctx, const Ws *w, unsigned line) {
    (void)ctx;
    uint16_t row[WS_WIDTH];
    ws_render_line_rgb(w, line, row);
    for (unsigned x = 0; x < WS_WIDTH; ++x)
        pixels[line * WS_WIDTH + x] = 0xff000000u | (((row[x] >> 8) & 15) * 17u) << 16 |
                                      (((row[x] >> 4) & 15) * 17u) << 8 | ((row[x] & 15) * 17u);
}

static void pc_put(void *ctx, const void *data, uint32_t n) { fwrite(data, 1, n, (FILE *)ctx); }

static void pc_ws_state(PcBlockIo io, void *ctx, int load) {
    ws_state_io(&ws, io, ctx, load);
#ifdef M0BOY_PC_VULKAN
    if (load && composed) m0_vc_invalidate(&video_capture);     /* the RAM was written behind the marks */
#endif
}

static void state_write(void *data, uint32_t bytes, void *ctx)
{
    fwrite(data, 1, bytes, (FILE *)ctx);
}

static void state_read(void *data, uint32_t bytes, void *ctx)
{
    const size_t got = fread(data, 1, bytes, (FILE *)ctx);
    /* deepeel's snapshots end after the machine structure: the save RAM stays */
    if (data == ws.sram && !got && feof((FILE *)ctx))
        return;
    if (got != bytes) {
        fprintf(stderr, "short state file\n");
        exit(2);
    }
}

static void boot(uint8_t *sram) {
    ws_boot_model(&ws, (WsRom){read_rom, NULL, ws_rom_size, ws_rom_data}, true, NULL);
    ws.bizhawk_timing = true;
    ws.line = WS_HEIGHT + 1;
    ws_boot_bizhawk(&ws);
    if (sram) ws_attach_sram(&ws, sram, ws.cart_sram_size);
}

/* A scout's saved state is what the explorer's own snapshots hold: the machine
 * structure, without the save RAM ws_state_io streams after it. */
typedef struct { FILE *file; uint32_t left; } StructOnly;
static void struct_write(void *data, uint32_t bytes, void *ctx) {
    StructOnly *out = ctx;
    if (bytes > out->left) return;
    m0_train_write(data, bytes, out->file);
    out->left -= bytes;
}

/* The explorer's live tile: the picture, twice a second at most. */
static void scout_screen(void) {
    static time_t last;
    static uint32_t count;
    const time_t now = time(NULL);
    if (now == last) return;
    last = now;
    const struct { uint32_t size[2], frame[2], total; } head = {{WS_WIDTH, WS_HEIGHT}, {++count, 0}, 0};
    m0_scout_send('F', &head, sizeof head, pixels, sizeof pixels);
}

/* The buttons of m0_train.h on the WonderSwan: select moves the directions
 * from the Y pad to the X pad. */
static unsigned scout_keys(unsigned t) {
    const unsigned dirs = (t & 64 ? 0x0100u : 0) | (t & 16 ? 0x0200u : 0) | (t & 128 ? 0x0400u : 0) |
                          (t & 32 ? 0x0800u : 0);
    return (t & 4 ? dirs >> 4 : dirs) | (t & 1 ? 0x0004u : 0) | (t & 2 ? 0x0008u : 0) | (t & 8 ? 0x0002u : 0);
}

/* The next of the explorer's snapshots and buttons, frame after frame, until
 * m0_train_frame ends the program.  Only one frame in 64 is drawn. */
static int scout(uint8_t *sram) {
    for (;;) {
        FILE *f = m0_train_frame();
        if (f) {
            ws_state_io(&ws, m0_train_read, f, 1);
            m0_train_loaded(f); /* closes it */
        } else if (m0_train_over) {
            m0_train_over = 0;
            boot(sram); /* no snapshot to start over from */
        }
        ws_set_keys(&ws, (uint16_t)scout_keys(m0_train_pad));
        const int drawn = !(m0_train_frames & 63);
        const unsigned target = ws.frames + 1;
        while (ws.frames != target)
            if (ws_step_with_video(&ws, drawn ? capture_line : NULL, NULL) != WS_STEP_OK) {
                boot(sram); /* a path that stops the machine: play from the boot */
                break;
            }
        if (drawn && m0_scout_fd() >= 0) scout_screen();
        FILE *out = m0_scout_due();
        if (out) {
            StructOnly state = {out, sizeof ws};
            ws_state_io(&ws, struct_write, &state, 0);
            m0_scout_saved(out);
        }
    }
}

static unsigned keys_of(unsigned b) {
    /* the runtime's key word: Y1..Y4 = 0x100.. (up, right, down, left), A 4, B 8, Start 2 */
    return (b & PC_UP ? 0x0100u : 0) | (b & PC_DOWN ? 0x0400u : 0) | (b & PC_LEFT ? 0x0800u : 0) |
           (b & PC_RIGHT ? 0x0200u : 0) | (b & PC_B ? 0x0004u : 0) | (b & PC_A ? 0x0008u : 0) |
           (b & PC_START ? 0x0002u : 0);
}

int main(int argc, char **argv) {
#ifdef M0_ROM_EXTERNAL
    m0_romx_args(&argc, argv);
    if (!(ws_rom_data = m0_romx_load(WS_ROM_EXPECT_SIZE, WS_ROM_EXPECT_CRC32, WS_ROM_NAME))) return 2;
#endif
    unsigned limit = 0;
    const char *ppm = NULL, *input_path = NULL, *record_path = NULL;
    const char *ram_path = NULL, *state_path = NULL, *load_path = NULL, *video = NULL;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--frames") && i + 1 < argc) limit = (unsigned)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--ppm") && i + 1 < argc) ppm = argv[++i];
        else if (!strcmp(argv[i], "--input") && i + 1 < argc) input_path = argv[++i];
        else if (!strcmp(argv[i], "--record-input") && i + 1 < argc) record_path = argv[++i];
        else if (!strcmp(argv[i], "--ram-dump") && i + 1 < argc) ram_path = argv[++i];
        else if (!strcmp(argv[i], "--save-state") && i + 1 < argc) state_path = argv[++i];
        else if (!strcmp(argv[i], "--load-state") && i + 1 < argc) load_path = argv[++i];
        else if (!strcmp(argv[i], "--video") && i + 1 < argc) video = argv[++i];
        else if (!strcmp(argv[i], "--interp")) {
#ifdef WS_GEN_NATIVE
            ws_native = 0;
#endif
        } else { fprintf(stderr, "usage: ws_pc [--frames N] [--ppm shot.ppm] [--input f] [--record-input f] [--ram-dump f] [--save-state f] [--load-state f] [--video sdl|vulkan] [--interp]\n"); return 2; }
    }
    static const char *const names[7] = {"up", "down", "left", "right", "a", "b", "start"};
    static const unsigned bits[7] = {PC_UP, PC_DOWN, PC_LEFT, PC_RIGHT, PC_B, PC_A, PC_START};
    pc_input_t script = {0};
    if (input_path && !pc_input_load(&script, input_path, names, 7)) return 2;
    FILE *record = NULL;
    if (record_path) {
        record = fopen(record_path, "w");
        if (!record) { perror(record_path); return 2; }
        fprintf(record, "# WonderSwan input recording: <frame> <buttons>\n");
    }
    if (!ws_boot_model(&ws, (WsRom){read_rom, NULL, ws_rom_size, ws_rom_data}, true, NULL)) {
        fprintf(stderr, "not a WonderSwan cartridge the runtime can map\n");
        return 2;
    }
    ws.bizhawk_timing = true;
    ws.line = WS_HEIGHT + 1;
    ws_boot_bizhawk(&ws);
    uint8_t *sram = NULL;
    if (ws.cart_sram_size) {
        sram = calloc(1, ws.cart_sram_size);
        if (!sram || !ws_attach_sram(&ws, sram, ws.cart_sram_size)) return 2;
    }
    char save[1024], console[1024];
    /* A cartridge carries SRAM or a serial EEPROM, never both: one save file. */
    uint8_t *cart = sram ? sram : ws.cart_eeprom.size ? ws.cart_nv : NULL;
    size_t cart_size = sram ? ws.cart_sram_size : ws.cart_eeprom.size;
    {
        const char *b = strrchr(argv[0], '/');
        snprintf(save, sizeof save, "%s.sram", b ? b + 1 : argv[0]);
        FILE *f = cart && !m0_training() ? fopen(save, "rb") : NULL;
        if (f) { if (fread(cart, 1, cart_size, f)) {} fclose(f); }
        /* The console's own EEPROM, once a game has written to it. */
        snprintf(console, sizeof console, "%s.ieeprom", b ? b + 1 : argv[0]);
        f = !m0_training() ? fopen(console, "rb") : NULL;
        if (f) { if (fread(ws.internal_nv, 1, ws.internal_eeprom.size, f)) {} fclose(f); }
    }
    if (m0_training()) return scout(sram); /* no window, and the save file is left alone */
    if (load_path) {
        FILE *f = fopen(load_path, "rb");
        if (!f) { perror(load_path); return 2; }
        ws_state_io(&ws, state_read, f, 1);
        fclose(f);
    }
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS | SDL_INIT_TIMER)) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    PcFrontend pc = {0};
    pc.video = video;
    if (!pc_frontend_open(&pc, "m0boy WonderSwan", WS_WIDTH, WS_HEIGHT)) { SDL_Quit(); return 1; }
    audio = pc_audio_open(WS_AUDIO_RATE);
    if (audio) ws.audio.sink = audio_sink;

    pc.nominal_hz = 3072000.0 / 40704.0; /* 75.47 Hz */
    WsLineSink sink = capture_line;
#ifdef M0BOY_PC_VULKAN
    if (pc.vk && ws_capture_init(&video_capture) &&
        m0_vk_compositor(pc.vk, ws_comp_spirv, sizeof ws_comp_spirv, WS_WIDTH, WS_HEIGHT, WS_CAPTURE_MEMORY,
                         WS_CAPTURE_REG_WORDS)) {
        composed = 1;
        sink = ws_capture_line;
    }
    void *const sink_context = composed ? &video_capture : NULL;
#else
    void *const sink_context = NULL;
#endif
    unsigned frame = 0;
    int running = 1, status = 0;
    while (running && (!limit || frame < limit)) {
        pc_frontend_poll(&pc, 1);
        if (pc.quit) break;
        pc_frontend_states(&pc, argv[0], "ws", pc_ws_state);
        const unsigned b = pc_frontend_buttons(&pc);
        unsigned held = b;
        const unsigned script_keys = pc_input_keys(&script, frame);
        for (unsigned i = 0; i < 7; i++) if (script_keys & (1u << i)) held |= bits[i];
        if (record) {
            unsigned mask = 0;
            for (unsigned i = 0; i < 7; i++) if (held & bits[i]) mask |= 1u << i;
            pc_record_buttons(record, frame, mask, names, 7);
        }
        ws_set_keys(&ws, (uint16_t)keys_of(held));
        const unsigned target = ws.frames + 1;
        while (ws.frames != target) {
            const WsStep step = ws_step_with_video(&ws, sink, sink_context);
            if (step != WS_STEP_OK) {
                fprintf(stderr, "stopped at %04X:%04X: %s\n", ws.cs, ws.ip,
                        step == WS_STEP_HALTED ? "halted" : "unsupported opcode");
                running = 0; status = step == WS_STEP_HALTED ? 0 : 1;
                break;
            }
        }
        frame++;
        pc_audio_queue(audio, pcm, pcm_pairs * 2, WS_AUDIO_RATE);
        pcm_pairs = 0;
#ifdef M0BOY_PC_VULKAN
        if (composed) {
            if (!pc_frontend_present_gpu(&pc, &video_capture, WS_WIDTH, WS_HEIGHT)) {
                fprintf(stderr, "video: compositor failed, software rendering\n");
                composed = 0;
                sink = capture_line;
            }
        } else
#endif
        if (!pc_frontend_present(&pc, pixels, WS_WIDTH, WS_HEIGHT, WS_WIDTH)) break;
        if (!limit) pc_frontend_pace(&pc);
    }
#ifdef M0BOY_PC_VULKAN
    /* after the last frame only: the picture for --ppm and the run's fingerprint */
    if (composed && !m0_vk_read(pc.vk, pixels)) status = 1;
#endif
    if (ppm) {
        FILE *f = fopen(ppm, "wb");
        if (!f) status = 1;
        else {
            fprintf(f, "P6\n%u %u\n255\n", WS_WIDTH, WS_HEIGHT);
            for (unsigned i = 0; i < WS_WIDTH * WS_HEIGHT; i++) {
                const uint8_t px[3] = {(uint8_t)(pixels[i] >> 16), (uint8_t)(pixels[i] >> 8), (uint8_t)pixels[i]};
                fwrite(px, 1, 3, f);
            }
            fclose(f);
        }
    }
    if (cart) {
        FILE *f = fopen(save, "wb");
        if (f) { fwrite(cart, 1, cart_size, f); fclose(f); }
    }
    if (ws.internal_eeprom.dirty) {
        FILE *f = fopen(console, "wb");
        if (f) { fwrite(ws.internal_nv, 1, ws.internal_eeprom.size, f); fclose(f); }
    }
    uint32_t hash = 2166136261u;
    for (unsigned i = 0; i < WS_WIDTH * WS_HEIGHT; i++) hash = (hash ^ pixels[i]) * 16777619u;
    printf("frames=%u pc=%04x:%04x run_hash=%08x state_hash=%016llx\n", frame, ws.cs, ws.ip, hash,
           (unsigned long long)ws_state_hash(&ws));
    if (ram_path) {
        FILE *f = fopen(ram_path, "wb");
        if (!f || fwrite(ws.ram, 1, sizeof ws.ram, f) != sizeof ws.ram) { fprintf(stderr, "ram dump %s\n", ram_path); status = 1; }
        if (f) fclose(f);
    }
    if (state_path) {
        FILE *f = fopen(state_path, "wb");
        if (!f) { fprintf(stderr, "state %s\n", state_path); status = 1; }
        else { ws_state_io(&ws, state_write, f, 0); fclose(f); }
    }
    if (record) { fflush(record); pc_record_close(record); }
    if (audio) SDL_CloseAudioDevice(audio);
    free(sram);
    pc_frontend_close(&pc);
    SDL_Quit();
    (void)pc_put;
    return status;
}
