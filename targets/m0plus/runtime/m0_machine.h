#ifndef M0BOY_M0_MACHINE_H
#define M0BOY_M0_MACHINE_H
#include "m0_cpu.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { M0_MACHINE_RAM_BYTES = 40960 };
typedef struct M0Machine M0Machine;
typedef uint32_t (*M0PeripheralRead)(void *, uint32_t, unsigned);
typedef void (*M0PeripheralWrite)(void *, uint32_t, uint32_t, unsigned);
typedef void (*M0PeripheralTick)(void *, uint32_t);
/* Cycles, from the CPU clock, before the board has an event of its own. */
typedef uint32_t (*M0PeripheralRoom)(void *);

/* Common flash/SRAM/SysTick/NVIC bus. A SAMD21 or LPC11U68 adapter supplies
 * the remaining memory-mapped registers and display/card/audio devices. */
struct M0Machine {
    M0Cpu cpu;
    const uint8_t *flash;
    size_t flash_size;
    uint32_t flash_base, ram_base;
    uint8_t ram[M0_MACHINE_RAM_BYTES];
    void *peripheral;
    M0PeripheralRead peripheral_read;
    M0PeripheralWrite peripheral_write;
    M0PeripheralTick peripheral_tick;
    M0PeripheralRoom peripheral_room; /* NULL with a tick: no translated code */
    uint32_t ram_size;                 /* bytes of ram[] the board has */
    uint32_t systick_ctrl, systick_load, systick_val;
    uint32_t nvic_enable, nvic_pending;
    uint32_t systick_pending, pendsv_pending;
    uint8_t irq_priority[32], systick_priority, pendsv_priority, svcall_priority; /* bits 7:6 */
    uint64_t accounted_cycles;
    uint8_t bus_fault;
};

void m0_machine_init(M0Machine *, const uint8_t *flash, size_t flash_size,
                     uint32_t flash_base, uint32_t ram_base);
uint32_t m0_machine_read(void *machine, uint32_t address, unsigned width);
void m0_machine_write(void *machine, uint32_t address, uint32_t value, unsigned width);
void m0_machine_tick(void *machine, M0Cpu *cpu, uint32_t cycles);
/* Cycles translated code may run before a machine event can happen (a wrapped
 * SysTick or a pending exception); 0 when the interpreter must step. */
uint32_t m0_machine_room(const M0Machine *);
unsigned m0_machine_pending_exception_slow(const M0Machine *);
/* The exception the next tick would take (0: none). */
static inline unsigned m0_machine_pending_exception(const M0Machine *m) {
    if (!(m->systick_pending | m->pendsv_pending | (m->nvic_pending & m->nvic_enable))) return 0;
    return m0_machine_pending_exception_slow(m);
}
void m0_machine_irq(M0Machine *, unsigned irq);
/* Brings the board and SysTick up to the CPU clock without taking an
 * exception: a board calls it before reading or changing what its tick moves. */
void m0_machine_sync(M0Machine *);

#ifdef __cplusplus
}
#endif
#endif
