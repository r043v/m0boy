#include "md.h"
#include "m0_desync.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The compact profile's frame for `deepeel desync ingest` (m0_desync.h). */
static void trace_frame(const Md *m) {
    if (!m0_desync_on()) return;
    uint8_t cpu[18 * 4], *p = cpu;
    for (unsigned i = 0; i < 8; i++) p = m0_desync_le(p, m->d[i], 4);
    for (unsigned i = 0; i < 8; i++) p = m0_desync_le(p, m->a[i], 4);
    p = m0_desync_le(p, m->pc, 4); p = m0_desync_le(p, m->z, 1); m0_desync_le(p, m->fault, 3);
    const m0_block blocks[] = {
        {"wram", m->ram, sizeof m->ram},
#ifdef MD_FULL_VDP
        {"vram", m->vram, sizeof m->vram},
#endif
        {"cram", m->cram, sizeof m->cram}, {"vdp_regs", m->vdp_reg, sizeof m->vdp_reg}, {"cpu", cpu, sizeof cpu}};
    m0_desync_frame(m->frames, blocks, sizeof blocks / sizeof *blocks);
}

int main(int argc, char **argv) {
    unsigned frames = 60;
    int interp = 0;
    const char *ppm = NULL;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = (unsigned)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--interp")) interp = 1;
        else if (!strcmp(argv[i], "--ppm") && i + 1 < argc) ppm = argv[++i];
        else { fprintf(stderr, "usage: md_host [--frames N] [--interp] [--ppm FILE]\n"); return 2; }
    }
    Md *m = (Md *)malloc(sizeof *m);
    if (!m) return 1;
    md_reset(m);
    for (unsigned f = 0; f < frames && !m->fault; ++f) {
        if (interp) md_run_interp(m, 4096);
        else md_run_native(m, 4096);
        m->frames++;
        trace_frame(m);
    }
    if (ppm && !m->fault) {
        FILE *out = fopen(ppm, "wb");
        if (!out) { perror(ppm); free(m); return 1; }
        fprintf(out, "P6\n160 128\n255\n");
        uint16_t c = md_background_rgb565(m);
        unsigned char rgb[3] = {(unsigned char)((c >> 11) * 255u / 31u),
                                (unsigned char)(((c >> 5) & 63u) * 255u / 63u),
                                (unsigned char)((c & 31u) * 255u / 31u)};
        for (unsigned p = 0; p < 160 * 128; ++p) fwrite(rgb, 1, 3, out);
        fclose(out);
    }
    printf("frames=%u instructions=%u pc=%06x fault=%u bg=%04x run_hash=%08x\n",
           m->frames, m->instructions, m->pc, m->fault, md_background_rgb565(m), md_hash(m));
    int result = m->fault ? 1 : 0;
    free(m);
    return result;
}
