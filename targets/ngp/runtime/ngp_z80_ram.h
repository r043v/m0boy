/* The generated NGP sound-Z80 translation unit includes this: the shared
 * RAM-code runtime of the shared Z80 translator (targets/common/runtime/z80_ram.h)
 * with the pocket's 4 KiB of shared RAM at Z80 addresses 0x0000-0x0FFF. */
#ifndef M0_NGP_Z80_RAM_H
#define M0_NGP_Z80_RAM_H
#define Z80_RAM_SIZE 0x1000u
#define Z80_RAM_STACK 16384u
#define Z80_RAM_STACK_GUARD 0
#define Z80_RAM_OWN_BIND 1
#if __has_include("ngp_z80_config.h")
#include "ngp_z80_config.h"
#endif
#include "z80_ram.h"
#endif
