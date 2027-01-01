/* What recompiled 65C816 code (snes_gen.c, written by the recompiler's
 * src/system/snes/emitter.cpp) needs from the runtime, and what the
 * dispatcher (snes_cpu.c under SNES_NATIVE) needs from it.
 *
 * A region is one C function over neighbouring instructions decoded under
 * one context — the program bank, the data bank, the direct page and the
 * M/X/E flags packed (snes_ctx_key).  It loads the CPU's registers into
 * locals, runs with the interpreter's own expressions, and stores
 * everything back when it leaves: on the budget's end, on a transfer it
 * cannot follow (RTS, RTL, RTI, a jump through a pointer, BRK, COP), or by
 * a call into the region that holds a known target.  The budget is the
 * interpreter's: CPU cycles left in the slice, signed.  The dispatcher
 * only enters an entry whose context is still the machine's, so a changed
 * flag or bank falls back to the interpreter instead of running the wrong
 * bytes. */
#ifndef SNES_GEN_H
#define SNES_GEN_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#if defined(__has_include)
#if __has_include("snes_config.h")
#include "snes_config.h"
#endif
#endif
#include "snes.h"

typedef int32_t (*snes_region_fn)(int32_t budget, unsigned entry);

/* the entry at (K:PC, context), or -1 (generated) */
int snes_gen_lookup(uint32_t pc24, uint64_t ctx);
/* 1 when that instruction is translated somewhere, entry or not (generated) */
int snes_gen_covers(uint32_t pc24, uint64_t ctx);
/* runs from entry `entry`, returns the budget left (generated) */
int32_t snes_gen_enter(int entry, int32_t budget);
/* master clocks the dispatcher keeps clear of the next event before entering
 * the entry's region (the worst instruction in that region, generated) */
unsigned snes_gen_margin(int entry);
/* the same upper bound for just the instruction at `entry` */
unsigned snes_gen_entry_margin(int entry);
/* 1 when the generated code checks the budget after every instruction */
extern const int snes_gen_precise;
extern const int snes_gen_portage; /* --snes-port: regions count no cycles */
/* 0: everything through the interpreter (the reference) */
extern int snes_native;
/* The instruction in progress: its fetches and the bus accesses it made.
 * An access to the I/O window goes through the interpreter's own timed
 * access, which places it at the same point of the line (the APU's ports,
 * $4212 and the H/V counters depend on it). */
extern unsigned snes_gen_fetches, snes_gen_accesses;
uint8_t snes_gen_io_read(uint32_t at);
void snes_gen_io_write(uint32_t at, uint8_t v);

/* set by a port's region, taken by snes_run */
extern int snes_port_wait_pending;
extern int snes_port_step_pending;
extern unsigned snes_port_turns;

#ifdef SNES_PORT
void snes_gen_port_wait_note(void);
#ifdef SNES_SMP_NATIVE
uint8_t snes_gen_sound_access(uint32_t at, int send, uint8_t value, uint32_t *slow);
#define snes_gen_sound_send(at, v, s) ((void)snes_gen_sound_access(at, 1, v, s))
#define SNES_SOUND_READ(at, expected) snes_gen_sound_access(at, 0, (uint8_t)(expected), &slow_)
#else
#define snes_gen_sound_send snes_gen_port_wr_s
#define SNES_SOUND_READ(at, expected) SNES_RD(at)
#endif
/* Recheck the mailbox at CPU speed. Yielding the whole window after
 * every failed poll compounds the delay over a long upload. */
#define SNES_SOUND_ACK(pc, at, wide, cmp_limit, br_limit, taken) do { \
    if (budget <= (cmp_limit)) { snes_port_step_pending = 1; pc_ = (uint16_t)(pc); goto out; } \
    machine.cpu.mdr = 0x21; SNES_FETCH_IO(pc, 3u); SNES_NOW(); \
    const uint8_t lo_ack_ = SNES_SOUND_READ(at, a_); \
    if (wide) { \
        const uint8_t hi_ack_ = SNES_SOUND_READ((at) + 1u, a_ >> 8); \
        SNES_CMP16(a_, (lo_ack_ | (hi_ack_ << 8))); \
    } else { SNES_CMP8(a_, lo_ack_); } \
    budget -= 4 + (wide); \
    if (machine.mdma_mask) { pc_ = (uint16_t)((pc) + 3); goto out; } \
    if (budget <= (br_limit)) { snes_port_step_pending = 1; pc_ = (uint16_t)((pc) + 3); goto out; } \
    machine.cpu.mdr = 0xfb; SNES_FETCH((pc) + 3, 2u); \
    budget -= (p_ & SNES_P_Z) ? 2 : (taken); \
} while (!(p_ & SNES_P_Z))
/* no cycle counting: a proven wait gives the slice back, and a turn count
 * keeps an unrecognised poll from never returning */
#define SNES_PORT_WAIT() (snes_port_wait_pending = 1, snes_port_turns = 0x10000u)
#define SNES_PORT_TURN(t_) if (!--snes_port_turns) { SNES_PORT_WAIT(); pc_ = (t_); goto out; }
static inline uint8_t snes_gen_port_rd(uint32_t at) { return snes_gen_io_read(at); }
static inline void snes_gen_port_wr(uint32_t at, uint8_t v) { snes_gen_io_write(at, v); }
static inline uint8_t snes_gen_port_rd_s(uint32_t at, uint32_t *slow) {
    machine.cpu.slow = *slow;
    const uint8_t v = snes_gen_io_read(at);
    *slow = machine.cpu.slow;
    return v;
}
static inline void snes_gen_port_wr_s(uint32_t at, uint8_t v, uint32_t *slow) {
    machine.cpu.slow = *slow;
    snes_gen_io_write(at, v);
    *slow = machine.cpu.slow;
}
/* The SMP can run between the upload counter and its payload. */
static inline void snes_gen_sound_send16(uint32_t at, uint16_t word, uint32_t *slow) {
    snes_gen_sound_send(at, (uint8_t)word, slow);
    snes_gen_sound_send(at + 1u, (uint8_t)(word >> 8), slow);
}

#endif

#ifdef SNES_GEN_IMPL
/* The generated code's state — the registers as locals, the flags and the
 * emulation bit among them (XCE moves e_, PLP the widths) — and the
 * interpreter's own expressions (snes_cpu.c) over them: the same code, so
 * a recompiled instruction is its interpreted self, cycle for cycle. */

#define SNES_LOAD() \
    uint16_t a_ = machine.cpu.a, x_ = machine.cpu.x, y_ = machine.cpu.y; \
    uint16_t s_ = machine.cpu.s, d_ = machine.cpu.d; \
    uint8_t k_ = machine.cpu.k, dbr_ = machine.cpu.dbr, p_ = machine.cpu.p, e_ = machine.cpu.e; \
    uint16_t pc_ = machine.cpu.pc; \
    uint32_t slow_ = machine.cpu.slow
#define SNES_RELOAD() do { \
    a_ = machine.cpu.a; x_ = machine.cpu.x; y_ = machine.cpu.y; \
    s_ = machine.cpu.s; d_ = machine.cpu.d; k_ = machine.cpu.k; \
    dbr_ = machine.cpu.dbr; p_ = machine.cpu.p; e_ = machine.cpu.e; \
    pc_ = machine.cpu.pc; slow_ = machine.cpu.slow; } while (0)
#define SNES_RESUMED(pc_, ctx_) (machine.cpu.pc == (pc_) && \
    machine.cpu.k == (uint8_t)((ctx_) & 0xFF) && machine.cpu.dbr == (uint8_t)((ctx_) >> 8 & 0xFF) && \
    machine.cpu.d == (uint16_t)((ctx_) >> 16 & 0xFFFF) && \
    (machine.cpu.p & SNES_P_M) == (((ctx_) >> 32 & 1) ? 0 : SNES_P_M) && \
    (machine.cpu.p & SNES_P_X) == (((ctx_) >> 32 & 2) ? 0 : SNES_P_X) && \
    machine.cpu.e == (((ctx_) >> 32 & 4) ? 1 : 0))
#define SNES_SAVE() do { \
    machine.cpu.a = a_; machine.cpu.x = x_; machine.cpu.y = y_; \
    machine.cpu.s = s_; machine.cpu.d = d_; machine.cpu.k = k_; \
    machine.cpu.dbr = dbr_; machine.cpu.p = p_; machine.cpu.e = e_; \
    machine.cpu.slow = slow_; \
} while (0)

#define SNES_NOW() (machine.cpu.slow = slow_, machine.cpu.cycles = machine.cpu.until - (uint32_t)budget)
/* an interrupt line the dispatcher has to sample before the next
 * instruction (the masked IRQ included: the dispatcher decides) */
#define SNES_LINE_UP() (machine.cpu.nmi_pending | machine.cpu.irq_line)
/* Ordinary memory in line, everything else through the bus.  WRAM (banks
 * $7E/$7F and the low mirror of $00-$3F/$80-$BF) charges what the bus does,
 * 2 master clocks over 6, with the same open-bus value and trace sink. */
static inline int snes_gen_is_wram(uint32_t at) {
    return (at & 0xFE0000u) == 0x7E0000u || !(at & 0x40E000u);
}
static inline uint32_t snes_gen_wram_index(uint32_t at) {
    return at & ((at & 0x400000u) ? 0x1FFFFu : 0x1FFFu);
}
static inline int snes_gen_is_io(uint32_t at) {
    return !(at & 0x400000u) && (at & 0xFFFFu) - 0x2000u < 0x4000u;
}
static inline uint8_t snes_gen_read(uint32_t at, uint32_t *slow) {
    if (snes_gen_is_wram(at) && !machine.sa1.active) {
        const uint8_t v = machine.wram[snes_gen_wram_index(at)];
        *slow += 2u;
        SNES_ACCESS(SNES_ROM_DATA);
        SNES_SINK(wram, at, v, 0);
        ++snes_gen_accesses;
        return machine.cpu.mdr = v;
    }
    if (snes_gen_is_io(at)) {
        machine.cpu.slow = *slow;
        const uint8_t v = snes_gen_io_read(at);
        *slow = machine.cpu.slow;
        return v;
    }
    ++snes_gen_accesses;
    *slow += snes_speed_extra(at);
    machine.cpu.slow = *slow;
    return snes_bus_read_fast(at);
}
static inline void snes_gen_write(uint32_t at, uint8_t v, uint32_t *slow) {
    if (snes_gen_is_wram(at) && !machine.sa1.active && !snes_watch_file) {
        *slow += 2u;
        machine.cpu.mdr = v;
        machine.wram[snes_gen_wram_index(at)] = v;
        SNES_SINK(wram, at, v, 1);
        ++snes_gen_accesses;
        return;
    }
    if (snes_gen_is_io(at)) {
        machine.cpu.slow = *slow;
        snes_gen_io_write(at, v);
        *slow = machine.cpu.slow;
        return;
    }
    ++snes_gen_accesses;
    *slow += snes_speed_extra(at);
    machine.cpu.slow = *slow;
    snes_bus_write(at, v);
}
#define SNES_RD(at) snes_gen_read((uint32_t)(at), &slow_)
#define SNES_WR(at, v) snes_gen_write((uint32_t)(at), (v), &slow_)
/* LDA abs/long of RDNMI: sampled at the data cycle, as the interpreter's
 * direct_read; `fetches` is the instruction's length */
static inline uint8_t snes_gen_rdnmi_s(uint32_t *slow, uint32_t at, unsigned fetches) {
    if (!machine.s9x_idle_skip && !machine.sa1.active)
        return snes_read_rdnmi_timed(fetches * 6u + 2u);
    return snes_gen_read(at, slow);
}
static inline uint16_t snes_gen_rdnmi_word_s(uint32_t *slow, uint32_t at, unsigned fetches) {
    const unsigned low = snes_gen_rdnmi_s(slow, at, fetches);
    return (uint16_t)(low | snes_gen_read((at + 1u) & 0xFFFFFFu, slow) << 8);
}
/* an instruction's start: its n bytes at `at` charged, the owed cycles
 * taken; only I/O-capable instructions publish their bus position */
/* slow_ stays below 128 before a settle: a remainder under 6 plus at most
 * eight byte accesses at 6 master clocks, then one fetch of up to 24.  The
 * table packs the quotient in bits 7:3 and the remainder in bits 2:0; the
 * fallback keeps the general case exact. */
static const uint8_t snes_div6_tab[128] = {
0,1,2,3,4,5,8,9,10,11,12,13,16,17,18,19,20,21,24,25,26,27,28,29,32,33,34,35,36,37,40,41,42,43,44,45,48,49,50,51,52,53,56,57,58,59,60,61,64,65,66,67,68,69,72,73,74,75,76,77,80,81,82,83,84,85,88,89,90,91,92,93,96,97,98,99,100,101,104,105,106,107,108,109,112,113,114,115,116,117,120,121,122,123,124,125,128,129,130,131,132,133,136,137,138,139,140,141,144,145,146,147,148,149,152,153,154,155,156,157,160,161,162,163,164,165,168,169 };
#define SNES_FETCH_AT(at, n) do { slow_ += snes_speed_extra(at) * (n); \
    if (__builtin_expect(slow_ < 128u, 1)) { const unsigned t_ = snes_div6_tab[slow_]; \
        slow_ = t_ & 7u; budget -= (int32_t)(t_ >> 3); } \
    else { const uint32_t owed_ = slow_ / 6u; slow_ -= owed_ * 6u; budget -= (int32_t)owed_; } } while (0)
#define SNES_FETCH(at, n) do { SNES_FETCH_AT(at, n); } while (0)
#define SNES_FETCH_IO(at, n) do { snes_gen_fetches = (n); snes_gen_accesses = 0; \
    SNES_FETCH_AT(at, n); } while (0)
#define SNES_SPIN(b_, e_) (__extension__({ machine.cpu.slow = slow_; \
    const int32_t spin_r_ = snes_spin(&machine.cpu, (b_), (e_)); slow_ = machine.cpu.slow; spin_r_; }))

#define SNES_MF (p_ & SNES_P_M)
#define SNES_XF (p_ & SNES_P_X)

#define SNES_OP8(i) SNES_RD((uint32_t)k_ << 16 | (uint16_t)(pc_ + (i)))
#define SNES_OP16(i) (unsigned)(SNES_OP8(i) | SNES_OP8((uint16_t)((pc_ + (i)) + 1)) << 8)

#define SNES_WRAP16(e_) ((uint32_t)(((e_) & 0xFF0000u) | (uint16_t)((e_) + 1)))
#define SNES_RDW(ea) (__extension__({ const uint32_t rdw_addr_ = (ea); \
    (unsigned)(SNES_RD(rdw_addr_) | SNES_RD(SNES_WRAP16(rdw_addr_)) << 8); }))
#define SNES_RD24(ea) (__extension__({ const uint32_t rd24_addr_ = (ea); \
    const uint8_t rd24_lo_ = SNES_RD(rd24_addr_ & 0xFFFFFFu); \
    (unsigned)(rd24_lo_ | SNES_RD((rd24_addr_ + 1) & 0xFFFFFFu) << 8); }))
#define SNES_WRW(ea, v) do { const uint32_t wrw_addr_ = (ea); SNES_WR(wrw_addr_, (uint8_t)(v)); \
    SNES_WR(SNES_WRAP16(wrw_addr_), (uint8_t)((v) >> 8)); } while (0)
#define SNES_WR24(ea, v) do { const uint32_t wr24_addr_ = (ea); SNES_WR(wr24_addr_ & 0xFFFFFFu, (uint8_t)(v)); \
    SNES_WR((wr24_addr_ + 1) & 0xFFFFFFu, (uint8_t)((v) >> 8)); } while (0)
/* the store of a word read-modify-write: high byte first */
#define SNES_RMW_WRW(ea, v) do { const uint32_t rmw_addr_ = (ea); SNES_WR(SNES_WRAP16(rmw_addr_), (uint8_t)((v) >> 8)); \
    SNES_WR(rmw_addr_, (uint8_t)(v)); } while (0)
#define SNES_RMW_WR24(ea, v) do { const uint32_t rmw_addr_ = (ea); SNES_WR((rmw_addr_ + 1) & 0xFFFFFFu, (uint8_t)((v) >> 8)); \
    SNES_WR(rmw_addr_ & 0xFFFFFFu, (uint8_t)(v)); } while (0)

#define SNES_PUSH(v_) do { SNES_WR((uint32_t)s_, (v_)); \
    s_ = e_ ? (uint16_t)(0x0100u | ((s_ - 1) & 0xFF)) : (uint16_t)(s_ - 1); } while (0)
#define SNES_POP() (__extension__({ s_ = e_ ? (uint16_t)(0x0100u | ((s_ + 1) & 0xFF)) : (uint16_t)(s_ + 1); \
    SNES_RD((uint32_t)s_); }))
#define SNES_PUSH16(w_) do { const unsigned w16_ = (w_); SNES_PUSH((uint8_t)(w16_ >> 8)); SNES_PUSH((uint8_t)w16_); } while (0)
#define SNES_POP16() (__extension__({ const unsigned lo_ = SNES_POP(); (unsigned)(lo_ | SNES_POP() << 8); }))

#define SNES_ZN8(v_) do { const uint8_t zn_v_ = (v_); \
    p_ = (uint8_t)((p_ & ~(SNES_P_Z | SNES_P_N)) | (zn_v_ ? (zn_v_ & 0x80u ? SNES_P_N : 0) : SNES_P_Z)); } while (0)
#define SNES_ZN16(v_) do { const uint16_t zn_v_ = (v_); \
    p_ = (uint8_t)((p_ & ~(SNES_P_Z | SNES_P_N)) | (zn_v_ ? (zn_v_ & 0x8000u ? SNES_P_N : 0) : SNES_P_Z)); } while (0)

/* ADC/SBC: binary, decimal (+1 cycle, the 65C816's BCD in both widths) and
 * the widths compose; the same formulas as the interpreter's */
/* the BCD add, nibble by nibble with the carry chained; the subtract with
 * the borrow chained the same way (the NMOS algorithms) */
#define SNES_ADC_DEC_BYTE(x_, y_, c_, out_, carry_) do { \
    unsigned adc_t_ = ((x_) & 0x0F) + ((y_) & 0x0F) + (c_); \
    if (adc_t_ >= 0x0A) adc_t_ = ((adc_t_ + 0x06) & 0x0F) + 0x10; \
    adc_t_ += ((x_) & 0xF0) + ((y_) & 0xF0); \
    if (adc_t_ >= 0xA0) adc_t_ += 0x60; \
    (out_) = (unsigned)(adc_t_ & 0xFF); (carry_) = (adc_t_ >> 8) & 1; \
} while (0)
#define SNES_SBC_DEC_BYTE(x_, y_, borrow_, out_, bout_) do { \
    unsigned sbc_t_ = ((x_) & 0x0F) - ((y_) & 0x0F) - (borrow_); \
    unsigned sbc_b_ = 0; \
    if (sbc_t_ & 0x10u) { sbc_b_ = 1; sbc_t_ = ((sbc_t_ - 0x06) & 0x0F) - 0x10; } \
    sbc_t_ += ((x_) & 0xF0) - ((y_) & 0xF0); \
    if (sbc_t_ & 0x100u) { sbc_b_ = 1; sbc_t_ -= 0x60; } \
    (out_) = (unsigned)(sbc_t_ & 0xFF); (bout_) = sbc_b_; \
} while (0)
#define SNES_ADC8(m_) do { const uint8_t adc_m_ = (m_); \
    if (p_ & SNES_P_D) { \
        const unsigned adc_v_ = (a_ & 0xFF) + adc_m_ + (p_ & 1); \
        unsigned adc_t_ = (a_ & 0x0F) + (adc_m_ & 0x0F) + (p_ & 1); \
        if (adc_t_ >= 0x0A) adc_t_ = ((adc_t_ + 0x06) & 0x0F) + 0x10; \
        adc_t_ += (a_ & 0xF0) + (adc_m_ & 0xF0); \
        if (adc_t_ >= 0xA0) adc_t_ += 0x60; \
        p_ = (uint8_t)((p_ & ~SNES_P_C) | (adc_t_ >> 8 ? SNES_P_C : 0) \
            | (((((a_ ^ adc_m_) & 0x80u) ^ 0x80u) & ((a_ ^ adc_v_) & 0x80u)) >> 1)); \
        a_ = (uint16_t)((a_ & 0xFF00u) | (uint8_t)adc_t_); SNES_ZN8((uint8_t)adc_t_); \
    } else { const unsigned adc_l_ = (a_ & 0xFF) + adc_m_ + (p_ & 1); \
        p_ = (uint8_t)((p_ & ~(SNES_P_Z | SNES_P_C | SNES_P_N | SNES_P_V)) \
            | (((((a_ ^ adc_m_) & 0x80u) ^ 0x80u) & ((a_ ^ adc_l_) & 0x80u)) >> 1) \
            | ((adc_l_ >> 8) & 1)); \
        a_ = (uint16_t)((a_ & 0xFF00u) | (uint8_t)adc_l_); SNES_ZN8((uint8_t)adc_l_); } } while (0)
#define SNES_SBC8(m_) do { const uint8_t sbc_m_ = (m_); \
    if (p_ & SNES_P_D) { \
        uint8_t sbc_lo_ = (uint8_t)((a_ & 0xF) - (sbc_m_ & 0xF) - ((p_ & 1) ^ 1)); \
        uint8_t sbc_hi_ = (uint8_t)((a_ >> 4) - (sbc_m_ >> 4) - ((sbc_lo_ >> 4) & 1)); \
        uint8_t sbc_res_ = (uint8_t)((sbc_hi_ << 4) | (sbc_lo_ & 0xF)); \
        /* V is the binary subtraction's, in decimal mode too */ \
        const unsigned sbc_v_ = (a_ & 0xFF) - sbc_m_ - ((p_ & 1) ^ 1); \
        p_ = (uint8_t)((p_ & ~(SNES_P_Z | SNES_P_N | SNES_P_C | SNES_P_V)) \
            | (((a_ ^ sbc_v_) & (a_ ^ sbc_m_) & 0x80u) >> 1)); \
        if (sbc_lo_ & 0x10u) sbc_res_ -= 0x06; \
        if (sbc_hi_ & 0x10u) sbc_res_ -= 0x60; \
        a_ = (uint16_t)((a_ & 0xFF00u) | sbc_res_); \
        p_ |= (uint8_t)(((sbc_hi_ >> 4) & 1) ^ 1); SNES_ZN8(sbc_res_); \
    } else { const unsigned sbc_l_ = (a_ & 0xFF) - sbc_m_ - ((p_ & 1) ^ 1); \
        p_ = (uint8_t)((p_ & ~(SNES_P_Z | SNES_P_C | SNES_P_N | SNES_P_V)) \
            | ((((a_ ^ sbc_l_) & (a_ ^ sbc_m_) & 0x80u)) >> 1) \
            | ((((sbc_l_ >> 8) & 1) ^ 1))); \
        a_ = (uint16_t)((a_ & 0xFF00u) | (uint8_t)sbc_l_); SNES_ZN8((uint8_t)sbc_l_); } } while (0)
#define SNES_ADC16(m_) do { const unsigned adc_m_ = (m_); \
    const unsigned adc_l_ = a_ + adc_m_ + (p_ & 1); \
    unsigned adc_r_ = adc_l_, adc_c_ = (unsigned)((adc_l_ >> 16) & 1); \
    if (p_ & SNES_P_D) { unsigned adc_lo_, adc_hi_; \
        SNES_ADC_DEC_BYTE(a_ & 0xFF, adc_m_ & 0xFF, p_ & 1, adc_lo_, adc_c_); \
        SNES_ADC_DEC_BYTE(a_ >> 8, adc_m_ >> 8, adc_c_, adc_hi_, adc_c_); \
        adc_r_ = (adc_hi_ << 8) | adc_lo_; \
    } \
    p_ = (uint8_t)((p_ & ~(SNES_P_Z | SNES_P_C | SNES_P_N | SNES_P_V)) \
        | (((((a_ ^ adc_m_) & 0x8000u) ^ 0x8000u) & ((a_ ^ adc_l_) & 0x8000u)) >> 9) \
        | (p_ & SNES_P_D ? (uint8_t)(adc_c_ ? SNES_P_C : 0) : (uint8_t)((adc_l_ >> 16) & 1))); \
    a_ = (uint16_t)adc_r_; SNES_ZN16(a_); } while (0)
#define SNES_SBC16(m_) do { const unsigned sbc_m_ = (m_); \
    const unsigned sbc_l_ = a_ - sbc_m_ - ((p_ & 1) ^ 1); \
    unsigned sbc_r_ = sbc_l_, sbc_nb_ = (unsigned)((((sbc_l_ >> 16) & 1) ^ 1)); \
    if (p_ & SNES_P_D) { unsigned sbc_lo_, sbc_hi_, sbc_b_ = (p_ & 1) ^ 1; \
        SNES_SBC_DEC_BYTE(a_ & 0xFF, sbc_m_ & 0xFF, sbc_b_, sbc_lo_, sbc_b_); \
        SNES_SBC_DEC_BYTE(a_ >> 8, sbc_m_ >> 8, sbc_b_, sbc_hi_, sbc_b_); \
        sbc_r_ = (sbc_hi_ << 8) | sbc_lo_; sbc_nb_ = sbc_b_ ^ 1; \
    } \
    p_ = (uint8_t)((p_ & ~(SNES_P_Z | SNES_P_C | SNES_P_N | SNES_P_V)) \
        | ((((a_ ^ sbc_l_) & (a_ ^ sbc_m_) & 0x8000u)) >> 9) \
        | (sbc_nb_ ? SNES_P_C : 0)); \
    a_ = (uint16_t)sbc_r_; SNES_ZN16(a_); } while (0)
#define SNES_CMP8(r_, m_) do { const unsigned t_ = ((r_) & 0xFF) - ((m_) & 0xFF); SNES_ZN8((uint8_t)t_); \
    p_ = (uint8_t)((p_ & ~SNES_P_C) | (((t_ >> 8) & 1) ^ 1)); } while (0)
#define SNES_CMP16(r_, m_) do { const unsigned t_ = (r_) - (m_); SNES_ZN16((uint16_t)t_); \
    p_ = (uint8_t)((p_ & ~SNES_P_C) | (((t_ >> 16) & 1) ^ 1)); } while (0)
#define SNES_BIT(m_, w_) do { const unsigned bit_m_ = (m_); \
    p_ = (uint8_t)((p_ & ~(SNES_P_Z | SNES_P_V | SNES_P_N)) \
        | ((a_ & bit_m_) ? 0 : SNES_P_Z) \
        | (w_ ? ((bit_m_ >> 8) & 0xC0u) : ((bit_m_ & 0x80u) ? SNES_P_N : 0) | ((bit_m_ & 0x40u) ? SNES_P_V : 0))); \
    } while (0)

#define SNES_ASL8(m_) (__extension__({ unsigned r_ = (m_) & 0xFF; p_ = (uint8_t)((p_ & ~SNES_P_C) | (r_ >> 7)); \
    (uint8_t)(r_ << 1); }))
#define SNES_LSR8(m_) (__extension__({ unsigned r_ = (m_) & 0xFF; p_ = (uint8_t)((p_ & ~SNES_P_C) | (r_ & 1)); \
    (uint8_t)(r_ >> 1); }))
#define SNES_ROL8(m_) (__extension__({ const unsigned c_ = p_ & SNES_P_C; unsigned r_ = (m_) & 0xFF; \
    p_ = (uint8_t)((p_ & ~SNES_P_C) | (r_ >> 7)); (uint8_t)((r_ << 1) | c_); }))
#define SNES_ROR8(m_) (__extension__({ const unsigned c_ = p_ & SNES_P_C; unsigned r_ = (m_) & 0xFF; \
    p_ = (uint8_t)((p_ & ~SNES_P_C) | (r_ & 1)); (uint8_t)((r_ >> 1) | (c_ ? 0x80 : 0)); }))
#define SNES_ASL16(m_) (__extension__({ unsigned r_ = (m_) & 0xFFFF; p_ = (uint8_t)((p_ & ~SNES_P_C) | (r_ >> 15)); \
    (uint16_t)(r_ << 1); }))
#define SNES_LSR16(m_) (__extension__({ unsigned r_ = (m_) & 0xFFFF; p_ = (uint8_t)((p_ & ~SNES_P_C) | (r_ & 1)); \
    (uint16_t)(r_ >> 1); }))
#define SNES_ROL16(m_) (__extension__({ const unsigned c_ = p_ & SNES_P_C; unsigned r_ = (m_) & 0xFFFF; \
    p_ = (uint8_t)((p_ & ~SNES_P_C) | (r_ >> 15)); (uint16_t)((r_ << 1) | c_); }))
#define SNES_ROR16(m_) (__extension__({ const unsigned c_ = p_ & SNES_P_C; unsigned r_ = (m_) & 0xFFFF; \
    p_ = (uint8_t)((p_ & ~SNES_P_C) | (r_ & 1)); (uint16_t)((r_ >> 1) | (c_ ? 0x8000 : 0)); }))

/* register writes with the widths applied (the interpreter's WR_A/WR_X) */
#define SNES_WR_A8(v_) do { a_ = (uint16_t)((a_ & 0xFF00u) | (uint8_t)(v_)); SNES_ZN8((uint8_t)a_); } while (0)
#define SNES_WR_A16(v_) do { a_ = (uint16_t)(v_); SNES_ZN16(a_); } while (0)
#define SNES_WR_X(v_) do { x_ = SNES_XF ? (uint16_t)((v_) & 0xFF) : (uint16_t)(v_); \
    if (SNES_XF) SNES_ZN8((uint8_t)x_); else SNES_ZN16(x_); } while (0)
#define SNES_WR_Y(v_) do { y_ = SNES_XF ? (uint16_t)((v_) & 0xFF) : (uint16_t)(v_); \
    if (SNES_XF) SNES_ZN8((uint8_t)y_); else SNES_ZN16(y_); } while (0)
#endif /* SNES_GEN_IMPL */

#ifdef __cplusplus
}
#endif
#endif
