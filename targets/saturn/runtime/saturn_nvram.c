#ifdef _WIN32
#include <io.h>
#endif
#include "saturn_nvram.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const uint8_t nvram_magic[] = { 'D', 'P', 'S', 'A', 'T', 'N', 'V', 1 };

void saturn_format_backup(Saturn *runtime)
{
    static const char tag[] = "BackUpRam Format";
    for (unsigned i = 0; i < sizeof runtime->state.backup; i += 2) {
        saturn_poke(runtime, 0x00180000u + i, 0xff);
        saturn_poke(runtime, 0x00180001u + i, i < 128 ? (uint8_t)tag[(i / 2) % 16] : 0);
    }
}

int saturn_nvram_load(Saturn *r, const char *path, int format_if_missing)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        if (errno != ENOENT) return 0;
        if (format_if_missing) saturn_format_backup(r);
        return 1;
    }
    uint8_t magic[sizeof nvram_magic], smem[4], rtc[7], ste, backup[sizeof r->state.backup];
    int ok = fread(magic, 1, sizeof magic, f) == sizeof magic &&
             !memcmp(magic, nvram_magic, sizeof magic) &&
             fread(smem, 1, sizeof smem, f) == sizeof smem &&
             fread(rtc, 1, sizeof rtc, f) == sizeof rtc &&
             fread(&ste, 1, 1, f) == 1 && ste <= 1 &&
             fread(backup, 1, sizeof backup, f) == sizeof backup &&
             fgetc(f) == EOF && !ferror(f);
    if (fclose(f)) ok = 0;
    if (!ok) { errno = EINVAL; return 0; }
    memcpy(r->state.smem, smem, sizeof smem);
    memcpy(r->state.smpc_rtc, rtc, sizeof rtc);
    r->state.smpc_time_set = ste;
    for (unsigned i = 0; i < sizeof backup; ++i) saturn_poke(r, 0x00180000u + i, backup[i]);
    return 1;
}

int saturn_save_file(const char *path, int (*write_data)(FILE *, const void *),
                            const void *data)
{
    char *temp = malloc(strlen(path) + sizeof ".XXXXXX");
    if (!temp) return 0;
    sprintf(temp, "%s.XXXXXX", path);
#ifdef _WIN32
    sprintf(temp, "%s.tmp", path);
    int fd = -1;
    FILE *f = fopen(temp, "wb");
    int ok = f && write_data(f, data) && fflush(f) == 0 && _commit(_fileno(f)) == 0;
    if (f ? fclose(f) : 0) ok = 0;
    if (ok) { remove(path); ok = rename(temp, path) == 0; }   // Windows rename does not replace
    (void)fd;
#else
    int fd = mkstemp(temp);
    if (fd < 0) { free(temp); return 0; }
    FILE *f = fdopen(fd, "wb");
    int ok = f && write_data(f, data) && fflush(f) == 0 && fsync(fd) == 0;
    if (f ? fclose(f) : close(fd)) ok = 0;
    if (ok) ok = rename(temp, path) == 0;
#endif
    if (!ok) {
        const int error = errno;
        unlink(temp);
        errno = error;
    }
    free(temp);
    return ok;
}

static int write_nvram(FILE *f, const void *data)
{
    const SaturnState *hw = data;
    return fwrite(nvram_magic, 1, sizeof nvram_magic, f) == sizeof nvram_magic &&
             fwrite(hw->smem, 1, sizeof hw->smem, f) == sizeof hw->smem &&
             fwrite(hw->smpc_rtc, 1, sizeof hw->smpc_rtc, f) == sizeof hw->smpc_rtc &&
             fwrite(&hw->smpc_time_set, 1, 1, f) == 1 &&
             fwrite(hw->backup, 1, sizeof hw->backup, f) == sizeof hw->backup;
}

int saturn_nvram_save(Saturn *runtime, const char *path)
{
    saturn_flush(runtime);
    return saturn_save_file(path, write_nvram, &runtime->state);
}
