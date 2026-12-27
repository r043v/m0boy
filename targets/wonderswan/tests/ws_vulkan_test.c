/* The Vulkan backend against the software renderer: synthetic frames (random memory and registers in every video
 * mode, changes from line to line, several frames in a row) composited from the capture and read back must be
 * pixel identical; then the presentation into a headless surface against a CPU model of the scaling and filters.
 * Returns 77 (skipped) without a Vulkan device. */
#include "m0_vk.h"
#include "ws_capture.h"
#include "ws_comp_spirv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { fprintf(stderr, "failed at line %d\n", __LINE__); exit(1); } } while (0)

static uint32_t seed = 1;
static unsigned rnd(unsigned n)
{
    seed = seed * 1664525u + 1013904223u;
    return (unsigned)(((uint64_t)(seed >> 8) * n) >> 24);
}

static uint8_t rom(void *context, uint32_t offset) { (void)context; return (uint8_t)offset; }

static uint32_t expected[WS_WIDTH * WS_HEIGHT], got[WS_WIDTH * WS_HEIGHT];
static Ws ws;
static M0VCapture capture;

static void line(unsigned y)
{
    uint16_t row[WS_WIDTH];
    ws_render_line_rgb(&ws, y, row);
    for (unsigned x = 0; x < WS_WIDTH; ++x)
        expected[y * WS_WIDTH + x] = 0xff000000u | (((row[x] >> 8) & 15) * 17u) << 16 |
                                     (((row[x] >> 4) & 15) * 17u) << 8 | ((row[x] & 15) * 17u);
    ws_capture_line(&capture, &ws, y);
}

static void ports(void)
{
    for (unsigned p = 0; p < sizeof ws.display; ++p) ws.display[p] = (uint8_t)rnd(256);
    ws.display[0] |= rnd(4) ? 7 : 0;
    ws.display[0x1a] = rnd(16) ? 0 : 1;
    if (rnd(2)) { ws.display[5] = (uint8_t)rnd(32); ws.display[6] = (uint8_t)(64 + rnd(65)); }
}

static void sprite_table(void)
{
    for (unsigned i = 0; i < sizeof ws.sprites; i += 4) {
        ws.sprites[i] = (uint8_t)rnd(256);
        ws.sprites[i + 1] = (uint8_t)rnd(256);
        ws.sprites[i + 2] = (uint8_t)rnd(176);      /* crowded lines */
        ws.sprites[i + 3] = (uint8_t)rnd(256);
    }
}

static void poke(unsigned count)
{
    for (unsigned i = 0; i < count; ++i) {
        const unsigned where = rnd(4);
        const uint32_t a = where == 0 ? 0xfe00 + rnd(512) : where == 1 ? 0x2000 + rnd(0x2000) : rnd(0x10000);
        ws_write(&ws, a, (uint8_t)(rnd(3) ? rnd(256) : 0));
    }
}

static void frame(M0Vk *vk, unsigned n, unsigned mode, int mid_frame)
{
    ws.video_mode = (uint8_t)(mode << 5);
    for (unsigned y = 0; y < WS_HEIGHT; ++y) {
        if (mid_frame && !rnd(9)) poke(1 + rnd(40));
        if (mid_frame && !rnd(11)) ws.display[0x10 + rnd(4)] = (uint8_t)rnd(256);
        if (mid_frame && !rnd(29)) ports();
        if (mid_frame && !rnd(37)) sprite_table();
        line(y);
    }
    CHECK(m0_vk_composite(vk, &capture));
    CHECK(m0_vk_read(vk, got));
    for (unsigned i = 0; i < WS_WIDTH * WS_HEIGHT; ++i)
        if (got[i] != expected[i]) {
            fprintf(stderr, "frame %u mode %u: pixel %u,%u is %08x, the software renderer says %08x\n", n, mode,
                    i % WS_WIDTH, i / WS_WIDTH, got[i], expected[i]);
            exit(1);
        }
}

/* ---- presentation ---------------------------------------------------- */

static VkSurfaceKHR headless(void *context, VkInstance instance)
{
    (void)context;
    const PFN_vkCreateHeadlessSurfaceEXT create =
        (PFN_vkCreateHeadlessSurfaceEXT)vkGetInstanceProcAddr(instance, "vkCreateHeadlessSurfaceEXT");
    const VkHeadlessSurfaceCreateInfoEXT info = { .sType = VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT };
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    return create && create(instance, &info, NULL, &surface) == VK_SUCCESS ? surface : VK_NULL_HANDLE;
}

static uint32_t window_w, window_h;
static void window_size(void *context, uint32_t *w, uint32_t *h) { (void)context; *w = window_w; *h = window_h; }

static uint32_t shade(uint32_t c, unsigned percent)
{
    return (((c >> 16) & 255) * percent / 100) << 16 | (((c >> 8) & 255) * percent / 100) << 8 |
           ((c & 255) * percent / 100);
}

/* The 3 x 3 cells of targets/consoles/pc/pc_frontend.c (filter_frame). */
static uint32_t cell(uint32_t c, unsigned filter, unsigned i, unsigned j)
{
    static const uint32_t dmg[4] = { 0x0f380f, 0x306230, 0x8bac0f, 0x9bbc0f };
    uint32_t body = c, edge = shade(c, 60);
    if (filter == 2) {
        const unsigned lum = (((c >> 16) & 255) * 616 + ((c >> 8) & 255) * 604 + (c & 255) * 224) >> 11;
        body = dmg[lum >= 176 ? 3 : lum >= 120 ? 2 : lum >= 64 ? 1 : 0];
        edge = shade(body, 74);
    }
    if (filter == 1 || filter == 2) return i == 1 && j == 1 ? body : edge;
    if (filter == 5) return i == 2 || j == 2 ? 0 : body;
    if (filter == 4) return j == 1 ? body : shade(body, 55);
    if (filter == 3) {
        const uint32_t mask = 255u << (16 - 8 * i);
        return (shade(body, j == 2 ? 45 : 100) & mask) | (shade(body, j == 2 ? 11 : 25) & ~mask);
    }
    return body;
}

static void check_window(M0Vk *vk, const uint32_t *source, int x, int y, int w, int h, unsigned filter)
{
    static uint32_t window[1024 * 1024];
    CHECK(m0_vk_present(vk, x, y, w, h, filter));
    CHECK(m0_vk_read_window(vk, window, sizeof window / 4));
    const unsigned factor = filter ? 3 : 1, tw = WS_WIDTH * factor, th = WS_HEIGHT * factor;
    for (unsigned py = 0; py < window_h; ++py)
        for (unsigned px = 0; px < window_w; ++px) {
            uint32_t want = 0;
            const int ax = (int)px - x, ay = (int)py - y;
            if (ax >= 0 && ay >= 0 && ax < w && ay < h) {
                const unsigned fx = (unsigned)((uint64_t)(2 * ax + 1) * tw / (2u * (unsigned)w));
                const unsigned fy = (unsigned)((uint64_t)(2 * ay + 1) * th / (2u * (unsigned)h));
                want = source[fy / factor * WS_WIDTH + fx / factor] & 0xffffff;
                if (filter) want = cell(want, filter, fx % 3, fy % 3);
            }
            if ((window[py * window_w + px] & 0xffffff) != want) {
                fprintf(stderr, "window %u,%u filter %u: %08x, expected %06x\n", px, py, filter,
                        window[py * window_w + px], want);
                exit(1);
            }
        }
}

static void present_test(void)
{
    static const char *const extensions[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME };
    const M0VkConfig config = { .extensions = extensions, .extension_count = 2, .surface = headless, .size = window_size,
                                .pace = M0_VK_PRESENT_VSYNC, .image_usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT };
    window_w = 700;
    window_h = 500;
    M0Vk *vk = m0_vk_open(&config);
    if (!vk) {
        fprintf(stderr, "no headless surface: presentation not tested\n");
        return;
    }
    /* a picture from the CPU ... */
    static uint32_t source[WS_WIDTH * WS_HEIGHT];
    for (unsigned i = 0; i < WS_WIDTH * WS_HEIGHT; ++i) source[i] = 0xff000000u | (rnd(256) << 16 | rnd(256) << 8 | rnd(256));
    CHECK(m0_vk_upload(vk, source, WS_WIDTH, WS_HEIGHT, WS_WIDTH));
    CHECK(m0_vk_read(vk, got) && !memcmp(got, source, sizeof source));
    for (unsigned filter = 0; filter < 6; ++filter) check_window(vk, source, 14, 34, 672, 432, filter);
    check_window(vk, source, -20, -30, 800, 540, 0);      /* cut by the window */
    window_w = 640;                                      /* resized */
    window_h = 480;
    m0_vk_resized(vk);
    check_window(vk, source, 0, 0, 640, 480, 4);
    /* ... and one from the compositor, on the same window */
    CHECK(m0_vk_compositor(vk, ws_comp_spirv, sizeof ws_comp_spirv, WS_WIDTH, WS_HEIGHT, WS_CAPTURE_MEMORY,
                           WS_CAPTURE_REG_WORDS));
    m0_vc_invalidate(&capture);
    frame(vk, 1000, 6, 1);
    check_window(vk, expected, 96, 96, 448, 288, 0);
    m0_vk_close(vk);
}

int main(int argc, char **argv)
{
    const unsigned rounds = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 10) : 60; /* more: longer random run */
    M0Vk *vk = m0_vk_open(NULL);
    if (!vk) {
        fprintf(stderr, "no Vulkan device: skipped\n");
        return 77;
    }
    CHECK(m0_vk_compositor(vk, ws_comp_spirv, sizeof ws_comp_spirv, WS_WIDTH, WS_HEIGHT, WS_CAPTURE_MEMORY,
                           WS_CAPTURE_REG_WORDS));
    CHECK(ws_boot_model(&ws, (WsRom){ rom, NULL, 65536, NULL }, true, NULL));
    CHECK(ws_capture_init(&capture));
    for (uint32_t a = 0; a < 0x10000; ++a) ws_write(&ws, a, (uint8_t)(rnd(3) ? rnd(256) : 0));
    static const unsigned modes[] = { 0, 4, 6, 7, 5 };     /* mono, colour 2bpp, 4bpp planar, 4bpp packed */
    unsigned n = 0;
    for (unsigned round = 0; round < rounds; ++round)
        for (unsigned m = 0; m < sizeof modes / sizeof *modes; ++m, ++n) {
            ports();
            sprite_table();
            poke(rnd(600));
            frame(vk, n, modes[m], round & 1);
        }
    /* a frame nobody consumed is dropped: the next one carries the whole memory again */
    poke(100);
    line(0);
    poke(100);
    frame(vk, n++, 6, 1);
    printf("%s: %u frames identical\n", m0_vk_device_name(vk), n);
    m0_vk_close(vk);
    present_test();
    m0_vc_close(&capture);
    return 0;
}
