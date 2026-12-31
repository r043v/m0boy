/* Runtime of the Z80 code translated from RAM (m0boy/cpu/z80/ram_code.h),
 * included by the generated translation unit only.  Precise by construction:
 * every instruction syncs, so the code stops where the interpreter's loop
 * would.  The platform runs it through z80_ram_run; what that leaves (no
 * region, changed code, ports, EI, HALT) it interprets, one instruction.
 *
 * The generated code sees a logical guest window [Z80_RAM_BASE,
 * Z80_RAM_BASE + Z80_RAM_SIZE); Z80_RAM_MAP maps it onto Z80_RAM_PHYS_SIZE
 * bytes of RAM (mirrors included).  The rest of the bus goes through the
 * z80_t's own read and write. */
#ifndef M0_Z80_RAM_H
#define M0_Z80_RAM_H
#include "z80.h"
#include <string.h>

/* C stack the calls of the translated code may use. */
#ifndef Z80_RAM_STACK
#ifdef ESP_PLATFORM
#define Z80_RAM_STACK 2048u
#else
#define Z80_RAM_STACK 65536u
#endif
#endif
#ifndef Z80_RAM_BASE
#define Z80_RAM_BASE 0u
#endif
#ifndef Z80_RAM_SIZE
#define Z80_RAM_SIZE 0x2000u
#endif
#ifndef Z80_RAM_PHYS_SIZE
#define Z80_RAM_PHYS_SIZE Z80_RAM_SIZE
#endif
#ifndef Z80_RAM_MAP
#define Z80_RAM_MAP(a) ((unsigned)((uint16_t)((a) - Z80_RAM_BASE)) & (Z80_RAM_PHYS_SIZE - 1u))
#endif

typedef void (*sg_fn)(void);
static struct {
    z80_t *cpu;
    uint8_t *ram;
    uint64_t next;
    uint32_t epoch;
} z80r;
/* Main-CPU writes to the shared RAM bump the epoch: cached region guards
 * recheck their bytes then. */
void z80_ram_invalidate(void) { z80r.epoch++; }
static uintptr_t sg_stack_limit;
extern const uint8_t z80_ram_code[]; /* bit per physical RAM byte: translated */

#define Z (*z80r.cpu)
#define Z80_CYC (z80r.cpu->cycles)
#define Z80_NEXT z80r.next
#ifndef SG_PRECISE
#define SG_PRECISE 1
#endif
#ifndef Z80_RAM_TRACK_R
#define Z80_RAM_TRACK_R 1
#endif
#ifndef SG_TRACK_R
#define SG_TRACK_R Z80_RAM_TRACK_R
#endif
#define SG_IO_OUT(port, value) z80r.cpu->out(z80r.cpu->user, (port), (value))

static inline __attribute__((always_inline)) int z80_ram_inside(uint16_t a) {
    return (unsigned)((uint16_t)(a - Z80_RAM_BASE)) < Z80_RAM_SIZE;
}
static inline __attribute__((always_inline)) uint8_t RD(uint16_t a) {
    return z80_ram_inside(a) ? z80r.ram[Z80_RAM_MAP(a)] : z80r.cpu->read(z80r.cpu->user, a);
}
/* Code written over stops the region at its next SYNC; the guards then tell. */
static inline __attribute__((always_inline)) void WR(uint16_t a, uint8_t v) {
    if (!z80_ram_inside(a)) { z80r.cpu->write(z80r.cpu->user, a, v); return; }
    const unsigned at = Z80_RAM_MAP(a);
    if (z80r.ram[at] != v && (z80_ram_code[at >> 3] >> (at & 7) & 1)) {
        z80r.next = 0;
        z80r.epoch++;
    }
    z80r.ram[at] = v;
}
/* Region guards compare physical bytes; the generator splits a block at a
 * mirror boundary, so `len` bytes are always contiguous in `ram`. */
static inline int z80_ram_guard(uint16_t a, const char *bytes, unsigned len) {
    return memcmp(z80r.ram + Z80_RAM_MAP(a), bytes, len) != 0;
}
static int sg_event(uint16_t pc) { z80r.cpu->pc = pc; return 1; }
static int sg_step(uint16_t after);
static inline void sg_halt(void) {}
static inline void sg_exec(void) {} /* a CALL out of the translated code: back to the dispatcher */

#include "z80_region.h"
/* Patched operands: decode and execute the live instruction at pc. */
static inline unsigned sg_ram_op(uint16_t pc) {
    z80_decoded_t d;
    Z.pc = pc;
    if (!z80_decode(&Z, &d)) { Z.fault = 1; Z.pc = pc; return 0; }
    return z80_execute(&Z, &d);
}

/* What EI does not inline (a CALL after it) runs here as one decoded
 * instruction; a second EI, or a run that is over, is left to the interpreter.
 * True when execution carries on at `after`. */
static int sg_step(uint16_t after) {
    z80_decoded_t d;
    const uint16_t pc = Z.pc;
    if (EVT() || Z.read(Z.user, pc) == 0xfbu) return 0;
    if (!z80_decode(&Z, &d)) { Z.pc = pc; return 0; }
    CY(z80_execute(&Z, &d));
    EI_DONE();
    return Z.pc == after;
}

/* Native code from cpu->pc until cpu->cycles reaches stop or nothing
 * translated applies.  The caller has checked that no interrupt is due; the
 * loop stops as soon as EI leaves one due, or its delay still running. */
#ifndef Z80_RAM_STACK_GUARD
#define Z80_RAM_STACK_GUARD 1
#endif
#if Z80_RAM_STACK_GUARD
#define Z80_RAM_STACK_INIT() (sg_stack_limit = SG_SP() - Z80_RAM_STACK)
#else
#define Z80_RAM_STACK_INIT() ((void)0)
#endif
#ifndef Z80_RAM_OWN_BIND
#define Z80_RAM_OWN_BIND 0
#endif
#if !Z80_RAM_OWN_BIND
#define Z80_RAM_BIND(cpu, ram) do { z80r.cpu = (cpu); z80r.ram = (ram); } while (0)
#else
void z80_ram_bind(z80_t *cpu, uint8_t *ram) { z80r.cpu = cpu; z80r.ram = ram; }
#define Z80_RAM_BIND(cpu, ram) ((void)(cpu), (void)(ram))
#endif
#define Z80_RAM_DISPATCH \
    void z80_ram_run(z80_t *cpu, uint8_t *ram, uint64_t stop) { \
        Z80_RAM_BIND(cpu, ram); \
        Z80_RAM_STACK_INIT(); \
        z80r.next = stop; \
        while (Z80_CYC < stop && !cpu->ei_delay && !(cpu->irq && cpu->iff1)) { \
            const sg_fn f = sg_gen_lookup(cpu->pc); \
            if (!f) break; \
            const uint64_t before = Z80_CYC; \
            f(); \
            if (Z80_CYC == before) break; \
        } \
    }

#endif
