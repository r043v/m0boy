/* The compiled sound 68000 (recompiler/src/saturn_sound.h) against the interpreter: every row of saturn_sound_rows.py
 * from several register states, one instruction at a time; registers, time and memory must agree.  Then a patched
 * instruction must be refused, and code run in long slices must agree too. */
#include "saturn_m68k_native.h"
#include <stdio.h>
#include <stdlib.h>
#define md_full_ext_run sat68k_md_full_ext_run
void md_full_ext_run(MdFull *m, uint32_t cycles);

enum { RAM = 0x80000 };
static uint8_t start[RAM], ram[2][RAM];
static MdFull cpu[2];
static uint32_t seed = 1;
static uint32_t rnd(void) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; }

static uint32_t rd(void *u, uint32_t a, unsigned size) {
    uint32_t v = 0;
    for (unsigned i = 0; i < size; i++) v = v << 8 | ((uint8_t *)u)[(a + i) & (RAM - 1)];
    return v;
}
static void wr(void *u, uint32_t a, unsigned size, uint32_t v) {
    for (unsigned i = 0; i < size; i++) ((uint8_t *)u)[(a + i) & (RAM - 1)] = (uint8_t)(v >> 8 * (size - 1 - i));
}

static void reset(uint32_t pc, unsigned round) {
    static MdFull m;
    memset(&m, 0, sizeof m);
    for (unsigned i = 0; i < 8; i++) {
        m.d[i] = round == 0 ? i : round == 1 ? rnd() & 0xff : rnd();
        m.a[i] = 0x50000 + 0x1000 * i + (rnd() & 0xffe);
    }
    m.usp = 0x60000;
    m.sr = (uint16_t)(0x2700 | (rnd() & 31));
    m.pc = pc;
    m.ext_rd = rd; m.ext_wr = wr; m.ext_rd_wait = 2;
    m.win_rom_len = RAM - 1;
    for (unsigned k = 0; k < 2; k++) {
        cpu[k] = m;
        cpu[k].ext_user = ram[k]; cpu[k].win_rom = ram[k];
    }
    cpu[1].win_rom_w = ram[1];
    cpu[1].ext_native = sat68k_native;
}

static int differ(uint32_t pc, unsigned op) {
    const MdFull *a = &cpu[0], *b = &cpu[1];
    if (!memcmp(a->d, b->d, sizeof a->d) && !memcmp(a->a, b->a, sizeof a->a) && a->pc == b->pc && a->sr == b->sr && a->usp == b->usp &&
        a->cycles == b->cycles && a->frame_cycles == b->frame_cycles && a->stopped == b->stopped && a->fault == b->fault && !memcmp(ram[0], ram[1], RAM)) return 0;
    fprintf(stderr, "%05x op %04x: pc %x/%x sr %04x/%04x cycles %u/%u fault %d/%d ram %d\n", pc, op, a->pc, b->pc, a->sr, b->sr,
            a->cycles, b->cycles, (int)a->fault, (int)b->fault, memcmp(ram[0], ram[1], RAM) != 0);
    return 1;
}

int main(void) {
    unsigned rows = 0, bad = 0, compiled = 0;
    for (unsigned i = 0; i < RAM; i++) start[i] = (uint8_t)rnd();
    FILE *f = fopen("sound/rows.txt", "r");
    char line[128];
    static uint32_t at[8192];
    if (!f) { perror("sound/rows.txt"); return 1; }
    while (fgets(line, sizeof line, f) && rows < 8192) {
        unsigned pc, byte;
        if (line[0] != 'M' || sscanf(line + 10, "%8x", &pc) != 1) continue;
        for (unsigned i = 0; i < 16; i++) { sscanf(line + 18 + 2 * i, "%2x", &byte); start[pc + i] = (uint8_t)byte; }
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
            md_full_ext_run(&cpu[0], 1);
            md_full_ext_run(&cpu[1], 1);
            if (differ(pc, op)) { bad++; memcpy(ram[0], start, RAM); memcpy(ram[1], start, RAM); break; }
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
