/* State a 68000 needs in this runtime.  Types only: safe to include anywhere.
 *
 * A project plugs its machine in with one header of its own, included before
 * the others (targets/megadrive/runtime/md_m68k.h is the example):
 *
 *   typedef ... M68kMachine;      M68kCpu below, or any struct with its fields
 *   m68k_rd8/rd16/wr8/wr16        the bus, `static inline`: direct RAM and ROM
 *                                 first, then a call into the machine
 *   #include "m68k_ops.h"         flags, stack, exceptions, multiply, divide
 *
 * then "m68k_interp.h" in one C file (the interpreter), and "m68k_native.h"
 * in the C the recompiler writes.  Everything is resolved at compile time.
 * What a machine may add, as macros, before m68k_ops.h:
 *
 *   M68K_READ_WAIT(m)             wait cycles of a read bus cycle (0)
 *   M68K_CODE(m)                  the program as bytes, for compiled code in RAM
 *   M68K_BUS_LONG                 it defines m68k_rd32 and m68k_wr32 too
 *   M68K_BUS_DIRECT               it defines m68k_direct_* (m68k_native.h)
 *   M68K_BUS_SLOW                 and m68k_slow_*, for what they refuse
 *   M68K_FIXED_BIT_TIME           BCHG/BCLR/BSET Dn at a constant time
 *   M68K_OP_TIME(op)              time of an opcode (m68k_cycles)
 *   M68K_MULU_TIME(m, s) ...      time of MULU, MULS, DIVU, DIVS
 *   M68K_BIT_TIME(bit)            BCHG/BCLR/BSET Dn: what bits 16-31 add
 *   M68K_TRACE                    a trace object (M68K_TRACE_FIELDS)
 * and before m68k_interp.h:
 *   M68K_ADJUST(m, op, c)         a machine's correction of an opcode's time
 *   M68K_DIAG(m, pc)              diagnostics; 0: none wanted, not asked again
 *   M68K_SEEN(m, pc)              every interpreted instruction
 *   M68K_ROM, M68K_ROM_SIZE, M68K_IDLE_RAM   where idle loops are looked for
 *   M68K_NATIVE_STEP(m, pc, op)   compiled code for this instruction, or 0 */
#ifndef M0BOY_M68K_CPU_H
#define M0BOY_M68K_CPU_H
#include <stdint.h>

/* A wait loop being followed (m68k_wait.h): host side only, never machine state. */
#define M68K_WAIT_MAX 8
typedef struct {
    uint32_t pc[M68K_WAIT_MAX];                       /* its instructions, in order */
    struct { uint8_t *at; uint8_t size, step; } add[4];   /* the RAM counters one lap advances */
    uint32_t head_cycles, head_instructions;
    uint32_t rejected[16];                            /* backward branches already found not to close a wait loop */
    uint8_t length, adds, next;                       /* length 0: none followed */
} M68kWait;

/* A 68000 by itself, for a machine that has no older layout to keep. */
typedef struct M68kCpu {
    uint32_t d[8], a[8], pc, usp;                     /* a[7] is the active stack pointer, usp the other one */
    uint16_t sr, last_opcode;
    uint8_t stopped, fault;                           /* fault: nothing runs any more (2: an operand that does not exist) */
    uint8_t chained;                                  /* the last step already looked at its backward branch */
    /* Two clocks: `cycles` never goes back; `frame_cycles` is what slices are counted in and the machine may rebase it.
     * Compiled code leaves its region once frame_cycles reaches slice_limit; zero there means "come out now". */
    uint32_t cycles, frame_cycles, slice_limit;
    uint32_t insn_cycles;                             /* `cycles` when the current instruction started */
    uint32_t fault_pc;                                /* the current instruction */
    uint32_t instructions, native_hits, fallback_hits;
    uint32_t branch_at;                               /* the short backward branch a compiled run ended on */
    uint8_t *(*wait_ram)(void *user, uint32_t addr, unsigned size);   /* see m68k_wait.h; NULL: no wait loop is skipped */
    uint32_t (*wait_horizon)(void *user);
    void *wait_user;
    uint64_t wait_skipped;
    M68kWait wait;
    void *user;
} M68kCpu;

#endif
