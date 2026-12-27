#include "snes_capture.h"
#include "m0_bench.h"
#ifdef M0BOY_BENCH_VULKAN
#include "m0_vk.h"
#include "snes_ppu_spirv.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define W 256u
#define H 224u
snes_t machine;
static M0VCapture capture;
static uint64_t patched, checksum;
static uint32_t frames_run;
int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: snes_video_bench none|soft|capture|vulkan [frames]\n"); return 2; }
    const char *how = argv[1];
    const int gpu = !strcmp(how, "vulkan"), capturing = gpu || !strcmp(how, "capture");
    const unsigned frames = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 10) : 600;
    memset(&machine, 0, sizeof machine);
    machine.ppu_regs[0] = 0x0f;
    machine.ppu_regs[1] = 0x08;
    machine.ppu_regs[2] = 0x30; machine.ppu_regs[4] = 0x07; machine.ppu_regs[3] = 0x30;
    machine.ppu_regs[5] = 0x01; machine.ppu_regs[6] = 0; machine.ppu_regs[7] = 0xfc;
    machine.ppu_regs[8] = 0xfc; machine.ppu_regs[9] = 0xfc; machine.ppu_regs[10] = 0xfc;
    machine.ppu_regs[11] = 0xfc; machine.ppu_regs[12] = 0xfc; machine.ppu_regs[13] = 0xfc;
    machine.ppu_regs[0x2c] = 0x1f; machine.ppu_regs[0x30] = 0;
    machine.ppu_regs[0x31] = 0; machine.ppu_regs[0x33] = 0;
    for (unsigned i = 0; i < 65536; i++) machine.vram[i] = (uint8_t)(i * 37u + (i >> 8) * 13u);
    for (unsigned i = 0; i < 512; i++) machine.cgram[i] = (uint8_t)((i * 29u) & 0x7f);
    for (unsigned i = 0; i < 544; i++) machine.oam[i] = (uint8_t)(i * 11u + 40u);
    for (unsigned i = 0; i < 8; i++) machine.scroll[i] = (uint16_t)(i * 37u);
    memset(snes_vram_dirty, 1, sizeof snes_vram_dirty); memset(snes_cgram_dirty, 1, sizeof snes_cgram_dirty);
    memset(snes_oam_dirty, 1, sizeof snes_oam_dirty);
    if (!snes_capture_init(&capture)) return 2;
    if (strcmp(how, "none") && strcmp(how, "soft") && !capturing) { fprintf(stderr, "unknown mode %s\n", how); return 2; }
    unsigned char rowbuf[W * 3];
#ifdef M0BOY_BENCH_VULKAN
    M0Vk *vk = NULL;
    if (gpu && (!(vk = m0_vk_open(NULL)) || !m0_vk_compositor(vk, snes_ppu_spirv, sizeof snes_ppu_spirv, W, H,
                                                              SNES_CAPTURE_MEMORY, SNES_CAPTURE_REG_WORDS))) return 77;
#else
    if (gpu) { fprintf(stderr, "built without Vulkan\n"); return 77; }
#endif
    const uint64_t start = m0_bench_thread_ns();
    for (unsigned f = 0; f < frames; f++) {
        for (unsigned i = 0; i < 8; i++) {
            const unsigned a = (0x200u + i) * 32u;
            for (unsigned b = 0; b < 16; b++) {
                machine.vram[a + b] = (uint8_t)(f + i * 3 + b * 5);
                snes_vram_dirty[(a + b) >> 8] = 1;
            }
        }
        machine.scroll[0] = (uint16_t)(f & 0x3ff);
        machine.scroll[1] = (uint16_t)(f * 3 & 0x3ff);
        machine.ppu_regs[7] = (uint8_t)((0xfc + (f & 3)) & 0xff);
        for (unsigned y = 0; y < H; y++) {
            if ((y & 31) == 0) { machine.cgram[1] = (uint8_t)(f + y); snes_cgram_dirty[0] = 1; }
            if (!strcmp(how, "soft")) {
                snes_render_line(y, rowbuf);
                checksum += rowbuf[0] + rowbuf[W * 3 / 2] + rowbuf[W * 3 - 1];
            } else if (capturing) {
                snes_capture_line(&capture, &machine, y);
                checksum += capture.used & 255u;
            }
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
    printf("%s: %u frames (%u run), %llu bytes of video memory per frame, check %llu\n", how, frames, frames_run,
           (unsigned long long)(patched / (frames ? frames : 1)), (unsigned long long)checksum);
    return 0;
}
