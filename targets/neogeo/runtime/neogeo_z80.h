/* Runtime interface of the Z80 sound CPU code the shared translator writes
 * for the Neo Geo (recompiler/src/system/neogeo/z80_emitter.cpp). */
#ifndef M0_NEOGEO_Z80_H
#define M0_NEOGEO_Z80_H
#include "neogeo_native.h"
#ifndef SG_ENTRY_ATTR
#define SG_ENTRY_ATTR
#endif
static z80_t *ng_z80_cpu_;
static uint64_t ng_z80_next_;
typedef void (*sg_fn)(void);
#define Z (*ng_z80_cpu_)
#define Z80_CYC (ng_z80_cpu_->cycles)
#define Z80_NEXT ng_z80_next_
#define SG_PRECISE 1
#define SG_IO_OUT(port, value) ((void)(port), (void)(value))
static inline uint8_t RD(uint16_t a) { return ng_z80_rd_fast(a); }
static inline void WR(uint16_t a, uint8_t v) { ng_z80_wr_fast(a, v); }
static inline int sg_event(uint16_t pc) { ng_z80_cpu_->pc = pc; return 1; }
static inline void sg_halt(void) {}
static inline void sg_exec(void) {}
static uintptr_t sg_stack_limit;
#include "z80_region.h"
sg_fn ng_z80_lookup(uint32_t loc);
void ng_z80_sound_run(z80_t *cpu, uint64_t stop);
#endif
