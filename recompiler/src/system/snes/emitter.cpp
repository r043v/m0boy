/* 65C816 -> C for the SNES runtime.
 *
 * After the PCE emitter's plan (regions, dispatcher, interpreter fallback),
 * with the 65C816's own banked world folded in: an instruction instance is
 * a 24-bit address (K:PC) under one context — the data bank, the direct
 * page and the M/X/E flags packed with K (snes_ctx_key's layout, K lowest).
 * The walk starts at the reset vector under the reset context (K and DBR
 * at $00, the direct page at $0000, the emulation mode with its 8-bit
 * widths) and follows what it can prove: SEP/REP with known flags, XCE
 * with a known carry (CLC/SEC before it), LDA #imm (16 bits only) then
 * TCD, JML/JSL/JMP [abs] to their operand banks.  PLB, PLD, a TCD with an
 * unknown A, an XCE with an unknown carry and a PLP outside the emulation
 * mode end their run — the path falls back to the interpreter, and the
 * dispatcher only enters an entry whose context still matches the
 * machine's.
 *
 * Every exit returns to the dispatcher (Thumb-1 GCC never tail-calls): a
 * known target leaves its entry as a hint the lookup checks first; RTS,
 * RTL, RTI, BRK, COP and the jumps through pointers leave K:PC to be
 * looked up.  BRK and COP push and jump inside the region (their vectors
 * come from the context's emulation bit), WAI and STP spend the rest of
 * the slice — the same bytes the interpreter would run.
 *
 * The semantics are the interpreter's (snes_cpu.c), cycle for cycle: the
 * same base counts and the same penalties — the direct page's low byte
 * and the widths are context constants, the page crossings of the indexed
 * reads stay runtime conditions on X and Y.  Precise mode checks the
 * budget after every instruction and leaves the region after any that may
 * touch the I/O window, so the dispatcher samples the interrupt lines
 * where the interpreter does; the fast mode checks only at labels and at
 * most every `check_cycles` cycles. */
#include "m0boy/cpu/regions.h"
#include "m0boy/snes_emitter.h"
#include "m0boy/call.h"
#include <cstdio>
#include <algorithm>
#include <cstdio>
#include <deque>
#include <map>
#include <optional>
#include "m0boy/pattern_loop.h"
#include <sstream>

namespace m0boy::snes {
namespace {

enum class Mode {
    imp, imm, dp, dpx, dpy, ind, indx, indy, indlp, indlpy,
    abs, absx, absy, long_, longx, longy, sr, sry, rel, rell, block,
};

enum class Op {
    none, ora, and_, eor, adc, sbc, cmp, cpx, cpy, lda, sta, ldx, ldy, stx, sty, stz,
    bit, asl, lsr, rol, ror, inc, dec, ina, dea, inx, dex, iny, dey, tsb, trb,
    mvn, mvp, jmp, jml, jsr, jsl, rts, rtl, rti, brk, cop,
    pha, php, phx, phy, phb, phd, phk, pla, plp, plx, ply, plb, pld, pea, pei, per,
    clc, sec, cli, sei, clv, cld, sed, sep, rep, xce, xba, nop, wdm, wai, stp,
    tax, tay, txa, tya, tsx, txs, tcd, tdc, tcs, tsc, txy, tyx,
};

enum class Shape {
    none, load, store, logic, arith, cmp, bit, shift, incdec, tsbtrb,
    imp, flag, sep, rep, xce, xba, stack, block, flow, wai, stp,
};

/* the cycle penalties the context knows: +1 when the accumulator or the
 * index registers are 16-bit, +1 when the direct page's low byte is not 0;
 * the page crossings of the indexed reads are runtime conditions (X and Y
 * live), emitted as such */
enum { P_M = 1, P_X = 2, P_DP = 4, P_CROSS_X = 8, P_CROSS_Y = 16 };

struct OpInfo {
    Op op = Op::none;
    Shape shape = Shape::none;
    Mode mode = Mode::imp;
    uint8_t base = 0;
    uint8_t len = 1;
    uint8_t pen = 0;
    bool keeps_a = false; /* CMP, BIT, the X/Y and flag work: A provably unchanged */
};

const std::vector<OpInfo>& table() {
    static std::vector<OpInfo> t = [] {
        std::vector<OpInfo> v(256);
        auto set = [&](unsigned code, Op op, Shape shape, Mode mode, unsigned base, unsigned len,
                       unsigned pen = 0, bool keeps_a = false) {
            v[code] = { op, shape, mode, uint8_t(base), uint8_t(len), uint8_t(pen), keeps_a };
        };
        /* the A operand's thirteen forms: imm dp dpx abs absx absy ind indx
         * indy indlp indlpy sr sriy */
        auto group = [&](Op op, Shape shape, const unsigned c[13], unsigned dp_base,
                         unsigned abs_base, bool keeps_a = false) {
            set(c[0], op, shape, Mode::imm, 2, 2, P_M, keeps_a);
            set(c[1], op, shape, Mode::dp, dp_base - 1, 2, P_M | P_DP, keeps_a);
            set(c[2], op, shape, Mode::dpx, dp_base, 2, P_M | P_DP, keeps_a);
            set(c[3], op, shape, Mode::abs, abs_base, 3, P_M, keeps_a);
            set(c[4], op, shape, Mode::absx, abs_base, 3, P_M | P_CROSS_X, keeps_a);
            set(c[5], op, shape, Mode::absy, abs_base, 3, P_M | P_CROSS_Y, keeps_a);
            set(c[6], op, shape, Mode::ind, 5, 2, P_M | P_DP, keeps_a);
            set(c[7], op, shape, Mode::indx, 6, 2, P_M | P_DP, keeps_a);
            set(c[8], op, shape, Mode::indy, 5, 2, P_M | P_DP | P_CROSS_Y, keeps_a);
            set(c[9], op, shape, Mode::indlp, 6, 2, P_M | P_DP, keeps_a);
            set(c[10], op, shape, Mode::indlpy, 6, 2, P_M | P_DP, keeps_a);
            set(c[11], op, shape, Mode::sr, 4, 2, P_M, keeps_a);
            set(c[12], op, shape, Mode::sry, 7, 2, P_M, keeps_a);
        };
        const unsigned ora[13] = { 0x09, 0x05, 0x15, 0x0D, 0x1D, 0x19, 0x12, 0x01, 0x11, 0x07, 0x17, 0x03, 0x13 };
        const unsigned and_[13] = { 0x29, 0x25, 0x35, 0x2D, 0x3D, 0x39, 0x32, 0x21, 0x31, 0x27, 0x37, 0x23, 0x33 };
        const unsigned eor[13] = { 0x49, 0x45, 0x55, 0x4D, 0x5D, 0x59, 0x52, 0x41, 0x51, 0x47, 0x57, 0x43, 0x53 };
        const unsigned adc[13] = { 0x69, 0x65, 0x75, 0x6D, 0x7D, 0x79, 0x72, 0x61, 0x71, 0x67, 0x77, 0x63, 0x73 };
        const unsigned sbc[13] = { 0xE9, 0xE5, 0xF5, 0xED, 0xFD, 0xF9, 0xF2, 0xE1, 0xF1, 0xE7, 0xF7, 0xE3, 0xF3 };
        const unsigned cmp_[13] = { 0xC9, 0xC5, 0xD5, 0xCD, 0xDD, 0xD9, 0xD2, 0xC1, 0xD1, 0xC7, 0xD7, 0xC3, 0xD3 };
        const unsigned lda[13] = { 0xA9, 0xA5, 0xB5, 0xAD, 0xBD, 0xB9, 0xB2, 0xA1, 0xB1, 0xA7, 0xB7, 0xA3, 0xB3 };
        const unsigned sta[12] = { 0, 0x85, 0x95, 0x8D, 0x9D, 0x99, 0x92, 0x81, 0x91, 0x87, 0x97, 0x83 };
        const unsigned sta_sry = 0x93;
        group(Op::ora, Shape::logic, ora, 4, 4);
        group(Op::and_, Shape::logic, and_, 4, 4);
        group(Op::eor, Shape::logic, eor, 4, 4);
        group(Op::adc, Shape::arith, adc, 4, 4);
        group(Op::sbc, Shape::arith, sbc, 4, 4);
        group(Op::cmp, Shape::cmp, cmp_, 4, 4, true);
        group(Op::lda, Shape::load, lda, 4, 4);
        /* the long forms: the operand is the 24-bit address itself, no page
         * crossing to pay (the interpreter counts 5 + width only) */
        set(0x0F, Op::ora, Shape::logic, Mode::long_, 5, 4, P_M);
        set(0x1F, Op::ora, Shape::logic, Mode::longx, 5, 4, P_M);
        set(0x2F, Op::and_, Shape::logic, Mode::long_, 5, 4, P_M);
        set(0x3F, Op::and_, Shape::logic, Mode::longx, 5, 4, P_M);
        set(0x4F, Op::eor, Shape::logic, Mode::long_, 5, 4, P_M);
        set(0x5F, Op::eor, Shape::logic, Mode::longx, 5, 4, P_M);
        set(0x6F, Op::adc, Shape::arith, Mode::long_, 5, 4, P_M);
        set(0x7F, Op::adc, Shape::arith, Mode::longx, 5, 4, P_M);
        set(0x8F, Op::sta, Shape::store, Mode::long_, 5, 4, P_M);
        set(0x9F, Op::sta, Shape::store, Mode::longx, 5, 4, P_M);
        set(0xAF, Op::lda, Shape::load, Mode::long_, 5, 4, P_M);
        set(0xBF, Op::lda, Shape::load, Mode::longx, 5, 4, P_M);
        set(0xCF, Op::cmp, Shape::cmp, Mode::long_, 5, 4, P_M, true);
        set(0xDF, Op::cmp, Shape::cmp, Mode::longx, 5, 4, P_M, true);
        set(0xEF, Op::sbc, Shape::arith, Mode::long_, 5, 4, P_M);
        set(0xFF, Op::sbc, Shape::arith, Mode::longx, 5, 4, P_M);
        /* the stores pay no page-cross penalty; (sr,S),Y closes the set */
        set(sta[1], Op::sta, Shape::store, Mode::dp, 3, 2, P_M | P_DP);
        set(sta[2], Op::sta, Shape::store, Mode::dpx, 4, 2, P_M | P_DP);
        set(sta[3], Op::sta, Shape::store, Mode::abs, 4, 3, P_M);
        set(sta[4], Op::sta, Shape::store, Mode::absx, 5, 3, P_M);
        set(sta[5], Op::sta, Shape::store, Mode::absy, 5, 3, P_M);
        set(sta[6], Op::sta, Shape::store, Mode::ind, 5, 2, P_M | P_DP);
        set(sta[7], Op::sta, Shape::store, Mode::indx, 6, 2, P_M | P_DP);
        set(sta[8], Op::sta, Shape::store, Mode::indy, 6, 2, P_M | P_DP);
        set(sta[9], Op::sta, Shape::store, Mode::indlp, 6, 2, P_M | P_DP);
        set(sta[10], Op::sta, Shape::store, Mode::indlpy, 6, 2, P_M | P_DP);
        set(sta[11], Op::sta, Shape::store, Mode::sr, 4, 2, P_M);
        set(sta_sry, Op::sta, Shape::store, Mode::sry, 7, 2, P_M);
        set(0xA2, Op::ldx, Shape::load, Mode::imm, 2, 2, P_X, true);
        set(0xA6, Op::ldx, Shape::load, Mode::dp, 3, 2, P_X | P_DP, true);
        set(0xB6, Op::ldx, Shape::load, Mode::dpy, 4, 2, P_X | P_DP, true);
        set(0xAE, Op::ldx, Shape::load, Mode::abs, 4, 3, P_X, true);
        set(0xBE, Op::ldx, Shape::load, Mode::absy, 4, 3, P_X | P_CROSS_Y, true);
        set(0xA0, Op::ldy, Shape::load, Mode::imm, 2, 2, P_X, true);
        set(0xA4, Op::ldy, Shape::load, Mode::dp, 3, 2, P_X | P_DP, true);
        set(0xB4, Op::ldy, Shape::load, Mode::dpx, 4, 2, P_X | P_DP, true);
        set(0xAC, Op::ldy, Shape::load, Mode::abs, 4, 3, P_X, true);
        set(0xBC, Op::ldy, Shape::load, Mode::absx, 4, 3, P_X | P_CROSS_X, true);
        set(0x86, Op::stx, Shape::store, Mode::dp, 3, 2, P_X | P_DP);
        set(0x96, Op::stx, Shape::store, Mode::dpy, 4, 2, P_X | P_DP);
        set(0x8E, Op::stx, Shape::store, Mode::abs, 4, 3, P_X);
        set(0x84, Op::sty, Shape::store, Mode::dp, 3, 2, P_X | P_DP);
        set(0x94, Op::sty, Shape::store, Mode::dpx, 4, 2, P_X | P_DP);
        set(0x8C, Op::sty, Shape::store, Mode::abs, 4, 3, P_X);
        set(0xE0, Op::cpx, Shape::cmp, Mode::imm, 2, 2, P_X, true);
        set(0xE4, Op::cpx, Shape::cmp, Mode::dp, 3, 2, P_X | P_DP, true);
        set(0xEC, Op::cpx, Shape::cmp, Mode::abs, 4, 3, P_X, true);
        set(0xC0, Op::cpy, Shape::cmp, Mode::imm, 2, 2, P_X, true);
        set(0xC4, Op::cpy, Shape::cmp, Mode::dp, 3, 2, P_X | P_DP, true);
        set(0xCC, Op::cpy, Shape::cmp, Mode::abs, 4, 3, P_X, true);
        set(0x64, Op::stz, Shape::store, Mode::dp, 3, 2, P_M | P_DP);
        set(0x74, Op::stz, Shape::store, Mode::dpx, 4, 2, P_M | P_DP);
        set(0x9C, Op::stz, Shape::store, Mode::abs, 4, 3, P_M);
        set(0x9E, Op::stz, Shape::store, Mode::absx, 5, 3, P_M);
        set(0x89, Op::bit, Shape::bit, Mode::imm, 2, 2, P_M, true);
        set(0x24, Op::bit, Shape::bit, Mode::dp, 3, 2, P_M | P_DP, true);
        set(0x34, Op::bit, Shape::bit, Mode::dpx, 4, 2, P_M | P_DP, true);
        set(0x2C, Op::bit, Shape::bit, Mode::abs, 4, 3, P_M, true);
        set(0x3C, Op::bit, Shape::bit, Mode::absx, 4, 3, P_M | P_CROSS_X, true);
        auto shift = [&](Op op, unsigned acc, unsigned dp, unsigned dpx, unsigned ab, unsigned abx) {
            if (acc) set(acc, op, Shape::shift, Mode::imp, 2, 1, P_M);
            set(dp, op, Shape::shift, Mode::dp, 5, 2, P_M | P_DP);
            set(dpx, op, Shape::shift, Mode::dpx, 6, 2, P_M | P_DP);
            set(ab, op, Shape::shift, Mode::abs, 6, 3, P_M);
            set(abx, op, Shape::shift, Mode::absx, 7, 3, P_M);
        };
        shift(Op::asl, 0x0A, 0x06, 0x16, 0x0E, 0x1E);
        shift(Op::lsr, 0x4A, 0x46, 0x56, 0x4E, 0x5E);
        shift(Op::rol, 0x2A, 0x26, 0x36, 0x2E, 0x3E);
        shift(Op::ror, 0x6A, 0x66, 0x76, 0x6E, 0x7E);
        auto rmw = [&](Op op, unsigned dp, unsigned dpx, unsigned ab, unsigned abx) {
            set(dp, op, Shape::incdec, Mode::dp, 5, 2, P_M | P_DP);
            set(dpx, op, Shape::incdec, Mode::dpx, 6, 2, P_M | P_DP);
            set(ab, op, Shape::incdec, Mode::abs, 6, 3, P_M);
            set(abx, op, Shape::incdec, Mode::absx, 7, 3, P_M);
        };
        rmw(Op::inc, 0xE6, 0xF6, 0xEE, 0xFE);
        rmw(Op::dec, 0xC6, 0xD6, 0xCE, 0xDE);
        set(0x1A, Op::ina, Shape::imp, Mode::imp, 2, 1, P_M);
        set(0x3A, Op::dea, Shape::imp, Mode::imp, 2, 1, P_M);
        for (auto [code, op] : std::initializer_list<std::pair<unsigned, Op>>{
                 {0xE8, Op::inx}, {0xC8, Op::iny}, {0xCA, Op::dex}, {0x88, Op::dey}})
            set(code, op, Shape::imp, Mode::imp, 2, 1, 0, true);
        set(0x04, Op::tsb, Shape::tsbtrb, Mode::dp, 5, 2, P_M | P_DP, true);
        set(0x0C, Op::tsb, Shape::tsbtrb, Mode::abs, 6, 3, P_M, true);
        set(0x14, Op::trb, Shape::tsbtrb, Mode::dp, 5, 2, P_M | P_DP, true);
        set(0x1C, Op::trb, Shape::tsbtrb, Mode::abs, 6, 3, P_M, true);
        for (auto [code, op] : std::initializer_list<std::pair<unsigned, Op>>{
                 {0x54, Op::mvn}, {0x44, Op::mvp}})
            set(code, op, Shape::block, Mode::block, 0, 3, 0, true);
        set(0x4C, Op::jmp, Shape::flow, Mode::abs, 3, 3, 0, true);
        set(0x6C, Op::jmp, Shape::flow, Mode::ind, 5, 3, 0, true);
        set(0x7C, Op::jmp, Shape::flow, Mode::absx, 6, 3, 0, true);
        set(0xDC, Op::jmp, Shape::flow, Mode::indlp, 6, 3, 0, true);
        set(0x5C, Op::jml, Shape::flow, Mode::long_, 4, 4, 0, true);
        set(0x20, Op::jsr, Shape::flow, Mode::abs, 6, 3, 0, true);
        set(0xFC, Op::jsr, Shape::flow, Mode::absx, 8, 3, 0, true);
        set(0x22, Op::jsl, Shape::flow, Mode::long_, 8, 4, 0, true);
        set(0x60, Op::rts, Shape::flow, Mode::imp, 6, 1, 0, true);
        set(0x6B, Op::rtl, Shape::flow, Mode::imp, 6, 1, 0, true);
        set(0x40, Op::rti, Shape::flow, Mode::imp, 0, 1, 0, true);
        set(0x00, Op::brk, Shape::flow, Mode::imp, 0, 2, 0, true);
        set(0x02, Op::cop, Shape::flow, Mode::imp, 0, 2, 0, true);
        for (auto [code, base] : std::initializer_list<std::pair<unsigned, unsigned>>{
                 {0x80, 2}, {0x10, 2}, {0x30, 2}, {0x50, 2}, {0x70, 2},
                 {0x90, 2}, {0xB0, 2}, {0xD0, 2}, {0xF0, 2}})
            set(code, Op::jmp, Shape::flow, Mode::rel, base, 2, 0, true);
        set(0x82, Op::jmp, Shape::flow, Mode::rell, 4, 3, 0, true);
        set(0x48, Op::pha, Shape::stack, Mode::imp, 3, 1, P_M, true);
        set(0x08, Op::php, Shape::stack, Mode::imp, 3, 1, 0, true);
        set(0xDA, Op::phx, Shape::stack, Mode::imp, 3, 1, P_X, true);
        set(0x5A, Op::phy, Shape::stack, Mode::imp, 3, 1, P_X, true);
        set(0x8B, Op::phb, Shape::stack, Mode::imp, 3, 1, 0, true);
        set(0x0B, Op::phd, Shape::stack, Mode::imp, 4, 1, 0, true);
        set(0x4B, Op::phk, Shape::stack, Mode::imp, 3, 1, 0, true);
        set(0x68, Op::pla, Shape::stack, Mode::imp, 4, 1, P_M);
        set(0x28, Op::plp, Shape::stack, Mode::imp, 4, 1, 0, true);
        set(0xFA, Op::plx, Shape::stack, Mode::imp, 4, 1, P_X);
        set(0x7A, Op::ply, Shape::stack, Mode::imp, 4, 1, P_X);
        set(0xAB, Op::plb, Shape::stack, Mode::imp, 4, 1, 0);
        set(0x2B, Op::pld, Shape::stack, Mode::imp, 5, 1, 0);
        set(0xF4, Op::pea, Shape::stack, Mode::abs, 5, 3, 0, true);
        set(0xD4, Op::pei, Shape::stack, Mode::dp, 6, 2, P_DP, true);
        set(0x62, Op::per, Shape::stack, Mode::rell, 6, 3, 0, true);
        for (auto [code, op] : std::initializer_list<std::pair<unsigned, Op>>{
                 {0x18, Op::clc}, {0x38, Op::sec}, {0x58, Op::cli}, {0x78, Op::sei},
                 {0xB8, Op::clv}, {0xD8, Op::cld}, {0xF8, Op::sed}, {0xEA, Op::nop}})
            set(code, op, Shape::flag, Mode::imp, 2, 1, 0, true);
        set(0xC2, Op::rep, Shape::sep, Mode::imm, 3, 2, 0, true);
        set(0xE2, Op::sep, Shape::sep, Mode::imm, 3, 2, 0, true);
        set(0xFB, Op::xce, Shape::xce, Mode::imp, 2, 1, 0, true);
        set(0xEB, Op::xba, Shape::xba, Mode::imp, 3, 1, 0);
        set(0x42, Op::wdm, Shape::imp, Mode::imp, 2, 2, 0, true);
        set(0xCB, Op::wai, Shape::wai, Mode::imp, 3, 1, 0, true);
        set(0xDB, Op::stp, Shape::stp, Mode::imp, 3, 1, 0, true);
        for (auto [code, op] : std::initializer_list<std::pair<unsigned, Op>>{
                 {0xAA, Op::tax}, {0xA8, Op::tay}, {0xBA, Op::tsx}, {0x9A, Op::txs},
                 {0x5B, Op::tcd}, {0x7B, Op::tdc}, {0x1B, Op::tcs}, {0x3B, Op::tsc},
                 {0x9B, Op::txy}, {0xBB, Op::tyx}})
            set(code, op, Shape::imp, Mode::imp, 2, 1, 0, true);
        set(0x8A, Op::txa, Shape::imp, Mode::imp, 2, 1, 0);
        set(0x98, Op::tya, Shape::imp, Mode::imp, 2, 1, 0);
        return v;
    }();
    return t;
}

bool is_branch(Op op, Mode m) { return op == Op::jmp && m == Mode::rel; }

std::string hex(unsigned v, int digits = 4) {
    char b[16];
    snprintf(b, sizeof b, "0x%0*X", digits, v);
    return b;
}
std::string hex24(uint32_t v) { return hex(v, 6); }
std::string hex64(uint64_t v) {
    char b[32];
    snprintf(b, sizeof b, "0x%010llXULL", (unsigned long long)v);
    return b;
}

/* one instruction instance: a 24-bit address under one context */
struct Key {
    uint32_t pc;
    uint64_t ctx;
    bool operator<(const Key& o) const { return pc != o.pc ? pc < o.pc : ctx < o.ctx; }
};

struct Ins {
    uint32_t addr = 0;
    uint64_t ctx = 0;
    uint8_t code = 0;
    uint8_t o[3] = {0};
    OpInfo info;
    unsigned len = 1;
    uint32_t next = 0;
    uint32_t target = 0;   /* branch, JMP/JML/JSR/JSL's operand, BRL, PER */
    bool has_target = false;
    bool falls = true;
    bool breaks = false;   /* the walk could not prove what follows runs under */
    uint64_t follow_ctx = 0; /* the context what follows runs under (the walk's
        nctx, the instance's own on a break) */
    uint32_t hits = 0;
    bool dynamic = false;
    bool tracked_a = false; /* the walk knew A here: a TCD's page is provable */
    bool tracked_c = false; /* the walk knew the carry: an XCE is provable */
    bool label = false;
    int region = -1;
    unsigned local = 0;
    unsigned global = 0;
};

/* the walk's register knowledge: the accumulator (16 bits, immediates
 * only), the carry (CLC/SEC and the SEP/REP bits), the rest lives in the
 * context's own bytes */
struct Seed {
    uint32_t pc;
    uint64_t ctx;
    bool a_known;
    uint16_t a_val;
    bool c_known;
    uint8_t c_val;
};

/* the context's bytes: K, DBR, D lo, D hi, then M (bit 0), X (bit 1),
 * E (bit 2) */
constexpr unsigned ctx_k(uint64_t c) { return unsigned(c & 0xFF); }
constexpr unsigned ctx_dbr(uint64_t c) { return unsigned((c >> 8) & 0xFF); }
constexpr unsigned ctx_d(uint64_t c) { return unsigned((c >> 16) & 0xFFFF); }
constexpr bool ctx_m(uint64_t c) { return c & (1ULL << 32); }
constexpr bool ctx_x(uint64_t c) { return c & (2ULL << 32); }
constexpr bool ctx_e(uint64_t c) { return c & (4ULL << 32); }
constexpr uint64_t ctx_with_k(uint64_t c, unsigned k) { return (c & ~0xFFULL) | k; }
constexpr uint64_t ctx_with_d(uint64_t c, unsigned d) {
    return (c & ~(0xFFFFULL << 16)) | (uint64_t)(d & 0xFFFF) << 16;
}

class Emitter {
public:
    Emitter(const std::vector<uint8_t>& rom, const EmitOptions& o) : rom_(rom), opt_(o) {}
    std::string run(const std::vector<CoverageEntry>& coverage, EmitStats& stats);

private:
    const std::vector<uint8_t>& rom_;
    EmitOptions opt_;
    std::map<Key, Ins> ins_;
    std::vector<std::vector<Key>> regions_;
    std::vector<unsigned> region_margin_;

    /* the cartridge's window: the same decode as the runtime's bus, a
     * byte only where the file backs the address */
    static uint32_t rom_mirror(uint32_t at, uint32_t size) {
        uint32_t base = 0, mask = 1u << 23;
        if (!size) return 0;
        while (at >= size) {
            while (!(at & mask)) mask >>= 1;
            at -= mask;
            if (size > mask) { size -= mask; base += mask; }
            mask >>= 1;
        }
        return base + at;
    }
    std::optional<uint32_t> rom_offset(uint32_t at) const {
        const unsigned bank = at >> 16, off = at & 0xFFFF;
        if (bank == 0x7E || bank == 0x7F) return std::nullopt;
        if (off < 0x2000) return std::nullopt;                    /* the WRAM mirror */
        if (off < 0x8000) return std::nullopt;                    /* I/O and SRAM */
        if ((bank >= 0x40 && bank <= 0x7D) || bank >= 0xC0) {
            /* a coprocessor may map these banks its own way */
            if (!opt_.hirom && !opt_.exhirom && (opt_.superfx || opt_.sa1 || opt_.sdd1 || opt_.mapper))
                return std::nullopt;
        }
        uint32_t fo;
        if (opt_.exhirom)
            fo = bank >= 0x80 ? (uint32_t)(bank & 0x3F) * 0x10000u + off
                              : 0x400000u + (uint32_t)(bank & 0x3F) * 0x10000u + off;
        else if (opt_.hirom)
            fo = (uint32_t)(bank & 0x3F) * 0x10000u + off;
        else {
            /* as the runtime's snes_lorom_offset: A23 unconnected, upper banks mirrored */
            fo = (uint32_t)(bank & 0x7F) * 0x8000u + (off & 0x7FFFu);
            if ((bank & 0x40) && fo >= rom_.size()) fo = rom_mirror(fo, (uint32_t)rom_.size());
        }
        if (fo >= rom_.size()) return std::nullopt;
        return fo;
    }
    std::optional<uint8_t> rom_at(uint32_t at) const {
        const auto fo = rom_offset(at);
        if (!fo) return std::nullopt;
        return rom_[*fo];
    }
    std::optional<uint32_t> rom_word(uint32_t at) const {
        const auto lo = rom_at(at);
        const auto hi = rom_at(at + 1);
        if (!lo || !hi) return std::nullopt;
        return uint32_t(*lo | *hi << 8);
    }

    bool decode(uint32_t at, uint64_t ctx, Ins& in) const;
    void select(const std::vector<CoverageEntry>& coverage, EmitStats& stats);
    void plan();
    void emit_region(std::ostream& o, int r);
    void emit_ins(std::ostream& o, const Ins& in);
    std::string go(const Ins& from, uint32_t to24) const;
    bool port_tail(const Ins& from, uint32_t to24, std::string& out) const;
    const char* port_wait_loop(const Ins& br) const;
    bool sound_send(const Ins& in) const {
        return opt_.port && in.info.op == Op::sta &&
               in.info.mode == Mode::abs && !(ctx_dbr(in.ctx) & 0x40) &&
               in.o[1] == 0x21 && in.o[0] >= 0x40 && in.o[0] <= (ctx_m(in.ctx) ? 0x43 : 0x42);
    }
    bool sound_ack(uint32_t addr, uint64_t ctx) const;
    std::string ea(const Ins& in, std::string& pre) const;
    std::string operand(const Ins& in, std::string& pre) const;
    std::string cross(const Ins& in, const char* base, const char* idx) const;
    unsigned cycles(const Ins& in) const;
    bool io_in_range(uint32_t lo, uint32_t hi) const;
    bool may_io(const Ins& in) const;
    unsigned slow_max(uint32_t at) const;
    unsigned range_slow(uint32_t lo, uint32_t hi) const;
    unsigned data_bytes(const Ins& in) const;
    unsigned data_slow(const Ins& in) const;
    unsigned max_cycles(const Ins& in) const;
    unsigned max_cost(const Ins& in) const;
    unsigned width_a(const Ins& in) const { return ctx_m(in.ctx) ? 8 : 16; }
    unsigned width_x(const Ins& in) const { return ctx_x(in.ctx) ? 8 : 16; }
};

bool Emitter::decode(uint32_t at, uint64_t ctx, Ins& in) const {
    const auto op_b = rom_at(at);
    if (!op_b) return false;
    in = Ins{};
    in.addr = at;
    in.ctx = ctx;
    in.code = *op_b;
    in.info = table()[in.code];
    if (in.info.shape == Shape::none) return false;
    in.len = in.info.len;
    /* the immediate's width is a context fact: the A operand's and BIT's
     * follow M, the index registers' and the compares' follow X */
    if (in.info.mode == Mode::imm &&
        (in.info.shape == Shape::load || in.info.shape == Shape::cmp ||
         in.info.shape == Shape::logic || in.info.shape == Shape::arith ||
         in.info.op == Op::bit)) {
        const bool xop = in.info.op == Op::ldx || in.info.op == Op::ldy ||
                         in.info.op == Op::cpx || in.info.op == Op::cpy;
        in.len = (xop ? ctx_x(ctx) : ctx_m(ctx)) ? 2 : 3;
    }
    for (unsigned i = 1; i < in.len; i++) {
        const auto b = rom_at(at + i);
        if (!b) return false;
        in.o[i - 1] = *b;
    }
    in.next = at + in.len;
    const unsigned w = in.o[0] | in.o[1] << 8;
    const Op op = in.info.op;
    if (op == Op::jmp && in.info.mode == Mode::rel) {
        in.target = at + 2 + (uint32_t)(int8_t)in.o[0];
        in.has_target = true;
        if (in.code == 0x80) in.falls = false; /* BRA is unconditional */
    } else if (op == Op::jmp && in.info.mode == Mode::rell) { /* BRL */
        in.target = at + 3 + (uint32_t)(int16_t)w;
        in.has_target = true;
        in.falls = false;
    } else if (op == Op::jmp && in.info.mode == Mode::abs) {
        in.target = (at & 0xFF0000u) | w;
        in.has_target = true;
        in.falls = false;
    } else if (op == Op::jmp && in.info.mode == Mode::indlp) {
        in.falls = false;
    } else if (op == Op::jml) {
        in.target = (uint32_t)in.o[2] << 16 | w;
        in.has_target = true;
        in.falls = false;
    } else if (op == Op::jsr && in.info.mode == Mode::abs) {
        in.target = (at & 0xFF0000u) | w;
        in.has_target = true; /* falls: the return site */
    } else if (op == Op::jsl) {
        in.target = (uint32_t)in.o[2] << 16 | w;
        in.has_target = true; /* falls: the return site */
    } else if (op == Op::rts || op == Op::rtl || op == Op::rti || op == Op::brk || op == Op::cop ||
               (op == Op::jmp && (in.info.mode == Mode::ind || in.info.mode == Mode::absx)) ||
               (op == Op::jsr && in.info.mode == Mode::absx)) {
        in.falls = false; /* the dispatcher looks the landing up */
    }
    return true;
}

void Emitter::select(const std::vector<CoverageEntry>& coverage, EmitStats& stats) {
    /* Only what deepeel's coverage holds is translated: the played
     * instances, by executions first, one per contexted address.  The
     * recompiler does no static discovery of its own; each instruction's
     * context comes from its ~ token and is checked here against the ROM. */
    std::vector<CoverageEntry> hot(coverage);
    std::stable_sort(hot.begin(), hot.end(), [](const auto& a, const auto& b) { return a.hits > b.hits; });
    std::vector<Key> order;
    for (const auto& e : hot)
        for (uint64_t ctx : e.contexts) {
            const Key key{e.pc, ctx};
            Ins in;
            if (ins_.count(key) || !decode(e.pc, ctx, in)) continue;
            ins_[key] = in;
            order.push_back(key);
        }
    for (auto& [key, in] : ins_) {
        in.follow_ctx = key.ctx;
        in.breaks = false;
        const Op op = in.info.op;
        if (op == Op::sep || op == Op::rep) {
            unsigned flags = unsigned((key.ctx >> 32) & 0xFF);
            const unsigned imm = in.o[0];
            if (op == Op::sep)
                flags |= ((imm & 0x20) ? 1u : 0u) | ((imm & 0x10) ? 2u : 0u);
            else
                flags &= ~(((imm & 0x20) ? 1u : 0u) | ((imm & 0x10) ? 2u : 0u));
            if (ctx_e(key.ctx)) flags |= 0x03;
            in.follow_ctx = (key.ctx & ~(0xFFULL << 32)) | (uint64_t)flags << 32;
        } else if (op == Op::jml || op == Op::jsl ||
                   (op == Op::jmp && (in.info.mode == Mode::indlp || in.info.mode == Mode::long_))) {
            in.follow_ctx = ctx_with_k(key.ctx, in.o[2]);
        } else if (op == Op::xce || op == Op::tcd || op == Op::plb || op == Op::pld ||
                   op == Op::plp || op == Op::mvn || op == Op::mvp) {
            in.breaks = true;
        }
    }
    const size_t covered = order.size();
    const size_t keep = opt_.max_instructions ? std::min(order.size(), opt_.max_instructions) : order.size();
    for (size_t i = keep; i < order.size(); i++) ins_.erase(order[i]); /* the budget's cut */
    /* the profile: exact contexts attach to their instance, context-less
     * addresses rank and label every instance found there */
    std::map<Key, const CoverageEntry*> exact;
    std::map<uint32_t, std::vector<const CoverageEntry*>> loose;
    for (const auto& e : hot) {
        for (uint64_t ctx : e.contexts) exact[{e.pc, ctx}] = &e;
        if (e.contexts.empty()) loose[e.pc].push_back(&e);
    }
    for (auto& [key, in] : ins_) {
        uint32_t hits = 0;
        bool dyn = false;
        if (auto p = exact.find(key); p != exact.end()) {
            hits = p->second->hits;
            dyn = p->second->dynamic;
        }
        for (const CoverageEntry* e : loose[key.pc]) {
            hits = std::max(hits, e->hits);
            dyn = dyn || e->dynamic;
        }
        in.hits = hits;
        in.dynamic = dyn;
    }
    stats.covered = std::min(covered, keep);
    stats.compiled = ins_.size();
}

void Emitter::plan() {
    /* entries: what a jump from elsewhere, the dispatcher or a return can
     * land on.  Precise mode: every instruction (the slice may end after
     * any of them). */
    auto mark = [&](uint32_t at, uint64_t ctx) {
        if (auto p = ins_.find(Key{at, ctx}); p != ins_.end()) p->second.label = true;
    };
    const uint64_t reset_ctx = 7ULL << 32;
    {
        const auto lo = rom_at(0x00FFFC);
        const auto hi = rom_at(0x00FFFD);
        if (lo && hi) mark(uint32_t(*lo | *hi << 8), reset_ctx);
    }
    for (auto& [key, in] : ins_) {
        /* REP can exit a different width context just before an upload. */
        if (opt_.precise || in.dynamic || sound_send(in)) in.label = true;
        if (in.has_target) mark(in.target, [&] {
            uint64_t c = key.ctx;
            if (in.info.op == Op::jml || in.info.op == Op::jsl ||
                (in.info.op == Op::jmp && in.info.mode == Mode::indlp))
                c = ctx_with_k(c, in.o[2]);
            return c;
        }());
        const Op op = in.info.op;
        /* the instruction after an exit resumes there: a return site, a
         * software interrupt's signature, the end of a sleep */
        if (op == Op::jsr || op == Op::jsl || op == Op::brk || op == Op::cop ||
            op == Op::wai || op == Op::stp)
            mark(in.next, key.ctx);
    }
    /* regions: a mapping the walk could not prove (PLB, PLD, an unknown TCD
     * or XCE, a native PLP) ends its run.  A run never spans two contexts:
     * the dispatcher only enters an entry whose context bytes still match,
     * and the joins keep requiring back.follow_ctx == key.ctx. */
    form_regions(ins_, regions_, [&](const Key& back_key, const Key& key) {
        const Ins& back = ins_.at(back_key);
        return back.falls && !back.breaks && back.next == key.pc && back.follow_ctx == key.ctx;
    });
    if (!opt_.precise)
        place_checks(ins_, regions_, opt_.check_cycles,
                     [&](const Ins& in) { return cycles(in) + 1; });
    number_entries(ins_, regions_);
}

/* where control goes to reach `to24` from the from-instance's context
 * (a long target changes K, so its own context) */
std::string Emitter::go(const Ins& from, uint32_t to24) const {
    /* the landing runs under the from-instance's resulting context (a SEP
     * or XCE changes it): the walk's follow_ctx, not the instance's own */
    uint64_t ctx = from.follow_ctx;
    const Ins* src = &from;
    if ((to24 >> 16) != ctx_k(from.follow_ctx)) {
        ctx = ctx_with_k(from.follow_ctx, to24 >> 16);
        src = nullptr; /* the K write is the caller's job */
    }
    auto p = ins_.find(Key{to24, ctx});
    const bool bank = (to24 >> 16) != ctx_k(from.ctx);
    const std::string set = bank ? "{ k_ = " + hex(to24 >> 16, 2) + "; pc_ = " + hex(to24 & 0xFFFF) + "; "
                                 : "{ pc_ = " + hex(to24) + "; ";
    if (p == ins_.end() || !p->second.label) return set + "goto out; }";
    if (src && p->second.region == from.region) {
        char b[24];
        snprintf(b, sizeof b, "goto L_0x%06X;", to24);
        return b;
    }
    return set + "ni = " + std::to_string(p->second.global) + "; goto chain; }";
}

/* Port mode: an unconditional transfer to a translated entry in another
 * region becomes a C tail call (no dispatcher round trip). */
bool Emitter::port_tail(const Ins& from, uint32_t to24, std::string& out) const {
    if (!opt_.port) return false;
    auto p = ins_.find(Key{to24, from.follow_ctx});
    if (p == ins_.end() || !p->second.label || p->second.region == from.region) return false;
    out = "SNES_SAVE(); machine.cpu.k = " + hex((to24 >> 16) & 0xFFu, 2) +
          "; machine.cpu.pc = " + hex(to24 & 0xFFFFu) + "; return r_" +
          std::to_string(p->second.region) + "(budget, " + std::to_string(p->second.local) + ");";
    return true;
}

/* the operand's address as C, computed once into `pre`'s locals when the
 * addressing goes through the direct page or the stack */
std::string Emitter::ea(const Ins& in, std::string& pre) const {
    const unsigned d = ctx_d(in.ctx);
    const unsigned dbr = ctx_dbr(in.ctx);
    const bool xf = ctx_x(in.ctx);
    const char* xi = xf ? "(x_ & 0xFF)" : "x_";
    const char* yi = xf ? "(y_ & 0xFF)" : "y_";
    switch (in.info.mode) {
    case Mode::dp:
        return hex24((d + in.o[0]) & 0xFFFF);
    case Mode::dpx:
        return (ctx_e(in.ctx) && !(d & 0xff)) ? "(uint32_t)(uint16_t)(" + hex(d) + "u + (uint8_t)(" + hex(in.o[0], 2) + "u + x_))"
                  : "(uint32_t)(uint16_t)(" + hex(d) + "u + " + hex(in.o[0], 2) + "u + x_)";
    case Mode::dpy:
        return (ctx_e(in.ctx) && !(d & 0xff)) ? "(uint32_t)(uint16_t)(" + hex(d) + "u + (uint8_t)(" + hex(in.o[0], 2) + "u + y_))"
                  : "(uint32_t)(uint16_t)(" + hex(d) + "u + " + hex(in.o[0], 2) + "u + y_)";
    case Mode::ind:
        pre += "const unsigned w_ = SNES_RD(" + hex24((d + in.o[0]) & 0xFFFF) + "u) | SNES_RD(" +
               hex24((uint16_t)(d + in.o[0] + 1)) + "u) << 8; ";
        return hex24((uint32_t)dbr << 16) + "u | w_";
    case Mode::indx: {
        const std::string at = (ctx_e(in.ctx) && !(d & 0xff))
            ? "(uint32_t)(uint16_t)(" + hex(d) + "u + (uint8_t)(" + hex(in.o[0], 2) + "u + x_))"
            : "(uint32_t)(uint16_t)(" + hex(d) + "u + " + hex(in.o[0], 2) + "u + x_)";
        pre += "const unsigned w_ = SNES_RD(" + at + ") | SNES_RD((uint32_t)(uint16_t)(" + at + " + 1u)) << 8; ";
        return hex24((uint32_t)dbr << 16) + "u | w_";
    }
    case Mode::indy:
        pre += "const unsigned w_ = SNES_RD(" + hex24((d + in.o[0]) & 0xFFFF) + "u) | SNES_RD(" +
               hex24((uint16_t)(d + in.o[0] + 1)) + "u) << 8; ";
        return hex24((uint32_t)dbr << 16) + "u | (uint16_t)(w_ + y_)";
    case Mode::indlp:
        pre += "const uint32_t p24_ = (uint32_t)SNES_RD(" + hex24((d + in.o[0]) & 0xFFFF) + "u) | (uint32_t)SNES_RD(" +
               hex24((uint16_t)(d + in.o[0] + 1)) + "u) << 8 | (uint32_t)SNES_RD(" +
               hex24((uint16_t)(d + in.o[0] + 2)) + "u) << 16; ";
        return "p24_";
    case Mode::indlpy:
        pre += "const uint32_t p24_ = (uint32_t)SNES_RD(" + hex24((d + in.o[0]) & 0xFFFF) + "u) | (uint32_t)SNES_RD(" +
               hex24((uint16_t)(d + in.o[0] + 1)) + "u) << 8 | (uint32_t)SNES_RD(" +
               hex24((uint16_t)(d + in.o[0] + 2)) + "u) << 16; ";
        return "(p24_ + y_)";
    case Mode::abs: {
        const uint32_t at = (uint32_t)dbr << 16 | in.o[0] | in.o[1] << 8;
        return hex24(at);
    }
    case Mode::absx:
        return "((" + hex24((uint32_t)dbr << 16 | in.o[0] | in.o[1] << 8) + "u + " + xi + ") & 0xFFFFFFu)";
    case Mode::absy:
        return "((" + hex24((uint32_t)dbr << 16 | in.o[0] | in.o[1] << 8) + "u + " + yi + ") & 0xFFFFFFu)";
    case Mode::long_:
        return hex24(in.o[0] | in.o[1] << 8 | in.o[2] << 16);
    case Mode::longx:
        return "((" + hex24(in.o[0] | in.o[1] << 8 | in.o[2] << 16) + "u + " + xi + ") & 0xFFFFFFu)";
    case Mode::longy:
        return "((" + hex24(in.o[0] | in.o[1] << 8 | in.o[2] << 16) + "u + " + yi + ") & 0xFFFFFFu)";
    case Mode::sr:
        return "(uint32_t)(uint16_t)(s_ + " + hex(in.o[0], 2) + "u)";
    case Mode::sry:
        pre += "const unsigned w_ = SNES_RD((uint32_t)(uint16_t)(s_ + " + hex(in.o[0], 2) + "u)) | SNES_RD((uint32_t)(uint16_t)(s_ + " +
               hex((uint8_t)(in.o[0] + 1), 2) + "u)) << 8; ";
        return hex24((uint32_t)dbr << 16) + "u | (uint16_t)(w_ + y_)";
    default:
        return "0";
    }
}

/* the operand's value as C: immediates and ROM-backed constant addresses
 * are constants, the rest goes through the bus as the interpreter sees it */
std::string Emitter::operand(const Ins& in, std::string& pre) const {
    /* 16 bits when the width flag is CLEAR (the flag marks 8-bit mode) */
    const bool wide = in.info.op == Op::ldx || in.info.op == Op::ldy || in.info.op == Op::cpx ||
                      in.info.op == Op::cpy ? !ctx_x(in.ctx) : !ctx_m(in.ctx);
    const auto fold = [&](uint32_t at) -> std::string {
        /* the S-DD1's MMC changes which bytes answer under a fixed address,
         * and a DMA read is decompressed on the fly: go through the bus */
        if (opt_.sdd1 || opt_.mapper) return std::string();
        if (wide) {
            const auto w = rom_word(at);
            if (!w) return std::string();
            /* the folded read never touches the bus: its memory's speed is
             * charged here, and the MDR's last
             * byte comes from the read itself, as the interpreter's rd() */
            pre += "machine.cpu.mdr = " + hex(*w >> 8 & 0xFF, 2) + "; ";
            pre += "machine.cpu.slow += snes_speed_extra(" + hex24(at) + "u) + snes_speed_extra(" +
                   hex24(at + 1) + "u); ";
            return hex(*w, 4) + "u";
        }
        const auto b = rom_at(at);
        if (!b) return std::string();
        pre += "machine.cpu.mdr = " + hex(*b, 2) + "; ";
        pre += "machine.cpu.slow += snes_speed_extra(" + hex24(at) + "u); ";
        return hex(*b, 2) + "u";
    };
    if (in.info.op == Op::lda && (in.info.mode == Mode::abs || in.info.mode == Mode::long_)) {
        const uint32_t at = in.info.mode == Mode::abs
            ? (uint32_t)ctx_dbr(in.ctx) << 16 | in.o[0] | in.o[1] << 8
            : (uint32_t)(in.o[0] | in.o[1] << 8 | in.o[2] << 16);
        if ((at & 0x40FFFFu) == 0x4210u)
            return std::string(wide ? "snes_gen_rdnmi_word_s(&slow_, " : "snes_gen_rdnmi_s(&slow_, ") + hex24(at) +
                   "u, " + std::to_string(in.info.len) + "u)";
        if (opt_.port && !wide && (at & 0x400000u) == 0 && (at & 0xFFFFu) >= 0x2000u && (at & 0xFFFFu) < 0x6000u)
            return "snes_gen_port_rd_s(" + hex24(at) + "u, &slow_)";
    }
    switch (in.info.mode) {
    case Mode::imm:
        return wide ? hex(in.o[0] | in.o[1] << 8, 4) + "u" : hex(in.o[0], 2) + "u";
    case Mode::dp: {
        const uint32_t at = (ctx_d(in.ctx) + in.o[0]) & 0xFFFF;
        if (const std::string f = fold(at); !f.empty()) return f;
        return wide ? "SNES_RDW(" + hex24(at) + "u)" : "SNES_RD(" + hex24(at) + "u)";
    }
    case Mode::abs: {
        const uint32_t at = (uint32_t)ctx_dbr(in.ctx) << 16 | in.o[0] | in.o[1] << 8;
        if ((at & 0xFFFF) != 0xFFFF || !wide) {
            if (const std::string f = fold(at); !f.empty()) return f;
        }
        return wide ? "SNES_RD24(" + hex24(at) + "u)" : "SNES_RD(" + hex24(at) + "u)";
    }
    case Mode::absx:
    case Mode::absy:
        return wide ? "SNES_RD24(" + ea(in, pre) + ")" : "SNES_RD(" + ea(in, pre) + ")";
    case Mode::long_: {
        const uint32_t at = in.o[0] | in.o[1] << 8 | in.o[2] << 16;
        if (const std::string f = fold(at); !f.empty()) return f;
        if (opt_.port && !wide && (at & 0x400000u) == 0 && (at & 0xFFFFu) >= 0x2000u && (at & 0xFFFFu) < 0x6000u)
            return "snes_gen_port_rd_s(" + hex24(at) + "u, &slow_)";
        return wide ? "SNES_RD24(" + hex24(at) + "u)" : "SNES_RD(" + hex24(at) + "u)";
    }
    case Mode::longx: {
        /* long,X reaches a runtime address; its 16-bit read carries into the
         * next bank, as the interpreter's RD24 */
        return wide ? "SNES_RD24(" + ea(in, pre) + ")" : "SNES_RD(" + ea(in, pre) + ")";
    }
    default: {
        const std::string at = ea(in, pre);
        return wide ? "SNES_RDW(" + at + ")" : "SNES_RD(" + at + ")";
    }
    }
}

/* the page-cross penalty of an indexed read, as the interpreter's CROSS:
 * one cycle when the 8-bit index crosses the page, one always in 16-bit
 * index mode */
std::string Emitter::cross(const Ins& in, const char* base, const char* idx) const {
    if (opt_.port) return {};
    if (!ctx_x(in.ctx)) return "budget -= 1;";
    return std::string("budget -= ((") + base + " & 0xFFu) + " + idx + " > 0xFFu) ? 1 : 0;";
}

unsigned Emitter::cycles(const Ins& in) const {
    unsigned c = in.info.base;
    if ((in.info.pen & P_M) && !ctx_m(in.ctx)) {
        /* as the interpreter: a word read-modify-write has two more accesses,
         * a shift or INC/DEC of the accumulator none */
        const Shape s = in.info.shape;
        if (in.info.mode == Mode::imp && (s == Shape::shift || s == Shape::imp)) c += 0;
        else c += s == Shape::shift || s == Shape::incdec || s == Shape::tsbtrb ? 2 : 1;
    }
    if (in.info.pen & P_X) c += ctx_x(in.ctx) ? 0 : 1;
    if (in.info.pen & P_DP) c += (ctx_d(in.ctx) & 0xFF) ? 1 : 0;
    return c;
}

/* precise mode: true when the instruction's accesses may land on the I/O
 * window or an indirect address, so the region leaves and the dispatcher
 * samples the lines where the interpreter would */
/* Whether any address of the inclusive range [lo, hi] can land in the I/O
 * page or a coprocessor register window that the dispatcher must sample. */
bool Emitter::io_in_range(uint32_t lo, uint32_t hi) const {
    if (hi > 0xFFFFFFu || lo > hi) return true;
    for (unsigned b = lo >> 16; b <= (hi >> 16) && b <= 0xFF; b++) {
        const uint32_t blo = b == (lo >> 16) ? lo : ((uint32_t)b << 16);
        const uint32_t bhi = b == (hi >> 16) ? hi : (((uint32_t)b << 16) | 0xFFFFu);
        const unsigned olo = blo & 0xFFFFu, ohi = bhi & 0xFFFFu;
        if (b == 0x7E || b == 0x7F) continue;
        const bool iobank = b <= 0x3F || (b >= 0x80 && b <= 0xBF);
        if (iobank) {
            if (olo < 0x6000u && ohi >= 0x2000u) return true;
            if (opt_.superfx && ohi >= 0x6000u) return true;
            if (opt_.sa1 && ((olo <= 0x23FFu && ohi >= 0x2200u) ||
                             (olo <= 0x37FFu && ohi >= 0x3000u))) return true;
        }
        if (opt_.dsp1) {
            if (((b >= 0x30 && b <= 0x3F) || (b >= 0xB0 && b <= 0xBF)) && ohi >= 0x8000u)
                return true;
            if ((b <= 0x1F || (b >= 0x80 && b <= 0x9F)) && olo < 0x8000u && ohi >= 0x6000u)
                return true;
        }
    }
    return false;
}

/* precise mode: true when the instruction's accesses may land on the I/O
 * window or an indirect address, so the region leaves and the dispatcher
 * samples the lines where the interpreter would */
bool Emitter::may_io(const Ins& in) const {
    if (opt_.mapper) return true;
    const Shape shape = in.info.shape;
    const Mode m = in.info.mode;
    const Op op = in.info.op;
    const unsigned dbr = ctx_dbr(in.ctx);
    switch (shape) {
    case Shape::stack: case Shape::block: case Shape::wai: case Shape::stp:
        return true;
    case Shape::flow: {
        if (op == Op::brk || op == Op::cop) return true;
        if (op == Op::jmp && (m == Mode::ind || m == Mode::absx)) return true;
        if (op == Op::jsr && m == Mode::absx) return true;
        return false;
    }
    case Shape::imp: case Shape::flag: case Shape::sep: case Shape::rep:
    case Shape::xce: case Shape::xba:
        return false;
    case Shape::shift:
        if (m == Mode::imp) return false;
        /* fall through */
    case Shape::load: case Shape::store: case Shape::logic: case Shape::arith:
    case Shape::cmp: case Shape::bit: case Shape::incdec: case Shape::tsbtrb: {
        if (m == Mode::imm) return false;
        unsigned width;
        if (shape == Shape::load || shape == Shape::store || shape == Shape::cmp) {
            const Op wop = op;
            if (wop == Op::ldx || wop == Op::ldy || wop == Op::stx || wop == Op::sty ||
                wop == Op::cpx || wop == Op::cpy)
                width = ctx_x(in.ctx) ? 1u : 2u;
            else width = ctx_m(in.ctx) ? 1u : 2u;
        } else {
            width = ctx_m(in.ctx) ? 1u : 2u;
        }
        if (shape == Shape::shift || shape == Shape::incdec || shape == Shape::tsbtrb)
            width = ctx_m(in.ctx) ? 1u : 2u;
        const unsigned d = ctx_d(in.ctx);
        const unsigned idx_max = ctx_x(in.ctx) ? 0xFFu : 0xFFFFu;
        uint32_t base;
        unsigned maxidx = 0;
        switch (m) {
        case Mode::dp:
            base = (d + in.o[0]) & 0xFFFFu;
            return io_in_range(base, base + width - 1u);
        case Mode::dpx: case Mode::dpy:
            base = (d + in.o[0]) & 0xFFFFu;
            if ((uint32_t)(base + idx_max + width - 1u) > 0xFFFFu) return true;
            return io_in_range(base, base + idx_max + width - 1u);
        case Mode::abs:
            base = (uint32_t)dbr << 16 | in.o[0] | in.o[1] << 8;
            return io_in_range(base, base + width - 1u);
        case Mode::absx: case Mode::absy:
            base = (uint32_t)dbr << 16 | in.o[0] | in.o[1] << 8;
            maxidx = idx_max; (void)maxidx;
            if ((uint64_t)base + idx_max + width - 1u > 0xFFFFFFu) return true;
            return io_in_range(base, base + idx_max + width - 1u);
        case Mode::long_:
            base = in.o[0] | in.o[1] << 8 | in.o[2] << 16;
            return io_in_range(base, base + width - 1u);
        case Mode::longx: case Mode::longy:
            base = in.o[0] | in.o[1] << 8 | in.o[2] << 16;
            if ((uint64_t)base + idx_max + width - 1u > 0xFFFFFFu) return true;
            return io_in_range(base, base + idx_max + width - 1u);
        default:
            return true; /* indirect / stack-relative / pointed forms */
        }
    }
    default:
        return false;
    }
}


/* Upper bound on the master clocks the bus charges one byte at `at` over
 * every MEMSEL value: the dispatcher's per-region window margin must cover
 * the instruction a region can overshoot its budget with. */
unsigned Emitter::slow_max(uint32_t at) const {
    const unsigned bank = at >> 16, off = at & 0xFFFF;
    if (bank & 0x40) return 2;
    if (off & 0x8000) return 2;
    if (off < 0x2000 || off >= 0x6000) return 2;
    return off - 0x4000u < 0x200u ? 6 : 0;
}

/* Slowest byte in an inclusive address range when every byte shares one
 * speed class; 6 (the slowest bus timing) when the range straddles classes. */
unsigned Emitter::range_slow(uint32_t lo, uint32_t hi) const {
    if (lo > hi || hi > 0xFFFFFFu) return 6;
    if (lo >= 0x7E0000u && hi <= 0x7FFFFFu) return 2;
    if ((lo >> 16) != (hi >> 16)) return 6;
    const unsigned bank = lo >> 16, a = lo & 0xFFFFu, b = hi & 0xFFFFu;
    if (bank & 0x40) return 2;
    if (a >= 0x8000u) return 2;
    if (b < 0x2000u) return 2;
    if (a >= 0x2000u && b < 0x4000u) return 0;
    if (a >= 0x4200u && b < 0x6000u) return 0;
    if (a >= 0x4000u && b < 0x4200u) return 6;
    return 6;
}

/* Bytes of data the instruction's body reads or writes (not its fetches). */
unsigned Emitter::data_bytes(const Ins& in) const {
    const Op op = in.info.op;
    const Mode m = in.info.mode;
    const Shape shape = in.info.shape;
    const bool mf = ctx_m(in.ctx), xf = ctx_x(in.ctx);
    const auto pointer = [&]() -> unsigned {
        switch (m) {
        case Mode::ind: case Mode::indx: case Mode::indy: case Mode::sry: return 2;
        case Mode::indlp: case Mode::indlpy: return 3;
        default: return 0;
        }
    };
    const auto width = [&]() -> unsigned {
        if (shape == Shape::load) return op == Op::lda ? (mf ? 1 : 2) : (xf ? 1 : 2);
        if (shape == Shape::store) return (op == Op::sta || op == Op::stz) ? (mf ? 1 : 2) : (xf ? 1 : 2);
        if (shape == Shape::cmp) return op == Op::cmp ? (mf ? 1 : 2) : (xf ? 1 : 2);
        return mf ? 1 : 2;
    };
    switch (shape) {
    case Shape::load: case Shape::store: case Shape::logic: case Shape::arith:
    case Shape::cmp: case Shape::bit:
        if (m == Mode::imm) return 0;
        return pointer() + width();
    case Shape::shift: case Shape::incdec:
        if (m == Mode::imp) return 0;
        return width() * 2;
    case Shape::tsbtrb:
        return width() * 2;
    case Shape::stack:
        switch (op) {
        case Op::pha: case Op::pla: return mf ? 1 : 2;
        case Op::php: case Op::phb: case Op::phk: case Op::plp: case Op::plb: return 1;
        case Op::phx: case Op::phy: case Op::plx: case Op::ply: return xf ? 1 : 2;
        case Op::phd: case Op::pld: case Op::pea: case Op::per: return 2;
        case Op::pei: return 4;
        default: return 0;
        }
    case Shape::block: return 2;
    case Shape::flow:
        if (is_branch(op, m)) return 0;
        if (op == Op::jmp && (m == Mode::abs || m == Mode::rell)) return 0;
        if (op == Op::jmp && m == Mode::ind) return 2;
        if (op == Op::jmp && m == Mode::absx) return 2;
        if (op == Op::jmp && m == Mode::indlp) return 3;
        if (op == Op::jml) return 0;
        if (op == Op::jsr && m == Mode::abs) return 2;
        if (op == Op::jsr && m == Mode::absx) return 4;
        if (op == Op::jsl) return 3;
        if (op == Op::rts) return 2;
        if (op == Op::rtl) return 3;
        if (op == Op::rti) return 4;
        if (op == Op::brk || op == Op::cop) return 6;
        return 0;
    default:
        return 0;
    }
}

/* Slow bus clocks the instruction's data accesses add at most. */
unsigned Emitter::data_slow(const Ins& in) const {
    const Mode m = in.info.mode;
    const Shape shape = in.info.shape;
    const unsigned bytes = data_bytes(in);
    if (!bytes || m == Mode::imm) return 0;
    if (shape == Shape::stack || shape == Shape::flow || shape == Shape::block)
        return bytes * 6u;
    const unsigned d = ctx_d(in.ctx), dbr = ctx_dbr(in.ctx);
    uint32_t base;
    unsigned maxidx = 0;
    bool indexed = false, dp = false;
    switch (m) {
    case Mode::dp:
        base = (d + in.o[0]) & 0xFFFFu; dp = true; break;
    case Mode::dpx: case Mode::dpy:
        base = (d + in.o[0]) & 0xFFFFu; dp = true; indexed = true;
        maxidx = ctx_x(in.ctx) ? 0xFFu : 0xFFFFu; break;
    case Mode::abs:
        base = (uint32_t)dbr << 16 | in.o[0] | in.o[1] << 8; break;
    case Mode::absx: case Mode::absy:
        base = (uint32_t)dbr << 16 | in.o[0] | in.o[1] << 8; indexed = true;
        maxidx = ctx_x(in.ctx) ? 0xFFu : 0xFFFFu; break;
    case Mode::long_:
        base = in.o[0] | in.o[1] << 8 | in.o[2] << 16; break;
    case Mode::longx: case Mode::longy:
        base = in.o[0] | in.o[1] << 8 | in.o[2] << 16; indexed = true;
        maxidx = ctx_x(in.ctx) ? 0xFFu : 0xFFFFu; break;
    default:
        return bytes * 6u;
    }
    const unsigned width = (shape == Shape::shift || shape == Shape::incdec ||
                            shape == Shape::tsbtrb) ? bytes / 2u : bytes;
    if (width == 0) return bytes * 6u;
    if (!indexed) {
        if (base + width - 1u > (dp ? 0xFFFFu : 0xFFFFFFu)) return bytes * 6u;
        if (dp) {
            const unsigned v = range_slow(base, base + width - 1u);
            return v * bytes;
        }
        const unsigned a = slow_max(base), b = width > 1u ? slow_max(base + 1u) : a;
        return (a > b ? a : b) * bytes;
    }
    const uint32_t hi = base + maxidx + width - 1u;
    if (hi > (dp ? 0xFFFFu : 0xFFFFFFu)) return bytes * 6u;
    return range_slow(base, hi) * bytes;
}

/* The cycles emit_ins charges this instance (its early-return forms have
 * their own counts, not the base table's). */
unsigned Emitter::max_cycles(const Ins& in) const {
    const Op op = in.info.op;
    const Mode m = in.info.mode;
    const Shape shape = in.info.shape;
    if (shape == Shape::block) return 7;
    if (shape == Shape::wai || shape == Shape::stp) return 3;
    if (shape == Shape::flow) {
        if (is_branch(op, m)) return ctx_e(in.ctx) ? 4 : 3;
        if (op == Op::jmp && m == Mode::abs) return 3;
        if (op == Op::jmp && m == Mode::rell) return 4;
        if (op == Op::jmp && m == Mode::ind) return 5;
        if (op == Op::jmp && m == Mode::absx) return 6;
        if (op == Op::jmp && m == Mode::indlp) return 6;
        if (op == Op::jml) return 4;
        if (op == Op::jsr && m == Mode::abs) return 6;
        if (op == Op::jsl) return 8;
        if (op == Op::jsr && m == Mode::absx) return 8;
        if (op == Op::rts || op == Op::rtl) return 6;
        if (op == Op::rti) return ctx_e(in.ctx) ? 6 : 7;
        if (op == Op::brk || op == Op::cop) return ctx_e(in.ctx) ? 7 : 8;
    }
    return cycles(in);
}

/* Master clocks one instruction can spend at most: its cycles, page-cross
 * penalty, fetch bytes and data accesses at the slowest bus timing.  The
 * dispatcher reserves this much before the next line/HDMA/DRAM event so a
 * recompiled region never crosses an event the interpreter handles per bus
 * cycle; 6 master clocks of slack keep the boundary strictly before it. */
unsigned Emitter::max_cost(const Ins& in) const {
    const unsigned fetched = (in.info.op == Op::brk || in.info.op == Op::cop ? 2u : in.len);
    const unsigned cross_cyc = (in.info.pen & (P_CROSS_X | P_CROSS_Y)) ? 1u : 0u;
    const unsigned cycles_m = max_cycles(in) + cross_cyc;
    return 6u * cycles_m + fetched * slow_max(in.addr) + data_slow(in) + 2u;
}

void Emitter::emit_ins(std::ostream& o, const Ins& in) {
    auto debit = [&](unsigned n) -> std::string {
        if (opt_.port || !n) return {};
        return " budget -= " + std::to_string(n) + ";";
    };
    auto spin = [&](unsigned bytes) {
        if (opt_.port) o << "    SNES_PORT_WAIT();";
        else o << "    budget = SNES_SPIN(budget, snes_speed_extra(" << hex24(in.addr)
               << "u) * " << bytes << "u);";
    };
    const Op op = in.info.op;
    const Mode m = in.info.mode;
    const bool mf = ctx_m(in.ctx), xf = ctx_x(in.ctx), ef = ctx_e(in.ctx);
    const std::string next = go(in, in.next);
    std::string pre, body;
    unsigned cyc = cycles(in);
    std::string after;
    const bool io = may_io(in);
    /* the fetch: the interpreter's bus reads update the MDR byte for byte
     * (the opcode, then the operands; BRK and COP never fetch their
     * signature byte).  The generated operands are constants, so the
     * fetches shrink to this one store — the open-bus reads read back
     * exactly what the interpreter's would. */
    const unsigned fetched = op == Op::brk || op == Op::cop || in.len == 1
                                 ? in.code : in.o[in.len - 2];
    o << "    machine.cpu.mdr = " << hex(fetched, 2) << ";\n";
    /* the memory's speed: the bytes the processor fetches (BRK and COP's
     * signature included), as the interpreter charges them; a jump to
     * itself charges its laps at once */
    const unsigned bytes = op == Op::brk || op == Op::cop ? 2u : unsigned(in.len);
    const bool self_jump = ((op == Op::jmp && m == Mode::abs) || in.code == 0x80) &&
                           m0::patterns::self_yield(in.addr, in.target, "65816", in.ctx);
    if (!self_jump) o << "    " << (io ? "SNES_FETCH_IO(" : "SNES_FETCH(")
                      << hex24(in.addr) << "u, " << bytes << "u);\n";
    /* a register access syncs the APU and the coprocessors on the cycle the
     * instruction starts at, as the interpreter publishes it */
    if (io) o << "    SNES_NOW();\n";
    const bool absolute = m == Mode::abs || m == Mode::absx || m == Mode::absy;
    const std::string read_word = absolute ? "SNES_RD24" : "SNES_RDW";
    const std::string write_word = absolute ? "SNES_WR24" : "SNES_WRW";
    const std::string write_back = absolute ? "SNES_RMW_WR24" : "SNES_RMW_WRW"; /* high byte first */
    auto store = [&](const std::string& value) {
        std::string pre2;
        const std::string at = ea(in, pre2);
        if (!pre2.empty()) pre += pre2;
        const bool wide = (op == Op::sta || op == Op::stz) ? !mf : !xf;
        if (sound_send(in)) {
            const uint32_t w = (uint32_t(ctx_dbr(in.ctx)) << 16) | 0x2100u | in.o[0];
            if (!wide) return "snes_gen_sound_send(" + hex24(w) + "u, (uint8_t)a_, &slow_);";
            return "snes_gen_sound_send16(" + hex24(w) + "u, a_, &slow_);";
        }
        if (opt_.port && !wide && in.info.mode == Mode::abs) {
            const uint32_t w = uint32_t(ctx_dbr(in.ctx)) << 16 | (in.o[0] | in.o[1] << 8);
            if ((w & 0x400000u) == 0 && (w & 0xFFFFu) >= 0x2000u && (w & 0xFFFFu) < 0x6000u)
                return "snes_gen_port_wr_s(" + hex24(w) + "u, (uint8_t)(" + value + "), &slow_);";
        }
        if (!wide) return "SNES_WR(" + at + ", (uint8_t)(" + value + "));";
        /* Absolute and long operands can span banks. */
        return absolute || m == Mode::long_ || m == Mode::longx
                   ? "SNES_WR24(" + at + ", (uint16_t)(" + value + "));"
                   : "SNES_WRW(" + at + ", (uint16_t)(" + value + "));";
    };
    auto rmw_at = [&](std::string& expr8, std::string& expr16) {
        const std::string at = ea(in, pre);
        expr8 = "{ const uint32_t e_ = " + at + "; const uint8_t r_ = ";
        expr16 = "{ const uint32_t e_ = " + at + "; const uint16_t r_ = ";
    };
    switch (in.info.shape) {
    case Shape::load: {
        const char* reg = op == Op::lda ? "a_" : op == Op::ldx ? "x_" : "y_";
        const bool wide = op == Op::lda ? !mf : !xf;
        std::string val = operand(in, pre);
        if (op == Op::lda)
            body = wide ? "SNES_WR_A16(" + val + ");" : "SNES_WR_A8(" + val + ");";
        else
            body = std::string(reg == "x_" ? "SNES_WR_X(" : "SNES_WR_Y(") + val + ");";
        break;
    }
    case Shape::store:
        body = store(op == Op::sta ? "a_" : op == Op::stx ? "x_" : op == Op::sty ? "y_" : "0");
        break;
    case Shape::logic: {
        const char* tok = op == Op::and_ ? "&" : op == Op::ora ? "|" : "^";
        const std::string val = operand(in, pre);
        body = mf ? "SNES_WR_A8((uint8_t)(a_ " + std::string(tok) + " " + val + "));"
                  : "SNES_WR_A16((uint16_t)(a_ " + std::string(tok) + " " + val + "));";
        break;
    }
    case Shape::arith:
        body = std::string(mf ? (op == Op::adc ? "SNES_ADC8(" : "SNES_SBC8(")
                              : (op == Op::adc ? "SNES_ADC16(" : "SNES_SBC16(")) +
              operand(in, pre) + ");";
        break;
    case Shape::cmp: {
        const char* reg = op == Op::cmp ? "a_" : op == Op::cpx ? "x_" : "y_";
        const bool wide = op == Op::cmp ? !mf : !xf;
        body = std::string(wide ? "SNES_CMP16(" : "SNES_CMP8(") + reg + ", " + operand(in, pre) + ");";
        break;
    }
    case Shape::bit:
        if (m == Mode::imm)
            body = "p_ = (uint8_t)((p_ & ~SNES_P_Z) | ((a_ & " + operand(in, pre) + ") ? 0 : SNES_P_Z));";
        else
            body = "SNES_BIT(" + operand(in, pre) + ", " + (mf ? "0" : "1") + ");";
        break;
    case Shape::shift: {
        const char* f8 = op == Op::asl ? "SNES_ASL8" : op == Op::lsr ? "SNES_LSR8" : op == Op::rol ? "SNES_ROL8" : "SNES_ROR8";
        const char* f16 = op == Op::asl ? "SNES_ASL16" : op == Op::lsr ? "SNES_LSR16" : op == Op::rol ? "SNES_ROL16" : "SNES_ROR16";
        if (m == Mode::imp) { /* the accumulator */
            body = mf ? "{ const uint8_t r_ = " + std::string(f8) + "(a_); a_ = (uint16_t)((a_ & 0xFF00u) | r_); SNES_ZN8(r_); }"
                      : "{ a_ = " + std::string(f16) + "(a_); SNES_ZN16(a_); }";
            break;
        }
        const std::string at = ea(in, pre);
        body = mf ? "{ const uint32_t e_ = " + at + "; const uint8_t r_ = " + std::string(f8) +
                        "(SNES_RD(e_)); SNES_WR(e_, r_); SNES_ZN8(r_); }"
                  : "{ const uint32_t e_ = " + at + "; const uint16_t r_ = " + std::string(f16) +
                        "(" + read_word + "(e_)); " + write_back + "(e_, r_); SNES_ZN16(r_); }";
        break;
    }
    case Shape::incdec: {
        const std::string at = ea(in, pre);
        const char* aop = op == Op::inc ? "+" : "-";
        body = mf ? "{ const uint32_t e_ = " + at + "; const uint8_t r_ = (uint8_t)(SNES_RD(e_) " + aop + " 1u); SNES_WR(e_, r_); SNES_ZN8(r_); }"
                  : "{ const uint32_t e_ = " + at + "; const uint16_t r_ = (uint16_t)(" + read_word + "(e_) " + aop + " 1u); " + write_back + "(e_, r_); SNES_ZN16(r_); }";
        break;
    }
    case Shape::tsbtrb: {
        const std::string at = ea(in, pre);
        if (op == Op::tsb)
            body = mf ? "{ const uint32_t e_ = " + at + "; const uint8_t m_ = SNES_RD(e_); "
                        "p_ = (uint8_t)((p_ & ~SNES_P_Z) | ((m_ & a_) ? 0 : SNES_P_Z)); SNES_WR(e_, (uint8_t)(m_ | (uint8_t)a_)); }"
                      : "{ const uint32_t e_ = " + at + "; const uint16_t m_ = " + read_word + "(e_); "
                        "p_ = (uint8_t)((p_ & ~SNES_P_Z) | ((m_ & a_) ? 0 : SNES_P_Z)); " + write_back + "(e_, (uint16_t)(m_ | a_)); }";
        else
            body = mf ? "{ const uint32_t e_ = " + at + "; const uint8_t m_ = SNES_RD(e_); "
                        "p_ = (uint8_t)((p_ & ~SNES_P_Z) | ((m_ & a_) ? 0 : SNES_P_Z)); SNES_WR(e_, (uint8_t)(m_ & (uint8_t)~a_)); }"
                      : "{ const uint32_t e_ = " + at + "; const uint16_t m_ = " + read_word + "(e_); "
                        "p_ = (uint8_t)((p_ & ~SNES_P_Z) | ((m_ & a_) ? 0 : SNES_P_Z)); " + write_back + "(e_, (uint16_t)(m_ & (uint16_t)~a_)); }";
        break;
    }
    case Shape::imp:
        switch (op) {
        case Op::ina: body = mf ? "SNES_WR_A8((uint8_t)(a_ + 1));" : "SNES_WR_A16((uint16_t)(a_ + 1));"; break;
        case Op::dea: body = mf ? "SNES_WR_A8((uint8_t)(a_ - 1));" : "SNES_WR_A16((uint16_t)(a_ - 1));"; break;
        case Op::inx: body = "if (SNES_XF) { x_ = (uint16_t)((x_ + 1) & 0xFF); SNES_ZN8((uint8_t)x_); } else { x_++; SNES_ZN16(x_); }"; break;
        case Op::dex: body = "if (SNES_XF) { x_ = (uint16_t)((x_ - 1) & 0xFF); SNES_ZN8((uint8_t)x_); } else { x_--; SNES_ZN16(x_); }"; break;
        case Op::iny: body = "if (SNES_XF) { y_ = (uint16_t)((y_ + 1) & 0xFF); SNES_ZN8((uint8_t)y_); } else { y_++; SNES_ZN16(y_); }"; break;
        case Op::dey: body = "if (SNES_XF) { y_ = (uint16_t)((y_ - 1) & 0xFF); SNES_ZN8((uint8_t)y_); } else { y_--; SNES_ZN16(y_); }"; break;
        case Op::tax: body = "SNES_WR_X(a_);"; break;
        case Op::tay: body = "SNES_WR_Y(a_);"; break;
        case Op::txa: body = mf ? "SNES_WR_A8(x_);" : "{ a_ = x_; SNES_ZN16(a_); }"; break;
        case Op::tya: body = mf ? "SNES_WR_A8(y_);" : "{ a_ = y_; SNES_ZN16(a_); }"; break;
        case Op::tsx: body = "SNES_WR_X(s_);"; break;
        case Op::txs: body = "s_ = SNES_XF ? (uint16_t)((s_ & 0xFF00u) | (x_ & 0xFF)) : x_;"
                             " if (e_) s_ = (uint16_t)(0x0100u | (s_ & 0xFF));"; break;
        case Op::tcd: body = "{ d_ = a_; SNES_ZN16(d_); }"; break;
        case Op::tdc: body = "{ a_ = d_; SNES_ZN16(a_); }"; break;
        case Op::tcs: body = "{ s_ = a_; if (e_) s_ = (uint16_t)(0x0100u | (s_ & 0xFF)); }"; break;
        case Op::tsc: body = "{ a_ = s_; SNES_ZN16(a_); }"; break;
        case Op::txy: body = "SNES_WR_Y(x_);"; break;
        case Op::tyx: body = "SNES_WR_X(y_);"; break;
        case Op::wdm: body = ""; break;
        default: body = ""; break;
        }
        break;
    case Shape::flag:
        switch (op) {
        case Op::clc: body = "p_ &= (uint8_t)~SNES_P_C;"; break;
        case Op::sec: body = "p_ |= SNES_P_C;"; break;
        case Op::cli: body = "p_ &= (uint8_t)~SNES_P_I;"; break;
        case Op::sei: body = "p_ |= SNES_P_I;"; break;
        case Op::clv: body = "p_ &= (uint8_t)~SNES_P_V;"; break;
        case Op::cld: body = "p_ &= (uint8_t)~SNES_P_D;"; break;
        case Op::sed: body = "p_ |= SNES_P_D;"; break;
        default: body = ""; break;
        }
        break;
    case Shape::sep: {
        const unsigned imm = in.o[0];
        if (op == Op::sep) {
            body = "p_ |= " + hex(imm, 2) + "u;";
            if (ef) body += " p_ |= SNES_P_M | SNES_P_X;";
            if (imm & 0x10) body += " x_ &= 0xFF; y_ &= 0xFF;";
        } else {
            body = "p_ &= (uint8_t)~" + hex(imm, 2) + "u;";
            if (ef) body += " p_ |= SNES_P_M | SNES_P_X;";
        }
        break;
    }
    case Shape::xce:
        body = "{ const unsigned c_ = p_ & SNES_P_C;"
               " p_ = (uint8_t)((p_ & ~SNES_P_C) | (e_ ? SNES_P_C : 0));"
               " e_ = c_ ? 1 : 0;"
               " if (e_) { p_ |= SNES_P_M | SNES_P_X; x_ &= 0xFF; y_ &= 0xFF;"
               " s_ = (uint16_t)(0x0100u | (s_ & 0xFF)); } }";
        break;
    case Shape::xba:
        body = "{ a_ = (uint16_t)((a_ >> 8) | (a_ << 8)); SNES_ZN8((uint8_t)a_); }";
        break;
    case Shape::stack:
        switch (op) {
        case Op::pha:
            body = mf ? "SNES_PUSH((uint8_t)a_);"
                      : "SNES_PUSH((uint8_t)(a_ >> 8)); SNES_PUSH((uint8_t)a_);";
            break;
        case Op::phx: body = xf ? "SNES_PUSH((uint8_t)x_);" : "SNES_PUSH16(x_);"; break;
        case Op::phy: body = xf ? "SNES_PUSH((uint8_t)y_);" : "SNES_PUSH16(y_);"; break;
        case Op::php: body = "SNES_PUSH(p_);"; break; /* the register as it is */
        case Op::phb: body = "SNES_PUSH(dbr_);"; break;
        case Op::phd: body = "SNES_PUSH((uint8_t)(d_ >> 8)); SNES_PUSH((uint8_t)d_);"; break;
        case Op::phk: body = "SNES_PUSH(k_);"; break;
        case Op::pla:
            body = mf ? "SNES_WR_A8(SNES_POP());" : "{ a_ = (uint16_t)SNES_POP16(); SNES_ZN16(a_); }";
            break;
        case Op::plx: body = xf ? "SNES_WR_X(SNES_POP());" : "{ x_ = (uint16_t)SNES_POP16(); SNES_ZN16(x_); }"; break;
        case Op::ply: body = xf ? "SNES_WR_Y(SNES_POP());" : "{ y_ = (uint16_t)SNES_POP16(); SNES_ZN16(y_); }"; break;
        case Op::plp:
            body = "{ const uint8_t v_ = SNES_POP(); p_ = e_ ? (uint8_t)(v_ | 0x30u) : v_;"
                   " if (SNES_XF) { x_ &= 0xFF; y_ &= 0xFF; } }";
            break;
        case Op::plb: body = "{ dbr_ = SNES_POP(); SNES_ZN8((uint8_t)dbr_); }"; break;
        case Op::pld: body = "{ d_ = (uint16_t)SNES_POP16(); SNES_ZN16(d_); }"; break;
        case Op::pea: body = "SNES_PUSH16(" + hex(in.o[0] | in.o[1] << 8, 4) + "u);"; break;
        case Op::pei: {
            const unsigned d = ctx_d(in.ctx);
            body = "SNES_PUSH16(SNES_RD(" + hex24((d + in.o[0]) & 0xFFFF) + "u) | SNES_RD(" +
                   hex24((uint16_t)(d + in.o[0] + 1)) + "u) << 8);";
            break;
        }
        case Op::per:
            body = "SNES_PUSH16((uint16_t)(" + hex((in.addr + 3) & 0xFFFF) + "u + " +
                   hex(in.o[0] | in.o[1] << 8, 4) + "u));";
            break;
        default: body = ""; break;
        }
        break;
    case Shape::block: {
        const std::string step = op == Op::mvp ? " - 1" : " + 1";
        o << "    { dbr_ = " << hex(in.o[0], 2) << "u;"
          << " SNES_WR((uint32_t)dbr_ << 16 | y_, SNES_RD("
          << hex24(uint32_t(in.o[1]) << 16) << "u | x_));"
          << " x_ = SNES_XF ? (uint8_t)(x_" << step << ") : (uint16_t)(x_" << step << ");"
          << " y_ = SNES_XF ? (uint8_t)(y_" << step << ") : (uint16_t)(y_" << step << ");"
          << debit(7) << " pc_ = --a_ == 0xFFFF ? " << hex(in.next & 0xFFFF)
          << " : " << hex(in.addr & 0xFFFF) << "; goto out; }\n";
        return;
    }
    case Shape::wai:
        /* the sleep spends the rest of the slice with pc past it, as the
         * interpreter; the frame's NMI lands at the dispatcher's boundary */
        o << "    { machine.cpu.waiting = 1; pc_ = " << hex(in.next & 0xFFFF) << ";" << debit(3) << " goto out; }\n";
        return;
    case Shape::stp:
        o << "    { machine.cpu.halted = 1; pc_ = " << hex(in.next & 0xFFFF) << ";" << debit(3) << " goto out; }\n";
        return;
    case Shape::flow:
        if (is_branch(op, m)) {
            if (self_jump) {
                /* BRA to itself: the interpreter's idle spin (snes_spin, 2
                 * cycles per lap), left with pc on the branch */
                spin(2);
                o << " { pc_ = " << hex(in.addr & 0xFFFF) << "; goto out; }\n";
                return;
            }
            static const char* cond[] = { "1", "!(p_ & SNES_P_N)", "(p_ & SNES_P_N)", "!(p_ & SNES_P_V)",
                                          "(p_ & SNES_P_V)", "!(p_ & SNES_P_C)", "(p_ & SNES_P_C)",
                                          "!(p_ & SNES_P_Z)", "(p_ & SNES_P_Z)" };
            const unsigned c = in.code == 0x80 ? 0 : ((in.code >> 4) + 1) / 2;
            unsigned taken = 3;
            if (ef) {
                const uint32_t t = in.addr + 2 + (uint32_t)(int8_t)in.o[0];
                if (((in.addr + 2) & 0xFF00u) != (t & 0xFF00u)) taken = 4;
            }
            if (opt_.port && (in.target & 0xFFFFu) <= (in.addr & 0xFFFFu)) {
                o << "    if (" << cond[c] << ") { ";
                if (port_wait_loop(in)) {
                    o << "SNES_PORT_WAIT(); pc_ = " << hex(in.target & 0xFFFF) << "; goto out; }\n";
                    return;
                }
                std::string back;
                if (!port_tail(in, in.target, back)) back = go(in, in.target);
                o << "SNES_PORT_TURN(" << hex(in.target & 0xFFFF) << "); " << back << " }\n";
                return;
            }
            o << "    if (" << cond[c] << ") {" << debit(taken);
            if (opt_.precise && !opt_.port) o << " if (budget <= 0) { pc_ = " << hex(in.target & 0xFFFF) << "; goto out; }";
            std::string tail;
            if (port_tail(in, in.target, tail))
                o << " " << tail << " }\n";
            else
                o << " " << go(in, in.target) << " }\n";
            o << debit(2);
            if (opt_.precise && !opt_.port) o << " if (budget <= 0) { pc_ = " << hex(in.next & 0xFFFF) << "; goto out; }";
            o << "\n";
            return;
        }
        if (op == Op::jmp && m == Mode::abs) {
            if (self_jump) {
                /* the idle loop the other runtimes spend at once
                 * (m0_idle.h): left with pc on it, as the interpreter;
                 * the MDR carries the fetch store's target high byte */
                spin(3);
                o << " { pc_ = " << hex(in.addr & 0xFFFF) << "; goto out; }\n";
                return;
            }
            o << debit(3);
            if (opt_.precise && !opt_.port) o << " if (budget <= 0) { pc_ = " << hex(in.target & 0xFFFF) << "; goto out; }";
            if (opt_.port && (in.target & 0xFFFFu) < (in.addr & 0xFFFFu))
                o << " SNES_PORT_TURN(" << hex(in.target & 0xFFFF) << ");";
            {
                std::string tail;
                if (port_tail(in, in.target, tail)) { o << "    { " << tail << " }\n"; return; }
            }
            o << " " << go(in, in.target) << "\n";
            return;
        }
        if (op == Op::jmp && m == Mode::rell) { /* BRL */
            o << debit(4);
            if (opt_.precise && !opt_.port) o << " if (budget <= 0) { pc_ = " << hex(in.target & 0xFFFF) << "; goto out; }";
            {
                std::string tail;
                if (port_tail(in, in.target, tail)) { o << "    { " << tail << " }\n"; return; }
            }
            o << " " << go(in, in.target) << "\n";
            return;
        }
        if (op == Op::jmp && m == Mode::ind) {
            /* the pointer sits in bank 0, not the program bank; 6502 page-wrap */
            o << "    { const uint16_t ptr_ = " << hex(in.o[0] | in.o[1] << 8) << ";"
              << " pc_ = (uint16_t)(SNES_RD(ptr_) |"
              << " SNES_RD((uint16_t)((ptr_ & 0xFF00u) | ((ptr_ + 1u) & 0xFFu))) << 8); }" << debit(5) << "\n"
              << "    goto dyn;\n";
            return;
        }
        if (op == Op::jmp && m == Mode::absx) {
            o << "    { const uint16_t ptr_ = (uint16_t)(" << hex(in.o[0] | in.o[1] << 8) << "u + "
              << (xf ? "(x_ & 0xFF)" : "x_") << ");"
              << " pc_ = (uint16_t)(SNES_RD((uint32_t)" << hex((uint32_t)ctx_k(in.ctx) << 16) << "u | ptr_) |"
              << " SNES_RD((uint32_t)" << hex((uint32_t)ctx_k(in.ctx) << 16)
              << "u | (uint16_t)(ptr_ + 1u)) << 8); }" << debit(6) << "\n"
              << "    goto dyn;\n";
            return;
        }
        if (op == Op::jmp && m == Mode::indlp) {
            /* the 24-bit pointer also sits in bank 0 */
            o << "    { const uint16_t ptr_ = " << hex(in.o[0] | in.o[1] << 8) << ";"
              << " const unsigned lo_ = SNES_RD(ptr_), hi_ = SNES_RD((uint16_t)(ptr_ + 1));"
              << " k_ = SNES_RD((uint16_t)(ptr_ + 2)); pc_ = (uint16_t)(lo_ | hi_ << 8); }" << debit(6) << "\n"
              << "    goto dyn;\n";
            return;
        }
        if (op == Op::jml) {
            const bool far = (in.target >> 16) != ctx_k(in.ctx);
            o << debit(4);
            if (opt_.precise && !opt_.port)
                o << " if (budget <= 0) " << (far ? "{ k_ = " + hex(in.target >> 16, 2) + "; pc_ = " +
                                                       hex(in.target & 0xFFFF) + "; goto out; }"
                                                  : "{ pc_ = " + hex(in.target & 0xFFFF) + "; goto out; }");
            {
                std::string tail;
                if (port_tail(in, in.target, tail)) { o << "    { " << tail << " }\n"; return; }
            }
            o << " " << go(in, in.target) << "\n";
            return;
        }
        if (op == Op::jsr && m == Mode::abs) {
            const unsigned ret = unsigned(in.addr & 0xFFFF) + 2;
            /* the pushes update the open-bus MDR, the low return byte last */
            o << "    SNES_PUSH16(" << hex(ret) << "u);" << debit(6);
            if (opt_.precise && !opt_.port) o << " if (budget <= 0) { pc_ = " << hex(in.target & 0xFFFF) << "; goto out; }";
            auto ti = ins_.find(Key{in.target, in.ctx});
            auto bi = ins_.find(Key{in.next, in.ctx});
            if (ti != ins_.end() && ti->second.label && ti->second.region != in.region &&
                (opt_.port || region_margin_[ti->second.region] <= region_margin_[in.region])) {
                const bool local = bi != ins_.end() && bi->second.label && bi->second.region == in.region;
                o << "\n    /* direct call to translated function */\n"
                  << "    if (snes_gen_depth < M0_CALL_DEPTH) { SNES_SAVE(); machine.cpu.pc = " << hex(in.target & 0xFFFF)
                  << "; snes_gen_depth++; budget = r_" << ti->second.region << "(budget, " << ti->second.local
                  << "); snes_gen_depth--; if (budget > 0 && SNES_RESUMED(" << hex(in.next & 0xFFFF) << ", "
                  << hex64(in.ctx) << ")) { ";
                if (local) o << "SNES_RELOAD(); goto L_" << hex(in.next, 6) << "; ";
                else o << "return budget; ";
                o << "} return budget; }\n";
                o << "    " << go(in, in.target) << "\n";
                return;
            }
            o << " " << go(in, in.target) << "\n";
            return;
        }
        if (op == Op::jsl) {
            const unsigned ret = unsigned(in.addr & 0xFFFF) + 3;
            const bool far = (in.target >> 16) != ctx_k(in.ctx);
            o << "    SNES_PUSH(k_); SNES_PUSH16(" << hex(ret) << "u);" << debit(8);
            if (opt_.precise && !opt_.port)
                o << " if (budget <= 0) " << (far ? "{ k_ = " + hex(in.target >> 16, 2) + "; pc_ = " +
                                                       hex(in.target & 0xFFFF) + "; goto out; }"
                                                  : "{ pc_ = " + hex(in.target & 0xFFFF) + "; goto out; }");
            const uint64_t tctx = ctx_with_k(in.ctx, in.target >> 16);
            auto ti = ins_.find(Key{in.target, tctx});
            auto bi = ins_.find(Key{in.next, in.ctx});
            if (ti != ins_.end() && ti->second.label && ti->second.region != in.region &&
                (opt_.port || region_margin_[ti->second.region] <= region_margin_[in.region])) {
                const bool local = bi != ins_.end() && bi->second.label && bi->second.region == in.region;
                o << "\n    /* direct long call to translated function */\n"
                  << "    if (snes_gen_depth < M0_CALL_DEPTH) { SNES_SAVE(); machine.cpu.k = "
                  << hex(in.target >> 16, 2) << "; machine.cpu.pc = " << hex(in.target & 0xFFFF)
                  << "; snes_gen_depth++; budget = r_" << ti->second.region << "(budget, " << ti->second.local
                  << "); snes_gen_depth--; if (budget > 0 && SNES_RESUMED(" << hex(in.next & 0xFFFF) << ", "
                  << hex64(in.ctx) << ")) { ";
                if (local)
                    o << "SNES_RELOAD(); goto L_" << hex(in.next, 6) << "; } return budget; }\n";
                else
                    o << "return budget; } return budget; }\n";
                o << "    " << go(in, in.target) << "\n";
                return;
            }
            o << " " << go(in, in.target) << "\n";
            return;
        }
        if (op == Op::jsr && m == Mode::absx) {
            /* the pointer table sits in the program bank, not DBR */
            o << "    { const uint16_t ptr_ = (uint16_t)(" << hex(in.o[0] | in.o[1] << 8) << "u + "
              << (xf ? "(x_ & 0xFF)" : "x_") << ");"
              << " const unsigned lo_ = SNES_RD((uint32_t)" << hex((uint32_t)ctx_k(in.ctx) << 16) << "u | ptr_);"
              << " SNES_PUSH16(" << hex(unsigned(in.addr & 0xFFFF) + 2) << "u);"
              << " pc_ = (uint16_t)(lo_ | SNES_RD((uint32_t)" << hex((uint32_t)ctx_k(in.ctx) << 16)
              << "u | (uint16_t)(ptr_ + 1u)) << 8); }" << debit(8) << "\n"
              << "    goto dyn;\n";
            return;
        }
        if (op == Op::rts) {
            if (opt_.port) o << "    /* direct return */";
            o << "    { const unsigned w_ = SNES_POP16(); pc_ = (uint16_t)(w_ + 1u); }" << debit(6) << "\n"
              << "    goto dyn;\n";
            return;
        }
        if (op == Op::rtl) {
            o << "    { const unsigned w_ = SNES_POP16(); k_ = SNES_POP(); pc_ = (uint16_t)(w_ + 1u); }" << debit(6) << "\n"
              << "    goto dyn;\n";
            return;
        }
        if (op == Op::rti) {
            o << "    { const uint8_t v_ = SNES_POP(); p_ = e_ ? (uint8_t)(v_ | 0x30u) : v_;"
              << " if (SNES_XF) { x_ &= 0xFF; y_ &= 0xFF; }"
              << " const unsigned w_ = SNES_POP16(); pc_ = (uint16_t)w_;"
              << " if (!e_) k_ = SNES_POP(); }" << debit(ef ? 6 : 7) << "\n"
              << "    goto dyn;\n";
            return;
        }
        if (op == Op::brk || op == Op::cop) {
            const unsigned vector = op == Op::brk ? (ef ? 0xFFFE : 0xFFE6) : (ef ? 0xFFF4 : 0xFFE4);
            o << "    { pc_ = (uint16_t)(" << hex(unsigned(in.addr & 0xFFFF) + 2) << "u);"
              << " if (!e_) SNES_PUSH(k_); SNES_PUSH16(pc_); SNES_PUSH((uint8_t)(e_ ? (p_ | 0x30u) : p_));"
              << " p_ |= SNES_P_I; p_ &= (uint8_t)~SNES_P_D;"
              << " k_ = 0;"
              << " if (e_) s_ = (uint16_t)(0x0100u | (s_ & 0xFF));"
              << " pc_ = (uint16_t)(SNES_RD(" << hex(vector) << "u) | SNES_RD(" << hex(vector + 1) << "u) << 8); }"
              << debit(ef ? 7 : 8) << "\n"
              << "    goto dyn;\n";
            return;
        }
        break;
    default:
        o << "    { pc_ = " << hex24(in.addr) << "; goto out; }\n";
        return;
    }
    /* the page-cross penalties of the indexed reads: a constant when the
     * context knows the width is 16-bit, a runtime condition otherwise.
     * The (dp),Y and (sr,S),Y forms read their base inside the body's
     * braces: theirs adjusts inside. */
    if ((in.info.pen & P_CROSS_Y) && m == Mode::indy)
        body += " " + cross(in, "w_", "y_");
    o << "    { " << pre << body;
    o << debit(cyc);
    o << " }";
    if (in.info.pen & P_CROSS_X) o << " " << cross(in, hex(in.o[0] | in.o[1] << 8).c_str(), "x_");
    else if ((in.info.pen & P_CROSS_Y) && m != Mode::indy)
        o << " " << cross(in, hex(in.o[0] | in.o[1] << 8).c_str(), "y_");
    if (io)
        o << " if (machine.mdma_mask) { pc_ = " << hex(in.next & 0xFFFF) << "; goto out; }";
    if (opt_.precise && !opt_.port) {
        o << " if (budget <= 0) { pc_ = " << hex(in.next & 0xFFFF) << "; goto out; }";
        if (io) {
            /* the dispatcher has only the interrupt lines to look at: a
             * region that runs on into its next instruction leaves when one
             * is up, the others always */
            if (in.falls && !in.breaks && after.empty()) o << " if (SNES_LINE_UP())";
            o << " { pc_ = " << hex(in.next & 0xFFFF) << "; goto out; }";
        }
        /* CLI and REP #$04 unmask a line already up: the interpreter takes
         * it before the next instruction */
        if (!io && (in.code == 0x58 || (in.code == 0xC2 && (in.o[0] & 4))))
            o << " if (machine.cpu.irq_line && !(p_ & SNES_P_I)) { pc_ = " << hex(in.next & 0xFFFF)
              << "; goto out; }";
    }
    if (!after.empty()) o << " " << after;
    o << "\n";
}

/* The echo handshake is independent of the command vocabulary. Require
 * an exact CMP A,port0 / BNE back in the same 8-bit context. */
bool Emitter::sound_ack(uint32_t addr, uint64_t ctx) const {
    if (!opt_.port || (ctx_dbr(ctx) & 0x40) || (addr & 0xffff) > 0xfffb)
        return false;
    auto c = ins_.find(Key{addr, ctx}), b = ins_.find(Key{addr + 3, ctx});
    if (c == ins_.end() || b == ins_.end()) return false;
    const Ins& cmp = c->second;
    const Ins& br = b->second;
    return !br.dynamic && cmp.code == 0xcd && cmp.o[0] == 0x40 &&
           cmp.o[1] == 0x21 && br.code == 0xd0 && br.target == addr;
}

// Keep the sound mailbox, read-to-clear status and indirect I/O on the
// live bus. A RAM poll may yield; an unknown address uses SNES_PORT_TURN.
const char* Emitter::port_wait_loop(const Ins& br) const {
    namespace pat = m0::patterns;
    constexpr unsigned A = 1, X = 2, Y = 4;
    pat::Loop loop;
    loop.register_wait = true;
    uint32_t at = br.target;
    while (at != br.addr) {
        if (loop.body.size() >= 15) return nullptr;
        auto p = ins_.find(Key{at, br.ctx});
        if (p == ins_.end()) return nullptr;
        const Ins& in = p->second;
        if (!in.falls || in.breaks || (in.dynamic && at != br.target)) return nullptr;
        pat::Ins d;
        d.at = at;
        const Op op = in.info.op;
        const bool index = op == Op::ldx || op == Op::ldy || op == Op::cpx || op == Op::cpy;
        switch (op) {
        case Op::lda: case Op::ldx: case Op::ldy:
            d.reg_write = op == Op::lda ? A : op == Op::ldx ? X : Y;
            d.alu = pat::Alu::copy;
            break;
        case Op::and_: case Op::ora: case Op::eor:
            d.reg_read = d.reg_write = A;
            d.alu = op == Op::eor ? pat::Alu::other : pat::Alu::logic;
            break;
        case Op::cmp: case Op::cpx: case Op::cpy: case Op::bit:
            d.reg_read = op == Op::cpx ? X : op == Op::cpy ? Y : A;
            d.alu = pat::Alu::compare;
            break;
        default: return nullptr;
        }
        if (in.info.mode != Mode::imm) {
            auto& m = d.mem[0];
            m.read = true;
            m.width = (index ? ctx_x(in.ctx) : ctx_m(in.ctx)) ? 1 : 2;
            switch (in.info.mode) {
            case Mode::dp: m.address = (ctx_d(in.ctx) + in.o[0]) & 0xffff; break;
            case Mode::abs: m.address = ctx_dbr(in.ctx) << 16 | in.o[0] | in.o[1] << 8; break;
            case Mode::long_: m.address = in.o[0] | in.o[1] << 8 | in.o[2] << 16; break;
            default: return nullptr;
            }
            const unsigned last = m.address + m.width - 1;
            if ((m.address >= 0x7e0000 && last <= 0x7fffff) ||
                (!(m.address & 0x400000) && (m.address & 0xffff) + m.width <= 0x2000))
                m.nature = pat::Nature::ram;
            /* the sound ports and the PPU status flags change with time
             * alone: they must not burn the turn budget of SNES_PORT_TURN */
            else if (!(m.address & 0x400000) &&
                     (((m.address & 0xffff) >= 0x2140 && (last & 0xffff) <= 0x217f) ||
                      ((m.address & 0xffff) >= 0x4210 && (last & 0xffff) <= 0x4212)))
                m.nature = pat::Nature::device_timed;
            else return nullptr;
        }
        loop.body.push_back(d);
        at = (at & 0xFF0000u) | (in.next & 0xFFFFu);
    }
    pat::Ins end;
    end.at = br.addr;
    end.target = br.target;
    end.flow = br.code == 0x80 ? pat::Flow::jump : pat::Flow::cond;
    loop.body.push_back(end);
    const pat::Kind kind = pat::inspect(loop, "65816", br.ctx).kind;
    if (kind == pat::Kind::wait_event) return "wait_event";
    /* a port or PPU status poll is no proof: the port only needs to give the
     * slice back so that the other side runs (the plan's may_wait) */
    return kind == pat::Kind::wait_timed ? "may_wait" : nullptr;
}

void Emitter::emit_region(std::ostream& out, int r) {
    std::ostringstream o;
    const auto& keys = regions_[size_t(r)];
    /* A variable-length record walk advances a 16-bit pointer with
     * ADC dp / STA dp / BCC back. Charge the walk even when coverage
     * starts inside it. Never extend across exits or context changes. */
    std::vector<bool> timed(keys.size());
    if (opt_.port) {
        /* Preserve the time spent setting up mailbox arguments before
         * the command strobe. Stop at unrelated operations. */
        for (size_t j = 0; j < keys.size(); ++j) {
            const Ins& send = ins_.at(keys[j]);
            if (!sound_send(send) || send.o[0] == 0x40) continue;
            timed[j] = true;
            for (size_t k = j; k; --k) {
                const Ins& step = ins_.at(keys[k - 1]);
                if (step.ctx != send.ctx || step.next != keys[k].pc ||
                    step.breaks || !step.falls) break;
                if (step.code != 0xc8 && step.code != 0xaa && step.code != 0xb7 &&
                    step.code != 0xe0 && step.code != 0xa9 && step.code != 0x2a) break;
                timed[k - 1] = true;
            }
        }
        for (size_t j = 2; j < keys.size(); ++j) {
            const Ins& br = ins_.at(keys[j]);
            const Ins& add = ins_.at(keys[j - 2]);
            const Ins& store = ins_.at(keys[j - 1]);
            if (br.code != 0x90 || br.dynamic || ctx_m(br.ctx) || br.target > add.addr ||
                add.code != 0x65 || store.code != 0x85 || add.next != store.addr ||
                store.next != br.addr) continue;
            for (size_t pos = j + 1; pos > 0; --pos) {
                const Ins& step = ins_.at(keys[pos - 1]);
                if (step.addr < br.target || step.ctx != br.ctx ||
                    step.breaks || !step.falls || (pos <= j && step.next != keys[pos].pc))
                    break;
                /* Keep alternate entries, but only walk back over direct
                 * page arithmetic, pointer loads and a forward zero exit. */
                if (pos <= j && step.code != 0x18 && step.code != 0x65 &&
                    step.code != 0x85 && step.code != 0xa5 && step.code != 0xa7 &&
                    step.code != 0xc6 && step.code != 0xe6 &&
                    !(step.code == 0xf0 && step.target > br.addr))
                    break;
                timed[pos - 1] = true;
            }
        }
    }
    o << "\nstatic int32_t r_" << r << "(int32_t budget, unsigned entry) {\n"
      << "    SNES_LOAD();\n    int ni;\n    switch (entry) {\n";
    for (const Key& k : keys) {
        const Ins& in = ins_.at(k);
        if (in.label) {
            char b[16];
            snprintf(b, sizeof b, "%u", in.local);
            o << "    case " << b << ": goto L_" << hex(in.addr, 6) << ";\n";
        }
    }
    o << "    default: __builtin_unreachable();\n    }\n";
    for (size_t i = 0; i < keys.size(); i++) {
        const Ins& in = ins_.at(keys[i]);
        if (in.label) {
            o << "L_" << hex(in.addr, 6) << ":";
            if (!opt_.precise && !opt_.port) o << " if (budget <= 0) { pc_ = " << hex(in.addr) << "; goto out; }";
            o << "\n";
        }
        if (timed[i]) {
            out << o.str();
            o.str("");
            out << "    if (budget <= " << max_cost(in) / 6
                << ") { snes_port_step_pending = 1; pc_ = "
                << hex(in.addr & 0xffff) << "; goto out; }\n";
            opt_.port = sound_send(in);
            emit_ins(out, in);
            opt_.port = true;
            if (i + 1 == keys.size()) o << "    " << go(in, in.next) << "\n";
            continue;
        }
        /* Long WRAM clears and indexed byte copies can span several frames.
         * Charge the final untaken branch too and respect event boundaries. */
        size_t tail = 0;
        if (opt_.port && in.label && !ctx_x(in.ctx)) {
            if (in.code == 0x9e && !in.o[0] && !in.o[1] && !ctx_m(in.ctx) &&
                (ctx_dbr(in.ctx) & 0xfe) == 0x7e && i + 3 < keys.size() &&
                ins_.at(keys[i + 1]).code == 0xe8 && ins_.at(keys[i + 2]).code == 0xe8)
                tail = 3;
            if (in.code == 0xbf && ctx_m(in.ctx) && i + 4 < keys.size()) {
                const Ins& store = ins_.at(keys[i + 1]);
                if (store.code == 0x9f && (store.o[2] & 0xfe) == 0x7e &&
                    ins_.at(keys[i + 2]).code == 0xe8 && ins_.at(keys[i + 3]).code == 0xe0)
                    tail = 4;
            }
        }
        if (tail) {
            const Ins& br = ins_.at(keys[i + tail]);
            bool contiguous = true;
            for (size_t j = i + 1; j <= i + tail; ++j) {
                const Ins& step = ins_.at(keys[j]);
                contiguous &= step.ctx == in.ctx && step.addr == ins_.at(keys[j - 1]).next;
            }
            if (contiguous && br.code == 0xd0 && !br.dynamic && br.target == in.addr) {
                out << o.str();
                o.str("");
                opt_.port = false;
                for (size_t j = 0; j <= tail; ++j) {
                    const Ins* step = &ins_.at(keys[i + j]);
                    if (step != &in && step->label)
                        out << "L_" << hex(step->addr, 6) << ":\n";
                    out << "    if (budget <= " << max_cost(*step) / 6
                        << ") { snes_port_step_pending = 1; pc_ = "
                        << hex(step->addr & 0xffff) << "; goto out; }\n";
                    emit_ins(out, *step);
                }
                opt_.port = true;
                i += tail;
                if (i + 1 == keys.size()) o << "    " << go(br, br.next) << "\n";
                continue;
            }
        }
        if (i + 1 < keys.size() && sound_ack(in.addr, in.ctx)) {
            const Ins& br = ins_.at(keys[i + 1]);
            const bool last = i + 2 == keys.size();
            /* Keep independent branch entries and DMA boundaries intact. */
            if (!br.label && br.addr == in.addr + 3 && br.ctx == in.ctx &&
                (last || (ins_.at(keys[i + 2]).addr == br.next && ins_.at(keys[i + 2]).ctx == in.ctx))) {
                const bool cross = ctx_e(in.ctx) && ((br.next ^ in.addr) & 0xff00u);
                o << "    SNES_SOUND_ACK(" << hex24(in.addr) << "u, "
                  << hex24((uint32_t(ctx_dbr(in.ctx)) << 16) | 0x2140) << "u, "
                  << (ctx_m(in.ctx) ? 0 : 1) << ", " << max_cost(in) / 6 << ", " << max_cost(br) / 6 << ", " << (cross ? 4 : 3) << ");\n";
                if (last) o << "    " << go(br, br.next) << "\n";
                ++i;
                continue;
            }
        }
        emit_ins(o, in);
        /* the region's last instruction falls into the next one's place
         * (the branches' not-taken path and the return sites included;
         * the exits and the breaks never fall).  A breaks instruction the
         * walk keeps falling from (a context change: SEP/REP/XCE/PLB/PLD/
         * PLP/TCD/MVN) hands the pc to the dispatcher explicitly — its
         * body never touches pc_, and falling into out: would save the
         * region's entry pc and re-run the whole region. */
        if (i + 1 == keys.size() && in.falls && !in.breaks)
            o << "    " << go(in, in.next) << "\n";
        else if (i + 1 == keys.size() && in.breaks && in.falls)
            o << "    pc_ = " << hex(in.next & 0xFFFF) << "; goto out;\n";
    }
    o << "out:\n    SNES_SAVE(); machine.cpu.pc = pc_; return budget;\n"
      << "chain:\n    SNES_SAVE(); machine.cpu.pc = pc_; snes_gen_next = ni; return budget;\n"
      << "dyn:\n    SNES_SAVE(); machine.cpu.pc = pc_; return budget;\n}\n";
    out << o.str();
}

std::string Emitter::run(const std::vector<CoverageEntry>& coverage, EmitStats& stats) {
    select(coverage, stats);
    plan();
    region_margin_.assign(regions_.size(), 0);
    for (size_t r = 0; r < regions_.size(); r++) {
        if (opt_.precise) {
            /* precise mode checks the budget after every instruction */
            for (const Key& k : regions_[r])
                region_margin_[r] = std::max(region_margin_[r], max_cost(ins_.at(k)));
        } else {
            /* fast mode checks the budget only at labels: the window margin
             * must cover the whole straight-line segment between two checks
             * so the region cannot cross a bus event before returning */
            unsigned segment = 0;
            for (const Key& k : regions_[r]) {
                const Ins& in = ins_.at(k);
                if (in.label) {
                    region_margin_[r] = std::max(region_margin_[r], segment);
                    segment = 0;
                }
                segment += max_cost(in);
            }
            region_margin_[r] = std::max(region_margin_[r], segment);
        }
    }
    if (opt_.port) {
        for (const auto& [key, in] : ins_) {
            (void)key;
            if (is_branch(in.info.op, in.info.mode) && in.has_target && in.target == in.addr) {
                stats.waits++;
                char row[80];
                std::snprintf(row, sizeof row, "%06x -> %06x self-branch", in.addr, in.target);
                stats.wait_rows.emplace_back(row);
            } else if (is_branch(in.info.op, in.info.mode) && in.has_target &&
                       in.target < in.addr && port_wait_loop(in)) {
                const char* label = port_wait_loop(in);
                stats.waits++;
                char row[80];
                std::snprintf(row, sizeof row, "%06x -> %06x %s", in.addr, in.target, label);
                stats.wait_rows.emplace_back(row);
            } else if (in.info.op == Op::jmp && in.info.mode == Mode::abs &&
                       in.has_target && (in.target & 0xFFFFu) == (in.addr & 0xFFFFu)) {
                stats.waits++;
                char row[80];
                std::snprintf(row, sizeof row, "%06x -> %06x self-jmp", in.addr, in.target);
                stats.wait_rows.emplace_back(row);
            }
        }
    }
    std::ostringstream o;
    o << "/* Generated by m0recomp --system snes" << (opt_.port ? " --snes-port" : "")
      << (opt_.precise ? " --meta-precise" : "")
      << ". Do not edit." << (opt_.port ? "\n * True port: direct C calls and returns, constant registers resolved, waits to events." : "")
      << " */\n"
      << "#define SNES_GEN_IMPL\n"
      << "#include \"snes_gen.h\"\n"
      << m0::call_depth_define() << "\n"
      << "#pragma GCC diagnostic ignored \"-Wunused-label\"\n"
      << "#pragma GCC diagnostic ignored \"-Wunused-variable\"\n"
      << "#pragma GCC diagnostic ignored \"-Wunused-but-set-variable\"\n"
      << "static unsigned snes_gen_depth;\n"
      << "#if defined(__arm__) && !defined(SNES_GEN_O2)\n"
      << "#pragma GCC optimize(\"Os\") /* a fifth smaller than -O2 on Thumb-1 */\n"
      << "#endif\n\n"
      << "/* the next entry a region left for the dispatcher (checked against pc and context) */\n"
      << "static int snes_gen_next = -1;\n"
      << "const int snes_gen_precise = " << (opt_.precise ? 1 : 0) << ";\n"
      << "const int snes_gen_portage = " << (opt_.port ? 1 : 0) << ";\n";
    /* noinline: one function per region, called by the dispatcher only */
    for (size_t r = 0; r < regions_.size(); r++)
        o << "static int32_t r_" << r << "(int32_t budget, unsigned entry) __attribute__((noinline));\n";
    for (size_t r = 0; r < regions_.size(); r++) emit_region(o, int(r));

    std::vector<const Ins*> entries;
    for (const auto& [key, in] : ins_)
        if (in.label) entries.push_back(&in);
    stats.regions = regions_.size();
    stats.entries = entries.size();
    const size_t count = std::max<size_t>(entries.size(), 1);
    o << "\nstatic const snes_region_fn region_fn[" << std::max<size_t>(regions_.size(), 1) << "] = {";
    for (size_t r = 0; r < regions_.size(); r++) o << (r % 8 ? " " : "\n    ") << "r_" << r << ",";
    if (regions_.empty()) o << "0";
    o << "\n};\nstatic const uint32_t entry_pc[" << count << "] = {";
    for (size_t i = 0; i < entries.size(); i++) o << (i % 12 ? " " : "\n    ") << hex24(entries[i]->addr) << "u,";
    if (entries.empty()) o << "0";
    o << "\n};\nstatic const uint64_t entry_ctx[" << count << "] = {";
    for (size_t i = 0; i < entries.size(); i++) o << (i % 4 ? " " : "\n    ") << hex64(entries[i]->ctx) << ",";
    if (entries.empty()) o << "0";
    /* 16-bit tables unless a large walk (or the sweep) outgrows them */
    const bool wide = entries.size() >= 0xFFFF || regions_.size() > 0xFFFF;
    const char* index_type = wide ? "uint32_t" : "uint16_t";
    const char* empty = wide ? "0xFFFFFFFFu" : "0xFFFFu";
    o << "\n};\nstatic const " << index_type << " entry_region[" << count << "] = {";
    for (size_t i = 0; i < entries.size(); i++) o << (i % 16 ? " " : "\n    ") << entries[i]->region << ",";
    if (entries.empty()) o << "0";
    o << "\n};\nstatic const uint16_t entry_local[" << count << "] = {";
    for (size_t i = 0; i < entries.size(); i++) o << (i % 16 ? " " : "\n    ") << entries[i]->local << ",";
    if (entries.empty()) o << "0";
    /* a port debits nothing inside a region, so no room has to be left before an event */
    o << "\n};\nstatic const uint32_t region_margin[" << std::max<size_t>(regions_.size(), 1) << "] = {";
    for (size_t r = 0; r < regions_.size(); r++)
        o << (r % 12 ? " " : "\n    ") << (opt_.port ? 0u : region_margin_[r]) << "u,";
    if (regions_.empty()) o << "0";
    o << "\n};\nstatic const uint32_t entry_margin[" << count << "] = {";
    for (size_t i = 0; i < entries.size(); i++)
        o << (i % 12 ? " " : "\n    ") << (opt_.port ? 0u : max_cost(*entries[i])) << "u,";
    if (entries.empty()) o << "0";
    /* open addressing over (K:PC, context), twice as many slots as
     * entries: one multiply and usually one probe */
    unsigned bits = 4;
    while ((size_t(1) << bits) < entries.size() * 2) bits++;
    const size_t slots = size_t(1) << bits;
    auto slot_of = [&](uint32_t pc, uint64_t ctx) {
        const uint64_t h64 = uint64_t(pc) * 0x9E3779B97F4A7C15ull + ctx * 0xFF51AFD7ED558CCDull;
        return unsigned((uint32_t(h64) ^ uint32_t(h64 >> 32)) >> (32 - bits));
    };
    std::vector<uint32_t> slot(slots, 0xFFFFFFFFu);
    for (size_t i = 0; i < entries.size(); i++) {
        unsigned h = slot_of(entries[i]->addr, entries[i]->ctx);
        while (slot[h] != 0xFFFFFFFFu) h = (h + 1) & (slots - 1);
        slot[h] = uint32_t(i);
    }
    o << "\n};\nstatic const " << index_type << " entry_slot[" << slots << "] = {";
    for (size_t i = 0; i < slots; i++)
        o << (i % 12 ? " " : "\n    ") << (slot[i] == 0xFFFFFFFFu ? std::string(empty) : hex(slot[i])) << ",";
    o << "\n};\n\n"
      << "int snes_gen_lookup(uint32_t pc24, uint64_t ctx) {\n"
      << "    const int hint = snes_gen_next;\n"
      << "    if (hint >= 0 && entry_pc[hint] == pc24 && entry_ctx[hint] == ctx) return hint;\n"
      << "    const uint64_t h64 = (uint64_t)pc24 * 0x9E3779B97F4A7C15ull + ctx * 0xFF51AFD7ED558CCDull;\n"
      << "    unsigned h = ((uint32_t)h64 ^ (uint32_t)(h64 >> 32)) >> " << (32 - bits) << ";\n"
      << "    for (;;) {\n"
      << "        const unsigned i = entry_slot[h];\n"
      << "        if (i == " << empty << ") return -1;\n"
      << "        if (entry_pc[i] == pc24 && entry_ctx[i] == ctx) return (int)i;\n"
      << "        h = (h + 1u) & " << (slots - 1) << "u;\n"
      << "    }\n}\n\n"
      << "int32_t snes_gen_enter(int entry, int32_t budget) {\n"
      << "    return region_fn[entry_region[entry]](budget, entry_local[entry]);\n}\n\n"
      << "unsigned snes_gen_margin(int entry) {\n"
      << "    return region_margin[entry_region[entry]];\n}\n"
      << "unsigned snes_gen_entry_margin(int entry) {\n"
      << "    return entry_margin[entry];\n}\n";
    /* every translated instruction, entry or not: what the interpreter runs
     * of them around a bus event is not a miss.  Only the reporting reads it. */
    std::vector<std::pair<uint32_t, uint64_t>> covered;
    for (const auto& [key, in] : ins_) covered.emplace_back(in.addr, in.ctx);
    std::sort(covered.begin(), covered.end());
    o << "\n#if defined(SNES_NATIVE) || defined(SNES_TRACE)\nstatic const uint32_t covered_pc[" << std::max<size_t>(covered.size(), 1) << "] = {";
    for (size_t i = 0; i < covered.size(); i++) o << (i % 12 ? " " : "\n    ") << hex24(covered[i].first) << "u,";
    if (covered.empty()) o << "0";
    o << "\n};\nstatic const uint64_t covered_ctx[" << std::max<size_t>(covered.size(), 1) << "] = {";
    for (size_t i = 0; i < covered.size(); i++) o << (i % 4 ? " " : "\n    ") << hex64(covered[i].second) << ",";
    if (covered.empty()) o << "0";
    o << "\n};\n#endif\n"
      << "int snes_gen_covers(uint32_t pc24, uint64_t ctx) {\n"
      << "#if defined(SNES_NATIVE) || defined(SNES_TRACE)\n"
      << "    size_t lo = 0, hi = " << covered.size() << "u;\n"
      << "    while (lo < hi) {\n"
      << "        const size_t mid = lo + (hi - lo) / 2;\n"
      << "        if (covered_pc[mid] < pc24 || (covered_pc[mid] == pc24 && covered_ctx[mid] < ctx)) lo = mid + 1;\n"
      << "        else hi = mid;\n"
      << "    }\n"
      << "    return lo < " << covered.size() << "u && covered_pc[lo] == pc24 && covered_ctx[lo] == ctx;\n"
      << "#else\n    (void)pc24; (void)ctx;\n    return 0;\n#endif\n}\n";
    return o.str();
}

} // namespace

std::string emit_code(const std::vector<uint8_t>& rom, const std::vector<CoverageEntry>& coverage,
                      const EmitOptions& options, EmitStats& stats) {
    Emitter e(rom, options);
    return e.run(coverage, stats);
}

} // namespace m0boy::snes
