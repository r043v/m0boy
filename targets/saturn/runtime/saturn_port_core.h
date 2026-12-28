/* The dispatcher of the port build, the last part of sh2.c under SATURN_PORT: slices of time between two device
 * events, the SH-2s one after the other inside a slice, the translated regions and the interpreter for the rest.
 *
 * Time: `port.left` is the budget of the running SH-2, `port.quota` its value at the last account; their difference
 * is the time run since.  The master's goes to `port.owed` and reaches the devices at the end of the slice, or at an
 * access to a device register.  Generated code tests the budget at loop heads and after calls only. */
#include "saturn_port.h"
#ifdef SATURN_SLAVE_THREAD
#include <pthread.h>
#endif
#include "saturn_nvram.h"
#include "saturn_scsp_dsp_ops.h"
#ifdef SATURN_PORT_SCOUT
#include "m0_partial_cov.h"
#endif

enum {
    PORT_DUAL = 256,       /* cycles one SH-2 runs ahead of the other while both work */
    PORT_WAKE = 64,        /* cycles a waiting slave runs at once when the master signals it */
    PORT_MIN_SLICE = 64,
    PORT_ROM = 0x80000,        /* the BIOS, in a dump of the console: code that never changes */
    PORT_WRAMS = 2u * SATURN_WRAM_SIZE,   /* "code offsets": the two work RAMs, then the BIOS */
    PORT_CODES = PORT_WRAMS >> 5,
    PORT_SLOTS = (PORT_WRAMS + 2u * PORT_ROM) >> 1,   /* the BIOS twice: it also runs from its uncached addresses */
    PORT_NONE = 0xffffffffu,   /* no region has an entry there */
    PORT_ENTRY_BITS = 12
};

static struct PortTables {
    uint32_t slot[PORT_SLOTS];        /* by halfword: 1 + (region << 12 | entry) of the region in memory */
    uint32_t head[PORT_CODES];        /* by 32 bytes: the active regions, 1 + node */
    struct { uint32_t region, next; } *node;
    uint32_t nodes, node_cap, free_node;
    uint32_t *region_first, *region_entry;   /* the entries of a region */
    uint8_t *active;
} port_t;

static struct PortStats {
    uint64_t calls, interp, slow_reads, slow_writes, code_stores, activations, drops, slices, idles;
} port_n;

#ifdef SATURN_NATIVE_SYNC
enum { PORT_ACCESS = 64, PORT_VALVE_SITES = 256 };   /* cycles of a device access; places of the valve reported */
int32_t port_spin = 4096, port_spin_reload = 4096, port_work = 4096 * 64;
static struct { uint32_t pc; uint64_t fired; } port_valves[PORT_VALVE_SITES];
static uint64_t port_valve_fired;

/* The valve: the slice ends here, for a loop that may wait for something not recognised. */
void port_valve(Saturn *s, uint32_t pc)
{
    port_valve_fired++;
    for (unsigned k = 0, i = (pc >> 1) % PORT_VALVE_SITES; k < PORT_VALVE_SITES; k++, i = (i + 1) % PORT_VALVE_SITES) {
        if (port_valves[i].fired && port_valves[i].pc != pc) continue;
        port_valves[i].pc = pc;
        port_valves[i].fired++;
        break;
    }
    port_spin = port_spin_reload;
    if (port_work < 0) port_work = port_spin_reload * 64;
    if (s->port.left >= 0) s->port.left = -1;
}
/* SATURN_VALVE=laps before the valve fires. */
static void port_valve_init(void)
{
    const char *v = getenv("SATURN_VALVE");
    const unsigned long n = v ? strtoul(v, NULL, 10) : 0;
    if (n && n < 1u << 24) { port_spin = port_spin_reload = (int32_t)n; port_work = (int32_t)n * 64; }
}
#endif

static inline int port_is_rom(uint32_t pc) { return (pc & ~0x20000000u) < PORT_ROM; }
static inline uint32_t port_slot_index(uint32_t pc)
{
    const uint32_t bank = pc >> 20;
    if (pc & 1u) return UINT32_MAX;
    if (bank == 0x060u || bank == 0x002u) return (bank == 0x060u ? SATURN_WRAM_SIZE / 2 : 0) + ((pc & 0xfffffu) >> 1);
    if (!port_is_rom(pc)) return UINT32_MAX;
    return (PORT_WRAMS + (pc >> 29 ? PORT_ROM : 0) + (pc & (PORT_ROM - 1u))) >> 1;
}
static inline uint32_t port_wram_offset(uint32_t addr) { return (addr >> 26 & 1u) << 20 | (addr & 0xfffffu); }
/* `bytes` of code at `pc` (one port_slot_index has), NULL for the BIOS of a console without its image. */
static inline const uint8_t *port_code_at(const Saturn *s, uint32_t pc, uint32_t bytes)
{
    if (!port_is_rom(pc)) return s->state.wram + port_wram_offset(pc);
    pc &= PORT_ROM - 1u;
    return s->bios && pc + bytes <= s->bios_size ? s->bios + pc : NULL;
}

/* ---- the interpreted addresses, for the next generation -----------------------------------------------------------
 * Code met here is code to translate: it goes to a deepeel Saturn coverage v1 profile the emitter reads next to the others.  The
 * file adds up from one run to the next.  Nothing is written while everything met is translated. */
typedef struct { uint32_t pc, hits, entry; uint8_t code[16]; } PortMiss;
static PortMiss *port_miss;
static char port_miss_path[4096];
static uint32_t port_miss_used, port_miss_saved;
enum { PORT_MISS_SOUND = 1u << 31, PORT_SOUND_MISSES = 1u << 13 };   /* in PortMiss.pc: an address of the sound 68000 (`M` rows) */
enum { PORT_MISSES = 1u << 18, PORT_MISS_FRAMES = 600 };   /* frames between two looks at what is new */

static PortMiss *port_miss_at(uint32_t pc, const uint8_t *code)
{
    uint64_t a, b;
    memcpy(&a, code, 8);
    memcpy(&b, code + 8, 8);
    const uint64_t h = ((a ^ pc) * UINT64_C(0x9e3779b97f4a7c15) ^ b) * UINT64_C(0xc2b2ae3d27d4eb4f);   /* met at every interpreted instruction */
    for (uint32_t i = (uint32_t)(h >> 40) & (PORT_MISSES - 1u);; i = (i + 1u) & (PORT_MISSES - 1u)) {
        PortMiss *m = &port_miss[i];
        if (m->hits) { if (m->pc == pc && !memcmp(m->code, code, 16)) return m; continue; }
        if (port_miss_used >= PORT_MISSES / 4 * 3) return NULL;
        port_miss_used++;
        m->pc = pc;
        memcpy(m->code, code, 16);
        return m;
    }
}
#if defined(SATURN_PORT_SCOUT) && !defined(_WIN32)
/* ---- the scout's forks -------------------------------------------------------------------------------------------
 * fork() at the site keeps everything as it stands, the C frames of the port code included, and costs only the pages
 * the child writes.  The parent waits: one child of a chain runs at a time, so their reports share the pipe.  Which
 * sides were forced is shared by all of them.  A child ends after its frames (saturn_scout_host.c), or is killed. */
#include <errno.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
enum { PORT_FORK_DEPTH = 4, PORT_FORK_SECS = 2, PORT_FORK_BITS = 22, PORT_FORK_NEW = 1024 };
static unsigned port_fork_new;   /* instructions new to this branch */
typedef struct { uint32_t forks, max, killed; uint8_t forced[1u << (PORT_FORK_BITS - 3)]; } PortForks;
static PortForks *port_forks;
int port_forking, port_fork_depth;

static void port_fork_report(void)
{
    if (!port_fork_depth) fprintf(stderr, "scout: %u forks, %u killed\n", port_forks->forks, port_forks->killed);
}

void saturn_port_fork_start(unsigned max_forks)
{
    void *shared = mmap(NULL, sizeof *port_forks, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared == MAP_FAILED || !max_forks) return;
    port_forks = shared;
    port_forks->max = max_forks;
    port_forking = 1;
    atexit(port_fork_report);
}

uint32_t saturn_port_fork(uint32_t site, uint32_t taken)
{
    const uint32_t bit = (site * 2u + !taken) * 2654435761u >> (32 - PORT_FORK_BITS);
    if (port_forks->forced[bit >> 3] & 1u << (bit & 7) || port_forks->forks >= port_forks->max || port_fork_depth >= PORT_FORK_DEPTH) return taken;
    port_forks->forced[bit >> 3] |= (uint8_t)(1u << (bit & 7));
    port_forks->forks++;
    fflush(NULL);
    /* the time of a branch is its own: a child killed while it waited for its own child would leave two writers */
    const unsigned left = alarm(0);
    const pid_t pid = fork();
    if (pid < 0) { alarm(left); return taken; }
    if (!pid) {
        port_fork_depth++;
        port_fork_new = 0;
        const struct rlimit none = { 0, 0 };
        setrlimit(RLIMIT_CORE, &none);   /* a forced path may well crash: that ends it, nothing to keep */
        signal(SIGALRM, SIG_DFL);
        alarm(PORT_FORK_SECS);
        return !taken;
    }
    int status;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (WIFSIGNALED(status)) port_forks->killed++;
    alarm(left);
    return taken;
}

/* A child's time limit must not cut a record in two. */
static void port_send_guard(int on)
{
    sigset_t alarm_only;
    sigemptyset(&alarm_only);
    sigaddset(&alarm_only, SIGALRM);
    if (port_fork_depth) sigprocmask(on ? SIG_BLOCK : SIG_UNBLOCK, &alarm_only, NULL);
}
#define PORT_FORCED (port_fork_depth ? 0x04u : 0u)
#else
#define PORT_FORCED 0u
#define port_send_guard(on) ((void)0)
#endif
#ifdef SATURN_PORT_SCOUT
/* ---- the scout: what is met goes down the pipe of m0_partial_cov.h, no file is written --------------------------- */
static void port_scout_row(uint32_t pc, const uint8_t *code, int sound, int entry)
{
    char row[160];
    unsigned long long hi = 0, lo = 0;
    for (unsigned i = 0; i < 8; i++) hi = hi << 8 | code[i];
    for (unsigned i = 8; i < 16; i++) lo = lo << 8 | code[i];
    const unsigned flags = 0x21u | PORT_FORCED | (sound ? 0x40u : 0u) | (entry ? 2u : 0u);
    const int n = snprintf(row, sizeof row, "%02x %04x %x 1 @%08x ~%016llx ~%016llx\n",
                           pc >> 14, pc & 0x3fffu, flags, pc, hi, lo);
    m0_cov_found++;
    port_send_guard(1);
    m0_scout_send('C', row, (size_t)n, "", 0);
    port_send_guard(0);
}
/* The first run of a block: its place, and the memory around it, by which deepeel finds the file it was loaded from. */
void saturn_port_novel(const Saturn *s, uint32_t pc, uint32_t n)
{
    enum { AROUND = 64 };
    if (m0_scout_fd() < 0 || port_is_rom(pc) || port_slot_index(pc) == UINT32_MAX) return;
    const uint32_t at = pc & 0xfffffu, from = at > AROUND ? at - AROUND : 0;
    const uint32_t end = at + 2u * n + AROUND < SATURN_WRAM_SIZE ? at + 2u * n + AROUND : SATURN_WRAM_SIZE;
    const uint32_t head[3] = { pc, 2u * n, at - from };
    m0_cov_found++;
    port_send_guard(1);
    m0_scout_send('N', head, sizeof head, s->state.wram + port_wram_offset(pc) - (at - from), end - from);
    port_send_guard(0);
}
#endif

/* The programs of the effect DSP the build does not hold (`D` rows). */
enum { PORT_DSP_MISSES = 64 };
static uint8_t port_dsp_miss[PORT_DSP_MISSES][0x400];
static unsigned port_dsp_used, port_dsp_saved;
static void port_dsp_note(const uint8_t *code)
{
#ifndef SATURN_PORT_TEST
    for (unsigned i = 0; i < saturn_dsp_code_count; i++) if (!memcmp(saturn_dsp_code[i].code, code, 0x400)) return;
#endif
    for (unsigned i = 0; i < port_dsp_used; i++) if (!memcmp(port_dsp_miss[i], code, 0x400)) return;
    if (port_dsp_used >= PORT_DSP_MISSES) return;
    memcpy(port_dsp_miss[port_dsp_used++], code, 0x400);
#ifdef SATURN_PORT_SCOUT
    char *row = malloc(4096);
    if (row) {
        int n = snprintf(row, 4096, "00 0000 88 1 @00000000");
        for (unsigned w = 0; w < 128; w++) {
            unsigned long long v = 0;
            for (unsigned k = 0; k < 8; k++) v = v << 8 | code[8 * w + k];
            n += snprintf(row + n, 4096 - (size_t)n, " ~%016llx", v);
        }
        row[n++] = '\n';
        m0_cov_found++;
        m0_scout_send('C', row, (size_t)n, "", 0);
        free(row);
    }
#endif
}
void saturn_port_dsp_missed(const uint8_t *code) { if (port_miss) port_dsp_note(code); }

static int port_miss_write(FILE *f, const void *unused)
{
    (void)unused;
    fprintf(f, "# deepeel saturn coverage v1: bank offset flags hits @address ~context\n");
    for (unsigned i = 0; i < PORT_MISSES; i++) if (port_miss[i].hits) {
        const int sound = port_miss[i].pc >> 31;
        const uint32_t pc = port_miss[i].pc & ~PORT_MISS_SOUND;
        unsigned long long hi = 0, lo = 0;
        for (unsigned j = 0; j < 8; j++) { hi = hi << 8 | port_miss[i].code[j]; lo = lo << 8 | port_miss[i].code[8 + j]; }
        const unsigned flags = 0x21u | (sound ? 0x40u : 0u) | (port_miss[i].entry && !sound ? 2u : 0u);
        fprintf(f, "%02x %04x %x %u @%08x ~%016llx ~%016llx\n",
                pc >> 14, pc & 0x3fffu, flags, (unsigned)port_miss[i].hits, pc, hi, lo);
    }
    for (unsigned i = 0; i < port_dsp_used; i++) {
        fputs("00 0000 88 1 @00000000", f);
        for (unsigned w = 0; w < 128; w++) {
            unsigned long long v = 0;
            for (unsigned k = 0; k < 8; k++) v = v << 8 | port_dsp_miss[i][8 * w + k];
            fprintf(f, " ~%016llx", v);
        }
        fputc('\n', f);
    }
    return !ferror(f);
}
/* Whether the build translates the instruction at `pc` (and can enter there, when that is asked). */
extern int sat68k_holds(uint32_t pc, const uint8_t *code);
static int port_miss_held(uint32_t pc, const uint8_t *code, int entry)
{
#ifndef SATURN_PORT_TEST
    if (pc & PORT_MISS_SOUND) return sat68k_holds(pc & ~PORT_MISS_SOUND, code);
#endif
    for (uint32_t k = 0; k < port_patch_count; k++) if (port_patches[k].pc == pc && port_patches[k].op == (uint32_t)(code[0] << 8 | code[1])) return 1;
    for (uint32_t id = 0; id < port_region_count; id++) {
        const PortRegion *r = &port_regions[id];
        const uint8_t *want = port_bytes + r->bytes;
        for (uint32_t i = 0; i < r->ranges; want += port_ranges[r->range + i++].bytes) {
            const PortRange *g = &port_ranges[r->range + i];
            if (pc - g->pc >= g->bytes || memcmp(want + (pc - g->pc), code, 2)) continue;
            if (!entry) return 1;
            for (uint32_t e = 0; e < port_entry_count; e++) if (port_entries[e].pc == pc && port_entries[e].region == id) return 1;
        }
    }
    return 0;
}
/* The rows of the earlier runs the build still does not hold. */
static void port_miss_load(void)
{
    FILE *f = fopen(port_miss_path, "r");
    char line[4096];
    uint8_t program[0x400];
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
        unsigned bank = 0, off = 0, flags = 0; unsigned long long hits = 0;
        int used = 0;
        if (sscanf(line, "%x %x %x %llu%n", &bank, &off, &flags, &hits, &used) != 4) continue;
        uint32_t pc = bank << 14 | (off & 0x3fffu);
        const char *at = strchr(line, '@');
        if (at && sscanf(at + 1, "%x", &pc) != 1) continue;
        unsigned long long code_words[128];
        unsigned count = 0;
        for (const char *q = line; (q = strchr(q, '~')) != NULL; ) {
            if (count < 128 && sscanf(q + 1, "%llx", &code_words[count]) == 1) count++;
            q++;
        }
        if ((flags & 0x88u) == 0x88u) {   /* effect program */
            if (count != 128) continue;
            for (unsigned w = 0; w < 128; w++)
                for (unsigned k = 0; k < 8; k++) program[8 * w + k] = (uint8_t)(code_words[w] >> (8u * (7u - k)));
            port_dsp_note(program);
            continue;
        }
        if (count != 2) continue;
        uint8_t code[16];
        for (unsigned j = 0; j < 8; j++) {
            code[j] = (uint8_t)(code_words[0] >> (8u * (7u - j)));
            code[8 + j] = (uint8_t)(code_words[1] >> (8u * (7u - j)));
        }
        const int sound = (flags & 0x40u) != 0;
        if (sound) pc |= PORT_MISS_SOUND;
        const int entry = (flags & 2u) != 0;
        if (!port_miss_held(pc, code, entry)) {
            PortMiss *m = port_miss_at(pc, code);
            if (!m) break;
            if (hits > m->hits) m->hits = (uint32_t)hits;
            m->entry |= (uint32_t)entry;
        }
    }
    fclose(f);
}
static void port_miss_save(void)
{
    if (!*port_miss_path) return;   /* a scout */
    if (port_miss_used == port_miss_saved && port_dsp_used == port_dsp_saved) return;
    port_miss_load();   /* what another run wrote since */
    if (!saturn_save_file(port_miss_path, port_miss_write, port_miss)) perror(port_miss_path);
    port_miss_saved = port_miss_used;
    port_dsp_saved = port_dsp_used;
}
void saturn_port_flush_misses(void) { port_miss_save(); }
static void port_miss_end(void)
{
    port_miss_save();
    if (port_miss_used) fprintf(stderr, "coverage: %u instructions to translate in %s\n", port_miss_used, port_miss_path);
    if (port_dsp_used) fprintf(stderr, "coverage: %u effect programs to translate in %s\n", port_dsp_used, port_miss_path);
}
/* The file of the run; SATURN_PORT_MISS=file goes before it, and SATURN_PORT_MISS= turns it off. */
void saturn_port_coverage(const char *path)
{
#ifdef SATURN_PORT_SCOUT
    (void)path;
    if (!port_miss) port_miss = calloc(PORT_MISSES, sizeof *port_miss);
    return;
#endif
    const char *asked = getenv("SATURN_PORT_MISS");
    if (asked) path = asked;
    if (port_miss || !path || !*path || strlen(path) >= sizeof port_miss_path) return;
    if (!(port_miss = calloc(PORT_MISSES, sizeof *port_miss))) return;
    strcpy(port_miss_path, path);
    port_miss_load();
    port_miss_saved = port_miss_used;
    port_dsp_saved = port_dsp_used;
    atexit(port_miss_end);
}
void saturn_port_sound_missed(uint32_t pc, const uint8_t *code)
{
    static uint32_t rows;   /* a driver may patch an operand without end */
    if (!port_miss || rows >= PORT_SOUND_MISSES) return;
    const uint32_t before = port_miss_used;
#if defined(SATURN_PORT_SCOUT) && !defined(_WIN32)
    /* a forced branch of the SH-2 says nothing of the sound CPU, which soon runs what it left there */
    if (port_fork_depth) return;
#endif
    PortMiss *m = port_miss_at(pc | PORT_MISS_SOUND, code);
    rows += port_miss_used - before;
#ifdef SATURN_PORT_SCOUT
    if (port_miss_used != before) port_scout_row(pc, code, 1, 0);
#endif
    if (m && m->hits != UINT32_MAX) m->hits++;
}
static void port_missed(const Saturn *s, uint32_t pc)
{
    static uint32_t last[2];
    const unsigned side = s->state.in_slave;
    const int entry = pc != last[side] + 2u;
    last[side] = pc;
    if (port_slot_index(pc) == UINT32_MAX || (pc & 0xfffffu) > 0xffff0u) return;
    const uint8_t *code = port_code_at(s, pc, 16);
    if (!code) return;
#if defined(SATURN_PORT_SCOUT) && !defined(_WIN32)
    /* a forced branch that runs into what is not code ends there: nothing of it is told */
    if (port_fork_depth && (pc < 0x00200000u || saturn_decode((uint16_t)(code[0] << 8 | code[1])).kind == SATURN_INVALID ||
                            port_fork_new >= PORT_FORK_NEW))
        _exit(0);
#endif
    PortMiss *m = port_miss_at(pc, code);
    if (!m) return;
#ifdef SATURN_PORT_SCOUT
#ifndef _WIN32
    if (!m->hits && port_fork_depth) port_fork_new++;
#endif
    if (!m->hits || (entry && !m->entry)) port_scout_row(pc, code, 0, entry);
    if (!m->hits) saturn_port_novel(s, pc, 1);
#endif
    if (m->hits != UINT32_MAX) m->hits++;
    m->entry |= (uint32_t)entry;
}

/* ---- the regions in memory ------------------------------------------------------------------------------------- */
static int port_in_memory(const Saturn *s, uint32_t id)
{
    const PortRegion *r = &port_regions[id];
    const uint8_t *want = port_bytes + r->bytes;
    for (uint32_t i = 0; i < r->ranges; i++) {
        const PortRange *g = &port_ranges[r->range + i];
        const uint8_t *code = port_code_at(s, g->pc, g->bytes);
        if (!code || memcmp(code, want, g->bytes)) return 0;
        want += g->bytes;
    }
    return 1;
}

static void port_activate(Saturn *s, uint32_t id)
{
    const PortRegion *r = &port_regions[id];
    port_t.active[id] = 1;
    port_n.activations++;
    for (uint32_t i = port_t.region_first[id]; i < port_t.region_first[id + 1]; i++) {
        const PortEntry *e = &port_entries[port_t.region_entry[i]];
        port_t.slot[port_slot_index(e->pc)] = 1u + (id << PORT_ENTRY_BITS | e->entry);
    }
    for (uint32_t i = 0; i < r->ranges; i++) {
        const PortRange *g = &port_ranges[r->range + i];
        if (port_is_rom(g->pc)) continue;   /* nothing writes there */
        const uint32_t at = port_wram_offset(g->pc);
        for (uint32_t k = at >> 5; k <= (at + g->bytes - 1u) >> 5; k++) {
            uint32_t n = port_t.free_node;
            if (n) port_t.free_node = port_t.node[n - 1u].next;
            else {
                if (port_t.nodes == port_t.node_cap) {
                    port_t.node_cap = port_t.node_cap ? 2u * port_t.node_cap : 1u << 16;
                    port_t.node = realloc(port_t.node, port_t.node_cap * sizeof *port_t.node);
                    if (!port_t.node) abort();
                }
                n = ++port_t.nodes;
            }
            port_t.node[n - 1u].region = id;
            port_t.node[n - 1u].next = port_t.head[k];
            port_t.head[k] = n;
            s->port.code[k] = 1;
        }
    }
}

static void port_drop(Saturn *s, uint32_t id)
{
    const PortRegion *r = &port_regions[id];
    port_t.active[id] = 0;
    port_n.drops++;
    for (uint32_t i = port_t.region_first[id]; i < port_t.region_first[id + 1]; i++) {
        const PortEntry *e = &port_entries[port_t.region_entry[i]];
        uint32_t *slot = &port_t.slot[port_slot_index(e->pc)];
        if (*slot == 1u + (id << PORT_ENTRY_BITS | e->entry)) *slot = 0;
    }
    for (uint32_t i = 0; i < r->ranges; i++) {
        const PortRange *g = &port_ranges[r->range + i];
        if (port_is_rom(g->pc)) continue;   /* nothing writes there */
        const uint32_t at = port_wram_offset(g->pc);
        for (uint32_t k = at >> 5; k <= (at + g->bytes - 1u) >> 5; k++) {
            for (uint32_t *p = &port_t.head[k]; *p; p = &port_t.node[*p - 1u].next) {
                if (port_t.node[*p - 1u].region != id) continue;
                const uint32_t n = *p;
                *p = port_t.node[n - 1u].next;
                port_t.node[n - 1u].next = port_t.free_node;
                port_t.free_node = n;
                break;
            }
            s->port.code[k] = port_t.head[k] != 0;
        }
    }
}

/* The running SH-2 leaves its region at the next test of the budget; the time it ran is kept. */
static inline void port_break(Saturn *s)
{
    if (s->port.left < 0) return;
    s->port.quota -= s->port.left + 1;
    s->port.left = -1;
}

/* The work RAM changed at `offset`: the regions whose code is no longer there are dropped. */
void saturn_port_ram_changed(Saturn *s, uint32_t offset, uint32_t bytes)
{
    if (!bytes) return;
    const uint32_t last = (offset + bytes - 1u) >> 5;
    for (uint32_t k = offset >> 5; k <= last && k < PORT_CODES; k++) {
        if (!s->port.code[k]) continue;
        for (uint32_t n = port_t.head[k]; n;) {
            const uint32_t id = port_t.node[n - 1u].region;
            n = port_t.node[n - 1u].next;
            if (port_in_memory(s, id)) continue;
            port_drop(s, id);
            port_break(s);
            n = port_t.head[k];   /* the list moved */
        }
    }
}

void port_code_store(Saturn *s, uint32_t offset, unsigned width)
{
    port_n.code_stores++;
    /* data next to code is the common case: only the bytes stored are compared */
    for (uint32_t n = port_t.head[offset >> 5]; n; n = port_t.node[n - 1u].next) {
        const PortRegion *r = &port_regions[port_t.node[n - 1u].region];
        const uint8_t *want = port_bytes + r->bytes;
        for (uint32_t i = 0; i < r->ranges; i++) {
            const PortRange *g = &port_ranges[r->range + i];
            const uint32_t at = port_wram_offset(g->pc);
            for (unsigned b = 0; b < width; b++)
                if (offset + b - at < g->bytes && s->state.wram[offset + b] != want[offset + b - at]) {
                    saturn_port_ram_changed(s, offset, width);
                    return;
                }
            want += g->bytes;
        }
    }
}

/* The slot of an address no active region answers: looks for the region whose bytes are in memory. */
static __attribute__((noinline)) uint32_t port_find(Saturn *s, uint32_t pc)
{
    const uint32_t slot = port_slot_index(pc);
    if (port_is_rom(pc) && !s->bios) return 0;
    uint32_t lo = 0, hi = port_entry_count;
    while (lo < hi) {
        const uint32_t mid = (lo + hi) / 2;
        if (port_entries[mid].pc < pc) lo = mid + 1; else hi = mid;
    }
    if (lo == port_entry_count || port_entries[lo].pc != pc) return port_t.slot[slot] = PORT_NONE;
    for (; lo < port_entry_count && port_entries[lo].pc == pc; lo++) {
        const uint32_t id = port_entries[lo].region;
        if (!port_in_memory(s, id)) continue;
        if (port_t.active[id]) return port_t.slot[slot] = 1u + (id << PORT_ENTRY_BITS | port_entries[lo].entry);
        port_activate(s, id);
        return port_t.slot[slot];
    }
    return 0;
}

static inline int port_enter(Saturn *s, SaturnCpu *c)
{
    const uint32_t at = port_slot_index(c->pc);
    if (at == UINT32_MAX) return 0;
    uint32_t slot = port_t.slot[at];
    if (!slot) slot = port_find(s, c->pc);
    if (slot == PORT_NONE || !slot) return 0;
    slot--;
    const PortRegion *r = &port_regions[slot >> PORT_ENTRY_BITS];
    port_parts[r->part][r->index](s, c, slot & ((1u << PORT_ENTRY_BITS) - 1u));
    return 1;
}

uint64_t port_direct_calls, port_dispatcher_calls, port_indirect_calls;

/* Diagnostic/strict validation of any fallback from translated code to the interpreter or the call dispatcher. */
void port_note_fallback(Saturn *s, unsigned reason, uint32_t pc)
{
    s->port.fallbacks++;
    if (reason == 1) s->port.fb_variant++;
    else if (reason == 2) s->port.fb_noregion++;
    else if (reason == 3) s->port.fb_unknown++;
    else if (reason == 4) s->port.fb_call++;
    s->port.fallback_pc = pc;
    if (s->port.strict) {
        if (!s->port.strict_failed) fprintf(stderr, "port strict: fallback reason %u at %08x\n", reason, pc);
        s->port.strict_failed = 1;
    }
}
static int port_has_entry(uint32_t pc)
{
    uint32_t lo = 0, hi = port_entry_count;
    while (lo < hi) {
        const uint32_t mid = (lo + hi) / 2;
        if (port_entries[mid].pc < pc) lo = mid + 1; else hi = mid;
    }
    return lo < port_entry_count && port_entries[lo].pc == pc;
}
PortFn *port_resolve_fn(Saturn *s, uint32_t pc, unsigned *entry)
{
    const uint32_t at = port_slot_index(pc);
    if (at == UINT32_MAX) return NULL;
    uint32_t slot = port_t.slot[at];
    if (!slot) slot = port_find(s, pc);
    if (!slot || slot == PORT_NONE) return NULL;
    slot--;
    const uint32_t id = slot >> PORT_ENTRY_BITS;
    if (id >= port_region_count) return NULL;
    *entry = slot & ((1u << PORT_ENTRY_BITS) - 1u);
    const PortRegion *r = &port_regions[id];
    return port_parts[r->part][r->index];
}

/* A resolved call in generated code goes straight to the callee C function when the same region and entry are the
 * ones in memory.  The check also activates a region that is present but not entered yet. */
int port_region_ready(Saturn *s, uint32_t pc, uint32_t region, uint32_t entry)
{
    const uint32_t at = port_slot_index(pc);
    if (at == UINT32_MAX) return 0;
    uint32_t slot = port_t.slot[at];
    if (!slot) slot = port_find(s, pc);
    if (!slot || slot == PORT_NONE) return 0;
    slot--;
    return (slot >> PORT_ENTRY_BITS) == region && (slot & ((1u << PORT_ENTRY_BITS) - 1u)) == entry;
}

/* A call from generated code: the callee runs here when it is translated and comes back with the return address in
 * PC.  A callee left by a jump goes on here too, as long as the dispatcher would do nothing but enter the next region;
 * anything else (interpreted code, end of the slice, a pending request) unwinds to the dispatcher, which goes on from
 * the context: the C stack never holds state. */
void port_call(Saturn *s, SaturnCpu *c, uint32_t ret)
{
    port_dispatcher_calls++;
    if (P_LEFT < 0 || s->interp_only) return;
    while (port_enter(s, c)
           && P_UNLIKELY(c->pc != ret) && P_LEFT >= 0 && !s->port.unknown && !P_IRQ && c->stop == SATURN_RUNNING
           && (s->state.in_slave || !s->state.master_nmi_pending)) {
#ifdef SATURN_NATIVE_SYNC
        if (P_UNLIKELY(--port_spin < 0)) port_valve(s, c->pc);   /* a loop through jumps between regions */
#endif
    }
}

/* ---- time ------------------------------------------------------------------------------------------------------ */
/* What a unit of the budget lasts, in 1/256 cycle: the generated code charges the instructions alone, the console also
 * waits for its bus and its cache.  SATURN_PORT_PACE=percent; the host does the same work whatever it is. */
static uint32_t port_pace = 256, port_unpace = 256;
/* SATURN_PORT_BUS=1: an access to the video and sound memories lasts what their bus takes (the costs of sh2.c). */
static int port_bus;
static inline void port_charge(Saturn *s, unsigned cost) { if (port_bus) s->port.left -= (int32_t)cost; }

int32_t port_wide;
uint32_t port_far_percent = 100;
void saturn_port_wide(int dots) { port_wide = dots; }

static void port_pace_init(void)
{
    const char *bus = getenv("SATURN_PORT_BUS");
    port_bus = bus && *bus == '1';
    const char *far = getenv("SATURN_FAR");
    const unsigned long longer = far ? strtoul(far, NULL, 10) : 0;
    port_far_percent = longer >= 100 && longer <= 1000 ? (uint32_t)longer : 100;
    const char *v = getenv("SATURN_PORT_PACE");
    if (!v) v = getenv("SATURN_OVERCLOCK");   /* the SH-2s as the VDP1 (port_init) */
    const unsigned percent = v ? (unsigned)strtoul(v, NULL, 10) : 0;
    if (percent < 100 || percent > 1000) return;
    port_pace = percent * 256u / 100u;
    port_unpace = 65536u / port_pace;
}
static inline int32_t port_budget(uint32_t cycles) { return (int32_t)((uint64_t)cycles * port_unpace >> 8); }

static void port_slave(Saturn *s, uint64_t target);

static void port_account(Saturn *s)
{
    int32_t ran = s->port.quota - s->port.left;
    s->port.quota = s->port.left;
    if (ran <= 0) return;
    ran = (int32_t)(((uint64_t)(uint32_t)ran * port_pace + 255u) >> 8);
    if (!s->state.in_slave) { s->port.owed += (uint32_t)ran; return; }
    frt_tick(s->sh->onchip, &s->sh->frt_acc, (unsigned)ran);
    wdt_tick(s->sh->onchip, &s->sh->wdt_acc, &s->sh->irq_pending, (unsigned)ran);
    s->state.slave_cycles += (unsigned)ran;
}

static void port_tick(Saturn *s)   /* the master is selected */
{
    const uint32_t owed = s->port.owed;
    s->port.owed = 0;
    if (owed) saturn_devices_tick(s, owed);
#ifdef SATURN_NATIVE_SYNC
    saturn_dma_end_process(s, s->state.cycles);
#endif
}

/* The master's time the devices have not seen, the running slice included. */
static inline uint64_t port_ahead(const Saturn *s)
{
    const int32_t ran = s->port.quota - s->port.left;
    return s->port.owed + (((uint64_t)(uint32_t)(ran > 0 ? ran : 0) * port_pace + 255u) >> 8);
}

/* No device has an event by now: what an event changes reads the same with or without a tick.  Master only.  The CD
 * block alone advances here: its counters depend on where its advances are cut (the report after a seek). */
static int port_quiet(Saturn *s)
{
    if (!s->state.snd.on && s->state.sound[0x700]) return 0;   /* every tick answers the command byte of the absent driver */
    if (!s->port.quiet) {
        uint64_t until = s->state.cycles + saturn_next_event(s);
        s->port.quiet = until;
    }
    const uint64_t ahead = port_ahead(s);
    if (s->state.cycles + ahead >= s->port.quiet || ahead < s->port.cd_ahead) return 0;
    saturn_cd_advance(s, (unsigned)(ahead - s->port.cd_ahead));
    s->port.cd_ahead = (uint32_t)ahead;
    return 1;
}

/* Before an access to a device: its time is the running SH-2's. */
static void port_sync(Saturn *s)
{
    port_account(s);
    if (!s->state.in_slave) port_tick(s);
}

static inline uint64_t port_now(const Saturn *s) { return s->state.cycles + s->port.owed; }

/* ---- accesses outside the work RAM ------------------------------------------------------------------------------- */
static inline uint32_t port_big(const uint8_t *p, unsigned width)
{
    return width == 1 ? p[0] : width == 2 ? (uint32_t)(p[0] << 8 | p[1]) : (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static inline void port_put(uint8_t *p, unsigned width, uint32_t v)
{
    for (unsigned i = 0; i < width; i++) p[i] = (uint8_t)(v >> 8 * (width - 1 - i));
}

/* Plain memories that share their megabyte with registers.  VDP2 memories keep their own path: the picture shown is
 * the one of the VBlank edge, and the stores after it are logged (note_write). */
static inline uint8_t *port_plain(Saturn *s, uint32_t p, unsigned width)
{
    if (p - SATURN_VDP1 <= sizeof s->state.vdp1 - width) return s->state.vdp1 + (p - SATURN_VDP1);
    if (p - 0x05a00000u <= sizeof s->state.sound - width) { saturn_sound_settle(s); return s->state.sound + (p - 0x05a00000u); }
    return NULL;
}

/* The divider ($FFFFFF00-3F) is the running CPU's own: no device, no bus, nobody else to bring up to date. */
static inline int port_divider(const Saturn *s, uint32_t addr, unsigned width)
{
    return addr - 0xffffff00u < 0x40u && width == 4 && !(addr & 3u) && !s->bus_cache && !s->probe && !s->observe;
}

/* The cache data array ($80000000, $C0000000) as work memory: inside the CPU, no bus, no device. */
static inline uint8_t *port_scratch(Saturn *s, uint32_t addr, unsigned width)
{
    if ((addr >> 29 | 2u) != 6 || s->bus_cache) return NULL;
    addr &= ~(uint32_t)(width - 1u);
    return &s->sh->cache.set[addr >> 4 & 63u].data[addr >> 10 & 3u][addr & 15u];
}

static __attribute__((noinline)) uint32_t port_read_device(Saturn *s, uint32_t addr, unsigned width)
{
    port_n.slow_reads++;
    if (port_divider(s, addr, width)) {
        s->port.left--;                    /* onchip_read_charge */
        s->sh->cpu.addr_err_pending = 0;
        if (s->bus_halt || (!s->state.in_slave && P_IRQ)) port_break(s);
        return chip32(s, addr & 0x3fu);
    }
#ifdef SATURN_NATIVE_SYNC
    s->port.left -= PORT_ACCESS;
#endif
    /* FTCSR, the flag an SH-2 waits for the other one on: it changes at a timer event or when the other SH-2 signals,
     * which writes it at once.  Before the next event, no device has to be brought up to date for it. */
    if (addr == 0xfffffe11u && width == 1 && !s->bus_cache && !s->probe && !s->observe) {
        if (s->state.in_slave) port_account(s);   /* the slave's timers are its own */
        const uint64_t ahead = s->state.in_slave ? 0 : port_ahead(s);
        unsigned source = 0;
        if (s->state.in_slave || ahead < sh_timer_event(&s->state.sh2[0], UINT32_MAX, &source)) {
            s->extra_cycles = 0;
            onchip_read_charge(s, addr);
            s->port.left -= (int32_t)s->extra_cycles;
            s->extra_cycles = 0;
            s->sh->cpu.addr_err_pending = 0;
            if (s->bus_halt || (!s->state.in_slave && P_IRQ)) port_break(s);
            return s->sh->onchip[0x11];
        }
    }
    const uint32_t p = saturn_bus_address(addr);
    const uint32_t masked = p & ~(uint32_t)(width - 1u);
    if (masked < PORT_ROM && s->bios && masked + width <= s->bios_size) return port_big(s->bios + masked, width);
    const uint8_t *plain = port_plain(s, masked, width);
    if (plain) { port_charge(s, bbus_read_cost(masked)); return port_big(plain, width); }
    if (masked - SATURN_VDP2 <= sizeof s->state.vdp2 - width) { port_charge(s, bbus_read_cost(masked)); return port_big(s->state.vdp2 + (masked - SATURN_VDP2), width); }
    /* the on-chip block but for its timers does not depend on the devices */
    /* HIRQ, polled while the CD works: reading it changes nothing, and it cannot change before the block's next event. */
    /* The registers of the CD block and its data port only change at an event.  Not the SMPC's busy flag: the games
     * poll it around the sound driver's commands, which the HLE mixer picks up at a tick. */
    if (masked == SATURN_CD_REGS + 8u && port_ahead(s) - s->port.cd_ahead < saturn_cd_deadline(s)) {}
    else if (!s->state.in_slave && (masked - SATURN_CD_REGS < 0x40u || saturn_cd_is_data_port(addr)) && masked != SATURN_CD_REGS + 8u && port_quiet(s)) {}
    else if (addr < 0xfffffe20u || (addr >= 0xfffffe80u && addr < 0xfffffe90u) || (addr >= 0xffffff80u && addr < 0xffffffb4u)) port_sync(s);
    s->extra_cycles = 0;
    s->port.raw = 1;
    const uint32_t v = read_bus(s, addr, width);
    s->port.raw = 0;
    s->port.left -= (int32_t)s->extra_cycles;
    s->extra_cycles = 0;
    s->sh->cpu.addr_err_pending = 0;
    if (s->bus_halt || (!s->state.in_slave && P_IRQ)) port_break(s);
    return v;
}

/* The scratch memory answers most of what the generated code does not reach itself: kept apart, it saves no register. */
uint32_t port_read_slow(Saturn *s, uint32_t addr, unsigned width)
{
    const uint8_t *scratch = port_scratch(s, addr, width);
    return P_LIKELY(scratch != NULL) ? port_big(scratch, width) : port_read_device(s, addr, width);
}

static __attribute__((noinline)) void port_write_device(Saturn *s, uint32_t addr, unsigned width, uint32_t value)
{
    port_n.slow_writes++;
    if (port_divider(s, addr, width)) {
        const uint32_t reg = addr & 0x1fu;
        port_put(s->sh->onchip + (addr - 0xfffffe00u), 4, value);
        if (reg == 0x04 || reg == 0x14) divu_write(s, reg);
        s->sh->cpu.addr_err_pending = 0;
        if (s->bus_halt || P_IRQ || s->port.kick) port_break(s);
        return;
    }
#ifdef SATURN_NATIVE_SYNC
    s->port.left -= PORT_ACCESS;
#endif
    const uint32_t p = saturn_bus_address(addr) & ~(uint32_t)(width - 1u);
    uint8_t *plain = port_plain(s, p, width);
    if (plain) { port_charge(s, bbus_write_wait(p, width)); port_put(plain, width, value); if (p - SATURN_VDP1 < sizeof s->state.vdp1) saturn_vdp1_stored(s, p - SATURN_VDP1, width); return; }
    if (p - SATURN_VDP2 < sizeof s->state.vdp2 || p - 0x05f00000u < sizeof s->state.cram) {   /* no device to bring up to date */
        port_charge(s, bbus_write_wait(p, width));
        if (!saturn_poke_wide(s, p, width, value))
            for (unsigned i = 0; i < width; i++) saturn_poke(s, p + i, (uint8_t)(value >> 8 * (width - 1 - i)));
        return;
    }
    s->port.quiet = 0;   /* a device write may move its next event */
    if (!s->state.in_slave && p - 0x01000000u < 0x00800000u) {   /* MINIT: the slave first reaches this instant */
        port_account(s);
        if (s->state.slave_on) port_slave(s, port_now(s));
        s->port.wake |= s->port.slave_idle;
        s->port.slave_idle = 0;
        s->port.kick = 1;
    } else if (addr < 0xffffff00u || addr >= 0xffffff40u) port_sync(s);   /* the divider is the CPU's own */
    s->extra_cycles = 0;
    s->port.raw = 1;
    write_bus(s, addr, width, value);
    s->port.raw = 0;
    s->port.left -= (int32_t)s->extra_cycles;
    s->extra_cycles = 0;
    s->sh->cpu.addr_err_pending = 0;
    if (s->bus_halt || P_IRQ || s->port.kick) port_break(s);
}

void port_write_slow(Saturn *s, uint32_t addr, unsigned width, uint32_t value)
{
    uint8_t *scratch = port_scratch(s, addr, width);
    if (P_LIKELY(scratch != NULL)) port_put(scratch, width, value);
    else port_write_device(s, addr, width, value);
}

uint32_t port_read_dev(Saturn *s, uint32_t addr, unsigned width) { return port_read_device(s, addr, width); }
void port_write_dev(Saturn *s, uint32_t addr, unsigned width, uint32_t value) { port_write_device(s, addr, width, value); }

/* ---- the interpreter: what no region covers ---------------------------------------------------------------------- */
/* What the generated code charges for a sequential instruction (cost() in recompiler/src/saturn_port.h): code found
 * later and translated then keeps the time of the game. */
static int port_loads(unsigned op)
{
    const unsigned n = op >> 8 & 15, low = op & 15;
    switch (op >> 12) {
    case 0: return low >= 12;
    case 4: return (op & 255) == 0x1b || low == 6 || low == 7 || low == 15;
    case 5: case 9: case 13: return 1;
    case 6: return low < 3 || (low >= 4 && low <= 6);
    case 8: return n == 4 || n == 5;
    case 12: return (n >= 4 && n < 7) || n >= 12;
    default: return 0;
    }
}
static inline int port_cost(unsigned op) { return 1 + ((op_flags[op] >> OPF_EXTRA_SHIFT) & 7) + port_loads(op); }

static void port_interp(Saturn *s)
{
    SaturnCpu *c = &s->sh->cpu;
    const uint32_t pc = c->pc;
    port_n.interp++;
    s->port.quiet = 0;
    if (s->hle && !s->bios) {
        const uint32_t key = saturn_bus_address(pc);
        if ((key < 0x80000u || (key >= 0x060006b0u && key <= 0x0600082cu)) && saturn_hle_service_at(s, pc)) {
            port_sync(s);
            if (saturn_hle_dispatch(s, pc)) {        /* it ticked the devices itself */
                if (c->pc == pc) port_break(s);      /* it waits: the frame may be over, and the slave has its share */
                return;
            }
        }
    }
    if (port_miss && !s->interp_only) port_missed(s, pc);   /* the oracle run is not new code */
    uint16_t op, slot = 0;
    if (!fetch(s, pc, &op)) { port_break(s); return; }
    const SaturnInsn i = saturn_decode(op);
    uint32_t next = pc + 2;
    int cycles = 2;
    switch (i.kind) {
    case SATURN_INVALID: c->stop = SATURN_ILLEGAL; port_break(s); return;
    case SATURN_HALT: c->stop = SATURN_SLEEP; port_break(s); return;
    case SATURN_SEQ: cycles = port_cost(op); sequential(s, op, pc + 4); break;
    case SATURN_CONDITIONAL: {
        const int take = (c->sr & T_BIT) != 0;
        const int taken = take == !(op & 0x0200);
        next = taken ? pc + 4 + (uint32_t)i.displacement : pc + 2 + i.delay * 2u;
        cycles = taken ? 3 - i.delay : 1;   /* the slot aside */
        break;
    }
    case SATURN_CALL:
        c->pr = pc + 4;
        next = (op >> 12) == 11 ? pc + 4 + (uint32_t)i.displacement : c->r[i.reg] + (i.relative ? pc + 4 : 0);
        break;
    case SATURN_BRANCH: next = pc + 4 + (uint32_t)i.displacement; break;
    case SATURN_INDIRECT: next = c->r[i.reg] + (i.relative ? pc + 4 : 0); break;
    case SATURN_RETURN:
        if (op == 0x002b) { next = pop(s); c->sr = pop(s) & SR_MASK; cycles = 4; }
        else next = c->pr;
        break;
    case SATURN_TRAP:
        push(s, c->sr);
        push(s, pc + 2);
        next = read_bus(s, c->vbr + (op & 255) * 4, 4);
        cycles = 8;
        break;
    }
    if (i.delay) {
        if (!fetch(s, pc + 2, &slot)) { port_break(s); return; }
        if (saturn_decode(slot).kind != SATURN_SEQ) { c->stop = SATURN_SLOT_ILLEGAL; port_break(s); return; }
        sequential(s, slot, next + 2);
        cycles += port_cost(slot);
    }
    c->pc = next;
    c->fault_pc = 0;
    c->fault_opcode = 0;
    c->pending_load = 0;
    s->port.left -= cycles;
}

/* ---- the two SH-2s ----------------------------------------------------------------------------------------------- */
static void port_interrupt(Saturn *s, unsigned irq)
{
    SaturnCpu *c = &s->sh->cpu;
    if (c->stop == SATURN_SLEEP) { c->stop = SATURN_RUNNING; c->pc += 2; }
    const int nmi = irq == SATURN_IRQ_NMI;
    const unsigned level = nmi ? 15 : saturn_irq_level(s, irq), vector = nmi ? 11 : saturn_irq_vector(s, irq);
    if (!nmi) saturn_irq_ack(s, irq);
    if (!s->state.in_slave) saturn_irqlog_add(s, 0, irq, vector, level, c->pc);
    c->r[15] -= 4; port_wl(s, c->r[15], c->sr);
    c->r[15] -= 4; port_wl(s, c->r[15], c->pc);
    c->sr = (c->sr & ~0xf0u) | level << 4;
    c->pc = port_rl(s, c->vbr + vector * 4);
    s->port.left -= 13;
}

/* The selected SH-2 until its budget is spent. */
static void port_exec(Saturn *s)
{
    SaturnCpu *c = &s->sh->cpu;
    while (P_LEFT >= 0) {
        if (!s->state.in_slave && s->state.master_nmi_pending) {
            s->state.master_nmi_pending = 0;
            port_interrupt(s, SATURN_IRQ_NMI);
            continue;
        }
        if (P_IRQ) {
            const int irq = saturn_irq_ready(s);
            if (irq >= 0) { port_interrupt(s, (unsigned)irq); continue; }
        }
        if (c->stop != SATURN_RUNNING) { s->port.idle = 1; P_LEFT = -1; break; }
        port_n.calls++;
#ifdef SATURN_NATIVE_SYNC
        /* loops whose back edge leaves a region */
        if (P_UNLIKELY(--port_spin < 0)) { port_valve(s, c->pc); break; }
#endif
        if (s->interp_only) port_interp(s);
        else if (!port_enter(s, c)) {
            port_note_fallback(s, port_has_entry(c->pc) ? 1u : 2u, c->pc);
            port_interp(s);
        } else if (P_UNLIKELY(s->port.unknown)) {
            s->port.unknown = 0;
            port_note_fallback(s, 3u, c->pc);   /* a form the profile does not have */
            port_interp(s);
        }
    }
}

/* The slave's wait for the other SH-2: `mov.b @Rm,Rn` of FTCSR, `tst`, up to two `add #imm` counters, a branch back.
 * Resumed, it reads the flag once and spends the rest of its budget in laps: the same here without the region, its
 * entry and its registers.  Anything else (another form, a flag that would end the wait, an interrupt) is run. */
static struct PortWait {
    uint32_t pc;
    uint8_t code[12];
    uint8_t rn, rm, mreg, imm;          /* the mask: register `mreg`, or `imm` when it is 16 */
    uint8_t cost, taken, on_clear, adds, reg[2];
    int8_t step[2];
} port_wait;

static int port_wait_decode(const uint8_t *code, uint32_t pc)
{
#define OP(a) ((unsigned)code[(a) - pc] << 8 | code[(a) - pc + 1u])
    struct PortWait w = { .pc = pc, .mreg = 16 };
    const unsigned load = OP(pc), test = OP(pc + 2u);
    if ((load & 0xf00fu) != 0x6000u) return 0;
    w.rn = load >> 8 & 15u;
    w.rm = load >> 4 & 15u;
    if ((test & 0xf00fu) == 0x2008u && ((test >> 8 & 15u) == w.rn) != ((test >> 4 & 15u) == w.rn))
        w.mreg = (test >> 8 & 15u) == w.rn ? test >> 4 & 15u : test >> 8 & 15u;
    else if ((test & 0xff00u) == 0xc800u && !w.rn) w.imm = test & 255u;
    else return 0;
    unsigned add[2], cost = (unsigned)port_cost(load) + (unsigned)port_cost(test) + 1u;
    uint32_t next = pc + 4u;
    unsigned op = OP(next);
    if ((op & 0xf000u) == 0x7000u) { add[w.adds++] = op; cost += (unsigned)port_cost(op); next += 2u; op = OP(next); }
    if ((op & 0xf900u) != 0x8900u || next + 4u + (uint32_t)(int8_t)op * 2u != pc) return 0;   /* bt, bf, bt/s, bf/s */
    w.on_clear = (op & 0x0200u) != 0;
    w.taken = op & 0x0400u ? 1u : 2u;
    if (op & 0x0400u) {
        const unsigned slot = OP(next + 2u);
        if ((slot & 0xf000u) == 0x7000u) add[w.adds++] = slot;
        else if (slot != 0x0009u) return 0;
        cost += (unsigned)port_cost(slot);
    }
#undef OP
    for (unsigned i = 0; i < w.adds; i++) {
        w.reg[i] = add[i] >> 8 & 15u;
        w.step[i] = (int8_t)add[i];
        if (w.reg[i] == w.rn || w.reg[i] == w.rm || w.reg[i] == w.mreg) return 0;
    }
    if (w.rn == w.rm) return 0;
    w.cost = (uint8_t)cost;
    memcpy(w.code, code, sizeof w.code);
    port_wait = w;
    return 1;
}

static int port_slave_wait(Saturn *s)
{
    SaturnCpu *c = &s->sh->cpu;
    const uint32_t pc = c->pc, at = port_slot_index(pc);
    if (at == UINT32_MAX || !port_t.slot[at] || port_t.slot[at] == PORT_NONE || c->stop != SATURN_RUNNING ||
        s->interp_only || s->bus_cache || s->probe || s->observe || s->bus_halt || s->port.left < 0) return 0;
    const uint8_t *code = port_code_at(s, pc, sizeof port_wait.code);   /* not fetch: it records the address for fault reports */
    if (!code || ((port_wait.pc != pc || memcmp(port_wait.code, code, sizeof port_wait.code)) && !port_wait_decode(code, pc))) return 0;
    const struct PortWait *w = &port_wait;
    const uint32_t mask = w->mreg < 16 ? c->r[w->mreg] : w->imm;
    /* The flags a timer can set (1-3) are not waited for: nothing but the other SH-2 ends the wait during this run. */
    if (c->r[w->rm] != 0xfffffe11u || mask & 0x0eu || !(s->sh->onchip[0x11] & mask) != !w->on_clear) return 0;
    /* the latched SCU source is the master's: it does not concern the slave */
    if ((s->sh->irq_pending || (s->sh->onchip[0x10] & s->sh->onchip[0x11] & 0x0e)) && saturn_irq_ready(s) >= 0) return 0;

    port_n.slow_reads++;
    s->port.left -= w->cost;
    port_account(s);
    const uint32_t value = (uint32_t)(int32_t)(int8_t)s->sh->onchip[0x11];
    s->extra_cycles = 0;
    onchip_read_charge(s, 0xfffffe11u);
    s->port.left -= (int32_t)s->extra_cycles + w->taken;
    s->extra_cycles = 0;
    c->addr_err_pending = 0;
    c->r[w->rn] = value;
    c->sr = (c->sr & ~1u) | !(value & mask);
    const int32_t laps = 1 + port_idle(s, w->cost + w->taken);   /* the lap just run and those skipped */
    for (unsigned i = 0; i < w->adds; i++) c->r[w->reg[i]] += (uint32_t)(w->step[i] * laps);
    return 1;
}

/* The slave up to `target`, from the master's side: also in the middle of one of its regions. */
static void port_slave_body(Saturn *s, uint64_t target);
#ifdef SATURN_SLAVE_THREAD
uint64_t port_slave_thread_jobs;
uintptr_t port_slave_thread_id;
static struct {
    pthread_t tid;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    Saturn *s;
    uint64_t target;
    int have_job, done, running;
} port_thread = { .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

static void *port_slave_worker(void *arg)
{
    (void)arg;
    port_slave_thread_id = (uintptr_t)pthread_self();
    for (;;) {
        pthread_mutex_lock(&port_thread.mu);
        while (!port_thread.have_job && port_thread.running) pthread_cond_wait(&port_thread.cv, &port_thread.mu);
        if (!port_thread.have_job && !port_thread.running) { pthread_mutex_unlock(&port_thread.mu); return NULL; }
        Saturn *s = port_thread.s;
        const uint64_t target = port_thread.target;
        port_thread.have_job = 0;
        pthread_mutex_unlock(&port_thread.mu);
        port_slave_body(s, target);
        pthread_mutex_lock(&port_thread.mu);
        port_thread.done = 1;
        pthread_cond_broadcast(&port_thread.cv);
        pthread_mutex_unlock(&port_thread.mu);
    }
}
static void port_thread_start(Saturn *s)
{
    pthread_mutex_lock(&port_thread.mu);
    port_thread.s = s;
    port_thread.have_job = port_thread.done = 0;
    port_thread.running = 1;
    pthread_mutex_unlock(&port_thread.mu);
    port_slave_thread_id = 0;
    pthread_create(&port_thread.tid, NULL, port_slave_worker, NULL);
}
static void port_thread_stop(void)
{
    pthread_mutex_lock(&port_thread.mu);
    port_thread.running = 0;
    port_thread.have_job = 0;
    pthread_cond_broadcast(&port_thread.cv);
    pthread_mutex_unlock(&port_thread.mu);
    pthread_join(port_thread.tid, NULL);
}
#endif
static void port_slave(Saturn *s, uint64_t target)
{
#ifdef SATURN_SLAVE_THREAD
    if (port_thread.running) {
        pthread_mutex_lock(&port_thread.mu);
        port_thread.s = s;
        port_thread.target = target;
        port_thread.have_job = 1;
        port_thread.done = 0;
        port_slave_thread_jobs++;
        pthread_cond_signal(&port_thread.cv);
        while (!port_thread.done) pthread_cond_wait(&port_thread.cv, &port_thread.mu);
        pthread_mutex_unlock(&port_thread.mu);
        return;
    }
#endif
    port_slave_body(s, target);
}
static void port_slave_body(Saturn *s, uint64_t target)
{
    if (s->state.in_slave || s->state.slave_cycles >= target) return;
    if (s->state.slave_wait || s->state.sh2[1].cpu.stop > SATURN_SLEEP) { saturn_slave_idle(s, target); s->port.slave_idle = 1; return; }
    const int32_t left = s->port.left, quota = s->port.quota;
    const uint8_t idle = s->port.idle;
    saturn_select(s, 1);
    while (s->state.slave_cycles < target && !s->state.slave_wait) {
        const uint64_t gap = target - s->state.slave_cycles;
        s->port.left = s->port.quota = port_budget(gap > 4096 ? 4096 : (uint32_t)gap - 1u);
        s->port.idle = 0;
        if (!port_slave_wait(s)) port_exec(s);
        port_account(s);
        s->port.slave_idle = s->port.idle;
    }
    saturn_select(s, 0);
    s->port.left = left;
    s->port.quota = quota;
    s->port.idle = idle;
    if (s->state.master_ici) { s->state.master_ici = 0; saturn_ici(s, 0); s->port.kick = 1; }
}

/* The next instant a device has something to say, a line away at most. */
static uint32_t port_slice(const Saturn *s)
{
    const uint32_t line = saturn_line_cycles(s);
    uint32_t d = line - s->state.video_phase % line;
    d = sh_timer_event(&s->state.sh2[0], d, &(unsigned){0});
    const uint32_t cd = saturn_cd_deadline(s);
    if (cd < d) d = cd;
    if (s->state.smpc_done) {
        const uint64_t c = s->state.smpc_done > s->state.cycles ? s->state.smpc_done - s->state.cycles : 1;
        if (c < d) d = (uint32_t)c;
    }
#ifdef SATURN_NATIVE_SYNC
    const uint64_t dma = saturn_dma_end_next(s);
    if (dma != UINT64_MAX) {
        const uint64_t now = port_now(s);
        const uint64_t c = dma > now ? dma - now : 1;
        if (c < d) d = (uint32_t)c;
    }
#endif
    return d < PORT_MIN_SLICE ? PORT_MIN_SLICE : d;
}

#ifdef SATURN_PORT_COUNT
uint64_t port_count;
#endif
static void port_report(void)
{
#ifdef SATURN_PORT_COUNT
    fprintf(stderr, "port translated instructions=%llu\n", (unsigned long long)port_count);
#endif
    fprintf(stderr, "port dispatches=%llu interpreted=%llu slow_reads=%llu slow_writes=%llu code_stores=%llu activations=%llu drops=%llu slices=%llu\n",
            (unsigned long long)port_n.calls, (unsigned long long)port_n.interp, (unsigned long long)port_n.slow_reads,
            (unsigned long long)port_n.slow_writes, (unsigned long long)port_n.code_stores, (unsigned long long)port_n.activations,
            (unsigned long long)port_n.drops, (unsigned long long)port_n.slices);
#ifdef SATURN_NATIVE_SYNC
    fprintf(stderr, "port valve fired=%llu (period %d)\n", (unsigned long long)port_valve_fired, (int)port_spin_reload);
    for (unsigned n = 0; n < 12; n++) {
        unsigned best = 0;
        for (unsigned i = 1; i < PORT_VALVE_SITES; i++) if (port_valves[i].fired > port_valves[best].fired) best = i;
        if (!port_valves[best].fired) break;
        fprintf(stderr, "port valve at %08x: %llu\n", port_valves[best].pc, (unsigned long long)port_valves[best].fired);
        port_valves[best].fired = 0;
    }
#endif
}

static void port_init(Saturn *s)
{
    s->port.map[SATURN_WRAM_L >> 20] = (uintptr_t)s->state.wram - SATURN_WRAM_L;
    s->port.map[SATURN_WRAM_H >> 20] = (uintptr_t)s->state.wram + SATURN_WRAM_SIZE - SATURN_WRAM_H;
    s->port.map[(SATURN_WRAM_L | 0x20000000u) >> 20] = (uintptr_t)s->state.wram - (SATURN_WRAM_L | 0x20000000u);
    s->port.map[(SATURN_WRAM_H | 0x20000000u) >> 20] = (uintptr_t)s->state.wram + SATURN_WRAM_SIZE - (SATURN_WRAM_H | 0x20000000u);
    port_t.region_first = calloc(port_region_count + 2u, sizeof *port_t.region_first);
    port_t.region_entry = calloc(port_entry_count + 1u, sizeof *port_t.region_entry);
    port_t.active = calloc(port_region_count + 1u, 1);
    if (!port_t.region_first || !port_t.region_entry || !port_t.active) abort();
    for (uint32_t i = 0; i < port_entry_count; i++) port_t.region_first[port_entries[i].region + 2u]++;
    for (uint32_t i = 2; i < port_region_count + 2u; i++) port_t.region_first[i] += port_t.region_first[i - 1u];
    for (uint32_t i = 0; i < port_entry_count; i++) port_t.region_entry[port_t.region_first[port_entries[i].region + 1u]++] = i;
    port_pace_init();
#ifdef SATURN_NATIVE_SYNC
    port_valve_init();
#endif
    {   /* SATURN_OVERCLOCK=percent: more time for the VDP1 and, above, for the SH-2s, so that a game slows down less */
        const char *over = getenv("SATURN_OVERCLOCK");
        const unsigned long percent = over ? strtoul(over, NULL, 10) : 0;
        if (percent >= 100 && percent <= 1000) s->vdp1_pace = (unsigned)percent;
    }
    saturn_port_coverage(NULL);
    { const char *strict = getenv("SATURN_PORT_STRICT"); s->port.strict = strict && *strict && *strict != '0'; }
    if (getenv("SATURN_PORT_STATS")) atexit(port_report);
    s->port.ready = 1;
}

/* The state was replaced as a whole: the regions are looked for again in the new memory. */
void saturn_port_reset(Saturn *s)
{
    if (!s->port.ready) return;
    memset(port_t.slot, 0, sizeof port_t.slot);
    memset(port_t.head, 0, sizeof port_t.head);
    memset(s->port.code, 0, sizeof s->port.code);
    memset(port_t.active, 0, port_region_count);
    port_t.nodes = port_t.free_node = 0;
    s->port.slave_idle = s->port.wake = s->port.unknown = s->port.idle = s->port.kick = 0;
    s->port.quiet = 0;
    s->port.cd_ahead = 0;
    s->port.owed = 0;
    s->port.left = s->port.quota = 0;
    memset(s->port.dma_end, 0, sizeof s->port.dma_end);
    s->port.fallbacks = s->port.fb_variant = s->port.fb_noregion = s->port.fb_unknown = s->port.fb_call = 0;
    s->port.fallback_pc = 0;
    s->port.strict_failed = 0;
}

/* saturn_run of the port: up to the frame `until`.  Returns `max` then, less when the master stopped for good. */
static uint32_t port_run(Saturn *s, uint32_t max, uint64_t until)
{
    if (!s->port.ready) port_init(s);
    s->bus_cache = 0;
    if (s->owed) saturn_flush(s);
#ifdef SATURN_SLAVE_THREAD
    port_thread_start(s);
#endif
    while (s->state.frame < until) {
        const uint64_t end = port_now(s) + port_slice(s);
        port_n.slices++;
        do {
            const uint64_t now = port_now(s), gap = end - now;
            const int both = s->state.slave_on && !s->port.slave_idle && !s->state.slave_wait;
            s->port.left = s->port.quota = port_budget((uint32_t)(both && gap > PORT_DUAL ? PORT_DUAL : gap) - 1u);
            s->port.idle = s->port.kick = 0;
            port_exec(s);
            port_account(s);
            if (s->state.sh2[0].cpu.stop > SATURN_SLEEP) {
                port_tick(s); saturn_beam_sync(s);
#ifdef SATURN_SLAVE_THREAD
                port_thread_stop();
#endif
                return 0;
            }
            if (s->bus_halt) {   /* a transfer of the SCU holds the bus: both SH-2s wait */
                port_tick(s);
                uint32_t halt = s->bus_halt;
                s->bus_halt = 0;
                if (s->state.slave_on) s->state.slave_cycles += halt;
                for (uint32_t step; halt; halt -= step) { step = port_slice(s); if (step > halt) step = halt; saturn_devices_tick(s, step); }
            }
            if (s->state.slave_on) port_slave(s, port_now(s));
            if (P_UNLIKELY(s->port.wake)) {
                /* The console's slave leaves its wait within a few cycles of the signal.  Were the master to take its
                 * whole lead first, it could signal again and the slave would only see the second state of the queue
                 * (SGL: the queue is rewound, then filled up to where the slave already stands). */
                s->port.wake = 0;
                if (s->state.slave_on && !s->state.slave_wait && s->state.sh2[1].onchip[0x11] & 0x80) port_slave(s, port_now(s) + PORT_WAKE);
            }
        } while (port_now(s) < end && s->state.frame < until);
        port_tick(s);
    }
    saturn_beam_sync(s);
#ifdef SATURN_SLAVE_THREAD
    port_thread_stop();
#endif
    static uint64_t look;
    if (port_miss && s->state.frame - look >= PORT_MISS_FRAMES) { look = s->state.frame; port_miss_save(); }
    return max;
}

#ifdef SATURN_PORT_TEST   /* tests/saturn_port_test.c: the routine at PC up to its return, translated or interpreted */
void saturn_port_test(Saturn *s, int interpreted)
{
    if (!s->port.ready) port_init(s);
    s->port.left = s->port.quota = 1000;
    s->interp_only = interpreted;
    if (!interpreted) { saturn_port_reset(s); s->port.left = s->port.quota = 1000; port_enter(s, &s->sh->cpu);
        if (s->port.unknown) { s->port.unknown = 0; port_interp(s); port_enter(s, &s->sh->cpu); } }
    else for (unsigned i = 0; i < 3; i++) port_interp(s);
}
void saturn_port_test_reset(Saturn *s)
{
    if (!s->port.ready) port_init(s);
    saturn_port_reset(s);
}
void saturn_port_test_step(Saturn *s, int interpreted)
{
    if (!s->port.ready) saturn_port_test_reset(s);
    s->port.left = s->port.quota = 1000;
    s->interp_only = interpreted;
    if (!interpreted) {
        if (!port_enter(s, &s->sh->cpu)) port_interp(s);
        if (s->port.unknown) { s->port.unknown = 0; port_interp(s); }
    } else port_interp(s);
}
#endif
