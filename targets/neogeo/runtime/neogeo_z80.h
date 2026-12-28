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
/* Precise regions keep the refresh counter in the region-local sg_rf_ and
 * fold it into Z.r before an event, a helper that reads R or a return. */
#undef ADV
#define ADV(cy, rf) do { Z80_CYC += (uint32_t)(cy); sg_rf_ = (uint8_t)(sg_rf_ + (uint8_t)(rf)); } while (0)
#define SG_R_FLUSH() do { if (sg_rf_) { Z.r = (uint8_t)((Z.r & 128) | ((Z.r + sg_rf_) & 127)); sg_rf_ = 0; } } while (0)
#undef SYNC
#define SYNC(pc) do { if (EVT()) { SG_R_FLUSH(); if (sg_event(pc)) return; } } while (0)
sg_fn ng_z80_lookup(uint32_t loc);
void ng_z80_sound_run(z80_t *cpu, uint64_t stop);
#endif
