#include "m0boy/cpu/m6502/patterns.h"

namespace m0boy::m6502tr {
namespace {

namespace mp = m0::patterns;
enum : uint64_t { rA = 1, rX = 2, rY = 4, rS = 8, rN = 16, rZ = 32, rC = 64, rV = 128 };

uint64_t reg_of(Op op) {
    switch (op) {
    case Op::ldx: case Op::stx: case Op::cpx: return rX;
    case Op::ldy: case Op::sty: case Op::cpy: return rY;
    case Op::stz: return 0;
    default: return rA;
    }
}

void count(mp::Ins& d, uint64_t reg, mp::Alu alu) {
    d.reg_read |= reg;
    d.reg_write |= reg | rN | rZ;
    d.alu = alu;
    d.has_imm = true;
    d.imm = 1;
}

void copy(mp::Ins& d, uint64_t from, uint64_t to) {
    d.reg_read |= from;
    d.reg_write |= to | rN | rZ;
    d.alu = mp::Alu::copy;
}

void implied(mp::Ins& d, Op op) {
    switch (op) {
    case Op::inx: count(d, rX, mp::Alu::add); break;
    case Op::dex: count(d, rX, mp::Alu::sub); break;
    case Op::iny: count(d, rY, mp::Alu::add); break;
    case Op::dey: count(d, rY, mp::Alu::sub); break;
    case Op::ina: count(d, rA, mp::Alu::add); break;
    case Op::dea: count(d, rA, mp::Alu::sub); break;
    case Op::tax: copy(d, rA, rX); break;
    case Op::tay: copy(d, rA, rY); break;
    case Op::txa: copy(d, rX, rA); break;
    case Op::tya: copy(d, rY, rA); break;
    case Op::tsx: copy(d, rS, rX); break;
    case Op::clc: case Op::sec: d.reg_write |= rC; break;
    case Op::clv: d.reg_write |= rV; break;
    case Op::nop: case Op::cld: case Op::sed: break; /* decimal mode: no register of ours */
    case Op::cli: case Op::sei: d.effect = mp::Effect::irq_mask; break;
    case Op::pha: case Op::php: case Op::phx: case Op::phy:
    case Op::pla: case Op::plp: case Op::plx: case Op::ply: case Op::txs:
        d.effect = mp::Effect::stack;
        break;
    default: d.effect = mp::Effect::unknown; break;
    }
}

/* the operand in memory, if the mode has one */
bool operand(const Ins& in, const NatureOf& nature, mp::Ins& d, mp::MemAccess& a) {
    uint16_t at = 0;
    switch (in.info.mode) {
    case Mode::zp: case Mode::zpx: case Mode::zpy: at = in.o[0]; break;
    case Mode::abs: case Mode::absx: case Mode::absy: at = uint16_t(in.o[0] | (in.o[1] << 8)); break;
    case Mode::ind: case Mode::izx: case Mode::izy: break;
    case Mode::tst_zp: case Mode::tst_zpx: at = in.o[1]; break; /* the immediate comes first */
    case Mode::tst_abs: case Mode::tst_absx: at = uint16_t(in.o[1] | (in.o[2] << 8)); break;
    default: return false;
    }
    if (in.info.mode == Mode::zpx || in.info.mode == Mode::absx || in.info.mode == Mode::izx ||
        in.info.mode == Mode::tst_zpx || in.info.mode == Mode::tst_absx)
        a.address_regs = rX;
    if (in.info.mode == Mode::zpy || in.info.mode == Mode::absy || in.info.mode == Mode::izy) a.address_regs = rY;
    d.reg_read |= a.address_regs;
    a.address = at;
    if (in.info.mode == Mode::ind || in.info.mode == Mode::izx || in.info.mode == Mode::izy)
        a.nature = mp::Nature::runtime;
    else if (in.info.mode == Mode::zp || in.info.mode == Mode::zpx || in.info.mode == Mode::zpy ||
             in.info.mode == Mode::tst_zp || in.info.mode == Mode::tst_zpx)
        a.nature = mp::Nature::ram;
    else
        a.nature = nature(in, at);
    return true;
}

/* the NES table gives a shape to its ALU groups only: the rest from the op */
Shape shape_of(Op op, Shape table) {
    if (table != Shape::none) return table;
    switch (op) {
    case Op::ldx: case Op::ldy: return Shape::load;
    case Op::sta: case Op::stx: case Op::sty: return Shape::store;
    case Op::cpx: case Op::cpy: return Shape::cmp;
    case Op::bit: return Shape::bit;
    case Op::asl: case Op::lsr: case Op::rol: case Op::ror: return Shape::shift;
    case Op::inc: case Op::dec: return Shape::incdec;
    default: return Shape::imp; /* implied() refuses what it does not know */
    }
}

mp::Ins describe(const Ins& in, const NatureOf& nature) {
    mp::Ins d;
    d.at = in.addr;
    d.next = in.next;
    d.target = in.target;
    const Op op = in.info.op;
    const uint8_t fr = flag_reads(op);
    if (fr & FNZ_C) d.reg_read |= rC;
    mp::MemAccess a;
    /* by operation: the two tables do not give the branches the same shape */
    using C = mp::Cond;
    bool flow = true;
    switch (op) {
    case Op::bra: case Op::jmp: d.flow = in.has_target ? mp::Flow::jump : mp::Flow::other; break;
    case Op::jsr: case Op::bsr: d.flow = mp::Flow::call; break;
    case Op::rts: case Op::rti: d.flow = mp::Flow::ret; break;
    case Op::bpl: d.flow = mp::Flow::cond; d.cond = C::plus; d.reg_read |= rN; break;
    case Op::bmi: d.flow = mp::Flow::cond; d.cond = C::minus; d.reg_read |= rN; break;
    case Op::bne: d.flow = mp::Flow::cond; d.cond = C::nonzero; d.reg_read |= rZ; break;
    case Op::beq: d.flow = mp::Flow::cond; d.cond = C::zero; d.reg_read |= rZ; break;
    case Op::bcc: d.flow = mp::Flow::cond; d.cond = C::no_carry; break;
    case Op::bcs: d.flow = mp::Flow::cond; d.cond = C::carry; break;
    case Op::bvc: d.flow = mp::Flow::cond; d.cond = C::no_overflow; d.reg_read |= rV; break;
    case Op::bvs: d.flow = mp::Flow::cond; d.cond = C::overflow; d.reg_read |= rV; break;
    case Op::bbr: case Op::bbs:
        d.flow = mp::Flow::cond;
        a.read = true;
        a.address = in.o[0];
        a.nature = mp::Nature::ram;
        break;
    default: flow = false; break;
    }
    const Shape shape = shape_of(op, in.info.shape);
    if (!flow) switch (shape) {
    case Shape::load:
        d.reg_write |= reg_of(op) | rN | rZ;
        d.alu = mp::Alu::copy;
        a.read = operand(in, nature, d, a);
        break;
    case Shape::cmp:
        d.reg_read |= reg_of(op);
        d.reg_write |= rN | rZ | rC;
        d.alu = mp::Alu::compare;
        a.read = operand(in, nature, d, a);
        break;
    case Shape::bit: case Shape::tst:
        if (op == Op::bit) d.reg_read |= rA;
        d.reg_write |= rN | rV | rZ;
        d.alu = mp::Alu::bit;
        a.read = operand(in, nature, d, a);
        break;
    case Shape::logic: case Shape::arith:
        d.reg_read |= rA;
        d.reg_write |= rA | rN | rZ;
        if (shape == Shape::arith) d.reg_write |= rC | rV;
        d.alu = op == Op::and_ || op == Op::ora ? mp::Alu::logic : mp::Alu::other;
        a.read = operand(in, nature, d, a);
        break;
    case Shape::store:
        d.reg_read |= reg_of(op);
        a.write = operand(in, nature, d, a);
        if (!a.write) d.effect = mp::Effect::unknown;
        break;
    case Shape::shift: case Shape::incdec:
        d.alu = mp::Alu::shift;
        d.reg_write |= rN | rZ | rC;
        if (in.info.mode == Mode::acc) {
            d.reg_read |= rA;
            d.reg_write |= rA;
        } else {
            a.read = a.write = operand(in, nature, d, a);
        }
        break;
    case Shape::imp: implied(d, op); break;
    default: d.effect = mp::Effect::unknown; break;
    }
    d.mem[0] = a;
    return d;
}

}  // namespace

bool idle_lap(const View& view, const Ins& jump, const std::function<uint64_t(uint16_t)>& context,
              const NatureOf& nature) {
    if (jump.info.op != Op::jmp || jump.info.mode != Mode::abs || !jump.has_target ||
        jump.target >= jump.addr || jump.addr - jump.target > 48) return false;
    mp::Loop loop;
    loop.flags = rN | rZ | rC | rV;
    for (uint16_t at = jump.target; at != jump.addr;) {
        const auto it = view.ins.find(Key{at, context(at)});
        if (it == view.ins.end()) return false;
        const Ins& in = it->second;
        if (in.next <= at || in.next > jump.addr) return false;
        switch (in.info.op) {
        case Op::lda: case Op::ldx: case Op::ldy: case Op::sta: case Op::stx: case Op::sty:
        case Op::cmp: case Op::cpx: case Op::cpy: case Op::and_: case Op::ora: case Op::eor:
        case Op::inx: case Op::dex: case Op::iny: case Op::dey:
        case Op::tax: case Op::tay: case Op::txa: case Op::tya: case Op::clc: case Op::sec:
        case Op::bpl: case Op::bmi: case Op::bne: case Op::beq: case Op::bcc: case Op::bcs:
            break;
        default: return false;
        }
        auto d = describe(in, nature);
        if (d.flow == mp::Flow::cond && !in.has_target) return false;
        if (in.info.mode == Mode::imm) d.has_imm = true;
        loop.body.push_back(d);
        at = in.next;
    }
    loop.body.push_back(describe(jump, nature));
    const bool take = mp::idle_scan(loop);
    mp::record("6502", jump.ctx, jump.addr, jump.target, take ? mp::Kind::wait_event : mp::Kind::none,
               "common", "unsafe idle scan");
    return take;
}

bool loop_of(const View& view, const Ins& branch, uint64_t head_ctx, const NatureOf& nature, m0::patterns::Loop& out) {
    out.body.clear();
    out.flags = rN | rZ | rC | rV;
    uint16_t at = branch.target;
    for (int n = 0; n < 32; n++) {
        const Ins* in = view.find(at, head_ctx);
        if (!in) return false;
        out.body.push_back(describe(*in, nature));
        if (in->addr == branch.addr) return true;
        if (!in->falls || in->next <= at || in->next > branch.addr) return false;
        at = in->next;
    }
    return false;
}

}  // namespace m0boy::m6502tr
