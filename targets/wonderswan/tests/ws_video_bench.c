/* CPU cost per frame of the two ways to hand a WonderSwan frame over, on a generated scene that really draws:
 * two full screens, a window, 128 sprites, tiles, map and sprites animated, one scroll register changed on every
 * line.  Run under `perf stat -e instructions:u` in each mode and subtract `none` (the same scene, lines thrown
 * away):
 *   ws_video_bench none|soft|capture|vulkan [frames] [mono] */
#include "ws_capture.h"
#include "m0_bench.h"
#ifdef M0BOY_BENCH_VULKAN
#include "m0_vk.h"
#include "ws_comp_spirv.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t rom(void *context, uint32_t offset) { (void)context; return (uint8_t)offset; }

static Ws ws;
static M0VCapture capture;
static uint32_t pixels[WS_WIDTH * WS_HEIGHT];
static uint8_t staging[1 << 20];
static uint64_t patched, checksum;

static void none(void *context, const Ws *w, unsigned line) { (void)context; (void)w; (void)line; }

static void soft(void *context, const Ws *w, unsigned line)
{
    (void)context;
    uint16_t row[WS_WIDTH];
    ws_render_line_rgb(w, line, row);
    for (unsigned x = 0; x < WS_WIDTH; ++x)
        pixels[line * WS_WIDTH + x] = 0xff000000u | (((row[x] >> 8) & 15) * 17u) << 16 |
                                      (((row[x] >> 4) & 15) * 17u) << 8 | ((row[x] & 15) * 17u);
}

static void raster(void) { ws.display[0x10] += 1; }     /* the game's line interrupt */

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: ws_video_bench none|soft|capture|vulkan [frames] [mono]\n"); return 2; }
    const char *how = argv[1];
    const int gpu = !strcmp(how, "vulkan"), capturing = gpu || !strcmp(how, "capture");
    const unsigned frames = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 10) : 600;
    const int mono = argc > 3 && !strcmp(argv[3], "mono");
    WsLineSink sink = !strcmp(how, "soft") ? soft : capturing ? ws_capture_line : none;
    if (!ws_boot_model(&ws, (WsRom){ rom, NULL, 65536, NULL }, true, NULL) || !ws_capture_init(&capture)) return 2;
    for (uint32_t a = 0x2000; a < 0xc000; ++a) ws_write(&ws, a, (uint8_t)(a * 37u >> 3));   /* tiles */
    for (uint32_t i = 0; i < 1024; ++i) {
        ws_write(&ws, 0x800 + 2 * i, (uint8_t)(1 + i % 500));     /* screen 1 map */
        ws_write(&ws, 0x800 + 2 * i + 1, (uint8_t)((i & 15) << 1));
        ws_write(&ws, 0x1000 + 2 * i, (uint8_t)(i * 7 % 300));    /* screen 2 map */
        ws_write(&ws, 0x1000 + 2 * i + 1, (uint8_t)((i & 7) << 1));
    }
    for (uint32_t i = 0; i < 512; ++i) ws_write(&ws, 0xfe00 + i, (uint8_t)(i * 29));
    for (uint32_t i = 0; i < 128; ++i) {                          /* sprite table at 0x3000 >> 9 */
        ws_write(&ws, 0x1800 + 4 * i, (uint8_t)(1 + i));
        ws_write(&ws, 0x1800 + 4 * i + 1, (uint8_t)((i & 7) << 1));
        ws_write(&ws, 0x1800 + 4 * i + 2, (uint8_t)(i * 9 % 144));
        ws_write(&ws, 0x1800 + 4 * i + 3, (uint8_t)(i * 23));
    }
    ws.video_mode = mono ? 0 : 0xc0;
    ws.display[0] = 0x27;                       /* both screens, sprites, screen 2 window */
    ws.display[1] = 0x01;
    ws.display[4] = 0x0c;
    ws.display[6] = 128;
    ws.display[7] = 0x21;
    ws.display[8] = 8; ws.display[9] = 8; ws.display[0xa] = 215; ws.display[0xb] = 135;
    for (unsigned i = 0x1c; i < 0x40; ++i) ws.display[i] = (uint8_t)(i * 17);
#ifdef M0BOY_BENCH_VULKAN
    M0Vk *vk = NULL;
    if (gpu && (!(vk = m0_vk_open(NULL)) || !m0_vk_compositor(vk, ws_comp_spirv, sizeof ws_comp_spirv, WS_WIDTH, WS_HEIGHT,
                                                            WS_CAPTURE_MEMORY, WS_CAPTURE_REG_WORDS))) return 77;
#else
    if (gpu) { fprintf(stderr, "built without Vulkan\n"); return 77; }
#endif
    const uint64_t start = m0_bench_thread_ns();
    for (unsigned f = 0; f < frames; ++f) {
        for (unsigned i = 0; i < 16; ++i)                          /* eight animated tiles' worth */
            for (unsigned b = 0; b < 16; ++b) ws_write(&ws, 0x4000 + i * 32 + b, (uint8_t)(f + i + b));
        for (unsigned i = 0; i < 32; ++i) ws_write(&ws, 0x800 + 64 * i + 2 * (f & 31), (uint8_t)(f + i));
        for (unsigned i = 0; i < 128; ++i) ws_write(&ws, 0x1800 + 4 * i + 3, (uint8_t)(i * 23 + f));
        ws.display[0x11] = (uint8_t)f;
        ws.display[0x12] = (uint8_t)(f >> 1);
        for (unsigned line = 0; line < 159; ++line) {
            raster();
            ws_video_clock(&ws, 256, sink, &capture);
        }
        /* the frame handed over: here, thrown away */
        for (uint32_t i = 0; i < capture.patches; ++i) patched += capture.patch[i].size;
        if (capture.used && capture.used <= sizeof staging) memcpy(staging, capture.data, capture.used);
        checksum += staging[0] + pixels[f % (WS_WIDTH * WS_HEIGHT)];
        #ifdef M0BOY_BENCH_VULKAN
            if (vk) { if (!m0_vk_composite(vk, &capture)) return 1; }
            else
#endif
            m0_vc_reset(&capture);
    }
    const uint64_t spent = m0_bench_thread_ns() - start;
#ifdef M0BOY_BENCH_VULKAN
    if (vk) m0_vk_close(vk);
#endif
    printf("emulation thread: %.4f ms/frame\n", frames ? (double)spent / 1e6 / frames : 0.0);
    printf("%s %s: %u frames (%u run), %llu bytes of video memory per frame, check %llu\n", how, mono ? "mono" : "colour",
           frames, (unsigned)ws.frames, (unsigned long long)(patched / (frames ? frames : 1)),
           (unsigned long long)checksum);
    return 0;
}
