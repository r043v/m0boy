#ifndef M0_NATIVE_CODE_H
#define M0_NATIVE_CODE_H
#ifdef _WIN32
#include <windows.h>
#endif
#include <errno.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Dense instruction spaces. The machine selects the key, signature and width. */
typedef struct {
    const char *path, *signature;
    uint8_t *seen;
    unsigned count, width;
} M0NativeCode;

static inline int m0_code_load(M0NativeCode *c)
{
    FILE *f = fopen(c->path, "r");
    if (!f) return errno == ENOENT;
    char line[128];
    int ok = fgets(line, sizeof line, f) != NULL;
    if (ok) {
        line[strcspn(line, "\r\n")] = 0;
        ok = !strcmp(line, c->signature);
    }
    while (ok && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        unsigned long key = strtoul(line, NULL, 16);
        ok = strlen(line) == c->width && strspn(line, "0123456789abcdefABCDEF") == c->width && key < c->count;
        if (ok) c->seen[key] = 1;
    }
    ok = ok && !ferror(f);
    fclose(f);
    return ok;
}

static inline int m0_code_publish(FILE *f, const char *tmp, const char *path)
{
    int ok = !ferror(f);
    if (fclose(f)) ok = 0;
#ifdef _WIN32
    if (ok) ok = MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING) != 0;
#else
    if (ok) ok = rename(tmp, path) == 0;
#endif
    if (!ok) {
        remove(tmp);
        return 0;
    }
    return 1;
}

static inline int m0_code_save(M0NativeCode *c)
{
    char tmp[4120];
    int n = snprintf(tmp, sizeof tmp, "%s.new", c->path);
    if (n < 0 || (size_t)n >= sizeof tmp || !m0_code_load(c)) return 0;
    FILE *f = fopen(tmp, "w");
    if (!f) return 0;
    fprintf(f, "%s\n", c->signature);
    for (unsigned i = 0; i < c->count; ++i)
        if (c->seen[i]) fprintf(f, "%0*x\n", (int)c->width, i);
    return m0_code_publish(f, tmp, c->path);
}
#endif
