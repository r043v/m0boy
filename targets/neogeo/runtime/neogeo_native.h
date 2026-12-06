#ifndef M0BOY_NEOGEO_NATIVE_H
#define M0BOY_NEOGEO_NATIVE_H

/* Generated 68000 entries use the same external bus and timing profile. */
#define MD_EXT_BUS
#define MD_FIXED_REGISTER_BIT_TIMING
#define MD_FIXED_MULTIPLY_TIMING
#define MD_TRACE
#define MD_THREAD_LOCAL _Thread_local
#define md_trace ng_md_trace
#define md_full_read8 ng_md_unused_read8
#define md_full_read16 ng_md_unused_read16
#define md_full_write8 ng_md_unused_write8
#define md_full_write16 ng_md_unused_write16
#define md_rom ng_md_unused_rom
#define md_rom_size ng_md_unused_rom_size
#include "md_m68k_ops.h"
#include "neogeo.h"

int ng_native_main_mapped(const MdFull *cpu, uint32_t pc);
int ng_native_main(MdFull *cpu, uint32_t pc, uint16_t op);

void ng_native_begin(MdFull *cpu, uint16_t op, unsigned cycles, unsigned fetched, uint32_t next);

typedef unsigned (*NgNativeSoundRun)(z80_t *);
typedef struct {
    NgNativeSoundRun run;
    uint16_t length;
    uint8_t opcode;
} NgNativeSound;
NgNativeSound ng_native_sound(NgDomain domain, uint32_t offset);

#endif
