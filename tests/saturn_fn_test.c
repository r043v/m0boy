/* Saturn R5: direct C calls through a nested call chain and return after an HBlank IRQ. */
#include "saturn_port.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAIN_PC 0x06030000u
#define HANDLER_PC 0x06030800u
#define STOP_PC 0x06030C00u
#define OBS 0x06050000u
#define FLAG 0x06050200u
#define COUNT 0x06050204u

static uint8_t rom[0x80000];

static uint8_t *wram(Saturn *s, uint32_t addr) {
    return s->state.wram + SATURN_WRAM_SIZE + (addr - SATURN_WRAM_H);
}
static void put16(Saturn *s, uint32_t addr, uint16_t v) { wram(s, addr)[0] = (uint8_t)(v >> 8); wram(s, addr)[1] = (uint8_t)v; }
static void put32(Saturn *s, uint32_t addr, uint32_t v) { put16(s, addr, (uint16_t)(v >> 16)); put16(s, addr + 2, (uint16_t)v); }
static uint32_t get32(Saturn *s, uint32_t addr) {
    const uint8_t *p = wram(s, addr);
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static int count_of(const char *text, const char *needle) {
    int n = 0;
    for (const char *p = text; (p = strstr(p, needle)); p += strlen(needle)) n++;
    return n;
}

static int check_code(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) { perror(path); return 1; }
    fseek(f, 0, SEEK_END); long size = ftell(f); fseek(f, 0, SEEK_SET);
    char *text = malloc((size_t)size + 1);
    if (!text || fread(text, 1, (size_t)size, f) != (size_t)size) { fclose(f); free(text); return 1; }
    fclose(f); text[size] = 0;
    int fail = 0;
    if (count_of(text, "port_direct_calls++") != 3) { fprintf(stderr, "direct call sites %d, expected 3\n", count_of(text, "port_direct_calls++")); fail = 1; }
    if (!strstr(text, "port_region_ready(s, to,")) { fputs("no direct region guard\n", stderr); fail = 1; }
    if (!strstr(text, "uint32_t r0;") || strstr(text, "#define r0 ")) { fputs("registers are not C locals\n", stderr); fail = 1; }
    if (!strstr(text, "c->r[0] = r0;") || !strstr(text, "r0 = c->r[0];")) { fputs("state is not materialized at boundaries\n", stderr); fail = 1; }
    if (strstr(text, "static void f")) { fputs("C functions are still file-static\n", stderr); fail = 1; }
    free(text);
    return fail;
}

static int check_waits(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) { perror(path); return 1; }
    char line[1024];
    int found = 0;
    while (fgets(line, sizeof line, f)) if (strstr(line, "kind=shared")) { found = 1; break; }
    fclose(f);
    if (!found) fprintf(stderr, "%s: no shared wait\n", path);
    return !found;
}

static int load_pilot(Saturn *s, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return 1; }
    fseek(f, 0, SEEK_END); long size = ftell(f); fseek(f, 0, SEEK_SET);
    if (size <= 0 || size > 0x8000) { fprintf(stderr, "%s: bad size %ld\n", path, size); fclose(f); return 1; }
    uint8_t *bytes = malloc((size_t)size);
    if (!bytes || fread(bytes, 1, (size_t)size, f) != (size_t)size) { fclose(f); free(bytes); return 1; }
    fclose(f);
    memcpy(wram(s, MAIN_PC), bytes, (size_t)size);
    free(bytes);
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 4) return 2;
    int fail = check_code(argv[1]) | check_waits(argv[2]);
    Saturn *s = calloc(1, sizeof *s);
    if (!s) return 2;
    s->bios = rom; s->bios_size = sizeof rom;
    saturn_reset(s, MAIN_PC, 0x06080000u);
    if (load_pilot(s, argv[3])) { free(s); return 1; }
    put32(s, 0x06000000u + 0x42u * 4u, HANDLER_PC);      // HBlank-IN vector
    s->state.scu[0xa0] = 0xff; s->state.scu[0xa1] = 0xff;
    s->state.scu[0xa2] = 0xff; s->state.scu[0xa3] = 0xfb; // only source 2 enabled
    saturn_port_test_reset(s);
    saturn_select(s, 0);
    SaturnCpu *c = &s->sh->cpu;
    c->pc = MAIN_PC; c->vbr = 0x06000000u; c->sr = 0; c->r[15] = 0x06080000u;
    port_direct_calls = port_dispatcher_calls = 0;
    const uint32_t ran = saturn_run(s, 0xffffffffu, 1);
    const uint32_t result = get32(s, OBS), kept = get32(s, OBS + 4), done = get32(s, OBS + 8);
    const uint32_t flag = get32(s, FLAG), count = get32(s, COUNT);
    printf("fn chain: result=%u r4=%u done=%08x flag=%u hblank_irqs=%u direct=%llu dispatcher=%llu steps=%u\n",
           result, kept, done, flag, count,
           (unsigned long long)port_direct_calls, (unsigned long long)port_dispatcher_calls, ran);
    if (result != 63u || kept != 10u || done != 0x600du || flag != 1u || count == 0u) {
        fprintf(stderr, "chain state wrong: result=%u kept=%u done=%08x flag=%u count=%u\n", result, kept, done, flag, count);
        fail = 1;
    }
    if (port_direct_calls != 3u || port_dispatcher_calls != 0u) {
        fprintf(stderr, "resolved calls went through the dispatcher: direct=%llu dispatcher=%llu\n",
                (unsigned long long)port_direct_calls, (unsigned long long)port_dispatcher_calls);
        fail = 1;
    }
    if (s->state.irqlog_total[0] == 0u) { fputs("no IRQ in the log\n", stderr); fail = 1; }
    free(s);
    if (fail) return 1;
    puts("saturn fn: ok");
    return 0;
}
