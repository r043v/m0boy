#ifndef M0BOY_M0_HOST_FILES_H
#define M0BOY_M0_HOST_FILES_H
/* The files behind a board on a PC: an SD card image (raw sectors, written in
 * place) and the non-volatile memory the firmware writes (flash, EEPROM). */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int m0_card_read(void *context, uint32_t sector, uint8_t *out) {
    FILE *f = (FILE *)context;
    return !fseek(f, (long)sector * 512, SEEK_SET) && fread(out, 1, 512, f) == 512;
}
static int m0_card_write(void *context, uint32_t sector, const uint8_t *in) {
    FILE *f = (FILE *)context;
    return !fseek(f, (long)sector * 512, SEEK_SET) && fwrite(in, 1, 512, f) == 512 && !fflush(f);
}
/* NULL: cannot open.  *write: NULL when the image is read only. */
static FILE *m0_card_open(const char *path, uint32_t *sectors,
                          int (**write)(void *, uint32_t, const uint8_t *)) {
    FILE *f = fopen(path, "r+b");
    *write = f ? m0_card_write : 0;
    if (!f) f = fopen(path, "rb");
    if (!f || fseek(f, 0, SEEK_END)) { if (f) fclose(f); return 0; }
    const long size = ftell(f);
    if (size < 512) { fclose(f); return 0; }
    *sectors = (uint32_t)(size / 512);
    return f;
}
/* A save file holds one memory whole, behind the hash of the firmware it
 * belongs to: another firmware's file is refused.  1: loaded, 0: no file,
 * -1: not this firmware's. */
static int m0_save_load(const char *path, uint32_t id, uint8_t *memory, size_t size) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    uint32_t head = 0;
    const int ok = fread(&head, 4, 1, f) == 1 && head == id && fseek(f, 0, SEEK_END) == 0 &&
                   ftell(f) == (long)(size + 4) && fseek(f, 4, SEEK_SET) == 0 &&
                   fread(memory, 1, size, f) == size;
    fclose(f);
    return ok ? 1 : -1;
}
static int m0_save_store(const char *path, uint32_t id, const uint8_t *memory, size_t size) {
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    const int ok = fwrite(&id, 4, 1, f) == 1 && fwrite(memory, 1, size, f) == size;
    return !fclose(f) && ok;
}
#endif
