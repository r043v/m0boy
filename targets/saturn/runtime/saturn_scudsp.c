// The SCU's 32-bit DSP.  Modelled from Saturnus (Mednafen) scu.inc and scu_dsp_*.cpp: the DSP runs
// one instruction every two master clock cycles, with a 256-word program RAM, four 64-word data
// RAM banks, a 48-bit accumulator (AC) and product (P) register, and DMA between the data RAM and
// the external buses.  A branch has one delay slot (the prefetched instruction runs before the
// target), and the data transfer instructions synchronise the execution counter with timer 0 the
// way the reference does.
#include "saturn.h"
#include "saturn_devices.h"
#include "saturn_scudsp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DSP_MASK48 UINT64_C(0x0000FFFFFFFFFFFF)

static inline int dsp_running(const SaturnScuDsp *d) { return d->execute && !d->paused; }

static void zs32(SaturnScuDsp *d, uint32_t v)
{
    d->flag_s = (int32_t)v < 0;
    d->flag_z = v == 0;
}

// The 48-bit form flags the sign through bit 47: shift the value so bit 47 becomes bit 63.
static void zs48(SaturnScuDsp *d, uint64_t v)
{
    const uint64_t x = v << 16;
    d->flag_s = (int64_t)x < 0;
    d->flag_z = x == 0;
}

// A conditional operation runs when the selected flags match the wanted polarity (bit 5);
// bit 6 says the condition applies at all (without it the instruction is unconditional).
static int test_cond(const SaturnScuDsp *d, unsigned cond)
{
    if (!(cond & 0x40)) return 1;
    int ret = 0;
    if (cond & 0x01) ret |= d->flag_z;
    if (cond & 0x02) ret |= d->flag_s;
    if (cond & 0x04) ret |= d->flag_c;
    if (cond & 0x08) ret |= (d->t0_until < d->cycle_acc);
    return ret == (int)(!!(cond & 0x20));
}

static void ct_add(SaturnScuDsp *d, uint32_t inc)
{
    for (unsigned i = 0; i < 4; i++)
        d->ct[i] = (uint8_t)((d->ct[i] + ((inc >> (i * 8)) & 0xFFu)) & 0x3Fu);
}

// Fetch the instruction the DSP will run now.  A looped instruction (the one following LPS)
// repeats while the loop counter is non-zero; otherwise the next word comes from the program
// counter, and a pending branch takes effect for the fetch after the delay slot.
static uint32_t dsp_pre(SaturnScuDsp *d)
{
    const uint32_t instr = d->next;
    const int looped = d->looped;

    if (d->jump_pending) { d->pc = d->jump_target; d->jump_pending = 0; }
    if (!looped || !d->lop) {
        d->next = d->prog[d->pc];
        d->pc++;
        d->looped = 0;
    }
    if (looped && d->lop) d->lop--;
    return instr;
}

// One general (ALU / X / Y / D1) instruction, scu_dsp_gen.cpp.
static void dsp_general(SaturnScuDsp *d, uint32_t instr)
{
    const unsigned alu_op = (instr >> 26) & 0xFu;
    const unsigned x_op = (instr >> 23) & 0x7u;
    const unsigned y_op = (instr >> 17) & 0x7u;
    const unsigned d1_op = (instr >> 12) & 0x3u;
    uint64_t alu = d->ac;
    uint32_t dr_read = 0, ct_inc = 0;
    const uint32_t a32 = (uint32_t)alu, p32 = (uint32_t)d->p;

    switch (alu_op) {
    default:
        break;
    case 0x1:   // AND
        zs32(d, a32 & p32);
        alu = (alu & ~UINT64_C(0xFFFFFFFF)) | (a32 & p32);
        d->flag_c = 0;
        break;
    case 0x2:   // OR
        zs32(d, a32 | p32);
        alu = (alu & ~UINT64_C(0xFFFFFFFF)) | (a32 | p32);
        d->flag_c = 0;
        break;
    case 0x3:   // XOR
        zs32(d, a32 ^ p32);
        alu = (alu & ~UINT64_C(0xFFFFFFFF)) | (a32 ^ p32);
        d->flag_c = 0;
        break;
    case 0x4:   // ADD
    {
        const uint64_t tmp = (uint64_t)a32 + p32;
        d->flag_v |= (uint8_t)((((~(a32 ^ p32)) & (uint32_t)(a32 ^ tmp)) >> 31) & 1);
        d->flag_c = (uint8_t)((tmp >> 32) & 1);
        zs32(d, (uint32_t)tmp);
        alu = (alu & ~UINT64_C(0xFFFFFFFF)) | (uint32_t)tmp;
        break;
    }
    case 0x5:   // SUB
    {
        const uint64_t tmp = (uint64_t)a32 - p32;
        d->flag_v |= (uint8_t)((((a32 ^ p32) & (a32 ^ (uint32_t)tmp)) >> 31) & 1);
        d->flag_c = (uint8_t)((tmp >> 32) & 1);
        zs32(d, (uint32_t)tmp);
        alu = (alu & ~UINT64_C(0xFFFFFFFF)) | (uint32_t)tmp;
        break;
    }
    case 0x6:   // AD2, 48-bit addition
    {
        const uint64_t a48 = alu & DSP_MASK48, p48 = (uint64_t)d->p & DSP_MASK48;
        const uint64_t tmp = a48 + p48;
        d->flag_v |= (uint8_t)((((~(a48 ^ p48)) & (a48 ^ tmp)) >> 47) & 1);
        d->flag_c = (uint8_t)((tmp >> 48) & 1);
        zs48(d, tmp);
        alu = tmp;
        break;
    }
    case 0x8:   // SR
    {
        const uint8_t new_c = (uint8_t)(a32 & 1);
        d->flag_c = new_c;
        const uint32_t r = (uint32_t)((int32_t)a32 >> 1);
        zs32(d, r);
        alu = (alu & ~UINT64_C(0xFFFFFFFF)) | r;
        break;
    }
    case 0x9:   // RR
    {
        const uint8_t new_c = (uint8_t)(a32 & 1);
        d->flag_c = new_c;
        const uint32_t r = (a32 >> 1) | ((uint32_t)new_c << 31);
        zs32(d, r);
        alu = (alu & ~UINT64_C(0xFFFFFFFF)) | r;
        break;
    }
    case 0xA:   // SL
    {
        const uint8_t new_c = (uint8_t)(a32 >> 31);
        d->flag_c = new_c;
        const uint32_t r = a32 << 1;
        zs32(d, r);
        alu = (alu & ~UINT64_C(0xFFFFFFFF)) | r;
        break;
    }
    case 0xB:   // RL
    {
        const uint8_t new_c = (uint8_t)(a32 >> 31);
        d->flag_c = new_c;
        const uint32_t r = (a32 << 1) | new_c;
        zs32(d, r);
        alu = (alu & ~UINT64_C(0xFFFFFFFF)) | r;
        break;
    }
    case 0xF:   // RL8
    {
        const uint8_t new_c = (uint8_t)((a32 >> 24) & 1);
        d->flag_c = new_c;
        const uint32_t r = (a32 << 8) | (a32 >> 24);
        zs32(d, r);
        alu = (alu & ~UINT64_C(0xFFFFFFFF)) | r;
        break;
    }
    }

    // X bus.
    if ((x_op & 0x3) == 0x2) d->p = (int64_t)(int32_t)d->rx * (int32_t)d->ry;
    if (x_op >= 0x3) {
        const unsigned s = (instr >> 20) & 0x7u;
        const unsigned bank = s & 0x3u;
        const uint32_t src = d->data[bank][d->ct[bank]];
        dr_read |= 1u << bank;
        if (s & 0x4) ct_inc |= 1u << (bank * 8);
        if ((x_op & 0x3) == 0x3) d->p = (int64_t)(int32_t)src;
        if (x_op & 0x4) d->rx = src;
    }

    // Y bus: selects whether AC takes the zero, the ALU result or a data RAM word.
    if ((y_op & 0x3) == 0x1) d->ac = 0;
    else if ((y_op & 0x3) == 0x2) d->ac = alu;
    if (y_op >= 0x3) {
        const unsigned s = (instr >> 14) & 0x7u;
        const unsigned bank = s & 0x3u;
        const uint32_t src = d->data[bank][d->ct[bank]];
        dr_read |= 1u << bank;
        if (s & 0x4) ct_inc |= 1u << (bank * 8);
        if ((y_op & 0x3) == 0x3) d->ac = (uint64_t)(int64_t)(int32_t)src;
        if (y_op & 0x4) d->ry = src;
    }

    // D1 bus: an immediate or register source, then a destination.
    if (d1_op & 0x1) {
        const unsigned dst = (instr >> 8) & 0xFu;
        uint32_t src = (uint32_t)(int32_t)(int8_t)instr;

        if (d1_op & 0x2) {
            switch (instr & 0xFu) {
            case 0x8: case 0xB: case 0xC: case 0xD: case 0xE: case 0xF:
                src = 0xFFFFFFFFu;
                break;
            case 0x0: case 0x1: case 0x2: case 0x3:
                src = d->data[instr & 0x3][d->ct[instr & 0x3]];
                dr_read |= 1u << (instr & 0x3);
                break;
            case 0x4: case 0x5: case 0x6: case 0x7: {
                const unsigned bank = (instr & 0x3);
                src = d->data[bank][d->ct[bank]];
                if (dst != bank) ct_inc |= 1u << (bank * 8);
                dr_read |= 1u << bank;
                break;
            }
            case 0x9: src = (uint32_t)alu; break;
            case 0xA: src = (uint32_t)(alu >> 16); break;
            }
        }

        switch (dst) {
        case 0x0: case 0x1: case 0x2: case 0x3:
            if (!(dr_read & (1u << dst))) {
                d->data[dst][d->ct[dst]] = src;
                ct_inc |= 1u << (dst * 8);
            }
            break;
        case 0x4: d->rx = src; break;
        case 0x5: d->p = (int64_t)(int32_t)src; break;
        case 0x6: d->rao = src; break;
        case 0x7: d->wao = src; break;
        case 0x8: case 0x9: break;
        case 0xA: d->lop = src & 0xFFFu; break;
        case 0xB: d->top = (uint8_t)(src & 0xFFu); break;
        case 0xC: d->ct[0] = (uint8_t)src; ct_inc &= ~0x000000FFu; break;
        case 0xD: d->ct[1] = (uint8_t)src; ct_inc &= ~0x0000FF00u; break;
        case 0xE: d->ct[2] = (uint8_t)src; ct_inc &= ~0x00FF0000u; break;
        case 0xF: d->ct[3] = (uint8_t)src; ct_inc &= ~0xFF000000u; break;
        }
    }

    if (x_op >= 0x3 || y_op >= 0x3 || (d1_op & 0x1)) ct_add(d, ct_inc);
}

// Move immediate, scu_dsp_mvi.cpp.  Bit 6 of the condition field selects the 19-bit immediate
// form (with a real condition); otherwise the immediate is 25 bits.
static void dsp_mvi(SaturnScuDsp *d, uint32_t instr)
{
    const unsigned dest = (instr >> 26) & 0xFu;
    const unsigned cond = (instr >> 19) & 0x7Fu;
    const uint32_t imm = (cond & 0x40) ? (uint32_t)((int32_t)(instr << 13) >> 13)
                                       : (uint32_t)((int32_t)(instr << 7) >> 7);

    if (!test_cond(d, cond)) return;
    switch (dest) {
    case 0x0: case 0x1: case 0x2: case 0x3:
        d->data[dest][d->ct[dest]] = imm;
        d->ct[dest] = (uint8_t)((d->ct[dest] + 1) & 0x3F);
        break;
    case 0x4: d->rx = imm; break;
    case 0x5: d->p = (int64_t)(int32_t)imm; break;
    case 0x6: d->rao = imm; break;
    case 0x7: d->wao = imm; break;
    case 0xA: d->lop = imm & 0xFFFu; break;
    case 0xC:   // loop top and a delayed jump
        d->top = (uint8_t)(d->pc - 1);
        d->jump_pending = 1;
        d->jump_target = (uint8_t)(imm & 0xFFu);
        break;
    default:
        break;
    }
}

// Cycles one 16-bit access of a DSP DMA keeps the external bus busy (Saturnus BBusRW_DB and ABusRW_DB, dma_time_thing). Work RAM is counted per longword in dsp_dma.
static int dsp_word_cost(uint32_t addr)
{
    if (addr >= 0x05A00000u && addr < 0x05C00000u) return 13;   // SCSP: sound RAM and registers
    if (addr >= 0x05800000u && addr < 0x05900000u) return 8;    // CD block
    if (addr >= 0x05000000u && addr < 0x05800000u) return 16;   // A-bus dummy area
    return 1;
}

// External bus class of a DSP DMA address (Saturnus AddressToBus): 0 A-bus, 1 B-bus, 2 work RAM.
static int dsp_bus(uint32_t addr)
{
    if (addr - 0x02000000u <= 0x038FFFFFu) return 0;
    if (addr - 0x05A00000u <= 0x005BFFFFu) return 1;   // up to the VDP2 registers
    if (addr >= 0x06000000u) return 2;
    return -1;
}

static uint8_t device_read(Saturn *s, uint32_t addr)
{
    const uint8_t value = saturn_peek(s, addr);
    if (s->observe) s->observe(s->user, SATURN_DEVICE_READ, addr, value);
    return value;
}

static uint32_t bus_read32(Saturn *s, uint32_t addr)
{
    uint32_t v = 0;
    for (unsigned i = 0; i < 4; i++) v = (v << 8) | device_read(s, addr + i);
    return v;
}

static void device_write(Saturn *s, uint32_t addr, uint8_t value)
{
    if (s->observe) s->observe(s->user, SATURN_DEVICE_WRITE, addr, value);
    saturn_poke(s, addr, value);
}

static void bus_write32(Saturn *s, uint32_t addr, uint32_t v)
{
    for (unsigned i = 0; i < 4; i++) device_write(s, addr + i, (uint8_t)(v >> (24 - 8 * i)));
}

static uint16_t bus_read16(Saturn *s, uint32_t addr)
{
    return (uint16_t)((uint32_t)device_read(s, addr) << 8 | device_read(s, addr + 1));
}

static void bus_write16(Saturn *s, uint32_t addr, uint16_t v)
{
    device_write(s, addr, (uint8_t)(v >> 8));
    device_write(s, addr + 1, (uint8_t)v);
}

// Data transfer instruction, scu.inc DMAInstr.  A count of zero means 256 words.
static void dsp_dma(Saturn *s, uint32_t instr)
{
    SaturnScuDsp *d = &s->state.scu_dsp;
    const unsigned add_mode = (instr >> 15) & 0x7u;
    const unsigned drw = (instr >> 8) & 0x7u;
    const int direction = (instr >> 12) & 1;   // 1 = data RAM to the external bus
    const int format = (instr >> 13) & 1;
    const int hold = (instr >> 14) & 1;
    uint32_t count;

    if (d->t0_until < d->cycle_acc) d->cycle_acc = d->t0_until & ~1;
    d->t0_until = d->cycle_acc;

    if (format) {
        const unsigned bank = instr & 0x3u;
        const unsigned inc = (instr >> 2) & 1u;
        count = d->data[bank][d->ct[bank]] & 0xFFu;
        d->ct[bank] = (uint8_t)((d->ct[bank] + inc) & 0x3F);
    } else {
        count = instr & 0xFFu;
    }
    if (!count) count = 256;   // the word counter is 8 bits wide: it reaches zero again after 256 words

    if (direction) {
        uint32_t addr = (d->wao << 2) & 0x07FFFFFFu;
        const uint32_t step = (1u << add_mode) & ~1u;
        const int bus = dsp_bus(addr);
        if (bus < 0) return;
        do {
            uint32_t db;
            if (drw & 0x4) db = 0xFFFFFFFFu;
            else {
                db = d->data[drw][d->ct[drw]];
                d->ct[drw] = (uint8_t)((d->ct[drw] + 1) & 0x3F);
            }
            if (bus == 2) {
                bus_write32(s, 0x06000000u | (addr & 0xFFFFCu), db);
                addr += step;
                d->t0_until -= 2;
            } else if (bus == 1) {
                d->t0_until -= 2 * dsp_word_cost(addr);
                bus_write16(s, addr, (uint16_t)(db >> 16));
                addr += step;
                bus_write16(s, addr, (uint16_t)db);
                addr += step;
            } else {
                d->t0_until -= 2 * dsp_word_cost(addr);
                bus_write32(s, addr, db);
                addr += step;
            }
        } while (--count);
        if (!hold) d->wao = (addr + 2) >> 2;
    } else {
        uint32_t addr = (d->rao << 2) & 0x07FFFFFFu;
        const uint32_t step = (1u << (add_mode & 0x2u)) & ~1u;
        const int bus = dsp_bus(addr);
        if (bus < 0) return;
        do {
            uint32_t db;
            if (bus == 2) {
                db = bus_read32(s, 0x06000000u | (addr & 0xFFFFCu));
                addr += step;
                d->t0_until -= 2;
            } else if (bus == 1) {
                d->t0_until -= 2 * dsp_word_cost(addr);
                db = (uint32_t)bus_read16(s, addr) << 16;
                addr += step;
                db |= bus_read16(s, addr);
                addr += step;
            } else {
                d->t0_until -= 2 * dsp_word_cost(addr);
                db = bus_read32(s, addr);
                addr += step;
            }
            if (drw & 0x4) {
                if (!(drw & 0x3)) d->prog[d->pc++] = db;   // write program RAM
            } else {
                d->data[drw][d->ct[drw]] = db;
                d->ct[drw] = (uint8_t)((d->ct[drw] + 1) & 0x3F);
            }
        } while (--count);
        if (!hold) d->rao = addr >> 2;
    }
}

// Miscellaneous instructions, scu_dsp_misc.cpp: BTM, LPS, END and ENDI.
static void dsp_misc(Saturn *s, SaturnScuDsp *d, uint32_t instr)
{
    const unsigned op = (instr >> 27) & 0x3u;

    if (op == 0x2 || op == 0x3) {   // END / ENDI: stop and, for ENDI, raise the DSP interrupt
        {   // diagnostic: DEEPEEL_SAT_SCUDBG=1 logs the end of a program with the current program counter
            static int sd = -1;
            if (sd < 0) sd = getenv("DEEPEEL_SAT_SCUDBG") != NULL;
            if (sd) fprintf(stderr, "scudsp end frame=%llu pc=%u endi=%u\n",
                            (unsigned long long)s->state.frame, (unsigned)d->pc, (unsigned)(op & 1));
        }
        if (op & 0x1) {
            d->flag_end = 1;
            saturn_scu_dsp_irq(s);
        }
        d->next = 0;
        d->looped = 0;
        d->execute = 0;
    } else if (op == 0x0) {   // BTM: branch to the loop top while the count is non-zero
        if (d->lop) {
            d->lop--;
            d->jump_pending = 1;
            d->jump_target = d->top;
        }
    } else {   // LPS: repeat the following instruction while the loop counter is non-zero
        d->looped = 1;
    }
}

static void dsp_step(Saturn *s)
{
    SaturnScuDsp *d = &s->state.scu_dsp;
    const uint32_t instr = dsp_pre(d);

    switch ((instr >> 28) & 0xFu) {
    case 0x0: case 0x1: case 0x2: case 0x3:
        dsp_general(d, instr);
        break;
    case 0x8: case 0x9: case 0xA: case 0xB:
        dsp_mvi(d, instr);
        break;
    case 0xC:
        dsp_dma(s, instr);
        break;
    case 0xD:
        if (test_cond(d, (instr >> 19) & 0x7Fu)) {
            d->jump_pending = 1;
            d->jump_target = (uint8_t)instr;
        }
        break;
    case 0xE: case 0xF:
        dsp_misc(s, d, instr);
        break;
    }
}

void saturn_scudsp_reset(Saturn *s)
{
    SaturnScuDsp *d = &s->state.scu_dsp;
    memset(d, 0, sizeof *d);
    d->t0_until = 0x10000000;   // "timer 0 has not matched yet"
    d->next = d->prog[0];
}

uint32_t saturn_scudsp_deadline(const Saturn *s)
{
    const SaturnScuDsp *d = &s->state.scu_dsp;
    if (!dsp_running(d)) return UINT32_MAX;
    return d->cycle_acc < 0 ? (uint32_t)(1 - d->cycle_acc) : 1u;
}

void saturn_scudsp_tick(Saturn *s, unsigned cycles)
{
    SaturnScuDsp *d = &s->state.scu_dsp;
    d->t0_until += (int32_t)cycles;
    if (d->t0_until > 0x10000000) d->t0_until = 0x10000000;
    d->cycle_acc += (int32_t)cycles;
#ifdef SATURN_PORT
    if (d->cycle_acc > 64 && !dsp_running(d)) d->cycle_acc = 64;   // the port ticks by slices of up to a line
#else
    if (d->cycle_acc > 64) d->cycle_acc = 64;   // Saturnus' DSP_UpdateTimingGran
#endif

    if (!dsp_running(d)) return;
    while (d->cycle_acc > 0) {
        dsp_step(s);
        d->cycle_acc -= 2;
        if (!dsp_running(d)) {
            if (d->cycle_acc < 0) d->cycle_acc = 0;
            break;
        }
    }
}

void saturn_scudsp_write(Saturn *s, uint32_t addr, unsigned width, uint32_t value)
{
    SaturnScuDsp *d = &s->state.scu_dsp;
    const uint32_t off = saturn_physical(addr) - SATURN_SCU;
    if (off > 0x8F) return;

    // A byte or word write only touched one part of the register; the control bits are spread
    // over the longword, so use the register image the caller has already updated.
    if (width < 4) {
        if (off + 4 > 0x100) return;
        value = (uint32_t)s->state.scu[off] << 24 | (uint32_t)s->state.scu[off + 1] << 16 |
                (uint32_t)s->state.scu[off + 2] << 8 | s->state.scu[off + 3];
    }

    switch (off) {
    case 0x80:   // program control: execute, step, pause, PC load
        if (value & (1u << 25)) d->paused = 1;
        else if (value & (1u << 26)) d->paused = 0;
        else if (value & (1u << 16)) d->execute = 1;
        else if (d->execute) {   // execute stop
            d->next = 0;
            d->looped = 0;
            d->execute = 0;
            if (d->cycle_acc < 0) d->cycle_acc = 0;
            if (d->t0_until < 0) d->t0_until = 0;
        }
        if ((value & (1u << 17)) && !d->execute && !d->paused) dsp_step(s);   // single step
        if (value & (1u << 15)) d->pc = (uint8_t)value;
        break;
    case 0x84:   // program RAM data port, only while the DSP is stopped
        if (!dsp_running(d)) d->prog[d->pc++] = value;
        break;
    case 0x88:   // data RAM address port
        d->ra = (uint8_t)value;
        break;
    case 0x8C:   // data RAM data port, only while the DSP is stopped
        if (!dsp_running(d)) {
            d->data[d->ra >> 6][d->ra & 0x3F] = value;
            d->ra++;
        }
        break;
    }
}

// Pick the bytes of a 32-bit register value that a narrower read at `off` covers.
static int slice_reg(uint32_t value, uint32_t off, unsigned width, uint32_t *out)
{
    const unsigned pos = off & 0x3u;
    if (pos + width > 4) return 0;
    uint32_t v = 0;
    for (unsigned i = 0; i < width; i++) v = (v << 8) | ((value >> (8 * (3 - (pos + i)))) & 0xFFu);
    *out = v;
    return 1;
}

int saturn_scudsp_read(Saturn *s, uint32_t addr, unsigned width, uint32_t *out)
{
    SaturnScuDsp *d = &s->state.scu_dsp;
    const uint32_t off = saturn_physical(addr) - SATURN_SCU;

    if (off - 0x80 < 4) {   // status: PC, the timer-0 flag, S/Z/C/V, END and the execute bit
        const uint32_t st = (uint32_t)d->pc |
                            (uint32_t)(d->t0_until < d->cycle_acc) << 23 |
                            (uint32_t)d->flag_s << 22 | (uint32_t)d->flag_z << 21 |
                            (uint32_t)d->flag_c << 20 | (uint32_t)d->flag_v << 19 |
                            (uint32_t)d->flag_end << 18 | (uint32_t)dsp_running(d) << 16;
        d->flag_v = 0;
        d->flag_end = 0;
        saturn_scu_dsp_clear_irq(s);
        return slice_reg(st, off, width, out);
    }
    if (off == 0x84 || off == 0x88) {   // write-only ports answer zero, as in Saturnus
        *out = 0;
        return 1;
    }
    if (off == 0x8C) {   // data RAM data port (a narrow read pops a word and keeps its low bytes)
        uint32_t v;
        if (!dsp_running(d)) {
            v = d->data[d->ra >> 6][d->ra & 0x3F];
            d->ra++;
        } else {
            v = 0xFFFFFFFFu;
        }
        *out = width == 4 ? v : (v & ((1u << (8 * width)) - 1u));
        return 1;
    }
    return 0;
}
