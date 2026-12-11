/* The coverage a generated binary can report: what its interpreter had to run
 * because the build held no native code for it. The next build merges the file
 * and compiles it. Every runtime offers this, through this header.
 *
 * On demand: M0_COVERAGE=1 writes <executable>.partial.cov, M0_COVERAGE=FILE
 * writes FILE. The file keeps growing from run to run, each line appended as
 * soon as it is found.
 *
 * The lines are in the format the platform's own recompiler reads. Each is
 * followed by "# rom OFFSET" (hex, the instruction's place in the ROM image),
 * the same on every platform, which is what deepeel reads.
 *
 * A scout (a build deepeel explores with) writes no file: M0_SCOUT_FD=N sends
 * everything down that pipe as records of u32 tag, u32 length, bytes.
 * 'H': the header lines, 'C': a coverage line with its "# rom" line, 'F': the
 * screen (u32 width, u32 height, u64 frame, u32 0, ARGB pixels), 'S': a
 * machine state.
 *
 * Compiled code never comes here. Switched off, it costs the interpreter one
 * test. Hosted systems only: there is nothing here on a bare console yet. */
#ifndef M0_PARTIAL_COV_H
#define M0_PARTIAL_COV_H

#if defined(__linux__) || defined(_WIN32) || defined(__APPLE__)
#define M0_COV_AVAILABLE 1

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __linux__
#include <errno.h>
#include <unistd.h>
#endif

/* The scout's pipe, -1 outside a scout. */
static inline int m0_scout_fd(void) {
    static int fd = -2;
    if (fd == -2) {
        const char *s = getenv("M0_SCOUT_FD");
        fd = s ? atoi(s) : -1;
    }
    return fd;
}

#ifdef __linux__
static inline void m0_scout_write(const void *data, size_t bytes) {
    const char *p = (const char *)data;
    while (bytes) {
        const ssize_t n = write(m0_scout_fd(), p, bytes);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) exit(0); /* nobody reads any more */
        p += n;
        bytes -= (size_t)n;
    }
}

static inline void m0_scout_send(char tag, const void *a, size_t an, const void *b, size_t bn) {
    const uint32_t head[2] = {(uint32_t)(unsigned char)tag, (uint32_t)(an + bn)};
    m0_scout_write(head, sizeof head);
    m0_scout_write(a, an);
    m0_scout_write(b, bn);
}

/* Lines found so far, one counter for all the files of the program. */
#ifdef __cplusplus
extern "C" {
#endif
__attribute__((weak)) unsigned long m0_cov_found;
#ifdef __cplusplus
}
#endif
#endif

static FILE *m0_cov_file;
static uint64_t *m0_cov_keys; /* open addressing, 0 = empty */
static size_t m0_cov_capacity, m0_cov_count;

/* True the first time a key (below 2^63) is offered. */
static int m0_cov_fresh(uint64_t key) {
    if (m0_cov_count * 2 >= m0_cov_capacity) {
        const size_t capacity = m0_cov_capacity ? m0_cov_capacity * 2 : 1024;
        uint64_t *keys = (uint64_t *)calloc(capacity, sizeof *keys);
        if (!keys) return 0;
        for (size_t i = 0; i < m0_cov_capacity; i++) {
            if (!m0_cov_keys[i]) continue;
            size_t at = (size_t)(m0_cov_keys[i] * 0x9E3779B97F4A7C15ull >> 32) & (capacity - 1);
            while (keys[at]) at = (at + 1) & (capacity - 1);
            keys[at] = m0_cov_keys[i];
        }
        free(m0_cov_keys);
        m0_cov_keys = keys;
        m0_cov_capacity = capacity;
    }
    key++;
    size_t at = (size_t)(key * 0x9E3779B97F4A7C15ull >> 32) & (m0_cov_capacity - 1);
    while (m0_cov_keys[at]) {
        if (m0_cov_keys[at] == key) return 0;
        at = (at + 1) & (m0_cov_capacity - 1);
    }
    m0_cov_keys[at] = key;
    m0_cov_count++;
    return 1;
}

/* A line of the file, as a key apart from the callers' own. */
static uint64_t m0_cov_line_key(const char *line) {
    uint64_t h = 0xCBF29CE484222325ull;
    while (*line && *line != '\n') h = (h ^ (uint8_t)*line++) * 0x100000001B3ull;
    return (h >> 1) | (1ull << 62);
}

static FILE *m0_cov_open(const char *path, const char *header) {
    static const char suffix[] = ".partial.cov";
    char own[4096], line[512];
    if (!strcmp(path, "1")) {
        long n = -1;
#ifdef __linux__
        n = (long)readlink("/proc/self/exe", own, sizeof own - sizeof suffix);
#endif
        if (n <= 0) {
            memcpy(own, "game", 4);
            n = 4;
        }
        memcpy(own + n, suffix, sizeof suffix);
        path = own;
    }
    FILE *file = fopen(path, "a+");
    if (!file) {
        perror(path);
        return NULL;
    }
    int empty = 1;
    rewind(file);
    while (fgets(line, sizeof line, file)) { /* earlier runs: not written again */
        empty = 0;
        if (line[0] != '#') (void)m0_cov_fresh(m0_cov_line_key(line));
    }
    fseek(file, 0, SEEK_END);
    if (empty) fputs(header, file);
    return file;
}

/* Whether a report was asked for. `header`: the first lines of a new file, as
 * the platform's recompiler expects them. */
static inline int m0_cov_on(const char *header) {
    static int state = -1;
#ifdef __linux__
    if (state < 0 && m0_scout_fd() >= 0) {
        m0_scout_send('H', header, strlen(header), "", 0);
        state = 1;
    }
#endif
    if (state < 0) {
        const char *path = getenv("M0_COVERAGE");
        m0_cov_file = path && *path && strcmp(path, "0") ? m0_cov_open(path, header) : NULL;
        state = m0_cov_file != NULL;
    }
    return state;
}

/* One line in the platform's format (no newline), for the instruction at `rom`
 * in the ROM image. Call after m0_cov_on, once per m0_cov_fresh key. */
static void m0_cov_add(unsigned long rom, const char *format, ...) {
    char line[256];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);
    if (!m0_cov_fresh(m0_cov_line_key(line))) return;
#ifdef __linux__
    m0_cov_found++;
    if (m0_scout_fd() >= 0) {
        char at[40];
        const int n = snprintf(at, sizeof at, "\n# rom %lx\n", rom);
        m0_scout_send('C', line, strlen(line), at, (size_t)n);
        return;
    }
#endif
    fprintf(m0_cov_file, "%s\n# rom %lx\n", line, rom);
    fflush(m0_cov_file); /* a killed run keeps what it found */
}

#endif
#endif
