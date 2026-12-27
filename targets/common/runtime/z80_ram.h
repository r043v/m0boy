/* Runtime of the Z80 code translated from RAM (m0boy/cpu/z80/ram_code.h),
 * included by the generated translation unit only.  Precise by construction:
 * every instruction syncs, so the code stops where the interpreter's loop
 * would.  The platform runs it through z80_ram_run; what that leaves (no
 * region, changed code, ports, EI, HALT) it interprets, one instruction.
 *
 * RAM is at address 0 (Z80_RAM_SIZE bytes); the rest of the bus goes through
 * the z80_t's own read and write. */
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
#ifndef Z80_RAM_SIZE
#define Z80_RAM_SIZE 0x2000u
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
extern const uint8_t z80_ram_code[]; /* bit per RAM byte: translated */

#define Z (*z80r.cpu)
#define Z80_CYC (z80r.cpu->cycles)
#define Z80_NEXT z80r.next
#define SG_PRECISE 1
#ifndef Z80_RAM_TRACK_R
#define Z80_RAM_TRACK_R 1
#endif
#ifndef SG_TRACK_R
#define SG_TRACK_R Z80_RAM_TRACK_R
#endif
#define SG_IO_OUT(port, value) z80r.cpu->out(z80r.cpu->user, (port), (value))

static inline __attribute__((always_inline)) uint8_t RD(uint16_t a) {
    return a < Z80_RAM_SIZE ? z80r.ram[a] : z80r.cpu->read(z80r.cpu->user, a);
}
/* Code written over stops the region at its next SYNC; the guards then tell. */
static inline __attribute__((always_inline)) void WR(uint16_t a, uint8_t v) {
    if (a >= Z80_RAM_SIZE) { z80r.cpu->write(z80r.cpu->user, a, v); return; }
    if (z80r.ram[a] != v && (z80_ram_code[a >> 3] >> (a & 7) & 1)) {
        z80r.next = 0;
        z80r.epoch++;
    }
    z80r.ram[a] = v;
}
static int sg_event(uint16_t pc) { z80r.cpu->pc = pc; return 1; }
static inline void sg_halt(void) {}
static inline void sg_exec(void) {} /* a CALL out of the translated code: back to the dispatcher */

#include "z80_region.h"

/* Native code from cpu->pc until cpu->cycles reaches stop or nothing
 * translated applies.  The caller has checked that no interrupt is due. */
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
        while (cpu->cycles < stop) { \
            const sg_fn f = sg_gen_lookup(cpu->pc); \
            if (!f) break; \
            const uint64_t before = cpu->cycles; \
            f(); \
            if (cpu->cycles == before) break; \
        } \
    }

#endif
