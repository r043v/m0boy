// The console's battery-backed memory: backup RAM, SMPC settings and clock.
#ifndef SATURN_NVRAM_H
#define SATURN_NVRAM_H

#include <stdio.h>
#include "saturn.h"

// What the BIOS leaves in an empty backup RAM at power-on.
void saturn_format_backup(Saturn *runtime);
// A missing file is not an error; format_if_missing is for boots without a BIOS.
int saturn_nvram_load(Saturn *runtime, const char *path, int format_if_missing);
int saturn_nvram_save(Saturn *runtime, const char *path);
// Writes aside, syncs and renames: the file is the old one or the new one.
int saturn_save_file(const char *path, int (*write_data)(FILE *, const void *), const void *data);

#endif
