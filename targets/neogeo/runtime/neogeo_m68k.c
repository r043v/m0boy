/* The Neo Geo's 68000: the shared interpreter on the board's bus, and the run loop. */
#include "neogeo_native.h"
#ifdef NG_NATIVE
static int ng_native_run(M68kMachine *m, uint32_t pc, uint16_t op);
#define M68K_NATIVE_STEP ng_native_run
#endif
#if __has_include("m68k_interp.h")
#include "m68k_interp.h"
#else
#include "../../m68k/runtime/m68k_interp.h"
#endif

#ifdef NG_NATIVE
/* A compiled entry, then the rest of its chain.  A page function only follows
 * the successors it knows; returns, jumps, other pages, the instructions left
 * to the interpreter (MOVEM) and loop branches the wait detector already turned
 * down continue here, without going back to the scheduler. */
static int ng_native_run(M68kMachine *m, uint32_t pc, uint16_t op)
{
    const uint32_t first = m->instructions;
    uint32_t interpreted = 0;
    if (!ng_native_main(m, pc, op)) return 0;
    while (m->frame_cycles < m->slice_limit && !m->stopped && !m->fault) {
        if (m->branch_at) {
            if (m->wait.rejected[(m->branch_at >> 1) & 15u] != m->branch_at) break;
            m->branch_at = 0;
            m->chained = 1;   /* the step must not look at that branch again */
        }
        pc = m->pc;
        /* $00-$7f is the vector window, served by the step hook under HLE. */
        if (pc - 0x80u >= 0x100000u - 0x80u && !ng_native_main_mapped(m, pc)) break;
        m->insn_cycles = m->cycles;
        op = M68K_QUIET(m68k_rd16(m, pc));
        M68K_UNQUIET();
        if (ng_native_main(m, pc, op)) continue;
        m->fault_pc = pc;
        m->pc = pc + 2u;
        M68K_TRACE.fetched = 0;
        ++m->fallback_hits;
        ++interpreted;
        m68k_execute(m, op);
        if ((op & 0xf000u) == 0x6000u && m->pc <= pc && pc - m->pc < 48u) m->branch_at = pc;
    }
    /* The step counts the first instruction. */
    const uint32_t ran = m->instructions - first;
    if (ran > 1u) {
        m->chained = 1;
        m->native_hits += ran - 1u - interpreted;
    }
    return 1;
}
#endif

void ng68k_reset(NgMain *n)
{
    M68kMachine *m = &n->cpu;
    m->fault = m->stopped = 0;
    m->sr = 0x2700;
    m->usp = 0;
    m->a[7] = m68k_rd32(m, 0);
    m->pc = m68k_rd32(m, 4);
}

/* One instruction or one interrupt entry, then, in compiled code, every instruction that starts before `cycles` are
 * spent.  The slice is counted from zero, so frame_cycles never wraps. */
void ng68k_run(NgMain *n, uint32_t cycles)
{
    M68kMachine *m = &n->cpu;
    const uint32_t start = m->cycles;
    m->insn_cycles = start;
    do {
        const unsigned level = ng68k_irq(m->user);
        m->frame_cycles = 0;
        if (level > ((m->sr >> 8) & 7u)) {
            m68k_interrupt(m, level);
            ng68k_irq_taken(m->user, level);
        } else if (m->stopped) m68k_spend(m, 1);
        else {
            m->slice_limit = cycles;
            m68k_step_interp(m);
        }
    } while (m->cycles == start && !m->fault);   /* a BIOS service may take no time */
}

/* Changes the flags so that `condition` turns round; 0 when it cannot. */
int ng68k_invert(M68kMachine *m, int condition)
{
    if (condition < 2 || condition > 15) return 0;
    const int before = m68k_cc(m, (unsigned)condition);
    const uint16_t old = m->sr;
    for (unsigned delta = 1; delta < 16; ++delta) {
        m->sr = (uint16_t)(old ^ delta);
        if (m68k_cc(m, (unsigned)condition) != before) return 1;
    }
    m->sr = old;
    return 0;
}
