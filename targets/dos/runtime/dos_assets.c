#include "dos_assets.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int32_t dos_asset_read(const char *program, const char *name, uint32_t offset,
                       uint8_t *destination, unsigned size) {
    const char *basename = program;
    for (const char *p = program; *p; ++p)
        if (*p == '/' || *p == '\\') basename = p + 1;
    size_t directory = (size_t)(basename - program), length = strlen(name);
    char *path = malloc(directory + length + 1);
    if (!path) return -1;
    memcpy(path, program, directory);
    memcpy(path + directory, name, length + 1);
    FILE *file = fopen(path, "rb");
    if (!file) {
        for (size_t i = directory; path[i]; ++i)
            if (path[i] >= 'a' && path[i] <= 'z') path[i] -= 'a' - 'A';
        file = fopen(path, "rb");
    }
    free(path);
    if (!file) return -1;
    int32_t result = -1;
    if (!destination) {
        long end = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
        if (end >= 0 && end <= INT32_MAX) result = (int32_t)end;
    } else if (offset <= INT32_MAX && fseek(file, (long)offset, SEEK_SET) == 0) {
        size_t bytes = fread(destination, 1, size, file);
        if (!ferror(file) || bytes) result = (int32_t)bytes;
    }
    fclose(file);
    return result;
}
