/* The shared 68000 interpreter against an independent reference: the per-instruction vectors of
 * github.com/SingleStepTests/m68000 (MIT, made from MAME's microcoded core), which are not in this repository.
 *
 *   m68k_vectors_test [--show N] DIR|FILE.json.bin...
 *
 * Each vector gives the registers, the memory, the length in clocks and the bus transactions of one instruction.
 * Every difference is reported by kind, with the vector's name, so that a failure needs no dump reading.  Kinds:
 *   regs, sr, pc, memory, time   the state after the instruction;
 *   order                        same final state and time, writes on the bus in another order or size.
 * The compiled code is held to the interpreter by m68k_forms_test.c and saturn_sound_test.c.
 * Address errors are counted separately. Instruction fetch and unary or ALU faults must match, including write order.
 * A write order mismatch fails even when the final state and time agree.
 * Exit status: 0 no wrong vector, 1 wrong vectors, 77 no vectors. */
#include "../targets/m68k/runtime/m68k_cpu.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef M68kCpu M68kMachine;

enum { SPACE = 0x1000000, LOG = 512 };
static uint8_t mem[SPACE];
static uint32_t touched[LOG];
static unsigned touched_count;
typedef struct { uint32_t addr; uint16_t value; uint8_t size; } Write;
static Write wrote[LOG];
static unsigned wrote_count;

static void note(uint32_t a) { if (touched_count < LOG) touched[touched_count++] = a & (SPACE - 1u); }
static void poke(uint32_t a, uint8_t v) { note(a); mem[a & (SPACE - 1u)] = v; }
static uint8_t m68k_rd8(M68kMachine *m, uint32_t a) { (void)m; return mem[a & (SPACE - 1u)]; }
static uint16_t m68k_rd16(M68kMachine *m, uint32_t a) { return (uint16_t)(m68k_rd8(m, a) << 8 | m68k_rd8(m, a + 1u)); }
static void m68k_wr8(M68kMachine *m, uint32_t a, uint8_t v) {
    (void)m;
    if (wrote_count < LOG) wrote[wrote_count++] = (Write){a & (SPACE - 1u), v, 1};
    poke(a, v);
}
static void m68k_wr16(M68kMachine *m, uint32_t a, uint16_t v) {
    (void)m;
    if (wrote_count < LOG) wrote[wrote_count++] = (Write){a & (SPACE - 1u), v, 2};
    poke(a, (uint8_t)(v >> 8));
    poke(a + 1u, (uint8_t)v);
}
#include "../targets/m68k/runtime/m68k_interp.h"

/* ---- The file format (decode.py of the vectors) ------------------------- */
static const uint8_t *at, *end;
static void need(size_t n) {
    if ((size_t)(end - at) < n) { fprintf(stderr, "truncated vector file\n"); exit(2); }
}
static uint32_t u8(void) { need(1); return *at++; }
static uint32_t u16(void) { const uint32_t a = u8(); return a | u8() << 8; }
static uint32_t u32(void) { const uint32_t a = u16(); return a | u16() << 16; }
static void block(uint32_t magic) {
    (void)u32();
    if (u32() != magic) { fprintf(stderr, "bad vector file\n"); exit(2); }
}

typedef enum { NO_FAULT, DATA_READ, DATA_WRITE, FETCH, UNKNOWN_ACCESS, ACCESSES } Access;

/* With an aligned initial PC, only a control transfer can fetch at an odd PC.
 * Other program-space faults come from PC-relative source operands. */
static Access program_access(uint32_t op) {
    if ((op & 0xf000u) == 0x6000u || (op & 0xf0f8u) == 0x50c8u || /* Bcc, BSR, DBcc */
        (op & 0xff80u) == 0x4e80u ||                             /* JSR, JMP */
        op == 0x4e73u || op == 0x4e75u || op == 0x4e77u)         /* RTE, RTS, RTR */
        return FETCH;
    return (op & 0x3eu) == 0x3au ? DATA_READ : UNKNOWN_ACCESS;
}

enum { D0 = 0, A0 = 8, USP = 15, SSP, SR, PC, REGS };
typedef struct { uint32_t r[REGS], prefetch[2], ram_count, ram_addr[LOG]; uint16_t ram[LOG]; } State;
typedef struct {
    char name[128];
    State before, after;
    uint32_t cycles, writes;
    Write write[LOG];
    Access address_error;
} Vector;

static void read_state(State *s) {
    block(0x01234567u);
    for (unsigned i = 0; i < REGS; ++i) s->r[i] = u32();
    s->prefetch[0] = u32();
    s->prefetch[1] = u32();
    s->ram_count = u32();
    if (s->ram_count > LOG) { fprintf(stderr, "vector too large\n"); exit(2); }
    for (unsigned i = 0; i < s->ram_count; ++i) { s->ram_addr[i] = u32() & (SPACE - 1u); s->ram[i] = (uint16_t)u16(); }
}

static void read_vector(Vector *v) {
    block(0xabc12367u);
    block(0x89abcdefu);
    const uint32_t len = u32();
    need(len);
    snprintf(v->name, sizeof v->name, "%.*s", (int)len, (const char *)at);
    at += len;
    read_state(&v->before);
    read_state(&v->after);
    block(0x456789abu);
    v->cycles = u32();
    const uint32_t count = u32();
    v->writes = 0;
    v->address_error = NO_FAULT;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t kind = u8();
        (void)u32();
        if (!kind) continue;
        const uint32_t fc = u32();
        const uint32_t addr = u32(), data = u32(), uds = u32(), lds = u32();
        /* Count only the first failed bus cycle. Program space includes PC-relative operands. */
        if (!v->address_error && (kind == 4u || kind == 5u)) {
            if (kind == 5u) v->address_error = DATA_WRITE;
            else if (fc == 1u || fc == 5u) v->address_error = DATA_READ;
            else if (fc == 2u || fc == 6u) v->address_error = program_access(v->before.prefetch[0]);
            else v->address_error = UNKNOWN_ACCESS;
        }
        if ((kind != 1u && kind != 3u) || v->writes >= LOG) continue;
        if (uds && lds) v->write[v->writes++] = (Write){addr & (SPACE - 1u), (uint16_t)data, 2};
        else v->write[v->writes++] = (Write){(addr & (SPACE - 2u)) | (lds ? 1u : 0u),
                                             (uint16_t)(lds ? data & 255u : data >> 8 & 255u), 1};
    }
}

/* ---- One vector --------------------------------------------------------- */
enum { K_REGS, K_SR, K_PC, K_MEMORY, K_TIME, K_ORDER, KINDS };
static const char *const kind_name[KINDS] = {"regs", "sr", "pc", "memory", "time", "order"};

static M68kMachine cpu;

/* Returns the set of kinds that differ; `text` describes the first difference of the first kind. */
static unsigned run_vector(const Vector *v, char *text, size_t size) {
    for (unsigned i = 0; i < touched_count; ++i) mem[touched[i]] = 0;
    touched_count = 0;
    const State *s = &v->before;
    for (unsigned i = 0; i < s->ram_count; ++i) {
        poke(s->ram_addr[i], (uint8_t)(s->ram[i] >> 8));
        poke(s->ram_addr[i] + 1u, (uint8_t)s->ram[i]);
    }
    memset(&cpu, 0, sizeof cpu);
    memcpy(cpu.d, &s->r[D0], sizeof cpu.d);
    memcpy(cpu.a, &s->r[A0], 7 * sizeof cpu.a[0]);
    const int super = (s->r[SR] & M68K_S) != 0;
    cpu.a[7] = s->r[super ? SSP : USP];
    cpu.usp = s->r[super ? USP : SSP];                 /* the inactive one */
    cpu.sr = (uint16_t)s->r[SR];
    cpu.pc = s->r[PC] - 4u;                            /* the reference counts its two prefetched words */
    cpu.slice_limit = 1000000u;
    for (unsigned i = 0; i < 2; ++i) {
        poke(cpu.pc + 2u * i, (uint8_t)(s->prefetch[i] >> 8));
        poke(cpu.pc + 2u * i + 1u, (uint8_t)s->prefetch[i]);
    }
    wrote_count = 0;
    m68k_step_interp(&cpu);

    const State *f = &v->after;
    const int after_super = (cpu.sr & M68K_S) != 0;
    /* A STOP that ran prefetches nothing: the reference's PC is already the next address. */
    const int stops = s->prefetch[0] == 0x4e72u && super;
    unsigned kinds = 0;
    text[0] = 0;
#define DIFF(kind, ...) do { if (!kinds) snprintf(text, size, __VA_ARGS__); kinds |= 1u << (kind); } while (0)
    for (unsigned i = 0; i < 18u; ++i) {
        if (i == SR) continue;
        const uint32_t got = i < 8u ? cpu.d[i] : i < 15u ? cpu.a[i - 8u]
                             : (i == SSP) == after_super ? cpu.a[7] : cpu.usp;
        if (got != f->r[i]) {
            static const char *const reg[] = {"d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7",
                                              "a0", "a1", "a2", "a3", "a4", "a5", "a6", "usp", "ssp"};
            DIFF(K_REGS, "%s %08x, expected %08x", reg[i], got, f->r[i]);
        }
    }
    if (cpu.sr != f->r[SR]) DIFF(K_SR, "sr %04x, expected %04x (before %04x)", cpu.sr, f->r[SR], s->r[SR]);
    const uint32_t next = f->r[PC] - (stops ? 0u : 4u);
    if ((cpu.pc & (SPACE - 1u)) != (next & (SPACE - 1u))) DIFF(K_PC, "pc %08x, expected %08x", cpu.pc, next);
    for (unsigned i = 0; i < f->ram_count; ++i) {
        const uint32_t a = f->ram_addr[i];
        const unsigned got = (unsigned)mem[a] << 8 | mem[(a + 1u) & (SPACE - 1u)];
        if (got != f->ram[i]) DIFF(K_MEMORY, "[%06x] %04x, expected %04x", a, got, f->ram[i]);
    }
    if (cpu.cycles != v->cycles) DIFF(K_TIME, "%u clocks, expected %u", cpu.cycles, v->cycles);
    if (!kinds) {
        unsigned i = 0;
        while (i < wrote_count && i < v->writes && wrote[i].addr == v->write[i].addr &&
               wrote[i].value == v->write[i].value && wrote[i].size == v->write[i].size) ++i;
        if (i < wrote_count || i < v->writes)
            DIFF(K_ORDER, "write %u: [%06x]=%04x/%u, expected [%06x]=%04x/%u", i,
                 i < wrote_count ? wrote[i].addr : 0, i < wrote_count ? wrote[i].value : 0, i < wrote_count ? wrote[i].size : 0,
                 i < v->writes ? v->write[i].addr : 0, i < v->writes ? v->write[i].value : 0, i < v->writes ? v->write[i].size : 0);
    }
#undef DIFF
    return kinds;
}

/* ---- Files -------------------------------------------------------------- */
typedef struct { unsigned total, equal, order, wrong, faulted, faulted_equal, access[ACCESSES]; } Count;

static void print_access(const Count *c) {
    printf(" (data read %u, write %u, fetch %u, unknown %u)",
           c->access[DATA_READ], c->access[DATA_WRITE], c->access[FETCH], c->access[UNKNOWN_ACCESS]);
}
static Count all;

/* Classify the entire transaction list, including repeated long stores.
 * Exception frames interleave SR between the two PC words on the bus. */
static int same_write(Write a, Write b) {
    return a.addr == b.addr && a.value == b.value && a.size == b.size;
}

enum { LOW_FIRST, FRAME, OTHER, PATTERNS };
static unsigned order_pattern(const Vector *v) {
    if (wrote_count != v->writes) return OTHER;
    const Write *ref = v->write;
    if (wrote_count == 3 && wrote[0].size == 2 && wrote[1].size == 2 && wrote[2].size == 2 &&
        wrote[2].addr == ((v->after.r[SSP]) & (SPACE - 1u)) &&
        wrote[0].addr == ((wrote[2].addr + 2u) & (SPACE - 1u)) &&
        wrote[1].addr == ((wrote[2].addr + 4u) & (SPACE - 1u)) &&
        same_write(ref[0], wrote[1]) && same_write(ref[1], wrote[2]) && same_write(ref[2], wrote[0]))
        return FRAME;
    for (unsigned i = 0; i < wrote_count; ++i) {
        if (same_write(ref[i], wrote[i])) continue;
        if (i + 1 >= wrote_count || wrote[i].size != 2 || wrote[i + 1].size != 2 ||
            wrote[i + 1].addr != ((wrote[i].addr + 2u) & (SPACE - 1u)) ||
            !same_write(ref[i], wrote[i + 1]) || !same_write(ref[i + 1], wrote[i])) return OTHER;
        ++i;
    }
    return LOW_FIRST;
}
static unsigned patterns[PATTERNS];
static unsigned show = 3, checked_fault_errors;

static int run_file(const char *path) {
    FILE *in = fopen(path, "rb");
    if (!in) { fprintf(stderr, "%s: cannot open\n", path); return 0; }
    fseek(in, 0, SEEK_END);
    const long bytes = ftell(in);
    fseek(in, 0, SEEK_SET);
    uint8_t *data = bytes > 0 ? malloc((size_t)bytes) : NULL;
    if (!data || fread(data, 1, (size_t)bytes, in) != (size_t)bytes) { fprintf(stderr, "%s: cannot read\n", path); exit(2); }
    fclose(in);
    at = data;
    end = data + bytes;
    if (u32() != 0x1a3f5d71u) { fprintf(stderr, "%s: not a vector file\n", path); exit(2); }
    const uint32_t count = u32();
    Count c = {0};
    unsigned shown_faults = 0;
    unsigned local[PATTERNS] = {0};
    unsigned by_kind[KINDS] = {0}, shown[KINDS] = {0};
    static Vector v;
    const char *name = strrchr(path, '/') ? strrchr(path, '/') + 1 : path;
    for (uint32_t n = 0; n < count; ++n) {
        read_vector(&v);
        char text[160];
        const unsigned kinds = run_vector(&v, text, sizeof text);
        ++c.total;
        if (v.address_error) {                          /* vector 3, counted apart */
            if (kinds && shown_faults++ < show) {
                printf("  %s fault [%s] %s; reference pc=%08x op=%04x ext=%04x sr=%04x clocks=%u writes:",
                       name, v.name, text, v.before.r[PC] - 4u, v.before.prefetch[0], v.before.prefetch[1],
                       v.before.r[SR], v.cycles);
                for (unsigned j = 0; j < v.writes; ++j) printf(" %06x=%04x", v.write[j].addr, v.write[j].value);
                putchar('\n');
            }
            ++c.faulted;
            ++c.access[v.address_error];
            c.faulted_equal += !kinds;
            const unsigned op = v.before.prefetch[0];
            const unsigned unary = op & 0xffc0u;
            const unsigned top = op >> 12;
            const int alu = (op & 0x38u) >= 0x10u &&
                            (top == 0u || top == 5u || top == 8u || top == 9u || top == 11u ||
                             top == 12u || top == 13u || top == 14u);
            if (kinds && (v.address_error == FETCH || alu || unary == 0x4a40u || unary == 0x4a80u ||
                          unary == 0x4640u || unary == 0x4680u ||
                          unary == 0x4440u || unary == 0x4480u ||
                          unary == 0x4040u || unary == 0x4080u ||
                          unary == 0x4240u || unary == 0x4280u)) ++checked_fault_errors;
            continue;
        }
        if (!kinds) { ++c.equal; continue; }
        if (kinds == 1u << K_ORDER) {
            ++c.order;
            ++local[order_pattern(&v)];
        } else ++c.wrong;
        for (unsigned k = 0; k < KINDS; ++k) {
            if (!(kinds >> k & 1u)) continue;
            ++by_kind[k];
            if (shown[k]++ < show) printf("  %s %s [%s] %s\n", name, kind_name[k], v.name, text);
        }
    }
    free(data);
    printf("%-22s %u: %u equal, %u order, %u wrong", name, c.total, c.equal, c.order, c.wrong);
    for (unsigned k = 0; k < K_ORDER; ++k) if (by_kind[k]) printf(", %s %u", kind_name[k], by_kind[k]);
    for (unsigned i = 0; i < PATTERNS; ++i) patterns[i] += local[i];
    if (c.order) printf(", low-first %u, frame %u, other %u", local[LOW_FIRST], local[FRAME], local[OTHER]);
    if (c.faulted) printf(", address error %u/%u", c.faulted_equal, c.faulted);
    if (c.faulted) print_access(&c);
    printf("\n");
    for (unsigned i = 1; i < ACCESSES; ++i) all.access[i] += c.access[i];
    all.total += c.total; all.equal += c.equal; all.order += c.order; all.wrong += c.wrong;
    all.faulted += c.faulted; all.faulted_equal += c.faulted_equal;
    return 1;
}

static int by_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static unsigned run_path(const char *path) {
    DIR *dir = opendir(path);
    if (!dir) return strstr(path, ".json.bin") ? (unsigned)run_file(path) : 0u;
    static char *names[1024];
    unsigned count = 0, done = 0;
    for (struct dirent *e; (e = readdir(dir)) && count < 1024u;)
        if (strstr(e->d_name, ".json.bin")) names[count++] = strdup(e->d_name);
    closedir(dir);
    qsort(names, count, sizeof *names, by_name);
    for (unsigned i = 0; i < count; ++i) {
        char file[4096];
        snprintf(file, sizeof file, "%s/%s", path, names[i]);
        done += (unsigned)run_file(file);
        free(names[i]);
    }
    return done;
}

int main(int argc, char **argv) {
    unsigned files = 0;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--show") && i + 1 < argc) show = (unsigned)atoi(argv[++i]);
        else files += run_path(argv[i]);
    }
    if (!files) { puts("no vectors (see the head of tests/m68k_vectors_test.c)"); return 77; }
    printf("total %u: %u equal, %u in another write order, %u wrong; address error %u/%u equal\n",
           all.total, all.equal, all.order, all.wrong, all.faulted_equal, all.faulted);
    if (all.faulted) { printf("address errors"); print_access(&all); putchar('\n'); }
    if (all.order) printf("order: low-first %u, frame %u, other %u\n", patterns[LOW_FIRST], patterns[FRAME], patterns[OTHER]);
    if (checked_fault_errors) printf("Fetch or unary or ALU fault mismatches: %u\n", checked_fault_errors);
    return all.wrong || all.order || checked_fault_errors ? 1 : 0;
}
