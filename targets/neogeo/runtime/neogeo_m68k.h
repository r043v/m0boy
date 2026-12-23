#ifndef M0BOY_NEOGEO_M68K_H
#define M0BOY_NEOGEO_M68K_H
/* The Neo Geo's 68000 under the shared runtime (targets/m68k/runtime, see m68k_cpu.h), for the interpreter
 * (neogeo_m68k.c), the board (neogeo.c, neogeo_bios_hle.c) and the C the recompiler writes (neogeo_native.h).
 *
 * Work RAM and the first MiB of the P ROM are read and written in place while the board opens their windows; the rest
 * of the map, and everything while an observer is attached, goes to neogeo.c.  No access waits. */
#include "neogeo.h"
#if __has_include("m68k_cpu.h")
#include "m68k_cpu.h"
#include "m68k_trace.h"
#else   /* built without targets/m68k/runtime on the include path */
#include "../../m68k/runtime/m68k_cpu.h"
#include "../../m68k/runtime/m68k_trace.h"
#endif

typedef M68kCpu M68kMachine;
#define m68k_execute ng68k_execute
#define m68k_step_interp ng68k_step_interp
#define m68k_idle ng68k_idle

typedef struct { M68K_TRACE_FIELDS(M68kCpu) } NgMainTrace;

/* The CPU and what its accesses look at first.  `cpu` stays the first field: the runtime only passes that pointer. */
typedef struct {
    M68kCpu cpu;             /* user: the NgMachine */
    uint8_t *ram;            /* work RAM, 64 KiB mirrored over $1xxxxx */
    const uint8_t *rom;      /* the P ROM, served past the vectors, which the BIOS can swap */
    uint32_t ram_page;       /* 1 while the RAM window is open, else no page number at all */
    uint32_t rom_len;        /* bytes from $80 where a word can be read; 0: closed */
    uint8_t mul_fixed;       /* MAME ALU profile: constant MULU/MULS/DIVU/DIVS, ADDQ.W #n,An at 4 */
    NgMainTrace trace;
} NgMain;
static inline NgMain *ng68k_main(M68kMachine *m) { return (NgMain *)(void *)m; }
#define NG68K_CLOSED 0x1000u

/* The rest of the bus (neogeo.c): 24-bit addresses, 1 or 2 bytes.  A write that may move an event, raise an interrupt
 * or switch a bank zeroes slice_limit: compiled code comes out after the instruction. */
uint32_t ng68k_bus_read(M68kMachine *m, uint32_t a, unsigned size);
void ng68k_bus_write(M68kMachine *m, uint32_t a, unsigned size, uint32_t v);
unsigned ng68k_irq(const NgMachine *board);                  /* the level asked for, 0 to 3 */
uint32_t ng68k_bank(const NgMachine *board);                 /* offset in the P ROM of what $200000 shows */
void ng68k_irq_taken(NgMachine *board, unsigned level);

void ng68k_reset(NgMain *n);
void ng68k_run(NgMain *n, uint32_t cycles);
int ng68k_invert(M68kMachine *m, int condition);

/* ---- Bus -------------------------------------------------------------- */
#define M68K_BUS_DIRECT
static inline int m68k_direct_rd8(M68kMachine *m, uint32_t a, uint8_t *v) {
    const NgMain *n = ng68k_main(m);
    if ((a >> 20) == n->ram_page) { *v = n->ram[a & 0xffffu]; return 1; }
    if (a - 0x80u < n->rom_len) { *v = n->rom[a]; return 1; }
    return 0;
}
static inline int m68k_direct_rd16(M68kMachine *m, uint32_t a, uint16_t *v) {
    const NgMain *n = ng68k_main(m);
    if ((a >> 20) == n->ram_page) { *v = (uint16_t)(n->ram[a & 0xffffu] << 8 | n->ram[(a + 1u) & 0xffffu]); return 1; }
    if (a - 0x80u < n->rom_len) { *v = (uint16_t)(n->rom[a] << 8 | n->rom[a + 1u]); return 1; }
    return 0;
}
static inline int m68k_direct_rd32(M68kMachine *m, uint32_t a, uint32_t *v) {
    const NgMain *n = ng68k_main(m);
    const uint8_t *p;
    if ((a >> 20) == n->ram_page && (a & 0xffffu) <= 0xfffcu) p = n->ram + (a & 0xffffu);
    else if (a >= 0x80u && a - 0x7eu < n->rom_len) p = n->rom + a;
    else return 0;
    *v = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
    return 1;
}
static inline int m68k_direct_wr8(M68kMachine *m, uint32_t a, uint8_t v) {
    const NgMain *n = ng68k_main(m);
    if ((a >> 20) != n->ram_page) return 0;
    n->ram[a & 0xffffu] = v;
    return 1;
}
static inline int m68k_direct_wr16(M68kMachine *m, uint32_t a, uint16_t v) {
    const NgMain *n = ng68k_main(m);
    if ((a >> 20) != n->ram_page) return 0;
    n->ram[a & 0xffffu] = (uint8_t)(v >> 8);
    n->ram[(a + 1u) & 0xffffu] = (uint8_t)v;
    return 1;
}
static inline int m68k_direct_wr32(M68kMachine *m, uint32_t a, uint32_t v) {
    const NgMain *n = ng68k_main(m);
    if ((a >> 20) != n->ram_page || (a & 0xffffu) > 0xfffcu) return 0;
    uint8_t *p = n->ram + (a & 0xffffu);
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
    return 1;
}

static inline uint8_t m68k_rd8(M68kMachine *m, uint32_t a) {
    uint8_t v;
    a &= 0xffffffu;
    return m68k_direct_rd8(m, a, &v) ? v : (uint8_t)ng68k_bus_read(m, a, 1);
}
static inline uint16_t m68k_rd16(M68kMachine *m, uint32_t a) {
    uint16_t v;
    a &= 0xffffffu;
    return m68k_direct_rd16(m, a, &v) ? v : (uint16_t)ng68k_bus_read(m, a, 2);
}
static inline void m68k_wr8(M68kMachine *m, uint32_t a, uint8_t v) {
    a &= 0xffffffu;
    if (!m68k_direct_wr8(m, a, v)) ng68k_bus_write(m, a, 1, v);
}
static inline void m68k_wr16(M68kMachine *m, uint32_t a, uint16_t v) {
    a &= 0xffffffu;
    if (!m68k_direct_wr16(m, a, v)) ng68k_bus_write(m, a, 2, v);
}
#define M68K_BUS_LONG
static inline uint32_t m68k_rd32(M68kMachine *m, uint32_t a) {
    uint32_t v;
    if (m68k_direct_rd32(m, a & 0xffffffu, &v)) return v;
    v = m68k_rd16(m, a);
    return v << 16 | m68k_rd16(m, a + 2u);
}
static inline void m68k_wr32(M68kMachine *m, uint32_t a, uint32_t v) {
    if (m68k_direct_wr32(m, a & 0xffffffu, v)) return;
    m68k_wr16(m, a, (uint16_t)(v >> 16));
    m68k_wr16(m, a + 2u, (uint16_t)v);
}

/* The sound CPU and the picture catch up to the start of the instruction that reaches them. */
#define M68K_INSN_CLOCK

/* ---- Time ------------------------------------------------------------- */
#define M68K_FIXED_BIT_TIME
#define M68K_MULU_TIME(m, src) (ng68k_main(m)->mul_fixed ? 16u : m68k_mulu_cycles(src))
#define M68K_MULS_TIME(m, src) (ng68k_main(m)->mul_fixed ? 16u : m68k_muls_cycles(src))
#define M68K_DIVU_TIME(m, dividend, src) (ng68k_main(m)->mul_fixed ? 140u : m68k_divu_cycles(dividend, src))
#define M68K_DIVS_TIME(m, dividend, src) (ng68k_main(m)->mul_fixed ? 158u : m68k_divs_cycles(dividend, src))
#define M68K_ADJUST(m, op, c) (((op) & 0xf1f8u) == 0x5048u && ng68k_main(m)->mul_fixed ? 4u : (c))

#define M68K_TRACE (ng68k_main(m)->trace)
#if __has_include("m68k_ops.h")
#include "m68k_ops.h"
#else
#include "../../m68k/runtime/m68k_ops.h"
#endif
#endif
