#include "saturn_devices.h"
#include "saturn_scudsp.h"
#include "saturn_hle.h"
#if __has_include("saturn_blocks.inc")
#include "saturn_hle_internal.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>

// Cached diagnostic switch: the backup RAM window is read on the hot bus path, so getenv() must not run per access.
static int bup_trace(void)
{
    static int on = -1;
    if (on < 0) on = getenv("DEEPEEL_SAT_BUPTRACE") != NULL;
    return on;
}
#include <stdlib.h>
#include <string.h>

#include <stdbool.h>

// SH-1/SH-2/SH-DSP Software Manual, REJ09B0171-0500O.
#define SR_MASK 0x3f3u
#define T_BIT 1u
#define S_BIT 2u
#define Q_BIT 0x100u
#define M_BIT 0x200u

static int32_t sign_extend(uint32_t value, unsigned bits)
{
    const uint32_t sign = 1u << (bits - 1);
    return (int32_t)(value ^ sign) - (int32_t)sign;
}

static SaturnInsn decode_slow(uint16_t op)
{
    const unsigned n = (op >> 8) & 15, key = op >> 8, group = op >> 12, low = op & 15;
    SaturnInsn i = { .kind = SATURN_SEQ };
    if (group == 10 || group == 11) {
        i.kind = group == 10 ? SATURN_BRANCH : SATURN_CALL;
        i.delay = 1;
        i.displacement = sign_extend(op & 0xfff, 12) * 2;
    } else if (key == 0x89 || key == 0x8b || key == 0x8d || key == 0x8f) {
        i.kind = SATURN_CONDITIONAL;
        i.delay = (key & 4) != 0;
        i.displacement = sign_extend(op & 255, 8) * 2;
    } else if ((op & 0xf0ff) == 0x402b || (op & 0xf0ff) == 0x400b ||
               (op & 0xf0ff) == 0x0023 || (op & 0xf0ff) == 0x0003) {
        i.kind = (op & 0x20) ? SATURN_INDIRECT : SATURN_CALL;
        i.reg = n;
        i.delay = 1;
        i.relative = group == 0;
    } else if (op == 0x000b || op == 0x002b) {
        i.kind = SATURN_RETURN;
        i.delay = 1;
    } else if (key == 0xc3) {
        i.kind = SATURN_TRAP;
    } else if (op == 0x001b) {
        i.kind = SATURN_HALT;
    } else {
        bool valid;
        switch (group) {
        case 0:
            valid = (low >= 4 && low <= 7) || (low >= 12) ||
                    ((low == 2 || low == 10) && (op & 0xf0) <= 0x20) ||
                    (op & 0xf0ff) == 0x0029 || op == 0x0008 || op == 0x0018 ||
                    op == 0x0028 || op == 0x0019 || op == 0x0009;
            break;
        case 2: valid = low != 3; break;
        case 3: valid = low != 1 && low != 9; break;
        case 4:
            switch (op & 255) {
            case 0x00: case 0x01: case 0x02: case 0x03: case 0x04: case 0x05:
            case 0x06: case 0x07: case 0x08: case 0x09: case 0x0a: case 0x0e:
            case 0x10: case 0x11: case 0x12: case 0x13: case 0x15: case 0x16:
            case 0x17: case 0x18: case 0x19: case 0x1a: case 0x1b: case 0x1e:
            case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: case 0x25:
            case 0x26: case 0x27: case 0x28: case 0x29: case 0x2a: case 0x2e:
                valid = true; break;
            default: valid = low == 15; break;
            }
            break;
        case 8: valid = n == 0 || n == 1 || n == 4 || n == 5 || n == 8; break;
        case 15: valid = false; break;
        default: valid = true; break;
        }
        if (!valid) i.kind = SATURN_INVALID;
    }
    return i;
}

// decode is a pure function of the opcode: a 64K-entry table, filled once before main, replaces it on the hot path.
static SaturnInsn decode_table[65536];
__attribute__((constructor(101))) static void decode_table_init(void)
{
    for (unsigned op = 0; op < 65536; op++) decode_table[op] = decode_slow((uint16_t)op);
}

SaturnInsn saturn_decode(uint16_t op)
{
    return decode_table[op];
}

// The per-step opcode predicates folded into one byte per opcode (64 KB instead of the 12-byte decode entries and a chain of
// mask compares): fetch-skip class, the DLYIDIF classes, the multiplier-pipeline class and the extra states.  Filled once.
enum { OPF_DLY_SPECIAL = 1, OPF_DLY_MUL = 2, OPF_UNCOND_DELAY = 4, OPF_MUL16 = 8, OPF_EXTRA_SHIFT = 4, OPF_INTDIS = 0x80 };
static uint8_t op_flags[65536];
static inline int sh2_is_dly_mul(uint16_t op);
static inline int sh2_is_dly_special(uint16_t op);

// SH-2 timing profile, selected at build time for movie compatibility (docs/cpu/SH2.md).
// 0 (default): hardware -- the SH7604 pipeline costs plus the shared bus and the cache.
// 1 Saturnus, 2 Ymir, 3 Yabause: reproduce the per-operation costs of the emulator a
// movie was recorded on.  Nothing selects a profile by itself; the host build does.
#ifndef SAT_COMPAT_PROFILE
#define SAT_COMPAT_PROFILE 0
#endif

// The compiled timing profile (0 hardware, 1 Saturnus, 2 Ymir, 3 Yabause).
unsigned saturn_sh2_profile(void) { return SAT_COMPAT_PROFILE; }

// Extra states beyond the base one for the non-branch operations an oracle charges more for.
unsigned saturn_sh2_extra_cycles(uint16_t op)
{
#if SAT_COMPAT_PROFILE == 1
    if ((op & 0xf00fu) == 0x000fu || (op & 0xf00fu) == 0x400fu) return 1;   // MAC.L/MAC.W: Saturnus adds timestamp++
    if ((op & 0xff00u) == 0xcc00u || (op & 0xff00u) == 0xcd00u ||
        (op & 0xff00u) == 0xce00u || (op & 0xff00u) == 0xcf00u) return 2;  // GBR RMW/TST: read++ write++
    return 0;
#elif SAT_COMPAT_PROFILE == 2
    switch (op & 0xF00F) {
    case 0x0007: return 2;                      // MUL.L 3
    case 0x300D: case 0x3005: return 1;         // DMULS.L / DMULU.L 2
    default: break;
    }
    if ((op & 0xF0FF) == 0x401B) return 3;      // TAS.B 4 (+ access)
    if ((op & 0xFF00) == 0xC300) return 4;      // TRAPA 5 (+ 3 accesses, as Ymir)
    return 0;
#elif SAT_COMPAT_PROFILE == 3
    switch (op & 0xF00F) {
    case 0x0007: return 1;                      // MUL.L 2
    case 0x300D: case 0x3005: return 1;         // DMULS.L / DMULU.L 2
    default: break;
    }
    if ((op & 0xF0FF) == 0x401B) return 3;      // TAS.B 4
    if ((op & 0xFF00) == 0xC300) return 7;      // TRAPA 8
    if (op == 0x002B) return 1;                 // RTE 4 (the delay slot is charged by the step)
    return 0;
#else
    if ((op & 0xF0FF) == 0x401B) return 3;      // TAS.B 4 (+ access)
    if ((op & 0xFF00) == 0xC300) return 4;      // TRAPA 5 (+ 3 accesses, as Ymir)
    if ((op & 0xF00F) == 0x000F || (op & 0xF00F) == 0x400F) return 1;   // MAC.L/MAC.W: Saturnus timestamp++
    if ((op & 0xFF00) == 0xCC00 || (op & 0xFF00) == 0xCD00 ||
        (op & 0xFF00) == 0xCE00 || (op & 0xFF00) == 0xCF00) return 2;  // GBR read/write extra states
    return 0;
#endif
}

static inline int sh2_is_dly_mul(uint16_t op)
{
    const uint16_t m = (uint16_t)(op & 0xf00fu);
    return m == 0x0007u || m == 0x300du || m == 0x3005u;
}

// Saturnus PART_OP_INTDIS instructions (STC/STS/LDC/LDS and .L forms): the next instruction
// must not accept an interrupt, like the hardware delay slot of these register transfers.
static inline int sh2_is_intdis(uint16_t op)
{
    const unsigned hi = op >> 8, lo = op & 0xffu;
    if ((hi & 0xf0u) == 0x40u)
        switch (lo & 0x0fu) {
        case 0x2u: case 0x3u: case 0x6u: case 0x7u: case 0xau: case 0xeu: return 1;
        default: break;
        }
    if ((hi & 0xf0u) == 0x00u) {
        const unsigned l = lo & 0x0fu;
        if (l == 0x2u || l == 0xau) return 1;
    }
    return 0;
}

// Saturnus BEGIN_OP_DLYIDIF register transfers (STC/STS/LDC/LDS and .L forms): the body runs
// before the next FetchIF, so a store's own MA_until deadline stalls that fetch.  LDS.L is the
// exception: its MemRead follows PART_OP_INTDIS, so its data read sees the post-FetchIF time
// and does not need the delayed body ordering here.
static inline int sh2_is_dly_special(uint16_t op)
{
    return sh2_is_intdis(op) && (op & 0xf00fu) != 0x4006u;
}

__attribute__((constructor(102))) static void op_flags_init(void)
{
    for (unsigned op = 0; op < 65536; op++) {
        const SaturnInsn i = decode_table[op];
        const uint16_t mop = (uint16_t)(op & 0xf00fu);
        unsigned f = 0;
        if (sh2_is_intdis((uint16_t)op)) f |= OPF_INTDIS;
        if (sh2_is_dly_special((uint16_t)op)) f |= OPF_DLY_SPECIAL;
        if (sh2_is_dly_mul((uint16_t)op)) f |= OPF_DLY_MUL;
        if (i.delay && i.kind != SATURN_CONDITIONAL) f |= OPF_UNCOND_DELAY;
        if (mop == 0x200fu || mop == 0x200eu) f |= OPF_MUL16;
        f |= saturn_sh2_extra_cycles((uint16_t)op) << OPF_EXTRA_SHIFT;   // at most 7 in every profile
        op_flags[op] = (uint8_t)f;
    }
}

// The folded flags of one opcode, for m0recomp (recompiler/src/saturn_code.h): the generator
// prints them as constants in the recompiled runs.  Bits as op_flags: 1 the DLYIDIF register
// transfers, 2 and 8 the multiplier pipeline classes, 4..7 the extra states.
unsigned saturn_op_flags(unsigned op) { return op_flags[op & 0xffffu]; }

// Whether a sequential opcode may reach the bus: a recompiled run goes on after it only when
// the access stayed in the work RAM and nothing observable changed.
int saturn_op_uses_bus(unsigned op)
{
    const unsigned n = (op >> 8) & 15, low = op & 15;
    switch (op >> 12) {
    case 0: return (low >= 4 && low <= 6) || low >= 12;                   // R0-indexed stores and loads, MAC.L
    case 1: case 5: case 9: case 13: return 1;                             // MOV.L stores and loads
    case 2: case 6: return low <= 6;                                       // MOV.B/W/L stores and loads
    case 4: return low == 2 || low == 3 || low == 6 || low == 7 || low == 15 || (op & 255) == 0x1b;   // STC.L, LDC.L, LDS.L, STS.L, MAC.W, TAS
    case 8: return n <= 1 || (n >= 4 && n <= 6);                           // R0-indexed stores and loads
    case 12: return n <= 6 || n >= 12;                                     // GBR stores, loads and read-modify-write
    }
    return 0;
}

// States a branch step owes, delay-slot instruction included.
#if SAT_COMPAT_PROFILE == 1
#define SH2_COND_DELAY_TAKE 2
#define SH2_COND_DELAY_NOT  1
#define SH2_COND_TAKE       1
#define SH2_BRANCH_DELAY    2
#elif SAT_COMPAT_PROFILE == 3
#define SH2_COND_DELAY_TAKE 4
#define SH2_COND_DELAY_NOT  2
#define SH2_COND_TAKE       4
#define SH2_BRANCH_DELAY    3
#else
#define SH2_COND_DELAY_TAKE 3
#define SH2_COND_DELAY_NOT  2
#define SH2_COND_TAKE       3
#define SH2_BRANCH_DELAY    3
#endif

// States a branch step owes for `op`, delay-slot instruction included.  `taken`
// only matters for the conditional branches; the caller has decoded the opcode.
unsigned saturn_sh2_branch_states(uint16_t op, int taken)
{
    const SaturnInsn i = saturn_decode(op);
    if (i.kind != SATURN_CONDITIONAL) return i.delay ? SH2_BRANCH_DELAY : 1;
    if (i.delay) return taken ? SH2_COND_DELAY_TAKE : SH2_COND_DELAY_NOT;
    return taken ? SH2_COND_TAKE : 1;
}

static void set_t(SaturnCpu *c, bool t)
{
    c->sr = (c->sr & ~T_BIT) | (uint32_t)t;
}

static void observed(Saturn *s, SaturnAccess access, uint32_t addr, uint8_t value)
{
    if (s->observe) s->observe(s->user, access, addr, value);
}

static inline const uint8_t *work_ram(const Saturn *s, uint32_t addr)
{
    const uint32_t p = saturn_bus_address(addr);
    if (p - SATURN_WRAM_H < SATURN_WRAM_SIZE)
        return s->state.wram + SATURN_WRAM_SIZE + (p - SATURN_WRAM_H);
    if (p - SATURN_WRAM_L < SATURN_WRAM_SIZE)
        return s->state.wram + (p - SATURN_WRAM_L);
    return NULL;
}

// The work RAM halfword of an even PC: the high half first, then the low one; UINT32_MAX elsewhere.
static inline uint32_t code_slot_index(uint32_t pc)
{
    const uint32_t a = saturn_bus_address(pc);
    if ((pc & 1u) || a - SATURN_WRAM_H >= SATURN_WRAM_SIZE) return a - SATURN_WRAM_L < SATURN_WRAM_SIZE ? (SATURN_WRAM_SIZE >> 1) + ((a - SATURN_WRAM_L) >> 1) : UINT32_MAX;
    return (a - SATURN_WRAM_H) >> 1;
}

#ifdef SATURN_CODE_PROFILE
/* Diagnostic build (-DSATURN_CODE_PROFILE, SATURN_CODE_PROFILE=file in the host): one v1 row per
 * executed instruction of either SH-2, with the 16 bytes seen first: a later overlay at the same
 * address keeps the old row, and the generated guard then hands the address to the interpreter. */
struct CodeSample { uint32_t hits; uint8_t code[16]; };
static struct CodeSample *code_samples;
static FILE *code_file;

static void code_sample(const Saturn *s, uint32_t pc, const uint8_t *bytes)
{
    const uint32_t slot = code_slot_index(pc);
    if (slot == UINT32_MAX || !code_samples) return;
    struct CodeSample *b = &code_samples[slot];
    if (!b->hits) {   // never read past the work RAM: the last halfwords see a short tail
        const uint32_t left = SATURN_WRAM_SIZE - (saturn_bus_address(pc) & (SATURN_WRAM_SIZE - 1u));
        memset(b->code, 0, 16);
        memcpy(b->code, bytes, left < 16u ? left : 16u);
    }
    if (b->hits != UINT32_MAX) b->hits++;
}

static void code_profile_save(void)
{
    if (!code_file) return;
    fseek(code_file, 0, SEEK_SET);
    fprintf(code_file, "# deepeel saturn coverage v1: bank offset flags hits @address ~context\n");
    for (uint32_t i = 0; i < SATURN_WRAM_SIZE; i++) {
        const struct CodeSample *b = &code_samples[i];
        if (!b->hits) continue;
        const uint32_t pc = i < (SATURN_WRAM_SIZE >> 1) ? SATURN_WRAM_H + 2u * i : SATURN_WRAM_L + 2u * (i - (SATURN_WRAM_SIZE >> 1));
        unsigned long long hi = 0, lo = 0;
        for (unsigned j = 0; j < 8; j++) hi = hi << 8 | b->code[j];
        for (unsigned j = 8; j < 16; j++) lo = lo << 8 | b->code[j];
        fprintf(code_file, "%02x %04x 21 %u @%08x ~%016llx ~%016llx\n",
                pc >> 14, pc & 0x3fffu, b->hits, pc, hi, lo);
    }
    fclose(code_file);
    free(code_samples);
}

void saturn_code_profile(const char *path)
{
    if (code_samples) return;
    code_samples = calloc(SATURN_WRAM_SIZE, sizeof *code_samples);
    code_file = fopen(path, "r+");
    if (code_file) {   // merge the rows of the earlier runs
        char line[256];
        if (fgets(line, sizeof line, code_file) && strstr(line, "coverage v1") && strstr(line, "saturn")) {
            while (fgets(line, sizeof line, code_file)) {
                unsigned bank, off, flags; unsigned long long hits, c0, c1; char *a, *b;
                if (sscanf(line, "%x %x %x %llu", &bank, &off, &flags, &hits) != 4) continue;
                if (flags & 0xc0u) continue;
                a = strchr(line, '~'); if (!a || sscanf(a + 1, "%llx", &c0) != 1) continue;
                b = strchr(a + 1, '~'); if (!b || sscanf(b + 1, "%llx", &c1) != 1) continue;
                a = strchr(line, '@');
                const uint32_t pc = a && sscanf(a + 1, "%x", &off) == 1 ? off : (bank << 14 | (off & 0x3fffu));
                const uint32_t slot = code_slot_index(pc);
                if (slot == UINT32_MAX || (pc & 1u)) continue;
                struct CodeSample *s = &code_samples[slot];
                if (!s->hits) {
                    for (unsigned j = 0; j < 8; j++) { s->code[j] = (uint8_t)(c0 >> (8u * (7u - j))); s->code[8 + j] = (uint8_t)(c1 >> (8u * (7u - j))); }
                }
                const uint64_t sum = (uint64_t)s->hits + hits;
                s->hits = sum > UINT32_MAX ? UINT32_MAX : (uint32_t)sum;
            }
        }
        if (!freopen(path, "w", code_file)) code_file = NULL;
    } else code_file = fopen(path, "w");
    if (code_file) atexit(code_profile_save);
}
#else
static inline void code_sample(const Saturn *s, uint32_t pc, const uint8_t *bytes) { (void)s; (void)pc; (void)bytes; }
#endif

// Whether any interrupt source could be taken at some SR level: games leave sources pending that the SCU mask (IMS)
// hides for good, or a timer request whose priority is 0.  Nothing but a bus access or a device tick changes the
// answer, so it filters saturn_irq_ready and lets chain() run without looking again.
static inline int irq_possible(const Saturn *s)
{
    const uint8_t *chip = s->sh->onchip, *scu = s->state.scu + 0xa0;
    const uint32_t ims = (uint32_t)scu[0] << 24 | (uint32_t)scu[1] << 16 | (uint32_t)scu[2] << 8 | scu[3];
    const uint32_t internal = 7u << SATURN_IRQ_WDT | 1u << SATURN_IRQ_FRT_ICI |
                              1u << SATURN_IRQ_SLAVE_VBLANK | 1u << SATURN_IRQ_SLAVE_HBLANK | 1u << SATURN_IRQ_DIVU;
    // EXT0 and the sprite draw end are masked by IMS bits 15 and 13, not by their own number
    const uint32_t seen = ((~ims | internal) & ~(1u << SATURN_IRQ_EXT0 | 1u << SATURN_IRQ_SPRITE)) |
                          (~ims & 0x8000u) << (SATURN_IRQ_EXT0 - 15) | (~ims & 0x2000u) << (SATURN_IRQ_SPRITE - 13);
    return (s->sh->irq_pending & seen) || s->state.scu_isource || ((chip[0x10] & chip[0x11] & 0x0e) && (chip[0x60] & 15));
}

// The cycles owed are the master's: the slave steps aside (the master is selected) while its devices are ticked.
static __attribute__((noinline)) void flush_owed(Saturn *s)
{
    const unsigned c = s->owed;
    const uint8_t slave = s->state.in_slave;
    if (slave) saturn_select(s, 0);
    s->owed = 0;
    s->flushes++;
    saturn_devices_tick(s, c);
    if (slave) saturn_select(s, 1);
}

// An access outside the work RAM can observe or change device state: bring the devices up to date first and make the
// instruction end with a tick of its own, exactly what a tick per instruction did.
static inline void time_sync(Saturn *s)
{
    if (s->owed) flush_owed(s);
    s->deadline = 0;
}

// The same before a bus access: the slave's own on-chip registers are always up to date.
static inline void bus_sync(Saturn *s, uint32_t addr)
{
    if (s->in_dmac) return;   // a DMAC access is part of a transfer already priced in bus cycles
    if (!(s->state.in_slave && addr >= SATURN_ONCHIP_BASE)) time_sync(s);
}

// A misaligned data access is a CPU address error on the SH-2: the bus still performs the access with the low address
// bits ignored, and the exception (vector 9) is taken at the instruction boundary.  A DMA transfer raising it instead
// keeps the historical halt (the DMA address error is its own exception, not modelled yet).
static int bus_misaligned(Saturn *s, uint32_t *addr, unsigned width)
{
    if (!(*addr & (width - 1))) return 0;
    if (s->in_dmac) {
        s->sh->cpu.stop = SATURN_ADDRESS_ERROR;
        return 1;
    }
    if (getenv("DEEPEEL_SAT_ADDRERRDBG"))
        { const SaturnCpu *dc = &s->sh->cpu;
          fprintf(stderr, "addrerr f=%llu cpu=%u pc=%08x addr=%08x w=%u op=%04x r0=%08x r1=%08x r2=%08x r3=%08x r4=%08x r5=%08x r6=%08x r7=%08x r8=%08x r9=%08x r10=%08x r11=%08x r12=%08x r13=%08x r14=%08x r15=%08x\n",
                (unsigned long long)s->state.frame, s->state.in_slave ? 1u : 0u,
                (unsigned)dc->pc, (unsigned)*addr, width, (unsigned)dc->fault_opcode,
                dc->r[0], dc->r[1], dc->r[2], dc->r[3], dc->r[4], dc->r[5], dc->r[6], dc->r[7],
                dc->r[8], dc->r[9], dc->r[10], dc->r[11], dc->r[12], dc->r[13], dc->r[14], dc->r[15]); }
    *addr &= ~(uint32_t)(width - 1);
    if (!s->sh->cpu.addr_err_pending) {
        s->sh->cpu.addr_err_pending = 1;
        s->sh->cpu.addr_err_pc = s->sh->cpu.pc;
    }
    return 0;
}

enum {
    FRC_HIGH = 0xfffffe12u,
    FRC_LOW = 0xfffffe13u,
    FRT_TEMP = 0x3c, // private scratch in the on-chip state, outside the FRT register range
};

// Diagnostic: DEEPEEL_SAT_BBUSDBG=1 counts CPU B-bus accesses per frame by region and width.
static unsigned long long bbus_c[3][2][3], bbus_slave_w[3][3];
static int bbus_f = -1, bbus_dbg = -1;
static void bbus_count(const Saturn *s, uint32_t addr, int write, unsigned width)
{
    if (bbus_dbg < 0) bbus_dbg = getenv("DEEPEEL_SAT_BBUSDBG") != NULL;
    if (!bbus_dbg) return;
    const uint32_t p = saturn_physical(addr);
    const int r = p - 0x05a00000u < 0x00200000u ? 0 : p - 0x05c00000u < 0x00180000u ? 1 : p - 0x05e00000u < 0x001c0000u ? 2 : -1;
    const unsigned w = width == 1 ? 0 : width == 2 ? 1 : width == 4 ? 2 : 3;
    if (r < 0 || w > 2) return;
    const int f = (int)s->state.frame;
    if (f != bbus_f) {
        if (bbus_f >= 0) {
            fprintf(stderr, "dpbbus f=%d vdp1 r=%llu/%llu/%llu w=%llu/%llu/%llu vdp2 r=%llu/%llu/%llu w=%llu/%llu/%llu scsp r=%llu/%llu/%llu w=%llu/%llu/%llu\n", bbus_f,
                bbus_c[1][0][0],bbus_c[1][0][1],bbus_c[1][0][2], bbus_c[1][1][0],bbus_c[1][1][1],bbus_c[1][1][2],
                bbus_c[2][0][0],bbus_c[2][0][1],bbus_c[2][0][2], bbus_c[2][1][0],bbus_c[2][1][1],bbus_c[2][1][2],
                bbus_c[0][0][0],bbus_c[0][0][1],bbus_c[0][0][2], bbus_c[0][1][0],bbus_c[0][1][1],bbus_c[0][1][2]);
            if (bbus_slave_w[0][0] || bbus_slave_w[0][1] || bbus_slave_w[0][2] || bbus_slave_w[1][0] || bbus_slave_w[1][1] || bbus_slave_w[1][2] || bbus_slave_w[2][0] || bbus_slave_w[2][1] || bbus_slave_w[2][2])
                fprintf(stderr, "dpbbus-slave f=%d vdp1=%llu/%llu/%llu vdp2=%llu/%llu/%llu scsp=%llu/%llu/%llu\n", bbus_f,
                    bbus_slave_w[1][0],bbus_slave_w[1][1],bbus_slave_w[1][2], bbus_slave_w[2][0],bbus_slave_w[2][1],bbus_slave_w[2][2],
                    bbus_slave_w[0][0],bbus_slave_w[0][1],bbus_slave_w[0][2]);
        }
        memset(bbus_c, 0, sizeof bbus_c); memset(bbus_slave_w, 0, sizeof bbus_slave_w); bbus_f = f;
    }
    bbus_c[r][write ? 1 : 0][w]++;
    if (write && s->state.in_slave) bbus_slave_w[r][w]++;
}

static unsigned bbus_read_cost(uint32_t addr)
{
    // Saturnus SCU_FromSH2_BusRW_DB performs two 16-bit B-bus cycles for every SH-2 read, whatever
    // the CPU access width: SCSP 2 x 24, VDP1 2 x 14, VDP2 2 x 20 (scu.inc BBusRW_DB).
    const uint32_t p = saturn_physical(addr);
    if (p - 0x05a00000u < 0x00200000u) return 48;
    if (p - 0x05c00000u < 0x00180000u) return 28;
    if (p - 0x05e00000u < 0x001c0000u) return 40;
    return 0;
}

// The hardware model charges a CPU B-bus write for the bus time it occupies (Sega VDP1 manual p.19:
// an arbitrated access can wait more than ten cycles; VDP2 manual 3.3: writes use a buffer and wait
// for their slot; SCU manual: the B-bus is 16 bits wide, so a 32-bit store is two beats).  The
// per-region costs are the Saturnus oracle's BBusRW_DB values (VDP1 11, VDP2 5, SCSP 19/13); movie
// compatibility for Saturnus (SAT_COMPAT_PROFILE 1) keeps its own calibrated patch instead.
#ifndef SAT_BBUS_WRITE_TICKS
#define SAT_BBUS_WRITE_TICKS (SAT_COMPAT_PROFILE == 0)
#endif
static unsigned bbus_write_wait(uint32_t addr, unsigned width)
{
    const uint32_t p = saturn_physical(addr);
    if (p - 0x05a00000u < 0x00200000u) return width == 4 ? 32u : 19u;
    if (p - 0x05c00000u < 0x00180000u) return 11u;
    if (p - 0x05e00000u < 0x001c0000u) return 5u;
    return 0;
}
// Shared SH-2 bus and SH7604 cache (Saturnus ss.cpp BusRW, sh7095.inc): a work RAM read costs 7 bus clocks, a
// write 4 (rounded up to a four-clock boundary), one 16-byte line fill costs 7.  A cache hit costs nothing.  The
// bus clock is global, so a slave access delays the master and vice versa.
#define CACHE_TAG_MASK (0x7FFFFu << 10)

// SH7604 replacement state (Saturnus sh7095.inc LRU_Update_Tab / LRU_Replace_Tab).
static const struct { uint8_t and_mask, or_mask; } lru_update[4] = {
    { (1u << 2) | (1u << 1) | (1u << 0), (0u << 5) | (0u << 4) | (0u << 3) },
    { (1u << 4) | (1u << 3) | (1u << 0), (1u << 5) | (0u << 2) | (0u << 1) },
    { (1u << 5) | (1u << 3) | (1u << 1), (1u << 4) | (1u << 2) | (0u << 0) },
    { (1u << 5) | (1u << 4) | (1u << 2), (1u << 3) | (1u << 1) | (1u << 0) },
};
static const int8_t lru_replace[64] = {
    0x03, 0x02, -1, 0x02, 0x03, -1, 0x01, 0x01, -1, 0x02, -1, 0x02, -1, -1, 0x01, 0x01,
    0x03, -1, -1, -1, 0x03, -1, 0x01, 0x01, -1, -1, -1, -1, -1, -1, 0x01, 0x01,
    0x03, 0x02, -1, 0x02, 0x03, -1, -1, -1, -1, 0x02, -1, 0x02, -1, -1, -1, -1,
    0x03, -1, -1, -1, 0x03, -1, -1, -1, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
static void cache_lru_hit(SaturnCacheSet *line, unsigned way)
{
    line->lru = (uint8_t)((line->lru & lru_update[way].and_mask) | lru_update[way].or_mask);
}

static inline int cache_enabled(const Saturn *s) {
    static int nocache = -1;
    if (nocache < 0) { const char *e = getenv("DEEPEEL_SAT_NOCACHE"); nocache = e && atoi(e); }
    if (nocache) return 0;
    return (s->sh->onchip[0x92] & 1u) != 0;
}

static inline int cache_tag_matches(uint32_t tag, uint32_t addr)
{
    return (tag & 1u) && (tag & CACHE_TAG_MASK) == (addr & CACHE_TAG_MASK);
}

static inline void cache_invalidate(SaturnCache *c, uint32_t addr)
{
    SaturnCacheSet *line = &c->set[(addr >> 4) & 63u];
    for (unsigned way = 0; way < 4; way++)
        if (cache_tag_matches(line->tag[way], addr)) line->tag[way] &= ~1u;
}

// A cache purge request (CCR bit 4) clears the current CPU's tags; the bit self-clears like Saturnus SetCCR.
static inline void cache_sync_ccr(Saturn *s)
{
    uint8_t *oc = s->sh->onchip;
    {   // diagnostic: DEEPEEL_SAT_CACHEDBG=1 logs CCR changes (cache enable, purge requests)
        static int cd = -1; static unsigned prev[2] = { ~0u, ~0u };
        if (cd < 0) cd = getenv("DEEPEEL_SAT_CACHEDBG") != NULL;
        if (cd) {
            const unsigned cpu = s->state.in_slave;
            if (oc[0x92] != prev[cpu]) {
                fprintf(stderr, "ccr f=%llu cpu=%u v=%02x\n", (unsigned long long)s->state.frame, cpu, oc[0x92]);
                prev[cpu] = oc[0x92];
            }
        }
    }
    if (!(oc[0x92] & 0x10u)) return;
    oc[0x92] &= (uint8_t)~0x10u;
    SaturnCache *c = &s->sh->cache;
    for (unsigned set = 0; set < 64; set++) {
        c->set[set].lru = 0;
        for (unsigned way = 0; way < 4; way++) c->set[set].tag[way] &= ~1u;
    }
}

static inline uint64_t cpu_now(const Saturn *s)
{
    const uint64_t base = (uint64_t)(s->state.in_slave ? s->state.slave_cycles : s->state.cycles + s->owed) + s->extra_cycles;
    return base >= s->dly_adjust ? base - s->dly_adjust : 0;
}

// Saturnus SH7095_mem_timestamp / MA_until split.  A bus access advances the shared bus clock
// (state.bus_until) without charging the CPU directly; only a data read raises MA_until, which the
// next instruction fetch waits for (see bus_fetch_wait).  Writes instead only raise MA_until against
// the previous write's completion (write_finish) and update write_finish when done.
static inline void bus_occupy(Saturn *s, unsigned cost, int data_read)
{
    if (!s->bus_cache) { s->extra_cycles += cost; return; }
    const uint64_t now = cpu_now(s) + 1u;
    uint64_t start = now > s->state.bus_until ? now : s->state.bus_until;
    if (start - now > 0xffffffffu) return;
    s->state.bus_until = start + cost;
    if (data_read) {
        const uint64_t at = s->state.bus_until + 1u;
        if (s->sh->ma_until < at) s->sh->ma_until = at;
    }
}

// High work RAM write: BusRW advances the bus clock by four and rounds down to a four-clock boundary.

static inline void bus_write_charge(Saturn *s)
{
    if (!s->bus_cache) { s->extra_cycles += 4u; return; }
    const uint64_t now = cpu_now(s) + 1u;
    uint64_t start = now > s->state.bus_until ? now : s->state.bus_until;
    if (start - now > 0xffffffffu) return;
    s->state.bus_until = (start + 4u) & ~3ull;
}

// Saturnus MemWriteRT: the instruction waits for the *previous* write's completion (write_finish_timestamp + 1)
// before issuing this one; ExtBusWrite then updates write_finish_timestamp to the bus clock after this write.
// Reads do not wait for a pending write, so a write does not stall the next fetch by itself.
static inline void bus_write_begin(Saturn *s)
{
    if (!s->bus_cache || s->in_dmac) return;
    uint64_t at = s->sh->write_finish + 1u;
    if (s->sh->ma_until > at) at = s->sh->ma_until;
    const uint64_t topic = cpu_now(s) + 2u;   // Saturnus MemWriteRT: timestamp + 1 after FetchIF
    if (at < topic) at = topic;
    s->sh->ma_until = at;
}

static inline void bus_write_wram_topic(Saturn *s)
{
    if (!s->bus_cache || s->in_dmac) return;
    const uint64_t at = cpu_now(s) + 2u;   // MemWriteRT: timestamp + 1 after the base state
    if (s->sh->ma_until < at) s->sh->ma_until = at;
}

static inline void bus_write_finish(Saturn *s)
{
    if (!s->bus_cache || s->in_dmac) return;
    s->sh->write_finish = s->state.bus_until;
}

// Low work RAM is the slow 16-bit memory on the SH-2 side: Saturnus BusRW splits a 32-bit access
// into two 16-bit transfers and charges seven bus clocks each (ss.cpp).  Eight- and sixteen-bit
// accesses are one transfer.  Low work RAM writes have no rounding to four clocks.
static inline int wram_is_low(uint32_t addr)
{
    const uint32_t p = saturn_bus_address(addr);
    return p - SATURN_WRAM_L < SATURN_WRAM_SIZE;
}

static inline int rom_or_backup(uint32_t addr)
{
    const uint32_t p = saturn_physical(addr);
    return p < 0x00100000u || p - 0x00180000u < 0x00080000u;
}

static inline unsigned wram_access_cost(uint32_t addr, unsigned width)
{
    if (wram_is_low(addr)) return width == 4 ? 14u : 7u;
    // Saturnus BusRW: a 16-bit BIOS ROM / backup RAM access costs 8 bus clocks;
    // a 32-bit access is split into two 16-bit transfers (16 clocks).
    if (rom_or_backup(addr)) return width == 4 ? 16u : 8u;
    return 7u;
}

// An instruction fetch waits for this CPU's outstanding data read (Saturnus MA_until), even when the line is
// cached.  Saturnus FetchIF skips the wait when the fetch PC has bit 1 set (no-ICACHE model); the effective
// parity of the executing instruction is its own address.
static inline void bus_fetch_wait(Saturn *s, uint32_t pc)
{
    if (!s->bus_cache) return;
    if (pc & 2u) return;
    const uint64_t now = cpu_now(s);
    const uint64_t until = s->sh->ma_until;
    unsigned wait = 0;
    if (now < until && until - now <= 0xffffffffu)
        wait = (unsigned)(until - now);
    s->extra_cycles += wait;
}

// Instruction fetch or data read: a cacheable address hits the tags, otherwise it pays one line fill.
static int cache_debug_on(void)
{
    static int cd = -1;
    if (cd < 0) cd = getenv("DEEPEEL_SAT_CACHEDBG") != NULL;
    return cd;
}

static uint8_t *cache_read(Saturn *s, uint32_t addr, unsigned width, int instr)
{
    if (!s->bus_cache) return NULL;
    uint8_t ccr = s->sh->onchip[0x92];
    if ((ccr & 0x10u) || cache_debug_on()) {   // purge request or CCR trace: the slow path owns both
        cache_sync_ccr(s);
        ccr = s->sh->onchip[0x92];
    }
    const int cacheable = addr < 0x20000000u;
    const int cached = cacheable && (ccr & 1u) && cache_enabled(s);
    if (cached) {
        SaturnCacheSet *line = &s->sh->cache.set[(addr >> 4) & 63u];
        const uint32_t want = (addr & CACHE_TAG_MASK) | 1u;   // valid bit and tag in one compare
        for (unsigned way = 0; way < 4; way++) if ((line->tag[way] & (CACHE_TAG_MASK | 1u)) == want) {
            const uint64_t at = cpu_now(s) + 2u;   // MemReadRT after FetchIF advances the timestamp
            if (s->sh->ma_until < at) s->sh->ma_until = at;
            cache_lru_hit(line, way);
            return line->data[way];
        }
    }
    // CCR.OD (bit 2) keeps a data cache miss from replacing a line: the access goes straight to the
    // bus, preserving the data array as scratch RAM.  CCR.TW (bit 3) is the two-way mode: only ways
    // 2 and 3 are replaced (Saturnus MemReadRT), leaving ways 0 and 1 for direct cache accesses.
    const int od = (ccr & 0x04u) != 0;
    const int cached_fill = cached && !od;
    // A 16-byte line fill reads four 32-bit words: 7 clocks in high work RAM (the three burst words
    // are free) and 4 x 14 = 56 clocks in low work RAM, whose 32-bit access splits into two 16-bit
    // transfers that ignore the burst flag in Saturnus BusRW.  An uncached data access is one transfer.
    // Saturnus MemReadRT fills a B-bus line with four longword reads.
    // SCU_FromSH2_BusRW_DB charges both beats even for the burst words.
    const unsigned bb = instr ? 0u : bbus_read_cost(addr);
    const unsigned cost = bb ? (cached_fill ? 4u * bb : bb) : instr ? 7u : cached_fill ?
        (wram_is_low(addr) ? 56u : rom_or_backup(addr) ? 64u : 7u) : wram_access_cost(addr, width);
    bus_occupy(s, cost, !instr);
    if (instr) {
        // Saturnus MemReadRT for instructions: the CPU timestamp catches up with the bus immediately
        // (`timestamp = SH7095_mem_timestamp`), so a fetch line fill costs its seven clocks here.
        s->extra_cycles += 7u;
    }
    if (cached_fill) {
        SaturnCacheSet *line = &s->sh->cache.set[(addr >> 4) & 63u];
        const int way = (ccr & 0x08u) ? (int)(3u ^ (line->lru & 1u)) : (int)lru_replace[line->lru & 63u];
        if (way >= 0) {
            const uint32_t base = addr & ~0xfu;
            uint8_t *dst = line->data[way];
            const uint8_t *ram = work_ram(s, base);
            if (ram && (size_t)(ram - s->state.wram) + 16u <= sizeof s->state.wram) memcpy(dst, ram, 16);
            else for (unsigned i = 0; i < 16; i++) dst[i] = saturn_peek(s, base + i);
            line->tag[way] = (addr & CACHE_TAG_MASK) | 1u;
            cache_lru_hit(line, (unsigned)way);
            return dst;
        }
    }
    return NULL;
}

// The writer's cached line takes the new value, whatever the target of the cacheable address (work RAM,
// VDP RAM, registers): the SH7604 does not know what is behind the line (Saturnus Write_UpdateCache).
static inline void cache_update(Saturn *s, uint32_t addr, unsigned width, uint32_t value)
{
    if (addr >= 0x20000000u || !cache_enabled(s)) return;
    SaturnCacheSet *line = &s->sh->cache.set[(addr >> 4) & 63u];
    for (unsigned way = 0; way < 4; way++) if (cache_tag_matches(line->tag[way], addr)) {
        uint8_t *p = &line->data[way][addr & 0xFu];
        for (unsigned i = 0; i < width; i++) p[i] = (uint8_t)(value >> (8 * (width - 1 - i)));
        cache_lru_hit(line, way);
        return;
    }
}

// A write always reaches the bus (write-through), and the other CPU's cache is not snooped: software
// must purge to see shared data.
static inline void cache_write(Saturn *s, uint32_t addr, unsigned width, uint32_t value)
{
    if (!s->bus_cache) return;
    cache_sync_ccr(s);
    if (wram_is_low(addr)) {
        const unsigned cost = width == 4 ? 14u : 7u;
        bus_occupy(s, cost, 0);
    } else {
        bus_write_charge(s);
    }
    cache_update(s, addr, width, value);
}

// DMA and on-chip DMAC writes land in memory without going through the CPU cache: drop both tag copies.
void saturn_cache_invalidate(Saturn *s, uint32_t addr, uint32_t len)
{
    if (!s->bus_cache) return;
    for (uint32_t a = addr; a - addr < len; a += 16u) {
        cache_invalidate(&s->state.sh2[0].cache, a);
        cache_invalidate(&s->state.sh2[1].cache, a);
    }
}

// On-chip registers (Saturnus MemReadRT + OnChipRegRead): a data read first raises MA_until to
// timestamp + 1 (after the next-instruction fetch), then the register area adjusts that deadline:
// $FE00-$FE1F (FRT/WDT) does (MA_until + 11) & ~1, $FE60-$FE9F and $FEE0-$FEFF add 3, the rest of
// the low area adds 1, and the high area adds 1.  The wait is then taken by the next fetch unless
// its address has bit 1 set, so the effective cost depends on the code around the poll; model the
// MA_until deadline itself instead of charging a flat per-read cost.
static void onchip_read_charge(Saturn *s, uint32_t addr)
{
    const uint32_t a = saturn_physical(addr);
    if (a - 0xfffffe00u < 0x100u) {
        const unsigned m = a & 0xffu;
        if (s->bus_cache) {
            uint64_t ma = s->sh->ma_until;
            const uint64_t floor = cpu_now(s) + 2u;   // MemReadRT: timestamp + 1 after FetchIF
            if (ma < floor) ma = floor;
            if (m < 0x20u) ma = (ma + 11u) & ~1ull;
            else if ((m >= 0x60u && m < 0xa0u) || m >= 0xe0u) ma += 3u;
            else ma += 1u;
            s->sh->ma_until = ma;
        } else if (m < 0x20u) s->extra_cycles += 9u;
        else if ((m >= 0x60u && m < 0xa0u) || m >= 0xe0u) s->extra_cycles += 3u;
        else s->extra_cycles += 1u;
        return;
    }
    if (a - 0xffffff00u < 0x100u) {
        if (s->bus_cache) {
            const unsigned cpu = s->state.in_slave ? 1 : 0;
            uint64_t ma = s->sh->ma_until;
            const uint64_t floor = cpu_now(s) + 2u;
            if (ma < floor) ma = floor;
            // Saturnus OnChipRegRead: all DIVU registers, including the mirror,
            // wait for the pending division after the normal high-area cycle.
            ma++;
            if (a - 0xffffff00u < 0x40u && ma < s->state.divide_until[cpu])
                ma = s->state.divide_until[cpu];
            s->sh->ma_until = ma;

        } else s->extra_cycles += 1u;
    }
}

// SH7604 direct cache windows: region 3 ($60000000) addresses the tag/LRU array, regions 4 and 6
// ($80000000/$C0000000) the data array, regions 2 and 5 ($40000000/$A0000000) the associative purge.
// These accesses stay inside the CPU's cache, without an external bus cycle.  Return 1 when handled.
static int direct_cache_read(Saturn *s, uint32_t addr, unsigned width, uint32_t *out)
{
    const unsigned region = addr >> 29;
    if (s->bus_cache && !s->in_dmac && region >= 2 && region <= 6) {
        const uint64_t at = cpu_now(s) + 2u;   // MemReadRT after FetchIF advances the timestamp
        if (s->sh->ma_until < at) s->sh->ma_until = at;
    }
    if (region == 4 || region == 6) {
        SaturnCache *c = &s->sh->cache;
        const unsigned way = (addr >> 10) & 3u, ena = (addr >> 4) & 63u, off = addr & 0xFu;
        const uint8_t *p = &c->set[ena].data[way][off];
        uint32_t v = 0;
        for (unsigned i = 0; i < width; i++) v = (v << 8) | p[i];
        if ((addr & 0xfffu) == 0x50u && width == 4 && v == 0x9cecfeefu && getenv("DEEPEEL_SAT_CACHEDIRECTDBG"))
            fprintf(stderr, "dcr f=%llu cpu=%u pc=%08x A=%08x v=%08x\n", (unsigned long long)s->state.frame,
                    s->state.in_slave ? 1u : 0u, (unsigned)s->sh->cpu.pc, (unsigned)addr, (unsigned)v);
        *out = v;
        return 1;
    }
    if (region == 3) {
        cache_sync_ccr(s);
        const uint8_t ccr = s->sh->onchip[0x92];
        const unsigned way = (ccr >> 6) & 3u, ena = (addr >> 4) & 63u;
        const SaturnCacheSet *line = &s->sh->cache.set[ena];
        const uint32_t tag = line->tag[way];
        uint32_t v = (tag & CACHE_TAG_MASK) | ((tag & 1u) ? 4u : 0u) | ((uint32_t)(line->lru & 63u) << 4);
        if (width == 1) v &= 0xffu; else if (width == 2) v &= 0xffffu;
        *out = v;
        return 1;
    }
    if (region == 2 || region == 5) {
        // Saturnus AssocPurge: only the cache set named by the address is checked.
        const uint32_t atm = addr & CACHE_TAG_MASK;
        SaturnCacheSet *line = &s->sh->cache.set[(addr >> 4) & 63u];
        for (unsigned way = 0; way < 4; way++)
            if ((line->tag[way] & 1u) && (line->tag[way] & CACHE_TAG_MASK) == atm)
                line->tag[way] &= ~1u;
        *out = width == 1 ? 0xffu : width == 2 ? 0xffffu : 0xffffffffu;
        return 1;
    }
    return 0;
}

static int direct_cache_write(Saturn *s, uint32_t addr, unsigned width, uint32_t value)
{
    const unsigned region = addr >> 29;
    if (s->bus_cache && !s->in_dmac && region >= 2 && region <= 6) {
        uint64_t at = cpu_now(s) + 2u;   // MemWriteRT: timestamp + 1, after its DoIDIF
        if (region == 3) {
            at += 1u;                     // case 3 does timestamp++ before MA_until = timestamp + 1
            s->extra_cycles += 1u;        // and the timestamp advance itself is part of this step
        }
        if (s->sh->ma_until < at) s->sh->ma_until = at;
        if (region == 3) s->sh->write_finish = s->state.bus_until;

    }
    if (region == 4 || region == 6) {
        SaturnCache *c = &s->sh->cache;
        const unsigned way = (addr >> 10) & 3u, ena = (addr >> 4) & 63u, off = addr & 0xFu;
        uint8_t *p = &c->set[ena].data[way][off];
        if ((addr & 0xfffu) < 0x60u && width == 4 && getenv("DEEPEEL_SAT_CACHEDIRECTDBG"))
            fprintf(stderr, "dcw f=%llu cpu=%u pc=%08x A=%08x v=%08x old=%02x%02x%02x%02x\n",
                    (unsigned long long)s->state.frame, s->state.in_slave ? 1u : 0u,
                    (unsigned)s->sh->cpu.pc, (unsigned)addr, (unsigned)value, p[0],p[1],p[2],p[3]);
        for (unsigned i = 0; i < width; i++) p[i] = (uint8_t)(value >> (8 * (width - 1 - i)));
        return 1;
    }
    if (region == 3) {
        cache_sync_ccr(s);
        const uint8_t ccr = s->sh->onchip[0x92];
        const unsigned way = (ccr >> 6) & 3u, ena = (addr >> 4) & 63u;
        SaturnCacheSet *line = &s->sh->cache.set[ena];
        const int valid = (addr & 4u) != 0;
        line->tag[way] = (addr & CACHE_TAG_MASK) | (valid ? 1u : 0u);
        line->lru = (uint8_t)((value >> 4) & 0x3F);
        return 1;
    }
    if (region == 2 || region == 5) {
        const uint32_t atm = addr & CACHE_TAG_MASK;
        SaturnCacheSet *line = &s->sh->cache.set[(addr >> 4) & 63u];
        for (unsigned way = 0; way < 4; way++)
            if ((line->tag[way] & 1u) && (line->tag[way] & CACHE_TAG_MASK) == atm)
                line->tag[way] &= ~1u;
        return 1;
    }
    return 0;
}

// TAS.B reads the external bus directly (never the cache, nor the cache used as RAM); only its write goes through
// the cache.  Mednafen ExtBusRead: a stale hit would let both CPUs take the same lock.
static int bus_uncached_read;
#ifdef SATURN_PORT   // the port's accesses outside the work RAM (saturn_port_core.h)
uint32_t port_read_slow(Saturn *s, uint32_t addr, unsigned width);
void port_write_slow(Saturn *s, uint32_t addr, unsigned width, uint32_t value);
#endif

static uint32_t read_bus(Saturn *s, uint32_t addr, unsigned width)
{
    uint32_t value = 0;
#ifdef SATURN_PORT
    {
        const uint8_t *ram = work_ram(s, addr);
        if (ram) return width == 1 ? ram[0] : width == 2 ? (uint32_t)(ram[0] << 8 | ram[1])
                                   : (uint32_t)ram[0] << 24 | (uint32_t)ram[1] << 16 | (uint32_t)ram[2] << 8 | ram[3];
        if (!s->port.raw && !s->in_dmac) return port_read_slow(s, addr, width);
    }
#endif
    if (bus_misaligned(s, &addr, width)) return 0;
    if (!bus_uncached_read && direct_cache_read(s, addr, width, &value)) return value;
    uint8_t *cline = NULL;
    // The SH7604 caches region 0 (BIOS ROM, work RAM and B-bus windows alike); data reads fill/hit the
    // tag/data arrays whether or not the address is work RAM (Saturnus MemReadRT, region 0).
    if (!s->in_dmac && !bus_uncached_read && (addr < 0x20000000u || work_ram(s, addr) || rom_or_backup(addr))) cline = cache_read(s, addr, width, 0);   // cache-through work RAM and ROM/backup still pay their bus time (Saturnus MemReadRT)
    if (!s->observe && !s->probe) {
        const uint8_t *ram = work_ram(s, addr);
        if (ram) {
            const uint8_t *src = cline ? cline + (addr & 0xFu) : ram;
            if (width == 1) return src[0];
            const uint32_t high = (uint32_t)src[0] << 8 | src[1];
            if (width == 2) return high;
            return high << 16 | (uint32_t)src[2] << 8 | src[3];
        }
    }
    // Saturnus BusRW: backup RAM takes eight bus cycles per 16-bit transfer.
    // Count once per transfer, including the disconnected high byte.
    if (!s->in_dmac && !s->bus_cache && saturn_physical(addr) - 0x00180000u < 0x80000u)
        s->extra_cycles += width == 4 ? 16 : 8;
    if (!s->in_dmac && saturn_physical(addr) - 0x05a00000u < 0x005e0000u) {
        bbus_count(s, addr, 0, width);
        const unsigned cost = bbus_read_cost(addr);
        // Region 0 went through cache_read, including misses with caching
        // disabled by CCR. A hit never reaches the external bus.
        if (!s->bus_cache) s->extra_cycles += cost;
        else if (cost && (bus_uncached_read || addr >= 0x20000000u)) bus_occupy(s, cost, 1);
    }
    // A-bus CS2 ($05800000-$058FFFFF, CD block registers and data FIFO): 8 bus cycles per 16-bit access.
    // The reference fetches a read as two 16-bit accesses, hence 16 bus cycles for any CPU read width;
    // the CPU stall comes from MA_until, taken by the next fetch unless its address has bit 1 set.
    if (!s->in_dmac && saturn_physical(addr) - 0x05800000u < 0x00100000u) {
        if (s->bus_cache) bus_occupy(s, 16u, 1);
        else s->extra_cycles += 16u;
    }
    if (!s->in_dmac) onchip_read_charge(s, addr);
    bus_sync(s, addr);
    const int port = saturn_cd_is_data_port(addr);   // reads pop the CD transfer FIFO and are seen at the disc offset
    // Without an observer or a cache line to answer, a region of plain bytes is read at once.
    const int wide = !s->observe && !port && !cline && saturn_peek_wide(s, addr, width, &value);
    for (unsigned i = wide ? width : 0; i < width; i++) {
        uint32_t disc = UINT32_MAX;
        const uint32_t target = addr + i;
        uint8_t byte = port ? saturn_cd_data_byte(s, &disc)
                            : cline ? cline[target & 0xFu] : saturn_peek(s, target);
        {   // Internal backup RAM keeps one byte per 16-bit word: the data byte answers on the odd address and
            // $FF on the even one, so a word read returns $FF00 | byte (Saturnus, ss.cpp BackupRAM).
            const uint32_t bup = saturn_physical(target);
            if (bup - 0x00180000u < 0x00080000u) {
                if (bup_trace()) fprintf(stderr, "bup-r %08x w%u f%llu pc%08x\n", target, width, (unsigned long long)s->state.frame, s->sh->cpu.pc);
                if (!(bup & 1)) byte = 0xff;
            }
        }
        if (target == FRC_HIGH)
            s->sh->onchip[FRT_TEMP] = s->sh->onchip[0x13];
        else if (target == FRC_LOW)
            byte = s->sh->onchip[FRT_TEMP];
        observed(s, SATURN_READ, disc == UINT32_MAX ? addr + i : SATURN_DISC_WINDOW + disc, byte);
        value = (value << 8) | byte;
    }
    if (saturn_physical(addr) - SATURN_CD_REGS < 0x8000) saturn_cd_read(s, addr, width);
    if (saturn_physical(addr) - (SATURN_SCU + 0x80) < 0x10) {
        uint32_t v;
        if (saturn_scudsp_read(s, addr, width, &v)) value = v;   // status clears V/END, data port pops the data RAM
    }
    if (s->probe) s->probe(s->user, 0, addr, width, value, s->sh->cpu.pc, s->state.in_slave);
    return value;
}

static uint32_t read_signed(Saturn *s, uint32_t addr, unsigned width)
{
    const uint32_t v = read_bus(s, addr, width);
    return width == 4 ? v : (uint32_t)sign_extend(v, width * 8);
}

static uint32_t chip32(Saturn *s, uint32_t reg)
{
    const uint8_t *at = s->sh->onchip + 0x100u + reg;
    return (uint32_t)at[0] << 24 | (uint32_t)at[1] << 16 | (uint32_t)at[2] << 8 | at[3];
}

static void chip32_set(Saturn *s, uint32_t reg, uint32_t v)
{
    saturn_poke_chip32(s, 0x100u + reg, v);   /* these are the registers from $FFFFFF00 */
}

// SH7604 hardware divider (DIVU, $FFFFFF00): DVSR 00, DVDNT 04 (32/32), DVCR 08, DVDNTH 10, DVDNTL 14 (64/32);
// 18/1C mirror 10/14.  The quotient lands in DVDNT/DVDNTL, the remainder in DVDNTH.  Overflow and division by
// zero set DVCR.OVF and saturate the quotient; the remainder in those cases is an approximation (the dividend).
// Mednafen DIVU64_Partial: the three division steps the divider performs before it flags an overflow
static uint64_t divu64_partial(uint64_t dividend, uint32_t divisor)
{
    unsigned q = (unsigned)(dividend >> 63), m = divisor >> 31;
    for (unsigned x = 0; x < 3; x++) {
        if (!(q ^ m)) dividend -= (uint64_t)divisor << 32; else dividend += (uint64_t)divisor << 32;
        q = (unsigned)(dividend >> 63);
        dividend = (dividend << 1) | (q ^ 1u ^ m);
    }
    return dividend;
}

static void divu_write(Saturn *s, uint32_t reg)
{
    const int32_t divisor = (int32_t)chip32(s, 0x00);
    const int ovie = (chip32(s, 0x08) & 2) != 0;   // DVCR.OVFIE: the overflow result is the partial division
    uint32_t h, l;
    int overflow = 0;
    if (reg == 0x04) {   // 32/32: DVDNTH takes the sign extension first
        const int32_t n = (int32_t)chip32(s, 0x04);
        if (!divisor) {
            overflow = 1;
            h = (uint32_t)(n >> 29);
            l = ovie ? ((uint32_t)n << 3) | (((uint32_t)~n >> 31) & 7u) : 0x7fffffffu + (n < 0);
        } else if (divisor == -1 && (uint32_t)n == 0x80000000u) { h = 0; l = 0x80000000u; }
        else { h = (uint32_t)(n % divisor); l = (uint32_t)(n / divisor); }
    } else {             // 64/32
        const int64_t dividend = (int64_t)((uint64_t)chip32(s, 0x10) << 32 | chip32(s, 0x14));
        int64_t quotient = 0;
        int skip = 0;
        if (!divisor || ((uint64_t)dividend == (1ull << 63) && divisor == -1)) overflow = 1;
        else {
            quotient = dividend / divisor;
            if (quotient == 2147483648ll && divisor < 0 && dividend % divisor == 0) skip = 1;   // exactly -(-2^31)
            else if (quotient < -2147483647ll || quotient > 2147483647ll) overflow = 1;
        }
        if (overflow && !skip) {
            const uint64_t t = divu64_partial((uint64_t)dividend, (uint32_t)divisor);
            h = (uint32_t)(t >> 32);
            l = ovie ? (uint32_t)t : 0x7fffffffu + ((int32_t)((uint32_t)((uint64_t)dividend >> 32) ^ (uint32_t)divisor) < 0);
        } else { h = (uint32_t)(dividend % divisor); l = (uint32_t)quotient; }
    }
    if (overflow) {
        static int dbg = -1; static unsigned long long total;
        if (dbg < 0) dbg = getenv("DEEPEEL_SAT_DIVDBG") != NULL;
        if (dbg && (++total & 15) == 1) fprintf(stderr, "  regs r1=%08x r3=%08x r4=%08x r12=%08x r13=%08x r14=%08x\n", s->sh->cpu.r[1], s->sh->cpu.r[3], s->sh->cpu.r[4], s->sh->cpu.r[12], s->sh->cpu.r[13], s->sh->cpu.r[14]);
        if (dbg && (total & 15) == 1) fprintf(stderr, "divu overflow pc=%08x #%llu frame=%llu dvnt=%08x:%08x dvsr=%08x\n", s->sh->cpu.pc, total, (unsigned long long)s->state.frame, chip32(s, 0x10), chip32(s, 0x14), (uint32_t)divisor);
        chip32_set(s, 0x08, chip32(s, 0x08) | 1u);
        if (ovie) s->sh->irq_pending |= 1u << SATURN_IRQ_DIVU;   // SH7604 10.2.3: OVFIE asks for the interrupt
    }
    // The divider runs alongside the CPU. Saturnus DIVU_S32_S32 starts from
    // MA_until, DIVU_S64_S32 from the post-fetch timestamp. Only a read waits.
    if (s->bus_cache) {
        const unsigned cpu = s->state.in_slave ? 1 : 0;
        s->state.divide_until[cpu] = reg == 0x04
            ? s->sh->ma_until + (overflow ? 8u : 40u)
            : cpu_now(s) + 1u + (overflow ? 6u : 39u);
    }
    chip32_set(s, 0x04, l); chip32_set(s, 0x14, l); chip32_set(s, 0x1c, l);
    chip32_set(s, 0x10, h); chip32_set(s, 0x18, h);
}

static void write_bus(Saturn *s, uint32_t addr, unsigned width, uint32_t value);

// SH7604 DMAC (on-chip, $FFFFFF80): per channel SAR, DAR, TCR (24 bit), CHCR; DMAOR at $FFFFFFB0.  A word-wise
// transfer starts when both CHCR.DE and DMAOR.DME are set (auto-request, cycle-steal): TCR units of 1, 2, 4
// or 16 bytes (CHCR.TS), source/destination fixed, incremented or decremented (SM/DM).  The transfer is timed:
// it moves one unit for every `cost` bus cycles, where `cost` is the reference drive's price for the source and
// destination regions (Saturnus BusRW: 6 cycles to read the high work RAM, 5 to write the VDP2, ...).  The CPU
// keeps running meanwhile; CHCR reads DE=1 TE=0 until the last unit, then TE is set and IE requests the channel
// interrupt.  Not modelled: external requests, DMAOR.NMIF/AE handling, round-robin timing between the channels.
static unsigned dma_access_cost(uint32_t addr, unsigned width, int write)
{
    const uint32_t p = saturn_physical(addr);
    const unsigned halves = width >= 4 ? 2 : 1;   // a 32-bit transfer splits into two 16-bit accesses
    unsigned per;
    if (p - SATURN_WRAM_H < 0x02000000u) per = write ? 3 : 6;        // high work RAM
    else if (p - SATURN_WRAM_L < SATURN_WRAM_SIZE) per = 7;           // low work RAM
    else if (p < 0x00100000u) per = 8;                                // BIOS ROM
    else if (p - 0x00100000u < 0x00080000u) per = 0;                  // SMPC: BusRW leaves the timestamp alone
    else if (p - 0x00180000u < 0x00080000u) per = 8;                  // backup RAM
    else if (p - 0x01000000u < 0x01000000u) per = 8;                  // FRT trigger region
    else if (p - 0x05a00000u < 0x00200000u) per = 13;                 // SCSP
    else if (p - SATURN_VDP1 < 0x00180000u) per = write ? 6 : 10;     // VDP1
    else if (p - SATURN_VDP2 < 0x001c0000u) per = write ? 5 : 10;     // VDP2
    else if (p - 0x05fe0000u < 0x00010000u) per = write ? 4 : 8;      // SCU registers
    else per = 4;                                                     // unknown
    return per * halves;
}

static void dmac_finish(Saturn *s, unsigned ch)
{
    const uint32_t base = 0x80u + ch * 0x10u;
    SaturnDmaChannel *d = &s->state.dmac[ch];
    chip32_set(s, base + 8, 0);
    chip32_set(s, base + 12, d->chcr | 2u);
    if (d->chcr & 4) s->sh->irq_pending |= 1u << (SATURN_IRQ_DMAC0 + ch);
    d->active = 0;
    static int dl = -1;
    if (dl < 0) dl = getenv("DEEPEEL_SAT_DMALOG") != NULL;
    if (dl) fprintf(stderr, "dmadone ch%u frame=%llu pc=%08x\n", ch, (unsigned long long)s->state.frame, s->sh->cpu.pc);
}

static void dmac_step_unit(Saturn *s, unsigned ch)
{
    SaturnDmaChannel *d = &s->state.dmac[ch];
    const unsigned width = d->unit == 16 ? 4 : d->unit;
    s->in_dmac = 1;
    if (d->unit == 16) {   // four longwords, source increments by 16, destination follows DM
        uint32_t buf[4];
        for (unsigned i = 0; i < 4; i++) buf[i] = read_bus(s, d->sar + 4 * i, 4);
        d->sar += 16;
        for (unsigned i = 0; i < 4 && d->tcr; i++) {
            write_bus(s, d->dar, 4, buf[i]);
            d->dar += (uint32_t)d->dstep;
            d->tcr--;
        }
    } else {
        for (unsigned o = 0; o < d->unit; o += width) write_bus(s, d->dar + o, width, read_bus(s, d->sar + o, width));
        d->sar += (uint32_t)d->sstep;
        d->dar += (uint32_t)d->dstep;
        d->tcr--;
    }
    s->in_dmac = 0;
    const uint32_t base = 0x80u + ch * 0x10u;
    chip32_set(s, base, d->sar); chip32_set(s, base + 4, d->dar);
    chip32_set(s, base + 8, d->tcr & 0xffffffu);
    if (!d->tcr) dmac_finish(s, ch);
}

static void dmac_start(Saturn *s, unsigned ch)
{
    const uint32_t base = 0x80u + ch * 0x10u;
    const uint32_t chcr = chip32(s, base + 12) & 0xffffu;
    if ((chcr & 3u) != 1u || (chip32(s, 0xb0) & 7u) != 1u) return;   // DE, not TE; DME up, no NMIF/AE
    static const unsigned unit_bytes[4] = { 1, 2, 4, 16 };
    SaturnDmaChannel *d = &s->state.dmac[ch];
    d->chcr = (uint16_t)chcr;
    d->sar = chip32(s, base); d->dar = chip32(s, base + 4);
    d->tcr = chip32(s, base + 8) & 0xffffffu;
    if (!d->tcr) d->tcr = 0x1000000u;
    d->unit = (uint8_t)unit_bytes[(chcr >> 10) & 3];
    const unsigned unit = d->unit;
    d->sstep = ((chcr >> 12) & 3) == 1 ? (int8_t)unit : ((chcr >> 12) & 3) == 2 ? (int8_t)-(int)unit : 0;
    d->dstep = ((chcr >> 14) & 3) == 1 ? (int8_t)unit : ((chcr >> 14) & 3) == 2 ? (int8_t)-(int)unit : 0;
    const unsigned width = unit == 16 ? 4 : unit;
    d->cost = dma_access_cost(d->sar, width, 0) + dma_access_cost(d->dar, width, 1);
    if (!d->cost) d->cost = 1;
    d->acc = 0;
    d->active = 1;
    {   // diagnostic: DEEPEEL_SAT_DMALOG=1 logs every started DMA transfer
        static int dl = -1;
        if (dl < 0) dl = getenv("DEEPEEL_SAT_DMALOG") != NULL;
        if (dl) fprintf(stderr, "dma ch%u sar=%08x dar=%08x tcr=%06x chcr=%04x frame=%llu pc=%08x cost=%u\n", ch, d->sar, d->dar, d->tcr,
                        chcr, (unsigned long long)s->state.frame, s->sh->cpu.pc, d->cost);
    }
}

/* Advance the running channels by `cycles` of bus clock, moving one unit per `cost` cycles.  Called by the
 * device tick, so the transfer length follows the same clock as the VBlank and the CD block. */
void saturn_dmac_advance(Saturn *s, unsigned cycles)
{
    for (unsigned ch = 0; ch < 2; ch++) {
        SaturnDmaChannel *d = &s->state.dmac[ch];
        if (!d->active) continue;
        d->acc += cycles;
        while (d->active && d->acc >= d->cost) { d->acc -= d->cost; dmac_step_unit(s, ch); }
    }
}

/* A write to CHCR (channel start/stop) or DMAOR (controller enable) re-evaluates the channels. */
static void dmac_write(Saturn *s, uint32_t physical, uint32_t value)
{
    if (physical == 0xffffff8cu || physical == 0xffffff9cu) {
        const unsigned ch = physical == 0xffffff9cu;
        const uint32_t chcr = value & 0xffffu;
        if ((chcr & 3u) != 1u) s->state.dmac[ch].active = 0;   // DE cleared or TE written: stop
        else dmac_start(s, ch);
    } else if (physical == 0xffffffb0u) {
        for (unsigned ch = 0; ch < 2; ch++) {
            if (!(value & 1u) || ((chip32(s, 0x80u + ch * 0x10u + 12) & 3u) != 1u)) s->state.dmac[ch].active = 0;
            else dmac_start(s, ch);
        }
    }
}

static void write_bus(Saturn *s, uint32_t addr, unsigned width, uint32_t value)
{
#ifdef SATURN_PORT
    {
        const uint8_t *ram = work_ram(s, addr);
        if (ram) { saturn_poke_ram(s, (uint8_t *)ram, width, value); return; }
        if (!s->port.raw && !s->in_dmac) { port_write_slow(s, addr, width, value); return; }
    }
#endif
    if (bus_misaligned(s, &addr, width)) return;
    if (direct_cache_write(s, addr, width, value)) return;
    bus_write_begin(s);
    if (work_ram(s, addr) || saturn_physical(addr) - 0x05c00000u < 0x00180000u) bus_write_wram_topic(s);
    if (s->probe) s->probe(s->user, 1, addr, width, value, s->sh->cpu.pc, s->state.in_slave);
    const uint8_t *ram = !s->observe && !s->probe ? work_ram(s, addr) : NULL;
    if (work_ram(s, addr)) {
        if (!s->in_dmac) cache_write(s, addr, width, value);   // Saturnus does not snoop/invalidate caches on DMA; software purges
        bus_write_finish(s);
    } else if (!s->in_dmac && s->bus_cache) {   // the bus cost of these targets is charged below
        cache_sync_ccr(s);
        cache_update(s, addr, width, value);
    }
    if (ram) {   // work RAM: no device can see the write
        saturn_poke_ram(s, (uint8_t *)ram, width, value);
        return;
    }
    if (!s->in_dmac && saturn_physical(addr) - 0x05a00000u < 0x005e0000u) {
        bbus_count(s, addr, 1, width);
#if SAT_BBUS_WRITE_TICKS
        bus_sync(s, addr);
        const unsigned wait = bbus_write_wait(addr, width);
        if (wait) { if (s->bus_cache) bus_occupy(s, wait, 0); else saturn_devices_tick(s, wait); }
        bus_write_finish(s);
#else
        bus_write_finish(s);
#endif
    }
    bus_sync(s, addr);
    const uint32_t physical = saturn_physical(addr);
    // A-bus CS2 writes: one 8-cycle 16-bit access, or two for a longword.  Like every SH-2 write,
    // MemWriteRT raises MA_until to timestamp + 1 and waits for the previous write completion; the
    // bus time then goes to SH7095_mem_timestamp/write_finish for the next write and CD timestamp.
    if (!s->in_dmac && physical - 0x05800000u < 0x00100000u) {
        const unsigned cost = width == 4 ? 16u : 8u;
        if (s->bus_cache) {
            bus_write_wram_topic(s);
            bus_occupy(s, cost, 0);
            bus_write_finish(s);
        } else s->extra_cycles += cost;
    }
    if (physical - 0x00180000u < 0x80000u)
        s->extra_cycles += width == 4 ? 16 : 8;
    uint32_t previous = 0;
    const uint8_t wdt_csr = s->sh->onchip[0x80], wdt_cnt = s->sh->onchip[0x81];   // restored after the keyed write
    if (width == 4 && physical == SATURN_SCU + 0xa4)
        for (unsigned i = 0; i < 4; i++) previous = (previous << 8) | saturn_peek(s, addr + i);
    // Without an observer, a region of plain bytes is stored at once (the trace below wants each sound byte).
    static int snd_trace = -1;
    if (snd_trace < 0) snd_trace = getenv("DEEPEEL_SAT_SNDTRACE") != NULL;
    const int wide = !s->observe && !snd_trace && saturn_poke_wide(s, addr, width, value);
    for (unsigned i = wide ? width : 0; i < width; i++) {
        const uint8_t byte = value >> ((width - i - 1) * 8);
        observed(s, SATURN_WRITE, addr + i, byte);
        const uint32_t target = physical + i;
        { static int tr = -1; if (tr < 0) tr = getenv("DEEPEEL_SAT_SNDTRACE") != NULL;
          if (tr && (long)s->state.frame >= 690 && target >= 0x05a00700u && target < 0x05a00780u)
            fprintf(stderr, "sh2 w f=%llu A=%06x v=%02x pc=%06x cyc=%llu ph=%u\n", (unsigned long long)s->state.frame, target, byte, s->sh->cpu.pc, (unsigned long long)s->state.cycles, s->state.video_phase); }
        if (target - 0x00180000u < 0x00080000u) {
            if (bup_trace()) fprintf(stderr, "bup-w %08x w%u v%02x f%llu pc%08x\n", target, width, byte, (unsigned long long)s->state.frame, s->sh->cpu.pc);
            if (!(target & 1)) continue;   // internal backup RAM: only the odd byte of a word carries data (ss.cpp BackupRAM)
        }
        if (target == 0xfffffe11u) {   // FTCSR (SH7604 11.2.5): the flags can only be cleared, CCLRA is a plain bit
            saturn_poke(s, target, (uint8_t)((saturn_peek(s, target) & byte & 0x8eu) | (byte & 0x01u)));
        } else if (target == FRC_HIGH) {
            s->sh->onchip[FRT_TEMP] = byte;
        } else if (target == FRC_LOW) {
            saturn_poke(s, FRC_HIGH, s->sh->onchip[FRT_TEMP]);
            saturn_poke(s, FRC_LOW, byte);
        } else if (target - 0x05b00420u < 2 || target - 0x05b0042cu < 2) {
            /* SCIPD / MCIPD (ST-077 4.4): only bit 5, the manual request, can be written; the other bits are read-only */
            if (target & 1u) saturn_poke(s, target, saturn_peek(s, target) | (byte & 0x20u));
        } else if (target - 0x05b00422u < 2 || target - 0x05b0042eu < 2) {   // SCIRE / MCIRE: clear the pending bits
            const uint32_t pending = target - 2;
            saturn_poke(s, pending, saturn_peek(s, pending) & (uint8_t)~byte);
        } else if (target - 0x05b00418u < 6) {   // SCSP timers A, B and C
            saturn_poke(s, target, byte);
            s->state.snd.timer_div[(target - 0x05b00418u) / 2] = 0;
        } else if (target - SATURN_BIOS_STUB >= SATURN_BIOS_STUB_SIZE &&
                   target - SATURN_BIOS_VECTOR_DEFAULTS >= SATURN_BIOS_VECTOR_BYTES) {
            saturn_poke(s, addr + i, byte);  // the BIOS window is ROM
        }
    }
    if (width == 2 && physical == 0xfffffe80u) {   // WTCSR/WTCNT keyed word write: the raw poke above stored the key
        s->sh->onchip[0x80] = wdt_csr; s->sh->onchip[0x81] = wdt_cnt;
        saturn_wdt_write(s, value);
    }
    // CCR is an 8-bit register that answers on $FE92-$FE9E and takes the low byte of a wider write (Saturnus
    // OnChipRegWrite -> SetCCR(V), Ymir OnChipRegWriteWord): the byte split above would store the high byte,
    // and a word $0011 (purge and enable) would switch the cache off.  The manual only describes byte accesses.
    if (physical - 0xfffffe92u < 0x0du) s->sh->onchip[0x92] = (uint8_t)value;
    if (physical - 0x05b00000u < 0x400u && !(physical & 0x1fu) && (value >> (8 * (width - 1)) & 0x10u))
        saturn_scsp_key_execute(s, physical & 0x3ffu);   // KYONEX from the main CPU
    if (physical <= 0x05b00416u && physical + width > 0x05b00416u) saturn_scsp_dma(s);
    if (physical - 0xffffffe0u < 4u) {   // BCR1: bit 15 (MASTER) is the CPU's own pin, read-only; the BIOS writes the register on both CPUs and the slave must keep reading 1 (the game picks its per-CPU context from it)
        uint8_t *oc = s->sh->onchip;
        oc[0x1e2] = (uint8_t)((oc[0x1e2] & 0x7fu) | (s->state.in_slave ? 0x80u : 0u));
    }
    if (physical - 0xfffffe14u < 2u + (width == 2)) {   // OCRA / OCRB share $FE14: TOCR.OCRS picks the one the access reaches
        uint8_t *oc = s->sh->onchip;
        const unsigned at = (oc[0x17] & 0x10) ? 0x3a : 0x38;
        oc[at] = oc[0x14] ^ 0xff; oc[at + 1] = oc[0x15] ^ 0xff;
    }
    if (physical <= 0xfffffe17u && physical + width > 0xfffffe17u) {   // a TOCR write changes which OCR is read
        uint8_t *oc = s->sh->onchip;
        const unsigned at = (oc[0x17] & 0x10) ? 0x3a : 0x38;
        oc[0x14] = oc[at] ^ 0xff; oc[0x15] = oc[at + 1] ^ 0xff;
    }
    if (physical - 0x01000000u < 0x01000000u && (width != 1 || (physical & 1)))   // MINIT / SINIT
        saturn_ici(s, !((physical >> 23) & 1));   // $01000000 (MINIT) reaches the slave's FRT, $01800000 (SINIT) the master's: the game's master wakes its slave queue with a write at $21000000
    // A channel starts when its CHCR.DE goes up, or when DMAOR.DME enables an already armed one.
    if (width == 4 && (physical == 0xffffff8cu || physical == 0xffffff9cu || physical == 0xffffffb0u))
        dmac_write(s, physical, value);
    if (width == 4 && physical - 0xffffff00u < 0x40u) {   // DIVU: registers 00-1F, mirrored at 20-3F
        const uint32_t reg = physical & 0x1fu;
        if (reg == 0x04 || reg == 0x14) divu_write(s, reg);
        else if (reg == 0x08 && (chip32(s, 0x08) & 3u) != 3u) s->sh->irq_pending &= ~(1u << SATURN_IRQ_DIVU);
    }
    if (physical - SATURN_SCU < 0x100 || physical - SATURN_SMPC < 0x80 || physical - SATURN_CD_REGS < 0x8000 || physical - SATURN_VDP1_REGS < 0x20) saturn_mmio_write(s, addr, width, previous, value);
}

static void push(Saturn *s, uint32_t value)
{
    s->sh->cpu.r[15] -= 4;
    write_bus(s, s->sh->cpu.r[15], 4, value);
}

static uint32_t pop(Saturn *s)
{
    uint32_t value = read_bus(s, s->sh->cpu.r[15], 4);
    s->sh->cpu.r[15] += 4;
    return value;
}

static uint32_t get_special(const SaturnCpu *c, unsigned index, bool control)
{
    if (control) {
        if (index == 0) return c->sr;
        if (index == 1) return c->gbr;
        return c->vbr;
    }
    if (index == 0) return c->mach;
    if (index == 1) return c->macl;
    return c->pr;
}

static void set_special(SaturnCpu *c, unsigned index, bool control, uint32_t value)
{
    if (control) {
        if (index == 0) c->sr = value & SR_MASK;
        else if (index == 1) c->gbr = value;
        else c->vbr = value;
    } else {
        if (index == 0) c->mach = value;
        else if (index == 1) c->macl = value;
        else c->pr = value;
    }
}

static void div1(SaturnCpu *c, unsigned n, uint32_t divisor)
{
    const bool old_q = (c->sr & Q_BIT) != 0, m = (c->sr & M_BIT) != 0;
    bool q = (c->r[n] >> 31) != 0;
    uint32_t value = (c->r[n] << 1) | (c->sr & T_BIT);
    if (old_q == m) {
        q ^= value < divisor;
        value -= divisor;
    } else {
        const uint32_t sum = value + divisor;
        q ^= sum < value;
        value = sum;
    }
    q ^= m;
    c->r[n] = value;
    c->sr = (c->sr & ~Q_BIT) | (q ? Q_BIT : 0);
    set_t(c, q == m);
}

static void multiply_accumulate(Saturn *s, unsigned n, unsigned m, unsigned width)
{
    SaturnCpu *c = &s->sh->cpu;
    const int32_t a = (int32_t)read_signed(s, c->r[m], width);
    c->r[m] += width;
    const int32_t b = (int32_t)read_signed(s, c->r[n], width);
    c->r[n] += width;
    const int64_t product = (int64_t)a * b;
    if (width == 2) {
        if (c->sr & S_BIT) {   // MAC.W saturates MACL to 32 bits and flags the overflow in MACH bit 0
            const int64_t result = (int64_t)(int32_t)c->macl + (int32_t)product;
            if (result > INT32_MAX || result < INT32_MIN) {
                c->mach |= 1u;
                c->macl = (int32_t)product < 0 ? 0x80000000u : 0x7fffffffu;
            } else c->macl = (uint32_t)result;
            return;
        }
    }
    uint64_t sum = (((uint64_t)c->mach << 32) | c->macl) + (uint64_t)product;
    // MAC.L with S saturates the 64-bit accumulator to 48 bits (Mednafen: by the operands' sign); MACH keeps all 32 bits
    if (width == 4 && (c->sr & S_BIT) && sum > UINT64_C(0x00007fffffffffff) && sum < UINT64_C(0xffff800000000000))
        sum = ((a ^ b) < 0) ? UINT64_C(0xffff800000000000) : UINT64_C(0x00007fffffffffff);
    c->mach = (uint32_t)(sum >> 32);
    c->macl = (uint32_t)sum;
}

static void group4(Saturn *s, uint16_t op, unsigned n, unsigned m)
{
    SaturnCpu *c = &s->sh->cpu;
    uint32_t *r = &c->r[n];
    const unsigned byte = op & 255;
    const uint32_t x = *r;
    switch (byte) {
    case 0x00: case 0x20: set_t(c, x >> 31); *r = x << 1; break;
    case 0x01: set_t(c, x & 1); *r = x >> 1; break;
    case 0x21: set_t(c, x & 1); *r = (x >> 1) | (x & 0x80000000u); break;
    case 0x04: set_t(c, x >> 31); *r = (x << 1) | (x >> 31); break;
    case 0x05: set_t(c, x & 1); *r = (x >> 1) | (x << 31); break;
    case 0x24: *r = (x << 1) | (c->sr & T_BIT); set_t(c, x >> 31); break;
    case 0x25: *r = (x >> 1) | ((c->sr & T_BIT) << 31); set_t(c, x & 1); break;
    case 0x08: *r = x << 2; break;
    case 0x09: *r = x >> 2; break;
    case 0x18: *r = x << 8; break;
    case 0x19: *r = x >> 8; break;
    case 0x28: *r = x << 16; break;
    case 0x29: *r = x >> 16; break;
    case 0x10: *r = x - 1; set_t(c, !*r); break;
    case 0x11: set_t(c, (int32_t)x >= 0); break;
    case 0x15: set_t(c, (int32_t)x > 0); break;
    case 0x1b: {
        bus_uncached_read = 1;
        const uint32_t value = read_bus(s, x, 1);
        bus_uncached_read = 0;
        set_t(c, !value);
        write_bus(s, x, 1, value | 0x80);
        break;
    }
    default:
        switch (op & 15) {
        case 2: case 3:
            *r = x - 4;
            write_bus(s, *r, 4, get_special(c, m, op & 1));
            break;
        case 6: case 7:
            set_special(c, m, op & 1, read_bus(s, x, 4));
            *r = x + 4;
            break;
        case 10: case 14: set_special(c, m, (op & 4) != 0, x); break;
        case 15: multiply_accumulate(s, n, m, 2); break;
        }
        break;
    }
}

#if defined(SATURN_NATIVE_HEADER) || defined(SATURN_CODE_HEADER)
__attribute__((always_inline))   // at the constant opcodes of the specialised and recompiled entries, the switch folds away
#endif
static inline void sequential(Saturn *s, uint16_t op, uint32_t pc_operand)
{
    SaturnCpu *c = &s->sh->cpu;
    uint32_t *r = c->r;
    const unsigned n = (op >> 8) & 15, m = (op >> 4) & 15, low = op & 15, imm = op & 255;
    const uint32_t a = r[n], b = r[m], t = c->sr & T_BIT;
    uint32_t value, address;
    uint64_t result;
    switch (op >> 12) {
    case 0:
        switch (low) {
        case 2: case 10: r[n] = get_special(c, m, low == 2); break;
        case 4: case 5: case 6: write_bus(s, a + r[0], 1u << (low - 4), b); break;
        case 7: c->macl = a * b; break;
        case 8:
            if (op == 0x0028) c->mach = c->macl = 0;
            else set_t(c, op == 0x0018);
            break;
        case 9:
            if (op == 0x0019) c->sr &= ~(Q_BIT | M_BIT | T_BIT);
            else if (m == 2) r[n] = t;
            break;
        case 12: case 13: case 14: r[n] = read_signed(s, b + r[0], 1u << (low - 12)); break;
        case 15: multiply_accumulate(s, n, m, 4); break;
        }
        break;
    case 1: write_bus(s, a + low * 4, 4, b); break;
    case 2:
        switch (low) {
        case 0: case 1: case 2: write_bus(s, a, 1u << low, b); break;
        case 4: case 5: case 6:
            r[n] -= 1u << (low - 4);
            write_bus(s, r[n], 1u << (low - 4), b);
            break;
        case 7:
            c->sr = (c->sr & ~(Q_BIT | M_BIT | T_BIT)) |
                    ((a >> 31) ? Q_BIT : 0) | ((b >> 31) ? M_BIT : 0) | ((a ^ b) >> 31);
            break;
        case 8: set_t(c, !(a & b)); break;
        case 9: r[n] = a & b; break;
        case 10: r[n] = a ^ b; break;
        case 11: r[n] = a | b; break;
        case 12:
            value = a ^ b;
            set_t(c, !(value & 0xff) || !(value & 0xff00) ||
                     !(value & 0xff0000) || !(value & 0xff000000));
            break;
        case 13: r[n] = (a >> 16) | (b << 16); break;
        case 14: c->macl = (a & 0xffff) * (b & 0xffff); break;
        case 15: c->macl = (uint32_t)(sign_extend(a & 0xffff, 16) * sign_extend(b & 0xffff, 16)); break;
        }
        break;
    case 3:
        switch (low) {
        case 0: set_t(c, a == b); break;
        case 2: set_t(c, a >= b); break;
        case 3: set_t(c, (int32_t)a >= (int32_t)b); break;
        case 4: div1(c, n, b); break;
        case 5: case 13:
            result = low == 5 ? (uint64_t)a * b : (uint64_t)((int64_t)(int32_t)a * (int32_t)b);
            c->mach = result >> 32;
            c->macl = (uint32_t)result;
            break;
        case 6: set_t(c, a > b); break;
        case 7: set_t(c, (int32_t)a > (int32_t)b); break;
        case 8: r[n] = a - b; break;
        case 10: r[n] = a - b - t; set_t(c, (uint64_t)a < (uint64_t)b + t); break;
        case 11: r[n] = a - b; set_t(c, ((a ^ b) & (a ^ r[n])) >> 31); break;
        case 12: r[n] = a + b; break;
        case 14: result = (uint64_t)a + b + t; r[n] = (uint32_t)result; set_t(c, result >> 32); break;
        case 15: r[n] = a + b; set_t(c, ((a ^ r[n]) & (b ^ r[n])) >> 31); break;
        }
        break;
    case 4: group4(s, op, n, m); break;
    case 5: r[n] = read_bus(s, b + low * 4, 4); break;
    case 6:
        switch (low) {
        case 0: case 1: case 2: r[n] = read_signed(s, b, 1u << low); break;
        case 3: r[n] = b; break;
        case 4: case 5: case 6:
            r[n] = read_signed(s, b, 1u << (low - 4));
            if (n != m) r[m] += 1u << (low - 4);
            break;
        case 7: r[n] = ~b; break;
        case 8: r[n] = (b & 0xffff0000) | ((b & 255) << 8) | ((b >> 8) & 255); break;
        case 9: r[n] = (b << 16) | (b >> 16); break;
        case 10: r[n] = 0u - b - t; set_t(c, b != 0 || t); break;
        case 11: r[n] = 0u - b; break;
        case 12: r[n] = b & 255; break;
        case 13: r[n] = b & 65535; break;
        case 14: r[n] = (uint32_t)sign_extend(b & 255, 8); break;
        case 15: r[n] = (uint32_t)sign_extend(b & 65535, 16); break;
        }
        break;
    case 7: r[n] = a + (uint32_t)sign_extend(imm, 8); break;
    case 8:
        if (n == 8) set_t(c, r[0] == (uint32_t)sign_extend(imm, 8));
        else if (n < 2) write_bus(s, b + (low << n), 1u << n, r[0]);
        else r[0] = read_signed(s, b + (low << (n - 4)), 1u << (n - 4));
        break;
    case 9: r[n] = read_signed(s, pc_operand + imm * 2, 2); break;
    case 12:
        switch (n) {
        case 0: case 1: case 2: write_bus(s, c->gbr + (imm << n), 1u << n, r[0]); break;
        case 4: case 5: case 6: r[0] = read_signed(s, c->gbr + (imm << (n - 4)), 1u << (n - 4)); break;
        case 7: r[0] = (pc_operand & ~3u) + imm * 4; break;
        case 8: set_t(c, !(r[0] & imm)); break;
        case 9: r[0] &= imm; break;
        case 10: r[0] ^= imm; break;
        case 11: r[0] |= imm; break;
        default:
            address = c->gbr + r[0];
            value = read_bus(s, address, 1);
            if (n == 12) set_t(c, !(value & imm));
            else {
                if (n == 13) value &= imm;
                if (n == 14) value ^= imm;
                if (n == 15) value |= imm;
                write_bus(s, address, 1, value);
            }
            break;
        }
        break;
    case 13: r[n] = read_bus(s, (pc_operand & ~3u) + imm * 4, 4); break;
    case 14: r[n] = (uint32_t)sign_extend(imm, 8); break;
    }
}

#ifdef SATURN_NATIVE_HEADER
static int native_sequential(Saturn *s, uint16_t op, uint32_t pc_operand)
{
#if defined(__GNUC__) && (defined(__x86_64__) || defined(__aarch64__))
    // Relative offsets avoid dynamic relocations and keep entries at four bytes.
    static const int32_t offsets[65536] = {
#define SATURN_NATIVE_OP(word) [word] = &&op_##word - &&miss,
#include SATURN_NATIVE_HEADER
#undef SATURN_NATIVE_OP
    };
    goto *(&&miss + offsets[op]);
#define SATURN_NATIVE_OP(word) op_##word: sequential(s, word, pc_operand); goto hit;
#include SATURN_NATIVE_HEADER
#undef SATURN_NATIVE_OP
miss:
    return 0;
hit:
#else
    switch (op) {
#define SATURN_NATIVE_OP(word) case word: sequential(s, word, pc_operand); break;
#include SATURN_NATIVE_HEADER
#undef SATURN_NATIVE_OP
    default: return 0;
    }
#endif
    s->native_steps++;
    if (SATURN_COUNTING(s)) s->run_stats.native_words[s->state.in_slave]++;
    if (SATURN_COUNTING(s)) s->run_stats.native_op[s->state.in_slave]++;
    return 1;
}
#endif

static int fetch(Saturn *s, uint32_t pc, uint16_t *op)
{
    SaturnCpu *c = &s->sh->cpu;
    const uint32_t p = saturn_bus_address(pc);

    c->fault_pc = pc;
    if (pc & 1) {
        c->fault_opcode = 0;
        c->stop = SATURN_ADDRESS_ERROR;
        return 0;
    }
    const uint8_t *ram = work_ram(s, p);
    uint8_t hi, lo;
    if (ram && !s->observe && !s->observe_opcode) {   // hot path: plain WRAM fetch with nobody watching
        *op = (uint16_t)((ram[0] << 8) | ram[1]);
        c->fault_opcode = *op;
        return 1;
    }
    // Instruction fetches bypass the cache model, as Saturnus does without
    // SH7095_EMULATE_ICACHE; the cache data array stays available as game RAM.
    if (ram) {
        hi = ram[0];
        lo = ram[1];
    } else {
        uint8_t vh = 0, vl = 0;
        const int hle_rom = saturn_hle_active(s) && p < 0x80000u &&
            saturn_hle_rom_read_byte(s, p, &vh) && saturn_hle_rom_read_byte(s, p + 1u, &vl);
        if (!hle_rom && p - SATURN_BIOS_STUB >= SATURN_BIOS_STUB_SIZE && !(s->bios && p < s->bios_size) &&
            !(s->cart_ram_enabled && p - SATURN_CART_RAM_BASE < SATURN_CART_RAM_SIZE)) {
            c->fault_opcode = 0;
            c->stop = SATURN_BAD_FETCH;
            return 0;
        }
        if (hle_rom) { hi = vh; lo = vl; }
        else { hi = saturn_peek(s, pc); lo = saturn_peek(s, pc + 1); }
    }
    *op = ((uint16_t)hi << 8) | lo;
    c->fault_opcode = *op;
    if (s->observe_opcode) s->observe_opcode(s->user, pc, *op);
    observed(s, SATURN_FETCH, pc, hi);
    observed(s, SATURN_FETCH, pc + 1, lo);
    return 1;
}


// A memory load interlocks with the next instruction reading its destination.
// Track issue order, including the slot of a delayed control transfer.
// Destination loaded by op, as the value of pending_load.
static unsigned load_destination(unsigned op)
{
    const unsigned n = (op >> 8) & 15, lo = op & 15;
    switch (op >> 12) {
    case 0: return lo >= 12 && lo <= 14 ? n + 1 : 0;
    case 5: case 9: case 13: return n + 1;
    case 6: return lo < 7 && lo != 3 ? n + 1 : 0;
    case 8: return n == 4 || n == 5;
    case 12: return n >= 4 && n <= 6;
    }
    return 0;
}

// Whether op reads register r.
static int load_use(unsigned op, unsigned r)
{
    const unsigned n = (op >> 8) & 15, m = (op >> 4) & 15, lo = op & 15;
    switch (op >> 12) {
    case 0:
        if (lo == 3) return r == n; // BRAF, BSRF
        if (lo >= 4 && lo <= 6) return !r || r == n || r == m;
        if (lo >= 12 && lo <= 14) return !r || r == m;
        return (lo == 7 || lo == 15) && (r == n || r == m);
    case 1: case 2: case 3: return r == n || r == m;
    case 4: return r == n || (lo == 15 && r == m);
    case 5: case 6: return r == m;
    case 7: return r == n;
    case 8:
        if (n <= 1) return !r || r == m;
        if (n == 4 || n == 5) return r == m;
        return n == 8 && !r;
    case 12: return !r && (n <= 2 || n >= 8);
    default: return 0;
    }
}

// Both answers depend on the opcode alone: registers read in the low half, pending_load above.
static uint32_t interlock_table[0x10000];
__attribute__((constructor)) static void build_interlock_table(void)
{
    for (unsigned op = 0; op < 0x10000u; op++) {
        uint32_t entry = load_destination(op) << 16;
        for (unsigned r = 0; r < 16; r++)
            if (load_use(op, r)) entry |= 1u << r;
        interlock_table[op] = entry;
    }
}

static inline unsigned load_interlock(SaturnCpu *c, unsigned op)
{
    const uint32_t entry = interlock_table[op];
    const unsigned prev = c->pending_load;
    c->pending_load = entry >> 16;
    return prev ? (entry >> (prev - 1)) & 1u : 0;
}

/* Public bus wrappers for the service-level HLE modules. */
uint32_t saturn_bus_read(Saturn *s, uint32_t addr, unsigned width)
{
    return read_bus(s, addr, width);
}

void saturn_bus_write(Saturn *s, uint32_t addr, unsigned width, uint32_t value)
{
    write_bus(s, addr, width, value);

}

// An SCU DMA holds the bus: time passes for the devices while neither SH-2 runs.
static
#if defined(__GNUC__)
__attribute__((noinline))
#endif
void bus_halt_drain(Saturn *s)
{
    if (s->owed) saturn_flush(s);
    const uint32_t halt = s->bus_halt;
    s->bus_halt = 0;
    for (uint32_t left = halt; left;) {   // events keep their place inside a long transfer
        const uint32_t next = saturn_next_event(s), step = next && next < left ? next : left;
        saturn_devices_tick(s, step);
        left -= step;
    }
    if (!s->state.in_slave) {
        if (s->state.slave_on) s->state.slave_cycles += halt;   // the other SH-2 does not run through it either
        s->deadline = 0;
    }
}

/* The per-instruction diagnostics stay out of line: the hot path tests one flag,
 * -1 until the environment has been read, then whether any of them is asked. */
static int step_diag = -1;
#if defined(__GNUC__)
#define UNLIKELY_DIAG() __builtin_expect(step_diag != 0, 0)
__attribute__((noinline, cold))
#else
#define UNLIKELY_DIAG() (step_diag != 0)
#endif
static void step_body_diag(Saturn *s)
{
    SaturnCpu *c = &s->sh->cpu;
    if (step_diag < 0) {
        static const char *const names[] = {"DEEPEEL_SAT_HISTF", "DEEPEEL_SAT_ICOUNT", "DEEPEEL_SAT_PCSPAN",
                                            "DEEPEEL_SAT_INSTR", "DEEPEEL_SAT_SLAVEDBG", "DEEPEEL_SAT_CYCLETRACE"};
        step_diag = 0;
        for (unsigned i = 0; i < sizeof names / sizeof *names; i++) if (getenv(names[i])) step_diag = 1;
        if (!step_diag) return;
    }
    {   // diagnostic: DEEPEEL_SAT_HISTF=FROM:TO prints the eight hottest 16-byte PC buckets per CPU and frame
        static int hf_env = -1; static unsigned long hfrom, hto; static unsigned *hc, *hsum;
        static unsigned long long hframe = ~0ull;
        if (hf_env < 0) {
            hf_env = 0;
            const char *e = getenv("DEEPEEL_SAT_HISTF");
            if (e) { char *q; hfrom = strtoul(e, &q, 10); if (*q == ':') hto = strtoul(q + 1, NULL, 10); else hto = hfrom; hc = calloc(2u * 65536u, sizeof *hc); hsum = calloc(2u * 65536u, sizeof *hsum); if (hc && hsum) hf_env = 1; }
        }
        if (hf_env > 0) {
            if (s->state.frame != hframe) {
                if (hframe >= hfrom && hframe <= hto) {
                    for (unsigned i = 0; i < 2u * 65536u; i++) if (hc[i]) hsum[i] += hc[i];
                    for (unsigned cpu = 0; cpu < 2; cpu++) {
                        fprintf(stderr, "dhist f=%llu cpu=%u", (unsigned long long)hframe, cpu);
                        for (unsigned k = 0; k < 8; k++) {
                            unsigned bi = 0;
                            for (unsigned i = 1; i < 65536; i++) if (hc[cpu * 65536u + i] > hc[cpu * 65536u + bi]) bi = i;
                            if (!hc[cpu * 65536u + bi]) break;
                            fprintf(stderr, " %08x:%u", 0x06000000u | (bi << 4), hc[cpu * 65536u + bi]);
                            hc[cpu * 65536u + bi] = 0;
                        }
                        fputc('\n', stderr);
                    }
                    if (hframe == hto && getenv("DEEPEEL_SAT_HISTDUMP")) {
                        FILE *o = fopen(getenv("DEEPEEL_SAT_HISTDUMP"), "w");
                        if (o) {
                            for (unsigned i = 0; i < 2u * 65536u; i++)
                                if (hsum[i]) fprintf(o, "%08x %u %u\n", 0x06000000u | ((i & 0xffffu) << 4), i >> 16, hsum[i]);
                            fclose(o);
                        }
                    }
                }
                memset(hc, 0, 2u * 65536u * sizeof *hc); hframe = s->state.frame;
            }
            const uint32_t pc = c->pc;
            if (pc >= 0x06000000u && pc < 0x06100000u) hc[(s->state.in_slave ? 65536u : 0u) + ((pc >> 4) & 0xffffu)]++;
        }
    }
    {   // diagnostic: DEEPEEL_SAT_ICOUNT=1 prints instructions per frame for each CPU
        static int ic_env = -1; static unsigned long long cnt[2], last_frame = ~0ull;
        if (ic_env < 0) ic_env = getenv("DEEPEEL_SAT_ICOUNT") != NULL;
        if (ic_env) {
            const unsigned cpu = s->state.in_slave ? 1u : 0u;
            if (s->state.frame != last_frame) {
                if (last_frame != ~0ull) fprintf(stderr, "icount f=%llu m=%llu s=%llu clock=%llu snd=%u\n",
                        (unsigned long long)last_frame, cnt[0], cnt[1], (unsigned long long)s->state.cycles,
                        (unsigned)s->state.snd.on);
                last_frame = s->state.frame; cnt[0] = cnt[1] = 0;
            }
            cnt[cpu]++;
        }
    }
}

/* One instruction.  `chained`: chain() already knows that nothing can happen
 * before it (no event, interrupt or hook), so only the instruction runs. */
// Saturnus PSEUDO_EPENDING exception entry: Exception() consumes two clocks, pushes SR and the
// saved PC with the shared bus timing, reads the vector, then Branch<false> prefetches two
// instructions.  Map the intermediate timestamps onto the CPU/bus helpers and return the total
// clocks this exception step owes (including the fetch wait on MA_until), so the following
// instruction starts at the same pipeline point as in the reference.
static unsigned sh2_exception_entry(Saturn *s, SaturnCpu *c, uint32_t save_sr, uint32_t save_pc,
                                    uint32_t vector_addr, uint32_t *target_out)
{
    const unsigned cpu = s->state.in_slave ? 1 : 0;
    const uint64_t base = s->state.in_slave ? s->state.slave_cycles : s->state.cycles + s->owed;
    s->extra_cycles = 1u;                 // reference timestamp = base + 2 before pushing SR
    push(s, save_sr);
    s->extra_cycles = 2u;                 // base + 3 before pushing PC
    push(s, save_pc);
    s->extra_cycles = 4u;                 // base + 5 before reading the vector
    const uint32_t target = read_bus(s, vector_addr, 4u);
    s->extra_cycles = 0u;
    uint64_t ts = base + 6u;               // base + 6 after the four explicit increments / vector read
    const uint64_t ma = s->sh->ma_until;
    for (unsigned k = 0; k < 2u; k++) {
        const uint32_t fetch_pc = target + 2u * k;
        if (!(fetch_pc & 2u) && ts < ma) ts = ma;
        ts++;
    }
    if (target_out) *target_out = target;
    uint64_t waited = ts - base;
    if (waited > 0xffffffffu) waited = 0xffffffffu;
    return (unsigned)waited;
}

// Charge the branch before the slot. Unconditional target fetches always
// wait for MA, taken conditionals only on the first half of a longword.
static inline void charge_branch(Saturn *s, unsigned states, int waits)
{
    unsigned cycles = states - 1u;
    if (s->bus_cache && waits) {
        const uint64_t t = cpu_now(s) + 1u, mu = s->sh->ma_until;
        if (mu > t && mu - t <= 0xffffffffu) cycles += (unsigned)(mu - t);
    }
    s->extra_cycles += cycles;
}

// An exception of the instruction stream, taken before the next instruction like a CPU address error (latch 1).
static int sh2_fault(Saturn *s, uint8_t latch, uint32_t saved_pc)
{
    SaturnCpu *c = &s->sh->cpu;
    static int told;
    if (latch != 1 && !told++) fprintf(stderr, "saturn: illegal instruction exception %u at %08x\n", latch, (unsigned)c->pc);
    c->addr_err_pending = latch;
    c->addr_err_pc = saved_pc;
    // The faulting fetch already happened: charge its bus wait here, not to whichever CPU steps next.
    s->dly_adjust = 0;
    if (s->extra_cycles) { saturn_devices_tick(s, s->extra_cycles); s->extra_cycles = 0; }
    return 1;
}

static inline
#if defined(__GNUC__)
__attribute__((always_inline))
#endif
int step_body(Saturn *s, int alternate, const int chained)
{
    SaturnCpu *c = &s->sh->cpu;
    if (UNLIKELY_DIAG()) step_body_diag(s);
    const uint32_t pc = c->pc;
    uint32_t next = pc + 2;
    uint16_t op;
    int batch = 1;
    int dly_special = 0;
    int next_pipe = 0;
    unsigned opf;
    if (chained) {
        const uint8_t *code = work_ram(s, pc);
        op = (uint16_t)((code[0] << 8) | code[1]);
        c->fault_pc = pc;
        c->fault_opcode = op;
        opf = op_flags[op];
        dly_special = s->bus_cache && (opf & OPF_DLY_SPECIAL);
        if (!s->in_dmac && !dly_special) {
            // Unconditional delayed branches and the DLYIDIF multiplies do not fetch here:
            // Saturnus orders their timestamp++ / MA_until / FetchIF differently.
            if (!(opf & OPF_UNCOND_DELAY) && !(s->bus_cache && (opf & OPF_DLY_MUL)))
                bus_fetch_wait(s, pc);
        }
        s->sh->irq_pipe = 0;
        goto execute;
    }
    if (!s->state.in_slave && !alternate && s->state.master_nmi_pending &&
        (c->stop == SATURN_RUNNING || c->stop == SATURN_SLEEP)) {
        if (s->owed) saturn_flush(s);
        s->state.master_nmi_pending = 0;
        c->pending_load = 0;
        saturn_irqlog_add(s, 0, SATURN_IRQ_NMI, 11, 15, pc);
        uint32_t target = 0;
        const unsigned ex_cycles = sh2_exception_entry(s, c, c->sr, pc + (c->stop == SATURN_SLEEP ? 2 : 0), c->vbr + 11 * 4, &target);
        c->sr |= 0xf0u;
        c->pc = target;
        c->stop = SATURN_RUNNING;
        saturn_devices_tick(s, ex_cycles);
        s->deadline = 0;
        return 1;
    }
    if (c->stop == SATURN_SLEEP && !s->state.in_slave && s->state.smpc_done &&
        saturn_smpc_clock_change(s->state.smpc[0x5f])) {
        saturn_flush(s);
        if (!s->state.master_nmi_pending) saturn_devices_tick(s, s->deadline);
        s->deadline = 0;
        return 1;
    }
    if (c->stop != SATURN_RUNNING) return 0;
    batch = !alternate && !s->state.in_slave && !s->observe && !s->probe;
    if (!batch && !s->state.in_slave && s->owed) saturn_flush(s);
    if (c->addr_err_pending) {   // CPU address error (vector 9): higher priority than any interrupt, like Saturnus
        if (s->state.slave_on) time_sync(s);   // logged at the exact bus clock
        if (s->state.ev_n < 64) { uint32_t *e = s->state.ev[s->state.ev_n++]; e[0] = (uint32_t)s->state.cycles; e[1] = 9; e[2] = c->addr_err_pending == 1 ? 9u : c->addr_err_pending; e[3] = c->addr_err_pc; }
        else s->state.ev_lost++;
        // The same latch carries the two illegal instruction exceptions (vectors 4 and 6), which save their own address.
        const unsigned vector = c->addr_err_pending == 1 ? 9u : c->addr_err_pending;
        push(s, c->sr);
        // Address error: the instruction after the last one executed (SH7604 manual 4.3.2), RTE resumes past the fault.
        push(s, vector == 9u ? c->pc : c->addr_err_pc);
        c->addr_err_pending = 0;
        c->pending_load = 0;   // I3-I0 are left as they are (4.1.2)
        c->pc = read_bus(s, c->vbr + vector * 4, 4);
        if (batch) { s->owed = 5; s->last_cycles = 5; saturn_flush(s); } else { saturn_devices_tick(s, 5); s->deadline = 0; }
        return c->stop == SATURN_RUNNING;
    }
    // Saturnus's pipeline captures EPending for an instruction when the previous instruction's
    // DoIDIF runs, so an interrupt that becomes ready after that capture lets the current
    // instruction execute and is taken before the next one.  Snapshot the ready state at the
    // normal capture point (start of a normal instruction) here; DLYIDIF/INTDIS ops override
    // next_pipe below at their own pipeline point.
    int ready_start = -1, irq = -1;
    if (!alternate && irq_possible(s)) {
        if (s->irq_lag && !s->state.in_slave) s->irq_lag = s->sh->irq_pipe = 0;   // see dma_halt: nothing is taken nor captured here
        else ready_start = saturn_irq_ready(s);
        if (s->sh->irq_pipe) irq = ready_start;
    }
    next_pipe = ready_start >= 0;

    if (irq >= 0) {
        time_sync(s);   // the interrupt is logged and taken at the exact bus clock
        saturn_irq_ack(s, (unsigned)irq);
        c->pending_load = 0;
        if (s->state.ev_n < 64) { uint32_t *e = s->state.ev[s->state.ev_n++]; e[0] = (uint32_t)s->state.cycles; e[1] = (uint32_t)irq; e[2] = saturn_irq_vector(s, (unsigned)irq); e[3] = pc; }
        else s->state.ev_lost++;
        saturn_irqlog_add(s, 0, (unsigned)irq, saturn_irq_vector(s, (unsigned)irq), saturn_irq_level(s, (unsigned)irq), pc);
        { static int iq; if (!iq) iq = getenv("SATURN_FRAMEHASH") ? 1 : -1;   // diagnostic: each interrupt taken
          if (iq > 0) fprintf(stderr, "iq f=%llu c=%llu src=%u v=%u pc=%08x sr=%04x\n", (unsigned long long)s->state.frame,
                              (unsigned long long)s->state.cycles, (unsigned)irq, saturn_irq_vector(s, (unsigned)irq), pc, c->sr); }
        uint32_t target = 0;
        const unsigned ex_cycles = sh2_exception_entry(s, c, c->sr, pc, c->vbr + saturn_irq_vector(s, (unsigned)irq) * 4, &target);
        c->sr = (c->sr & ~0xf0u) | (saturn_irq_level(s, (unsigned)irq) << 4);
        c->pc = target;
        s->sh->irq_pipe = (uint8_t)(saturn_irq_ready(s) >= 0);
        if (batch) { s->owed = ex_cycles; s->last_cycles = ex_cycles; saturn_flush(s); } else { saturn_devices_tick(s, ex_cycles); s->deadline = 0; }
        return c->stop == SATURN_RUNNING;
    }
    if (s->hle && !s->bios) {
        const uint32_t key = saturn_bus_address(pc);
        if ((key < 0x80000u || (key >= 0x060006b0u && key <= 0x0600082cu)) && saturn_hle_service_at(s, pc)) {

            if (s->state.slave_on) time_sync(s);
            c->pending_load = 0;
            if (saturn_hle_dispatch(s, pc)) return 1;
        }
    }
    // SH7604 manual 4.3.1: a fetch from an odd address or from the on-chip space is an address error.
    if (((pc & 1u) || pc >= SATURN_ONCHIP_BASE) && !s->stop_on_fault) return sh2_fault(s, 1, pc);
    if (!fetch(s, pc, &op)) return 0;
#ifdef SATURN_CODE_PROFILE
    { const uint8_t *sampled = work_ram(s, pc); if (sampled) code_sample(s, pc, sampled); }
#endif
    opf = op_flags[op];
    dly_special = s->bus_cache && (opf & OPF_DLY_SPECIAL);
    if (!s->in_dmac && !dly_special) {
        if (!(opf & OPF_UNCOND_DELAY) && !(s->bus_cache && (opf & OPF_DLY_MUL)))
            bus_fetch_wait(s, pc);
    }
execute:;
    if (s->code_seen) s->code_seen[op] = 1;
    if (opf & OPF_INTDIS) next_pipe = 0;
    // LDC.L advances timestamp before its MemRead and again after it; during the read the
    // body timestamp is already +1, which is the no-adjust case for the cache/bus helpers.
    const int is_ldcl = (op & 0xf00fu) == 0x4007u;   // LDC.L @Rm+, control reg
    const int is_stcl = (op & 0xf00fu) == 0x4003u;   // STC.L control reg, @-Rn
    s->dly_adjust = (uint8_t)(dly_special && !is_ldcl);
    // Saturnus models the multiplier pipeline with MM_until: MULS.W/MULU.W
    // reserve two clocks, MUL.L/DMULS.L/DMULU.L four.  The body runs after
    // FetchIF (entry+1) and sets MA_until from timestamp+1 (entry+2), so a
    // later multiply / fetch sees the stall exactly like the reference loop.
    if (s->bus_cache && (opf & (OPF_DLY_MUL | OPF_MUL16))) {
#if SAT_COMPAT_PROFILE == 0 || SAT_COMPAT_PROFILE == 1
        if (opf & OPF_DLY_MUL) {
            // Saturnus BEGIN_OP_DLYIDIF: timestamp++ then MA/MM update (entry+2 floor),
            // then FetchIF, which waits on MA_until unless the instruction parity skips it.
            const uint64_t t = cpu_now(s);
            uint64_t ma = s->sh->ma_until;
            if (s->sh->mm_until > ma) ma = s->sh->mm_until;
            if (ma < t + 2u) ma = t + 2u;
            uint64_t wait = 0;
            if (!(pc & 2u) && ma > t + 1u) wait = ma - (t + 1u);
            if (wait > 0xffffffffu) wait = 0;
            s->extra_cycles += 1u + (unsigned)wait;
            s->sh->ma_until = ma;
            s->sh->mm_until = ma + 4u;
        } else
#endif
        if (opf & OPF_MUL16) {
            uint64_t ma = s->sh->ma_until;
            if (s->sh->mm_until > ma) ma = s->sh->mm_until;
            const uint64_t floor = cpu_now(s) + 2u;
            if (ma < floor) ma = floor;
            s->sh->ma_until = ma;
            s->sh->mm_until = ma + 2u;
        }
    }
    (void)load_interlock(c, op);
    unsigned cycles = 1;
#ifdef SATURN_NATIVE_HEADER
    if (!s->interp_only && native_sequential(s, op, pc + 4)) {
        cycles += (opf >> OPF_EXTRA_SHIFT) & 7u;   // as the interpreter path below
        goto complete;
    }
#endif
    if (SATURN_COUNTING(s)) s->run_stats.interpreted[s->state.in_slave]++;
    const SaturnInsn i = saturn_decode(op);
    // Branch steps include their delay-slot instruction; the profiles differ in what the
    // branch itself owes (see docs/cpu/SH2.md).
    cycles = i.delay ? (i.kind == SATURN_CONDITIONAL ? 2 : SH2_BRANCH_DELAY) : 1;
    // Multi-cycle operations: the base state plus the selected profile's extra states.
    // MAC.L ($0nmF) and MAC.W ($4nmF) cost one state plus their two reads in every profile.
    cycles += (opf >> OPF_EXTRA_SHIFT) & 7u;
    switch (i.kind) {
    case SATURN_INVALID:   // general illegal instruction (4.5.4)
        if (!s->stop_on_fault) return sh2_fault(s, 4, pc);
        c->stop = SATURN_ILLEGAL; return 0;
    case SATURN_HALT:
        c->stop = SATURN_SLEEP;
        if (s->state.in_slave) return 0;   // the slave's catch-up loop ticks its timers while it sleeps
        if (!s->state.master_nmi_pending &&
            !(s->state.smpc_done && saturn_smpc_clock_change(s->state.smpc[0x5f]))) {
            // Sleep is a wait state, not a fault: time keeps flowing while the CPU waits, and any
            // interrupt at an accepted level (or an NMI / SMPC clock change) wakes it at the exact
            // bus clock of the event, like the hardware.  A main loop parked on sleep until the
            // next VBlank would otherwise end the emulation instead of resuming.
            if (s->owed) saturn_flush(s);
            uint64_t waited = 0;
            while (!s->state.master_nmi_pending &&
                   !(s->state.smpc_done && saturn_smpc_clock_change(s->state.smpc[0x5f])) &&
                   saturn_irq_ready(s) < 0) {
                const uint32_t gap = saturn_next_event(s);
                saturn_devices_tick(s, gap);
                waited += gap;
                if (waited > 4ull * saturn_frame_cycles(s)) break;   // nothing wakes it: report the stall as before
            }
            if (c->stop == SATURN_SLEEP && !s->state.master_nmi_pending &&
                !(s->state.smpc_done && saturn_smpc_clock_change(s->state.smpc[0x5f]))) {
                if (getenv("DP_SATURN_SLEEP_DEBUG"))
                    fprintf(stderr, "sleep unwoken f%llu waited=%llu pending=%08x ims=%08x sr=%04x\n",
                            (unsigned long long)s->state.frame, (unsigned long long)waited,
                            s->sh->irq_pending, (s->state.scu[0xa0] << 24) | (s->state.scu[0xa1] << 16) | (s->state.scu[0xa2] << 8) | s->state.scu[0xa3], c->sr);
                c->stop = saturn_irq_ready(s) >= 0 ? SATURN_RUNNING : SATURN_SLEEP;
            }
        }
        // Like before the wait state: a step that parks on sleep still reports progress when a wake is already
        // pending (NMI or SMPC clock change) — the next step delivers it at the exact bus clock.
        return c->stop == SATURN_RUNNING || s->state.master_nmi_pending ||
               (s->state.smpc_done && saturn_smpc_clock_change(s->state.smpc[0x5f]));
    case SATURN_SEQ: sequential(s, op, pc + 4); break;
    case SATURN_CONDITIONAL: {
        const bool condition = ((c->sr & T_BIT) != 0) == ((op & 0x0200) == 0);
        const bool take = condition != (alternate != 0);
        next = take ? pc + 4 + (uint32_t)i.displacement : pc + 2 + i.delay * 2;
        // BT/BF take three states when taken in the hardware, Ymir and Yabause profiles (four in
        // Yabause).  BT/S and BF/S add their delay slot, which this step executes.
        cycles = saturn_sh2_branch_states(op, take ? 1 : 0);
        break;
    }
    case SATURN_CALL:
        c->pr = pc + 4;
        if ((op >> 12) == 11) next = pc + 4 + (uint32_t)i.displacement;
        else next = c->r[i.reg] + (i.relative ? pc + 4 : 0);
        break;
    case SATURN_BRANCH: next = pc + 4 + (uint32_t)i.displacement; break;
    case SATURN_INDIRECT: next = c->r[i.reg] + (i.relative ? pc + 4 : 0); break;
    case SATURN_RETURN:
        if (op == 0x002b) {
            next = pop(s);
            c->sr = pop(s) & SR_MASK;
            // RTE's Branch<delayed> captures the restored-SR state in the delay-slot pipeline.
            next_pipe = saturn_irq_ready(s) >= 0;
        } else next = c->pr;
        break;
    case SATURN_TRAP:
        push(s, c->sr);
        push(s, pc + 2);
        SAT_EV(s, SAT_EV_EXC, s->state.in_slave ? 1u : 0u, c->pc, op & 255u, 0, 0xc300u);   // TRAPA
        next = read_bus(s, c->vbr + (op & 255) * 4, 4);
        break;
    }
    if (i.delay) {
        if (c->stop != SATURN_RUNNING) return 0;
        // Saturnus executes the branch and its delay slot as two pipeline steps: the branch states
        // come before the slot base state and its memory accesses.  Our step groups them, so charge
        // the branch share before the slot so slot accesses see the right timestamp.
        if (cycles > 1u) {
            const bool taken = (((c->sr & T_BIT) != 0) == ((op & 0x0200) == 0)) != (alternate != 0);
            charge_branch(s, cycles, i.kind != SATURN_CONDITIONAL || (taken && !(next & 2u)));
            cycles = 1u;
        }
        uint16_t slot;
        if (!fetch(s, pc + 2, &slot)) return 0;
        if (s->code_seen) s->code_seen[slot] = 1;
        if (op_flags[slot] & OPF_INTDIS) next_pipe = 0;
        (void)load_interlock(c, slot);
#ifdef SATURN_NATIVE_HEADER
        if (!s->interp_only && native_sequential(s, slot, next + 2)) goto complete;
#endif
        if (SATURN_COUNTING(s)) s->run_stats.interpreted[s->state.in_slave]++;
        const SaturnFlow kind = saturn_decode(slot).kind;
        if (kind != SATURN_SEQ) {
            // Illegal slot instruction (4.5.3): the jump destination is saved.
            if (kind != SATURN_HALT && !s->stop_on_fault) return sh2_fault(s, 6, next);
            c->stop = SATURN_SLOT_ILLEGAL;
            return 0;
        }
        sequential(s, slot, next + 2);
    }
#ifdef SATURN_NATIVE_HEADER
complete:
#endif
    if (c->stop != SATURN_RUNNING) { s->dly_adjust = 0; return 0; }
    if (dly_special) {
        s->dly_adjust = 0;
        if (is_ldcl) s->extra_cycles += 2u;        // timestamp++ before and after MemRead
        else if (is_stcl) s->extra_cycles += 1u;   // timestamp++ after MemWrite, before FetchIF
        const unsigned cpu = s->state.in_slave ? 1 : 0;

        const uint64_t t = cpu_now(s);
        const uint64_t mu = s->sh->ma_until;
        if (!(pc & 2u) && mu > t && mu - t <= 0xffffffffu)
            s->extra_cycles += (unsigned)(mu - t);
    }
    cycles += s->extra_cycles; s->extra_cycles = 0;
    c->pc = next;
    s->sh->irq_pipe = (uint8_t)(next_pipe != 0);
    c->fault_pc = 0;
    c->fault_opcode = 0;
    if (batch) {
        s->batched_steps++;
        s->owed += cycles;
        if (s->owed >= s->deadline) { s->last_cycles = cycles; saturn_flush(s); }
    } else {
        saturn_devices_tick(s, cycles);
        if (!s->state.in_slave) s->deadline = 0;   // the slave only ticked its own timers
    }
    if (s->bus_halt) bus_halt_drain(s);
    return 1;
}

static int step_inner(Saturn *s, int alternate)
{
    return step_body(s, alternate, 0);
}


// The slave SH-2 runs concurrently with the master: after each master step it executes instructions until its clock
// has caught up with the master's bus clock.  Its context is selected for the duration (s->sh is its SaturnSh2; the
// bus code addresses s->sh); while it is selected, device ticks only advance its own on-chip timers.


#ifdef SATURN_TRACE_PROFILE
#define TRACE_ADD(field, amount) do { \
    if (!s->trace_valid && s->state.frame >= s->block_first && (!s->block_end || s->state.frame < s->block_end)) \
        s->trace_stats.field += (amount); \
} while (0)
#else
#define TRACE_ADD(field, amount) ((void)0)
#endif
#define TRACE_FAIL(field) do { TRACE_ADD(field, 1); return 0; } while (0)

/* Wait loops: a few instructions that only load from places which stay put
 * until a device event, test, and branch back.  Both SH-2s spend most of their
 * time in them (work RAM flags, VDP2 TVSTAT, the slave's input capture), so
 * laps are skipped instead of run, same state as stepping. */
enum { WAIT_MAX = 6, WAIT_PURE = 0x100, /* TVSTAT: the caller must run it to know it holds */
       WAIT_COUNT = 0x200 /* DT Rn (register in bits 12..15): the loop ends when the register is zero */ };

static const uint8_t *wait_ram(const Saturn *s, uint32_t phys, unsigned size)
{
    if (phys & (size - 1u)) return NULL;
    if ((phys & 0x1ff00000u) == SATURN_WRAM_H) return s->state.wram + SATURN_WRAM_SIZE + (phys & (SATURN_WRAM_SIZE - 1u));
    if ((phys & 0x1ff00000u) == SATURN_WRAM_L) return s->state.wram + (phys & (SATURN_WRAM_SIZE - 1u));
    return NULL;
}

static uint32_t wait_extend(const uint8_t *b, unsigned size)
{
    if (size == 1) return (uint32_t)(int8_t)b[0];
    if (size == 2) return (uint32_t)(int16_t)((b[0] << 8) | b[1]);
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];
}

#ifdef SATURN_WAIT_PROFILE
/* Diagnostic build only. Count per logical PC and CPU, including the
 * slave checks made while the master is still selected. */
typedef struct {
    uint32_t pc;
    unsigned side;
    uint64_t calls, accepted, skipped, reject[6];
} WaitStats;
static WaitStats wait_stats[8192], overflow;

static void wait_report(void)
{
    fprintf(stderr, "wait cpu pc calls accepted skipped unmapped limit delayed range syntax live\n");
    for (unsigned i = 0; i <= 8192; ++i) {
        const WaitStats *w = i == 8192 ? &overflow : &wait_stats[i];
        if (!w->calls && !w->skipped) continue;
        fprintf(stderr, "wait %u %08x %llu %llu %llu", i == 8192 ? 2 : w->side, w->pc,
                (unsigned long long)w->calls, (unsigned long long)w->accepted, (unsigned long long)w->skipped);
        for (unsigned k = 0; k < 6; ++k) fprintf(stderr, " %llu", (unsigned long long)w->reject[k]);
        fputc('\n', stderr);
    }
}

static WaitStats *wait_site(unsigned side, uint32_t pc)
{
    static int started;
    if (!started) { atexit(wait_report); started = 1; }
    unsigned index = ((pc >> 1) ^ (pc >> 13) ^ (side << 12)) & 8191;
    for (unsigned k = 0; k < 32; ++k) {
        WaitStats *w = &wait_stats[(index + k) & 8191];
        if (!w->calls && !w->skipped) { w->pc = pc; w->side = side; }
        if (w->pc == pc && w->side == side) return w;
    }
    return &overflow;
}
#define WAIT_REJECT(reason) do { stats->reject[reason]++; return 0; } while (0)
#define WAIT_SKIPPED(side, pc, laps) (wait_site(side, pc)->skipped += (laps))
#else
#define WAIT_REJECT(reason) return 0
#define WAIT_SKIPPED(side, pc, laps) ((void)0)
#endif

/* The length of the wait loop `c` is in (0: it is in none, or about to leave),
 * evaluated without running anything: the rest of this lap, then a whole one. */
static unsigned wait_loop(const Saturn *s, const SaturnCpu *c, const uint8_t *onchip)
{
    const uint32_t pc = c->pc;
#ifdef SATURN_WAIT_PROFILE
    WaitStats *stats = wait_site(c == &s->state.sh2[1].cpu, pc);
    stats->calls++;
#endif
    uint32_t end = pc;
    uint16_t branch = 0;
#ifdef SATURN_WAIT_CACHE
    /* Validate the scan itself, including negative results. No pointers or
     * simulated values survive a call. A bank edge takes the original path. */
    typedef struct {
        uint32_t pc;
        uint16_t branch;
        uint8_t bytes[2 * WAIT_MAX], offset, reject;
    } Scan;
    static _Thread_local Scan scans[64];
    Scan *scan = &scans[(pc >> 1) & 63];
    const uint8_t *live = wait_ram(s, saturn_bus_address(pc), 2);
    if (live && (pc & (SATURN_WRAM_SIZE - 1u)) < SATURN_WRAM_SIZE - sizeof scan->bytes) {
        if (scan->pc != pc || memcmp(scan->bytes, live, sizeof scan->bytes)) {
            scan->pc = pc;
            memcpy(scan->bytes, live, sizeof scan->bytes);
            scan->reject = 1;
            for (unsigned i = 0; i < sizeof scan->bytes; i += 2) {
                unsigned top = live[i] & 0xfd;
                if (top == 0x8d) { scan->reject = 2; break; }
                if (top == 0x89) {
                    scan->offset = i;
                    scan->branch = (uint16_t)((live[i] << 8) | live[i+1]);
                    scan->reject = 0;
                    break;
                }
            }
        }
        if (scan->reject) WAIT_REJECT(scan->reject);
        end += scan->offset;
        branch = scan->branch;
    } else
#endif
    for (unsigned k = 0;; k++, end += 2) {
        const uint8_t *b = wait_ram(s, saturn_bus_address(end), 2);
        if (!b || k == WAIT_MAX) WAIT_REJECT(b ? 1 : 0);
        /* A delayed branch cannot be part of the straight-line body. */
        if ((b[0] & 0xfd) == 0x8d) WAIT_REJECT(2);
        if ((b[0] & 0xfd) == 0x89) { branch = (uint16_t)((b[0] << 8) | b[1]); break; }   /* BT, BF */
    }
    const uint32_t head = end + 4u + 2u * (uint32_t)(int8_t)branch;
    if (head > pc || end - head >= 2u * WAIT_MAX) WAIT_REJECT(3);
    uint32_t r[16];
    memcpy(r, c->r, sizeof r);
    unsigned t = c->sr & 1u, unknown = 0;
    int counted = -1;   /* DT Rn inside the body: WAIT_COUNT below, the register in bits 12..15 */
    unsigned written = 0;   /* registers a load or a transfer of the body writes */
    for (unsigned pass = 0; pass < 2; pass++) {
        for (uint32_t at = pass ? head : pc; at < end; at += 2) {
            const uint8_t *code = wait_ram(s, saturn_bus_address(at), 2);
            if (!code) WAIT_REJECT(0);
            const unsigned op = (code[0] << 8) | code[1];
            const unsigned n = (op >> 8) & 15u, m = (op >> 4) & 15u, d = op & 15u, imm = op & 0xffu;
            uint32_t addr = 0;
            unsigned size = 0, to = n;
            switch (op >> 12) {
            case 0x0: if (op != 0x0009) WAIT_REJECT(4); break;                                      /* NOP */
            case 0x2: if (d != 8) WAIT_REJECT(4); t = !(r[n] & r[m]); break;                        /* TST */
            case 0x3:
                if (d == 0) t = r[n] == r[m];
                else if (d == 2) t = r[n] >= r[m];
                else if (d == 3) t = (int32_t)r[n] >= (int32_t)r[m];
                else if (d == 6) t = r[n] > r[m];
                else if (d == 7) t = (int32_t)r[n] > (int32_t)r[m];
                else WAIT_REJECT(4);
                break;
            case 0x4:
                if (imm == 0x11) t = (int32_t)r[n] >= 0;
                else if (imm == 0x15) t = (int32_t)r[n] > 0;
                /* DT Rn: the loop is counted, it ends by itself once Rn reaches 0 (no device event needed) */
                else if (imm == 0x10) { counted = n; r[n]--; t = r[n] == 0; }
                else WAIT_REJECT(4);
                break;
            case 0x5: size = 4; addr = r[m] + 4u * d; break;
            case 0x6:
                if (d <= 2) { size = 1u << d; addr = r[m]; }
                else if (d == 3) { r[n] = r[m]; written |= 1u << n; }
                else if (d == 12) { r[n] = r[m] & 0xffu; written |= 1u << n; }
                else if (d == 13) { r[n] = r[m] & 0xffffu; written |= 1u << n; }
                else if (d == 14) { r[n] = (uint32_t)(int8_t)r[m]; written |= 1u << n; }
                else if (d == 15) { r[n] = (uint32_t)(int16_t)r[m]; written |= 1u << n; }
                else WAIT_REJECT(4);
                break;
            case 0x8:
                if (n == 4 || n == 5) { size = n - 3u; addr = r[m] + size * d; to = 0; }
                else if (n == 8) t = r[0] == (uint32_t)(int8_t)imm;
                else WAIT_REJECT(4);
                break;
            case 0x9: size = 2; addr = at + 4u + 2u * imm; break;
            case 0xc:
                if (n >= 4 && n <= 6) { size = 1u << (n - 4u); addr = c->gbr + size * imm; to = 0; }
                else if (n == 8) t = !(r[0] & imm);
                else if (n == 9) { r[0] &= imm; written |= 1u; }
                else WAIT_REJECT(4);
                break;
            case 0xd: size = 4; addr = (at & ~3u) + 4u + 4u * imm; break;
            case 0xe: r[n] = (uint32_t)(int8_t)imm; written |= 1u << n; break;
            default: WAIT_REJECT(4);
            }
            if (!size) continue;
            const uint8_t *b = wait_ram(s, saturn_bus_address(addr), size);
            if (b) { r[to] = wait_extend(b, size); written |= 1u << to; continue; }
            if (addr == 0xfffffe11u && size == 1) { r[to] = (uint32_t)(int8_t)onchip[0x11]; written |= 1u << to; continue; }   /* FTCSR */
            /* TVSTAT, read then tested on bits that only move between lines */
            const uint8_t *next = wait_ram(s, saturn_bus_address(at + 2u), 2);
            if (size != 2 || to != 0 || at + 2u >= end || !next || next[0] != 0xc8 || (next[1] & 0x06) ||
                saturn_physical(addr) != SATURN_VDP2_REGS + 4u)
                WAIT_REJECT(5);
            unknown = WAIT_PURE; written |= 1u << to;
        }
        if (!unknown && t != (((branch >> 8) & 0xffu) == 0x89)) WAIT_REJECT(5);
    }
    /* A register the body loads or transfers is not a count of the laps: the DT only tests it */
    if (counted >= 0 && (written >> counted & 1u)) counted = -1;
#ifdef SATURN_WAIT_PROFILE
    stats->accepted++;
#endif
    return ((end - head) / 2u + 1u) | unknown | (counted < 0 ? 0u : WAIT_COUNT | (unsigned)counted << 12);
}

#ifdef SATURN_WAIT_CACHE_TEST
unsigned saturn_test_wait(const Saturn *s)
{
    return wait_loop(s, &s->sh->cpu, s->sh->onchip);
}
#endif

/* The slave only waits: nothing it does can be seen.  With its timer
 * interrupts and watchdog off, only the master or a device event ends that. */
static unsigned slave_waits(const Saturn *s, const SaturnCpu *c, const uint8_t *onchip)
{
    if ((onchip[0x10] & 0x0e) || (onchip[0x80] & 0x20)) return 0;
    const unsigned n = wait_loop(s, c, onchip);
    return n & WAIT_PURE ? 0 : n;
}

enum { SLAVE_SKIP_GAP = 128 };

/* With the slave selected and far behind: skips whole laps of its wait loop,
 * keeping at least one to run, same state as stepping. */
static
#if defined(__GNUC__)
__attribute__((noinline))
#endif
void slave_skip_wait(Saturn *s, uint64_t target)
{
    if (s->observe || s->probe || s->state.slave_wait || s->sh->cpu.stop != SATURN_RUNNING) return;
    const unsigned n = slave_waits(s, &s->sh->cpu, s->sh->onchip);
    if (!n) return;
    for (unsigned i = 0; i < n; i++) step_inner(s, 0);   /* settles the registers */
    const SaturnCpu was = s->sh->cpu;
    const uint64_t from = s->state.slave_cycles;
    for (unsigned i = 0; i < n; i++) step_inner(s, 0);
    const uint64_t lap = s->state.slave_cycles - from;
    if (!lap || s->sh->cpu.pc != was.pc || s->sh->cpu.sr != was.sr ||
        memcmp(s->sh->cpu.r, was.r, sizeof was.r) || target <= s->state.slave_cycles + 2 * lap)
        return;
    const uint64_t laps = (target - s->state.slave_cycles - 1u) / lap - 1u;
    if (laps * lap <= 0x10000u) {
        WAIT_SKIPPED(1, was.pc, laps);
        saturn_devices_tick(s, (unsigned)(laps * lap));
    }
}

/* Sample instruction candidates independently of permission to defer
 * the slave. Never cross a WRAM bank boundary for the 16-byte snapshot. */
static void sample_candidate(const Saturn *s, uint32_t pc)
{
    if (s->state.frame < s->block_first || (s->block_end && s->state.frame >= s->block_end) ||
        (pc & 1u) || (pc & (SATURN_WRAM_SIZE - 1u)) > SATURN_WRAM_SIZE - 16u) return;
    const uint8_t *code = work_ram(s, pc);
    if (code) s->block_sample(pc, code);
}

/* Input capture poll on the slave: MOV.B @Rm,R0, TST Rn,R0,
 * BT/S back with ADD #imm,Rk. The master may write between any two
 * steps, so read the live word at each entry and stop at its clock. */
static inline int slave_poll_step(Saturn *s)
{
    SaturnCpu *c = &s->sh->cpu;
    const uint32_t pc = c->pc;
    if (pc - SATURN_WRAM_H >= SATURN_WRAM_SIZE - 3u || (pc & 1u) ||
        (c->sr & 0xf0u) != 0xf0u || s->sh->irq_pipe || c->addr_err_pending ||
        s->interp_only || s->observe || s->observe_opcode || s->probe ||
        s->bus_halt || s->in_dmac || bus_uncached_read || UNLIKELY_DIAG()) return 0;
    const uint8_t *b = work_ram(s, pc);
    const unsigned op = b[0] * 256u + b[1], m = (op >> 4) & 15u;
    uint32_t next = pc + 2;
    if ((op & 0xff0f) == 0x6000 && c->r[m] == 0xfffffe11u) {
        bus_fetch_wait(s, pc);
        onchip_read_charge(s, 0xfffffe11u);
        c->r[0] = (uint32_t)(int8_t)s->sh->onchip[0x11];
        (void)load_interlock(c, op);
    } else if ((op & 0xff0f) == 0x2008) {
        bus_fetch_wait(s, pc);
        set_t(c, !(c->r[0] & c->r[m]));
        c->pending_load = 0;
    } else if (op == 0x8dfc && (b[2] >> 4) == 7) {
        const int taken = c->sr & T_BIT;
        next = taken ? pc - 4 : pc + 4;
        bus_fetch_wait(s, pc);
        charge_branch(s, taken ? SH2_COND_DELAY_TAKE : SH2_COND_DELAY_NOT, taken && !(next & 2u));
        c->r[b[2] & 15] += (uint32_t)(int8_t)b[3];
        c->pending_load = 0;
        if (s->code_seen) s->code_seen[b[2] * 256u + b[3]] = 1;
    } else return 0;
    if (s->code_seen) s->code_seen[op] = 1;
    c->pc = next;
    c->fault_pc = c->fault_opcode = 0;
    const unsigned cycles = 1u + s->extra_cycles;
    s->extra_cycles = 0;
    saturn_devices_tick(s, cycles);
    return 1;
}

static unsigned long long slave_steps;   // diagnostic: instructions run by the slave (DEEPEEL_SAT_SLAVEDBG)
static int slave_debug(void)
{
    static int v = -1;
    if (v < 0) v = getenv("DEEPEEL_SAT_SLAVEDBG") != NULL;
    return v;
}

/* The slave parked in an FTCSR poll: MOV.B @Rm,R0 with Rm = FTCSR, TST R0,Rj,
 * BT/S back to the load, ADD #imm,Rk in the slot, entered at any of the three.
 * Until its own timers raise a flag, every lap runs the same way and only Rk
 * moves: the state at the master's clock is computed with the cycle accounting
 * of the stepping (the load one cycle, the aligned test's wait for MA, the
 * taken branch and its slot three).  An instruction starts when the slave's
 * clock is still below the target, as in the catch-up loop.  Valid while no
 * timer event of the slave comes first: otherwise the steps run. */
static
#if defined(__GNUC__)
__attribute__((noinline))
#endif
int slave_park(Saturn *s, uint64_t target)
{
    SaturnSh2 *sh = &s->state.sh2[1];
    SaturnCpu *c = &sh->cpu;
    const uint32_t pc = c->pc;
    if (!s->bus_cache || s->no_park || (c->sr & 0xf0u) != 0xf0u || c->addr_err_pending || (pc & 1u) || s->interp_only || s->observe ||
        s->observe_opcode || s->probe || s->bus_halt || s->in_dmac || bus_uncached_read ||
        s->state.master_ici || UNLIKELY_DIAG() || saturn_scudsp_deadline(s) != UINT32_MAX) return 0;
    const uint8_t *here = work_ram(s, pc);
    if (!here || (pc & (SATURN_WRAM_SIZE - 1u)) > SATURN_WRAM_SIZE - 8u) return 0;
    const unsigned op = here[0] * 256u + here[1];
    unsigned phase;
    if ((op & 0xff0fu) == 0x6000u) phase = 0;          // the load
    else if ((op & 0xff0fu) == 0x2008u) phase = 1;     // the test
    else if (op == 0x8dfcu) phase = 2;                 // the branch
    else return 0;
    const uint32_t base = pc - 2u * phase;
    if ((base & (SATURN_WRAM_SIZE - 1u)) < 4u || (base & (SATURN_WRAM_SIZE - 1u)) > SATURN_WRAM_SIZE - 8u) return 0;
    const uint8_t *k = work_ram(s, base);
    const unsigned load = k[0] * 256u + k[1], test = k[2] * 256u + k[3], slot = k[6] * 256u + k[7];   // the slot: ADD #imm,Rk
    if ((load & 0xff0fu) != 0x6000u || (test & 0xff0fu) != 0x2008u || k[4] != 0x8d || k[5] != 0xfc ||
        (k[6] >> 4) != 7u || c->r[(load >> 4) & 15u] != 0xfffffe11u) return 0;
    const unsigned j = (test >> 4) & 15u, counter = k[6] & 15u;
    const uint32_t value = (uint32_t)(int8_t)sh->onchip[0x11];
    // The laps continue while the tested bits stay clear: Rj, or the byte
    // itself when the test reads R0 (R0 or the counted register is the mask).
    if (value & ((j == 0u || j == counter) ? value : c->r[j])) return 0;
    if (phase == 1 && (c->r[0] & c->r[j])) return 0;   // this test leaves the loop
    if (phase == 2 && !(c->sr & T_BIT)) return 0;      // this branch is not taken
    const uint32_t event = sh_timer_event(sh, UINT32_MAX, &(unsigned){0});
    if (target - s->state.slave_cycles >= event) { TRACE_ADD(park_event, 1); return 0; }
    TRACE_ADD(park_calls, 1);
    const uint64_t start = s->state.slave_cycles;
    uint64_t at = start, ma = sh->ma_until;
    unsigned laps = 0, loaded = 0, tested = 0;
    // One instruction: `at` is its start, `ma` the load deadline in force.
    for (;;) {
        if (at >= target) break;
        uint64_t wait = 0;
        if (phase == 0) {
            if (!(base & 2u) && ma > at && ma - at <= 0xffffffffu) wait = ma - at;   // an aligned fetch waits for MA
            const uint64_t floor = at + wait + 2u;
            ma = ((ma > floor ? ma : floor) + 11u) & ~1ull;
            at += 1u + wait; phase = 1; loaded = 1;
        } else if (phase == 1) {
            if (!((base + 2u) & 2u) && ma > at && ma - at <= 0xffffffffu) wait = ma - at;
            at += 1u + wait; phase = 2; tested = 1;
        } else {
            // The aligned branch fetches after the load's deadline; charge_branch
            // then waits for an aligned target, which that fetch already reached.
            if (!(base & 2u) && ma > at && ma - at <= 0xffffffffu) wait = ma - at;
            at += wait;
            wait = 0;
            if (!(base & 2u) && ma > at + 1u && ma - at - 1u <= 0xffffffffu) wait = ma - (at + 1u);
            at += 3u + wait; phase = 0; laps++;
            if (at >= target) break;
            // From an odd start when the load and the branch are aligned, from an
            // even one when only the test is, every lap lasts 16 cycles and the
            // next load starts on the same parity (the other start lasts 15 or 17
            // once).  The deadline in force must be over: the load sets its own,
            // 13 cycles after its start.  The test ends 2 cycles after an
            // unaligned load, 13 after an aligned one.
            if ((at & 1u) == !(base & 2u) && ma <= at + 2u) {
                const uint64_t length = 16u;
                const uint64_t test_end = base & 2u ? 13u : 2u;
                const uint64_t rest = target - at;
                if (rest > length) {   // whole laps at once, then the last instruction by its offset
                    const uint64_t q = rest / length, r = rest % length;
                    laps += (unsigned)q;
                    loaded = 1;
                    tested |= q != 0;
                    if (!r) { at += q * length; ma = (at + 13u - length) & ~1ull; }   // the next load starts at the target
                    else {
                        ma = (at + q * length + 13u) & ~1ull;   // the load of the last lap entered
                        if (r == 1u) { at += q * length + 1u; phase = 1; }
                        else if (r <= test_end) { at += q * length + test_end; phase = 2; }
                        else { at += (q + 1u) * length; phase = 0; laps++; }
                    }
                    break;
                }
            }
        }
    }
    if (at == start) return 1;   // the target came first: nothing ran, not even a tick
    c->pc = base + 2u * phase;
    c->r[counter] += (uint32_t)(int8_t)k[7] * laps;
    if (loaded) c->r[0] = value;
    if (tested) set_t(c, 1);
    c->pending_load = phase == 1;
    c->fault_pc = c->fault_opcode = 0;
    sh->irq_pipe = 0;
    sh->ma_until = ma;
    if (s->code_seen) {
        if (loaded) s->code_seen[load] = 1;
        if (tested) s->code_seen[test] = 1;
        if (laps) s->code_seen[0x8dfc] = s->code_seen[slot] = 1;
    }
    const unsigned cycles = (unsigned)(at - start);
    frt_tick(sh->onchip, &sh->frt_acc, cycles);
    wdt_tick(sh->onchip, &sh->wdt_acc, &sh->irq_pending, cycles);
    saturn_scudsp_tick(s, cycles);
    s->state.slave_cycles = at;
    TRACE_ADD(park_hits, 1);
    TRACE_ADD(park_laps, laps);
    return 1;
}

static
#if defined(__GNUC__)
__attribute__((noinline))
#endif
void slave_catch_up_run(Saturn *s)
{
    const uint64_t target = s->state.cycles + s->owed;
    if (s->state.slave_wait || s->state.sh2[1].cpu.stop != SATURN_RUNNING) saturn_slave_idle(s, target);
    else if (slave_park(s, target)) { /* computed, nothing to select */ }
    else {
        saturn_select(s, 1);
        if (target - s->state.slave_cycles > SLAVE_SKIP_GAP) slave_skip_wait(s, target);
        while (s->state.slave_cycles < target) {
            if (s->state.slave_wait || s->sh->cpu.stop != SATURN_RUNNING) {   // idle: only the on-chip timers advance
                const uint64_t gap = target - s->state.slave_cycles;
                saturn_devices_tick(s, gap > 0x10000 ? 0x10000u : (unsigned)gap);
            } else {
                if (s->block_sample && s->block_cpu == 1) sample_candidate(s, s->sh->cpu.pc);
#ifdef SATURN_CODE_PROFILE
                { const uint8_t *sampled = work_ram(s, s->sh->cpu.pc); if (sampled) code_sample(s, s->sh->cpu.pc, sampled); }
#endif
                if (!slave_poll_step(s)) step_inner(s, 0);
                if (slave_debug()) slave_steps++;
            }
        }
        saturn_select(s, 0);
    }
    if (s->state.master_ici) { s->state.master_ici = 0; time_sync(s); saturn_ici(s, 0); }
}

#ifdef SATURN_PARK_TEST
// The catch-up as it was before the park and the wait skip: every step of the slave, one at a time.
int saturn_test_trace;   // the test sets it: every step is printed
void saturn_test_slave_steps(Saturn *s, uint64_t target)
{
    saturn_select(s, 1);
    while (s->state.slave_cycles < target) {
        if (saturn_test_trace)
            fprintf(stderr, "    step pc=%08x at=%llu ma=%llu extra=%u dly=%u ma_now=%llu ->", s->sh->cpu.pc,
                    (unsigned long long)s->state.slave_cycles, (unsigned long long)s->sh->ma_until, s->extra_cycles, s->dly_adjust,
                    (unsigned long long)cpu_now(s));
        if (s->sh->cpu.stop != SATURN_RUNNING) {   // stopped: only its on-chip timers advance, as the catch-up loop does
            const uint64_t gap = target - s->state.slave_cycles;
            saturn_devices_tick(s, gap > 0x10000 ? 0x10000u : (unsigned)gap);
        } else if (!slave_poll_step(s)) step_inner(s, 0);
        if (saturn_test_trace)
            fprintf(stderr, " at=%llu ma=%llu\n", (unsigned long long)s->state.slave_cycles, (unsigned long long)s->sh->ma_until);
    }
    saturn_select(s, 0);
}
// The catch-up itself, for a target the test sets as the master's owed cycles.
void saturn_test_catch_up(Saturn *s) { slave_catch_up_run(s); }
#endif

// Called after every master step: the common case (slave off, or already ahead of the master) stays inline and costs two compares.
static inline void slave_catch_up(Saturn *s)
{
    if (!s->state.slave_on || s->state.slave_cycles >= s->state.cycles + s->owed) return;
    if (saturn_slave_wait_step(s, s->state.cycles + s->owed)) return;
    slave_catch_up_run(s);
}

static int step_branch_diag(Saturn *s, int alternate)
{
    const uint32_t dbg_pc = s->sh->cpu.pc;
    const uint64_t dbg_cycles = s->state.cycles + s->owed;
    const uint64_t dbg_frame = s->state.frame;
    const int dbg_master = !s->state.in_slave;
    // diagnostic: DEEPEEL_SAT_CYCLETRACE=FROM:TO logs every master instruction of those frames (twin of REF_CYCLETRACE; `deepeel desync cyclediff`)
    static int ct_on = -1; static long ct_from, ct_to; static FILE *ct_f; SaturnCpu ct_pre;
    if (ct_on < 0) {   // DEEPEEL_SAT_CYCLETRACE_OUT=path sends the trace to a file or a FIFO (`desync cyclediff` reads two live) instead of stderr
        ct_on = 0; const char *e = getenv("DEEPEEL_SAT_CYCLETRACE"), *o = getenv("DEEPEEL_SAT_CYCLETRACE_OUT");
        if (e && sscanf(e, "%ld:%ld", &ct_from, &ct_to) == 2) { ct_on = 1; ct_f = o && *o ? fopen(o, "w") : stderr; if (!ct_f) ct_f = stderr; if (ct_f != stderr) setvbuf(ct_f, NULL, _IOFBF, 1 << 20); }
    }
    const int ct_act = ct_on > 0 && dbg_master && (long)dbg_frame >= ct_from && (long)dbg_frame <= ct_to;
    if (ct_act) ct_pre = s->sh->cpu;
    { static int ps = -1; static unsigned pf, pstart, pend, pstep, pnext;
      if (ps < 0) { ps = 0; const char *e = getenv("DEEPEEL_SAT_PCSPAN");
        if (e) { char *q; pf = (unsigned)strtoul(e, &q, 10); if (*q==':') { pstart = (unsigned)strtoul(q+1, &q, 10); if (*q==':') { pend = (unsigned)strtoul(q+1, &q, 10); if (*q==':') { pstep = (unsigned)strtoul(q+1, NULL, 10); ps = 1; pnext = pstart; } } } } }
      if (ps > 0 && dbg_master && (unsigned)dbg_frame == pf) {
        const unsigned ph = s->state.video_phase + (unsigned)(dbg_cycles - s->state.cycles);
        if (ph >= pnext && ph < pend) { fprintf(stderr, "dspan f=%llu t=%u pc=%06x\n", (unsigned long long)dbg_frame, ph, dbg_pc); pnext = ph + pstep; }
      }
    }
    const int ok = step_inner(s, alternate);
    if (ct_act) {
        fprintf(ct_f, "ct f=%llu pc=%08x npc=%08x d=%d r=%x,%x,%x,%x,%x,%x,%x,%x,%x,%x,%x,%x,%x,%x,%x,%x sr=%x pr=%x gbr=%x vbr=%x mac=%x,%x\n", (unsigned long long)dbg_frame, dbg_pc, s->sh->cpu.pc,
                (int)(s->state.cycles + s->owed - dbg_cycles), ct_pre.r[0], ct_pre.r[1], ct_pre.r[2], ct_pre.r[3], ct_pre.r[4], ct_pre.r[5], ct_pre.r[6], ct_pre.r[7], ct_pre.r[8], ct_pre.r[9], ct_pre.r[10], ct_pre.r[11],
                ct_pre.r[12], ct_pre.r[13], ct_pre.r[14], ct_pre.r[15], ct_pre.sr, ct_pre.pr, ct_pre.gbr, ct_pre.vbr, ct_pre.mach, ct_pre.macl);
    }
    {
        static long it_frame = -2, it_end = -1;
        static uint32_t it_lo, it_hi;
        if (it_frame == -2) {
            const char *e = getenv("DEEPEEL_SAT_INSTR");
            it_frame = -1;
            if (e) { long f, last; unsigned lo, hi; const int n = sscanf(e, "%ld:%x:%x:%ld", &f, &lo, &hi, &last);   // optional last frame
                if (n >= 3) { it_frame = f; it_end = n == 4 ? last : f; it_lo = lo; it_hi = hi; } }
        }
        if (it_frame >= 0 && dbg_master && dbg_frame >= (uint64_t)it_frame && dbg_frame <= (uint64_t)it_end && dbg_pc >= it_lo && dbg_pc <= it_hi)
            fprintf(stderr, "instr f=%llu t=%u pc0=%08x pc1=%08x d=%llu r4=%08x r5=%08x bu=%llu ma=%llu\n", (unsigned long long)dbg_frame, (unsigned)(s->state.video_phase + s->owed + s->extra_cycles), dbg_pc, s->sh->cpu.pc,
                    (unsigned long long)(s->state.cycles + s->owed - dbg_cycles), s->sh->cpu.r[4], s->sh->cpu.r[5],
                    (unsigned long long)(s->state.bus_until - (s->state.cycles - s->state.video_phase)), (unsigned long long)(s->state.sh2[0].ma_until - (s->state.cycles - s->state.video_phase)));
    }
    if (!s->state.in_slave) slave_catch_up(s);
    {   // diagnostic: DEEPEEL_SAT_SLAVEDBG=1 prints the slave instructions run per frame
        static uint64_t sf = ~0ull; static unsigned long long at = 0;
        if (slave_debug()) {
            if (dbg_frame != sf) {
                if (sf != ~0ull && slave_steps - at) fprintf(stderr, "slave steps frame=%llu n=%llu sp=%08x pc=%08x gbr=%08x bcr1=%02x%02x/%02x%02x\n", (unsigned long long)sf, slave_steps - at, s->state.sh2[1].cpu.r[15], s->state.sh2[1].cpu.pc, s->state.sh2[1].cpu.gbr, s->state.sh2[1].onchip[0x1e2], s->state.sh2[1].onchip[0x1e3], s->state.sh2[0].onchip[0x1e2], s->state.sh2[0].onchip[0x1e3]);
                sf = dbg_frame; at = slave_steps;
            }
        }
    }
    return ok;
}

int saturn_step_branch(Saturn *s, int alternate)
{
    if (UNLIKELY_DIAG()) return step_branch_diag(s, alternate);
    const int ok = step_inner(s, alternate);
    if (!s->state.in_slave) slave_catch_up(s);
    return ok;
}

int saturn_step(Saturn *s)
{
    return saturn_step_branch(s, 0);
}

/* ---- wait loops ------------------------------------------------------------ */

enum { IDLE_ROOM = 48 };

/* A wait loop that ticks the devices at every step (a TVSTAT poll, or a slave
 * SH-2 that is on): possible when the slave only waits too.  Two real laps,
 * then one tick for every lap that ends before the next device event, and one
 * last real lap. */
static uint32_t idle_ticked(Saturn *s, uint32_t max_steps, unsigned n, uint32_t counted)
{
    const uint32_t head = s->sh->cpu.pc;
    if (max_steps < 4u * n || saturn_next_event(s) - s->owed < IDLE_ROOM) return 0;
    uint32_t used = 0, room = 0;
    uint64_t before = 0;
    for (unsigned lap = 0; lap < 2; lap++) {
        before = s->state.cycles + s->owed;
        room = saturn_next_event(s) - s->owed;
        for (unsigned i = 0; i < n; i++, used++)
            if (!saturn_step(s)) return used;
        if (s->sh->cpu.pc != head) return used;
    }
    const uint32_t cost = (uint32_t)(s->state.cycles + s->owed - before);
    if (!cost || cost >= room) return used;   /* an event fell inside the lap: its read may predate it */
    if (s->owed) saturn_flush(s);
    const uint32_t event = saturn_next_event(s);
    if (event <= 2u * cost) return used;
    uint32_t laps = (event - 1u) / cost - 1u;
    if (laps > (max_steps - used) / n - 1u) laps = (max_steps - used) / n - 1u;
    /* A counted loop leaves on its own: the laps that remain to the register, the last one still run */
    if (counted & WAIT_COUNT) {
        uint32_t *reg = &s->sh->cpu.r[(counted >> 12) & 15u];
        const uint32_t left = *reg - 1u;   /* 0: it wraps (DT of zero), only an interrupt ends it */
        if (*reg && left < laps) laps = left;
        *reg -= laps;
    }
    saturn_devices_tick(s, laps * cost);
    s->deadline = 0;
    WAIT_SKIPPED(0, head, laps);
    s->batched_steps += n * laps;
    used += n * laps;
    slave_catch_up(s);
    for (unsigned i = 0; i < n; i++, used++)
        if (!saturn_step(s)) break;
    return used;
}

/* At the head of a wait loop: runs up to `max_steps` instructions of it at
 * once, same state as stepping.  Returns how many it ran, 0 when this is no
 * such loop. */
static __attribute__((noinline)) uint32_t idle(Saturn *s, uint32_t max_steps)
{
    const uint32_t head = s->sh->cpu.pc;
    if (s->observe || s->probe || s->sh->cpu.stop != SATURN_RUNNING) return 0;
    /* Both detectors only inspect live state. Reject a running slave
     * first, before decoding a master loop that cannot be batched. */
    if (s->state.slave_on && !s->state.slave_wait && s->state.sh2[1].cpu.stop == SATURN_RUNNING &&
        (s->state.sh2[1].irq_pending || !slave_waits(s, &s->state.sh2[1].cpu, s->state.sh2[1].onchip)) &&
        !slave_park(s, s->state.slave_cycles))   /* the FTCSR park: nothing the slave does can be seen either */
        return 0;
    const unsigned found = wait_loop(s, &s->sh->cpu, s->sh->onchip), n = found & (WAIT_PURE - 1u);
    if (!found) return 0;
    if ((found & WAIT_PURE) || s->state.slave_on) return idle_ticked(s, max_steps, n, found & (WAIT_COUNT | 15u << 12));
    /* under three laps to the next event there is nothing to win */
    if (s->deadline < s->owed + IDLE_ROOM || max_steps < 2u * n) return 0;
    /* two real laps: the first settles the registers, the second gives the
     * cost of a lap; a device event or an interrupt in between ends it */
    uint32_t used = 0, before = 0;
    const uint64_t flushes = s->flushes;
    for (unsigned lap = 0; lap < 2; lap++) {
        before = s->owed;
        for (unsigned i = 0; i < n; i++, used++)
            if (!saturn_step(s)) return used;
        if (s->sh->cpu.pc != head || s->flushes != flushes || !s->deadline) return used;
    }
    const uint32_t cost = s->owed - before;
    if (!cost || s->deadline <= s->owed) return used;
    uint32_t laps = (s->deadline - s->owed - 1u) / cost;
    if (laps > (max_steps - used) / n) laps = (max_steps - used) / n;
    if (found & WAIT_COUNT) {
        uint32_t *reg = &s->sh->cpu.r[(found >> 12) & 15u];
        const uint32_t left = *reg - 1u;
        if (*reg && left < laps) laps = left;
        *reg -= laps;
    }
    s->owed += laps * cost;
    WAIT_SKIPPED(0, head, laps);
    s->batched_steps += (uint64_t)n * laps;
    return used + n * laps;
}

static inline void slave_catch_up(Saturn *s);
/* ---- block execution ------------------------------------------------------- */

/* The block runs consecutive register and work RAM instructions of the master
 * with the accounting of one chained step each: the fetch wait, the Saturnus
 * cache model on the accesses, the states owed to the devices and the flush at
 * the device deadline. A delayed branch and its supported slot form one
 * step. Unsupported slots and accesses fall back before any state changes.
 * An active slave still catches up after each step. */

enum { BLK_NONE = 0, BLK_REG = 1, BLK_MEM = 2, BLK_SHIFT = 3, BLK_BRANCH = 4, BLK_DELAY = 5 };
static uint8_t blk_kind[65536];
static int blk_on = 1;   // DEEPEEL_SAT_NOBLOCK: the chained step only

static void blk_table_init(void)
{
    for (unsigned op = 0; op < 65536; op++) {
        const unsigned n = (op >> 8) & 15, m = (op >> 4) & 15, low = op & 15, key = op >> 8;
        // BT and BF have no delay slot. Both use the same test with opposite polarity.
        if (key == 0x89 || key == 0x8b) { blk_kind[op] = BLK_BRANCH; continue; }
        // Direct BRA/BSR, RTS, JMP/JSR and delayed conditionals. The slot
        // is checked against live WRAM before committing either instruction.
        if (key == 0x8d || key == 0x8f || op >> 13 == 5 || op == 0x000b ||
            (op & 0xf0dfu) == 0x400bu) { blk_kind[op] = BLK_DELAY; continue; }
        if (saturn_decode((uint16_t)op).kind != SATURN_SEQ) continue;
        if (op_flags[op] & (OPF_DLY_SPECIAL | OPF_DLY_MUL | OPF_UNCOND_DELAY | OPF_MUL16)) continue;
        unsigned kind = BLK_NONE;
        switch (op >> 12) {
        case 0:
            if (low >= 7 && low <= 9) kind = BLK_REG;
            else if (low >= 4 && low <= 6) kind = BLK_MEM;
            break;
        case 1: case 5: case 9: case 13: kind = BLK_MEM; break;
        case 2: kind = low <= 6 ? BLK_MEM : BLK_REG; break;
        case 3:
            if (low != 1 && low != 4 && low != 9 && low != 13) kind = BLK_REG;
            break;
        case 4:
            switch (low | m << 4) {
            case 0x00: case 0x20: case 0x01: case 0x21: case 0x04: case 0x05: case 0x24: case 0x25:
            case 0x08: case 0x09: case 0x18: case 0x19: case 0x28: case 0x29:
            case 0x10: case 0x11: case 0x15: kind = BLK_SHIFT; break;
            }
            break;
        case 6: kind = low <= 2 || (low >= 4 && low <= 6) ? BLK_MEM : BLK_REG; break;
        case 7: case 14: kind = BLK_REG; break;
        case 8: kind = (n >= 4 && n <= 6) ? BLK_MEM : n == 8 ? BLK_REG : n <= 1 ? BLK_MEM : BLK_NONE; break;
        case 12: kind = n <= 6 ? BLK_MEM : n <= 11 ? BLK_REG : BLK_NONE; break;
        }
        blk_kind[op] = (uint8_t)kind;
    }
}

/* The target of a block access: work RAM, aligned, through the cached read path. */
static inline const uint8_t *blk_ram(const Saturn *s, uint32_t addr, unsigned width)
{
    if (addr & (width - 1u) || bus_uncached_read) return NULL;
    return work_ram(s, addr);
}

/* A work RAM load as read_bus performs it (cache tags first, the line's data when it hits). */
static inline uint32_t blk_load(Saturn *s, uint32_t addr, unsigned width, const uint8_t *ram)
{
    const uint8_t *line = cache_read(s, addr, width, 0);
    const uint8_t *src = line ? line + (addr & 0xFu) : ram;
    // Fixed widths let the host combine the load and byte swap.
    if (width == 1) return src[0];
    if (width == 2) return (uint32_t)src[0] << 8 | src[1];
    return (uint32_t)src[0] << 24 | (uint32_t)src[1] << 16 | (uint32_t)src[2] << 8 | src[3];
}

/* A work RAM store as write_bus performs it (write-through: the bus time, the cached line, the RAM). */
static inline void blk_store(Saturn *s, uint32_t addr, unsigned width, uint32_t value, const uint8_t *ram)
{
    bus_write_begin(s);
    bus_write_wram_topic(s);
    cache_write(s, addr, width, value);
    bus_write_finish(s);
    saturn_poke_ram(s, (uint8_t *)ram, width, value);
}

/* Loads sign-extended like read_signed unless the access is 32-bit. */
#define BLK_LOAD(dst, a, w) do { const uint32_t v_ = blk_load(s, (a), (w), ram_); (dst) = (w) == 4 ? v_ : (uint32_t)sign_extend(v_, (w) * 8); } while (0)

/* a wait loop closes on a short backward branch */
static inline int closes_wait(uint32_t from, uint32_t to)
{
    return from - to - 2u <= 2u * (WAIT_MAX - 2u);
}

/* With the slave parked, its timers are invisible to register and WRAM
 * operations. Accumulate their clocks until the block exits. Clear-on-match
 * needs intermediate comparisons, and the timer fast path takes a 16-bit gap. */
static inline int blk_defer_slave(const Saturn *s)
{
    return !s->state.slave_on ||
        (s->state.slave_wait && !s->state.master_ici && !(s->state.sh2[1].onchip[0x11] & 1u) &&
         s->deadline < 65536u && s->state.slave_cycles == s->state.cycles + s->owed);
}

// A taken BF -4 has already cleared pending_load, and T is zero. Collapse
// ADD / DT / BF or ADD #1 / CMP/EQ / BF into unsigned host arithmetic.
// Only taken laps fit here: leave the final comparison and any step that
// reaches a device deadline to the normal path. Re-read both live words.
static uint32_t blk_add_laps(Saturn *s, uint32_t head, uint32_t budget)
{
    const unsigned cost = 2u + SH2_COND_TAKE;
    if (budget < 3 || s->deadline - s->owed <= cost ||
        (s->bus_cache && s->sh->ma_until > s->state.cycles + s->owed) ||
        head - 0x060006acu <= 0x180u || (head & (SATURN_WRAM_SIZE - 1u)) > SATURN_WRAM_SIZE - 6u)
        return 0;
    const uint8_t *p = work_ram(s, head);
    if (!p) return 0;
    const unsigned add = (p[0] << 8) | p[1], test = (p[2] << 8) | p[3];
    uint32_t *r = s->sh->cpu.r;
    const unsigned dst = p[0] & 15u, counter = p[2] & 15u;
    uint32_t laps = (s->deadline - s->owed - 1u) / cost;
    if (laps > budget / 3u) laps = budget / 3u;
    if ((test & 0xf0ffu) == 0x4010u && counter != dst) {
        if (laps > r[counter] - 1u) laps = r[counter] - 1u;
        if (add >> 12 == 7) r[dst] += (uint32_t)(int8_t)add * laps;
        else if ((add & 0xf00fu) == 0x300cu) {
            const unsigned src = (add >> 4) & 15u;
            if (src == dst) {
                // Repeated doubling modulo 2^32, without an oversized shift.
                r[dst] = laps < 32u ? r[dst] << laps : 0;
            } else if (src == counter) {
                // ADD reads the counter before DT. Divide before truncating.
                const uint64_t triangle = (uint64_t)laps * (laps - 1u) / 2u;
                r[dst] += r[counter] * laps - (uint32_t)triangle;
            } else r[dst] += r[src] * laps;
        } else return 0;
        r[counter] -= laps;
    } else if ((add & 0xf0ffu) == 0x7001u && (test & 0xf00fu) == 0x3000u) {
        const unsigned other = (test >> 4) & 15u;
        if ((counter == dst) == (other == dst)) return 0;
        const uint32_t left = r[counter == dst ? other : counter] - r[dst] - 1u;
        if (laps > left) laps = left;
        r[dst] += laps;
    } else return 0;
    if (laps && s->code_seen) s->code_seen[add] = s->code_seen[test] = 1;
    s->owed += laps * cost;
    s->batched_steps += 3u * laps;
    return 3u * laps;
}

static inline void blk_ftcsr(Saturn *s, SaturnCpu *c, uint32_t pc, unsigned op, uint32_t *from)
{
    c->fault_pc = pc;
    c->fault_opcode = (uint16_t)op;
    if (s->code_seen) s->code_seen[op] = 1;
    bus_fetch_wait(s, pc);
    s->sh->irq_pipe = 0;
    (void)load_interlock(c, op);
    onchip_read_charge(s, 0xfffffe11u);
    time_sync(s);
    c->r[(op >> 8) & 15] = (uint32_t)(int8_t)s->sh->onchip[0x11];
    c->pc = pc + 2;
    c->fault_pc = c->fault_opcode = 0;
    *from = pc;
    s->batched_steps++;
    s->last_cycles = 1u + ((op_flags[op] >> OPF_EXTRA_SHIFT) & 7u) + s->extra_cycles;
    s->extra_cycles = 0;
    s->owed = s->last_cycles;
    saturn_flush(s);
    if (s->bus_halt) bus_halt_drain(s);
}

#if __has_include("saturn_blocks.inc")
// MOV.B @Rm,R0 with Rm = FTCSR, TST Rn,R0, BT/S back to the load, ADD #imm in the slot.
static inline int poll_loop(const uint8_t *b, const SaturnCpu *c)
{
    return b[0] == 0x60 && !(b[1] & 15) && c->r[b[1] >> 4] == 0xfffffe11u &&
           b[2] == 0x20 && (b[3] & 15) == 8 && b[4] == 0x8d && b[5] == 0xfc && (b[6] >> 4) == 7;
}

// Only register operations run on the master. The slave can therefore
// catch up once at trace exit if every step up to that clock is private.
// An FTCSR load blocks the next aligned fetch for at least 12 cycles.
// Never assume which way it branches or execute past its slot.
static int trace_slave_poll(const Saturn *s, uint64_t end)
{
    const SaturnSh2 *sh = &s->state.sh2[1];
    const SaturnCpu *c = &sh->cpu;
    const uint64_t start = s->state.slave_cycles;
    if (!s->bus_cache || end - start > 12 || s->state.scu_dsp.execute ||
        sh->irq_pending || sh->irq_pipe || c->addr_err_pending || (c->sr & 0xf0u) != 0xf0u ||
        s->interp_only || s->observe || s->observe_opcode || s->probe || s->block_sample ||
        s->in_dmac || bus_uncached_read || UNLIKELY_DIAG()) return 0;
    const uint32_t pc = c->pc;
    const int stalled = sh->ma_until >= end && sh->ma_until - start < 65536;
    if ((pc & 1u) || pc - SATURN_WRAM_H > SATURN_WRAM_SIZE - 8u) return 0;
    if (!(pc & 2u)) {
        const uint8_t *b = work_ram(s, pc);
        if (b[0] == 0x8d && b[1] == 0xfc) return (b[2] >> 4) == 7 && stalled;
    }
    // The loop starts at either half of a longword. Its load is at the
    // slave PC, or two bytes before it at the test. The test is stalled
    // by the load, an unaligned branch (PC & 2) never is.
    const uint8_t *b = work_ram(s, pc - 2u);
    if (pc >= SATURN_WRAM_H + 2u && poll_loop(b, c) && stalled) return 1;
    b += 2;
    return poll_loop(b, c) && sh->ma_until <= start;
}

static inline int trace_ready(Saturn *s, int defer, unsigned cost, unsigned *wait)
{
    if (s->bus_halt || s->extra_cycles || s->dly_adjust || s->owed >= s->deadline) TRACE_FAIL(timing);
    // Both trace shapes fetch two consecutive words first. Only the
    // aligned fetch can stall, one cycle later when starting at PC & 2.
    uint64_t delay = 0;
    if (s->bus_cache) {
        const uint64_t fetch = cpu_now(s) + ((s->sh->cpu.pc >> 1) & 1u);
        if (s->sh->ma_until > fetch) delay = s->sh->ma_until - fetch;
    }
    const unsigned budget = s->deadline - s->owed;
    if (cost >= budget || delay >= budget - cost) TRACE_FAIL(deadline);
    if (!defer) {
        // A running slave may already have completed a long step. Include
        // fetch stalls when checking any remaining private poll steps.
        const uint64_t now = cpu_now(s);
        if (!s->state.slave_on || s->state.slave_wait || s->state.master_ici ||
            s->state.sh2[1].cpu.stop != SATURN_RUNNING || s->state.slave_cycles < now ||
            (s->state.slave_cycles - now < cost + delay &&
             !trace_slave_poll(s, now + cost + delay))) TRACE_FAIL(slave);
    }
    *wait = (unsigned)delay;
    return 1;
}

static int chainable(const Saturn *s);

// The caller checked the ten live bytes once. No HLE dispatch or state
// restore inside this loop. Bus stores, including DMA, break the link.
static inline unsigned trace_poll(Saturn *s, unsigned limit, uint32_t *from,
                                  unsigned counter, unsigned wait)
{
    SaturnCpu *c = &s->sh->cpu;
    const uint32_t pc = c->pc;
    const uint64_t frame = s->state.frame;
    unsigned ran = 0;
    TRACE_ADD(accepted, 1);
    s->trace_valid = 1;
    if (s->code_seen) {
        s->code_seen[0x2018] = s->code_seen[0x89fa] = 1;
        s->code_seen[0x4010 | (counter << 8)] = s->code_seen[0x8902] = 1;
    }
    do {
        unsigned laps = 1;
        unsigned elapsed = wait + 3 + SH2_COND_TAKE;
        // After the first real read, FTCSR and the mixer snapshot are
        // current. No status change is possible before the next event.
        // At read time t, MA becomes (t+13)&~1. The next aligned fetch
        // waits for MA, then the remaining register instructions execute.
        if (ran && s->bus_cache && limit - ran >= 10 && c->r[counter] != 2 &&
            !((uint32_t)(int8_t)s->sh->onchip[0x11] & c->r[1]) &&
            s->deadline > elapsed + 12 && s->deadline < 65536u &&
            (!s->hle || !s->state.snd.on ||
             (s->hle->mix_box_valid && s->hle->mix_next_note > s->state.cycles + s->deadline))) {
            const unsigned tail = 3 + SH2_COND_TAKE - ((pc >> 1) & 1u);
            const unsigned first = 12 + tail + ((s->state.cycles + elapsed) & 1u);
            const unsigned stride = 12 + tail + (tail & 1u);
            if (elapsed + first < s->deadline) {
                unsigned extra = 1 + (s->deadline - 1 - elapsed - first) / stride;
                const unsigned budget = (limit - ran) / 5 - 1;
                if (extra > budget) extra = budget;
                if (extra > c->r[counter] - 2u) extra = c->r[counter] - 2u;
                elapsed += first + (extra - 1) * stride;
                laps += extra;
            }
        }
        c->r[counter] -= laps;
        set_t(c, 0);
        c->pc = pc - 2;
        c->pending_load = 0;
        c->fault_pc = c->fault_opcode = 0;
        s->owed += elapsed;
        s->batched_steps += 5 * laps - 1;
        s->native_steps += 5 * laps;
        if (SATURN_COUNTING(s)) s->run_stats.native_words[s->state.in_slave] += 5 * laps;
        slave_catch_up(s);
        blk_ftcsr(s, c, pc - 2, 0x6020, from);
        ran += 5 * laps;
        if (limit - ran < 5 || s->state.frame != frame || s->bus_halt ||
            !s->trace_valid || c->addr_err_pending || (s->state.slave_on && !s->state.slave_wait)) break;
        slave_catch_up(s);
    } while (s->trace_valid && c->pc == pc && !(c->r[0] & c->r[1]) &&
             c->r[counter] != 1 && chainable(s) &&
             trace_ready(s, blk_defer_slave(s), 3 + SH2_COND_TAKE, &wait));
    s->trace_valid = 0;
    TRACE_ADD(executed, ran);
    return ran;
}
#endif

#ifdef SATURN_CODE_HEADER
/* ---- recompiled code -------------------------------------------------------- */
/* Written by m0recomp from a deepeel Saturn coverage v1 profile (recompiler/src/saturn_code.h): one function
 * per run of covered instructions.  Any covered PC is an entry: the function compares the live
 * bytes from that instruction to the end of the run, then jumps to it.  Every instruction is the
 * interpreter's own sequential() at a constant opcode, so its semantics and its timing are the
 * chained step's; the fetch, the decode and the dispatch are gone.  A run ends at a control
 * transfer (the branch and its slot), at an address the profile never executed, at 64
 * instructions, before the HLE services.
 *
 * The function adds its instructions to *n and returns 0 to give control back to chain(), 1 when
 * blk_run goes on at the new PC (the same call, the same `defer`), 2 when the CPU stopped.  It
 * returns before an instruction whose access left the chained path, at the device deadline, at a
 * branch.  interp_only, observers and probes never reach it: chain() does not start then. */

/* The interrupt pipeline state a run's instruction leaves: none, as the chained step, which clears the
 * pipe at its fetch and never sets it again.  An interrupt is taken between two instructions only, by the full
 * step saturn_run runs once chain() has ended; a run ends at each instruction after which chain() would. */
#define GEN_PIPE(op_) int pipe_ = 0
#define GEN_IRQ_EXIT do { if (s->state.master_nmi_pending || irq_possible(s) || s->sh->irq_pipe) goto gen_exit; } while (0)

#define GEN_LOCALS SaturnCpu *c = &s->sh->cpu; uint32_t *r = c->r; \
    uint32_t n = *np, cycles, next; const uint64_t flushes0 = s->flushes; \
    uint64_t stamp0 = s->wram_stamp; (void)r
/* Emitted once at the end of a run: the three exits its instructions jump to. */
#define GEN_END gen_exit: *np = n; return 0; gen_restart: *np = n; return 1; gen_stop: *np = n; return 2

/* The exits of blk_run after an instruction that started at `pc_` and set `cycles`: the devices
 * first at the deadline, then the slave, the bus halt, and a branch always returns. */
#define GEN_TAIL(pc_, branch_) do { \
    s->owed += cycles; \
    if (s->owed >= s->deadline) { \
        if (defer && n > 1 && s->state.slave_on) saturn_slave_wait_step(s, s->state.cycles + s->owed - cycles); \
        s->last_cycles = cycles; saturn_flush(s); slave_catch_up(s); \
        if (s->bus_halt) bus_halt_drain(s); \
        goto gen_exit; \
    } \
    if (!defer) { \
        slave_catch_up(s); if (s->bus_halt) { bus_halt_drain(s); goto gen_exit; } \
        /* the slave may have stored into the rest of the run */ \
        if (s->wram_stamp != stamp0) goto gen_restart; \
    } \
    if (branch_) { if (defer && !closes_wait((pc_), next)) goto gen_restart; goto gen_exit; } \
    GEN_IRQ_EXIT; \
    if (n >= max_steps) goto gen_exit; \
} while (0)

/* The same for an instruction that used the bus: as the chained step, the devices at the
 * deadline, a halt drained before the slave; the run goes on only after a work RAM access. */
#define GEN_TAIL_BUSY do { \
    s->owed += cycles; \
    if (s->owed >= s->deadline) { \
        s->last_cycles = cycles; saturn_flush(s); \
        if (s->bus_halt) bus_halt_drain(s); \
        goto gen_exit; \
    } \
    if (s->bus_halt) { bus_halt_drain(s); goto gen_exit; } \
    if (!s->deadline || c->addr_err_pending || s->flushes != flushes0) goto gen_exit; \
    if (!defer) { \
        slave_catch_up(s); \
        /* the slave may have stored into the rest of the run */ \
        if (s->wram_stamp != stamp0) goto gen_restart; \
    } \
    GEN_IRQ_EXIT; \
    if (n >= max_steps) goto gen_exit; \
} while (0)

#define GEN_COUNT(pc_, steps_) do { \
    c->fault_pc = 0; c->fault_opcode = 0; *from = (pc_); n++; s->batched_steps++; s->native_steps += (steps_); \
    if (SATURN_COUNTING(s)) { s->run_stats.native_words[s->state.in_slave] += (steps_); s->run_stats.native_region[s->state.in_slave] += (steps_); } \
} while (0)

/* A sequential instruction: step_body's execute section for opcode `op_`, whose flags the
 * generator folded into constants.  ds_: the DLYIDIF register transfers; mul_: the multiplier
 * pipeline bits (2 reserve four clocks, 8 two); xtra_: the extra states; busy_: the bus is used. */
#define GEN_MUL(pc_, mul_) do { if ((mul_) && s->bus_cache) { \
    if ((mul_) & 2) { \
        const uint64_t t_ = cpu_now(s); \
        uint64_t ma_ = s->sh->ma_until; \
        if (s->sh->mm_until > ma_) ma_ = s->sh->mm_until; \
        if (ma_ < t_ + 2u) ma_ = t_ + 2u; \
        uint64_t wait_ = 0; \
        if (!((pc_) & 2u) && ma_ > t_ + 1u) wait_ = ma_ - (t_ + 1u); \
        if (wait_ > 0xffffffffu) wait_ = 0; \
        s->extra_cycles += 1u + (unsigned)wait_; \
        s->sh->ma_until = ma_; s->sh->mm_until = ma_ + 4u; \
    } else if ((mul_) & 8) { \
        uint64_t ma_ = s->sh->ma_until; \
        if (s->sh->mm_until > ma_) ma_ = s->sh->mm_until; \
        const uint64_t floor_ = cpu_now(s) + 2u; \
        if (ma_ < floor_) ma_ = floor_; \
        s->sh->ma_until = ma_; s->sh->mm_until = ma_ + 2u; \
    } } } while (0)

#define GEN_BODY(pc_, op_, ds_, mul_, xtra_) do { \
    c->fault_pc = (pc_); c->fault_opcode = (op_); \
    GEN_PIPE(op_); \
    if (!s->in_dmac && !((ds_) || ((mul_) & 2))) bus_fetch_wait(s, (pc_)); \
    if (s->code_seen) s->code_seen[(op_)] = 1; \
    s->dly_adjust = (uint8_t)((ds_) && s->bus_cache && ((op_) & 0xf00fu) != 0x4007u); \
    GEN_MUL(pc_, mul_); \
    (void)load_interlock(c, (op_)); \
    cycles = 1u + (xtra_); \
    sequential(s, (op_), (pc_) + 4u); \
    if ((ds_) && s->bus_cache) { \
        s->dly_adjust = 0; \
        if (((op_) & 0xf00fu) == 0x4007u) s->extra_cycles += 2u; \
        else if (((op_) & 0xf00fu) == 0x4003u) s->extra_cycles += 1u; \
        const uint64_t t_ = cpu_now(s), mu_ = s->sh->ma_until; \
        if (!((pc_) & 2u) && mu_ > t_ && mu_ - t_ <= 0xffffffffu) s->extra_cycles += (unsigned)(mu_ - t_); \
    } \
    cycles += s->extra_cycles; s->extra_cycles = 0; \
    c->pc = (pc_) + 2u; s->sh->irq_pipe = (uint8_t)pipe_; \
} while (0)

#define GEN_SEQ(pc_, op_, ds_, mul_, xtra_) do { \
    GEN_BODY(pc_, op_, ds_, mul_, xtra_); \
    GEN_COUNT(pc_, 1); \
    GEN_TAIL(pc_, 0); \
} while (0)

/* The same instruction after an access outside the work RAM, or any store into the work RAM:
 * the run goes on only if nothing observable changed. */
#define GEN_SEQ_BUSY(pc_, op_, ds_, mul_, xtra_) do { \
    GEN_BODY(pc_, op_, ds_, mul_, xtra_); \
    GEN_COUNT(pc_, 1); \
    GEN_TAIL_BUSY; \
} while (0)

/* The run's own store reached the rest of the run: the interpreter reads the new bytes.  The
 * stamp is adopted otherwise: wram_stamp counts every work RAM store of every writer, and a
 * later change by the slave, a DMA or the DSP sends the run back to its guard. */
#define GEN_STORE_HIT(addr_, width_, next_pc_, end_) \
    (saturn_bus_address(addr_) < (end_) && saturn_bus_address(addr_) + (width_) > (next_pc_))
#define GEN_STORED(addr_, width_, next_pc_, end_) \
    if (GEN_STORE_HIT(addr_, width_, next_pc_, end_)) goto gen_restart; \
    stamp0 = s->wram_stamp;

/* BT or BF: the condition, the target, the states of the taken or untaken branch. */
#define GEN_COND(pc_, op_) do { \
    c->fault_pc = (pc_); c->fault_opcode = (op_); \
    GEN_PIPE(op_); \
    if (!s->in_dmac) bus_fetch_wait(s, (pc_)); \
    if (s->code_seen) s->code_seen[(op_)] = 1; \
    const int take_ = ((c->sr & T_BIT) != 0) == (((op_) & 0x0200u) == 0); \
    next = take_ ? (pc_) + 4u + (uint32_t)(int32_t)sign_extend((op_) & 255u, 8) * 2u : (pc_) + 2u; \
    cycles = take_ ? SH2_COND_TAKE : 1u; \
    (void)load_interlock(c, (op_)); \
    cycles += s->extra_cycles; s->extra_cycles = 0; \
    c->pc = next; s->sh->irq_pipe = (uint8_t)pipe_; \
    GEN_COUNT(pc_, 1); \
    s->owed += cycles; \
    if (s->owed >= s->deadline) { \
        if (defer && n > 1 && s->state.slave_on) saturn_slave_wait_step(s, s->state.cycles + s->owed - cycles); \
        s->last_cycles = cycles; saturn_flush(s); slave_catch_up(s); \
        if (s->bus_halt) bus_halt_drain(s); \
        goto gen_exit; \
    } \
    if (!defer) { slave_catch_up(s); if (s->bus_halt) { bus_halt_drain(s); goto gen_exit; } goto gen_exit; } \
    if (closes_wait((pc_), next)) { \
        if ((op_) == 0x8bfcu) n += blk_add_laps(s, next, max_steps - n); \
        goto gen_exit; \
    } \
    goto gen_restart; \
} while (0)

/* The delay slot at `pc_` of a branch whose target is `next`: one state, no fetch wait. */
#define GEN_SLOT(pc_, op_, pcop_) do { \
    c->fault_pc = (pc_); c->fault_opcode = (op_); \
    if (s->code_seen) s->code_seen[(op_)] = 1; \
    (void)load_interlock(c, (op_)); \
    sequential(s, (op_), (pcop_)); \
    if (c->stop != SATURN_RUNNING) { s->dly_adjust = 0; goto gen_stop; } \
} while (0)

/* A branch with its slot.  cond_: BT/S or BF/S.  form_: 0 BRA/BSR, 1 RTS, 2 JMP/JSR,
 * 3 BRAF/BSRF.  pr_: the branch sets PR.  busy_: the slot uses the bus. */
#define GEN_DELAYED(pc_, op_, cond_, form_, pr_, slot_pc_, slot_op_, busy_) do { \
    c->fault_pc = (pc_); c->fault_opcode = (op_); \
    if (s->code_seen) s->code_seen[(op_)] = 1; \
    unsigned states_ = SH2_BRANCH_DELAY; \
    int waits_ = 1; \
    GEN_PIPE(op_); \
    if (cond_) { \
        if (!s->in_dmac) bus_fetch_wait(s, (pc_)); \
        const int take_ = ((c->sr & T_BIT) != 0) == (((op_) & 0x0200u) == 0); \
        next = take_ ? (pc_) + 4u + (uint32_t)(int32_t)sign_extend((op_) & 255u, 8) * 2u : (pc_) + 4u; \
        states_ = take_ ? SH2_COND_DELAY_TAKE : SH2_COND_DELAY_NOT; \
        waits_ = take_ && !(next & 2u); \
    } else if ((form_) == 1) next = c->pr; \
    else if ((form_) == 0) { \
        next = (pc_) + 4u + (uint32_t)(int32_t)sign_extend((op_) & 4095u, 12) * 2u; \
        if ((pr_)) c->pr = (pc_) + 4u; \
    } else { \
        next = r[((op_) >> 8) & 15u] + ((form_) == 3 ? (pc_) + 4u : 0u); \
        if ((pr_)) c->pr = (pc_) + 4u; \
    } \
    charge_branch(s, states_, waits_); \
    cycles = 1u; \
    GEN_SLOT(slot_pc_, slot_op_, next + 2u); \
    cycles += s->extra_cycles; s->extra_cycles = 0; \
    c->pc = next; s->sh->irq_pipe = (uint8_t)pipe_; \
    GEN_COUNT(pc_, 2); \
    if ((busy_)) { GEN_TAIL_BUSY; goto gen_exit; } \
    GEN_TAIL(pc_, 1); \
} while (0)

/* RTE: two pops, the interrupt state captured before the slot, the slot, always back to chain(). */
#define GEN_RTE(pc_, op_, slot_pc_, slot_op_) do { \
    c->fault_pc = (pc_); c->fault_opcode = (op_); \
    if (s->code_seen) s->code_seen[(op_)] = 1; \
    next = pop(s); \
    c->sr = pop(s) & SR_MASK; \
    const int pipe_ = saturn_irq_ready(s) >= 0; \
    charge_branch(s, SH2_BRANCH_DELAY, 1); \
    cycles = 1u; \
    GEN_SLOT(slot_pc_, slot_op_, next + 2u); \
    cycles += s->extra_cycles; s->extra_cycles = 0; \
    c->pc = next; s->sh->irq_pipe = (uint8_t)pipe_; \
    GEN_COUNT(pc_, 2); \
    s->owed += cycles; \
    if (s->owed >= s->deadline) { s->last_cycles = cycles; saturn_flush(s); } \
    if (s->bus_halt) bus_halt_drain(s); \
    goto gen_exit; \
} while (0)

/* TRAPA: SR and the return address pushed, the vector read from the table. */
#define GEN_TRAPA(pc_, op_, xtra_) do { \
    c->fault_pc = (pc_); c->fault_opcode = (op_); \
    GEN_PIPE(op_); \
    if (!s->in_dmac) bus_fetch_wait(s, (pc_)); \
    if (s->code_seen) s->code_seen[(op_)] = 1; \
    (void)load_interlock(c, (op_)); \
    cycles = 1u + (xtra_); \
    push(s, c->sr); \
    push(s, (pc_) + 2u); \
    SAT_EV(s, SAT_EV_EXC, s->state.in_slave ? 1u : 0u, c->pc, (op_) & 255u, 0, 0xc300u); \
    next = read_bus(s, c->vbr + ((op_) & 255u) * 4u, 4u); \
    cycles += s->extra_cycles; s->extra_cycles = 0; \
    c->pc = next; s->sh->irq_pipe = (uint8_t)pipe_; \
    GEN_COUNT(pc_, 1); \
    if (s->owed + cycles >= s->deadline) { \
        s->owed += cycles; s->last_cycles = cycles; saturn_flush(s); \
        if (s->bus_halt) bus_halt_drain(s); \
        goto gen_exit; \
    } \
    s->owed += cycles; \
    if (s->bus_halt) bus_halt_drain(s); \
    goto gen_exit; \
} while (0)

struct CodeBlock { uint32_t pc; unsigned (*run)(Saturn *s, uint32_t max_steps, uint32_t *n, uint32_t *from, int defer, unsigned entry); };
#include SATURN_CODE_HEADER

/* Block index + 1 by work RAM halfword (high, then low), built from the entry list at first use. */
static uint16_t code_slots[SATURN_WRAM_SIZE];
static int code_slots_ready;


static uint16_t code_lookup(uint32_t pc)
{
    if (!code_slots_ready) {
        for (unsigned i = 0; i < sizeof code_entries / sizeof *code_entries; i++)
            code_slots[code_slot_index(code_entries[i].pc)] = (uint16_t)(code_entries[i].block + 1u);
        code_slots_ready = 1;
    }
    if (pc & 1u) return 0;
    const uint32_t slot = code_slot_index(pc);
    return slot == UINT32_MAX ? 0 : code_slots[slot];
}
#else
#define code_lookup(pc) 0
#endif

/* Runs the block at the program counter; `*done` counts the instructions and
 * `*from` is the address of the last one.  0: the CPU stopped inside a
 * recompiled run. */
static
#if defined(__GNUC__)
__attribute__((noinline))
#endif
int blk_run(Saturn *s, uint32_t max_steps, uint32_t *done, uint32_t *from)
{
    SaturnCpu *c = &s->sh->cpu;
    uint32_t *r = c->r;
    const int defer = !s->bus_halt && blk_defer_slave(s);
    if (s->block_sample && !s->block_cpu) sample_candidate(s, c->pc);
    uint32_t n = 0;
#ifdef SATURN_CODE_HEADER
    // The recompiled runs first: a run that stops short of a branch goes on at its new PC.
    if (!s->interp_only) for (uint16_t id = code_lookup(c->pc); n < max_steps && id; ) {
        const uint32_t ran = n;
        if (SATURN_COUNTING(s)) s->run_stats.region_calls[s->state.in_slave]++;
        const unsigned status = code_blocks[id - 1u].run(s, max_steps - n, &n, from, defer, (c->pc - code_blocks[id - 1u].pc) / 2u);
        if (SATURN_COUNTING(s)) {
            const unsigned cpu = s->state.in_slave;
            if (n == ran) { if (status == 1) s->run_stats.guard_misses[cpu]++; }
            else if (status == 0) s->run_stats.region_exits[cpu]++;
            else if (status == 1) s->run_stats.region_restarts[cpu]++;
            else s->run_stats.region_stops[cpu]++;
        }
        if (status == 2) { *done += n; return 0; }
        if (!status || n == ran) break;
        id = code_lookup(c->pc);
    }
    if (n) { *done += n; return 1; }
#endif
#if __has_include("saturn_blocks.inc")
    // chain() already validated the PC, IRQ state and observers. A trace
    // must finish strictly before the first event, including DMA writes.
    {
        const uint32_t pc = c->pc;
        unsigned cost = 0, wait = 0;
        uint32_t next_pc = pc;
        TRACE_ADD(entries, 1);
        switch (pc) {
#include "saturn_blocks.inc"
        }
        if (n) {
            TRACE_ADD(accepted, 1);
            TRACE_ADD(executed, n);
            *from = next_pc - 2;
            c->pc = next_pc;
            c->pending_load = 0;
            c->fault_pc = c->fault_opcode = 0;
            s->batched_steps += n;
            s->native_steps += n;
            if (SATURN_COUNTING(s)) s->run_stats.native_words[s->state.in_slave] += n;
            s->owed += cost + wait;
            if (!defer) slave_catch_up(s);
        }
    }
#endif
#ifndef SATURN_CODE_HEADER
    while (n < max_steps) {
        const uint32_t pc = c->pc;
        if (pc - 0x060006b0u <= 0x17cu || (pc & 1u)) break;   /* the HLE services and an odd PC: the chained step */
        const uint8_t *code = work_ram(s, pc);
        if (!code) break;
#ifdef SATURN_CODE_PROFILE
        code_sample(s, pc, code);
#endif
        unsigned op = (code[0] << 8) | code[1], kind = blk_kind[op];
        if (!kind) break;
        uint32_t next = pc + 2;
        const int delayed = kind == BLK_DELAY;
        const unsigned branch = op;
        if (delayed) {
            const uint8_t *slot = work_ram(s, pc + 2);
            if (!slot) break;
            const unsigned word = (slot[0] << 8) | slot[1];
            kind = blk_kind[word];
            if (kind != BLK_REG && kind != BLK_SHIFT && kind != BLK_MEM) break;
            // PC-relative loads need the resolved branch target.
            if (word >> 12 == 9 || word >> 12 == 13) break;
            op = word;
        }
        const unsigned ni = (op >> 8) & 15, m = (op >> 4) & 15, low = op & 15, imm = op & 255;
        uint32_t addr = 0;
        unsigned width = 0;
        const uint8_t *ram = NULL;
        if (kind == BLK_MEM) {   // the target first: nothing has changed when it is not work RAM
            switch (op >> 12) {
            case 0: addr = r[ni] + r[0]; width = 1u << (low - 4); break;
            case 1: addr = r[ni] + low * 4u; width = 4; break;
            case 2:
                if (low <= 2) { addr = r[ni]; width = 1u << low; }
                else { width = 1u << (low - 4); addr = r[ni] - width; }
                break;
            case 5: addr = r[m] + low * 4u; width = 4; break;
            case 6: width = 1u << (low & 3u); addr = r[m]; break;
            case 8:
                width = 1u << (ni & 3u);
                addr = r[m] + ((ni & 4u) ? (low << (ni - 4)) : (low << ni));
                break;
            case 9: addr = pc + 4u + imm * 2u; width = 2; break;
            case 12:
                width = 1u << (ni & 3u);
                addr = c->gbr + ((ni & 4u) ? (imm << (ni - 4)) : (imm << ni));
                break;
            default: addr = ((pc + 4u) & ~3u) + imm * 4u; width = 4; break;   /* MOV.L @(d,PC) */
            }
            ram = blk_ram(s, addr, width);
            if (!ram) {
                // MOV.B @Rm,Rn polling FTCSR. Unlike FRC, the status byte
                // has no read latch. Keep both ticks around the actual read.
                if (addr != 0xfffffe11u || (op & 0xf00fu) != 0x6000u ||
                    delayed || !defer || s->in_dmac || bus_uncached_read) break;
                if (n) slave_catch_up(s);
                blk_ftcsr(s, c, pc, op, from);
                n++;
                break;
            }
        }
        // A failed memory preflight must leave PR and bus timing untouched.
        if (delayed) {
            // Capture the branch inputs before the slot can overwrite them.
            const int conditional = branch >> 12 == 8;
            unsigned states = SH2_BRANCH_DELAY;
            int waits = 1;
            if (conditional) {
                bus_fetch_wait(s, pc);
                const int take = ((c->sr & T_BIT) != 0) == ((branch & 0x0200u) == 0);
                next = pc + 4u;
                if (take) next += (uint32_t)sign_extend(branch & 255u, 8) * 2u;
                states = take ? SH2_COND_DELAY_TAKE : SH2_COND_DELAY_NOT;
                waits = take && !(next & 2u);
            } else if (branch == 0x000b) next = c->pr;
            else if (branch >> 13 == 5) {
                next = pc + 4u + (uint32_t)sign_extend(branch & 4095u, 12) * 2u;
                if (branch & 0x1000u) c->pr = pc + 4u;
            } else {
                next = r[(branch >> 8) & 15u];
                if (!(branch & 0x20u)) c->pr = pc + 4u;
            }
            if (states > 1u) charge_branch(s, states, waits);
            if (s->code_seen) s->code_seen[branch] = 1;
        }
        const uint32_t a = r[ni], b = r[m], t = c->sr & T_BIT;
        const uint8_t *ram_ = ram;
        c->fault_pc = pc;
        c->fault_opcode = (uint16_t)op;
        if (s->code_seen) s->code_seen[op] = 1;
        if (!delayed) bus_fetch_wait(s, pc);
        s->sh->irq_pipe = 0;
        unsigned cycles = 0;
        switch (kind) {
        case BLK_BRANCH: {   // as step_body: the condition, the target, the states of the taken or untaken branch
            const int take = ((c->sr & T_BIT) != 0) == ((op & 0x0200u) == 0);
            if (take) next = pc + 4u + (uint32_t)(int32_t)sign_extend(op & 255u, 8) * 2u;
            cycles = take ? SH2_COND_TAKE : 1u;
            break;
        }
        case BLK_REG:
            switch (op >> 12) {
            case 0:
                if (low == 7) c->macl = a * b;
                else if (low == 8) { if (op == 0x0028) c->mach = c->macl = 0; else set_t(c, op == 0x0018); }
                else if (op == 0x0019) c->sr &= ~(Q_BIT | M_BIT | T_BIT);
                else if (m == 2) r[ni] = t;
                break;
            case 2:
                switch (low) {
                case 7: c->sr = (c->sr & ~(Q_BIT | M_BIT | T_BIT)) | ((a >> 31) ? Q_BIT : 0) | ((b >> 31) ? M_BIT : 0) | ((a ^ b) >> 31); break;
                case 8: set_t(c, !(a & b)); break;
                case 9: r[ni] = a & b; break;
                case 10: r[ni] = a ^ b; break;
                case 11: r[ni] = a | b; break;
                case 12: { const uint32_t v = a ^ b; set_t(c, !(v & 0xffu) || !(v & 0xff00u) || !(v & 0xff0000u) || !(v & 0xff000000u)); break; }
                case 13: r[ni] = (a >> 16) | (b << 16); break;
                case 14: c->macl = (a & 0xffffu) * (b & 0xffffu); break;
                default: c->macl = (uint32_t)(sign_extend(a & 0xffffu, 16) * sign_extend(b & 0xffffu, 16)); break;
                }
                break;
            case 3:
                switch (low) {
                case 0: set_t(c, a == b); break;
                case 2: set_t(c, a >= b); break;
                case 3: set_t(c, (int32_t)a >= (int32_t)b); break;
                case 5: { const uint64_t p = (uint64_t)a * b; c->mach = p >> 32; c->macl = (uint32_t)p; break; }
                case 6: set_t(c, a > b); break;
                case 7: set_t(c, (int32_t)a > (int32_t)b); break;
                case 8: r[ni] = a - b; break;
                case 10: r[ni] = a - b - t; set_t(c, (uint64_t)a < (uint64_t)b + t); break;
                case 11: r[ni] = a - b; set_t(c, ((a ^ b) & (a ^ r[ni])) >> 31); break;
                case 12: r[ni] = a + b; break;
                case 14: { const uint64_t sum = (uint64_t)a + b + t; r[ni] = (uint32_t)sum; set_t(c, sum >> 32); break; }
                default: r[ni] = a + b; set_t(c, ((a ^ r[ni]) & (b ^ r[ni])) >> 31); break;
                }
                break;
            case 6:
                switch (low) {
                case 3: r[ni] = b; break;
                case 7: r[ni] = ~b; break;
                case 8: r[ni] = (b & 0xffff0000u) | ((b & 255u) << 8) | ((b >> 8) & 255u); break;
                case 9: r[ni] = (b << 16) | (b >> 16); break;
                case 10: r[ni] = 0u - b - t; set_t(c, b != 0 || t); break;
                case 11: r[ni] = 0u - b; break;
                case 12: r[ni] = b & 255u; break;
                case 13: r[ni] = b & 65535u; break;
                case 14: r[ni] = (uint32_t)sign_extend(b & 255u, 8); break;
                default: r[ni] = (uint32_t)sign_extend(b & 65535u, 16); break;
                }
                break;
            case 7: r[ni] = a + (uint32_t)sign_extend(imm, 8); break;
            case 8: set_t(c, r[0] == (uint32_t)sign_extend(imm, 8)); break;
            case 12:
                if (ni == 7) r[0] = ((next + 2u) & ~3u) + imm * 4u;
                else if (ni == 8) set_t(c, !(r[0] & imm));
                else if (ni == 9) r[0] &= imm;
                else if (ni == 10) r[0] ^= imm;
                else r[0] |= imm;
                break;
            default: r[ni] = (uint32_t)sign_extend(imm, 8); break;
            }
            break;
        case BLK_SHIFT:   // as group4, register operations only
            switch (low | m << 4) {
            case 0x00: case 0x20: set_t(c, a >> 31); r[ni] = a << 1; break;
            case 0x01: set_t(c, a & 1u); r[ni] = a >> 1; break;
            case 0x21: set_t(c, a & 1u); r[ni] = (a >> 1) | (a & 0x80000000u); break;
            case 0x04: set_t(c, a >> 31); r[ni] = (a << 1) | (a >> 31); break;
            case 0x05: set_t(c, a & 1u); r[ni] = (a >> 1) | (a << 31); break;
            case 0x24: r[ni] = (a << 1) | t; set_t(c, a >> 31); break;
            case 0x25: r[ni] = (a >> 1) | (t << 31); set_t(c, a & 1u); break;
            case 0x08: r[ni] = a << 2; break;
            case 0x09: r[ni] = a >> 2; break;
            case 0x18: r[ni] = a << 8; break;
            case 0x19: r[ni] = a >> 8; break;
            case 0x28: r[ni] = a << 16; break;
            case 0x29: r[ni] = a >> 16; break;
            case 0x10: r[ni] = a - 1u; set_t(c, r[ni] == 0); break;
            case 0x11: set_t(c, (int32_t)a >= 0); break;
            default: set_t(c, (int32_t)a > 0); break;
            }
            break;
        default:
            switch (op >> 12) {
            case 0: blk_store(s, addr, width, b, ram_); break;
            case 1: blk_store(s, addr, width, b, ram_); break;
            case 2:
                if (low <= 2) blk_store(s, addr, width, b, ram_);
                else { r[ni] = addr; blk_store(s, addr, width, b, ram_); }
                break;
            case 5: r[ni] = blk_load(s, addr, width, ram_); break;   // as sequential: @(4*d,Rm), longword, for the whole group
            case 6:
                if (low <= 2) BLK_LOAD(r[ni], addr, width);
                else { BLK_LOAD(r[ni], addr, width); if (ni != m) r[m] = b + width; }
                break;
            case 8:
                if (ni <= 1) blk_store(s, addr, width, r[0], ram_);
                else BLK_LOAD(r[0], addr, width);
                break;
            case 9: BLK_LOAD(r[ni], addr, width); break;
            case 12:
                if (ni <= 2) blk_store(s, addr, width, r[0], ram_);
                else BLK_LOAD(r[0], addr, width);
                break;
            default: r[ni] = blk_load(s, addr, width, ram_); break;
            }
            break;
        }
        (void)load_interlock(c, op);
        if (delayed) cycles = 1u;
        else if (kind != BLK_BRANCH) cycles = 1u + ((op_flags[op] >> OPF_EXTRA_SHIFT) & 7u);
        cycles += s->extra_cycles; s->extra_cycles = 0;
        c->pc = next;
        c->fault_pc = 0;
        c->fault_opcode = 0;
        *from = pc;
        n++;
        s->batched_steps++;
        s->owed += cycles;
        if (s->owed >= s->deadline) {   // the devices first, then the slave: the bus order of the chained step
            // Restore the slave timestamp just before the deadline-crossing step.
            if (defer && n > 1 && s->state.slave_on)
                saturn_slave_wait_step(s, s->state.cycles + s->owed - cycles);
            s->last_cycles = cycles;
            saturn_flush(s);
            slave_catch_up(s);
            if (s->bus_halt) bus_halt_drain(s);
            break;
        }
        if (!defer) {
            slave_catch_up(s);
            if (s->bus_halt) { bus_halt_drain(s); break; }
            if (delayed || kind == BLK_BRANCH) break;
        } else if ((delayed || kind == BLK_BRANCH) && closes_wait(pc, next)) {
            if (!delayed && op == 0x8bfcu)
                n += blk_add_laps(s, next, max_steps - n);
            break;
        }
    }
#endif
    *done += n;
    return 1;
}

/* While the master runs from work RAM (the slave
 * catching up after every step), with nothing observing it, only a bus access outside the work RAM or the device
 * deadline can make the next instruction different from the last; both empty
 * the batch, which ends the chain. */
static int chainable(const Saturn *s)
{
    static int no_chain = -1;   // chainable() runs at every batch: read the environment once
    if (no_chain < 0) no_chain = getenv("DEEPEEL_SAT_NOCHAIN") != NULL;
    if (no_chain) return 0;
    // A masked request can stay pending across the block: no block operation
    // changes the SR interrupt mask. Recheck after the full chained step.
    return s->deadline && !s->observe && !s->probe && !s->observe_opcode && !s->state.in_slave &&
           s->sh->cpu.stop == SATURN_RUNNING && !s->state.master_nmi_pending && !s->sh->irq_pipe &&
           (!irq_possible(s) || saturn_irq_ready(s) < 0);

}

/* Runs up to `max_steps` chained instructions, adding them to `*done`; `*from`
 * is the address of the last one.  0: the CPU stopped. */
static
#if defined(__GNUC__)
__attribute__((noinline))
#endif
int chain(Saturn *s, uint32_t max_steps, uint32_t *done, uint32_t *from)
{
    const uint64_t flushes = s->flushes;
    uint32_t n = 0;
    int ok = 1;
    static int blk_ready = 0;
    while (n < max_steps) {
        const uint32_t pc = s->sh->cpu.pc, sr0 = s->sh->cpu.sr;
        if ((pc & 1u) || !work_ram(s, pc) ||
            (s->hle && !s->bios && pc >= 0x060006b0u && pc <= 0x0600082cu && saturn_hle_service_at(s, pc)) ||
            s->sh->cpu.addr_err_pending || s->sh->irq_pipe) break;

        if (!blk_ready) { blk_ready = 1; blk_table_init(); blk_on = getenv("DEEPEEL_SAT_NOBLOCK") == NULL; }
        if (blk_on) {   // the block first: whatever stops it runs as the chained step
            const uint32_t ran = n;
            int had_region = 0;
#ifdef SATURN_CODE_HEADER
            had_region = !s->interp_only && code_lookup(pc) != 0;
#endif
            if (!blk_run(s, max_steps - n, &n, from)) { ok = 0; break; }
            if (n != ran) goto stepped;
            if (SATURN_COUNTING(s) && !s->interp_only) {
                const unsigned cpu = s->state.in_slave;
                if (had_region) s->run_stats.fallback_variant[cpu]++;
                else s->run_stats.fallback_no_region[cpu]++;
            }
        }
        *from = pc;
        if (!step_body(s, 0, 1)) { ok = 0; break; }
        n++;
stepped:
        slave_catch_up(s);   /* after every step, as saturn_step: the bus order depends on it */
        /* An interrupt is taken between two instructions: the chain ends when one is ready at the SR level now,
         * or when the last instruction changed SR (LDC, RTE).  A request pending below the level can only become
         * ready through SR, a device tick, a bus access or the slave, and each of those ends the chain. */
        if (s->flushes != flushes || !s->deadline || closes_wait(*from, s->sh->cpu.pc) ||
            s->state.master_nmi_pending || s->sh->irq_pipe ||
            (s->sh->cpu.sr != sr0 && irq_possible(s)) || (irq_possible(s) && saturn_irq_ready(s) >= 0)) break;

    }
    *done += n;
    return ok;
}

#ifdef SATURN_PORT
#include "saturn_port_core.h"
#endif

uint32_t saturn_run(Saturn *s, uint32_t max_steps, uint64_t until_frame)
{
#ifdef SATURN_PORT
    return port_run(s, max_steps, until_frame);
#endif
    uint32_t n = 0;
    static int fh; static uint64_t fh_frame;   // diagnostic: SATURN_FRAMEHASH=1 logs each frame boundary
    if (!fh) fh = getenv("SATURN_FRAMEHASH") ? 1 : -1;
    while (n < max_steps && s->state.frame < until_frame) {
        if (fh > 0 && s->state.frame != fh_frame) {
            fh_frame = s->state.frame;
            fprintf(stderr, "fh f=%llu c=%llu h=%016llx pc=%08x irqs=%u fl=%llu\n", (unsigned long long)s->state.frame,
                    (unsigned long long)(s->state.cycles + s->owed), (unsigned long long)s->state.memory_hash,
                    s->sh->cpu.pc, (unsigned)s->state.ev_n, (unsigned long long)s->flushes);
        }
        uint32_t from = s->sh->cpu.pc, before = n;
        if (chainable(s) && !chain(s, max_steps - n, &n, &from)) break;
        if (n == before) {   /* something to look at first: one full step */
            if (SATURN_COUNTING(s) && !s->interp_only) s->run_stats.fallback_chain[s->state.in_slave]++;
            if (!saturn_step(s)) break;
            n++;
        }
        if (closes_wait(from, s->sh->cpu.pc)) n += idle(s, max_steps - n);
    }
    return n;
}
