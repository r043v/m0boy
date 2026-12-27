/* The compiled sound 68000 (recompiler/src/saturn_sound.h) against the interpreter: every row of saturn_sound_rows.py
 * from several register states, one instruction at a time; registers, time and memory must agree.  Then a patched
 * instruction must be refused. */
#include "saturn_m68k_native.h"
#include "m68k_interp.h"
#include <stdio.h>
#include <stdlib.h>

enum { RAM = 0x80000 };
static uint8_t start[RAM];
static Saturn machine[2];   /* only their sound RAM */
static M68kCpu cpu[2];
static uint32_t seed = 1;
static uint32_t rnd(void) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; }

/* When and where the program left plain memory. */
static uint64_t accesses;
static void left(const M68kCpu *m, uint32_t a, unsigned size, uint32_t v) {
    accesses = (accesses ^ a ^ (uint64_t)v << 24 ^ (uint64_t)size << 56) * 0x9e3779b97f4a7c15u;
    accesses = (accesses ^ accesses >> 29 ^ m->cycles) * 0xbf58476d1ce4e5b9u;
}

/* What the window leaves is mirrored sound RAM here, and an SCSP register ends the slice as it does in saturn_m68k.c. */
uint32_t sat68k_bus_read(M68kCpu *m, uint32_t a, unsigned size) {
    uint32_t v = 0;
    for (unsigned i = 0; i < size; i++) v = v << 8 | sat68k_ram(m)[(a + i) & (RAM - 1)];
    left(m, a, size, v);
    return v;
}
void sat68k_bus_write(M68kCpu *m, uint32_t a, unsigned size, uint32_t v) {
    left(m, a, size, ~v);
    if (a >= 0x100000u) m->slice_limit = 0;
    for (unsigned i = 0; i < size; i++) sat68k_ram(m)[(a + i) & (RAM - 1)] = (uint8_t)(v >> 8 * (size - 1 - i));
}

static void reset(uint32_t pc, unsigned round) {
    static M68kCpu m;
    memset(&m, 0, sizeof m);
    for (unsigned i = 0; i < 8; i++) {
        m.d[i] = round == 0 ? i : round == 1 ? rnd() & 0xff : rnd();
        m.a[i] = 0x50000 + 0x1000 * i + (rnd() & 0xffe);
    }
    m.usp = 0x60000;
    m.sr = (uint16_t)(0x2700 | (rnd() & 31));
    m.pc = pc;
    m.slice_limit = 1;
    for (unsigned k = 0; k < 2; k++) {
        cpu[k] = m;
        cpu[k].user = &machine[k];
    }
}

static int differ(uint32_t pc, unsigned op) {
    const uint8_t *const ram[2] = {machine[0].state.sound, machine[1].state.sound};
    const M68kCpu *a = &cpu[0], *b = &cpu[1];
    if (!memcmp(a->d, b->d, sizeof a->d) && !memcmp(a->a, b->a, sizeof a->a) && a->pc == b->pc && a->sr == b->sr && a->usp == b->usp &&
        a->cycles == b->cycles && a->frame_cycles == b->frame_cycles && a->stopped == b->stopped && a->fault == b->fault && !memcmp(ram[0], ram[1], RAM)) return 0;
    fprintf(stderr, "%05x op %04x: pc %x/%x sr %04x/%04x cycles %u/%u fault %d/%d ram %d\n", pc, op, a->pc, b->pc, a->sr, b->sr,
            a->cycles, b->cycles, (int)a->fault, (int)b->fault, memcmp(ram[0], ram[1], RAM) != 0);
    return 1;
}

int main(void) {
    uint8_t *const ram[2] = {machine[0].state.sound, machine[1].state.sound};
    unsigned rows = 0, bad = 0, compiled = 0;
    for (unsigned i = 0; i < RAM; i++) start[i] = (uint8_t)rnd();
    FILE *f = fopen("sound/rows.txt", "r");
    char line[128];
    static uint32_t at[8192];
    if (!f) { perror("sound/rows.txt"); return 1; }
    while (fgets(line, sizeof line, f) && rows < 8192) {
        unsigned pc;
        unsigned long long code[2];   /* deepeel v1: @address, then the 16 bytes in two ~ tokens */
        if (sscanf(line, "%*x %*x %*x %*u @%x ~%llx ~%llx", &pc, &code[0], &code[1]) != 3 || pc > RAM - 16) continue;
        for (unsigned i = 0; i < 16; i++) start[pc + i] = (uint8_t)(code[i / 8] >> (8u * (7u - i % 8)));
        at[rows++] = pc;
    }
    fclose(f);
    memcpy(ram[0], start, RAM); memcpy(ram[1], start, RAM);
    for (unsigned r = 0; r < rows; r++) {
        const uint32_t pc = at[r];
        const unsigned op = start[pc] << 8 | start[pc + 1];
        compiled += sat68k_holds(pc, start + pc);
        for (unsigned round = 0; round < 8; round++) {
            reset(pc, round);
            accesses = 0;
            m68k_step_interp(&cpu[0]);
            const uint64_t interpreted = accesses;
            accesses = 0;
            if (!sat68k_native(&cpu[1])) m68k_step_interp(&cpu[1]);
            if (interpreted != accesses) fprintf(stderr, "%05x op %04x: other bus accesses\n", pc, op);
            if (differ(pc, op) || interpreted != accesses) { bad++; memcpy(ram[0], start, RAM); memcpy(ram[1], start, RAM); break; }
        }
        if (!sat68k_holds(pc, start + pc)) continue;
        /* another word there: neither held nor run */
        ram[1][pc] ^= 0x40;
        reset(pc, 2);
        if (sat68k_holds(pc, ram[1] + pc) || sat68k_native(&cpu[1]) || cpu[1].pc != pc || cpu[1].cycles) { fprintf(stderr, "%05x op %04x: patched, yet run\n", pc, op); bad++; }
        ram[1][pc] ^= 0x40;
        /* the stores of the rounds must not reach the rows */
        if (memcmp(ram[0] + 0x1000, start + 0x1000, 0x3f000)) { memcpy(ram[0], start, RAM); memcpy(ram[1], start, RAM); }
    }
    printf("%u instructions, %u compiled, %u wrong\n", rows, compiled, bad);
    return bad || compiled < 3700;   /* the other rows are not 68000 instructions */
}
