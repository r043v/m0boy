/* Generated Z80 code run from work RAM on SG-1000, Master System, Game Gear
 * and MSX.  The generated translation unit includes this header; the runtime
 * (sg1000.c or gg.c) calls sg_z80_ram_run() from its dispatcher before the
 * interpreter.  The guest RAM window maps on the physical RAM through
 * SG_Z80_RAM_PHYS_SIZE (mirrors included). */
#ifndef M0_SG_Z80_RAM_H
#define M0_SG_Z80_RAM_H
#include "sg_config.h"
#if SG_SYSTEM_GG
#include "gg.h"
#else
#include "sg1000.h"
#endif
#include <string.h>

#define Z80_RAM_BASE SG_Z80_RAM_BASE
#define Z80_RAM_SIZE SG_Z80_RAM_SIZE
#define Z80_RAM_PHYS_SIZE SG_Z80_RAM_PHYS_SIZE
#define Z80_RAM_MAP(a) ((unsigned)((uint16_t)((a) - Z80_RAM_BASE)) & (Z80_RAM_PHYS_SIZE - 1u))
#ifndef Z80_RAM_STACK_GUARD
#define Z80_RAM_STACK_GUARD 1
#endif

static struct {
    z80_t *cpu;
    uint8_t *ram;
    uint64_t next;
    uint32_t epoch;
    uint8_t stopped;
} z80r;
static inline void z80_ram_invalidate(void) { z80r.epoch++; }
extern const uint8_t z80_ram_code[]; /* bit per physical RAM byte: translated */

#define Z (*z80r.cpu)
#define Z80_CYC machine.cyc
#define Z80_NEXT machine.next_evt
#define SG_PRECISE 1
#define SG_IO_OUT(port, value) z80r.cpu->out(z80r.cpu->user, (port), (value))
#define SG_STOPPED() (machine.stop)

static inline int z80_ram_inside(uint16_t a) {
    return (unsigned)((uint16_t)(a - Z80_RAM_BASE)) < Z80_RAM_SIZE;
}
#if SG_SYSTEM_GG
static inline uint8_t z80_ram_read(uint16_t a) { return gg_read(a); }
static inline void z80_ram_write_bus(uint16_t a, uint8_t v) { gg_write(a, v); }
#else
static inline uint8_t z80_ram_read(uint16_t a) { return sg1000_read(a); }
static inline void z80_ram_write_bus(uint16_t a, uint8_t v) { sg1000_write(a, v); }
#endif
static inline uint8_t RD(uint16_t a) { return z80_ram_read(a); }
static inline void WR(uint16_t a, uint8_t v) {
    if (z80_ram_inside(a)) {
        const unsigned at = Z80_RAM_MAP(a);
        if ((z80_ram_code[at >> 3] >> (at & 7) & 1) && z80_ram_read(a) != v) {
            z80r.stopped = 1;
            machine.next_evt = machine.cyc;
        }
    }
    z80_ram_write_bus(a, v);
}
static inline int z80_ram_guard(uint16_t a, const char *bytes, unsigned len) {
    return memcmp(z80r.ram + Z80_RAM_MAP(a), bytes, len) != 0;
}
static inline void z80_ram_out(uint16_t port, uint8_t v) {
#if SG_MSX
    if ((port & 0xffu) == 0xa8u) { /* PPI port A: the slots can move under this code */
        z80r.stopped = 1;
        machine.next_evt = machine.cyc;
    }
#endif
    z80r.cpu->out(z80r.cpu->user, port, v);
}
static inline uint8_t z80_ram_in(uint16_t port) {
    return z80r.cpu->in(z80r.cpu->user, port);
}
/* The generated code's SYNC hook: stop on a code write or lost RAM slot,
 * otherwise let the runtime take events and interrupts. */
static inline int z80_ram_sync_event(uint16_t pc) {
    if (z80r.stopped) { z80r.stopped = 0; Z.pc = pc; return 1; }
#if SG_MSX
    if (!machine.wr_win[(pc >> 13) & 7]) { Z.pc = pc; return 1; }
#endif
    return sg_event(pc);
}
#define sg_event(pc) z80_ram_sync_event(pc)

#include "z80_region.h"
static inline unsigned sg_ram_op(uint16_t pc) {
    z80_decoded_t d;
    Z.pc = pc;
    if (!z80_decode(&Z, &d)) { Z.fault = 1; Z.pc = pc; return 0; }
    return z80_execute(&Z, &d);
}

#define Z80_RAM_DISPATCH \
    int sg_z80_ram_run(void) { \
        z80r.cpu = &machine.cpu; \
        z80r.ram = machine.ram; \
        z80r.stopped = 0; \
        const sg_fn f = sg_gen_lookup(machine.cpu.pc); \
        if (!f) return 0; \
        const uint32_t before = machine.cyc; \
        const uint16_t pc0 = machine.cpu.pc; \
        f(); \
        return machine.cyc != before || machine.cpu.pc != pc0 || machine.stop; \
    }

#endif
