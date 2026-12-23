/* NEC uPD77C25 and uPD96050, after fullsnes' "SNES Cart DSP-n/ST010/ST011":
 * the processor behind the DSP-2, DSP-3, DSP-4 (77C25) and the SETA ST010
 * and ST011 (96050).  It runs the chip's own program, which the user
 * supplies (snes_upd_firmware); without one the chip never raises RQM.
 *
 * One instruction per clock.  The 96050's data RAM is battery-backed and
 * visible to the S-CPU: it lives in machine.sram, the 77C25's in the chip. */
#include "snes.h"

enum { SR_RQM = 0x8000, SR_DRS = 0x1000, SR_DRC = 0x0400,
       SR_FIXED = 0x907c }; /* what the program cannot write */
enum { F_S1 = 1, F_S0 = 2, F_C = 4, F_Z = 8, F_OV1 = 16, F_OV0 = 32 };

/* the program and its constants: the user's file, not machine state */
static uint32_t program[16384];
static uint16_t constants[2048];
static uint32_t loaded; /* its instruction count, 0 for none */

int snes_upd_firmware(const uint8_t *bytes, uint32_t size) {
    unsigned words, data, width = 3;
    if (size == 8192 || size == 10240) { words = 2048; data = 1024; if (size == 10240) width = 4; }
    else if (size == 53248) { words = 16384; data = 2048; }
    else return 0;
    /* every known program has "JRQM $" ($97C00x) among its first four words */
    int big = width == 4;
    for (unsigned i = 0; i < 4; ++i)
        if (bytes[i * width] == 0x97 && bytes[i * width + 1] == 0xc0) big = 1;
    for (unsigned i = 0; i < words; ++i) {
        const uint8_t *p = bytes + i * width;
        program[i] = big ? (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2]
                         : (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
    }
    const uint8_t *p = bytes + words * width;
    for (unsigned i = 0; i < data; ++i, p += 2)
        constants[i] = (uint16_t)(big ? p[0] << 8 | p[1] : p[1] << 8 | p[0]);
    loaded = words;
    return words == 2048 ? 1 : 2;
}

static int wide(void) { return machine.upd_attached >= SNES_UPD_ST010; }
int snes_upd_ready(void) { return loaded == (wide() ? 16384u : 2048u); }

static uint16_t ram_load(unsigned at) {
    if (!wide()) return machine.upd.ram[at & 0xff];
    at = (at & 0x7ff) * 2;
    return (uint16_t)(machine.sram[at] | machine.sram[at + 1] << 8);
}
static void ram_store(unsigned at, uint16_t v) {
    if (!wide()) { machine.upd.ram[at & 0xff] = v; return; }
    at = (at & 0x7ff) * 2;
    machine.sram[at] = (uint8_t)v;
    machine.sram[at + 1] = (uint8_t)(v >> 8);
    machine.sram_dirty = 1;
}

void snes_upd_reset(void) {
    snes_upd_t *u = &machine.upd;
    /* the accumulators and the RAM survive a reset; the rest starts over */
    u->pc = 0; u->sp = 0; u->flag[0] = u->flag[1] = 0; u->sr = 0;
    u->rp = wide() ? 0x7ff : 0x3ff;
    u->at = 0; u->credit = 0;
}

static uint16_t source(snes_upd_t *u, unsigned from, unsigned rom_mask) {
    switch (from) {
    case 0x0: return u->trb;
    case 0x1: return u->acc[0];
    case 0x2: return u->acc[1];
    case 0x3: return u->tr;
    case 0x4: return u->dp;
    case 0x5: return u->rp;
    case 0x6: return constants[u->rp & rom_mask];
    case 0x7: return (uint16_t)(0x8000 - (u->flag[0] & F_S1));
    case 0x8: u->sr |= SR_RQM; return u->dr;
    case 0x9: return u->dr;
    case 0xa: return u->sr;
    case 0xd: return (uint16_t)u->k;
    case 0xe: return (uint16_t)u->l;
    case 0xf: return ram_load(u->dp);
    default: return 0; /* the serial input is not wired on a cartridge */
    }
}

static void store(snes_upd_t *u, unsigned to, uint16_t v, unsigned rom_mask) {
    switch (to) {
    case 0x1: u->acc[0] = v; break;
    case 0x2: u->acc[1] = v; break;
    case 0x3: u->tr = v; break;
    case 0x4: u->dp = v & (wide() ? 0x7ff : 0xff); break;
    case 0x5: u->rp = v & rom_mask; break;
    case 0x6: u->dr = v; u->sr |= SR_RQM; break;
    case 0x7: u->sr = (uint16_t)((u->sr & SR_FIXED) | (v & ~SR_FIXED)); break;
    case 0x8: case 0x9: u->so = v; break;
    case 0xa: u->k = (int16_t)v; break;
    case 0xb: u->k = (int16_t)v; u->l = (int16_t)constants[u->rp & rom_mask]; break;
    case 0xc: u->l = (int16_t)v; u->k = (int16_t)ram_load(u->dp | 0x40); break;
    case 0xd: u->l = (int16_t)v; break;
    case 0xe: u->trb = v; break;
    case 0xf: ram_store(u->dp, v); break;
    default: break;
    }
}

static void alu(snes_upd_t *u, unsigned op, unsigned which, uint16_t p) {
    const uint16_t q = u->acc[which];
    const unsigned other = (u->flag[which ^ 1] & F_C) != 0;
    uint8_t f = u->flag[which];
    uint32_t r;
    unsigned carry = 0;
    if (op >= 4 && op <= 9) { /* the arithmetic: carry, overflow and its history */
        const unsigned in = op == 6 || op == 7 ? other : 0;
        if (op >= 8) p = 1;
        const int add = op & 1;
        r = add ? (uint32_t)q + p + in : (uint32_t)q - p - in;
        const int over = ((add ? ~(q ^ p) : q ^ p) & (q ^ r) & 0x8000) != 0;
        f = (uint8_t)(f & (F_S1 | F_OV1));
        if (r & 0x10000) f |= F_C;
        if (r & 0x8000) f |= F_S0;
        if (over) f = (uint8_t)(((f ^ F_OV1) & ~F_S1) | F_OV0 | ((r & 0x8000) ? F_S1 : 0));
    } else {
        switch (op) {
        case 0x1: r = q | p; break;
        case 0x2: r = q & p; break;
        case 0x3: r = q ^ p; break;
        case 0xa: r = (uint16_t)~q; break;
        case 0xb: r = (q >> 1) | (q & 0x8000); carry = q & 1; break;
        case 0xc: r = (uint32_t)q << 1 | other; carry = q >> 15; break;
        case 0xd: r = (uint32_t)q << 2 | 3; break;
        case 0xe: r = (uint32_t)q << 4 | 15; break;
        default:  r = (uint32_t)q << 8 | q >> 8; break;
        }
        f = (uint8_t)(((r & 0x8000) ? F_S0 | F_S1 : 0) | (carry ? F_C : 0));
    }
    u->acc[which] = (uint16_t)r;
    if (!(uint16_t)r) f |= F_Z;
    u->flag[which] = f;
}

/* the branch field's low bit pair is the accumulator and the wanted level */
static int taken(const snes_upd_t *u, unsigned branch) {
    static const uint8_t flag_of[6] = {F_C, F_Z, F_OV0, F_OV1, F_S0, F_S1};
    if (branch >= 0x080 && branch <= 0x0ae && !(branch & 1)) {
        const unsigned index = (branch - 0x080) >> 1;
        return ((u->flag[(index >> 1) & 1] & flag_of[index >> 2]) != 0) == (int)(index & 1);
    }
    switch (branch) {
    case 0x0b0: return (u->dp & 15) == 0;
    case 0x0b1: return (u->dp & 15) != 0;
    case 0x0b2: return (u->dp & 15) == 15;
    case 0x0b3: return (u->dp & 15) != 15;
    case 0x0b4: case 0x0b8: return 1; /* no serial acknowledge ever */
    case 0x0bc: return !(u->sr & SR_RQM);
    case 0x0be: return (u->sr & SR_RQM) != 0;
    default: return 0;
    }
}

static void execute(int32_t budget) {
    snes_upd_t *u = &machine.upd;
    const int st = wide();
    const unsigned pc_mask = st ? 0x3fff : 0x7ff, rom_mask = st ? 0x7ff : 0x3ff,
                   stack_mask = st ? 7 : 3;
    while (budget-- > 0) {
        const uint16_t here = u->pc;
        const uint32_t op = program[here];
        u->pc = (uint16_t)((here + 1) & pc_mask);
        if (op >> 22 == 3) { store(u, op & 15, (uint16_t)(op >> 6), rom_mask); continue; }
        if (op >> 22 == 2) {
            const unsigned branch = (op >> 13) & 0x1ff;
            uint16_t to = (uint16_t)((op >> 2) & 0x7ff);
            if (st) to = (uint16_t)(to | (op & 3) << 11 | (here & 0x2000));
            if (branch >= 0x100 && !(branch & 0x0be)) { /* 100/101 jump, 140/141 call */
                if (branch & 0x40) { u->stack[u->sp] = u->pc; u->sp = (u->sp + 1) & stack_mask; }
                u->pc = (uint16_t)(((to & 0x1fff) | (branch & 1) << 13) & pc_mask);
            } else if (!branch && st) u->pc = u->so & pc_mask;
            else if (taken(u, branch)) {
                u->pc = to;
                if (to == here) return; /* waits for the S-CPU: nothing else moves */
            }
            continue;
        }
        const unsigned which = (op >> 15) & 1, kind = (op >> 16) & 15;
        const uint16_t bus = source(u, (op >> 4) & 15, rom_mask);
        if (kind) {
            const int32_t product = (int32_t)((uint32_t)((int32_t)u->k * u->l) << 1);
            uint16_t p;
            switch ((op >> 20) & 3) {
            case 0: p = ram_load(u->dp); break;
            case 1: p = bus; break;
            case 2: p = (uint16_t)((uint32_t)product >> 16); break;
            default: p = (uint16_t)product; break;
            }
            alu(u, kind, which, p);
        }
        const unsigned to = op & 15;
        store(u, to, bus, rom_mask);
        if (to != 4) {
            const unsigned low = u->dp & 15;
            static const uint8_t step[4] = {0, 1, 15, 0};
            const unsigned how = (op >> 13) & 3;
            u->dp = (uint16_t)(((u->dp & ~15u) | (how == 3 ? 0 : (low + step[how]) & 15)) ^
                               ((op >> 9) & 15) << 4);
        }
        if ((op & 0x100) && to != 5) u->rp = (uint16_t)((u->rp - 1) & rom_mask);
        if (op & 0x400000) { u->sp = (u->sp - 1) & stack_mask; u->pc = u->stack[u->sp]; }
    }
}

/* up to the machine's master clock; a chip that waits accumulates nothing */
void snes_upd_run(uint64_t master) {
    snes_upd_t *u = &machine.upd;
    /* chip clocks per master clock, 16.16: 7.6, 11 and 15 MHz over 21.477 */
    const uint32_t rate = machine.upd_attached == SNES_UPD_ST010 ? 33566
                        : machine.upd_attached == SNES_UPD_ST011 ? 45771 : 23191;
    if (master < u->at) u->at = master; /* the S-CPU's 32-bit clock wrapped */
    if (master == u->at) return;
    uint64_t span = master - u->at;
    u->at = master;
    if (!snes_upd_ready()) return;
    if (span > 1u << 20) span = 1u << 20;
    const uint64_t credit = span * rate + u->credit;
    u->credit = (uint16_t)credit;
    execute((int32_t)(credit >> 16));
}

/* 0 nothing, 1 the data register, 2 the status register, 3 the 96050's RAM */
int snes_upd_window(uint32_t at) {
    const unsigned bank = (at >> 16) & 0x7f, off = at & 0xffff;
    if (!machine.upd_attached) return 0;
    if (wide()) {
        if (bank >= 0x60 && bank <= 0x67 && off < 0x4000) return 1 + (off & 1);
        return bank >= 0x68 && bank <= 0x6f && off < 0x1000 ? 3 : 0;
    }
    if (off < 0x8000 || bank > 0x3f ||
        bank < (machine.upd_attached == SNES_UPD_DSP4 ? 0x30u : 0x20u)) return 0;
    return off < 0xc000 ? 1 : 2;
}

/* A byte of DR moved: the transfer ends the request, in 16-bit mode after
 * the second byte.  Returns the shift of the byte that moved. */
static unsigned data_moved(snes_upd_t *u) {
    if (u->sr & SR_DRC) { u->sr &= (uint16_t)~SR_RQM; return 0; }
    u->sr ^= SR_DRS;
    if (u->sr & SR_DRS) return 0;
    u->sr &= (uint16_t)~SR_RQM;
    return 8;
}

uint8_t snes_upd_read(uint32_t at) {
    snes_upd_t *u = &machine.upd;
    switch (snes_upd_window(at)) {
    case 1: return (uint8_t)(u->dr >> data_moved(u));
    case 2: return (uint8_t)(u->sr >> 8);
    case 3: return machine.sram[at & 0xfff];
    default: return 0;
    }
}

void snes_upd_write(uint32_t at, uint8_t v) {
    snes_upd_t *u = &machine.upd;
    const int window = snes_upd_window(at);
    if (window == 1) {
        const unsigned shift = data_moved(u);
        u->dr = (uint16_t)((u->dr & ~(0xffu << shift)) | (unsigned)v << shift);
    } else if (window == 3) {
        machine.sram[at & 0xfff] = v;
        machine.sram_dirty = 1;
    }
}
