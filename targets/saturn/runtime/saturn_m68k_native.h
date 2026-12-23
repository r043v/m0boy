#ifndef M0_SATURN_M68K_NATIVE_H
#define M0_SATURN_M68K_NATIVE_H
/* What the compiled sound programs (port_sound.c, written by recompiler/src/saturn_sound.h) are built on: the 68000
 * core of the sound CPU (saturn_m68k.c), under the names it has in this runtime. */
#undef MD_EXT_BUS
#undef MD_SOUND_NATIVE
#define MD_EXT_BUS
#define MD_SOUND_NATIVE
#define md_full_read8 sat68k_md_full_read8
#define md_full_read16 sat68k_md_full_read16
#define md_full_write8 sat68k_md_full_write8
#define md_full_write16 sat68k_md_full_write16
#define md_rom sat68k_md_rom
#define md_rom_size sat68k_md_rom_size
#include "md_m68k_ops.h"
#include <string.h>
#pragma GCC diagnostic ignored "-Wunused-label"
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"

/* fc_ is the region's own clock: it reaches the CPU before anything that reads or moves it, and at the exits. */
#define OVER (fc_ >= lim_)
#define MDFLUSH() (m->cycles += fc_ - st_, m->frame_cycles += fc_ - st_, fc_ = st_ = m->frame_cycles, lim_ = m->slice_limit)

/* 1: compiled code ran; 0: the instruction at m->pc is the interpreter's. */
int sat68k_native(MdFull *m);
/* Whether the build holds the instruction at `pc` with these bytes (16 of them). */
int sat68k_holds(uint32_t pc, const uint8_t *code);
#endif
