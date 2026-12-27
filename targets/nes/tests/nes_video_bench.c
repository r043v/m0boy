/* CPU cost per frame of handing an NES frame over, on a generated scene:
 * background tiles, 32 sprites, scrolling, animated tiles and sprites, and
 * mid-frame register writes.  Run under `perf stat -e instructions:u` in
 * each mode and subtract `none` (the same scene, lines thrown away):
 *   nes_video_bench none|soft|capture|vulkan [frames] */
#include "nes_capture.h"
#include "m0_bench.h"
#ifdef M0BOY_BENCH_VULKAN
#include "m0_vk.h"
#include "nes_ppu_spirv.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static M0VCapture capture;
static uint64_t patched, checksum;
static uint32_t frames_run;

static void hooked_noop(const nes_ppu_t *ppu, unsigned line)
{
    (void)ppu; (void)line;
}

static void on_row(void *host, unsigned line, const uint16_t *pixels)
{
    (void)host; (void)line;
    checksum += pixels[0] + pixels[128] + pixels[255];
}

static void wr_chr(uint16_t a, uint8_t v)
{
    ((uint8_t *)machine.ppu.chr)[a & 0x1fffu] = v;
    nes_chr_dirty[(a & 0x1fffu) >> 8] = 1;
}
static void wr_nt(uint16_t a, uint8_t v)
{
    machine.ppu.nametable[a & 0x7ffu] = v;
    nes_video_nt_dirty[(a & 0x7ffu) >> 8] = 1;
}

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: nes_video_bench none|soft|capture|vulkan [frames]\n"); return 2; }
    const char *how = argv[1];
    const int gpu = !strcmp(how, "vulkan"), capturing = gpu || !strcmp(how, "capture");
    const unsigned frames = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 10) : 600;
    static uint8_t prg[16384], chr[8192];
    prg[0x3ffc] = 0x00; prg[0x3ffd] = 0x80;
    for (unsigned i = 0; i < sizeof chr; i++) chr[i] = (uint8_t)(i * 37u >> 2);
    nes_init(prg, sizeof prg, chr, sizeof chr, 1);
    machine.ppu.chr_writable = 0;
    machine.row = on_row;
    if (!nes_capture_init(&capture)) return 2;
    for (unsigned i = 0; i < 8192; i++) wr_chr((uint16_t)i, (uint8_t)(i * 29u + 11u));
    for (unsigned i = 0; i < 2048; i++) wr_nt((uint16_t)i, (uint8_t)(i * 13u + 7u));
    for (unsigned i = 0; i < 32; i++) {
        machine.ppu.palette[i] = (uint8_t)((i * 5u + 1u) & 0x3fu);
        machine.ppu.oam[4 * i] = (uint8_t)(i * 7u);
        machine.ppu.oam[4 * i + 1] = (uint8_t)(i * 11u);
        machine.ppu.oam[4 * i + 2] = (uint8_t)((i * 3u) & 3u);
        machine.ppu.oam[4 * i + 3] = (uint8_t)(i * 9u);
    }
    machine.ppu.ctrl = 0x08;
    machine.ppu.mask = 0x1e;
    machine.ppu.x = 3;
    machine.ppu.v = 0x0000;
    machine.ppu.t = 0x0000;
    if (!strcmp(how, "none")) nes_video_capture_hook = hooked_noop;
    else if (capturing) nes_capture_attach(&capture);
    else if (strcmp(how, "soft") != 0) { fprintf(stderr, "unknown mode %s\n", how); return 2; }

#ifdef M0BOY_BENCH_VULKAN
    M0Vk *vk = NULL;
    if (gpu && (!(vk = m0_vk_open(NULL)) || !m0_vk_compositor(vk, nes_ppu_spirv, sizeof nes_ppu_spirv, 256, 240,
                                                              NES_CAPTURE_MEMORY, NES_CAPTURE_REG_WORDS))) return 77;
#else
    if (gpu) { fprintf(stderr, "built without Vulkan\n"); return 77; }
#endif
    const uint64_t start = m0_bench_thread_ns();
    for (unsigned f = 0; f < frames; ++f) {
        for (unsigned i = 0; i < 8; ++i)
            for (unsigned b = 0; b < 16; ++b)
                wr_chr((uint16_t)(i * 16 + b), (uint8_t)(f + i * 3 + b * 5));
        for (unsigned i = 0; i < 24; ++i)
            wr_nt((uint16_t)(64 * i + 2 * (f & 31)), (uint8_t)(f + i * 7));
        for (unsigned i = 0; i < 32; ++i)
            machine.ppu.oam[4 * i + 3] = (uint8_t)(i * 9u + f * 3u);
        machine.ppu.x = (uint8_t)(f & 7);
        for (unsigned y = 0; y < 240; ++y) {
            if ((y & 15) == 0) {
                machine.ppu.x = (uint8_t)((y >> 4) & 7);
                machine.ppu.v = (uint16_t)(((y >> 3) & 31) << 5);
            }
            machine.ppu.status &= (uint8_t)~0x40u;
            nes_ppu_line(&machine.ppu, y);
            checksum += capture.used & 255u;
        }
        if (capturing) {
            for (uint32_t i = 0; i < capture.patches; ++i) patched += capture.patch[i].size;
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
    if (capturing) nes_capture_detach();
    else if (!strcmp(how, "none")) nes_video_capture_hook = NULL;
    printf("%s: %u frames (%u run), %llu bytes of video memory per frame, check %llu\n", how, frames, frames_run,
           (unsigned long long)(patched / (frames ? frames : 1)), (unsigned long long)checksum);
    return 0;
}
