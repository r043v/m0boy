/* Saturn R2: wait-loop inventory and generated code against the interpreter on pilot functions. */
#include "saturn_port.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BASE 0x06020000u
#define STRIDE 0x40u
#define END_PC 0x06020400u
enum { F_VBLANK, F_HBLANK, F_TIMER, F_DRAWING, F_DMA, F_CD, F_SOUND, F_SHARED, F_AMBIGUOUS, F_COMPUTE,
       F_SCU_VBLANK, F_SCU_HBLANK, F_COUNT };
static const char *const WAIT_KINDS[F_COUNT] = {
    "vblank", "hblank", "timer", "drawing", "dma", "cd", "sound", "shared", "ambiguous", "", "vblank", "hblank"
};
static const uint32_t WAIT_ADDRS[8] = {
    0x05F80004u, 0x05F80004u, 0xFFFFFE12u, 0x05D00004u,
    0x05FE007Cu, 0x05890008u, 0x05B0042Cu, 0x06030000u
};
static uint8_t rom[0x80000];

static void put16(Saturn *s, uint32_t addr, uint16_t value) {
    s->state.wram[SATURN_WRAM_SIZE + (addr - SATURN_WRAM_H)] = (uint8_t)(value >> 8);
    s->state.wram[SATURN_WRAM_SIZE + (addr - SATURN_WRAM_H) + 1] = (uint8_t)value;
}

static void put32(Saturn *s, uint32_t addr, uint32_t value) {
    put16(s, addr, (uint16_t)(value >> 16));
    put16(s, addr + 2, (uint16_t)value);
}

static void load_pilot(Saturn *s) {
    for (uint32_t id = 0; id < port_region_count; id++) {
        const PortRegion *r = &port_regions[id];
        const uint8_t *bytes = port_bytes + r->bytes;
        for (uint32_t k = 0; k < r->ranges; k++) {
            const PortRange *rg = &port_ranges[r->range + k];
            for (uint32_t i = 0; i < rg->bytes; i++) {
                uint32_t at = rg->pc + i;
                if (at >= BASE && at < BASE + F_COUNT * STRIDE)
                    s->state.wram[SATURN_WRAM_SIZE + (at - SATURN_WRAM_H)] = bytes[i];
            }
            bytes += rg->bytes;
        }
    }
    for (unsigned i = 0; i < 8; i++) put32(s, BASE + i * STRIDE + 16, WAIT_ADDRS[i]);
    put16(s, 0x06030000u, 1);   // shared flag: loop exits on the first read
}

static Saturn *run(uint32_t pc, int side, int interpreted) {
    Saturn *s = calloc(1, sizeof *s);
    if (!s) abort();
    s->bios = rom; s->bios_size = sizeof rom;
    saturn_select(s, side);
    load_pilot(s);
    saturn_port_test_reset(s);
    saturn_select(s, side);
    SaturnCpu *c = &s->sh->cpu;
    c->pc = pc; c->pr = END_PC; c->sr = 0xf0;
    c->r[15] = 0x06080000u;
    for (unsigned i = 0; i < 10000 && c->pc != END_PC && c->stop == SATURN_RUNNING; i++)
        saturn_port_test_step(s, interpreted);
    return s;
}

static int same_state(const Saturn *a, const Saturn *b, int side) {
    const SaturnCpu *x = &a->state.sh2[side].cpu, *y = &b->state.sh2[side].cpu;
    if (memcmp(x->r, y->r, sizeof x->r) || x->pc != y->pc || x->pr != y->pr || x->sr != y->sr ||
        x->gbr != y->gbr || x->vbr != y->vbr || x->mach != y->mach || x->macl != y->macl ||
        x->stop != y->stop)
        return 0;
    return !memcmp(a->state.wram, b->state.wram, sizeof a->state.wram);
}

static int check_inventory(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) { perror(path); return 1; }
    char line[512];
    int seen[F_COUNT] = {0};
    while (fgets(line, sizeof line, f)) {
        unsigned long long pc = 0;
        char kind[32] = {0};
        if (sscanf(line, "block %llx-%*x kind=%31s", &pc, kind) == 2 ||
            sscanf(line, "loop %llx-%*x kind=%31s", &pc, kind) == 2 ||
            sscanf(line, "unrecognised %llx-%*x kind=%31s", &pc, kind) == 2) {
            for (unsigned i = 0; i < F_COUNT; i++) {
                uint32_t header = BASE + i * STRIDE + (i == F_COMPUTE ? 4 : (i == F_AMBIGUOUS ? 0 : 2));
                if (pc == header) {
                    if (i == F_COMPUTE) {
                        fprintf(stderr, "compute loop listed as %s\n", line);
                        fclose(f);
                        return 1;
                    }
                    if (strcmp(kind, WAIT_KINDS[i])) {
                        fprintf(stderr, "%s: kind %s expected %s\n", line, kind, WAIT_KINDS[i]);
                        fclose(f);
                        return 1;
                    }
                    seen[i] = 1;
                }
            }
        }
    }
    fclose(f);
    for (unsigned i = 0; i < F_COUNT; i++)
        if (i != F_COMPUTE && !seen[i]) { fprintf(stderr, "missing pilot wait %s in %s\n", WAIT_KINDS[i], path); return 1; }
    return 0;
}

static int check_code(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) { perror(path); return 1; }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *text = malloc((size_t)size + 1);
    if (!text || fread(text, 1, (size_t)size, f) != (size_t)size) { fclose(f); free(text); return 1; }
    fclose(f); text[size] = 0;
    int fail = 0;
    for (unsigned i = 0; i < F_AMBIGUOUS + 1; i++) {
        char marker[64];
        snprintf(marker, sizeof marker, "/* %s */", WAIT_KINDS[i]);
        if (!strstr(text, marker)) { fprintf(stderr, "generated code lacks %s\n", marker); fail = 1; }
    }
    if (!strstr(text, "P_IDLE(") && !strstr(text, "P_WAIT(")) {
        fputs("generated code has no wait call\n", stderr); fail = 1;
    }
    free(text);
    return fail;
}

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    int fail = check_inventory(argv[1]) | check_code(argv[2]);
    for (int side = 0; side < 2; side++) {
        // Shared-flag wait pilot: loop exit, read value and the MOV #0x5a side effect.
        uint32_t wait_pc = BASE + F_SHARED * STRIDE;
        Saturn *na = run(wait_pc, side, 0), *ni = run(wait_pc, side, 1);
        if (!na || !ni || !same_state(na, ni, side) ||
            na->state.sh2[side].cpu.pc != END_PC ||
            na->state.sh2[side].cpu.r[0] != 1 ||
            na->state.sh2[side].cpu.r[1] != 0x06030000u ||
            na->state.sh2[side].cpu.r[2] != 0x5a ||
            (na->state.sh2[side].cpu.sr & 1u)) {   // TST #1 on 1 leaves T=0; BT falls through
            fprintf(stderr, "wait pilot cpu %d diverged: native pc=%08x r0=%08x r1=%08x r2=%08x sr=%x, interp pc=%08x r0=%08x r1=%08x r2=%08x sr=%x\n",
                    side, na->state.sh2[side].cpu.pc, na->state.sh2[side].cpu.r[0], na->state.sh2[side].cpu.r[1],
                    na->state.sh2[side].cpu.r[2], na->state.sh2[side].cpu.sr,
                    ni->state.sh2[side].cpu.pc, ni->state.sh2[side].cpu.r[0], ni->state.sh2[side].cpu.r[1],
                    ni->state.sh2[side].cpu.r[2], ni->state.sh2[side].cpu.sr);
            fail = 1;
        }
        free(na); free(ni);

        // Computation loop stays intact: sum 5+4+3+2+1 in R2, no wait skip.
        uint32_t comp_pc = BASE + F_COMPUTE * STRIDE;
        Saturn *ca = run(comp_pc, side, 0), *ci = run(comp_pc, side, 1);
        if (!ca || !ci || !same_state(ca, ci, side) ||
            ca->state.sh2[side].cpu.pc != END_PC ||
            ca->state.sh2[side].cpu.r[1] != 0 ||
            ca->state.sh2[side].cpu.r[2] != 15 ||
            !(ca->state.sh2[side].cpu.sr & 1u)) {
            fprintf(stderr, "compute pilot cpu %d diverged: native pc=%08x r1=%08x r2=%08x sr=%x, interp pc=%08x r1=%08x r2=%08x sr=%x\n",
                    side, ca->state.sh2[side].cpu.pc, ca->state.sh2[side].cpu.r[1], ca->state.sh2[side].cpu.r[2],
                    ca->state.sh2[side].cpu.sr, ci->state.sh2[side].cpu.pc, ci->state.sh2[side].cpu.r[1],
                    ci->state.sh2[side].cpu.r[2], ci->state.sh2[side].cpu.sr);
            fail = 1;
        }
        free(ca); free(ci);
    }
    if (fail) return 1;
    puts("saturn waits: ok");
    return 0;
}
