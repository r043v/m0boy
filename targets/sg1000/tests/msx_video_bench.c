/* CPU cost per frame of the two ways to hand an MSX TMS9918A
 * frame over, on a generated scene that really draws: Graphics II tiles,
 * maps, sprites, 24 mid-frame VRAM writes and animated tiles each frame.
 * Run under `perf stat -e instructions:u` in each mode and subtract `none`
 * (the same scene, lines thrown away):
 *   msx_video_bench none|soft|capture|vulkan [frames] */
#include "sg_capture.h"
#include "m0_bench.h"
#ifdef M0BOY_BENCH_VULKAN
#include "m0_vk.h"
#include "sg_tms_spirv.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static M0VCapture capture;
static uint16_t linebuf[SG_WIDTH] __attribute__((aligned(4)));
static uint8_t staging[1 << 20];
static uint64_t patched, checksum;
static uint32_t frames_run;

static void soft_row(void *ctx, unsigned y, uint16_t *pixels)
{
    (void)ctx; (void)y;
    memcpy(linebuf, pixels, SG_WIDTH * sizeof *linebuf);
    checksum += linebuf[0] + linebuf[SG_WIDTH / 2] + linebuf[SG_WIDTH - 1];
}

static void wr(uint16_t a, uint8_t v)
{
    machine.vram[a] = v;
    sg_video_dirty[a >> 8] = 1;
}

static void port_write(uint16_t a, uint8_t v)
{
    /* same observable effect as the VDP data port, without the CPU timing */
    wr(a, v);
}

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: msx_video_bench none|soft|capture|vulkan [frames]\n"); return 2; }
    const char *how = argv[1];
    const int gpu = !strcmp(how, "vulkan"), capturing = gpu || !strcmp(how, "capture");
    const unsigned frames = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 10) : 600;
    static uint8_t rom[16384];
    rom[0] = 'A'; rom[1] = 'B'; rom[2] = 0x10; rom[3] = 0x40;
    rom[0x10] = 0xf3; rom[0x11] = 0x18; rom[0x12] = 0xfe;
    sg1000_init(rom, sizeof rom, NULL);
    if (!sg_capture_init(&capture)) return 2;
    for (uint32_t a = 0; a < 0x1000; ++a) port_write((uint16_t)a, (uint8_t)(a * 37u >> 3)); /* tiles */
    for (uint32_t a = 0x0800; a < 0x1000; ++a) port_write((uint16_t)a, (uint8_t)(a * 13u + 7u));
    for (uint32_t i = 0; i < 768; ++i) { /* map: 24 rows x 32 columns at 1800 */
        port_write((uint16_t)(0x1800 + 2 * (i % 768)), (uint8_t)(i * 7u));
        port_write((uint16_t)(0x1800 + 2 * (i % 768) + 1), (uint8_t)((i & 15u) << 4));
    }
    for (uint32_t i = 0; i < 96; ++i) port_write((uint16_t)(0x1b00 + i), (uint8_t)(i * 29u));
    for (uint32_t i = 0; i < 32; ++i) {
        port_write((uint16_t)(0x1b00 + 4 * i), (uint8_t)(i * 5u % 160));
        port_write((uint16_t)(0x1b00 + 4 * i + 1), (uint8_t)(i * 17u));
        port_write((uint16_t)(0x1b00 + 4 * i + 2), (uint8_t)(i & 31));
        port_write((uint16_t)(0x1b00 + 4 * i + 3), (uint8_t)((i % 15) + 1));
    }
    port_write(0x3b00 + 31 * 4, 208);
    /* Graphics II: colour base 2000 (reg 3 = 0x80), pattern 0000 (reg 4=3),
     * name 1800 (reg 2=0x06), sprite table 1b00 (reg 5=0x36), display on */
    machine.vdp[0] = 2;
    machine.vdp[1] = 0x40;
    machine.vdp[2] = 0x06;
    machine.vdp[3] = 0x80;
    machine.vdp[4] = 0x03;
    machine.vdp[5] = 0x36;
    machine.vdp[6] = 0x00;
    machine.vdp[7] = 0x01;
    machine.sat_base = 0x1b00;
    machine.sprites_dirty = 1;
    if (!strcmp(how, "soft")) { machine.row = soft_row; machine.row_out = linebuf; }
    else if (capturing) sg_capture_attach(&capture);
    else if (strcmp(how, "none") != 0) { fprintf(stderr, "unknown mode %s\n", how); return 2; }

#ifdef M0BOY_BENCH_VULKAN
    M0Vk *vk = NULL;
    if (gpu && (!(vk = m0_vk_open(NULL)) || !m0_vk_compositor(vk, sg_tms_spirv, sizeof sg_tms_spirv, SG_WIDTH, SG_HEIGHT,
                                                            SG_CAPTURE_MEMORY, SG_CAPTURE_REG_WORDS))) return 77;
#else
    if (gpu) { fprintf(stderr, "built without Vulkan\n"); return 77; }
#endif
    const uint64_t start = m0_bench_thread_ns();
    for (unsigned f = 0; f < frames; ++f) {
        machine.frame_start = f * SG_FRAME_CYCLES;
        machine.render_line = 0;
        machine.render_at = machine.frame_start + SG_LINE_CYCLES;
        /* animated tiles, map and sprites */
        for (unsigned i = 0; i < 8; ++i)
            for (unsigned b = 0; b < 32; ++b)
                port_write((uint16_t)(0x0800 + i * 32 + b), (uint8_t)(f + i * 3 + b * 5));
        for (unsigned i = 0; i < 24; ++i)
            port_write((uint16_t)(0x1840 + 64 * i + 2 * (f & 31)), (uint8_t)(f + i * 7));
        for (unsigned i = 0; i < 32; ++i)
            port_write((uint16_t)(0x1b00 + 4 * i + 1), (uint8_t)(i * 17 + f * 3));
        for (unsigned line = 0; line < SG_HEIGHT; ++line) {
            if ((line & 7) == 0) /* a raster effect write in the middle of the frame */
                port_write((uint16_t)(0x1800 + ((line / 8) % 24) * 64 + (f & 63)), (uint8_t)(f + line));
            machine.cyc = machine.frame_start + (line + 1) * SG_LINE_CYCLES;
            sg1000_vdp_catchup();
            if (!strcmp(how, "soft")) checksum += linebuf[0];
            else if (capturing) checksum += capture.used & 255u;
        }
        if (capturing) {
            for (uint32_t i = 0; i < capture.patches; ++i) patched += capture.patch[i].size;
            if (capture.used && capture.used <= sizeof staging) memcpy(staging, capture.data, capture.used);
            checksum += staging[0];
            #ifdef M0BOY_BENCH_VULKAN
            if (vk) { if (!m0_vk_composite(vk, &capture)) return 1; }
            else
#endif
            m0_vc_reset(&capture);
        }
        frames_run++;
    }
    const uint64_t spent = m0_bench_thread_ns() - start;
#ifdef M0BOY_BENCH_VULKAN
    if (vk) m0_vk_close(vk);
#endif
    printf("emulation thread: %.4f ms/frame\n", frames ? (double)spent / 1e6 / frames : 0.0);
    if (capturing) sg_capture_detach();
    printf("%s: %u frames (%u run), %llu bytes of video memory per frame, check %llu\n", how, frames, frames_run,
           (unsigned long long)(patched / (frames ? frames : 1)), (unsigned long long)checksum);
    return 0;
}
