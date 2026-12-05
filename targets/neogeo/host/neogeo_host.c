#include "neogeo_rom.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int write_picture(NgMachine *m, const char *path)
{
    uint32_t *pixels = malloc(NG_WIDTH * NG_HEIGHT * sizeof *pixels);
    FILE *f = pixels ? fopen(path, "wb") : NULL;
    if (!f) { free(pixels); return 0; }
    ng_render(m, pixels);
    fprintf(f, "P6\n%d %d\n255\n", NG_WIDTH, NG_HEIGHT);
    for (unsigned i = 0; i < NG_WIDTH * NG_HEIGHT; ++i) {
        uint32_t p = pixels[i];
        uint8_t rgb[] = {(uint8_t)(p >> 16), (uint8_t)(p >> 8), (uint8_t)p};
        if (fwrite(rgb, 1, 3, f) != 3) break;
    }
    int ok = !ferror(f);
    if (fclose(f)) ok = 0;
    free(pixels);
    return ok;
}

int main(int argc, char **argv)
{
    const char *bios_entry = NULL, *picture = NULL;
    unsigned frames = 300;
    if (argc < 3) goto usage;
    for (int i = 3; i < argc; ++i) {
        if (!strcmp(argv[i], "--bios-entry") && i + 1 < argc) bios_entry = argv[++i];
        else if (!strcmp(argv[i], "--ppm") && i + 1 < argc) picture = argv[++i];
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) {
            char *end;
            errno = 0;
            unsigned long n = strtoul(argv[++i], &end, 10);
            if (errno || *end || !n || n > UINT32_MAX) goto usage;
            frames = (unsigned)n;
        } else goto usage;
    }
    NgRoms rom;
    char error[256];
    if (!ng_tophuntr_load(&rom, argv[1], argv[2], bios_entry, error, sizeof error)) {
        fprintf(stderr, "neogeo_host: %s\n", error);
        return 1;
    }
    NgMachine *m = ng_create(&rom);
    if (!m) { ng_roms_free(&rom); return 1; }
    unsigned f = 0;
    while (f < frames && ng_frame(m)) ++f;
    NgMainState c;
    ng_main_state(m, &c);
    const z80_t *z = ng_sound_state(m);
    printf("frames=%u m68k_pc=%06" PRIx32 " z80_pc=%04x m68k_instructions=%" PRIu32
           " cycles=%" PRIu64 " faults=%u,%u\n",
           f, c.pc, z->pc, c.instructions, ng_state(m)->cycle, c.fault, z->fault);
    int ok = f == frames && (!picture || write_picture(m, picture));
    ng_destroy(m);
    ng_roms_free(&rom);
    return ok ? 0 : 1;
usage:
    fprintf(stderr, "usage: neogeo_host tophuntr.zip neogeo.zip [--bios-entry NAME] [--frames N] [--ppm FILE]\n");
    return 2;
}
