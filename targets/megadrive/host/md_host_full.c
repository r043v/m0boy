#include "md_full.h"
#include "m0_desync.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The Mega Drive full runtime's headless desktop harness: the same machine
 * as md_pc (shared 68000 regions, VDP, Z80, PSG/YM2612) without SDL.  It
 * prints the fingerprints the conformance tests compare and, with
 * M0_COVERAGE set, md_full_cpu.c reports the interpreted instruction heads
 * in deepeel coverage v1. */
static void trace_frame(const MdFull *m) {
    if (!m0_desync_on()) return;
    uint8_t regs[M0_DESYNC_M68K], sound[M0_DESYNC_Z80], board[18], clocks[24], *p;
    M0_DESYNC_M68K_REGS(regs, m, 0);
    M0_DESYNC_Z80_REGS(sound, &m->sound_cpu);
    memcpy(board, m->ssf_bank, 8);
    p = m0_desync_le(board + 8, m->z80_bank, 4);
    *p++ = m->sram_enable; *p++ = m->sram_protect; *p++ = m->z80_bus; *p++ = m->z80_reset;
    *p++ = m->irq_pending; *p = m->hint_pending;
    p = m0_desync_le(clocks, m->cycles, 4); p = m0_desync_le(p, m->frame_cycles, 4);
    p = m0_desync_le(p, m->sound_cpu.cycles, 8); m0_desync_le(p, m->audio.time, 8);
    const m0_block blocks[] = {
        {"wram", m->ram, sizeof m->ram}, {"vram", m->vram, sizeof m->vram}, {"vsram", m->vsram, sizeof m->vsram},
        {"cram", m->cram, sizeof m->cram}, {"zram", m->zram, sizeof m->zram}, {"sram", m->sram, sizeof m->sram},
        {"vdp_regs", m->vdp_reg, sizeof m->vdp_reg}, {"m68k_regs", regs, sizeof regs},
        {"z80_regs", sound, sizeof sound}, {"board", board, sizeof board}, {"clocks", clocks, sizeof clocks}};
    m0_desync_frame(m->frames, blocks, sizeof blocks / sizeof *blocks);
}

/* 44.1 kHz stereo 16-bit WAV header, rewritten once the length is known. */
static void wav_header(FILE *f, uint32_t frames) {
    uint8_t h[44] = {'R','I','F','F', 0,0,0,0, 'W','A','V','E', 'f','m','t',' ', 16,0,0,0, 1,0, 2,0,
                     0x44,0xac,0,0, 0x10,0xb1,2,0, 4,0, 16,0, 'd','a','t','a', 0,0,0,0};
    m0_desync_le(h + 4, frames * 4u + 36u, 4);
    m0_desync_le(h + 40, frames * 4u, 4);
    fseek(f, 0, SEEK_SET);
    fwrite(h, 1, sizeof h, f);
}

static int write_ppm(const char *path, const uint32_t *pixels) {
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); return 0; }
    fprintf(f, "P6\n320 224\n255\n");
    for (unsigned i = 0; i < 320u * 224u; ++i) {
        const uint32_t p = pixels[i];
        fputc((int)((p >> 16) & 255u), f);
        fputc((int)((p >> 8) & 255u), f);
        fputc((int)(p & 255u), f);
    }
    return fclose(f) == 0;
}

extern int md_lockstep;

int main(int argc, char **argv) {
    unsigned frames = 60;
    int interp = 0, norender = 0;
    const char *ppm = NULL, *wav = NULL;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = (unsigned)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--interp")) interp = 1;
        else if (!strcmp(argv[i], "--no-render")) norender = 1;
        else if (!strcmp(argv[i], "--lockstep")) md_lockstep = 1;
        else if (!strcmp(argv[i], "--ppm") && i + 1 < argc) ppm = argv[++i];
        else if (!strcmp(argv[i], "--wav") && i + 1 < argc) wav = argv[++i];
        else { fprintf(stderr, "usage: md_host [--frames N] [--interp] [--ppm FILE] [--wav FILE] [--no-render] [--lockstep]\n"); return 2; }
    }
    MdFull *m = (MdFull *)calloc(1, sizeof *m);
    uint32_t *pixels = (uint32_t *)calloc(320u * 240u, sizeof *pixels);
    if (!m || !pixels) { free(m); free(pixels); return 1; }
    FILE *sound = wav ? fopen(wav, "wb") : NULL;
    if (wav && !sound) { perror(wav); free(m); free(pixels); return 1; }
    uint32_t samples = 0;
    if (sound) wav_header(sound, 0);
    md_full_reset(m);
    if (!interp) m->z80_native = z80_ram_run;
    for (unsigned f = 0; f < frames && !m->fault; ++f) {
        m->pad = 0;
        m->screen = (!norender && ppm && f + 1u == frames) ? pixels : NULL;
        md_full_frame(m, !interp);
        trace_frame(m);
        if (sound) {
            int16_t pcm[2 * 4096];
            const unsigned got = md_full_audio_read(m, pcm, 4096);
            fwrite(pcm, 2 * sizeof *pcm, got, sound);
            samples += got;
        }
    }
    if (sound) { wav_header(sound, samples); fclose(sound); }
    int okay = 1;
    if (ppm && !m->fault) okay = write_ppm(ppm, pixels);
    const uint16_t bg = m->cram_565[0];
    printf("frames=%u instructions=%u pc=%06x fault=%u bg=%04x run_hash=%08x\n",
           m->frames, m->instructions, m->pc, m->fault, bg, md_full_hash(m));
    const int result = (!okay || m->fault) ? 1 : 0;
    free(pixels);
    free(m);
    return result;
}
