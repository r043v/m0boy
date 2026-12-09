/* Compile the shared interpreter on an external bus, with private symbols.
 * Keeping the configuration in this translation unit lets all three builds
 * (Mega Drive, Saturn and Neo Geo) coexist in one executable. */
#define md_full_execute ng_md_execute
#define md_full_ext_reset ng_md_reset
#define md_full_ext_run ng_md_run
#define md_full_frame ng_md_unused_frame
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
#define MD_NATIVE_BUS_STEP ng_native_main
#endif
#include "../../megadrive/runtime/md_full_cpu.c"

#ifdef NG_NATIVE
void ng_native_begin(MdFull *cpu, uint16_t op, unsigned cycles, unsigned fetched, uint32_t next)
{
    cpu->last_opcode = op;
    cpu->insn_cycles = cpu->cycles;
    unsigned cyc = md_star_time() ? md_star_adjust(op, cycles) : cycles;
    if (cpu->mul_fixed && (op & 0xf1f8u) == 0x5048u) cyc = 4u;   /* MAME ALU profile: ADDQ.W #n,An costs 4 */
    md_spend(cpu, cyc);
    ++cpu->instructions;
    cpu->pc = next;
    md_trace.fetched = fetched;
}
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
    int before = md_cc(cpu, (unsigned)condition);
    uint16_t old = cpu->sr;
    for (unsigned delta = 1; delta < 16; ++delta) {
        cpu->sr = (uint16_t)(old ^ delta);
        if (md_cc(cpu, (unsigned)condition) != before) return 1;
    }
    cpu->sr = old;
    return 0;
}
