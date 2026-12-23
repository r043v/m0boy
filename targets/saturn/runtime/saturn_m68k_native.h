#ifndef M0_SATURN_M68K_NATIVE_H
#define M0_SATURN_M68K_NATIVE_H
/* What the compiled sound programs (port_sound.c, written by recompiler/src/saturn_sound.h) are built on. */
#include "saturn_m68k_cpu.h"
#include "m68k_native.h"
#include <string.h>
#pragma GCC diagnostic ignored "-Wunused-label"
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"

/* 1: compiled code ran; 0: the instruction at m->pc is the interpreter's. */
int sat68k_native(M68kMachine *m);
/* Whether the build holds the instruction at `pc` with these bytes (16 of them). */
int sat68k_holds(uint32_t pc, const uint8_t *code);
#endif
