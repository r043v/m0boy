#ifndef M0_ARMV4T_STATE_H
#define M0_ARMV4T_STATE_H
#include "armv4t_alu.h"
#include <string.h>

typedef enum { ARMV4T_ARM7TDMI, ARMV4T_ARM920T } Armv4tModel;
enum {
    A4_USR = 0x10, A4_FIQ = 0x11, A4_IRQ = 0x12, A4_SVC = 0x13,
    A4_ABT = 0x17, A4_UND = 0x1b, A4_SYS = 0x1f,
    A4_T = 32, A4_F = 64, A4_I = 128
};
typedef enum {
    A4_RESET, A4_UNDEFINED, A4_SOFTWARE, A4_PREFETCH_ABORT, A4_DATA_ABORT,
    A4_INTERRUPT = 6, A4_FAST_INTERRUPT
} Armv4tException;

/* A platform can supply its existing register file, model and vector
 * base in this translation unit. No overlay or pointer cast is needed. */
#ifdef M0_ARMV4T_NATIVE_STATE
typedef M0_ARMV4T_NATIVE_STATE Armv4tState;
#else
typedef struct {
    uint32_t r[16]; /* r15 is the instruction address at a boundary, never pipelined. */
    uint32_t cpsr;
    /* Active registers live in r[]. Only inactive banks are read here. */
    uint32_t shared[5], fiq[5], bank[6][2], spsr[6];
    Armv4tModel model;
    uint32_t vectors;
} Armv4tState;
#define M0_ARMV4T_MODEL(cpu) ((cpu)->model)
#define M0_ARMV4T_VECTORS(cpu) ((cpu)->vectors)
#endif

static inline unsigned armv4t_bank(uint32_t psr)
{
    switch (psr & 31) {
    case A4_FIQ: return 1;
    case A4_IRQ: return 2;
    case A4_SVC: return 3;
    case A4_ABT: return 4;
    case A4_UND: return 5;
    default: return 0; /* User and System share a bank. */
    }
}

/* What stays one function when small folded handlers share the core. */
#ifndef M0_ARMV4T_SHARED
#define M0_ARMV4T_SHARED static inline
#endif

M0_ARMV4T_SHARED void armv4t_status(Armv4tState *cpu, uint32_t psr)
{
    unsigned from = armv4t_bank(cpu->cpsr), to = armv4t_bank(psr);
    if (from != to) {
#ifdef M0_ARMV4T_BANK_CHANGED
        M0_ARMV4T_BANK_CHANGED(cpu);
#endif
        if (from == 1 || to == 1) {
            memcpy(from == 1 ? cpu->fiq : cpu->shared, cpu->r + 8, sizeof cpu->fiq);
            memcpy(cpu->r + 8, to == 1 ? cpu->fiq : cpu->shared, sizeof cpu->fiq);
        }
        memcpy(cpu->bank[from], cpu->r + 13, sizeof cpu->bank[from]);
        memcpy(cpu->r + 13, cpu->bank[to], sizeof cpu->bank[to]);
    }
    cpu->cpsr = psr;
}

static inline void armv4t_reset_registers(Armv4tState *cpu)
{
    cpu->cpsr = A4_SVC | A4_I | A4_F;
    cpu->r[15] = M0_ARMV4T_VECTORS(cpu);
}

#ifndef M0_ARMV4T_NATIVE_STATE
static inline void armv4t_reset(Armv4tState *cpu, Armv4tModel model, int high)
{
    memset(cpu, 0, sizeof *cpu);
    cpu->model = model;
    cpu->vectors = model == ARMV4T_ARM920T && high ? 0xffff0000u : 0;
    armv4t_reset_registers(cpu);
}
#endif

static inline void armv4t_jump(Armv4tState *cpu, uint32_t target)
{
    cpu->r[15] = target & (cpu->cpsr & A4_T ? ~1u : ~3u);
}

static inline void armv4t_exchange(Armv4tState *cpu, uint32_t target)
{
    cpu->cpsr = (cpu->cpsr & ~A4_T) | ((target & 1) * A4_T);
    armv4t_jump(cpu, target);
}

/* pc is the faulting instruction, or the next instruction for an asynchronous IRQ/FIQ. */
M0_ARMV4T_SHARED void armv4t_exception(Armv4tState *cpu, Armv4tException reason, uint32_t pc)
{
    uint32_t old = cpu->cpsr, link = pc + 4;
    unsigned mode;
    switch (reason) {
    case A4_RESET: mode = A4_SVC; link = 0; break;
    case A4_UNDEFINED: case A4_SOFTWARE:
        mode = reason == A4_SOFTWARE ? A4_SVC : A4_UND;
        if (old & A4_T) link = pc + 2;
        break;
    case A4_DATA_ABORT: mode = A4_ABT; link = pc + 8; break;
    case A4_PREFETCH_ABORT: mode = A4_ABT; break;
    case A4_INTERRUPT: mode = A4_IRQ; break;
    case A4_FAST_INTERRUPT: mode = A4_FIQ; break;
    default: return;
    }
    uint32_t status = (old & ~63u) | mode | A4_I;
    if (reason == A4_FAST_INTERRUPT || reason == A4_RESET) status |= A4_F;
    armv4t_status(cpu, status);
    cpu->spsr[armv4t_bank(status)] = old;
    cpu->r[14] = link;
    cpu->r[15] = M0_ARMV4T_VECTORS(cpu) + (unsigned)reason * 4;
}

static inline int armv4t_interrupt(Armv4tState *cpu, int irq, int fiq)
{
    if (fiq && !(cpu->cpsr & A4_F)) armv4t_exception(cpu, A4_FAST_INTERRUPT, cpu->r[15]);
    else if (irq && !(cpu->cpsr & A4_I)) armv4t_exception(cpu, A4_INTERRUPT, cpu->r[15]);
    else return 0;
    return 1;
}

M0_ARMV4T_SHARED void armv4t_restore(Armv4tState *cpu, uint32_t target)
{
    unsigned bank = armv4t_bank(cpu->cpsr);
    if (bank) armv4t_status(cpu, cpu->spsr[bank]);
    armv4t_jump(cpu, target);
}
#endif
