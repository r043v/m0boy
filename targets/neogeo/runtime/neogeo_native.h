#ifndef M0BOY_NEOGEO_NATIVE_H
#define M0BOY_NEOGEO_NATIVE_H

/* Generated 68000 entries use the same external bus and timing profile. */
#define MD_EXT_BUS
#define MD_FIXED_REGISTER_BIT_TIMING
#define MD_TRACE
#define MD_THREAD_LOCAL _Thread_local
#define md_trace ng_md_trace
#define md_full_read8 ng_md_unused_read8
#define md_full_read16 ng_md_unused_read16
#define md_full_write8 ng_md_unused_write8
#define md_full_write16 ng_md_unused_write16
#define md_rom ng_md_unused_rom
#define md_rom_size ng_md_unused_rom_size
#include "md_m68k_ops.h"
#include "neogeo.h"

int ng_native_main_mapped(const MdFull *cpu, uint32_t pc);
int ng_native_main(MdFull *cpu, uint32_t pc, uint16_t op);

/* DP_MD_STAR_TIME, read once by ng_native_init. */
extern uint8_t ng_star_time;
unsigned ng_star_cycles(uint16_t op, unsigned cycles);
void ng_native_init(void);

/* The head of every compiled instruction: inlined, so that its constant
 * opcode folds the timing tests away. */
static inline __attribute__((always_inline))
void ng_native_begin(MdFull *cpu, uint16_t op, unsigned cycles, unsigned fetched, uint32_t next)
{
    cpu->last_opcode = op;
    cpu->insn_cycles = cpu->cycles;
    if (__builtin_expect(ng_star_time, 0)) cycles = ng_star_cycles(op, cycles);
    if ((op & 0xf1f8u) == 0x5048u && cpu->mul_fixed) cycles = 4u;   /* MAME ALU profile: ADDQ.W #n,An costs 4 */
    md_spend(cpu, cycles);
    ++cpu->instructions;
    cpu->pc = next;
    md_trace.fetched = fetched;
}

/* Goes straight on to the compiled instruction at `next`: the CPU is there and
 * nothing is due before it starts. */
static inline __attribute__((always_inline)) int ng_chain(MdFull *cpu, uint32_t next)
{
    if (cpu->pc != next || (int32_t)(cpu->cycles - cpu->chain_end) >= 0) return 0;
    cpu->chain_at = cpu->cycles;   /* the rest of a chain is counted when it ends (ng_native_run) */
    return 1;
}

typedef unsigned (*NgNativeSoundRun)(z80_t *);
typedef struct {
    NgNativeSoundRun run;
    uint16_t length;
    uint8_t opcode;
} NgNativeSound;
NgNativeSound ng_native_sound(NgDomain domain, uint32_t offset);

/* The sound CPU's bus as chained code sees it: its fixed ROM window and its
 * RAM directly, the banked windows through the callbacks.  Nothing observes a
 * chain. */
typedef struct {
    const uint8_t *low;
    uint32_t low_size;
    uint8_t *ram;
} NgSoundBus;
extern _Thread_local NgSoundBus ng_sound_bus;
static inline __attribute__((always_inline)) uint8_t ng_z80_read(z80_t *cpu, uint16_t a)
{
    if (a >= 0xf800) return ng_sound_bus.ram[a & 0x7ff];
    if (a < ng_sound_bus.low_size) return ng_sound_bus.low[a];
    return cpu->read(cpu->user, a);
}
static inline __attribute__((always_inline)) void ng_z80_write(z80_t *cpu, uint16_t a, uint8_t v)
{
    (void)cpu;
    if (a >= 0xf800) ng_sound_bus.ram[a & 0x7ff] = v;   /* the rest of the map ignores writes */
}
unsigned ng_z80_chain_m(z80_t *cpu, uint64_t stop);
unsigned ng_z80_chain_sm1(z80_t *cpu, uint64_t stop);

#endif
