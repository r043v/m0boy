/* Headless host of a recompiled Pokitto firmware: the translated Thumb code,
 * the CPU and the LPC11U68 board (lpc11u68.c).  The board has no screen,
 * sound or SD card yet: this program prints a state hash.
 *
 *   m0_native_pc [--interp] [--steps N] [--input FILE]
 *
 * FILE holds "frame mask" lines (mask in hex, LPC_BTN_*): the pad from that
 * 1/60 s of emulated time on. */
#include "lpc11u68.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const uint8_t m0_rom[];
extern const uint32_t m0_rom_size;
extern uint32_t m0_native_run(M0Cpu *, uint32_t);

static Lpc11u68 board, final_state;

static uint32_t hash_bytes(uint32_t h, const void *data, size_t size) {
    const uint8_t *p = data;
    while (size--) h = (h ^ *p++) * 0x01000193u;
    return h;
}
#define HASH(field) (hash = hash_bytes(hash, &final_state.field, sizeof final_state.field))

int main(int argc, char **argv) {
    uint32_t steps = 1000;
    int interpret = 0;
    FILE *input = 0;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--interp") == 0) interpret = 1;
        else if (strcmp(argv[i], "--steps") == 0 && i + 1 < argc)
            steps = (uint32_t)strtoul(argv[++i], 0, 0);
        else if (strcmp(argv[i], "--input") == 0 && i + 1 < argc) {
            input = fopen(argv[++i], "r");
            if (!input) { perror(argv[i]); return 2; }
        } else { fprintf(stderr, "usage: %s [--interp] [--steps N] [--input FILE]\n", argv[0]); return 2; }
    }
    if (lpc11u68_init(&board, m0_rom, m0_rom_size)) { fputs("cannot start the board\n", stderr); return 1; }
    unsigned long long at = 0;
    unsigned mask = 0;
    int scripted = input && fscanf(input, "%llu %x", &at, &mask) == 2;
    uint32_t done = 0, native = 0;
    while (done < steps && !board.m.cpu.fault) {
        while (scripted && at <= board.frames) {
            lpc11u68_buttons(&board, (uint8_t)mask);
            scripted = fscanf(input, "%llu %x", &at, &mask) == 2;
        }
        const uint32_t ran = interpret ? 0 : m0_native_run(&board.m.cpu, steps - done);
        if (ran) { native += ran; done += ran; }
        else { m0_cpu_step(&board.m.cpu); ++done; }
    }
    if (input) fclose(input);
    m0_machine_sync(&board.m);
    memcpy(&final_state, &board, sizeof board);
    lpc11u68_detach(&final_state);
    uint32_t hash = 0x811c9dc5u;
    HASH(m.cpu.r); HASH(m.cpu.cycles); HASH(m.cpu.n); HASH(m.cpu.z); HASH(m.cpu.c); HASH(m.cpu.v);
    HASH(m.cpu.primask); HASH(m.cpu.exception); HASH(m.ram); HASH(m.nvic_enable); HASH(m.nvic_pending);
    HASH(m.systick_ctrl); HASH(m.systick_load); HASH(m.systick_val);
    HASH(sram1); HASH(usbsram); HASH(syscon); HASH(iocon); HASH(dir); HASH(mask); HASH(out);
    for (unsigned i = 0; i < 2; ++i) {
        HASH(ct32[i].ir); HASH(ct32[i].tcr); HASH(ct32[i].tc); HASH(ct32[i].pc);
        HASH(ssp[i].rx);
    }
    HASH(frames); HASH(frame_phase);
    printf("run_hash=%08x steps=%u native=%u pc=%08x fault=%u bus_fault=%u frames=%llu\n",
           hash, done, native, board.m.cpu.r[15], board.m.cpu.fault,
           board.m.bus_fault, (unsigned long long)board.frames);
    return board.m.cpu.fault ? 1 : 0;
}
