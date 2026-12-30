/* The compositor against the software scanout, on the same machine: every pixel format, both swaps, several
 * palettes.  Returns 77 (skipped) without a Vulkan device. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "gp32_capture.h"
#include "gp32_frame.h"
#include "gp32_lcd_spirv.h"
#include "m0_vk.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)
#define PIXELS (GP32_LCD_WIDTH * GP32_LCD_HEIGHT)

static uint32_t seed = 1;
static uint32_t rnd(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed;
}

static void put(S3c2400 *s, uint32_t address, uint32_t value)
{
    if (!s3c2400_bus_write(&s->bus, S3C2400_STORE, address, 4, value).accepted)
        exit(2);
}

int main(void)
{
    static uint8_t bios[GP32_BIOS_SIZE] = { 0xfe, 0xff, 0xff, 0xea }; /* b . */
    M0Vk *vk = m0_vk_open(NULL);
    if (!vk)
        return 77;
    CHECK(m0_vk_compositor(vk, gp32_lcd_spirv, sizeof(gp32_lcd_spirv), GP32_LCD_WIDTH, GP32_LCD_HEIGHT,
                           GP32_VC_MEMORY, GP32_LCD_LINE_WORDS));
    m0_vk_compositor_picture(vk, GP32_LCD_HEIGHT, GP32_LCD_WIDTH);
    M0VCapture capture;
    CHECK(gp32_capture_init(&capture));

    S3c2400 *s = malloc(sizeof(*s));
    Gp32LcdCapture *raw = calloc(1, sizeof(*raw));
    static uint32_t want[PIXELS], got[PIXELS];
    CHECK(s && raw);
    CHECK(s3c2400_boot(s, bios, sizeof(bios), (Arm920tConfig){0}, (S3c2400Hooks){0}, (S3c2400Video){0}));
    uint8_t curve[256];
    for (unsigned i = 0; i < 256; ++i)
        curve[i] = (uint8_t)(235.0 * pow(i / 255.0, 1.22) + 0.5);
    const uint32_t base = S3C2400_SDRAM_BASE + 0x100000u;
    for (uint32_t offset = 0; offset < PIXELS * 2u; offset += 4)
        put(s, base + offset, rnd());

    unsigned frames = 0;
    for (unsigned mode = 8; mode <= 12; ++mode) {
        for (unsigned swap = 0; swap < 4; ++swap) {
            const unsigned halfwords = GP32_LCD_WIDTH * (1u << (mode - 8)) / 16u;
            put(s, 0x14a00000, 0);
            put(s, 0x14a00004, (GP32_LCD_HEIGHT - 1u) << 14);
            put(s, 0x14a00008, (GP32_LCD_WIDTH - 1u) << 8);
            put(s, 0x14a00010, swap);
            put(s, 0x14a00014, base >> 1);
            put(s, 0x14a00018, (base + halfwords * 2u * GP32_LCD_HEIGHT) >> 1);
            put(s, 0x14a0001c, halfwords);
            for (unsigned i = 0; i < 256; ++i)
                put(s, 0x14a00400 + 4 * i, rnd() & 0xffffu);
            put(s, 0x14a00000, (mode << 1) | (3u << 5) | 1u);

            s->lcd_capture = raw;
            const uint64_t from = s->frames;
            while (s->frames < from + 2)
                CHECK(s3c2400_run(s, 100000) <= S3C2400_STOP_FRAME);
            gp32_capture_frame(&capture, &raw->frames[raw->back ^ 1u]);
            static uint32_t turned[PIXELS];
            gp32_frame_turned(&raw->frames[raw->back ^ 1u], turned);
            s->lcd_capture = NULL;
            s3c2400_screen(s, want);

            CHECK(m0_vk_composite(vk, &capture));
            CHECK(m0_vk_read(vk, got));
            for (unsigned i = 0; i < PIXELS; ++i) {
                const uint32_t c = want[i];
                const uint32_t shown = (uint32_t)curve[c >> 16 & 255] << 16 | (uint32_t)curve[c >> 8 & 255] << 8 |
                                       curve[c & 255];
                const unsigned px = i % GP32_LCD_WIDTH, py = i / GP32_LCD_WIDTH;
                CHECK(turned[(GP32_LCD_WIDTH - 1 - px) * GP32_LCD_HEIGHT + py] == shown);
                if ((got[(GP32_LCD_WIDTH - 1 - px) * GP32_LCD_HEIGHT + py] & 0xffffffu) != shown) {
                    fprintf(stderr, "mode %u swap %u pixel %u,%u: %06x instead of %06x\n", mode, swap,
                            px, py, got[(GP32_LCD_WIDTH - 1 - px) * GP32_LCD_HEIGHT + py] & 0xffffffu, shown);
                    return 1;
                }
            }
            ++frames;
        }
    }
    printf("%s: %u GP32 frames identical\n", m0_vk_device_name(vk), frames);
    m0_vk_close(vk);
    m0_vc_close(&capture);
    free(raw);
    free(s);
    return 0;
}
