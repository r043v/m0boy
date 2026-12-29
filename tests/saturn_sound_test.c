/* The compiled sound 68000 (recompiler/src/saturn_sound.h) against the interpreter: every row of saturn_sound_rows.py
 * from several register states, supervisor and user, one instruction at a time and in longer slices; registers, time
 * and memory must agree.  Then a patched
 * instruction must be refused, whether its opcode or an extension word changed, and two versions of a program that
 * differ in an extension word must each run their own code, a third one none. */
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
    /* odd rounds in user mode: the privileged forms take their exception */
    m.sr = (uint16_t)((round & 1u ? 0x0700 : 0x2700) | (rnd() & 31));
    m.pc = pc;
    m.slice_limit = round < 8u ? 1u : round < 10u ? 40u : 200u;
    for (unsigned k = 0; k < 2; k++) {
        cpu[k] = m;
        cpu[k].user = &machine[k];
    }
}

/* Instructions start until the slice's end, compiled ones where there are some. */
static void run(unsigned k) {
    M68kCpu *m = &cpu[k];
    do {
        if (!k || !sat68k_native(m)) m68k_step_interp(m);
        m->branch_at = 0;
    } while (m->frame_cycles < m->slice_limit && !m->stopped && !m->fault);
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
    unsigned rows = 0, bad = 0, compiled = 0, extensions = 0, versions = 0;
    static struct { uint32_t pc; uint8_t code[16]; } alt[8];
    for (unsigned i = 0; i < RAM; i++) start[i] = (uint8_t)rnd();
    FILE *f = fopen("sound/rows.txt", "r");
    char line[128];
    static uint32_t at[8192];
    if (!f) { perror("sound/rows.txt"); return 1; }
    while (fgets(line, sizeof line, f) && rows < 8192) {
        unsigned pc, hits;
        unsigned long long code[2];   /* deepeel v1: @address, then the 16 bytes in two ~ tokens */
        if (sscanf(line, "%*x %*x %*x %u @%x ~%llx ~%llx", &hits, &pc, &code[0], &code[1]) != 4 || pc > RAM - 16) continue;
        if (hits == 2) {
            if (versions == 8) continue;
            alt[versions].pc = pc;
            for (unsigned i = 0; i < 16; i++) alt[versions].code[i] = (uint8_t)(code[i / 8] >> (8u * (7u - i % 8)));
            versions++;
            continue;
        }
        for (unsigned i = 0; i < 16; i++) start[pc + i] = (uint8_t)(code[i / 8] >> (8u * (7u - i % 8)));
        at[rows++] = pc;
    }
    fclose(f);
    memcpy(ram[0], start, RAM); memcpy(ram[1], start, RAM);
    for (unsigned r = 0; r < rows; r++) {
        const uint32_t pc = at[r];
        const unsigned op = start[pc] << 8 | start[pc + 1];
        compiled += sat68k_holds(pc, start + pc);
        for (unsigned round = 0; round < 12; round++) {
            reset(pc, round);
            accesses = 0;
            run(0);
            const uint64_t interpreted = accesses;
            accesses = 0;
            run(1);
            if (interpreted != accesses) fprintf(stderr, "%05x op %04x: other bus accesses\n", pc, op);
            if (differ(pc, op) || interpreted != accesses) { bad++; memcpy(ram[0], start, RAM); memcpy(ram[1], start, RAM); break; }
        }
        if (!sat68k_holds(pc, start + pc)) continue;
        /* another word there: neither held nor run */
        ram[1][pc] ^= 0x40;
        reset(pc, 2);
        if (sat68k_holds(pc, ram[1] + pc) || sat68k_native(&cpu[1]) || cpu[1].pc != pc || cpu[1].cycles) { fprintf(stderr, "%05x op %04x: patched, yet run\n", pc, op); bad++; }
        ram[1][pc] ^= 0x40;
        /* one extension word alone changed, then the program restored: refused, then run again.  The length is what
         * the interpreter advanced by, for the instructions that do not jump. */
        reset(pc, 2);
        m68k_step_interp(&cpu[0]);
        const uint32_t length = cpu[0].pc - pc;
        if (length >= 4 && length <= 10 && !(length & 1) && (op >> 12) != 6 && (op & 0xff00u) != 0x4e00u && (op & 0xf0f8u) != 0x50c8u) {
            memcpy(ram[0], start, RAM); memcpy(ram[1], start, RAM);
            ram[1][pc + length - 1] ^= 0x40;
            reset(pc, 2);
            if (sat68k_holds(pc, ram[1] + pc) || sat68k_native(&cpu[1]) || cpu[1].pc != pc || cpu[1].cycles) {
                fprintf(stderr, "%05x op %04x: extension patched, yet run\n", pc, op);
                bad++;
            }
            ram[1][pc + length - 1] ^= 0x40;
            if (!sat68k_holds(pc, ram[1] + pc)) { fprintf(stderr, "%05x op %04x: restored, not held\n", pc, op); bad++; }
            extensions++;
        }
        memcpy(ram[0], start, RAM); memcpy(ram[1], start, RAM);
        /* the stores of the rounds must not reach the rows */
        if (memcmp(ram[0] + 0x1000, start + 0x1000, 0x3f000)) { memcpy(ram[0], start, RAM); memcpy(ram[1], start, RAM); }
    }
    /* the two versions of one address: each runs as the interpreter does; a third runs nothing */
    for (unsigned v = 0; v < versions; v++) {
        const uint32_t pc = alt[v].pc;
        memcpy(ram[0], start, RAM); memcpy(ram[1], start, RAM);
        memcpy(ram[0] + pc, alt[v].code, 16); memcpy(ram[1] + pc, alt[v].code, 16);
        reset(pc, 1);
        m68k_step_interp(&cpu[0]);
        if (!sat68k_holds(pc, ram[1] + pc) || !sat68k_native(&cpu[1]) || differ(pc, pc)) { fprintf(stderr, "%05x version %u: not run as interpreted\n", pc, v); bad++; }
        ram[1][pc + 3] ^= 0x01;   /* a third immediate, in no profile */
        reset(pc, 1);
        if (sat68k_holds(pc, ram[1] + pc) || sat68k_native(&cpu[1]) || cpu[1].pc != pc || cpu[1].cycles || cpu[1].d[0] != cpu[0].d[0]) {
            fprintf(stderr, "%05x version %u: unknown version run\n", pc, v);
            bad++;
        }
    }
    printf("%u instructions, %u compiled, %u extension words patched, %u versions, %u wrong\n", rows, compiled, extensions, versions, bad);
    return bad || compiled < 3700 || extensions < 500 || versions != 4;   /* the other rows are not 68000 instructions */
}
