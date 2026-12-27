#include "gba_aot_code.h"
#include "gba_capture.h"
#include "m0_vk.h"
#include "gba_raw.h"
#include "gba_hd.h"
#include <time.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

static GbaBus g;
static uint32_t picture[160 * 960];
static uint16_t reference[320][480];
static int hd, benchmark;
static int values, constant, mixed, single;
static unsigned cadence = 1;
static unsigned group_lines;
static double compose_wall, read_wall;
static double elapsed;

static double now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1000.;
}

// Sample live memory before HBlank. Reject negative coordinates before
// division so truncation cannot pull an outside sample into the image.
static int reference_line(unsigned y)
{
    for (int dy = 0; dy < 2; ++dy)
        for (int x = 0; x < 480; ++x) {
            int u = 2 * g.affine[0][0] + x * (int16_t)g.io[16] + dy * (int16_t)g.io[17];
            int v = 2 * g.affine[0][1] + x * (int16_t)g.io[18] + dy * (int16_t)g.io[19];
            const uint8_t *p = g.palette;
            if (u >= 0 && u < 240 * 512 && v >= 0 && v < 160 * 512)
                p = g.vram + 2 * (240 * (v / 512) + u / 512);
            unsigned color = (p[0] | p[1] << 8) & 0x7fff;
            reference[2*y + dy][x] = color;
            if (!dy && !(x & 1) && color != g.pixels[y][x/2]) {
                fprintf(stderr, "native anchor mismatch (%d,%u)\n", x/2, y);
                return 1;
            }
        }
    return 0;
}

enum Scene { MODE3, MODE4, MODE5, TEXT, MIXED, AFFINE, LIST, OBJECTS, EFFECTS, SCENES };
static const char *names[] = {"mode3", "mode4", "mode5", "text", "mixed", "affine",
                              "list", "objects", "effects"};
static uint16_t order[160][240];
static unsigned count[160];

void gba_test_object(unsigned y, unsigned n)
{
    if (y < 160 && count[y] < 128) order[y][count[y]++] = n + 1;
}

static void attr(unsigned n, unsigned field, unsigned v)
{
    unsigned at = n * 8 + field * 2;
    g.oam[at] = v;
    g.oam[at + 1] = v >> 8;
}

static void setup(enum Scene scene)
{
    for (unsigned i = 0; i < sizeof g.palette; ++i)
        g.palette[i] = (uint8_t)(i * 73 + i / 7);
    if (scene == MODE4)
        for (unsigned i = 0; i < 38400; i += 13)
            g.vram[i] = g.vram[0xa000 + i] = 0;
    if (scene < LIST) return;
    memset(order, 0, sizeof order);
    memset(count, 0, sizeof count);
    memset(g.vram + 0x10000, 0x11, 2048);
    memset(g.vram + 0x10800, 0x22, 2048);
    memset(g.vram + 0x11000, 0, 2048);
    for (unsigned n = 0; n < 128; ++n) {
        attr(n, 0, 0x200);
        attr(n, 3, n % 3 == 0 ? 256 : 0);
    }
    /* Equal priorities, transparent priority donor, semi-transparent
     * object, object window and double-size affine with mosaic. */
    for (unsigned n = 0; n < 6; ++n) {
        const unsigned flags[] = {0, 0, 0, 0x400, 0x800, 0x3300};
        attr(n, 0, flags[n]);
        attr(n, 1, 0xc000 | (n * 24));
        attr(n, 2, n < 2 ? 0x800 + n * 64 : n * 64);
    }
    /* Priority 1 loses to the promoted pixel at x=60, wins at x=115. */
    attr(3, 1, 0xc000 | 56);
    attr(3, 2, 0x440);
    /* 15 offscreen 64-wide objects exhaust only the short budget.
     * Entry 21 must appear on alternate lines. */
    for (unsigned n = 6; n <= 21; ++n) {
        attr(n, 0, 96);
        attr(n, 1, 0xc000 | (n == 21 ? 32 : 244));
        attr(n, 2, 64);
    }
}

static void configure(enum Scene scene, unsigned y)
{
    static const unsigned display[] = {0x403, 0x404, 0x405, 0xf00, 0x701,
                                       0xc02, 0x1040, 0x1040, 0xff40};
    g.dispcnt = display[scene];
    if (scene == MODE4 || scene == MODE5) g.dispcnt |= (y & 1) << 4;
    if (scene >= LIST) g.dispcnt |= (y & 1) << 5;
    for (unsigned bg = 0; bg < 4; ++bg) {
        g.io[4 + bg] = (bg << 14) | (bg << 9) | ((bg & 1) ? 0x2080 : 0)
                     | ((bg + y / 16) & 3) | (scene == EFFECTS ? 64 : 0);
        g.io[8 + bg * 2] = 501 + bg;
        g.io[9 + bg * 2] = 250 + bg;
    }
    for (unsigned i = 0; i < 2; ++i) {
        g.affine[i][0] = i ? 240 * 256 : -512;
        g.affine[i][1] = (int)y * 256 - 256;
        g.io[16 + i * 8] = i ? -275 : 263;
        g.io[17 + i * 8] = 73;
        g.io[18 + i * 8] = i ? -23 : 19;
        g.io[19 + i * 8] = 256;
    }
    if (scene == MODE4) {
        /* Only the backdrop brightens, exposing index-zero transparency. */
        g.io[40] = 0xa0;
        g.io[42] = 16;
    }
    if (scene == EFFECTS) {
        g.window_on[0] = y < 120;
        g.window_on[1] = y >= 16;
        g.io[32] = 0xb420;
        g.io[33] = 0x4078;
        g.io[36] = 0x353f;
        g.io[37] = 0x3e03;
        g.io[38] = 0x3245;
        g.io[40] = 0x3f3f | (((y / 8) & 3) << 6);
        g.io[41] = y & 2 ? 0x1f19 : 0x070b;
        g.io[42] = y & 31;
        g.green_swap = y & 1;
        if (y == 159) g.dispcnt |= 128;
    }
}

static int filtering, enabled;
static unsigned captured;
static double capture_us;
static void (*capture_line)(GbaBus *, unsigned);

static void timed_line(GbaBus *bus, unsigned y)
{
    double start = now_us();
    capture_line(bus, y);
    capture_us += now_us() - start;
    ++captured;
}

static int compare(M0Vk *vk, M0VCapture *c, enum Scene scene)
{
    static uint8_t rom[16];
    if (!gba_init(&g, NULL, 0, rom, sizeof rom)) return 1;
    for (unsigned i = 0; i < sizeof g.vram; ++i)
        g.vram[i] = (uint8_t)(i * 37 + i / 241);
    setup(scene);
    unsigned initial = g.vram[0] | (g.vram[1] << 8);
    m0_vc_invalidate(c);
    gba_capture_attach(c);
    if (filtering) {
        c->filter_first_region = enabled;
        captured = 0;
        capture_us = 0;
        capture_line = gba_video_capture_hook;
        gba_video_capture_hook = timed_line;
    }
    g.dispcnt = 0x403;
    for (unsigned y = 0; y < 160; ++y) {
        gba_lcd_advance(&g, y * GBA_LINE + GBA_HBLANK - 1 - g.now);
        /* Revisit the same texel across HBlanks, then exercise signed
         * fractional steps and clipping on both axes. */
        g.affine[0][0] = y < 80 ? 0 : 239 * 256 + 127;
        g.affine[0][1] = y < 80 ? 0 : (int)y * 256;
        g.io[16] = y < 80 ? 256 : -289;
        g.io[18] = y < 80 ? 0 : 47;
        if (hd || benchmark) {
            g.io[17] = y < 80 ? -129 : 257;
            g.io[19] = y < 80 ? 513 : -255;
        }
        if (scene != MODE3) configure(scene, y);
        gba_draw_line(&g);
        if (hd && reference_line(y)) return 1;
        gba_lcd_advance(&g, 1);
        if (!cadence || (y + 1) % cadence) continue;
        uint32_t value = constant ? initial : 0x8000 | (y * 173);
        if ((mixed && ((y + 1) / cadence) % mixed == 1) ||
            (single && (y + 1) / cadence == 1))
            value = g.vram[0] | (g.vram[1] << 8);
        if (!gba_memory(&g, 0x06000000, 2, A4_WRITE, &value)) return 1;
    }
    gba_lcd_advance(&g, 160 * GBA_LINE - g.now);
    M0VCapture *frame = gba_capture_take();
    if (!frame || frame->failed || frame->first || frame->end != 160 ||
        (!filtering && frame->patches < (cadence ? 160 / cadence : 1))) return 1;
    if (filtering && captured != 160) return 1;
    if (values) {
        unsigned count = cadence && !(enabled && constant) ? 160 / cadence : 1;
        if (mixed && enabled && cadence) count -= count / mixed;
        if (single && enabled && cadence) count -= 1;
        if (frame->patches != count ||
            frame->used != GBA_CAPTURE_MEMORY + (count - 1) * M0_VC_BLOCK) {
            fprintf(stderr, "Unexpected capture: %u patches, %u bytes\n", frame->patches, frame->used);
            return 1;
        }
        for (unsigned j = 0; j < count; ++j) {
            M0VcPatch p = frame->patch[j];
            /* Skip the first write of each group after the initial snapshot. */
            unsigned write = j;
            if (mixed && enabled && j) write += 1 + (j - 1) / (mixed - 1);
            if (single && enabled && j) write += 1;
            unsigned line = write * cadence;
            unsigned src = j ? GBA_CAPTURE_MEMORY + (j - 1) * M0_VC_BLOCK : 0;
            unsigned expected = j && !constant ? 0x8000 | ((line - 1) * 173) : initial;
            if ((mixed || single) && cadence) {
                unsigned last = line;
                if ((mixed && write % mixed == 1) || (single && write == 1))
                    last -= cadence;
                expected = last ? 0x8000 | ((last - 1) * 173) : initial;
            }
            if (p.line != line || p.src != src || p.dst != (j ? GBA_CAPTURE_VRAM : 0) ||
                p.size != (j ? M0_VC_BLOCK : GBA_CAPTURE_MEMORY) ||
                (frame->data[src] | (frame->data[src + 1] << 8)) != expected ||
                (j && memcmp(frame->data + src + 2, frame->data + 2, M0_VC_BLOCK - 2))) {
                fprintf(stderr, "Unexpected copy range or payload at line %u\n", line);
                return 1;
            }
        }
    }
    if (group_lines && (frame->patches != 1 || frame->patch[0].line != 0)) {
        fprintf(stderr, "Expected only the initial video memory snapshot\n");
        return 1;
    }
    /* Composite resets the counters. Retain the spans for diagnostics
     * until the next capture. */
    unsigned spans = frame->patches;
    if (scene == OBJECTS) {
        unsigned first = (g.palette[514] | g.palette[515] << 8) & 0x7fff;
        unsigned second = (g.palette[516] | g.palette[517] << 8) & 0x7fff;
        if (first == second || g.pixels[0][32] != first ||
            g.pixels[0][60] != first || g.pixels[0][115] != second) {
            fprintf(stderr, "invalid tie or priority donor fixture\n");
            return 1;
        }
    }
    if (scene == LIST && (count[128] != 1 || order[128][0] != 22 || count[129])) return 1;
    for (unsigned y = 0; y < 160; ++y)
        frame->regs[y * frame->reg_words + 39] = scene == LIST;
    double start = now_us();
    if (!m0_vk_composite(vk, frame)) return 1;
    if (benchmark && !m0_vk_finish_frame(vk)) return 1;
    double split = now_us();
    if (!m0_vk_read(vk, picture)) return 1;
    elapsed = now_us() - start;
    compose_wall = split - start;
    read_wall = elapsed - compose_wall;
    unsigned width = hd ? 480 : 240;
    for (unsigned y = 0; y < (hd ? 320 : 160); ++y)
        for (unsigned x = 0; x < width; ++x) {
            unsigned expected = hd ? reference[y][x] : scene == LIST ? order[y][x] : g.pixels[y][x];
            if (picture[y * width + x] == expected) continue;
            fprintf(stderr, "%s (%u,%u) CPU=%04x Vulkan=%08x\nregs:", names[scene], x, y,
                    expected, picture[y * width + x]);
            if (hd) y /= 2;
            for (unsigned i = 0; i < frame->reg_words; ++i)
                fprintf(stderr, " %08x", frame->regs[y * frame->reg_words + i]);
            fprintf(stderr, "\n");
            for (unsigned i = 0; i < spans && frame->patch[i].line <= y; ++i) {
                M0VcPatch p = frame->patch[i];
                fprintf(stderr, "line %u dst=%x src=%x bytes=%u\n", p.line, p.dst, p.src, p.size);
            }
            return 1;
        }
    if (!benchmark) printf("%s: %u %s matched (%u spans)\n", names[scene], width * (hd ? 320 : 160),
           scene == LIST ? "slots" : "BGR555", spans);
    return 0;
}

static int check_resize(M0Vk *vk)
{
    const unsigned scales[] = {1, 2, 1, 2};
    for (unsigned i = 0; i < 4; ++i) {
        unsigned w = 240 * scales[i], h = 160 * scales[i];
        for (unsigned j = 0; j < w * h; ++j) picture[j] = j ^ (i << 24);
        if (!m0_vk_upload(vk, picture, w, h, w)) return 1;
        memset(picture, 0xff, sizeof picture);
        if (!m0_vk_read(vk, picture) ||
            m0_vk_read_capacity(vk) != (i ? sizeof picture : sizeof picture / 4)) return 1;
        for (unsigned j = 0; j < w * h; ++j)
            if (picture[j] != (j ^ (i << 24))) return 1;
        if (w * h < 160 * 960 && picture[w * h] != UINT32_MAX) return 1;
    }
    return 0;
}

static int ring_check(M0Vk *vk)
{
    static uint8_t rom[16];
    static uint32_t expected[160 * 240], got[160 * 240];
    M0VCapture capture = {0};
    if (!m0_vk_compositor(vk, gba_raw, sizeof gba_raw, 240, 160,
                          GBA_CAPTURE_MEMORY, GBA_CAPTURE_REG_WORDS) ||
        !gba_capture_init(&capture)) return 1;
    int failed = 0;
    for (unsigned f = 0; f < 7 && !failed; ++f) {
        if (!gba_init(&g, NULL, 0, rom, sizeof rom)) return 1;
        for (unsigned i = 0; i < sizeof g.vram; ++i)
            g.vram[i] = (uint8_t)(i * 37 + i / 241 + f * 11);
        setup(MODE3);
        m0_vc_invalidate(&capture);
        gba_capture_attach(&capture);
        g.dispcnt = 0x403;
        for (unsigned y = 0; y < 160; ++y) {
            gba_lcd_advance(&g, y * GBA_LINE + GBA_HBLANK - 1 - g.now);
            g.affine[0][0] = y < 80 ? 0 : 239 * 256 + 127;
            g.affine[0][1] = y < 80 ? 0 : (int)y * 256;
            g.io[16] = y < 80 ? 256 : -289;
            g.io[18] = y < 80 ? 0 : 47;
            gba_draw_line(&g);
            gba_lcd_advance(&g, 1);
            if ((y + 1) % 8 == 0) {
                uint32_t value = 0x8000u | (uint32_t)((f * 160 + y) * 173);
                if (!gba_memory(&g, 0x06000000, 2, A4_WRITE, &value)) return 1;
            }
        }
        gba_lcd_advance(&g, 160 * GBA_LINE - g.now);
        M0VCapture *frame = gba_capture_take();
        if (!frame || frame->failed || frame->first || frame->end != 160) return 1;
        if (!m0_vk_composite(vk, frame)) return 1;
        gba_capture_detach();
        if (f == 6)
            for (unsigned y = 0; y < 160; ++y)
                for (unsigned x = 0; x < 240; ++x)
                    expected[y * 240 + x] = g.pixels[y][x];
    }
    if (!m0_vk_finish_frame(vk) || !m0_vk_read(vk, got)) return 1;
    for (unsigned i = 0; i < 160 * 240; ++i)
        if (got[i] != expected[i]) {
            fprintf(stderr, "ring mismatch at %u: CPU=%04x Vulkan=%08x\n", i, expected[i], got[i]);
            failed = 1;
            break;
        }
    if (!failed) printf("ring: 7 frames, 2 slots matched\n");
    m0_vc_close(&capture);
    return failed;
}

int main(int argc, char **argv)
{
    hd = argc > 1 && !strcmp(argv[1], "2x");
    int fixed = argc == 5 && !strcmp(argv[4], "fixed");
    values = argc == 5 && (!strcmp(argv[4], "values") || !strcmp(argv[4], "values-reverse"));
    int same = argc == 5 && (!strcmp(argv[4], "same") || !strcmp(argv[4], "same-reverse"));
    mixed = argc == 5 && (!strcmp(argv[4], "mixed") || !strcmp(argv[4], "mixed-reverse"));
    if (mixed) mixed = 2;
    if (argc == 5 && (!strcmp(argv[4], "quarter") || !strcmp(argv[4], "quarter-reverse"))) mixed = 4;
    if (argc == 5 && (!strcmp(argv[4], "tenth") || !strcmp(argv[4], "tenth-reverse"))) mixed = 10;
    single = argc == 5 && (!strcmp(argv[4], "single") || !strcmp(argv[4], "single-reverse"));
    filtering = mixed || single || same ||
                (argc == 5 && (!strcmp(argv[4], "vary") || !strcmp(argv[4], "vary-reverse")));
    const char *offset_option = getenv("M0_VK_OFFSETS");
    int direct = filtering && offset_option && !strcmp(offset_option, "direct");
    int offsets = filtering && offset_option && !strcmp(offset_option, "1");
    values |= filtering;
    int updates = argc == 5 && (!strcmp(argv[4], "updates") || !strcmp(argv[4], "updates-reverse"));
    int barriers = argc == 5 && (!strcmp(argv[4], "barriers") || !strcmp(argv[4], "barriers-reverse"));
    int reverse = argc == 5 && (!strcmp(argv[4], "quarter-reverse") ||
                               !strcmp(argv[4], "tenth-reverse") ||
                               !strcmp(argv[4], "mixed-reverse") || !strcmp(argv[4], "single-reverse") ||
                               !strcmp(argv[4], "same-reverse") ||
                               !strcmp(argv[4], "vary-reverse") || !strcmp(argv[4], "values-reverse") || !strcmp(argv[4], "reverse") || !strcmp(argv[4], "barriers-reverse") || !strcmp(argv[4], "updates-reverse"));
    int paired = values || updates || barriers || reverse || (argc == 5 && !strcmp(argv[4], "pair"));
    int profile = (argc == 4 || fixed || paired) && !strcmp(argv[1], "1x") && !strcmp(argv[2], "bench");
    if (argc > 3) {
        if (!profile || (strcmp(argv[3], "1") && strcmp(argv[3], "8") && strcmp(argv[3], "0"))) return 2;
        cadence = argv[3][0] - '0';
        if (fixed) {
            group_lines = cadence ? cadence : 160;
            cadence = 0;
        }
    }
    benchmark = profile || (argc == 3 && !strcmp(argv[2], "bench"));
    M0VkConfig config = {0};
    M0Vk *vk = m0_vk_open(&config);
    if (!vk) return 77;
    puts(m0_vk_device_name(vk));
    if (argc == 2 && !strcmp(argv[1], "resize")) {
        int result = check_resize(vk);
        m0_vk_close(vk);
        return result;
    }
    if (argc == 2 && !strcmp(argv[1], "ring")) {
        int result = ring_check(vk);
        m0_vk_close(vk);
        return result;
    }
    M0VCapture capture = {0};
    int failed = !m0_vk_compositor(vk, hd ? gba_hd : gba_raw,
                                  hd ? sizeof gba_hd : sizeof gba_raw, hd ? 960 : 240, 160,
                                  GBA_CAPTURE_MEMORY, GBA_CAPTURE_REG_WORDS)
              || !gba_capture_init(&capture);
    const char *option = getenv("M0_VK_SPLIT");
    const int split = option && !strcmp(option, "1");
    if (benchmark && !m0_vk_enable_timing(vk, split)) {
        fprintf(stderr, "Vulkan timestamps unavailable\n");
        failed = 1;
    }
    if (fixed) m0_vk_limit_dispatch_lines(vk, group_lines);
    const unsigned interval = cadence;
    const unsigned warmup = paired ? 40 : 20;
    unsigned runs = paired ? 240 : benchmark ? 120 : hd ? 1 : SCENES;
    for (unsigned i = 0; !failed && i < runs; ++i) {
        if (paired) {
            fixed = (i & 1u) ^ reverse;
            enabled = offsets ? (fixed ? M0_VC_SHADOW : M0_VC_OFFSETS) : (filtering && !fixed);
            if (direct) enabled = fixed ? 0 : M0_VC_OFFSETS;
            constant = filtering ? same : values && fixed;
            cadence = (barriers || (fixed && !values)) ? 0 : interval;
            group_lines = (barriers || (fixed && !values)) ? (interval ? interval : 160) : 0;
            if (barriers) m0_vk_replay_barriers(vk, !fixed);
            if (updates) m0_vk_replay_barriers(vk, fixed);
            m0_vk_limit_dispatch_lines(vk, group_lines);
        }
        failed = compare(vk, &capture, benchmark ? MODE3 : i);
        if (!failed && benchmark) {
            unsigned dispatches = m0_vk_dispatches(vk);
            unsigned lines = (barriers || (fixed && !values)) ? group_lines : cadence ? cadence : 160;
            if (enabled && constant) lines = 160;
            unsigned expected_dispatches = 160 / lines;
            if (mixed && enabled && cadence) expected_dispatches -= expected_dispatches / mixed;
            if (single && enabled && cadence) expected_dispatches -= 1;
            if (profile && dispatches != expected_dispatches) {
                fprintf(stderr, "Frame %u: unexpected dispatch count %u\n", i, dispatches);
                failed = 1;
                break;
            }
            unsigned copies = values || (updates && !fixed) ? dispatches : 1;
            unsigned barriers_expected = barriers && fixed ? 2 : 2 * dispatches;
            if ((values || updates || barriers) && (m0_vk_patch_copies(vk) != copies ||
                             m0_vk_patch_barriers(vk) != barriers_expected)) {
                fprintf(stderr, "Frame %u: unexpected patch copies or barriers\n", i);
                failed = 1;
                break;
            }
            double gpu, copy, phases[2];
            failed = !m0_vk_times_us(vk, &gpu, &copy, phases);
            if (failed) fprintf(stderr, "Invalid GPU timestamps at frame %u\n", i);
            if (!failed && i >= warmup) {
                M0VkReadTimes r = m0_vk_read_times_us(vk);
                printf("%.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f",
                       elapsed, compose_wall, read_wall, gpu, copy, r.allocation, r.recording,
                       r.submission, r.wait, r.copy, r.conversion, r.release);
                if (split) printf(" %.3f %.3f", phases[0], phases[1]);
                if (profile) printf(" %u", dispatches);
                if (paired) printf(" %d %u", fixed, cadence);
                if (values || updates || barriers) printf(" %u %u", m0_vk_patch_barriers(vk), m0_vk_patch_copies(vk));
                if (filtering) printf(" %.3f %d %d", capture_us,
                                      single ? -1 : mixed ? mixed : constant, enabled);
                putchar('\n');
            }
        }
        gba_capture_detach();
    }
    m0_vc_close(&capture);
    m0_vk_close(vk);
    return failed;
}
