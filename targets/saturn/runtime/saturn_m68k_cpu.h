#ifndef M0_SATURN_M68K_CPU_H
#define M0_SATURN_M68K_CPU_H
/* The Saturn's sound CPU under the shared 68000 runtime (targets/m68k/runtime, see m68k_cpu.h), for the interpreter
 * (saturn_m68k.c) and for the C the recompiler writes from the sound programs (saturn_m68k_native.h).
 *
 * M68kCpu.user is the Saturn: its sound RAM is read and written in place, everything else (the second mirror, the
 * SCSP registers) goes to saturn_m68k.c. */
#include "saturn.h"
#include "m68k_cpu.h"

typedef M68kCpu M68kMachine;
#define m68k_execute sat68k_execute
#define m68k_step_interp sat68k_step_interp
#define m68k_idle sat68k_idle

/* Sound RAM: 6-cycle reads, 4-cycle writes (Saturnus SoundCPU_BusRead/ReadInstr). */
#define M68K_READ_WAIT(m) 2u

/* The address after the last byte served in place; the byte after a word read there still exists.  The last byte of
 * the RAM is left to the bus, which wraps.  saturn_m68k.c closes the window to observe every access. */
#ifndef SAT68K_WINDOW
#define SAT68K_WINDOW 0x7ffffu
#endif
static inline uint8_t *sat68k_ram(const M68kMachine *m) { return ((Saturn *)m->user)->state.sound; }
#define M68K_CODE(m) sat68k_ram(m)

/* The rest of the bus, 24-bit addresses, 1 or 2 bytes. */
uint32_t sat68k_bus_read(M68kMachine *m, uint32_t a, unsigned size);
void sat68k_bus_write(M68kMachine *m, uint32_t a, unsigned size, uint32_t v);

/* ---- Bus -------------------------------------------------------------- */
#define M68K_BUS_DIRECT
static inline int m68k_direct_rd8(M68kMachine *m, uint32_t a, uint8_t *v) {
    if (a >= SAT68K_WINDOW) return 0;
    *v = sat68k_ram(m)[a];
    return 1;
}
static inline int m68k_direct_rd16(M68kMachine *m, uint32_t a, uint16_t *v) {
    if (a >= SAT68K_WINDOW) return 0;
    const uint8_t *p = sat68k_ram(m) + a;
    *v = (uint16_t)(p[0] << 8 | p[1]);
    return 1;
}
static inline int m68k_direct_rd32(M68kMachine *m, uint32_t a, uint32_t *v) {
    if (a + 2u >= SAT68K_WINDOW) return 0;
    const uint8_t *p = sat68k_ram(m) + a;
    *v = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
    return 1;
}
static inline int m68k_direct_wr8(M68kMachine *m, uint32_t a, uint8_t v) {
    if (a >= SAT68K_WINDOW) return 0;
    sat68k_ram(m)[a] = v;
    return 1;
}
static inline int m68k_direct_wr16(M68kMachine *m, uint32_t a, uint16_t v) {
    if (a >= SAT68K_WINDOW) return 0;
    uint8_t *p = sat68k_ram(m) + a;
    p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v;
    return 1;
}
static inline int m68k_direct_wr32(M68kMachine *m, uint32_t a, uint32_t v) {
    if (a + 2u >= SAT68K_WINDOW) return 0;
    uint8_t *p = sat68k_ram(m) + a;
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
    return 1;
}

/* Every read bus cycle waits, wherever it goes. */
static inline void sat68k_wait(M68kMachine *m, unsigned reads) {
    m->cycles += reads * M68K_READ_WAIT(m);
    m->frame_cycles += reads * M68K_READ_WAIT(m);
}
static inline uint8_t m68k_rd8(M68kMachine *m, uint32_t a) {
    uint8_t v;
    a &= 0xffffffu;
    sat68k_wait(m, 1);
    return m68k_direct_rd8(m, a, &v) ? v : (uint8_t)sat68k_bus_read(m, a, 1);
}
static inline uint16_t m68k_rd16(M68kMachine *m, uint32_t a) {
    uint16_t v;
    a &= 0xffffffu;
    sat68k_wait(m, 1);
    return m68k_direct_rd16(m, a, &v) ? v : (uint16_t)sat68k_bus_read(m, a, 2);
}
static inline void m68k_wr8(M68kMachine *m, uint32_t a, uint8_t v) {
    a &= 0xffffffu;
    if (!m68k_direct_wr8(m, a, v)) sat68k_bus_write(m, a, 1, v);
}
static inline void m68k_wr16(M68kMachine *m, uint32_t a, uint16_t v) {
    a &= 0xffffffu;
    if (!m68k_direct_wr16(m, a, v)) sat68k_bus_write(m, a, 2, v);
}
#define M68K_BUS_LONG
static inline uint32_t m68k_rd32(M68kMachine *m, uint32_t a) {
    uint32_t v;
    if (m68k_direct_rd32(m, a & 0xffffffu, &v)) { sat68k_wait(m, 2); return v; }
    v = m68k_rd16(m, a);
    return v << 16 | m68k_rd16(m, a + 2u);
}
static inline void m68k_wr32(M68kMachine *m, uint32_t a, uint32_t v) {
    if (m68k_direct_wr32(m, a & 0xffffffu, v)) return;
    m68k_wr16(m, a, (uint16_t)(v >> 16));
    m68k_wr16(m, a + 2u, (uint16_t)v);
}

#include "m68k_ops.h"
#endif
