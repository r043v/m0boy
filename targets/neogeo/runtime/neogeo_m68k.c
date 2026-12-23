/* Compile the shared interpreter on an external bus, with private symbols.
 * Keeping the configuration in this translation unit lets all three builds
 * (Mega Drive, Saturn and Neo Geo) coexist in one executable. */
#define md_full_execute ng_md_execute
#define md_full_ext_reset ng_md_reset
#define md_full_ext_run ng_md_run
#define md_full_frame ng_md_unused_frame
#define md_full_frame_from ng_md_unused_frame_from
#define md_full_hash ng_md_unused_hash
#define md_full_idle ng_md_idle
#define md_full_step_interp ng_md_step
#define md_full_gens_dma_line ng_md_unused_dma_line
#define md_full_gens_dmaph ng_md_unused_dmaph
#define md_full_gens_trip ng_md_unused_trip
#define md_full_render_line ng_md_unused_render
#define md_full_sound_frame ng_md_unused_sound_frame
#define md_full_sound_line ng_md_unused_sound_line
#define md_full_step_native ng_md_step
#include "neogeo_native.h"
#ifdef NG_NATIVE
#define MD_NATIVE_BUS_STEP ng_native_run
static int ng_native_run(MdFull *m, uint32_t pc, uint16_t op);
#endif
#include "../../megadrive/runtime/md_full_cpu.c"

#ifdef NG_NATIVE
/* A compiled entry, then the rest of its chain.  A page function only follows
 * the successors it knows; returns, jumps, other pages, the instructions left
 * to the interpreter (MOVEM) and loop branches the wait detector already turned
 * down continue here, without going back to the scheduler. */
static int ng_native_run(MdFull *m, uint32_t pc, uint16_t op)
{
    const uint32_t first = m->instructions;
    uint32_t interpreted = 0;
    if (!ng_native_main(m, pc, op)) return 0;
    while ((int32_t)(m->cycles - m->chain_end) < 0 && !m->stopped && !m->fault) {
        if (m->branch_at) {
            if (m->wait_ram && m->wait.rejected[(m->branch_at >> 1) & 15u] != m->branch_at) break;
            m->branch_at = 0;
            m->chained = 1;   /* the step must not look at that branch again */
        }
        pc = m->pc;
        /* $00-$7f is the vector window, served by the step hook under HLE. */
        if (pc - 0x80u >= 0x100000u - 0x80u && !ng_native_main_mapped(m, pc)) break;
        op = M68K_QUIET(m68k_rd16(m, pc));
        M68K_UNQUIET();
        m->chain_at = m->cycles;
        if (ng_native_main(m, pc, op)) continue;
        m->fault_pc = pc;
        m->pc = pc + 2u;
        md_trace.fetched = 0;
        ++m->fallback_hits;
        ++interpreted;
        md_full_execute(m, op);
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

uint8_t ng_star_time;
unsigned ng_star_cycles(uint16_t op, unsigned cycles) { return md_star_adjust(op, cycles); }
void ng_native_init(void) { ng_star_time = (uint8_t)md_star_time(); }
#endif

const uint8_t ng_md_unused_rom[1] = {0};
const uint32_t ng_md_unused_rom_size = 0;
uint8_t md_full_read8(MdFull *m, uint32_t a) { (void)m; (void)a; return 0xff; }
uint16_t md_full_read16(MdFull *m, uint32_t a) { (void)m; (void)a; return 0xffff; }
void md_full_write8(MdFull *m, uint32_t a, uint8_t v) { (void)m; (void)a; (void)v; }
void md_full_write16(MdFull *m, uint32_t a, uint16_t v) { (void)m; (void)a; (void)v; }
uint32_t md_full_gens_dma_line(MdFull *m) { (void)m; return 0; }
int md_full_gens_dmaph(void) { return 0; }
void md_full_gens_trip(MdFull *m, uint32_t pc) { (void)m; (void)pc; }
void md_full_render_line(const MdFull *m, unsigned y, uint32_t *row) { (void)m; (void)y; (void)row; }
void md_full_sound_frame(MdFull *m) { (void)m; }
void md_full_sound_line(MdFull *m, unsigned line) { (void)m; (void)line; }

int ng_md_invert(MdFull *cpu, int condition)
{
    if (condition < 2 || condition > 15) return 0;
    int before = m68k_cc(cpu, (unsigned)condition);
    uint16_t old = cpu->sr;
    for (unsigned delta = 1; delta < 16; ++delta) {
        cpu->sr = (uint16_t)(old ^ delta);
        if (m68k_cc(cpu, (unsigned)condition) != before) return 1;
    }
    cpu->sr = old;
    return 0;
}
