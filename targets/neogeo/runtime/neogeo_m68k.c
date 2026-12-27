/* The Neo Geo's 68000: the shared interpreter on the board's bus, and the run loop. */
#include "neogeo_native.h"
#include "neogeo.h"
#if __has_include("m68k_interp.h")
#include "m68k_interp.h"
#else
#include "../../m68k/runtime/m68k_interp.h"
#endif

#ifdef NG_NATIVE
/* Region after region up to the end of the slice.  Returns 0 when nothing could run: the caller interprets one
 * instruction.  A loop that waits for an interrupt is left to the interpreter as soon as it is recognised.  The bank at
 * $200000 cannot change inside the slice: writing its register ends it. */
static int run_native(NgMain *n)
{
    if (ng_native_off) return 0;
    M68kMachine *m = &n->cpu;
    const uint32_t first = m->instructions;
    const int bank = ng68k_bank(m->user) == 0x100000u;
    int ran = 0;
    if (n->trace.end || m->wait.length) return 0;
    do {
        if ((m->pc >= 0x100000u && !bank) || !ng68k_native(m)) break;
        ran = 1;
        if (m->branch_at) {
            if (m->wait_ram) m68k_wait_branch(m, m->branch_at);
            m->branch_at = 0;
            if (m->wait.length) break;
        }
    } while (m->frame_cycles < m->slice_limit && !m->stopped && !m->fault);
    m->native_hits += m->instructions - first;
    return ran;
}
#else
static int run_native(NgMain *n) { (void)n; return 0; }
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
            if (!run_native(n)) {
                /* a wait loop the native code handed to the interpreter is not missing code */
                if (!m->wait.length) ng_cov_main((const NgMachine *)m->user, m->pc);
                m68k_step_interp(m);
            }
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
