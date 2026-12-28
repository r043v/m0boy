/* Saturn R7 replay: the generated code rebuilt from the discovery miss file holds both
 * forms at 0x06030300, runs the second form natively under strict validation and keeps
 * the unknown indirect target reported as a fallback. */
#include "saturn_port.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAIN_PC 0x06030000u
#define F1_PC 0x06030300u
#define UNKNOWN_PC 0x06030500u
#define UNKNOWN2_PC 0x06030600u
#define OBS 0x06050000u
static uint8_t rom[0x80000];

static uint8_t *wram(Saturn *s, uint32_t addr) { return s->state.wram + SATURN_WRAM_SIZE + (addr - SATURN_WRAM_H); }
static uint32_t get32(Saturn *s, uint32_t addr) {
    const uint8_t *p = wram(s, addr);
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static uint32_t getbe32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static int check_file(const char *path, const char *needle) {
    FILE *f = fopen(path, "r");
    if (!f) { perror(path); return 1; }
    char line[4096];
    int found = 0;
    while (fgets(line, sizeof line, f)) if (strstr(line, needle)) { found = 1; break; }
    fclose(f);
    if (!found) fprintf(stderr, "%s: missing %s\n", path, needle);
    return !found;
}

typedef struct { uint32_t a, b, done, direct, indirect, dispatcher, fallbacks; int strict; } Out;

static int run(const char *pilot, int variant, uint32_t target, Out *o) {
    FILE *f = fopen(pilot, "rb");
    if (!f) { perror(pilot); return 1; }
    fseek(f, 0, SEEK_END); long size = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *image = malloc((size_t)size);
    if (!image || fread(image, 1, (size_t)size, f) != (size_t)size) { fclose(f); free(image); return 1; }
    fclose(f);
    if (variant) { const long off = (long)(F1_PC - MAIN_PC); image[off] = 0xE0; image[off + 1] = 0x07; }
    if (target) for (long i = 0; i + 4 <= size; i += 2)
        if (getbe32(image + i) == 0x06030400u) {
            image[i] = (uint8_t)(target >> 24); image[i + 1] = (uint8_t)(target >> 16);
            image[i + 2] = (uint8_t)(target >> 8); image[i + 3] = (uint8_t)target;
        }
    Saturn *s = calloc(1, sizeof *s);
    if (!s) { free(image); return 1; }
    s->bios = rom; s->bios_size = sizeof rom;
    saturn_reset(s, MAIN_PC, 0x06080000u);
    memcpy(wram(s, MAIN_PC), image, (size_t)size);
    free(image);
    if (target) { const uint8_t code[] = {0xE0, 0x09, 0x00, 0x0B, 0x00, 0x09}; memcpy(wram(s, target), code, sizeof code); }
    setenv("SATURN_PORT_STRICT", "1", 1);
    saturn_port_test_reset(s);
    saturn_select(s, 0);
    SaturnCpu *c = &s->sh->cpu;
    c->pc = MAIN_PC; c->vbr = 0x06000000u; c->sr = 0xf0; c->r[15] = 0x06080000u;
    port_direct_calls = port_dispatcher_calls = port_indirect_calls = 0;
    saturn_run(s, 0xffffffffu, 1);
    o->a = get32(s, OBS); o->b = get32(s, OBS + 4); o->done = get32(s, OBS + 8);
    o->direct = (uint32_t)port_direct_calls; o->indirect = (uint32_t)port_indirect_calls;
    o->dispatcher = (uint32_t)port_dispatcher_calls; o->fallbacks = (uint32_t)s->port.fallbacks;
    o->strict = s->port.strict_failed;
    free(s);
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    int fail = check_file(argv[1], "case 0xe001u") | check_file(argv[1], "case 0xe007u");
    Out v, r, u;
    if (run(argv[2], 1, 0, &v) || run(argv[2], 0, UNKNOWN_PC, &r) || run(argv[2], 0, UNKNOWN2_PC, &u)) return 1;
    printf("r7 replay variant: obs=%u/%u done=%x direct=%u indirect=%u dispatcher=%u fallbacks=%u strict=%d\n",
           v.a, v.b, v.done, v.direct, v.indirect, v.dispatcher, v.fallbacks, v.strict);
    printf("r7 replay discovered target: obs=%u/%u direct=%u indirect=%u dispatcher=%u fallbacks=%u strict=%d\n",
           r.a, r.b, r.direct, r.indirect, r.dispatcher, r.fallbacks, r.strict);
    printf("r7 replay unknown target: obs=%u/%u direct=%u indirect=%u dispatcher=%u fallbacks=%u strict=%d\n",
           u.a, u.b, u.direct, u.indirect, u.dispatcher, u.fallbacks, u.strict);
    if (v.a != 7u || v.b != 2u || v.done != 0x600du || v.direct != 1u || v.indirect != 1u ||
        v.dispatcher != 0u || v.fallbacks != 0u || v.strict) {
        fputs("regenerated variant did not run natively\n", stderr); fail = 1;
    }
    if (r.a != 1u || r.b != 9u || r.direct != 1u || r.indirect != 1u || r.dispatcher != 0u ||
        r.fallbacks != 0u || r.strict) {
        fputs("discovered unknown target did not become native\n", stderr); fail = 1;
    }
    if (u.a != 1u || u.b != 9u || u.direct != 1u || u.indirect != 0u || u.dispatcher == 0u ||
        u.fallbacks == 0u || !u.strict) {
        fputs("regenerated code no longer flags a new unknown target\n", stderr); fail = 1;
    }
    if (fail) return 1;
    puts("saturn r7 replay: ok");
    return 0;
}
