#include "pce_capture.h"
#include "m0_bench.h"
#ifdef M0BOY_BENCH_VULKAN
#include "m0_vk.h"
#include "pce_vdc_spirv.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define W 256u
#define H 240u
static M0VCapture capture;
static uint64_t patched, checksum;
static uint32_t frames_run;
static void hooked_noop(const pce_t *p, unsigned row) { (void)p; (void)row; }
static void vdc_reg(vdc_t *v, unsigned reg, unsigned value) {
    vdc_write(v, 0, (uint8_t)reg); vdc_write(v, 2, (uint8_t)value); vdc_write(v, 3, (uint8_t)(value >> 8));
}
static void vram_write(vdc_t *v, unsigned addr, uint16_t value) {
    vdc_reg(v, 0x00, addr); vdc_write(v, 0, 0x02);
    vdc_write(v, 2, (uint8_t)value); vdc_write(v, 3, (uint8_t)(value >> 8));
}
int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: pce_video_bench none|soft|capture|vulkan [frames]\n"); return 2; }
    const char *how = argv[1];
    const int gpu = !strcmp(how, "vulkan"), capturing = gpu || !strcmp(how, "capture");
    const unsigned frames = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 10) : 600;
    static uint8_t rom[32768];
    pce_init(rom, sizeof rom);
    machine.vdc.row_width = W;
    for (unsigned i = 0; i < 512; i++) {
        pce_bus_write(0x0402, (uint8_t)i); pce_bus_write(0x0403, (uint8_t)(i >> 8));
        uint16_t c = (uint16_t)((i * 73u) & 0x1FFu);
        pce_bus_write(0x0404, (uint8_t)c); pce_bus_write(0x0405, (uint8_t)(c >> 8));
    }
    for (unsigned i = 0; i < 32768; i++) vram_write(&machine.vdc, i, (uint16_t)(i * 29u + 11u));
    for (unsigned i = 0; i < 64; i++) {
        machine.vdc.sat[4 * i] = (uint16_t)(0x40 + (i % 24) * 8);
        machine.vdc.sat[4 * i + 1] = (uint16_t)(0x20 + (i * 9u) % 240u);
        machine.vdc.sat[4 * i + 2] = (uint16_t)((i * 7u) << 1);
        machine.vdc.sat[4 * i + 3] = (uint16_t)((i & 15u) | 0x80u);
    }
    memset(pce_sat_dirty, 1, sizeof pce_sat_dirty);
    if (!pce_capture_init(&capture, H)) return 2;
    if (!strcmp(how, "none") || capturing) {
        pce_video_capture_hook = hooked_noop;
        pce_video_capture_active = 1;
    } else if (strcmp(how, "soft") != 0) { fprintf(stderr, "unknown mode %s\n", how); return 2; }
#ifdef M0BOY_BENCH_VULKAN
    M0Vk *vk = NULL;
    if (gpu && (!(vk = m0_vk_open(NULL)) || !m0_vk_compositor(vk, pce_vdc_spirv, sizeof pce_vdc_spirv, W, H,
                                                              PCE_CAPTURE_MEMORY, PCE_CAPTURE_REG_WORDS))) return 77;
#else
    if (gpu) { fprintf(stderr, "built without Vulkan\n"); return 77; }
#endif
    const uint64_t start = m0_bench_thread_ns();
    for (unsigned f = 0; f < frames; ++f) {
        vdc_t *v = &machine.vdc;
        vdc_reg(v, 0x09, 0x10); vdc_reg(v, 0x0B, 31); vdc_reg(v, 0x0D, H - 1);
        vdc_reg(v, 0x05, 0xC0);
        v->vphase = 2; v->vcounter = 1000; v->burst_mode = 0; v->rcr_count = 0;
        v->bg_y = -1; v->row_width = W;
        for (unsigned i = 0; i < 8; i++)
            for (unsigned b = 0; b < 8; b++)
                vram_write(v, i * 16 + b, (uint16_t)(f + i * 3 + b * 5));
        for (unsigned i = 0; i < 32; i++) {
            machine.vdc.sat[4 * i + 1] = (uint16_t)(0x20 + (i * 9u + f * 3u) % 240u);
            machine.vdc.sat[4 * i + 3] = (uint16_t)((i & 15u) | ((f & 1u) ? 0x0080u : 0u));
        }
        memset(pce_sat_dirty, 1, sizeof pce_sat_dirty);
        vdc_reg(v, 0x07, f & 63u);
        vdc_reg(v, 0x08, (f * 3u) & 511u);
        for (unsigned y = 0; y < H; y++) {
            if ((y & 31) == 0) vdc_reg(v, 0x07, (f + y) & 1023u);
            uint16_t check[W];
            vdc_line(v, y + 1);
            if (!strcmp(how, "soft")) {
                for (unsigned x = 0; x < W; x++) check[x] = machine.vce_final[v->linebuf[x] & 0x1FF];
                checksum += check[0] + check[W / 2] + check[W - 1];
            } else checksum += capture.used & 255u;
            if (capturing) pce_capture_line(&capture, &machine, y);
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
    pce_video_capture_hook = NULL; pce_video_capture_active = 0;
    printf("emulation thread: %.4f ms/frame\n", frames ? (double)spent / 1e6 / frames : 0.0);
    printf("%s: %u frames (%u run), %llu bytes of video memory per frame, check %llu\n", how, frames, frames_run,
           (unsigned long long)(patched / (frames ? frames : 1)), (unsigned long long)checksum);
    return 0;
}
