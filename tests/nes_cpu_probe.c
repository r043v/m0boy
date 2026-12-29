/* CPU-only probe for a generated NES project: runs the 6502 without PPU
 * frames, prints the complete visible CPU/RAM state and can write the
 * interpreter's deepeel coverage v1.  Used by the external corpus test and
 * by the random differential (no ROM or corpus stored in the repository).
 *
 * Build against a generated project's src/ with NES_EMBEDDED and
 * NES_COVERAGE; native projects also link src/nes_gen.c and select the
 * reference interpreter with --interp. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nes.h"
#include "nes_config.h"

extern const uint8_t nes_prg[];
extern const uint8_t nes_chr[];
#ifdef NES_NATIVE
extern int nes_native;
#endif
#ifdef NES_COVERAGE
extern uint32_t *nes_coverage_hits;
extern uint8_t *nes_coverage_dynamic;
void nes_coverage_init(unsigned banks);
#endif

static uint32_t fnv(const void *data, size_t n, uint32_t h) {
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

#ifdef NES_COVERAGE
static void write_coverage(const char *path) {
    FILE *out = fopen(path, "w");
    if (!out) { perror(path); exit(2); }
    fprintf(out, "# deepeel nes coverage v1: bank offset flags hits @address ~context\n");
    const unsigned banks = machine.cpu.banked ? machine.cpu.bank_count : 0;
    const unsigned prg_bytes = NES_PRG_SIZE;
    const unsigned reset = nes_prg[prg_bytes - 4] | (nes_prg[prg_bytes - 3] << 8);
    const uint32_t base = prg_bytes == 16384u && reset < 0xC000u
                        ? 0x8000u : 0x10000u - (prg_bytes < 32768u ? prg_bytes : 32768u);
    for (unsigned slot = 0; slot <= banks; slot++)
        for (unsigned i = 0; i < 0x8000; i++) {
            const uint32_t hits_n = nes_coverage_hits[slot * 0x8000u + i];
            if (!hits_n) continue;
            const uint32_t pc = 0x8000u + i;
            uint32_t at;
            if (!banks) at = (pc - base) & (prg_bytes - 1u);
            else if (slot < banks) at = slot * 16384u + (pc - 0x8000u);
            else at = prg_bytes - 16384u + (pc - 0xC000u);
            const unsigned flags = 1u | 32u |
                (nes_coverage_dynamic[slot * 0x8000u + i] ? 2u : 0u);
            fprintf(out, "%02x %04x %x %u @%04x ~%02x\n", at >> 14, at & 0x3fffu,
                    flags, (unsigned)hits_n, (unsigned)pc, (at >> 14) & 0xffu);
        }
    fclose(out);
}
#endif

/* deterministic splitmix64 used by the diff harness for interrupt edges */
static uint64_t rng_state;
static uint32_t rng_next(void) {
    uint64_t z = (rng_state += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return (uint32_t)((z ^ (z >> 31)) >> 32);
}

int main(int argc, char **argv) {
    uint32_t cycles = argc > 1 ? (uint32_t)strtoul(argv[1], 0, 0) : 1000000u;
    uint32_t slice = 0, frames = 0;
    uint64_t irq_seed = 0;
    const char *coverage = 0, *ram_out = 0, *oam_out = 0;
    int interp = 0, interrupts = 0, have_pc = 0, irq_start = -1, have_clear = 0;
    int have_stop = 0;
    uint16_t start_pc = 0, clear_pc = 0, stop_pc = 0;
    uint32_t irq_at = 0xFFFFFFFFu;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--interp")) interp = 1;
        else if (!strcmp(argv[i], "--pc") && i + 1 < argc) {
            start_pc = (uint16_t)strtoul(argv[++i], 0, 0);
            have_pc = 1;
        }
        else if (!strcmp(argv[i], "--ram") && i + 1 < argc) ram_out = argv[++i];
        else if (!strcmp(argv[i], "--oam") && i + 1 < argc) oam_out = argv[++i];
        else if (!strcmp(argv[i], "--irq-line") && i + 1 < argc) irq_start = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--irq-line-at") && i + 1 < argc)
            irq_at = (uint32_t)strtoul(argv[++i], 0, 0);
        else if (!strcmp(argv[i], "--clear-irq-pc") && i + 1 < argc) {
            clear_pc = (uint16_t)strtoul(argv[++i], 0, 0);
            have_clear = 1;
        } else if (!strcmp(argv[i], "--stop-pc") && i + 1 < argc) {
            stop_pc = (uint16_t)strtoul(argv[++i], 0, 0);
            have_stop = 1;
        }
        else if (!strcmp(argv[i], "--slice") && i + 1 < argc) slice = (uint32_t)strtoul(argv[++i], 0, 0);
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = (uint32_t)strtoul(argv[++i], 0, 0);
        else if (!strcmp(argv[i], "--irq-seed") && i + 1 < argc) {
            irq_seed = strtoull(argv[++i], 0, 0);
            interrupts = 1;
        } else if (!strcmp(argv[i], "--coverage") && i + 1 < argc) coverage = argv[++i];
        else if (!strcmp(argv[i], "--seed") && i + 1 < argc) irq_seed = strtoull(argv[++i], 0, 0);
    }
    (void)interp; (void)coverage;
#ifdef NES_NATIVE
    nes_native = !interp;
    if (coverage) nes_native = 0; /* coverage is recorded by the interpreter */
#else
    if (interp) { /* interpreter-only project */ }
#endif
#ifdef NES_COVERAGE
    nes_coverage_init(NES_PRG_SIZE / 16384u);
#endif
    nes_init(nes_prg, NES_PRG_SIZE, NES_CHR_RAM ? 0 : nes_chr, NES_CHR_RAM ? 0 : NES_CHR_SIZE,
             NES_VERTICAL_MIRROR);
    if (have_pc) machine.cpu.pc = start_pc;
    if (irq_start >= 0) machine.cpu.irq_line = (uint8_t)(irq_start != 0);
    rng_state = irq_seed ? irq_seed : 0x123456789abcdefull;
    if (frames) {
        extern uint8_t nes_skip_render;
        nes_skip_render = 1;
        for (uint32_t f = 0; f < frames; f++) {
            if (interrupts) {
                uint32_t r = rng_next();
                if ((r & 15) == 0) machine.cpu.nmi_edge = 1;
                else if ((r & 7) == 1) machine.cpu.irq_line = 1;
                else if ((r & 3) == 2) machine.cpu.irq_line = 0;
            }
            nes_frame();
        }
    } else {
        if (!slice) slice = cycles ? cycles : 1;
        /* Seeded absolute-cycle interrupt deadlines.  Each event is a
         * single NMI edge or a one-boundary IRQ pulse spent after the
         * program has reached its CLI/idle tail: the acceptance sequence
         * is driven to its first instruction boundary, then the line is
         * released, so every build accepts the same number of events. */
        struct ev { uint32_t at; uint8_t kind; };
        struct ev evs[256];
        unsigned nev = 0, ev_i = 0;
        if (interrupts) {
            uint32_t at = cycles / 2 + 200;
            const uint32_t end = cycles * 3 / 4;
            while (nev < 250 && at < end) {
                const uint32_t r = rng_next();
                evs[nev++] = (struct ev){at, (uint8_t)(r & 1)}; /* 0 NMI, 1 IRQ */
                at += 120 + rng_next() % 500;
            }
        }
        if (machine.cpu.cycles < cycles) {
            while (machine.cpu.cycles < cycles) {
                if (ev_i < nev && evs[ev_i].at <= machine.cpu.cycles) {
                    const uint8_t kind = evs[ev_i++].kind;
                    if (kind == 0) machine.cpu.nmi_edge = 1;
                    else machine.cpu.irq_line = 1;
                    /* stop at the next instruction boundary after acceptance */
                    nes6502_run(&machine.cpu, machine.cpu.cycles + 1u);
                    if (kind == 1) machine.cpu.irq_line = 0;
                    continue;
                }
                if (irq_at != 0xFFFFFFFFu && !machine.cpu.irq_line &&
                    machine.cpu.cycles >= irq_at) machine.cpu.irq_line = 1;
                uint32_t next = machine.cpu.cycles + slice;
                if (next > cycles) next = cycles;
                if (ev_i < nev && evs[ev_i].at < next) next = evs[ev_i].at;
                if (next <= machine.cpu.cycles) next = machine.cpu.cycles + 1;
                nes6502_run(&machine.cpu, next);
                if (have_clear && machine.cpu.irq_line && machine.cpu.pc == clear_pc)
                    machine.cpu.irq_line = 0;
                if (have_stop && machine.cpu.pc == stop_pc) break;
            }
        }
    }
#ifdef NES_COVERAGE
    if (coverage) write_coverage(coverage);
#endif
    if (ram_out) {
        FILE *f = fopen(ram_out, "wb");
        if (!f) { perror(ram_out); return 2; }
        fwrite(machine.ram, 1, sizeof machine.ram, f);
        fclose(f);
    }
    if (oam_out) {
        FILE *f = fopen(oam_out, "wb");
        if (!f) { perror(oam_out); return 2; }
        fwrite(machine.oam, 1, sizeof machine.oam, f);
        fclose(f);
    }
    uint32_t rh = 2166136261u, sh = 2166136261u;
    rh = fnv(machine.ram, sizeof machine.ram, rh);
#if !NES_NO_PRG_RAM
    rh = fnv(machine.wram, sizeof machine.wram, rh);
#endif
    const uint8_t regs[7] = {
        machine.cpu.a, machine.cpu.x, machine.cpu.y, machine.cpu.s, machine.cpu.p,
        (uint8_t)machine.cpu.pc, (uint8_t)(machine.cpu.pc >> 8),
    };
    sh = fnv(regs, sizeof regs, sh);
    sh = fnv(machine.ram, sizeof machine.ram, sh);
    sh = fnv(machine.oam, sizeof machine.oam, sh);
    printf("cycles=%u pc=%04x a=%02x x=%02x y=%02x s=%02x p=%02x "
           "result=%02x%02x nmi=%02x irq=%02x ram_hash=%08x state_hash=%08x\n",
           (unsigned)machine.cpu.cycles, (unsigned)machine.cpu.pc,
           machine.cpu.a, machine.cpu.x, machine.cpu.y, machine.cpu.s, machine.cpu.p,
           machine.ram[3], machine.ram[2], machine.ram[0x7F6], machine.ram[0x7F7], rh, sh);
#if defined(NES_GEN_STATS) && defined(NES_NATIVE)
    {
        extern uint32_t nes_gen_calls, nes_gen_steps;
        printf("dispatch calls=%u steps=%u\n",
               (unsigned)nes_gen_calls, (unsigned)nes_gen_steps);
    }
#endif
    return 0;
}
