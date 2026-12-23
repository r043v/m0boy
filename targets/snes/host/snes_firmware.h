/* The NEC chips' firmware (DSP-2/3/4, ST010/ST011) is the user's file: after
 * snes_init, a named file, then $SNES_FIRMWARE, then the chip's usual name
 * beside the image.  A dump that carries it at its end needs none. */
#ifndef SNES_FIRMWARE_H
#define SNES_FIRMWARE_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int snes_firmware_file(const char *path) {
    static uint8_t bytes[53249];
    FILE *file = path && *path ? fopen(path, "rb") : 0;
    if (!file) return 0;
    const size_t size = fread(bytes, 1, sizeof bytes, file);
    fclose(file);
    return snes_upd_firmware(bytes, (uint32_t)size) && snes_upd_ready();
}

/* 0 when the cartridge's chip stays without its program */
static int snes_firmware_load(const char *named, const char *rom_path) {
    static const char *const names[6] = {"", "dsp2.rom", "dsp3.rom", "dsp4.rom", "st010.rom", "st011.rom"};
    if (machine.st018_attached) fprintf(stderr, "snes: the ST018 of this cartridge is not emulated\n");
    if (!machine.upd_attached || (snes_upd_ready() && !named)) return 1;
    if (snes_firmware_file(named) || snes_firmware_file(getenv("SNES_FIRMWARE"))) return 1;
    const char *name = names[machine.upd_attached];
    if (rom_path) {
        char path[4096];
        const char *slash = strrchr(rom_path, '/');
        const int folder = slash ? (int)(slash - rom_path) + 1 : 0;
        const int length = snprintf(path, sizeof path, "%.*s%s", folder, rom_path, name);
        if (length > 0 && (size_t)length < sizeof path && snes_firmware_file(path)) return 1;
    }
    fprintf(stderr, "snes: this cartridge's chip needs its firmware (%s): beside the image, or in SNES_FIRMWARE\n", name);
    return 0;
}
#endif
