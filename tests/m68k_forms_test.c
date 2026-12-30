/* The compiled 68000 against the interpreter on a machine that runs from ROM (FORMS_NEOGEO, else the Mega Drive):
 * every row of tests/m68k_forms.py from several register states, one instruction at a time and in longer slices.
 * Registers, time, memory and every access outside plain memory (address, value, clock) must agree.
 * The sound CPU of the Saturn, whose program is in RAM, has saturn_sound_test.c. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef FORMS_NEOGEO
#include "neogeo_native.h"
#define RAM_AT 0x100000u
#define NAME "Neo Geo"
#else
#include "md_m68k.h"
#define RAM_AT 0xff0000u
#define NAME "Mega Drive"
const uint8_t *md_rom;
uint32_t md_rom_size;
#endif
#include "m68k_interp.h"

enum { ROM = 0x80000, RAM = 0x10000 };
static uint8_t rom[ROM], start[RAM];
static uint32_t seed = 1;
static uint32_t rnd(void) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; }

/* What is not plain memory: reads return a function of the address, writes at an address with bit 4 set end the slice,
 * as a device register does.  All of it is hashed with the time. */
static uint64_t accesses;
static uint32_t outside(M68kMachine *m, uint32_t a, unsigned size, uint32_t v, int write) {
    a &= 0xffffffu;
    if (!write)
        for (unsigned i = v = 0; i < size; i++) v = v << 8 | (a + i < ROM ? rom[a + i] : ((a + i) * 167u >> 3 & 0xffu));
#ifdef FORMS_NEOGEO
    const uint32_t at = m->insn_cycles;
#else
    const uint32_t at = m->frame_cycles;
#endif
    accesses = (accesses ^ a ^ (uint64_t)v << 24 ^ (uint64_t)size << 56 ^ (uint64_t)write << 60) * 0x9e3779b97f4a7c15u;
    accesses = (accesses ^ accesses >> 29 ^ at) * 0xbf58476d1ce4e5b9u;
    if (write && (a & 16u)) m->slice_limit = 0;
    return v;
}
#ifdef FORMS_NEOGEO
static NgMain machine[2];
#define CPU(k) (&machine[k].cpu)
static uint8_t ram_of[2][RAM];
#define RAM_OF(k) ram_of[k]
uint32_t ng68k_bus_read(M68kMachine *m, uint32_t a, unsigned size) { return outside(m, a, size, 0, 0); }
void ng68k_bus_write(M68kMachine *m, uint32_t a, unsigned size, uint32_t v) { outside(m, a, size, v, 1); }
static int native(M68kMachine *m) { return ng68k_native(m); }
#else
static MdFull machine[2];
#define CPU(k) (&machine[k])
#define RAM_OF(k) machine[k].ram
uint8_t md_full_read8(MdFull *m, uint32_t a) { return (uint8_t)outside(m, a, 1, 0, 0); }
uint16_t md_full_read16(MdFull *m, uint32_t a) { return (uint16_t)outside(m, a, 2, 0, 0); }
uint32_t md_full_read32(MdFull *m, uint32_t a) { const uint32_t high = md_full_read16(m, a); return high << 16 | md_full_read16(m, a + 2u); }
void md_full_write8(MdFull *m, uint32_t a, uint8_t v) { outside(m, a, 1, v, 1); }
void md_full_write16(MdFull *m, uint32_t a, uint16_t v) { outside(m, a, 2, v, 1); }
void md_full_write32(MdFull *m, uint32_t a, uint32_t v) { md_full_write16(m, a, (uint16_t)(v >> 16)); md_full_write16(m, a + 2u, (uint16_t)v); }
/* falls back to the interpreter by itself */
static int native(M68kMachine *m) { md_full_step_native(m); return 1; }
#endif

static void set(unsigned k, uint32_t pc, uint32_t limit, const uint32_t *r, uint16_t sr) {
    M68kMachine *m = CPU(k);
    memset(&machine[k], 0, sizeof machine[k]);
    memcpy(m->d, r, sizeof m->d);
    memcpy(m->a, r + 8, sizeof m->a);
    m->usp = RAM_AT + 0xe000u;
    m->sr = sr;
    m->pc = pc;
    m->slice_limit = limit;
#ifdef FORMS_NEOGEO
    machine[k].ram = ram_of[k];
    machine[k].rom = rom;
    machine[k].ram_page = RAM_AT >> 20;
    machine[k].rom_len = ROM - 0x80u - 1u;
#endif
    memcpy(RAM_OF(k), start, RAM);
}

/* The interpreter has no slices of its own: instructions start until the limit. */
static uint64_t run(unsigned k, int compiled) {
    M68kMachine *m = CPU(k);
    accesses = 0;
    do {
#ifdef FORMS_NEOGEO
        m->insn_cycles = m->cycles;
#endif
        if (!compiled || !native(m)) m68k_step_interp(m);
        m->branch_at = 0;
    } while (m->frame_cycles < m->slice_limit && !m->stopped && !m->fault);
    return accesses;
}

static uint64_t state_fingerprint(const M68kMachine *m, const uint8_t *ram) {
    uint64_t h = 14695981039346656037ull;
    const uint8_t *p = (const uint8_t *)m->d, *q = (const uint8_t *)m->a;
    for (size_t i = 0; i < sizeof m->d; i++) h = (h ^ p[i]) * 1099511628211ull;
    for (size_t i = 0; i < sizeof m->a; i++) h = (h ^ q[i]) * 1099511628211ull;
    const uint32_t tail[] = {m->pc, m->sr, m->usp, m->cycles, m->frame_cycles,
                             m->stopped, m->fault
#ifdef FORMS_NEOGEO
                             , m->insn_cycles
#endif
    };
    for (size_t i = 0; i < sizeof tail / sizeof tail[0]; i++)
        for (unsigned k = 0; k < 4; k++) h = (h ^ ((tail[i] >> (8 * k)) & 0xffu)) * 1099511628211ull;
    for (size_t i = 0; i < RAM; i++) h = (h ^ ram[i]) * 1099511628211ull;
    return h;
}

int main(int argc, char **argv) {
    static uint32_t at[65536];
    unsigned rows = 0, bad = 0, runs = 0;
    FILE *f = argc == 3 ? fopen(argv[1], "rb") : NULL;
    if (!f || fread(rom, 1, ROM, f) != ROM) { fprintf(stderr, "usage: %s IMAGE STARTS\n", argv[0]); return 2; }
    fclose(f);
    if (!(f = fopen(argv[2], "r"))) return 2;
    while (rows < 65536 && fscanf(f, "%x", &at[rows]) == 1) rows++;
    fclose(f);
#ifndef FORMS_NEOGEO
    md_rom = rom;
    md_rom_size = ROM;
#endif
    for (unsigned i = 0; i < RAM; i++) start[i] = (uint8_t)rnd();
    for (unsigned r = 0; r < rows; r++)
        for (unsigned round = 0; round < 14; round++) {
            static const uint32_t limits[] = {1, 1, 1, 40, 200, 1000};
            uint32_t regs[16];
            for (unsigned i = 0; i < 8; i++) {
                regs[i] = round == 0 ? i : round % 3 == 1 ? rnd() & 0xff : rnd();
                regs[8 + i] = RAM_AT + 0x1000u * (i + 2u) + (rnd() & 0xffeu);
            }
            /* Alternate odd operands without making the exception stack odd. */
            if (round >= 12)
                for (unsigned i = round & 1u; i < 7; i += 2) regs[8 + i] |= 1u;
            const uint16_t sr = (uint16_t)((round & 2u ? 0x0700u : 0x2700u) | (rnd() & 31u));
            for (unsigned k = 0; k < 2; k++) set(k, at[r], limits[round % 6], regs, sr);
            const uint64_t seen[2] = {run(0, 0), run(1, 1)};
            const M68kMachine *a = CPU(0), *b = CPU(1);
            runs++;
            const uint64_t hash[2] = {state_fingerprint(a, RAM_OF(0)), state_fingerprint(b, RAM_OF(1))};
            const int memory = memcmp(RAM_OF(0), RAM_OF(1), RAM) != 0, registers = memcmp(a->d, b->d, sizeof a->d) || memcmp(a->a, b->a, sizeof a->a);
            if (hash[0] == hash[1] && !memory && !registers && seen[0] == seen[1] && a->pc == b->pc && a->sr == b->sr && a->usp == b->usp &&
                a->cycles == b->cycles && a->frame_cycles == b->frame_cycles && a->stopped == b->stopped && a->fault == b->fault
#ifdef FORMS_NEOGEO
                && a->instructions == b->instructions
#endif
                ) continue;
            if (bad++ < 40)
                fprintf(stderr, NAME " %05x op %02x%02x slice %u: pc %x/%x sr %04x/%04x cycles %u/%u fault %d/%d registers %d memory %d bus %d\n",
                        at[r], rom[at[r]], rom[at[r] + 1], limits[round % 6], a->pc, b->pc, a->sr, b->sr, a->cycles, b->cycles,
                        a->fault, b->fault, registers, memory, seen[0] != seen[1]);
            break;
        }
    printf(NAME ": %u rows, %u runs, %u wrong\n", rows, runs, bad);
    return bad || rows < 10000;
}
