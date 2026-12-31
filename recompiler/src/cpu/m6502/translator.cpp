/* 6502-family -> C region translator: shared core.
 *
 * The two dialect tables below are the single source of the instruction
 * metadata: the NES table is the documented 6502 with the NES cycle counts
 * and page-cross penalties, the HuC6280 table adds the 65C02/6280 forms,
 * removes the page-cross penalties and carries the mednafen-derived cycle
 * counts.  Everything after the table is platform-independent except the
 * strings the Platform hooks emit. */
#include "m0boy/cpu/regions.h"
#include "m0boy/cpu/m6502/translator.h"

#include <unordered_map>
#include <algorithm>
#include <cstdio>
#include <sstream>

namespace m0boy::m6502tr {

namespace {

unsigned length_of(Mode m) {
    switch (m) {
    case Mode::imp: case Mode::acc: return 1;
    case Mode::abs: case Mode::absx: case Mode::absy: case Mode::ind: return 3;
    case Mode::tst_abs: case Mode::tst_absx: return 4;
    case Mode::block: return 7;
    default: return 2;
    }
}

const std::vector<OpInfo>& nes_table() {
    static const std::vector<OpInfo> t = [] {
        std::vector<OpInfo> v(256);
        auto set = [&](unsigned code, Op op, Mode mode, unsigned cycles, bool cross = false) {
            v[code] = { op, Shape::none, mode, uint8_t(cycles), uint8_t(length_of(mode)), cross };
        };
        auto group = [&](Op op, Shape shape, unsigned imm, unsigned zp, unsigned zpx, unsigned ab,
                         unsigned abx, unsigned aby, unsigned izx, unsigned izy) {
            v[imm] = { op, shape, Mode::imm, 2, 2, false };
            v[zp] = { op, shape, Mode::zp, 3, 2, false };
            v[zpx] = { op, shape, Mode::zpx, 4, 2, false };
            v[ab] = { op, shape, Mode::abs, 4, 3, false };
            v[abx] = { op, shape, Mode::absx, 4, 3, true };
            v[aby] = { op, shape, Mode::absy, 4, 3, true };
            v[izx] = { op, shape, Mode::izx, 6, 2, false };
            v[izy] = { op, shape, Mode::izy, 5, 2, true };
        };
        group(Op::lda, Shape::load, 0xA9, 0xA5, 0xB5, 0xAD, 0xBD, 0xB9, 0xA1, 0xB1);
        group(Op::adc, Shape::arith, 0x69, 0x65, 0x75, 0x6D, 0x7D, 0x79, 0x61, 0x71);
        group(Op::sbc, Shape::arith, 0xE9, 0xE5, 0xF5, 0xED, 0xFD, 0xF9, 0xE1, 0xF1);
        group(Op::ora, Shape::logic, 0x09, 0x05, 0x15, 0x0D, 0x1D, 0x19, 0x01, 0x11);
        group(Op::and_, Shape::logic, 0x29, 0x25, 0x35, 0x2D, 0x3D, 0x39, 0x21, 0x31);
        group(Op::eor, Shape::logic, 0x49, 0x45, 0x55, 0x4D, 0x5D, 0x59, 0x41, 0x51);
        group(Op::cmp, Shape::cmp, 0xC9, 0xC5, 0xD5, 0xCD, 0xDD, 0xD9, 0xC1, 0xD1);
        set(0xA2, Op::ldx, Mode::imm, 2); set(0xA6, Op::ldx, Mode::zp, 3); set(0xB6, Op::ldx, Mode::zpy, 4);
        set(0xAE, Op::ldx, Mode::abs, 4); set(0xBE, Op::ldx, Mode::absy, 4, true);
        set(0xA0, Op::ldy, Mode::imm, 2); set(0xA4, Op::ldy, Mode::zp, 3); set(0xB4, Op::ldy, Mode::zpx, 4);
        set(0xAC, Op::ldy, Mode::abs, 4); set(0xBC, Op::ldy, Mode::absx, 4, true);
        set(0x85, Op::sta, Mode::zp, 3); set(0x95, Op::sta, Mode::zpx, 4); set(0x8D, Op::sta, Mode::abs, 4);
        set(0x9D, Op::sta, Mode::absx, 5); set(0x99, Op::sta, Mode::absy, 5);
        set(0x81, Op::sta, Mode::izx, 6); set(0x91, Op::sta, Mode::izy, 6);
        set(0x86, Op::stx, Mode::zp, 3); set(0x96, Op::stx, Mode::zpy, 4); set(0x8E, Op::stx, Mode::abs, 4);
        set(0x84, Op::sty, Mode::zp, 3); set(0x94, Op::sty, Mode::zpx, 4); set(0x8C, Op::sty, Mode::abs, 4);
        set(0xE0, Op::cpx, Mode::imm, 2); set(0xE4, Op::cpx, Mode::zp, 3); set(0xEC, Op::cpx, Mode::abs, 4);
        set(0xC0, Op::cpy, Mode::imm, 2); set(0xC4, Op::cpy, Mode::zp, 3); set(0xCC, Op::cpy, Mode::abs, 4);
        set(0x24, Op::bit, Mode::zp, 3); set(0x2C, Op::bit, Mode::abs, 4);
        auto shift = [&](Op op, unsigned acc, unsigned zp, unsigned zpx, unsigned ab, unsigned abx) {
            if (acc) set(acc, op, Mode::acc, 2);
            set(zp, op, Mode::zp, 5); set(zpx, op, Mode::zpx, 6);
            set(ab, op, Mode::abs, 6); set(abx, op, Mode::absx, 7);
        };
        shift(Op::asl, 0x0A, 0x06, 0x16, 0x0E, 0x1E);
        shift(Op::lsr, 0x4A, 0x46, 0x56, 0x4E, 0x5E);
        shift(Op::rol, 0x2A, 0x26, 0x36, 0x2E, 0x3E);
        shift(Op::ror, 0x6A, 0x66, 0x76, 0x6E, 0x7E);
        shift(Op::inc, 0, 0xE6, 0xF6, 0xEE, 0xFE);
        shift(Op::dec, 0, 0xC6, 0xD6, 0xCE, 0xDE);
        for (auto [code, op] : std::initializer_list<std::pair<unsigned, Op>>{
                 {0xE8, Op::inx}, {0xC8, Op::iny}, {0xCA, Op::dex}, {0x88, Op::dey}, {0xAA, Op::tax},
                 {0xA8, Op::tay}, {0x8A, Op::txa}, {0x98, Op::tya}, {0xBA, Op::tsx}, {0x9A, Op::txs},
                 {0x18, Op::clc}, {0x38, Op::sec}, {0x58, Op::cli}, {0x78, Op::sei}, {0xB8, Op::clv},
                 {0xD8, Op::cld}, {0xF8, Op::sed}, {0xEA, Op::nop}})
            set(code, op, Mode::imp, 2);
        set(0x48, Op::pha, Mode::imp, 3); set(0x08, Op::php, Mode::imp, 3);
        set(0x68, Op::pla, Mode::imp, 4); set(0x28, Op::plp, Mode::imp, 4);
        for (auto [code, op] : std::initializer_list<std::pair<unsigned, Op>>{
                 {0x10, Op::bpl}, {0x30, Op::bmi}, {0x50, Op::bvc}, {0x70, Op::bvs},
                 {0x90, Op::bcc}, {0xB0, Op::bcs}, {0xD0, Op::bne}, {0xF0, Op::beq}})
            set(code, op, Mode::rel, 2);
        set(0x4C, Op::jmp, Mode::abs, 3); set(0x6C, Op::jmp, Mode::ind, 5);
        set(0x20, Op::jsr, Mode::abs, 6); set(0x60, Op::rts, Mode::imp, 6); set(0x40, Op::rti, Mode::imp, 6);
        /* unofficial: the interpreter's lengths and cycles; the unstable ones and JAM stay with it */
        set(0xEB, Op::sbc, Mode::imm, 2);
        set(0xA7, Op::ulax, Mode::zp, 3); set(0xB7, Op::ulax, Mode::zpy, 4); set(0xAF, Op::ulax, Mode::abs, 4);
        set(0xBF, Op::ulax, Mode::absy, 4, true); set(0xA3, Op::ulax, Mode::izx, 6);
        set(0xB3, Op::ulax, Mode::izy, 5, true); set(0xAB, Op::ulax, Mode::imm, 2);
        set(0x87, Op::usax, Mode::zp, 3); set(0x97, Op::usax, Mode::zpy, 4); set(0x8F, Op::usax, Mode::abs, 4);
        set(0x83, Op::usax, Mode::izx, 6);
        for (auto [base, op] : std::initializer_list<std::pair<unsigned, Op>>{
                 {0x00, Op::slo}, {0x20, Op::rla}, {0x40, Op::sre}, {0x60, Op::rra}, {0xC0, Op::dcp}, {0xE0, Op::isc}}) {
            set(base + 0x03, op, Mode::izx, 8); set(base + 0x07, op, Mode::zp, 5); set(base + 0x0F, op, Mode::abs, 6);
            set(base + 0x13, op, Mode::izy, 8); set(base + 0x17, op, Mode::zpx, 6);
            set(base + 0x1B, op, Mode::absy, 7); set(base + 0x1F, op, Mode::absx, 7);
        }
        set(0x0B, Op::anc, Mode::imm, 2); set(0x2B, Op::anc, Mode::imm, 2); set(0x4B, Op::alr, Mode::imm, 2);
        set(0x6B, Op::arr, Mode::imm, 2); set(0xCB, Op::axs, Mode::imm, 2);
        for (unsigned code : {0x1Au, 0x3Au, 0x5Au, 0x7Au, 0xDAu, 0xFAu}) set(code, Op::nop, Mode::imp, 2);
        for (unsigned code : {0x80u, 0x82u, 0x89u, 0xC2u, 0xE2u}) set(code, Op::nop, Mode::imm, 2);
        for (unsigned code : {0x04u, 0x44u, 0x64u}) set(code, Op::nop, Mode::zp, 3);
        for (unsigned code : {0x14u, 0x34u, 0x54u, 0x74u, 0xD4u, 0xF4u}) set(code, Op::nop, Mode::zpx, 4);
        set(0x0C, Op::nop, Mode::abs, 4);
        for (unsigned code : {0x1Cu, 0x3Cu, 0x5Cu, 0x7Cu, 0xDCu, 0xFCu}) set(code, Op::nop, Mode::absx, 4, true);
        return v;
    }();
    return t;
}

const std::vector<OpInfo>& huc6280_table() {
    static const std::vector<OpInfo> t = [] {
        std::vector<OpInfo> v(256);
        auto set = [&](unsigned code, Op op, Shape shape, Mode mode, unsigned cycles, unsigned len) {
            /* 0 marks a mode the group lacks (STA #imm): BRK stays the interpreter's */
            if (code == 0) return;
            v[code] = { op, shape, mode, uint8_t(cycles), uint8_t(len), false };
        };
        /* the eight-mode ALU groups of the 6280: imm zp zpx abs absx absy (zp) (zp,X) (zp),Y */
        auto group = [&](Op op, Shape shape, const unsigned c[9]) {
            set(c[0], op, shape, Mode::imm, 2, 2);
            set(c[1], op, shape, Mode::zp, 4, 2);
            set(c[2], op, shape, Mode::zpx, 4, 2);
            set(c[3], op, shape, Mode::abs, 5, 3);
            set(c[4], op, shape, Mode::absx, 5, 3);
            set(c[5], op, shape, Mode::absy, 5, 3);
            set(c[6], op, shape, Mode::ind, 7, 2);
            set(c[7], op, shape, Mode::izx, 7, 2);
            set(c[8], op, shape, Mode::izy, 7, 2);
        };
        const unsigned lda[9] = { 0xA9, 0xA5, 0xB5, 0xAD, 0xBD, 0xB9, 0xB2, 0xA1, 0xB1 };
        const unsigned sta[9] = { 0, 0x85, 0x95, 0x8D, 0x9D, 0x99, 0x92, 0x81, 0x91 };
        const unsigned and_[9] = { 0x29, 0x25, 0x35, 0x2D, 0x3D, 0x39, 0x32, 0x21, 0x31 };
        const unsigned ora[9] = { 0x09, 0x05, 0x15, 0x0D, 0x1D, 0x19, 0x12, 0x01, 0x11 };
        const unsigned eor[9] = { 0x49, 0x45, 0x55, 0x4D, 0x5D, 0x59, 0x52, 0x41, 0x51 };
        const unsigned adc[9] = { 0x69, 0x65, 0x75, 0x6D, 0x7D, 0x79, 0x72, 0x61, 0x71 };
        const unsigned sbc[9] = { 0xE9, 0xE5, 0xF5, 0xED, 0xFD, 0xF9, 0xF2, 0xE1, 0xF1 };
        const unsigned cmp_[9] = { 0xC9, 0xC5, 0xD5, 0xCD, 0xDD, 0xD9, 0xD2, 0xC1, 0xD1 };
        group(Op::lda, Shape::load, lda);
        group(Op::sta, Shape::store, sta);
        group(Op::and_, Shape::logic, and_);
        group(Op::ora, Shape::logic, ora);
        group(Op::eor, Shape::logic, eor);
        group(Op::adc, Shape::arith, adc);
        group(Op::sbc, Shape::arith, sbc);
        group(Op::cmp, Shape::cmp, cmp_);
        set(0xE0, Op::cpx, Shape::cmp, Mode::imm, 2, 2);
        set(0xE4, Op::cpx, Shape::cmp, Mode::zp, 4, 2);
        set(0xEC, Op::cpx, Shape::cmp, Mode::abs, 5, 3);
        set(0xC0, Op::cpy, Shape::cmp, Mode::imm, 2, 2);
        set(0xC4, Op::cpy, Shape::cmp, Mode::zp, 4, 2);
        set(0xCC, Op::cpy, Shape::cmp, Mode::abs, 5, 3);
        set(0xA2, Op::ldx, Shape::load, Mode::imm, 2, 2);
        set(0xA6, Op::ldx, Shape::load, Mode::zp, 4, 2);
        set(0xB6, Op::ldx, Shape::load, Mode::zpy, 4, 2);
        set(0xAE, Op::ldx, Shape::load, Mode::abs, 5, 3);
        set(0xBE, Op::ldx, Shape::load, Mode::absy, 5, 3);
        set(0xA0, Op::ldy, Shape::load, Mode::imm, 2, 2);
        set(0xA4, Op::ldy, Shape::load, Mode::zp, 4, 2);
        set(0xB4, Op::ldy, Shape::load, Mode::zpx, 4, 2);
        set(0xAC, Op::ldy, Shape::load, Mode::abs, 5, 3);
        set(0xBC, Op::ldy, Shape::load, Mode::absx, 5, 3);
        set(0x86, Op::stx, Shape::store, Mode::zp, 4, 2);
        set(0x96, Op::stx, Shape::store, Mode::zpy, 4, 2);
        set(0x8E, Op::stx, Shape::store, Mode::abs, 5, 3);
        set(0x84, Op::sty, Shape::store, Mode::zp, 4, 2);
        set(0x94, Op::sty, Shape::store, Mode::zpx, 4, 2);
        set(0x8C, Op::sty, Shape::store, Mode::abs, 5, 3);
        set(0x64, Op::stz, Shape::store, Mode::zp, 4, 2);
        set(0x74, Op::stz, Shape::store, Mode::zpx, 4, 2);
        set(0x9C, Op::stz, Shape::store, Mode::abs, 5, 3);
        set(0x9E, Op::stz, Shape::store, Mode::absx, 5, 3);
        set(0x89, Op::bit, Shape::bit, Mode::imm, 2, 2);
        set(0x24, Op::bit, Shape::bit, Mode::zp, 4, 2);
        set(0x34, Op::bit, Shape::bit, Mode::zpx, 4, 2);
        set(0x2C, Op::bit, Shape::bit, Mode::abs, 5, 3);
        set(0x3C, Op::bit, Shape::bit, Mode::absx, 5, 3);
        auto shift = [&](Op op, unsigned acc, unsigned zp, unsigned zpx, unsigned ab, unsigned abx) {
            if (acc) set(acc, op, Shape::shift, Mode::acc, 2, 1);
            set(zp, op, Shape::shift, Mode::zp, 6, 2);
            set(zpx, op, Shape::shift, Mode::zpx, 6, 2);
            set(ab, op, Shape::shift, Mode::abs, 7, 3);
            set(abx, op, Shape::shift, Mode::absx, 7, 3);
        };
        shift(Op::asl, 0x0A, 0x06, 0x16, 0x0E, 0x1E);
        shift(Op::lsr, 0x4A, 0x46, 0x56, 0x4E, 0x5E);
        shift(Op::rol, 0x2A, 0x26, 0x36, 0x2E, 0x3E);
        shift(Op::ror, 0x6A, 0x66, 0x76, 0x6E, 0x7E);
        auto rmw = [&](Op op, unsigned zp, unsigned zpx, unsigned ab, unsigned abx) {
            set(zp, op, Shape::incdec, Mode::zp, 6, 2);
            set(zpx, op, Shape::incdec, Mode::zpx, 6, 2);
            set(ab, op, Shape::incdec, Mode::abs, 7, 3);
            set(abx, op, Shape::incdec, Mode::absx, 7, 3);
        };
        rmw(Op::inc, 0xE6, 0xF6, 0xEE, 0xFE);
        rmw(Op::dec, 0xC6, 0xD6, 0xCE, 0xDE);
        set(0x1A, Op::ina, Shape::imp, Mode::imp, 2, 1);
        set(0x3A, Op::dea, Shape::imp, Mode::imp, 2, 1);
        for (auto [code, op] : std::initializer_list<std::pair<unsigned, Op>>{
                 {0xE8, Op::inx}, {0xC8, Op::iny}, {0xCA, Op::dex}, {0x88, Op::dey}})
            set(code, op, Shape::imp, Mode::imp, 2, 1);
        for (unsigned i = 0; i < 8; i++) {
            set(0x07 + i * 0x10, Op::rmb, Shape::rmbsmb, Mode::zp, 7, 2);
            set(0x87 + i * 0x10, Op::smb, Shape::rmbsmb, Mode::zp, 7, 2);
        }
        set(0x04, Op::tsb, Shape::tsbtrb, Mode::zp, 6, 2);
        set(0x0C, Op::tsb, Shape::tsbtrb, Mode::abs, 7, 3);
        set(0x14, Op::trb, Shape::tsbtrb, Mode::zp, 6, 2);
        set(0x1C, Op::trb, Shape::tsbtrb, Mode::abs, 7, 3);
        set(0x83, Op::tst, Shape::tst, Mode::tst_zp, 7, 3);
        set(0xA3, Op::tst, Shape::tst, Mode::tst_zpx, 7, 3);
        set(0x93, Op::tst, Shape::tst, Mode::tst_abs, 8, 4);
        set(0xB3, Op::tst, Shape::tst, Mode::tst_absx, 8, 4);
        for (auto [code, op] : std::initializer_list<std::pair<unsigned, Op>>{
                 {0x80, Op::bra}, {0x10, Op::bpl}, {0x30, Op::bmi}, {0x50, Op::bvc},
                 {0x70, Op::bvs}, {0x90, Op::bcc}, {0xB0, Op::bcs}, {0xD0, Op::bne}, {0xF0, Op::beq}})
            set(code, op, Shape::flow, Mode::rel, 2, 2);
        for (unsigned i = 0; i < 8; i++) {
            set(0x0F + i * 0x10, Op::bbr, Shape::flow, Mode::rel, 6, 3);
            set(0x8F + i * 0x10, Op::bbs, Shape::flow, Mode::rel, 6, 3);
        }
        set(0x4C, Op::jmp, Shape::flow, Mode::abs, 4, 3);
        set(0x6C, Op::jmp, Shape::flow, Mode::ind, 7, 3);
        set(0x7C, Op::jmp, Shape::flow, Mode::absx, 7, 3);
        set(0x20, Op::jsr, Shape::flow, Mode::abs, 7, 3);
        set(0x44, Op::bsr, Shape::flow, Mode::rel, 8, 2);
        set(0x60, Op::rts, Shape::flow, Mode::imp, 7, 1);
        set(0x40, Op::rti, Shape::flow, Mode::imp, 7, 1);
        set(0x48, Op::pha, Shape::imp, Mode::imp, 3, 1);
        set(0x08, Op::php, Shape::imp, Mode::imp, 3, 1);
        set(0xDA, Op::phx, Shape::imp, Mode::imp, 3, 1);
        set(0x5A, Op::phy, Shape::imp, Mode::imp, 3, 1);
        set(0x68, Op::pla, Shape::imp, Mode::imp, 4, 1);
        set(0x28, Op::plp, Shape::imp, Mode::imp, 4, 1);
        set(0xFA, Op::plx, Shape::imp, Mode::imp, 4, 1);
        set(0x7A, Op::ply, Shape::imp, Mode::imp, 4, 1);
        for (auto [code, op] : std::initializer_list<std::pair<unsigned, Op>>{
                 {0x18, Op::clc}, {0x38, Op::sec}, {0x58, Op::cli}, {0x78, Op::sei},
                 {0xB8, Op::clv}, {0xD8, Op::cld}, {0xF8, Op::sed}, {0xF4, Op::set},
                 {0xEA, Op::nop}})
            set(code, op, Shape::imp, Mode::imp, 2, 1);
        for (auto [code, op] : std::initializer_list<std::pair<unsigned, Op>>{
                 {0xAA, Op::tax}, {0xA8, Op::tay}, {0xBA, Op::tsx}, {0x9A, Op::txs}})
            set(code, op, Shape::imp, Mode::imp, 2, 1);
        set(0x8A, Op::txa, Shape::imp, Mode::imp, 2, 1);
        set(0x98, Op::tya, Shape::imp, Mode::imp, 2, 1);
        for (auto [code, op] : std::initializer_list<std::pair<unsigned, Op>>{
                 {0x62, Op::cla}, {0x82, Op::clx}, {0xC2, Op::cly}, {0x02, Op::sxy},
                 {0x22, Op::sax}, {0x42, Op::say}})
            set(code, op, Shape::imp, Mode::imp, op == Op::cla || op == Op::clx || op == Op::cly ? 2 : 3, 1);
        for (auto [code, op] : std::initializer_list<std::pair<unsigned, Op>>{
                 {0x54, Op::csl}, {0xD4, Op::csh}})
            set(code, op, Shape::imp, Mode::imp, 3, 1);
        set(0x53, Op::tam, Shape::tam, Mode::imm, 5, 2);
        set(0x43, Op::tma, Shape::tma, Mode::imm, 4, 2);
        set(0x03, Op::st0, Shape::stv, Mode::imm, 4, 2);
        set(0x13, Op::st1, Shape::stv, Mode::imm, 4, 2);
        set(0x23, Op::st2, Shape::stv, Mode::imm, 4, 2);
        for (auto [code, op] : std::initializer_list<std::pair<unsigned, Op>>{
                 {0x73, Op::tii}, {0xC3, Op::tdd}, {0xD3, Op::tin}, {0xE3, Op::tia}, {0xF3, Op::tai}})
            set(code, op, Shape::block, Mode::block, 17, 7);
        return v;
    }();
    return t;
}

} // namespace

const std::vector<OpInfo>& table(bool huc6280) { return huc6280 ? huc6280_table() : nes_table(); }

uint8_t flag_writes(Op op) {
    switch (op) {
    case Op::lda: case Op::ldx: case Op::ldy: case Op::ora: case Op::and_: case Op::eor:
    case Op::ina: case Op::dea: case Op::inx: case Op::iny: case Op::dex: case Op::dey:
    case Op::tax: case Op::tay: case Op::txa: case Op::tya: case Op::tsx: case Op::pla:
    case Op::plx: case Op::ply:
        return FNZ_N | FNZ_Z;
    case Op::adc: case Op::sbc: case Op::rra: case Op::isc: case Op::arr:
        return FNZ_ALL;
    case Op::ulax:
        return FNZ_N | FNZ_Z;
    case Op::slo: case Op::rla: case Op::sre: case Op::dcp: case Op::anc: case Op::alr: case Op::axs:
        return FNZ_N | FNZ_Z | FNZ_C;
    case Op::cmp: case Op::cpx: case Op::cpy:
    case Op::asl: case Op::lsr: case Op::rol: case Op::ror:
        return FNZ_N | FNZ_Z | FNZ_C;
    case Op::bit: case Op::tst: case Op::tsb: case Op::trb:
        return FNZ_N | FNZ_Z | FNZ_V;
    case Op::clc: case Op::sec:
        return FNZ_C;
    case Op::clv:
        return FNZ_V;
    case Op::plp: case Op::rti:
        return FNZ_ALL;
    default:
        return 0;
    }
}

uint8_t flag_reads(Op op) {
    switch (op) {
    case Op::bpl: case Op::bmi: return FNZ_N;
    case Op::bvc: case Op::bvs: return FNZ_V;
    case Op::bcc: case Op::bcs: return FNZ_C;
    case Op::bne: case Op::beq: return FNZ_Z;
    case Op::adc: case Op::sbc: case Op::rol: case Op::ror:
    case Op::rla: case Op::rra: case Op::isc: case Op::arr: return FNZ_C;
    case Op::php: return FNZ_ALL;
    default: return 0;
    }
}

bool is_branch(Op op) { return op >= Op::bra && op <= Op::beq; }

std::string hex(unsigned v, int digits) {
    char b[24];
    snprintf(b, sizeof b, "0x%0*X", digits, v);
    return b;
}

std::string hex64(uint64_t v) {
    char b[32];
    snprintf(b, sizeof b, "0x%016llXULL", (unsigned long long)v);
    return b;
}

const Ins* View::find(uint16_t pc, uint64_t ctx) const {
    auto it = ins.find(Key{pc, ctx});
    return it == ins.end() ? nullptr : &it->second;
}

const Ins* View::target(const Ins& from, uint16_t to) const {
    return find(to, platform.follow_ctx(from, to));
}

const Ins* View::return_site(const Ins& call) const {
    const Ins* back = target(call, call.next);
    if (!back || !back->label || back->region != call.region) return nullptr;
    if (!platform.return_site_allowed(call, *back)) return nullptr;
    return back;
}

std::string View::label(const Ins& in) const { return platform.label(in); }

bool Platform::can_join(const Ins& back, const Key& key) const {
    return back.next == key.pc && follow_ctx(back, key.pc) == key.ctx;
}

namespace {

bool decode(Platform& platform, uint16_t pc, uint64_t ctx, Ins& in) {
    const auto op_b = platform.byte_at(pc, ctx);
    if (!op_b) return false;
    const uint8_t opcode = *op_b;
    const OpInfo& info = table(platform.huc6280())[opcode];
    if (info.op == Op::none) return false;
    if (unsigned(pc) + info.len - 1 > 0xFFFFu) return false;
    in = Ins{};
    in.addr = pc;
    in.ctx = ctx;
    in.bank = uint8_t(ctx);
    in.code = opcode;
    in.info = info;
    in.len = info.len;
    for (unsigned i = 1; i < in.len; i++) {
        const auto b = platform.byte_at(uint16_t(pc + i), ctx);
        if (!b) return false;
        in.o[i - 1] = *b;
    }
    in.next = uint16_t(pc + in.len);
    const unsigned w = in.o[0] | (in.o[1] << 8);
    const Op op = info.op;
    if (is_branch(op)) {
        in.target = uint16_t(in.next + int8_t(in.o[0]));
        in.has_target = true;
    } else if (op == Op::bbr || op == Op::bbs) {
        in.target = uint16_t(in.next + int8_t(in.o[1]));
        in.has_target = true;
    } else if (op == Op::jmp && info.mode == Mode::abs) {
        in.target = uint16_t(w);
        in.has_target = true;
        in.falls = false;
    } else if (op == Op::jmp && info.mode == Mode::ind) {
        in.falls = false;
        if (const auto target = platform.indirect_jmp_target(uint16_t(w), ctx)) {
            in.target = *target;
            in.has_target = true;
        }
    } else if (op == Op::jmp) {
        in.falls = false;
    } else if (op == Op::jsr) {
        in.target = uint16_t(w);
        in.has_target = true;
    } else if (op == Op::bsr) {
        in.target = uint16_t(in.next + int8_t(in.o[0]));
        in.has_target = true;
    } else if (op == Op::rts || op == Op::rti) {
        in.falls = false;
    }
    return true;
}

} // namespace

std::string translate(Platform& platform, std::vector<ProfileEntry> profile,
                      const Options& opt, EmitStats& stats) {
    /* ---- selection: played instructions first, one per contexted address */
    std::stable_sort(profile.begin(), profile.end(), [](const ProfileEntry& a, const ProfileEntry& b) {
        return a.hits > b.hits;
    });
    std::map<Key, Ins> ins;
    std::vector<Key> order;
    std::map<uint16_t, std::vector<const ProfileEntry*>> loose;
    for (const ProfileEntry& raw : profile) {
        if (raw.loose) {
            loose[raw.pc].push_back(&raw);
            continue;
        }
        ProfileEntry e = raw;
        if (!platform.normalize_entry(e)) continue;
        const Key key{e.pc, e.ctx};
        if (ins.count(key)) continue;
        Ins in;
        if (!decode(platform, e.pc, e.ctx, in)) continue;
        in.hits = raw.hits;
        in.dynamic = raw.dynamic;
        ins.emplace(key, in);
        order.push_back(key);
    }
    const size_t covered = order.size();
    const size_t keep = opt.max_instructions ? std::min(order.size(), opt.max_instructions) : order.size();
    for (size_t i = keep; i < order.size(); i++) ins.erase(order[i]);
    for (auto& [key, in] : ins) {
        auto it = loose.find(key.pc);
        if (it == loose.end()) continue;
        for (const ProfileEntry* e : it->second) {
            in.hits = std::max(in.hits, e->hits);
            in.dynamic = in.dynamic || e->dynamic;
        }
    }
    stats.covered = std::min(covered, keep);
    stats.compiled = ins.size();

    /* ---- plan: entries, regions, budget checks and flag liveness */
    auto mark = [&](uint16_t at, uint64_t ctx) {
        auto p = ins.find(Key{at, ctx});
        if (p != ins.end()) p->second.label = true;
    };
    for (const Key& r : platform.roots()) mark(r.pc, r.ctx);
    for (auto& [k, in] : ins) {
        (void)k;
        if (opt.precise || in.dynamic) in.label = true;
        if (in.has_target) mark(in.target, platform.follow_ctx(in, in.target));
        if (platform.marks_after(in)) mark(in.next, platform.follow_ctx(in, in.next));
    }

    std::vector<std::vector<Key>> regions;
    const std::set<Key> starts = platform.region_starts(ins);
    form_regions(ins, regions, [&](const Key& back, const Key& key) {
        return !starts.count(key) && platform.can_join(ins.at(back), key);
    });
    /* a fall-through that leaves its region (a decode started inside another
     * instruction can claim the real successor) needs an entry there, or the
     * run drops to the interpreter */
    for (const auto& r : regions)
        for (size_t i = 0; i < r.size(); i++) {
            const Ins& in = ins.at(r[i]);
            if (in.falls && (i + 1 == r.size() || r[i + 1].pc != in.next))
                mark(in.next, platform.follow_ctx(in, in.next));
        }
    if (!opt.precise)
        place_checks(ins, regions, opt.check_cycles,
                     [&](const auto& in) { return platform.cycle_weight(in); });
    number_entries(ins, regions);
    if (!opt.precise)
        for (const auto& r : regions) {
            uint8_t live = FNZ_ALL;
            for (size_t i = r.size(); i-- > 0;) {
                Ins& in = ins.at(r[i]);
                const bool all_out = in.has_target || !in.falls || i + 1 == r.size() ||
                                     ins.at(r[i + 1]).label;
                in.live_out = all_out ? FNZ_ALL : live;
                uint8_t writes = flag_writes(in.info.op);
                /* the HuC6280's decimal ADC and SBC leave V alone */
                if (platform.huc6280() && (in.info.op == Op::adc || in.info.op == Op::sbc))
                    writes &= uint8_t(~FNZ_V);
                live = uint8_t((in.live_out & ~writes) | flag_reads(in.info.op));
                if (in.label) live = FNZ_ALL;
            }
        }

    std::vector<bool> returns(regions.size(), false);
    View view{platform, opt, ins, regions, returns};
    for (const auto& [k, in] : ins) {
        (void)k;
        if ((in.info.op == Op::jsr || in.info.op == Op::bsr) && view.return_site(in))
            returns[size_t(in.region)] = true;
    }
    platform.prepare(view);

    /* ---- generated C */
    auto emit_region = [&](std::ostream& o, int r) {
        const auto& keys = regions[size_t(r)];
        platform.emit_region_head(o, view, r);
        o << "    switch (entry) {\n";
        for (const Key& k : keys) {
            const Ins& in = ins.at(k);
            if (in.label) o << "    case " << in.local << ": goto " << platform.label(in) << ";\n";
        }
        o << "    default: __builtin_unreachable();\n    }\n";
        bool state = false;
        for (size_t i = 0; i < keys.size(); i++) {
            const Ins& in = ins.at(keys[i]);
            if (in.label) {
                o << platform.label(in) << ":";
                if (!opt.precise && opt.timed) o << " if (budget <= 0) { pc_ = " << hex(in.addr) << "; goto out; }";
                o << "\n";
                state = false;
            }
            const bool tail = i + 1 == keys.size() && in.falls && in.info.op != Op::jmp;
            state = platform.emit_ins(o, in, view, state, tail);
            if (tail) {
                o << "    ";
                platform.emit_go(o, in, in.next, view);
                o << "\n";
            }
        }
        if (returns[size_t(r)]) platform.emit_return_switch(o, view, r, keys);
        platform.emit_region_tail(o, view, r, returns[size_t(r)]);
    };

    /* Regions with the same C body (a routine seen under several mappings) are
     * compiled once; the others are names for it, direct calls included. */
    const bool split = opt.regions_per_file > 0;
    std::vector<std::string> code(regions.size());
    std::vector<size_t> same(regions.size());
    std::unordered_map<std::string_view, size_t> bodies;
    for (size_t r = 0; r < regions.size(); r++) {
        std::ostringstream one;
        emit_region(one, int(r));
        code[r] = one.str();
        const size_t brace = code[r].find('{');
        same[r] = bodies.emplace(std::string_view(code[r]).substr(brace), r).first->second;
    }
    auto declare = [&](std::ostream& out, bool shared) {
        for (size_t r = 0; r < regions.size(); r++)
            if (same[r] == r) out << platform.region_decl(int(r), shared);
        for (size_t r = 0; r < regions.size(); r++)
            if (same[r] != r) out << "#define r_" << r << " r_" << same[r] << "\n";
    };

    std::ostringstream o;
    o << platform.file_prefix();
    platform.emit_globals(o, split);
    declare(o, split);
    if (split) {
        for (size_t first = 0; first < regions.size(); first += opt.regions_per_file) {
            std::ostringstream part;
            part << platform.file_prefix();
            platform.emit_shared_externs(part);
            declare(part, true);
            const size_t last = std::min(regions.size(), first + opt.regions_per_file);
            for (size_t r = first; r < last; r++)
                if (same[r] == r) part << code[r];
            stats.parts.push_back(part.str());
        }
    } else {
        for (size_t r = 0; r < regions.size(); r++)
            if (same[r] == r) o << code[r];
    }

    std::vector<const Ins*> entries;
    for (const auto& [k, in] : ins)
        if (in.label) entries.push_back(&in);
    stats.regions = regions.size();
    stats.entries = entries.size();
    const size_t count = std::max<size_t>(entries.size(), 1);
    o << "\nstatic const " << platform.region_fn_type() << " region_fn["
      << std::max<size_t>(regions.size(), 1) << "] = {";
    for (size_t r = 0; r < regions.size(); r++) o << (r % 8 ? " " : "\n    ") << "r_" << r << ",";
    if (regions.empty()) o << "0";
    const bool wide = regions.size() >= 0xFFFFu || entries.size() >= 0xFFFFu;
    const char* idx_t = wide ? "uint32_t" : "uint16_t";
    const uint32_t empty = wide ? 0xFFFFFFFFu : 0xFFFFu;
    o << "\n};\nstatic const uint16_t entry_pc[" << count << "] = {";
    for (size_t i = 0; i < entries.size(); i++) o << (i % 12 ? " " : "\n    ") << hex(entries[i]->addr) << ",";
    if (entries.empty()) o << "0";
    o << "\n};\nstatic const " << platform.ctx_type() << " " << platform.ctx_array() << "[" << count << "] = {";
    for (size_t i = 0; i < entries.size(); i++)
        o << (i % 4 ? " " : "\n    ") << platform.format_ctx(entries[i]->ctx) << ",";
    if (entries.empty()) o << "0";
    o << "\n};\nstatic const " << idx_t << " entry_region[" << count << "] = {";
    for (size_t i = 0; i < entries.size(); i++) o << (i % 16 ? " " : "\n    ") << entries[i]->region << ",";
    if (entries.empty()) o << "0";
    o << "\n};\nstatic const uint16_t entry_local[" << count << "] = {";
    for (size_t i = 0; i < entries.size(); i++) o << (i % 16 ? " " : "\n    ") << entries[i]->local << ",";
    if (entries.empty()) o << "0";

    unsigned bits = 4;
    while ((size_t(1) << bits) < entries.size() * 2) bits++;
    const size_t slots = size_t(1) << bits;
    auto slot_of = [&](uint16_t pc, uint64_t ctx) -> unsigned {
        if (platform.lookup_hash32()) {
            /* the emitted lookup is a 32-bit multiply; build the same slot */
            const uint32_t h32 = (uint32_t)((uint32_t(ctx) << 16) | pc) * 0x9E3779B1u;
            return h32 >> (32 - bits);
        }
        const uint64_t h64 = uint64_t(pc) * 0x9E3779B97F4A7C15ull + ctx * 0xFF51AFD7ED558CCDull;
        return unsigned((uint32_t(h64) ^ uint32_t(h64 >> 32)) >> (32 - bits));
    };
    std::vector<uint32_t> slot(slots, empty);
    for (size_t i = 0; i < entries.size(); i++) {
        unsigned h = slot_of(entries[i]->addr, entries[i]->ctx);
        while (slot[h] != empty) h = (h + 1) & (slots - 1);
        slot[h] = uint32_t(i);
    }
    o << "\n};\nstatic const " << idx_t << " entry_slot[" << slots << "] = {";
    for (size_t i = 0; i < slots; i++) o << (i % 12 ? " " : "\n    ") << hex(slot[i]) << ",";
    const std::string ctx_arr = platform.ctx_array();
    o << "\n};\n\n"
      << "int " << platform.lookup_name() << "(" << platform.lookup_params() << ") {\n"
      << platform.lookup_ctx_setup()
      << "    const int hint = " << platform.next_var() << ";\n"
      << "    if (hint >= 0 && entry_pc[hint] == pc && " << ctx_arr << "[hint] == ctx) return hint;\n";
    if (platform.lookup_hash32()) {
        o << "    unsigned h = ((uint32_t)(((uint32_t)ctx << 16) | pc) * 0x9E3779B1u) >> " << (32 - bits) << ";\n";
    } else {
        o << "    const uint64_t h64 = (uint64_t)pc * 0x9E3779B97F4A7C15ull + ctx * 0xFF51AFD7ED558CCDull;\n"
          << "    unsigned h = ((uint32_t)h64 ^ (uint32_t)(h64 >> 32)) >> " << (32 - bits) << ";\n";
    }
    o << "    for (;;) {\n"
      << "        const unsigned i = entry_slot[h];\n"
      << "        if (i == " << hex(empty) << "u) return -1;\n"
      << "        if (entry_pc[i] == pc && " << ctx_arr << "[i] == ctx) return (int)i;\n"
      << "        h = (h + 1u) & " << (slots - 1) << "u;\n"
      << "    }\n}\n\n"
      << "int32_t " << platform.enter_name() << "(int entry, int32_t budget) {\n"
      << "    return region_fn[entry_region[entry]](budget, entry_local[entry]);\n}\n";
    return o.str();
}

} // namespace m0boy::m6502tr
