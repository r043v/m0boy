/* The sound Z80: the Neo Geo Pocket's second CPU, 4 KiB of shared RAM at
 * main-bus 0x7000, the T6W28's two ports at its own 0x4000/0x4001, the
 * command byte at 0x8000, and 0xC00D... 0xC000 writes IRQ the main CPU.
 * It runs at half the main CPU's tick rate (one of its T-states per two
 * main ticks), the ratio the reference model uses.  The core is the
 * machine's own Z80 (targets/sg1000/runtime/z80.c). */
#ifndef M0_TL
#define M0_TL
#endif
#include "ngp.h"
#include "ngp_trace.h"
#include "z80.h"
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#if __has_include("m0_partial_cov.h")
#include "m0_partial_cov.h"
#define NGP_Z80_COV 1
#endif

static M0_TL z80_t z80_cpu;   /* one per machine instance, like `machine` */

static uint8_t ngp_z80_read(void *u, uint16_t addr) {
    (void)u;
    if (addr <= 0x0FFF) return machine.ram[0x3000 + addr];
    if (addr == 0x8000) return machine.comm_byte;
    return 0;
}

static void ngp_z80_write(void *u, uint16_t addr, uint8_t v) {
    (void)u;
    if (addr <= 0x0FFF) { machine.ram[0x3000 + addr] = v; return; }
    switch (addr) {
        case 0x8000: machine.comm_byte = v; return;
        case 0x4001: ngp_psg_write_left(v); return;
        case 0x4000: ngp_psg_write_right(v); return;
        case 0xC000: ngp_idle_wake(); ngp_test_int_hdma(NGP_INT_Z80, 0x0C); return;
    }
}

/* the shared fast path, with the shared RAM read and written in place */
static inline uint8_t z80_load(z80_t *z, uint16_t addr) {
    return addr <= 0x0FFF ? machine.ram[0x3000 + addr] : ngp_z80_read(z->user, addr);
}
static inline void z80_save(z80_t *z, uint16_t addr, uint8_t v) {
    if (addr <= 0x0FFF) machine.ram[0x3000 + addr] = v;
    else ngp_z80_write(z->user, addr, v);
}
#define Z80_NATIVE_READ z80_load
#define Z80_NATIVE_WRITE z80_save
#define Z80_FAST_FETCH(a) z80_load(c, (a))
#include "z80_ops.h"
#include "z80_fast.h"

#ifdef NGP_Z80_NATIVE
void z80_ram_run(z80_t *cpu, uint8_t *ram, uint64_t stop);
void z80_ram_bind(z80_t *cpu, uint8_t *ram);
#endif

int ngp_z80_native_off;

/* The sound Z80's executed instructions for a project profile, in the
 * common v1 RAM-instruction encoding (~ carries the bytes). */
enum { NGP_Z80_SEEN = 8192 };
typedef struct { uint16_t pc; uint8_t length, bytes[4]; } NgpZ80Seen;
static M0_TL NgpZ80Seen ngp_z80_seen[NGP_Z80_SEEN];
static M0_TL int ngp_z80_profile_on;

void ngp_z80_profile_enable(int on) {
    ngp_z80_profile_on = on;
    if (on) memset(ngp_z80_seen, 0, sizeof ngp_z80_seen);
}

static void ngp_z80_profile_note(void) {
    const uint16_t pc = z80_cpu.pc;
    if (pc > 0x0FFFu) return;
    z80_decoded_t d;
    if (!z80_decode(&z80_cpu, &d) || d.length > 4 || pc + d.length > 0x1000u) return;
    uint32_t h = pc;
    for (unsigned k = 0; k < d.length; k++)
        h = (h ^ machine.ram[0x3000 + pc + k]) * 0x01000193u;
    for (unsigned probe = 0; probe < 64; probe++) {
        NgpZ80Seen *e = &ngp_z80_seen[(h + probe) % NGP_Z80_SEEN];
        if (!e->length) {
            e->pc = pc;
            e->length = (uint8_t)d.length;
            memcpy(e->bytes, machine.ram + 0x3000 + pc, d.length);
            return;
        }
        if (e->pc == pc && e->length == d.length &&
            !memcmp(e->bytes, machine.ram + 0x3000 + pc, d.length)) return;
    }
}

int ngp_z80_profile_save(const char *path) {
    FILE *f = fopen(path, "w");
    if (!f) return 0;
    fputs("# deepeel ngp coverage v1: bank offset flags hits @address ~context\n", f);
    for (unsigned i = 0; i < NGP_Z80_SEEN; i++) {
        const NgpZ80Seen *e = &ngp_z80_seen[i];
        if (!e->length || e->length > 4) continue;
        uint64_t ctx = 1ull << 63 | (uint64_t)(e->length & 7u) << 32;
        for (unsigned k = 0; k < e->length; k++) ctx |= (uint64_t)e->bytes[k] << (8u * k);
        if (fprintf(f, "00 %04x 21 1 @%04x ~%016llx\n", (unsigned)e->pc, (unsigned)e->pc,
                    (unsigned long long)ctx) < 0) { fclose(f); return 0; }
    }
    return fclose(f) == 0;
}

static uint8_t ngp_z80_in(void *u, uint16_t port) {
    (void)u; (void)port;
    return 0;
}

static void ngp_z80_out(void *u, uint16_t port, uint8_t v) {
    (void)u; (void)port; (void)v;
    z80_cpu.irq = 0; /* a port write acknowledges the sound IRQ */
}

void ngp_z80_reset(void) {
    machine.z80_enabled = 0;
    memset(&z80_cpu, 0, sizeof z80_cpu);
    z80_cpu.read = ngp_z80_read;
    z80_cpu.write = ngp_z80_write;
    z80_cpu.in = ngp_z80_in;
    z80_cpu.out = ngp_z80_out;
    z80_reset(&z80_cpu);
#ifdef NGP_Z80_NATIVE
    z80_ram_bind(&z80_cpu, machine.ram + 0x3000);
#endif
}

/* the registers travel in the machine state: everything ahead of the host
 * pointers, which each instance keeps as its own reset set them */
_Static_assert(offsetof(z80_t, user) == NGP_Z80_STATE_BYTES, "NGP_Z80_STATE_BYTES");

void ngp_z80_state_io(uint8_t *p, int load) {
    if (!load) { memcpy(p, &z80_cpu, NGP_Z80_STATE_BYTES); return; }
    memcpy(&z80_cpu, p, NGP_Z80_STATE_BYTES);
    z80_cpu.read = ngp_z80_read;
    z80_cpu.write = ngp_z80_write;
    z80_cpu.in = ngp_z80_in;
    z80_cpu.out = ngp_z80_out;
}

void ngp_z80_irq(void) { z80_cpu.irq = 1; }
void ngp_z80_nmi(void) { z80_cpu.nmi = 1; }

static __attribute__((noinline)) void z80_catch_up(void) {
    while (machine.z80_runtime > 0) {
        if (!machine.z80_enabled) { machine.z80_runtime = 0; return; }
#ifdef NGP_Z80_NATIVE
        /* Translated shared-RAM code up to the next point the main CPU owes
         * it: the region runtime stops before the instruction after the
         * budget, like the interpreter loop. */
        if (!ngp_z80_native_off && !ngp_z80_profile_on &&
            !(z80_cpu.nmi | z80_cpu.halted | z80_cpu.fault | z80_cpu.ei_delay) &&
            !(z80_cpu.irq && z80_cpu.iff1)) {
            const uint64_t before = z80_cpu.cycles;
            const uint64_t stop = before + (uint64_t)((machine.z80_runtime + 1) / 2);
            z80_ram_run(&z80_cpu, machine.ram + 0x3000, stop);
            const unsigned spent = (unsigned)(z80_cpu.cycles - before);
            if (spent) { machine.z80_runtime -= (int32_t)(spent << 1); continue; }
        }
#endif
        if (ngp_z80_profile_on &&
            !(z80_cpu.nmi | z80_cpu.halted | z80_cpu.fault |
              (z80_cpu.irq && z80_cpu.iff1 && !z80_cpu.ei_delay)))
            ngp_z80_profile_note();
#ifdef NGP_Z80_COV
        if (z80_cpu.pc < 0x1000u && !z80_takes_interrupt(&z80_cpu) &&
            m0_cov_on("# deepeel ngp coverage v1: bank offset flags hits @address ~context\n")) {
            z80_decoded_t zd;
            const uint16_t pc = z80_cpu.pc;
            if (z80_decode(&z80_cpu, &zd) && zd.length >= 1 && zd.length <= 4 && pc + zd.length <= 0x1000u) {
                uint64_t h = 1469598103934665603ull ^ pc;
                for (unsigned k = 0; k < zd.length; k++)
                    h = (h ^ machine.ram[0x3000 + pc + k]) * 1099511628211ull;
                if (m0_cov_fresh(h | 1))
                    m0_cov_add_z80_v1(pc, 1u | 32u, machine.ram + 0x3000 + pc, zd.length);
            }
        }
#endif
#ifdef NGP_TRACE
        if (z80_cpu.pc < 0x1000u && !z80_cpu.halted && !z80_takes_interrupt(&z80_cpu)) {
            z80_decoded_t td;
            const uint16_t at = z80_cpu.pc;
            if (z80_decode(&z80_cpu, &td) && td.length >= 1 && td.length <= 4 && at + td.length <= 0x1000u)
                ngp_trace_z80(at, machine.ram + 0x3000 + at, td.length);
        }
#endif
        const unsigned t = z80_step_fast(&z80_cpu);
        if (!t) { z80_cpu.fault = 1; machine.z80_runtime = 0; return; }
        machine.z80_runtime -= (int32_t)(t << 1);
    }
}

/* called after every main CPU instruction, and about half the calls leave the
 * Z80 nothing to do: only a call that does pays for the loop's frame */
void ngp_z80_run(uint32_t ticks) {
    machine.z80_runtime += (int32_t)ticks;
    if (machine.z80_runtime > 0) z80_catch_up();
}
