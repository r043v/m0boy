/* Saturn R7: two code contents at one PC, an unknown indirect target, strict
 * fallback reports, diagnostic equivalence with the interpreter and the miss
 * row sent back to the coverage profile. */
#include "saturn_port.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAIN_PC 0x06030000u
#define F1_PC 0x06030300u
#define F2_PC 0x06030400u
#define UNKNOWN_PC 0x06030500u
#define OBS 0x06050000u
static uint8_t rom[0x80000];

enum { M_NORMAL, M_VARIANT, M_UNKNOWN, M_VARIANT_DIAG };

static uint8_t *wram(Saturn *s, uint32_t addr) {
    return s->state.wram + SATURN_WRAM_SIZE + (addr - SATURN_WRAM_H);
}
static uint32_t get32(Saturn *s, uint32_t addr) {
    const uint8_t *p = wram(s, addr);
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static uint32_t getbe32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

typedef struct {
    uint32_t obs0, obs1, done, pc, r0;
    uint64_t wram_hash, direct, indirect, dispatcher, fallbacks, fb_call, fb_variant, fb_noregion, fb_unknown;
    int strict_failed;
} Snap;

static uint64_t hash_wram(const Saturn *s) {
    uint64_t h = UINT64_C(1469598103934665603);
    for (size_t i = 0; i < sizeof s->state.wram; i++) h = (h ^ s->state.wram[i]) * UINT64_C(1099511628211);
    return h;
}

static int read_file(const char *path, uint8_t **out, long *size) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return 1; }
    fseek(f, 0, SEEK_END); *size = ftell(f); fseek(f, 0, SEEK_SET);
    *out = malloc((size_t)*size);
    if (!*out || fread(*out, 1, (size_t)*size, f) != (size_t)*size) { fclose(f); free(*out); return 1; }
    fclose(f);
    return 0;
}

static int run_case(const char *pilot_path, int mode, int interp, int strict, Snap *out) {
    uint8_t *image = NULL; long size = 0;
    if (read_file(pilot_path, &image, &size) || size <= 0 || size > 0x4000) return 1;
    if (mode == M_VARIANT || mode == M_VARIANT_DIAG) {
        const long off = (long)(F1_PC - MAIN_PC);
        image[off] = 0xE0; image[off + 1] = 0x07;       /* MOV #7,R0 instead of #1 */
    }
    if (mode == M_UNKNOWN) {
        for (long i = 0; i + 4 <= size; i += 2)
            if (getbe32(image + i) == F2_PC) {
                image[i] = 0x06; image[i + 1] = 0x03; image[i + 2] = 0x05; image[i + 3] = 0x00;
            }
    }
    Saturn *s = calloc(1, sizeof *s);
    if (!s) { free(image); return 1; }
    s->bios = rom; s->bios_size = sizeof rom;
    saturn_reset(s, MAIN_PC, 0x06080000u);
    memcpy(wram(s, MAIN_PC), image, (size_t)size);
    free(image);
    if (mode == M_UNKNOWN) {
        const uint8_t code[] = {0xE0, 0x09, 0x00, 0x0B, 0x00, 0x09};   /* MOV #9,R0; RTS; NOP */
        memcpy(wram(s, UNKNOWN_PC), code, sizeof code);
    }
    setenv("SATURN_PORT_STRICT", strict ? "1" : "0", 1);
    saturn_port_test_reset(s);
    saturn_select(s, 0);
    SaturnCpu *c = &s->sh->cpu;
    c->pc = MAIN_PC; c->vbr = 0x06000000u; c->sr = 0xf0; c->r[15] = 0x06080000u;
    s->interp_only = interp;
    port_direct_calls = port_dispatcher_calls = port_indirect_calls = 0;
    saturn_run(s, 0xffffffffu, 1);
    out->obs0 = get32(s, OBS); out->obs1 = get32(s, OBS + 4); out->done = get32(s, OBS + 8);
    out->pc = c->pc; out->r0 = c->r[0];
    out->wram_hash = hash_wram(s);
    out->direct = port_direct_calls; out->dispatcher = port_dispatcher_calls; out->indirect = port_indirect_calls;
    out->fallbacks = s->port.fallbacks; out->fb_call = s->port.fb_call;
    out->fb_variant = s->port.fb_variant; out->fb_noregion = s->port.fb_noregion; out->fb_unknown = s->port.fb_unknown;
    out->strict_failed = s->port.strict_failed;
    free(s);
    return 0;
}

static int check_code(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) { perror(path); return 1; }
    fseek(f, 0, SEEK_END); long size = ftell(f); fseek(f, 0, SEEK_SET);
    char *text = malloc((size_t)size + 1);
    if (!text || fread(text, 1, (size_t)size, f) != (size_t)size) { fclose(f); free(text); return 1; }
    fclose(f); text[size] = 0;
    static const char *const need[] = {"port_resolve_fn", "port_indirect_calls++", "port_note_fallback"};
    int fail = 0;
    for (unsigned i = 0; i < sizeof need / sizeof need[0]; i++)
        if (!strstr(text, need[i])) { fprintf(stderr, "%s: missing %s\n", path, need[i]); fail = 1; }
    free(text);
    return fail;
}

static int file_has(const char *path, const char *needle) {
    FILE *f = fopen(path, "r");
    if (!f) { perror(path); return 0; }
    char line[2048];
    int found = 0;
    while (fgets(line, sizeof line, f)) if (strstr(line, needle)) { found = 1; break; }
    fclose(f);
    return found;
}

int main(int argc, char **argv) {
    if (argc != 4) return 2;
    int fail = check_code(argv[1]);
    const char *miss_path = argv[3];
    remove(miss_path);
    setenv("SATURN_PORT_MISS", miss_path, 1);

    Snap normal, normal_i, variant, variant_diag, variant_i, unknown, unknown_i;
    if (run_case(argv[2], M_NORMAL, 0, 1, &normal) || run_case(argv[2], M_NORMAL, 1, 1, &normal_i)) return 1;
    if (run_case(argv[2], M_VARIANT, 0, 1, &variant) || run_case(argv[2], M_VARIANT_DIAG, 0, 0, &variant_diag) ||
        run_case(argv[2], M_VARIANT, 1, 1, &variant_i)) return 1;
    if (run_case(argv[2], M_UNKNOWN, 0, 1, &unknown) || run_case(argv[2], M_UNKNOWN, 1, 1, &unknown_i)) return 1;
    saturn_port_flush_misses();

    printf("r7 normal: obs=%u/%u done=%x direct=%llu indirect=%llu dispatcher=%llu fallbacks=%llu strict=%d\n",
           normal.obs0, normal.obs1, normal.done, (unsigned long long)normal.direct, (unsigned long long)normal.indirect,
           (unsigned long long)normal.dispatcher, (unsigned long long)normal.fallbacks, normal.strict_failed);
    printf("r7 variant: obs=%u/%u direct=%llu indirect=%llu dispatcher=%llu fallbacks=%llu call=%llu strict=%d diag=%d\n",
           variant.obs0, variant.obs1, (unsigned long long)variant.direct, (unsigned long long)variant.indirect,
           (unsigned long long)variant.dispatcher, (unsigned long long)variant.fallbacks, (unsigned long long)variant.fb_call,
           variant.strict_failed, variant_diag.strict_failed);
    printf("r7 unknown: obs=%u/%u direct=%llu indirect=%llu dispatcher=%llu fallbacks=%llu call=%llu strict=%d\n",
           unknown.obs0, unknown.obs1, (unsigned long long)unknown.direct, (unsigned long long)unknown.indirect,
           (unsigned long long)unknown.dispatcher, (unsigned long long)unknown.fallbacks, (unsigned long long)unknown.fb_call,
           unknown.strict_failed);

    if (normal.obs0 != 1u || normal.obs1 != 2u || normal.done != 0x600du || normal.direct != 1u ||
        normal.indirect != 1u || normal.dispatcher != 0u || normal.fallbacks != 0u || normal.strict_failed) {
        fputs("normal scenario failed\n", stderr); fail = 1;
    }
    if (variant.obs0 != 7u || variant.obs1 != 2u || variant.done != 0x600du || variant.indirect != 1u ||
        variant.dispatcher == 0u || variant.fallbacks == 0u || variant.fb_call == 0u || !variant.strict_failed) {
        fputs("variant scenario failed\n", stderr); fail = 1;
    }
    if (variant_diag.obs0 != 7u || variant_diag.obs1 != 2u || variant_diag.fallbacks == 0u || variant_diag.strict_failed) {
        fputs("variant diagnostic scenario failed\n", stderr); fail = 1;
    }
    if (variant.obs0 != variant_i.obs0 || variant.obs1 != variant_i.obs1 || variant.done != variant_i.done ||
        variant.wram_hash != variant_i.wram_hash || variant.pc != variant_i.pc || variant.r0 != variant_i.r0) {
        fputs("variant native state differs from interpreter\n", stderr); fail = 1;
    }
    if (unknown.obs0 != 1u || unknown.obs1 != 9u || unknown.done != 0x600du || unknown.direct != 1u ||
        unknown.indirect != 0u || unknown.dispatcher == 0u || unknown.fallbacks == 0u || unknown.fb_call == 0u ||
        !unknown.strict_failed) {
        fputs("unknown scenario failed\n", stderr); fail = 1;
    }
    if (unknown.obs0 != unknown_i.obs0 || unknown.obs1 != unknown_i.obs1 || unknown.done != unknown_i.done ||
        unknown.wram_hash != unknown_i.wram_hash || unknown.pc != unknown_i.pc || unknown.r0 != unknown_i.r0) {
        fputs("unknown native state differs from interpreter\n", stderr); fail = 1;
    }
    if (!file_has(miss_path, "@06030300")) {
        fprintf(stderr, "%s: no missing row for the variant at 06030300\n", miss_path); fail = 1;
    }
    if (!file_has(miss_path, "@06030500")) {
        fprintf(stderr, "%s: no missing row for the unknown target at 06030500\n", miss_path); fail = 1;
    }
    if (fail) return 1;
    puts("saturn r7: ok");
    return 0;
}
