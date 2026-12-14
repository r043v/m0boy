#ifndef GBL_CYCLES_H
#define GBL_CYCLES_H
/* SM83 base T-cycles per opcode, the hardware's (a recording emulator's own
 * table is a host concern: deepeel's gbl_sync_vba_cycles); conditional control
 * flow lists the not-taken cost.  One source for the interpreter (gbl_cpu.c,
 * which also exports it for gbl_interp_asm.S) and the recompiler's emitter
 * (recompiler/src/codegen/meta_emitter.cpp): the two must agree, a differing
 * table would desynchronise compiled code from the interpreter on every
 * cycle-dependent write.  GBL_CYCLES_EXTERN: included as a declaration only. */
#include <stdint.h>
#ifndef GBL_CYCLES_EXTERN
const uint8_t gbl_cyc_main[256] = {
     4,12, 8, 4, 4, 4, 8, 4,20, 8, 8, 4, 4, 4, 8, 4,
     4,12, 8, 4, 4, 4, 8, 4,12, 8, 8, 4, 4, 4, 8, 4,
     8,12, 8, 4, 4, 4, 8, 4, 8, 8, 8, 4, 4, 4, 8, 4,
     8,12, 8, 4,12,12,12, 4, 8, 8, 8, 8, 4, 4, 8, 4,
     4, 4, 4, 4, 4, 4, 8, 4, 4, 4, 4, 4, 4, 4, 8, 4,
     4, 4, 4, 4, 4, 4, 8, 4, 4, 4, 4, 4, 4, 4, 8, 4,
     4, 4, 4, 4, 4, 4, 8, 4, 4, 4, 4, 4, 4, 4, 8, 4,
     8, 8, 8, 8, 8, 8, 4, 8, 4, 4, 4, 4, 4, 4, 8, 4,
     4, 4, 4, 4, 4, 4, 8, 4, 4, 4, 4, 4, 4, 4, 8, 4,
     4, 4, 4, 4, 4, 4, 8, 4, 4, 4, 4, 4, 4, 4, 8, 4,
     4, 4, 4, 4, 4, 4, 8, 4, 4, 4, 4, 4, 4, 4, 8, 4,
     4, 4, 4, 4, 4, 4, 8, 4, 4, 4, 4, 4, 4, 4, 8, 4,
     8,12,12,16,12,16, 8,16, 8,16,12, 4,12,24, 8,16,
     8,12,12, 4,12,16, 8,16, 8,16,12, 4,12, 4, 8,16,
    12,12,12, 4, 4,16, 8,16,16, 4,16, 4, 4, 4, 8,16,
    12,12,12, 4, 4,16, 8,16,12, 8,16, 4, 4, 4, 8,16,
};
/* Opcodes whose only data access (the write, for INC/DEC (HL)) falls in
 * their last M-cycle: the bus sees it at the start of that M-cycle, 4
 * cycles before the end of the instruction (SameBoy and Gambatte agree:
 * LDH A,(n) reads at +8 of 12).  The interpreter charges cycles - 4 before
 * the access and 4 after; the precise emitter does the same.  Positional
 * table: GCC's C++ does not accept designated initialisers. */
const uint8_t gbl_acc_last[256] = {
     0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0,   /* 0x00-0x0f */
     0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0,   /* 0x10-0x1f */
     0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0,   /* 0x20-0x2f */
     0, 0, 1, 0, 1, 1, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0,   /* 0x30-0x3f */
     0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0,   /* 0x40-0x4f */
     0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0,   /* 0x50-0x5f */
     0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0,   /* 0x60-0x6f */
     1, 1, 1, 1, 1, 1, 0, 1, 0, 0, 0, 0, 0, 0, 1, 0,   /* 0x70-0x7f */
     0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0,   /* 0x80-0x8f */
     0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0,   /* 0x90-0x9f */
     0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0,   /* 0xa0-0xaf */
     0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0,   /* 0xb0-0xbf */
     0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,   /* 0xc0-0xcf */
     0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,   /* 0xd0-0xdf */
     1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0,   /* 0xe0-0xef */
     1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0,   /* 0xf0-0xff */
};
#else /* GBL_CYCLES_EXTERN: the table as a declaration, for a module that only
 * reads it (gbl_boot_hle.c) */
extern const uint8_t gbl_cyc_main[256];
#endif
#endif
