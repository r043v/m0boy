/* The coverage a generated binary can report: what its interpreter had to run
 * because the build held no native code for it. The next build merges the file
 * and compiles it. Every runtime offers this, through this header.
 *
 * On demand: M0_COVERAGE=1 writes <executable>.partial.cov, M0_COVERAGE=FILE
 * writes FILE. The file keeps growing from run to run, each line appended as
 * soon as it is found.
 *
 * The lines are deepeel's coverage v1 ("bank offset flags hits", with the
 * optional @address and ~context tokens), the one format deepeel and m0recomp
 * both read. Each is followed by "# rom OFFSET" (hex, the instruction's place
 * in the ROM image), the same on every platform, which is what deepeel reads.
 *
 * A scout (a build deepeel explores with) writes no file: M0_SCOUT_FD=N sends
 * everything down that pipe as records of u32 tag, u32 length, bytes.
 * 'H': the header lines, 'C': a coverage line with its "# rom" line, 'F': the
 * screen (u32 width, u32 height, u64 frame, u32 0, ARGB pixels), 'S': a
 * machine state, 'N': code that ran for the first time in a build that cannot
 * tell its place in the image (it runs from RAM): u32 pc, u32 bytes, u32 offset
 * of the code in what follows, the memory around it. The explorer looks for it.
 *
 * An instrumented runtime (deepeel's explorer) reports every instruction it
 * runs the same way, so that the first build already knows them. Its machines
 * may run on several threads: each has its own table and its own handle on the
 * file, and a line is appended in one write.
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
#ifdef __cplusplus
extern "C" {
#endif
/* Raised by an explorer while it runs a path it forced, which may be running
 * data: what is reported from there is marked "suspect" on its "# rom" line,
 * and the build keeps only so much of it (M0_SUSPECT_MAX). */
#ifdef _WIN32   /* PE: a weak thread-local object does not survive LTO; selectany is its COMDAT equivalent */
__declspec(selectany) __thread int m0_cov_suspect;
#else
__attribute__((weak)) __thread int m0_cov_suspect;
#endif
#ifdef __cplusplus
}
#endif
#if defined(__linux__) || defined(_WIN32)
#include <errno.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif
#include <unistd.h>
#endif

/* The scout's pipe, -1 outside a scout. */
static inline int m0_scout_fd(void) {
    static int fd = -2;
    if (fd == -2) {
        const char *s = getenv("M0_SCOUT_FD");
        fd = s ? atoi(s) : -1;
#ifdef _WIN32
        if (fd >= 0) _setmode(fd, _O_BINARY);
#endif
    }
    return fd;
}

#if defined(__linux__) || defined(_WIN32)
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
#ifdef _WIN32
__declspec(selectany) unsigned long m0_cov_found = 0;
#else
__attribute__((weak)) unsigned long m0_cov_found;
#endif
#ifdef __cplusplus
}
#endif
#endif

static __thread FILE *m0_cov_file;
static __thread uint64_t *m0_cov_keys; /* open addressing, 0 = empty */
static __thread size_t m0_cov_capacity, m0_cov_count;

/* True the first time a key (below 2^61, or a line's) is offered, once as
 * suspect and once as proven. */
static int m0_cov_fresh(uint64_t key) {
    if (m0_cov_suspect) key ^= 1ull << 61;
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
    /* several runs append to the same file: unbuffered, so that one record is
     * one write() on the O_APPEND descriptor and never interleaves with another's */
    setvbuf(file, NULL, _IONBF, 0);
    int empty = 1;
    uint64_t pending = 0; /* a line, until its "# rom" says how it was found */
    const int suspect = m0_cov_suspect;
    rewind(file);
    while (fgets(line, sizeof line, file)) { /* earlier runs: not written again */
        empty = 0;
        if (line[0] != '#') pending = m0_cov_line_key(line);
        else if (pending && !strncmp(line, "# rom ", 6)) {
            m0_cov_suspect = strstr(line, " suspect") != NULL;
            (void)m0_cov_fresh(pending);
            pending = 0;
        }
    }
    m0_cov_suspect = suspect;
    fseek(file, 0, SEEK_END);
    if (empty) fputs(header, file);
    return file;
}

/* Whether a report was asked for. `header`: the first lines of a new file, as
 * the platform's recompiler expects them. */
static inline int m0_cov_on(const char *header) {
    static __thread int state = -1;
#if defined(__linux__) || defined(_WIN32)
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

/* One formatted coverage line (no newline), with the metadata comment that
 * follows it: "# rom OFFSET" for a byte in the ROM image, "# ram ADDRESS"
 * for an instruction run from RAM. Call after m0_cov_on, once per
 * m0_cov_fresh key. */
static void m0_cov_add_tagged(unsigned long value, const char *tag, const char *line) {
    if (!m0_cov_fresh(m0_cov_line_key(line))) return;
#if defined(__linux__) || defined(_WIN32)
    m0_cov_found++;
    if (m0_scout_fd() >= 0) {
        char at[48];
        const int n = snprintf(at, sizeof at, "\n# %s %lx\n", tag, value);
        m0_scout_send('C', line, strlen(line), at, (size_t)n);
        return;
    }
#endif
    char record[320]; /* a killed run keeps what it found: written at once */
    const int len = snprintf(record, sizeof record, "%s\n# %s %lx%s\n", line, tag, value,
                             m0_cov_suspect ? " suspect" : "");
    if (len > 0 && (size_t)len < sizeof record) fwrite(record, 1, (size_t)len, m0_cov_file);
}

/* One line in the platform's format (no newline), for the instruction at `rom`
 * in the ROM image. Call after m0_cov_on, once per m0_cov_fresh key. */
static void m0_cov_add(unsigned long rom, const char *format, ...) {
    char line[256];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);
    m0_cov_add_tagged(rom, "rom", line);
}

/* One line in deepeel's coverage v1 with an explicit bank and offset: a
 * switchable bank maps at its window ($4000 and above for the Game Boy),
 * so callers that know the CPU view name both fields.  `rom_meta` stays
 * the compact ROM index on the "# rom" line. */
static void m0_cov_add_v1_fields(unsigned long rom_meta, unsigned bank, unsigned offset,
                                 unsigned flags, unsigned long long hits,
                                 unsigned long long addr, int addr_digits,
                                 unsigned long long ctx, int ctx_digits) {
    char line[256];
    int n = snprintf(line, sizeof line, "%02x %04x %x %llu", bank, offset & 0xffffu, flags, hits);
    if (addr_digits > 0 && n > 0 && n < (int)sizeof line)
        n += snprintf(line + n, sizeof line - (size_t)n, " @%0*llx", addr_digits, addr);
    if (ctx_digits > 0 && n > 0 && n < (int)sizeof line)
        snprintf(line + n, sizeof line - (size_t)n, " ~%0*llx", ctx_digits, ctx);
    m0_cov_add_tagged(rom_meta, "rom", line);
}

/* One line in deepeel's coverage v1: bank offset flags hits, then the
 * optional @address and ~context tokens.  `addr_digits` / `ctx_digits`
 * are the hexadecimal widths (0 omits the token).  The "# rom" line that
 * m0_cov_add appends stays as the explorer's shared ROM-index metadata. */
static void m0_cov_add_v1(unsigned long rom, unsigned flags, unsigned long long hits,
                          unsigned long long addr, int addr_digits,
                          unsigned long long ctx, int ctx_digits) {
    m0_cov_add_v1_fields(rom, (unsigned)(rom >> 14), (unsigned)(rom & 0x3fffu),
                         flags, hits, addr, addr_digits, ctx, ctx_digits);
}

/* An instruction executed from RAM (the Z80 sound CPUs): a v1 line whose
 * bank/offset and @ token carry the RAM address, and whose ~ token is the
 * instruction's bytes with bit 63 set (length in bits 32-34, byte k in
 * bits 8k..8k+7).  The "# ram" metadata keeps it out of the ROM map. */
static void m0_cov_add_z80_v1(unsigned pc, unsigned flags,
                              const unsigned char *bytes, unsigned len) {
    if (len < 1 || len > 4) return;
    uint64_t ctx = (1ull << 63) | ((uint64_t)(len & 7u) << 32);
    for (unsigned k = 0; k < len; k++) ctx |= (uint64_t)bytes[k] << (8u * k);
    char line[256];
    snprintf(line, sizeof line, "00 %04x %x 1 @%04x ~%016llx",
             (unsigned)(pc & 0xffffu), flags, (unsigned)(pc & 0xffffu), (unsigned long long)ctx);
    m0_cov_add_tagged(pc, "ram", line);
}

#endif
#endif
