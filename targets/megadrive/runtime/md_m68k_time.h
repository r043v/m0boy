/* The 68000 times under their older names: the table itself is in the shared
 * runtime (targets/m68k/runtime/m68k_time.h).  deepeel includes this file. */
#ifndef M0BOY_MD_M68K_TIME_H
#define M0BOY_MD_M68K_TIME_H
#if defined(MD_FIXED_REGISTER_BIT_TIMING) && !defined(M68K_FIXED_BIT_TIME)
#define M68K_FIXED_BIT_TIME
#endif
#if __has_include("m68k_time.h")
#include "m68k_time.h"
#else
#include "../../m68k/runtime/m68k_time.h"
#endif
#define md_m68k_cycles m68k_cycles
#define md_m68k_branch_taken m68k_branch_taken
#define md_m68k_mulu_cycles m68k_mulu_cycles
#define md_m68k_muls_cycles m68k_muls_cycles
#define md_m68k_divu_cycles m68k_divu_cycles
#define md_m68k_divs_cycles m68k_divs_cycles
#define MD_DBCC_LOOP M68K_DBCC_LOOP
#define MD_DBCC_EXPIRED M68K_DBCC_EXPIRED
#define MD_SCC_TRUE_DN M68K_SCC_TRUE_DN
#endif
