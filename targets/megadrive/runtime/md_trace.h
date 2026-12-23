/* Optional tracing hooks for host tools (deepeel).  Compiled in only with
 * -DMD_TRACE; without it every call site below folds to nothing, so the
 * emulator and the generated code are unchanged.  Reads/writes are the
 * data-side bus accesses (instruction fetches are silenced by `quiet`). */
#ifndef M0BOY_MD_TRACE_H
#define M0BOY_MD_TRACE_H
#include <stdint.h>
#include "md_full.h"
#if __has_include("m68k_trace.h")
#include "m68k_trace.h"
#else
#include "../../m68k/runtime/m68k_trace.h"
#endif

typedef struct {
    M68K_TRACE_FIELDS(MdFull)
} MdTrace;
/* deepeel runs several machines in parallel: it builds with -DMD_THREAD_LOCAL=__thread */
#ifndef MD_THREAD_LOCAL
#define MD_THREAD_LOCAL
#endif
extern MD_THREAD_LOCAL MdTrace md_trace;

/* The frame entry that can resume inside a frame. */
void md_full_frame_from(MdFull *m, int native, int resume);
/* Provided by the host. */
void md_trace_dma(MdFull *m, uint32_t addr);        /* a word the VDP DMA read on the 68000 bus */
void md_trace_z80_begin(MdFull *m, z80_t *z);       /* around each instruction of the sound Z80 */
void md_trace_z80_end(MdFull *m);
int md_trace_z80_observed(MdFull *m);               /* non-zero: no fast Z80 loop, it has no per-instruction hook */
void md_trace_z80_rom_read(MdFull *m, uint32_t a);  /* the Z80 reading the cartridge through its bank window */
void md_trace_sound_store(MdFull *m, uint16_t addr, uint8_t value);
#endif
