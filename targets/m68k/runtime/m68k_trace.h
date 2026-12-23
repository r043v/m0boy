/* Optional tracing hooks for host tools.  Compiled in only where the machine
 * defines M68K_TRACE; without it every call site folds to nothing.  Reads and
 * writes are the data-side bus accesses (instruction fetches are silenced by
 * `quiet`).  M68K_TRACE names an object whose type starts with these fields. */
#ifndef M0BOY_M68K_TRACE_H
#define M0BOY_M68K_TRACE_H
#include <stdint.h>

#define M68K_TRACE_FIELDS(Machine) \
    void *user; \
    void (*step)(void *user, Machine *m, uint32_t pc, uint16_t op); \
    void (*end)(void *user, Machine *m, uint32_t pc, uint32_t next_pc); /* after execute */ \
    void (*rd)(void *user, Machine *m, uint32_t addr, unsigned size); \
    void (*wr)(void *user, Machine *m, uint32_t addr, unsigned size, uint32_t value); \
    uint32_t fetched; /* extension bytes fetched by the current instruction */ \
    int quiet;        /* >0: instruction fetch in progress, do not report reads */ \
    /* set by the step hook: the hook already performed the instruction's \
     * effect (a high-level emulation of a device entry point); the dispatcher \
     * must not execute the fetched opcode, only its end hook and the idle scan */ \
    uint8_t handled;

#endif

/* The call sites; again at each inclusion, since M68K_TRACE may come later than the type. */
#undef M68K_T_RD
#undef M68K_T_WR
#undef M68K_QUIET
#undef M68K_UNQUIET
#undef M68K_FETCHED
#ifdef M68K_TRACE
#define M68K_T_RD(m, a, sz) do { if (M68K_TRACE.rd && !M68K_TRACE.quiet) M68K_TRACE.rd(M68K_TRACE.user, (m), (a), (sz)); } while (0)
#define M68K_T_WR(m, a, sz, v) do { if (M68K_TRACE.wr) M68K_TRACE.wr(M68K_TRACE.user, (m), (a), (sz), (v)); } while (0)
#define M68K_QUIET(x) (++M68K_TRACE.quiet, (x))
#define M68K_UNQUIET() (--M68K_TRACE.quiet)
#define M68K_FETCHED(n) (M68K_TRACE.fetched += (n))
#else
#define M68K_T_RD(m, a, sz) ((void)0)
#define M68K_T_WR(m, a, sz, v) ((void)0)
#define M68K_QUIET(x) (x)
#define M68K_UNQUIET() ((void)0)
#define M68K_FETCHED(n) ((void)0)
#endif
