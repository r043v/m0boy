/* Saturn R6: master/slave publication order, a thread-executed slave, a translated
 * sound 68000 task and sample output, repeated under different host loads. */
#include "saturn_port.h"
#include "saturn_devices.h"
#include "saturn_m68k_native.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAIN_PC 0x06030000u
#define SLAVE_PC 0x06032000u
#define LOG 0x06050000u
#define FLAG0 0x06050200u
#define FLAG1 0x06050204u
#define FLAG2 0x06050208u
#define FLAG3 0x0605020Cu
#define MAIL_TO 0x06050210u
#define MAIL_FROM 0x06050214u
#define DONE 0x06050218u
#define SLAVE_DONE 0x0605021Cu
#define SOUND_PC 0x1000u
#define SOUND_ADDR 0x2000u
static const uint8_t sound_code[] = {0x70, 0x07, 0x52, 0x00, 0x11, 0xC0, 0x20, 0x00, 0x60, 0xF8};
static uint8_t rom[0x80000];

typedef struct {
    uint64_t count, lhash, rhash;
    int64_t lsum, rsum;
} Sink;

static void sink_audio(void *user, int16_t l, int16_t r) {
    Sink *k = (Sink *)user;
    k->count++;
    k->lhash = (k->lhash ^ (uint16_t)l) * UINT64_C(1099511628211);
    k->rhash = (k->rhash ^ (uint16_t)r) * UINT64_C(1099511628211);
    k->lsum += l;
    k->rsum += r;
}

static uint8_t *wram(Saturn *s, uint32_t addr) {
    return s->state.wram + SATURN_WRAM_SIZE + (addr - SATURN_WRAM_H);
}
static void put32(Saturn *s, uint32_t addr, uint32_t v) {
    uint8_t *p = wram(s, addr);
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static uint32_t get32(Saturn *s, uint32_t addr) {
    const uint8_t *p = wram(s, addr);
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static uint32_t getbe32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static void putbe32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static int load_pilot(Saturn *s, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return 1; }
    fseek(f, 0, SEEK_END); long size = ftell(f); fseek(f, 0, SEEK_SET);
    if (size <= 0 || size > 0x4000) { fprintf(stderr, "%s: bad size %ld\n", path, size); fclose(f); return 1; }
    uint8_t *bytes = malloc((size_t)size);
    if (!bytes || fread(bytes, 1, (size_t)size, f) != (size_t)size) { fclose(f); free(bytes); return 1; }
    fclose(f);
    memcpy(wram(s, MAIN_PC), bytes, (size_t)size);
    free(bytes);
    return 0;
}

static int check_file(const char *path, const char *needle) {
    FILE *f = fopen(path, "r");
    if (!f) { perror(path); return 1; }
    char line[1024];
    int found = 0;
    while (fgets(line, sizeof line, f)) if (strstr(line, needle)) { found = 1; break; }
    fclose(f);
    if (!found) fprintf(stderr, "%s: missing %s\n", path, needle);
    return !found;
}

typedef struct {
    uint32_t log[5], mail, done, slave_done, sound_byte, sound_byte2;
    uint64_t jobs, samples;
    uint64_t lhash, rhash;
    int64_t lsum, rsum;
} Snapshot;

static atomic_int burning;
static void *burner(void *arg) {
    uint64_t x = (uintptr_t)arg + 1;
    while (atomic_load_explicit(&burning, memory_order_relaxed)) {
        for (int i = 0; i < 20000; i++) x = x * UINT64_C(6364136223846793005) + 1;
    }
    return (void *)x;
}

static int scenario(const char *pilot, Snapshot *out, int burners, uintptr_t *worker_tid, double *seconds) {
    Saturn *s = calloc(1, sizeof *s);
    if (!s) return 1;
    s->bios = rom; s->bios_size = sizeof rom;
    saturn_reset(s, MAIN_PC, 0x06080000u);
    if (load_pilot(s, pilot)) { free(s); return 1; }
    s->state.slave_on = 1; s->state.slave_wait = 0; s->state.slave_cycles = 0;
    SaturnCpu *c = &s->state.sh2[0].cpu, *sc = &s->state.sh2[1].cpu;
    c->pc = MAIN_PC; c->vbr = 0x06000000u; c->sr = 0xf0; c->r[15] = 0x06080000u;
    sc->pc = SLAVE_PC; sc->vbr = 0x06000000u; sc->sr = 0xf0; sc->r[15] = 0x0607F000u;
    // Sound 68000: vectors at 0 and 4, the loop at 0x1000, stored byte at sound RAM $2000.
    uint8_t *snd = s->state.sound;
    putbe32(snd + 0, 0x0007F000u);
    putbe32(snd + 4, SOUND_PC);
    memcpy(snd + SOUND_PC, sound_code, sizeof sound_code);
    snd[SOUND_ADDR] = 0xA5; snd[SOUND_ADDR + 1] = 0x5A;
    // CD audio enters through EXTS0/1 (slots 16/17) and makes the returned samples non-zero.
    s->cdda.count = 1; s->cdda.playing = 1; s->cdda.head = 0; s->cdda.at = 0;
    for (unsigned i = 0; i < 588u; i++) {
        const int16_t v = (int16_t)(((int)(i * 37u + 11u) % 2001) - 1000) * 13;
        s->cdda.pcm[0][2u * i] = v;
        s->cdda.pcm[0][2u * i + 1u] = (int16_t)-v;
    }
    s->state.scsp[16 * 0x20 + 0x17] = 0xE0;   // EXTS0 (left CDDA channel) to the output
    s->state.scsp[0x401] = 0x0F;
    Sink sink = {0};
    s->audio = sink_audio; s->user = &sink;
    saturn_port_test_reset(s);
    saturn_select(s, 0);
    saturn_snd_command(s, 1);
    if (!sat68k_holds(SOUND_PC, snd + SOUND_PC)) { fputs("sound task not held by generated C\n", stderr); free(s); return 1; }
    port_slave_thread_jobs = 0; port_slave_thread_id = 0;
    atomic_store(&burning, 1);
    pthread_t bt[4];
    for (int i = 0; i < burners; i++) pthread_create(&bt[i], NULL, burner, (void *)(uintptr_t)(i + 1));
    if (burners) {
        struct timespec ts = {0, 30000000};
        nanosleep(&ts, NULL);
    }
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    const uint32_t ran = saturn_run(s, 0xffffffffu, 1);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    atomic_store(&burning, 0);
    for (int i = 0; i < burners; i++) pthread_join(bt[i], NULL);
    *seconds = (double)(t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) * 1e-9;
    for (unsigned i = 0; i < 5; i++) out->log[i] = get32(s, LOG + 4u * i);
    out->mail = get32(s, MAIL_FROM);
    out->done = get32(s, DONE);
    out->slave_done = get32(s, SLAVE_DONE);
    out->sound_byte = snd[SOUND_ADDR];
    out->sound_byte2 = snd[SOUND_ADDR + 1];
    out->jobs = port_slave_thread_jobs;
    *worker_tid = port_slave_thread_id;
    out->samples = sink.count;
    out->lhash = sink.lhash; out->rhash = sink.rhash;
    out->lsum = sink.lsum; out->rsum = sink.rsum;
    if (ran != 0xffffffffu) { fprintf(stderr, "saturn_run returned %u\n", ran); free(s); return 1; }
    free(s);
    return 0;
}

static int same(const Snapshot *a, const Snapshot *b) {
    return !memcmp(a, b, sizeof *a);
}
static void print_snapshot(const char *tag, const Snapshot *s, double sec) {
    printf("%s: log=%08x,%08x,%08x,%08x,%08x mail=%08x done=%08x slave=%08x sound=%02x/%02x jobs=%llu samples=%llu hash=%016llx/%016llx wall=%.4fs\n",
           tag, s->log[0], s->log[1], s->log[2], s->log[3], s->log[4], s->mail, s->done, s->slave_done,
           s->sound_byte, s->sound_byte2, (unsigned long long)s->jobs, (unsigned long long)s->samples,
           (unsigned long long)s->lhash, (unsigned long long)s->rhash, sec);
}

int main(int argc, char **argv) {
    if (argc != 5) return 2;
    if (check_file(argv[1], "Saturn *s, SaturnCpu *c, unsigned entry")) return 1;
    if (check_file(argv[2], "kind=shared")) return 1;
    if (check_file(argv[3], "sound0_0")) return 1;
    const uintptr_t main_tid = (uintptr_t)pthread_self();
    Snapshot run[4];
    uintptr_t worker[4];
    double sec[4];
    static const int loads[4] = {0, 0, 2, 2};
    for (int i = 0; i < 4; i++) {
        if (scenario(argv[4], &run[i], loads[i], &worker[i], &sec[i])) return 1;
        print_snapshot(loads[i] ? "loaded" : "normal", &run[i], sec[i]);
        if (worker[i] == 0 || worker[i] == main_tid) {
            fprintf(stderr, "slave did not run on its own thread (worker=%llx main=%llx)\n",
                    (unsigned long long)worker[i], (unsigned long long)main_tid);
            return 1;
        }
    }
    for (int i = 1; i < 4; i++) {
        if (!same(&run[0], &run[i])) {
            fprintf(stderr, "run %d differs from run 0 under load %d\n", i, loads[i]);
            return 1;
        }
    }
    const Snapshot *s = &run[0];
    static const uint32_t want_log[5] = {0x4D31u, 0x5331u, 0x4D32u, 0x5332u, 0x4D33u};
    if (memcmp(s->log, want_log, sizeof want_log)) {
        fprintf(stderr, "publication order wrong: %08x %08x %08x %08x %08x\n",
                s->log[0], s->log[1], s->log[2], s->log[3], s->log[4]);
        return 1;
    }
    if (s->mail != 0x12345678u || s->done != 0x600du || s->slave_done != 0xd0d0u) {
        fprintf(stderr, "mail/flag state wrong\n");
        return 1;
    }
    if (s->jobs == 0u || s->samples == 0u || s->lhash == 0u || s->rhash == 0u ||
        (s->lhash == UINT64_C(14695981039346656037) && s->rhash == UINT64_C(14695981039346656037))) {
        fprintf(stderr, "no slave thread work or audio samples\n");
        return 1;
    }
    if (s->sound_byte == 0xA5u && s->sound_byte2 == 0x5Au) {
        fprintf(stderr, "sound 68000 task did not run\n");
        return 1;
    }
    puts("saturn r6: ok");
    return 0;
}
