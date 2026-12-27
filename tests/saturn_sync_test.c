/* Saturn R3: line-effect IRQ order under SATURN_NATIVE_SYNC and an explicit countdown loop. */
#include "saturn_port.h"
#include "saturn_devices.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAIN_PC 0x06030000u
#define DELAY_PC 0x06030200u
#define HBLANK_PC 0x06031000u
#define VBLANK_PC 0x06031040u
#define BUFFER_H 0x06050000u
#define BUFFER_V 0x06050004u
#define STOP_PC 0x06040000u
#define WRAM16(addr) (s->state.wram[SATURN_WRAM_SIZE + ((addr) - SATURN_WRAM_H)])

static uint8_t rom[0x80000];

static void put16(Saturn *s, uint32_t addr, uint16_t value) {
    s->state.wram[SATURN_WRAM_SIZE + (addr - SATURN_WRAM_H)] = (uint8_t)(value >> 8);
    s->state.wram[SATURN_WRAM_SIZE + (addr - SATURN_WRAM_H) + 1] = (uint8_t)value;
}

static void put32(Saturn *s, uint32_t addr, uint32_t value) {
    put16(s, addr, (uint16_t)(value >> 16));
    put16(s, addr + 2, (uint16_t)value);
}

static uint32_t get32(Saturn *s, uint32_t addr) {
    uint32_t value = 0;
    for (unsigned i = 0; i < 4; i++)
        value = value << 8 | s->state.wram[SATURN_WRAM_SIZE + (addr + i - SATURN_WRAM_H)];
    return value;
}

static void load_pilot(Saturn *s, int scene) {
    for (uint32_t id = 0; id < port_region_count; id++) {
        const PortRegion *r = &port_regions[id];
        const uint8_t *bytes = port_bytes + r->bytes;
        for (uint32_t k = 0; k < r->ranges; k++) {
            const PortRange *rg = &port_ranges[r->range + k];
            for (uint32_t i = 0; i < rg->bytes; i++) {
                uint32_t at = rg->pc + i;
                if (at >= MAIN_PC && at < MAIN_PC + 0x40)
                    s->state.wram[SATURN_WRAM_SIZE + (at - SATURN_WRAM_H)] = bytes[i];
                if (scene && at >= HBLANK_PC && at < VBLANK_PC + 0x40)
                    s->state.wram[SATURN_WRAM_SIZE + (at - SATURN_WRAM_H)] = bytes[i];
                if (at >= DELAY_PC && at < DELAY_PC + 0x40)
                    s->state.wram[SATURN_WRAM_SIZE + (at - SATURN_WRAM_H)] = bytes[i];
            }
            bytes += rg->bytes;
        }
    }
    if (scene) {
        put32(s, MAIN_PC + 0x10, 0x05F80004u);   // TVSTAT
        put32(s, HBLANK_PC + 0x10, BUFFER_H);
        put32(s, VBLANK_PC + 0x10, BUFFER_V);
        put32(s, 0x06000100u, VBLANK_PC);         // VBlank-IN, vector 0x40
        put32(s, 0x06000108u, HBLANK_PC);         // HBlank-IN, vector 0x42
    }
}

static int test_scene(void) {
    Saturn *s = calloc(1, sizeof *s);
    if (!s) return 1;
    s->bios = rom; s->bios_size = sizeof rom;
    saturn_reset(s, MAIN_PC, 0x06080000u);
    s->state.scu[0xa0] = 0; s->state.scu[0xa1] = 0; s->state.scu[0xa2] = 0xbf; s->state.scu[0xa3] = 0xfa;
    // IMS: keep every source masked except VBlank-IN (0) and HBlank-IN (2); VBlank-OUT is masked.
    load_pilot(s, 1);
    saturn_port_test_reset(s);
    saturn_select(s, 0);
    SaturnCpu *c = &s->sh->cpu;
    c->pc = MAIN_PC; c->vbr = 0x06000000u; c->sr = 0;   // interrupt mask 0: all SCU sources allowed
    c->r[15] = 0x06080000u;
    const uint32_t ran = saturn_run(s, 0xffffffffu, 1);
    const uint32_t total = s->state.irqlog_total[0];
    const uint32_t hb = get32(s, BUFFER_H), vb = get32(s, BUFFER_V);
    const unsigned line = saturn_line_cycles(s);
    uint32_t last_clock = 0;
    unsigned hb_log = 0, vb_log = 0, bad = 0, wrong_order = 0;
    printf("sync scene: steps=%u frame=%llu irq_total=%u hblank_handler=%u vblank_handler=%u line_cycles=%u pc=%08x stop=%d\n",
           ran, (unsigned long long)s->state.frame, total, hb, vb, line, c->pc, c->stop);
    unsigned hb_before_vb = 0;
    for (uint32_t k = 0; k < total && k < 256u; k++) {
        const uint8_t *e = s->state.irqlog[0][k & 255u];
        if (e[10] == 2 && !vb_log) hb_before_vb++;
        if (k < 4u || k + 4u >= total)
            printf("  irq[%u] clock=%u vec=%x src=%u lvl=%u\n", k,
                   (uint32_t)e[0] | (uint32_t)e[1] << 8 | (uint32_t)e[2] << 16 | (uint32_t)e[3] << 24,
                   e[8] | e[9] << 8, e[10], e[12]);
        const unsigned source = e[10], vector = (unsigned)e[8] | (unsigned)e[9] << 8;
        if (source == 2 && vector == 0x42) hb_log++;
        else if (source == 0 && vector == 0x40) vb_log++;
        else bad++;
    }
    printf("sync scene order: hblank_before_vblank=%u\n", hb_before_vb);
    for (uint32_t k = 0; k < total && k < 256u; k++) {
        const uint8_t *e = s->state.irqlog[0][k & 255u];
        const uint32_t clock = (uint32_t)e[0] | (uint32_t)e[1] << 8 | (uint32_t)e[2] << 16 | (uint32_t)e[3] << 24;
        const unsigned vector = (unsigned)e[8] | (unsigned)e[9] << 8;
        const unsigned source = e[10];
        if (clock < last_clock) wrong_order = 1;
        last_clock = clock;
        (void)vector;
    }
    if (total == 0 || hb == 0 || vb == 0 || hb_log != hb || vb_log != vb || bad || wrong_order) {
        fprintf(stderr, "scene check failed: total=%u hb=%u vb=%u log=%u/%u bad=%u order=%u\n",
                total, hb, vb, hb_log, vb_log, bad, wrong_order);
        free(s);
        return 1;
    }
    // HBlank handler runs once per visible line; the VBlank-IN follows the last visible line.
    if (hb != 224 || vb != 1 || hb_before_vb != hb) {
        fprintf(stderr, "scene counts: hb=%u vb=%u before_vblank=%u\n", hb, vb, hb_before_vb);
        free(s);
        return 1;
    }
    free(s);
    return 0;
}

static Saturn *run_delay(int interpreted, unsigned *calls) {
    Saturn *s = calloc(1, sizeof *s);
    if (!s) abort();
    s->bios = rom; s->bios_size = sizeof rom;
    saturn_reset(s, DELAY_PC, 0x06080000u);
    load_pilot(s, 0);
    saturn_port_test_reset(s);
    saturn_select(s, 0);
    SaturnCpu *c = &s->sh->cpu;
    c->pc = DELAY_PC; c->pr = STOP_PC; c->sr = 0xf0; c->r[15] = 0x06080000u;
    unsigned n = 0;
    while (c->pc != STOP_PC && c->stop == SATURN_RUNNING && n < 100000) {
        saturn_port_test_step(s, interpreted);
        n++;
    }
    *calls = n;
    return s;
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

static int test_delay(const char *code_path, const char *waits_path) {
    int fail = check_file(code_path, "P_DELAY(r1,");
    fail |= check_file(waits_path, "delay 6030202-");
    unsigned native_calls = 0, interp_calls = 0;
    Saturn *na = run_delay(0, &native_calls), *ni = run_delay(1, &interp_calls);
    const SaturnCpu *x = &na->sh->cpu, *y = &ni->sh->cpu;
    printf("sync delay: native calls=%u r1=%u, interp calls=%u r1=%u\n", native_calls, x->r[1], interp_calls, y->r[1]);
    if (x->pc != STOP_PC || y->pc != STOP_PC || x->r[1] != 0 || y->r[1] != 0 || x->sr != y->sr ||
        memcmp(x->r, y->r, sizeof x->r)) {
        fprintf(stderr, "delay state diverged: native pc=%08x r1=%u sr=%x, interp pc=%08x r1=%u sr=%x\n",
                x->pc, x->r[1], x->sr, y->pc, y->r[1], y->sr);
        fail = 1;
    }
    if (native_calls >= interp_calls) {
        fprintf(stderr, "delay was not batched: native=%u interp=%u\n", native_calls, interp_calls);
        fail = 1;
    }
    free(na); free(ni);
    return fail;
}

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    int fail = test_scene();
    fail |= test_delay(argv[1], argv[2]);
    if (fail) return 1;
    puts("saturn sync: ok");
    return 0;
}
