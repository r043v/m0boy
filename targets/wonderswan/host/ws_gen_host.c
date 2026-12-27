/* Generated desktop harness for a WonderSwan project: the cartridge is
 * embedded in ws_cart.c (or loaded at run time with --rom-external), the
 * machine boots as the PC window does (BizHawk timing and start IO), and
 * the run prints the image and state fingerprints.  With WS_GEN_NATIVE the
 * same binary can play the interpreter oracle: --interp switches ws_native
 * off. */
#include "ws.h"
#include "ws_bizhawk_boot.h"
#include "m0_state_io.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef M0_ROM_EXTERNAL
#include "m0_rom_ext.h"
#include "ws_rom_id.h"
extern const uint8_t *ws_rom_data;
extern const unsigned ws_rom_size;
#else
extern const uint8_t ws_rom_data[];
extern const unsigned ws_rom_size;
#endif
#ifdef WS_GEN_NATIVE
extern int ws_native;
#endif

static uint8_t read_rom(void *context, uint32_t offset)
{
    (void)context;
    return ws_rom_data[offset];
}

static uint32_t pixels[WS_HEIGHT * WS_WIDTH];

static void capture_line(void *context, const Ws *ws, unsigned line)
{
    (void)context;
    uint16_t row[WS_WIDTH];
    ws_render_line_rgb(ws, line, row);
    for (unsigned x = 0; x < WS_WIDTH; ++x)
        pixels[line * WS_WIDTH + x] = 0xff000000u |
            (((uint32_t)(row[x] >> 8) & 15u) * 17u) << 16 |
            (((uint32_t)(row[x] >> 4) & 15u) * 17u) << 8 |
            ((uint32_t)(row[x] & 15u) * 17u);
}

static void state_write(void *data, uint32_t bytes, void *ctx) { fwrite(data, 1, bytes, (FILE *)ctx); }
static void state_read(void *data, uint32_t bytes, void *ctx)
{
    if (fread(data, 1, bytes, (FILE *)ctx) != bytes) {
        fprintf(stderr, "short state file\n");
        exit(2);
    }
}

int main(int argc, char **argv)
{
#ifdef M0_ROM_EXTERNAL
    m0_romx_args(&argc, argv);
    if (!(ws_rom_data = m0_romx_load(WS_ROM_EXPECT_SIZE, WS_ROM_EXPECT_CRC32, WS_ROM_NAME))) return 2;
#endif
    unsigned limit = 60, done = 0;
    const char *ppm_path = NULL, *ram_path = NULL, *save_path = NULL, *load_path = NULL;
    const char *input_path = NULL;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--frames") && i + 1 < argc) limit = (unsigned)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--ppm") && i + 1 < argc) ppm_path = argv[++i];
        else if (!strcmp(argv[i], "--ram-dump") && i + 1 < argc) ram_path = argv[++i];
        else if (!strcmp(argv[i], "--save-state") && i + 1 < argc) save_path = argv[++i];
        else if (!strcmp(argv[i], "--load-state") && i + 1 < argc) load_path = argv[++i];
        else if (!strcmp(argv[i], "--input") && i + 1 < argc) input_path = argv[++i];
        else if (!strcmp(argv[i], "--interp")) {
#ifdef WS_GEN_NATIVE
            ws_native = 0;
#endif
        } else {
            fprintf(stderr, "usage: %s [--frames N] [--ppm f] [--ram-dump f] [--save-state f] [--load-state f] [--input f] [--interp]\n", argv[0]);
            return 2;
        }
    }
    static Ws ws;
    if (!ws_boot_model(&ws, (WsRom){read_rom, NULL, ws_rom_size, ws_rom_data}, true, NULL)) {
        fprintf(stderr, "not a WonderSwan cartridge the runtime can map\n");
        return 2;
    }
    ws.bizhawk_timing = true;
    ws.line = WS_HEIGHT + 1;
    ws_boot_bizhawk(&ws);
    FILE *input = input_path ? fopen(input_path, "r") : NULL;
    if (input_path && !input) { perror(input_path); return 2; }
    if (load_path) {
        FILE *f = fopen(load_path, "rb");
        if (!f) { perror(load_path); return 2; }
        ws_state_io(&ws, state_read, f, 1);
        fclose(f);
    }
    uint8_t *sram = NULL;
    if (ws.cart_sram_size) {
        sram = calloc(1, ws.cart_sram_size);
        if (!sram || !ws_attach_sram(&ws, sram, ws.cart_sram_size)) return 2;
    }
    unsigned input_frame = 0;
    WsStep result = WS_STEP_OK;
    uint64_t steps = 0;
    while (result == WS_STEP_OK && done < limit) {
        if (input) {
            unsigned keys;
            while (input_frame <= ws.frames) {
                if (fscanf(input, "%x", &keys) != 1) { fclose(input); input = NULL; break; }
                ws_set_keys(&ws, (uint16_t)keys);
                ++input_frame;
            }
        }
        const unsigned target = ws.frames + 1;
        while (ws.frames != target && result == WS_STEP_OK) {
            result = ws_step_with_video(&ws, capture_line, NULL);
            ++steps;
        }
        ++done;
    }
    if (input) fclose(input);
    uint32_t hash = 2166136261u;
    for (unsigned i = 0; i < WS_WIDTH * WS_HEIGHT; ++i) hash = (hash ^ pixels[i]) * 16777619u;
    printf("frames=%u pc=%04x:%04x run_hash=%08x state_hash=%016llx steps=%llu\n",
           done, ws.cs, ws.ip, hash, (unsigned long long)ws_state_hash(&ws),
           (unsigned long long)steps);
    if (ppm_path) {
        FILE *f = fopen(ppm_path, "wb");
        if (!f) return 2;
        fprintf(f, "P6\n%u %u\n255\n", WS_WIDTH, WS_HEIGHT);
        for (unsigned i = 0; i < WS_WIDTH * WS_HEIGHT; ++i) {
            const uint8_t px[3] = {(uint8_t)(pixels[i] >> 16), (uint8_t)(pixels[i] >> 8), (uint8_t)pixels[i]};
            fwrite(px, 1, 3, f);
        }
        fclose(f);
    }
    if (ram_path) {
        FILE *f = fopen(ram_path, "wb");
        if (!f || fwrite(ws.ram, 1, sizeof ws.ram, f) != sizeof ws.ram) return 2;
        fclose(f);
    }
    if (save_path) {
        FILE *f = fopen(save_path, "wb");
        if (!f) return 2;
        ws_state_io(&ws, state_write, f, 0);
        fclose(f);
    }
    free(sram);
    return result == WS_STEP_HALTED || (limit && done >= limit) ? 0 : 1;
}
