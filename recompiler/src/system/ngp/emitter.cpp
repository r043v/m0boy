/* TLCS-900H -> C regions for the NGP runtime (targets/ngp/runtime).
 *
 * Only what the deepeel coverage holds is translated.  The heads are grouped
 * into regions, one C function each: the guest registers live in C locals,
 * the flags are computed where something reads them (a branch, a spill),
 * work RAM, the cartridge and the video memories are accessed directly, and
 * machine time is a countdown to the next event (ngp_gen_rt.h).  An
 * instruction that is not specialised, or an access that needs a device
 * model, spills the registers and runs through the interpreter (ngp_rt_slow),
 * so the generated code holds no second model of the hardware.  A backward
 * jump to a wait loop returns to ngp_run_frame, which skips it.
 *
 * The expressions below are those of ngp_cpu.c, cycle for cycle: the
 * interpreter is the oracle (--interp) and the run hashes must match. */
#include "m0boy/pattern_loop.h"
#include "m0boy/ngp_emitter.h"
#include <algorithm>
#include <cstdio>
#include <map>
#include <set>
#include <sstream>
#include <vector>

namespace m0boy::ngp {
namespace {

std::string hex(uint32_t v) {
    char b[16];
    snprintf(b, sizeof b, "0x%Xu", v);
    return b;
}
std::string num(long v) { return std::to_string(v); }

/* a guest register or a part of one: locals r0..r7 */
struct Loc {
    int reg = 0, shift = 0, bits = 32;
    uint32_t mask() const { return bits >= 32 ? 0xFFFFFFFFu : (1u << bits) - 1; }
    std::string name() const { return "r" + num(reg); }
    std::string get() const {
        if (bits == 32) return name();
        if (!shift) return "(" + name() + " & " + hex(mask()) + ")";
        return "((" + name() + " >> " + num(shift) + ") & " + hex(mask()) + ")";
    }
    /* `value` already fits the width */
    std::string set(const std::string& value) const {
        if (bits == 32) return name() + " = " + value + ";";
        return name() + " = (" + name() + " & " + hex(~(mask() << shift)) + ") | ((uint32_t)(" + value + ") << " +
               num(shift) + ");";
    }
};
/* the 8-bit registers W A B C D E H L, the words and longs XWA..XSP */
Loc byte_reg(unsigned i) { return Loc{int(i >> 1), (i & 1) ? 0 : 8, 8}; }
Loc sized_reg(unsigned i, int size) {
    return size == 0 ? byte_reg(i) : Loc{int(i), 0, size == 1 ? 16 : 32};
}
/* a register code naming the current bank (0xE0) or the globals (0xF0); the
 * explicit banks stay with the interpreter */
bool code_reg(unsigned code, int size, Loc& out) {
    if (code < 0xE0) return false;
    out.reg = int((code >> 2) & 7);
    out.bits = size == 0 ? 8 : size == 1 ? 16 : 32;
    out.shift = size == 0 ? int(code & 3) * 8 : size == 1 ? int((code >> 1) & 1) * 16 : 0;
    return true;
}

struct Mem {
    int base = -1;          /* register, -1: none */
    bool has_index = false;
    Loc index;              /* signed 8 or 16 bits */
    uint32_t disp = 0;
    int step = 0;           /* (r32-dec): negative, (r32-inc): positive */
    int extra = 0;          /* cycles */
    std::string address() const {
        std::string s;
        if (base >= 0) s = "r" + num(base);
        if (step < 0) s += " - " + num(-step) + "u";
        if (has_index) s += std::string(" + (uint32_t)") + (index.bits == 8 ? "(int8_t)" : "(int16_t)") + index.get();
        if (s.empty()) return hex(disp);
        if (disp) s += " + " + hex(disp);
        return s;
    }
    std::string commit() const {
        if (!step) return "";
        return "r" + num(base) + (step < 0 ? std::string(" = a;") : " = a + " + num(step) + "u;");
    }
};

enum class Op {
    slow,                   /* the interpreter runs it */
    nop, move, alu, incdec, extz, exts, shift, bit, exchange, carry, cpl, neg, setcc,
    push, pop, djnz, jump, call, ret,
    load, store, alu_rm, alu_mr, incdec_m, lea, bit_m, push_m, jump_m, call_m, ret_m
};
/* the ALU kinds, in the order of the immediate forms */
enum { ADD, ADC, SUB, SBC, AND, XOR, OR, CP };

struct Insn {
    uint32_t addr = 0, next = 0;
    Op op = Op::slow;
    Loc dst, src;
    bool has_imm = false;
    uint32_t imm = 0;       /* the immediate, or the branch target */
    int kind = 0;           /* ALU kind, shift kind, bit operation */
    int count = 0;          /* INC/DEC step, shift count, bit number */
    int cc = 8;
    int width = 4;          /* access bytes */
    bool poll = false;
    int cycles = 0, taken = 0;
    Mem mem;
};

class Decoder {
public:
    explicit Decoder(const std::vector<uint8_t>& rom) : rom_(rom) {}
    static long offset(uint32_t addr) {
        if (addr >= 0x200000u && addr < 0x400000u) return long(addr - 0x200000u);
        if (addr >= 0x800000u && addr < 0xA00000u) return long(addr - 0x800000u + 0x200000u);
        return -1;
    }
    /* the instruction at `addr`; op == slow when the translator does not take it */
    Insn decode(uint32_t addr) {
        Insn in;
        in.addr = addr;
        pc_ = addr;
        short_ = false;
        if (!take(in) || short_) {
            in = Insn{};
            in.addr = in.next = addr;
            return in;
        }
        in.next = pc_;
        return in;
    }

private:
    const std::vector<uint8_t>& rom_;
    uint32_t pc_ = 0;
    bool short_ = false;

    uint32_t byte() {
        const long off = offset(pc_++);
        if (off < 0 || size_t(off) >= rom_.size()) { short_ = true; return 0; }
        return rom_[size_t(off)];
    }
    uint32_t bytes(int n) {
        uint32_t v = 0;
        for (int i = 0; i < n; i++) v |= byte() << (8 * i);
        return v;
    }
    static uint32_t s8(uint32_t v) { return uint32_t(int32_t(int8_t(v))); }
    static uint32_t s16(uint32_t v) { return uint32_t(int32_t(int16_t(v))); }

    /* the (mem) operand, as decode_addr reads it */
    bool address(unsigned f, Mem& m) {
        if (f < 0xC0) {
            m.base = int(f & 7);
            if (f & 8) { m.disp = s8(byte()); m.extra = 2; }
            return true;
        }
        Loc r;
        switch (f & 7) {
            case 0: m.disp = byte(); m.extra = 2; return true;
            case 1: m.disp = bytes(2); m.extra = 2; return true;
            case 2: m.disp = bytes(3); m.extra = 3; return true;
            case 3: {
                const uint32_t data = byte();
                if (data == 0x03 || data == 0x07) {
                    if (!code_reg(byte(), 2, r)) return false;
                    m.base = r.reg;
                    if (!code_reg(byte(), data == 0x03 ? 0 : 1, m.index)) return false;
                    m.has_index = true;
                    m.extra = 8;
                } else if (data == 0x13) { /* PC relative */
                    const uint32_t d = s16(bytes(2));
                    m.disp = pc_ + d;
                    m.extra = 8;
                } else {
                    if (!code_reg(data, 2, r)) return false;
                    m.base = r.reg;
                    if ((data & 3) == 1) m.disp = s16(bytes(2));
                    m.extra = 5;
                }
                return true;
            }
            case 4: case 5: { /* (r32-dec), (r32-inc) */
                const uint32_t data = byte();
                if (!code_reg(data & 0xFC, 2, r)) return false;
                m.base = r.reg;
                const int step = (data & 3) == 3 ? 0 : 1 << (data & 3);
                m.step = (f & 7) == 4 ? -step : step;
                m.extra = 3;
                return true;
            }
            default: return false;
        }
    }

    bool take(Insn& in) {
        const unsigned f = byte();
        if (f < 0x80 || f >= 0xF6) return single(in, f);
        if (f == 0xC6 || f == 0xD6 || f == 0xE6) return false;
        const bool code = f == 0xC7 || f == 0xD7 || f == 0xE7;
        if (code || (f >= 0xC8 && f < 0xF0 && (f & 8))) return reg_group(in, f, code);
        const bool dst = (f >= 0xB0 && f < 0xC0) || f >= 0xF0;
        if (!address(f, in.mem)) return false;
        const unsigned s = byte();
        return dst ? dst_group(in, s) : src_group(in, s, int((f >> 4) & 3));
    }

    bool single(Insn& in, unsigned f) {
        const auto stack = [&](Op op, const Loc& r, int cycles) {
            in.op = op;
            if (op == Op::push) in.src = r; else in.dst = r;
            in.width = r.bits / 8;
            in.cycles = cycles;
            return true;
        };
        const auto load_imm = [&](const Loc& r, int cycles) {
            in.op = Op::move;
            in.dst = r;
            in.has_imm = true;
            in.imm = bytes(r.bits / 8);
            in.cycles = cycles;
            return true;
        };
        const auto branch = [&](Op op, uint32_t target, int cycles, int taken) {
            in.op = op;
            in.imm = target;
            in.cycles = cycles;
            in.taken = taken;
            return true;
        };
        if (f >= 0x20 && f <= 0x27) return load_imm(byte_reg(f & 7), 2);
        if (f >= 0x28 && f <= 0x2F) return stack(Op::push, sized_reg(f & 7, 1), 3);
        if (f >= 0x30 && f <= 0x37) return load_imm(sized_reg(f & 7, 1), 3);
        if (f >= 0x38 && f <= 0x3F) return stack(Op::push, sized_reg(f & 7, 2), 5);
        if (f >= 0x40 && f <= 0x47) return load_imm(sized_reg(f & 7, 2), 5);
        if (f >= 0x48 && f <= 0x4F) return stack(Op::pop, sized_reg(f & 7, 1), 4);
        if (f >= 0x58 && f <= 0x5F) return stack(Op::pop, sized_reg(f & 7, 2), 6);
        if (f >= 0x60 && f <= 0x7F) {
            const uint32_t d = f < 0x70 ? s8(byte()) : s16(bytes(2));
            in.cc = int(f & 15);
            return branch(Op::jump, pc_ + d, 4, 8);
        }
        switch (f) {
            case 0x00: in.op = Op::nop; in.cycles = 2; return true;
            case 0x10: case 0x11: case 0x12: case 0x13: /* RCF SCF CCF ZCF */
                in.op = Op::carry;
                in.kind = int(f & 3);
                in.cycles = 2;
                return true;
            case 0x09: case 0x0B:
                in.op = Op::push;
                in.has_imm = true;
                in.width = f == 0x09 ? 1 : 2;
                in.imm = bytes(in.width);
                in.cycles = f == 0x09 ? 4 : 5;
                return true;
            case 0x0E: in.op = Op::ret; in.cycles = 9; return true;
            case 0x14: return stack(Op::push, byte_reg(1), 3);
            case 0x15: return stack(Op::pop, byte_reg(1), 4);
            case 0x1A: { const uint32_t t = bytes(2); return branch(Op::jump, t, 7, 7); }
            case 0x1B: { const uint32_t t = bytes(3); return branch(Op::jump, t, 7, 7); }
            case 0x1C: { const uint32_t t = bytes(2); return branch(Op::call, t, 12, 12); }
            case 0x1D: { const uint32_t t = bytes(3); return branch(Op::call, t, 12, 12); }
            case 0x1E: { const uint32_t d = s16(bytes(2)); return branch(Op::call, pc_ + d, 12, 12); }
            default: return false;
        }
    }

    bool reg_group(Insn& in, unsigned f, bool code) {
        const int size = int((f >> 4) & 3);
        Loc r = sized_reg(f & 7, size);
        int extra = 0;
        if (code) {
            if (!code_reg(byte(), size, r)) return false;
            extra = 1;
        }
        const unsigned s = byte(), R = s & 7;
        const Loc acc = sized_reg(R, size);
        const auto done = [&](Op op, int cycles) {
            in.op = op;
            in.cycles = cycles + extra;
            return true;
        };
        const auto alu = [&](int kind, const Loc& d, const Loc& src) {
            in.kind = kind;
            in.dst = d;
            in.src = src;
            return done(Op::alu, size == 2 ? 7 : 4);
        };
        in.dst = r;
        if (s == 0x03) {
            in.has_imm = true;
            in.imm = bytes(r.bits / 8);
            return done(Op::move, size == 2 ? 6 : 4);
        }
        if (s == 0x04) { in.src = r; in.width = r.bits / 8; return done(Op::push, size == 2 ? 7 : 5); }
        if (s == 0x05) { in.width = r.bits / 8; return done(Op::pop, size == 2 ? 8 : 6); }
        if (s == 0x06 && size < 2) return done(Op::cpl, 4);
        if (s == 0x07 && size < 2) return done(Op::neg, 5);
        if (s >= 0x70 && s <= 0x7F && size < 2) { in.cc = int(s & 15); return done(Op::setcc, 6); }
        if (s == 0x12) return done(Op::extz, 4);
        if (s == 0x13) return done(Op::exts, 5);
        if (s == 0x1C && size < 2) {
            const uint32_t d = s8(byte());
            in.imm = pc_ + d;
            in.taken = 11 + extra;
            return done(Op::djnz, 7);
        }
        if (s >= 0x30 && s <= 0x33 && size < 2) {
            in.kind = int(s - 0x30); /* RES SET CHG BIT */
            in.count = int(byte() & 15);
            return done(Op::bit, 4);
        }
        if (s >= 0x60 && s <= 0x6F) {
            in.kind = (s & 8) != 0;
            in.count = R ? int(R) : 8;
            return done(Op::incdec, size < 2 ? 4 : in.kind ? 5 : 7);
        }
        if (s >= 0x80 && s <= 0x87) return alu(ADD, acc, r);
        if (s >= 0x90 && s <= 0x97) return alu(ADC, acc, r);
        if (s >= 0xA0 && s <= 0xA7) return alu(SUB, acc, r);
        if (s >= 0xB0 && s <= 0xB7) return alu(SBC, acc, r);
        if (s >= 0xC0 && s <= 0xC7) return alu(AND, acc, r);
        if (s >= 0xD0 && s <= 0xD7) return alu(XOR, acc, r);
        if (s >= 0xE0 && s <= 0xE7) return alu(OR, acc, r);
        if (s >= 0xF0 && s <= 0xF7) return alu(CP, acc, r);
        if (s >= 0x88 && s <= 0x8F) { in.dst = acc; in.src = r; return done(Op::move, 4); }
        if (s >= 0x98 && s <= 0x9F) { in.src = acc; return done(Op::move, 4); }
        if (s >= 0xA8 && s <= 0xAF) { in.has_imm = true; in.imm = R; return done(Op::move, 4); }
        if (s >= 0xB8 && s <= 0xBF) { in.dst = acc; in.src = r; return done(Op::exchange, 5); }
        if (s >= 0xC8 && s <= 0xCF) {
            in.has_imm = true;
            in.imm = bytes(r.bits / 8);
            return alu(int(R), r, r);
        }
        if (s >= 0xD8 && s <= 0xDF && size < 2) {
            in.has_imm = true;
            in.imm = R;
            in.kind = CP;
            return done(Op::alu, 4);
        }
        if (s >= 0xE8 && s <= 0xEF) {
            in.kind = int(R);
            in.count = int(byte() & 15);
            if (!in.count) in.count = 16;
            return done(Op::shift, 6 + 2 * in.count);
        }
        return false;
    }

    bool src_group(Insn& in, unsigned s, int size) {
        const unsigned R = s & 7;
        const Loc acc = sized_reg(R, size);
        const int extra = in.mem.extra;
        in.width = size == 0 ? 1 : size == 1 ? 2 : 4;
        const auto done = [&](Op op, int cycles) {
            in.op = op;
            in.cycles = cycles + extra;
            return true;
        };
        if (s == 0x04) return done(Op::push_m, 7);
        if (s >= 0x20 && s <= 0x27) { in.dst = acc; return done(Op::load, size == 2 ? 6 : 4); }
        if (s >= 0x38 && s <= 0x3F && size < 2) {
            in.kind = int(R);
            in.has_imm = true;
            in.imm = bytes(in.width);
            return done(Op::alu_mr, in.kind == CP ? 6 : size == 0 ? 7 : 8);
        }
        if (s >= 0x60 && s <= 0x6F && size < 2) {
            in.kind = (s & 8) != 0;
            in.count = R ? int(R) : 8;
            return done(Op::incdec_m, 6);
        }
        if (s < 0x80) return false;
        static const int kinds[8] = { ADD, ADC, SUB, -1, AND, XOR, OR, CP };
        const int kind = kinds[(s >> 4) - 8];
        if (kind < 0) return false;
        in.kind = kind;
        if (s & 8) { /* (mem) op= R */
            in.src = acc;
            return done(Op::alu_mr, size == 2 ? 10 : 6);
        }
        in.dst = acc; /* R op= (mem) */
        return done(Op::alu_rm, size == 2 ? 6 : 4);
    }

    bool dst_group(Insn& in, unsigned s) {
        const unsigned R = s & 7;
        const int extra = in.mem.extra;
        const auto done = [&](Op op, int cycles) {
            in.op = op;
            in.cycles = cycles + extra;
            return true;
        };
        if (s == 0x00 || s == 0x02) {
            in.has_imm = true;
            in.width = s ? 2 : 1;
            in.imm = bytes(in.width);
            return done(Op::store, s ? 6 : 5);
        }
        if (s >= 0x20 && s <= 0x27) { in.dst = sized_reg(R, 1); return done(Op::lea, 4); }
        if (s >= 0x30 && s <= 0x37) { in.dst = sized_reg(R, 2); return done(Op::lea, 4); }
        if (s >= 0x40 && s <= 0x67 && (s & 8) == 0) {
            const int size = int((s >> 4) - 4);
            in.src = sized_reg(R, size);
            in.width = in.src.bits / 8;
            return done(Op::store, size == 2 ? 6 : 4);
        }
        in.width = 1;
        if (s >= 0xB0 && s <= 0xCF) {
            in.kind = int((s - 0xB0) >> 3); /* RES SET CHG BIT */
            in.count = int(R);
            return done(Op::bit_m, 8);
        }
        if (s >= 0xD0) {
            /* the stack pointer stepped by its own addressing mode: rare */
            if (s >= 0xE0 && in.mem.step && in.mem.base == 7) return false;
            in.cc = int(s & 15);
            in.taken = (s < 0xE0 ? 9 : 12) + extra;
            return done(s < 0xE0 ? Op::jump_m : s < 0xF0 ? Op::call_m : Op::ret_m, 6);
        }
        return false;
    }
};

/* ---- lazy flags -------------------------------------------------------------- */

/* the last flag writer whose bits are not in f yet; its operands are fa/fb */
struct Pending {
    enum Kind { none, add, sub, logic, inc, dec, tested } kind = none;
    int bits = 8;
    uint32_t h = 0;
    static unsigned mask_of(Kind k, int bits) {
        switch (k) {
            case add: case sub: return bits == 32 ? 0xC7u : 0xD7u;
            case logic: return bits == 32 ? 0xD3u : 0xD7u;
            case inc: case dec: return 0xD6u;
            case tested: return 0x52u;
            default: return 0;
        }
    }
    unsigned mask() const { return mask_of(kind, bits); }
    std::string materialise() const {
        const std::string b = num(bits);
        switch (kind) {
            case add: return "f = ngp_fl_add(f, fa, fb, " + b + "); ";
            case sub: return "f = ngp_fl_sub(f, fa, fb, " + b + "); ";
            case logic: return "f = ngp_fl_logic(f, fa, " + b + ", " + hex(h) + "); ";
            case inc: return "f = ngp_fl_inc(f, fa, fb, " + b + ", 0); ";
            case dec: return "f = ngp_fl_inc(f, fa, fb, " + b + ", 1); ";
            case tested: return "f = (f & ~0x52u) | (fa ? 0x10u : 0x50u); ";
            default: return "";
        }
    }
};

/* a register-only instruction that overwrites all of `mask` and reads no flag:
 * nothing needs those flags materialised on the way into it */
bool kills(const Insn& in, unsigned mask) {
    if (in.op != Op::alu || in.kind == ADC || in.kind == SBC) return false;
    const Pending::Kind k = in.kind == ADD ? Pending::add
                            : in.kind == SUB || in.kind == CP ? Pending::sub : Pending::logic;
    return !(mask & ~Pending::mask_of(k, in.dst.bits));
}

bool ends_flow(const Insn& in) {
    switch (in.op) {
        case Op::slow: case Op::ret: return true;
        case Op::jump: case Op::call: case Op::jump_m: case Op::call_m: case Op::ret_m: return in.cc == 8;
        default: return false;
    }
}

/* ---- one region ------------------------------------------------------------- */

// Match the four-instruction limit of idle_scan. Only covered instructions
// may enter the proof. Keep the live cartridge check for writable flash.
bool poll_loop(const std::vector<Insn>& code, size_t i) {
    namespace pat = m0::patterns;
    const auto& br = code[i];
    if (br.op != Op::jump || !pat::short_back_edge(br.addr, br.imm, 16)) return false;
    size_t first = i;
    while (first && i - first < 3 && code[first].addr > br.imm) --first;
    if (code[first].addr != br.imm) return false;
    pat::Loop loop;
    loop.register_wait = true;
    for (size_t j = first; j < i; ++j) {
        const auto& in = code[j];
        if (in.next != code[j + 1].addr) return false;
        pat::Ins op;
        op.at = in.addr;
        if (in.op == Op::load || ((in.op == Op::alu_rm || in.op == Op::alu_mr) && in.kind == CP)) {
            const auto& mem = in.mem;
            if (mem.base >= 0 || mem.has_index || mem.step || mem.disp < 0x4000 ||
                mem.disp > 0x8000 - in.width) return false;
            op.mem[0].read = true;
            op.mem[0].address = mem.disp;
            op.mem[0].width = in.width;
            op.mem[0].nature = pat::Nature::ram;
            if (in.op == Op::load) op.reg_write = 1u << in.dst.reg;
            else if (!in.has_imm) op.reg_read = 1u << (in.op == Op::alu_rm ? in.dst : in.src).reg;
        } else if (in.op == Op::alu && in.has_imm && (in.kind == CP || in.kind == AND || in.kind == OR)) {
            op.reg_read = 1u << in.dst.reg;
            if (in.kind != CP) {
                op.alu = pat::Alu::logic;
                op.reg_write = op.reg_read;
            }
        } else return false;
        loop.body.push_back(op);
    }
    pat::Ins end;
    end.at = br.addr;
    end.flow = br.cc == 8 ? pat::Flow::jump : pat::Flow::cond;
    end.target = br.imm;
    loop.body.push_back(end);
    return pat::inspect(loop, "TLCS900").kind == pat::Kind::wait_event;
}

class Region {
public:
    Region(const std::vector<Insn>& ins, const std::set<uint32_t>& leaders, int index,
           bool port = false, const std::map<uint32_t, int>* region_of = nullptr)
        : ins_(ins), leaders_(leaders), index_(index), port_(port), region_of_(region_of) {
        for (size_t i = 0; i < ins.size(); i++) at_[ins[i].addr] = i;
    }

    std::string emit() {
        std::string body;
        bool falls = false; /* the previous instruction runs into this one */
        for (size_t i = 0; i < ins_.size(); i++) {
            const Insn& in = ins_[i];
            o_.str("");
            if (falls && ins_[i - 1].next != in.addr) { /* a hole, or overlapping heads */
                leave(ins_[i - 1].next);
                falls = false;
            }
            if (leaders_.count(in.addr)) {
                if (falls) {
                    if (pending_.kind != Pending::none && !kills(in, pending_.mask()))
                        line(pending_.materialise());
                    count_block();
                }
                pending_ = Pending{};
                done_ = 0;
                o_ << "L_" << label(in.addr) << ":;\n";
            }
            line("{ /* " + hex(in.addr) + " */");
            instruction(in);
            line("}");
            if (resume_.count(in.addr)) o_ << "R_" << label(in.addr) << ":;\n";
            falls = !ends_flow(in);
            body += o_.str();
        }
        o_.str("");
        if (falls) leave(ins_.back().next);
        body += o_.str();

        const uint32_t from = uint32_t(Decoder::offset(ins_.front().addr)) / 0x2000u;
        const uint32_t to = uint32_t(Decoder::offset(ins_.back().addr) + 7) / 0x2000u;
        std::string guard;
        for (uint32_t w = from / 32; w <= to / 32; w++) {
            uint32_t mask = 0;
            for (uint32_t b = from; b <= to; b++)
                if (b / 32 == w) mask |= 1u << (b & 31);
            guard += (guard.empty() ? "" : " | ") + std::string("(machine.flash_dirty[") + num(w) + "] & " +
                     hex(mask) + ")";
        }
        const std::string cold = cold_.str();
        const bool gone = (body + cold).find("goto gone;") != std::string::npos;
        const bool dispatch = (body + cold).find("goto dispatch;") != std::string::npos;
        std::ostringstream out;
        out << "static int region_" << index_ << "(void) {\n"
            << "    NGP_REGS;\n"
            << "    uint32_t fa = 0, fb = 0, pc = machine.cpu.pc;\n"
            << "    int32_t left = ngp_rt.left;\n";
        for (const std::string& name : idle_) out << "    static int8_t " << name << " = -1;\n";
        out << "    (void)fa; (void)fb;\n"
            << "    if (" << guard << ") return 0; /* the flash was rewritten: not this code */\n"
            << "    NGP_LOAD();\n"
            << (dispatch ? "dispatch:\n" : "")
            << "    switch (pc) {\n";
        for (const Insn& in : ins_)
            if (leaders_.count(in.addr))
                out << "    case " << hex(in.addr) << ": goto L_" << label(in.addr) << ";\n";
        out << "    default: goto out;\n    }\n"
            << body << cold
            << "out:\n"
            << "    NGP_SPILL(pc);\n"
            << "    ngp_rt.left = left;\n"
            << (gone ? "gone:\n" : "")
            << "    return 1;\n"
            << "}\n";
        return out.str();
    }

private:
    const std::vector<Insn>& ins_;
    const std::set<uint32_t>& leaders_;
    int index_;
    bool port_ = false;
    const std::map<uint32_t, int>* region_of_ = nullptr;
    std::map<uint32_t, size_t> at_;
    std::ostringstream o_, cold_;
    Pending pending_;
    int done_ = 0; /* instructions of the block run so far, not yet counted */
    std::set<std::string> idle_;
    std::set<uint32_t> resume_;
    int slow_ = 0;

    static std::string label(uint32_t addr) {
        char b[16];
        snprintf(b, sizeof b, "%06X", addr);
        return b;
    }
    void line(const std::string& s) { o_ << "    " << s << "\n"; }

    void count_block() {
        if (done_) line("ngp_rt.steps += " + num(done_) + ";");
        done_ = 0;
    }
    void flush_flags() {
        if (pending_.kind != Pending::none) line(pending_.materialise());
        pending_ = Pending{};
    }
    /* a new flag writer: keep the bits it leaves alone */
    void writer(Pending::Kind kind, int bits, uint32_t h = 0) {
        if (pending_.mask() & ~Pending::mask_of(kind, bits)) line(pending_.materialise());
        pending_.kind = kind;
        pending_.bits = bits;
        pending_.h = h;
    }

    /* the instruction's time; `counted`: its step is already in the count */
    std::string tick(int cycles, const std::string& next, bool counted) const {
        std::string s = "if (__builtin_expect((left -= " + num(cycles) + ") <= 0, 0)) { " + pending_.materialise() +
                        "NGP_SPILL(" + next + "); if (ngp_rt_event(left, " + num(cycles) + ", " + next + ")) { ";
        if (!counted) s += "ngp_rt.steps += " + num(done_ + 1) + "; ";
        return s + "goto gone; } left = ngp_rt.left; }";
    }
    void finish(const Insn& in) {
        line(tick(in.cycles, hex(in.next), false));
        done_++;
    }

    /* control goes to a known address after the tick */
    void leave(uint32_t target) {
        const auto it = at_.find(target);
        if (it != at_.end() && leaders_.count(target)) {
            if (pending_.kind != Pending::none && !kills(ins_[it->second], pending_.mask()))
                line(pending_.materialise());
            count_block();
            line("goto L_" + label(target) + ";");
        } else {
            line(pending_.materialise());
            count_block();
            line("pc = " + hex(target) + "; goto out;");
        }
    }
    /* a taken branch from `in` to its static target; the block's state is kept
     * for the path that does not take it */
    void take_branch(const Insn& in, uint32_t target, int cycles) {
        line("ngp_rt.steps += " + num(done_ + 1) + ";");
        line(tick(cycles, hex(target), true));
        const int saved = done_;
        done_ = 0;
        /* a backward jump of a few bytes may close a wait loop (ngp_run_frame) */
        if (in.poll) {
            const std::string name = "idle_" + label(target);
            idle_.insert(name);
            line("if (ngp_rt_idle(" + hex(target) + ", &" + name + ")) { " + pending_.materialise() +
                 "ngp_rt.idle = 1; pc = " + hex(target) + "; goto out; }");
        }
        leave(target);
        done_ = saved;
    }

    /* the interpreter runs the instruction instead.  `resume`: it writes no
     * flag, so the code after it may go on where it was */
    std::string slow_path(const Insn& in, bool resume) {
        const std::string name = "S_" + label(in.addr) + "_" + num(slow_++);
        cold_ << name << ":\n    " << pending_.materialise() << "NGP_SPILL(" << hex(in.addr) << ");\n"
              << "    if (ngp_rt_slow(left)) { ngp_rt.steps += " << done_ + 1 << "; goto gone; }\n"
              << "    NGP_LOAD();\n    left = ngp_rt.left;\n    pc = machine.cpu.pc;\n";
        if (resume) {
            cold_ << "    if (pc == " << hex(in.next) << ") goto R_" << label(in.addr) << ";\n";
            resume_.insert(in.addr);
        }
        cold_ << "    ngp_rt.steps += " << done_ + 1 << ";\n    goto dispatch;\n";
        return name;
    }

    /* the (mem) address in `a`, the accesses checked, the register stepped */
    void address(const Insn& in, bool read, bool write, const std::string& also = "") {
        line("const uint32_t a = " + in.mem.address() + ";");
        std::string bad;
        const auto add = [&](const std::string& s) { bad += (bad.empty() ? "" : " || ") + s; };
        if (read && !port_) add("!ngp_can_read(a, " + num(in.width) + ")");
        if (write && !port_) add("!ngp_can_write(a, " + num(in.width) + ")");
        if (!also.empty()) add(also);
        const bool resume = in.op == Op::load || in.op == Op::store || in.op == Op::push_m;
        if (!bad.empty()) line("if (" + bad + ") goto " + slow_path(in, resume) + ";");
        if (!in.mem.commit().empty()) line(in.mem.commit());
    }

    static std::string sign(int bits) { return bits == 8 ? "(int8_t)" : bits == 16 ? "(int16_t)" : "(int32_t)"; }

    /* the C condition of `cc`, from the pending operands where that is direct */
    std::string condition(int cc) {
        if (cc == 0) return "0";
        if (cc == 8) return "1";
        const int c = cc & 7;
        std::string s;
        const std::string t = sign(pending_.bits);
        const std::string u = pending_.bits == 8 ? "(uint8_t)" : pending_.bits == 16 ? "(uint16_t)" : "(uint32_t)";
        switch (pending_.kind) {
            case Pending::sub:
                if (c == 1) s = t + "fa < " + t + "fb";
                else if (c == 2) s = t + "fa <= " + t + "fb";
                else if (c == 3) s = "fa <= fb";
                else if (c == 5) s = t + "(fa - fb) < 0";
                else if (c == 6) s = "fa == fb";
                else if (c == 7) s = "fa < fb";
                break;
            case Pending::logic:
                if (c == 3 || c == 6) s = "!fa";
                else if (c == 5) s = t + "fa < 0";
                else if (c == 7) s = "0";
                break;
            case Pending::add: case Pending::inc:
                if (c == 6) s = "!" + u + "(fa + fb)";
                break;
            case Pending::dec:
                if (c == 6) s = "!" + u + "(fa - fb)";
                break;
            case Pending::tested:
                if (c == 6) s = "!fa";
                break;
            case Pending::none: break;
        }
        if (s.empty()) {
            flush_flags();
            static const char* flag[8] = {
                "0", "(((f >> 7) ^ (f >> 2)) & 1)", "(((f >> 6) | ((f >> 7) ^ (f >> 2))) & 1)",
                "(f & 0x41)", "(f & 4)", "(f & 0x80)", "(f & 0x40)", "(f & 1)"
            };
            s = flag[c];
        }
        return cc >= 8 ? "!(" + s + ")" : "(" + s + ")";
    }

    /* kind on (d, s) at `bits`; `store` receives the result's expression */
    template <class Store> void alu(int kind, int bits, const std::string& d, const std::string& s, Store store) {
        const std::string mask = hex(bits == 32 ? 0xFFFFFFFFu : (1u << bits) - 1);
        const bool add = kind == ADD || kind == ADC;
        if (kind == AND || kind == XOR || kind == OR) {
            line("{ const uint32_t d_ = " + d + ", s_ = " + s + ";");
            writer(Pending::logic, bits, kind == AND ? 0x10u : 0u);
            line(std::string("fa = d_ ") + (kind == AND ? "&" : kind == XOR ? "^" : "|") + " s_; }");
            store(std::string("fa"));
            return;
        }
        if (kind == ADC || kind == SBC) {
            flush_flags(); /* the carry is read; the helper writes the new flags */
            line("fa = ngp_fl_carry(&f, " + d + ", " + s + ", " + num(bits) + ", " + (add ? "0" : "1") + ");");
            store(std::string("fa"));
            return;
        }
        {
            line("{ const uint32_t d_ = " + d + ", s_ = " + s + ";");
            writer(add ? Pending::add : Pending::sub, bits);
            line("fa = d_; fb = s_; }");
        }
        if (kind != CP) store("((fa " + std::string(add ? "+" : "-") + " fb) & " + mask + ")");
    }

    std::string ld(int width, const std::string& a) const {
        return std::string(port_ ? "ngp_gen_ld" : "ngp_ld") + num(width * 8) + "(" + a + ")";
    }
    std::string st(int width, const std::string& a, const std::string& v) const {
        return std::string(port_ ? "ngp_gen_st" : "ngp_st") + num(width * 8) + "(" + a + ", " + v + ");";
    }

    void instruction(const Insn& in) {
        const std::string count = num(in.count);
        switch (in.op) {
            case Op::slow:
                flush_flags();
                line("NGP_SPILL(" + hex(in.addr) + ");");
                line("ngp_rt.steps += " + num(done_ + 1) + ";");
                line("if (ngp_rt_slow(left)) goto gone;");
                line("NGP_LOAD();");
                line("left = ngp_rt.left;");
                line("pc = machine.cpu.pc;");
                line("goto dispatch;");
                done_ = 0;
                break;
            case Op::nop: finish(in); break;
            case Op::move:
                line(in.dst.set(in.has_imm ? hex(in.imm & in.dst.mask()) : in.src.get()));
                finish(in);
                break;
            case Op::alu:
                alu(in.kind, in.dst.bits, in.dst.get(), in.has_imm ? hex(in.imm & in.dst.mask()) : in.src.get(),
                    [&](const std::string& r) { line(in.dst.set(r)); });
                finish(in);
                break;
            case Op::incdec: {
                const std::string op = in.kind ? " - " : " + ";
                if (in.dst.bits == 8) {
                    line("{ const uint32_t d_ = " + in.dst.get() + ";");
                    writer(in.kind ? Pending::dec : Pending::inc, 8);
                    line("fa = d_; fb = " + count + "u; }");
                    line(in.dst.set("((fa" + op + "fb) & 0xFFu)"));
                } else { /* words and longs change no flag */
                    line(in.dst.set("((" + in.dst.get() + op + count + "u) & " + hex(in.dst.mask()) + ")"));
                }
                finish(in);
                break;
            }
            case Op::extz:
                if (in.dst.bits == 16) line(in.dst.set("(" + in.dst.get() + " & 0xFFu)"));
                else if (in.dst.bits == 32) line(in.dst.set("(" + in.dst.get() + " & 0xFFFFu)"));
                finish(in);
                break;
            case Op::exts:
                if (in.dst.bits == 16) line(in.dst.set("(uint16_t)(int16_t)(int8_t)" + in.dst.get()));
                else if (in.dst.bits == 32) line(in.dst.set("(uint32_t)(int32_t)(int16_t)" + in.dst.get()));
                finish(in);
                break;
            case Op::shift:
                flush_flags();
                line("const uint32_t v_ = ngp_fl_shift(&f, " + in.dst.get() + ", " + num(in.dst.bits) + ", " +
                     num(in.kind) + ", " + count + ");");
                line(in.dst.set("v_"));
                finish(in);
                break;
            case Op::carry: {
                flush_flags();
                static const char* const set[4] = { "f &= ~0x07u;", "f = (f & ~0x12u) | 1u;", "f = (f & ~0x02u) ^ 1u;",
                                                    "f = (f & ~0x03u) | (f & 0x40u ? 0u : 1u);" };
                line(set[in.kind]);
                finish(in);
                break;
            }
            case Op::cpl:
                flush_flags();
                line(in.dst.set("(~" + in.dst.get() + " & " + hex(in.dst.mask()) + ")"));
                line("f |= 0x12u;");
                finish(in);
                break;
            case Op::neg:
                alu(SUB, in.dst.bits, "0x0u", in.dst.get(), [&](const std::string& r) { line(in.dst.set(r)); });
                finish(in);
                break;
            case Op::setcc: {
                const std::string c = condition(in.cc);
                line(in.dst.set("(" + c + " ? 1u : 0u)"));
                finish(in);
                break;
            }
            case Op::bit: {
                const uint32_t b = (1u << in.count) & in.dst.mask();
                if (in.kind == 3) {
                    line("{ const uint32_t t_ = " + in.dst.get() + " & " + hex(b) + ";");
                    writer(Pending::tested, 8);
                    line("fa = t_; }");
                } else {
                    const char* op = in.kind == 0 ? " & ~" : in.kind == 1 ? " | " : " ^ ";
                    line(in.dst.set("((" + in.dst.get() + op + hex(b) + ") & " + hex(in.dst.mask()) + ")"));
                }
                finish(in);
                break;
            }
            case Op::exchange:
                line("const uint32_t t_ = " + in.dst.get() + ";");
                line(in.dst.set(in.src.get()));
                line(in.src.set("t_"));
                finish(in);
                break;
            case Op::push:
                line("const uint32_t v_ = " + (in.has_imm ? hex(in.imm) : in.src.get()) + ", a = r7 - " +
                     num(in.width) + "u;");
                line("if (!ngp_can_write(a, " + num(in.width) + ")) goto " + slow_path(in, true) + ";");
                line("r7 = a;");
                line(st(in.width, "a", "v_"));
                finish(in);
                break;
            case Op::pop:
                line("const uint32_t a = r7;");
                line("if (!ngp_can_read(a, " + num(in.width) + ")) goto " + slow_path(in, true) + ";");
                line("const uint32_t v_ = " + ld(in.width, "a") + ";");
                line("r7 = a + " + num(in.width) + "u;");
                line(in.dst.set("v_"));
                finish(in);
                break;
            case Op::djnz:
                line("const uint32_t v_ = (" + in.dst.get() + " - 1u) & " + hex(in.dst.mask()) + ";");
                line(in.dst.set("v_"));
                line("if (v_) {");
                take_branch(in, in.imm, in.taken);
                line("}");
                finish(in);
                break;
            case Op::jump:
                if (in.cc == 8) {
                    take_branch(in, in.imm, in.taken);
                } else {
                    const std::string c = condition(in.cc);
                    line("if (" + c + ") {");
                    take_branch(in, in.imm, in.taken);
                    line("}");
                    finish(in);
                }
                break;
            case Op::call:
                line("const uint32_t a = r7 - 4u;");
                line("if (!ngp_can_write(a, 4)) goto " + slow_path(in, false) + ";");
                line("r7 = a;");
                line(st(4, "a", hex(in.next)));
                if (port_ && region_of_) {
                    auto tr = region_of_->find(in.imm);
                    if (tr != region_of_->end() && tr->second != index_) {
                        line("ngp_rt.steps += " + num(done_ + 1) + ";");
                        line(tick(in.taken, hex(in.imm), true));
                        flush_flags();
                        line("NGP_SPILL(" + hex(in.next) + ");");
                        line("ngp_rt.left = left;");
                        line("machine.cpu.pc = " + hex(in.imm) + ";");
                        line("/* direct call to translated function */");
                        line("{ int r_ = region_" + std::to_string(tr->second) + "();");
                        line("  if (!r_) { pc = machine.cpu.pc; goto gone; } }");
                        line("NGP_LOAD();");
                        line("left = ngp_rt.left;");
                        line("pc = machine.cpu.pc;");
                        line("if (pc != " + hex(in.next) + ") goto out;");
                        done_ = 0;
                        break;
                    }
                }
                take_branch(in, in.imm, in.taken);
                break;
            case Op::ret:
                line("const uint32_t a = r7;");
                line("if (!ngp_can_read(a, 4)) goto " + slow_path(in, false) + ";");
                line("r7 = a + 4u;");
                line("pc = ngp_ld32(a);");
                line("ngp_rt.steps += " + num(done_ + 1) + ";");
                flush_flags();
                line(tick(in.cycles, "pc", true));
                if (port_) {
                    line("NGP_SPILL(pc); ngp_rt.left = left; return 1; /* direct return */");
                } else {
                    line("goto dispatch;");
                }
                done_ = 0;
                break;
            case Op::load:
                address(in, true, false);
                line(in.dst.set(ld(in.width, "a")));
                finish(in);
                break;
            case Op::store:
                address(in, false, true);
                line(st(in.width, "a", in.has_imm ? hex(in.imm) : in.src.get()));
                finish(in);
                break;
            case Op::lea:
                line("const uint32_t a = " + in.mem.address() + ";");
                if (!in.mem.commit().empty()) line(in.mem.commit());
                line(in.dst.set(in.dst.bits == 16 ? "(a & 0xFFFFu)" : "a"));
                finish(in);
                break;
            case Op::push_m:
                address(in, true, false, "!ngp_can_write(r7 - " + num(in.width) + "u, " + num(in.width) + ")");
                line("const uint32_t v_ = " + ld(in.width, "a") + ";");
                line("r7 -= " + num(in.width) + "u;");
                line(st(in.width, "r7", "v_"));
                finish(in);
                break;
            case Op::alu_rm:
                address(in, true, false);
                alu(in.kind, in.dst.bits, in.dst.get(), ld(in.width, "a"),
                    [&](const std::string& r) { line(in.dst.set(r)); });
                finish(in);
                break;
            case Op::alu_mr:
                address(in, true, in.kind != CP);
                alu(in.kind, in.width * 8, ld(in.width, "a"), in.has_imm ? hex(in.imm) : in.src.get(),
                    [&](const std::string& r) { line(st(in.width, "a", r)); });
                finish(in);
                break;
            case Op::incdec_m:
                address(in, true, true);
                line("{ const uint32_t d_ = " + ld(in.width, "a") + ";");
                writer(in.kind ? Pending::dec : Pending::inc, in.width * 8);
                line("fa = d_; fb = " + count + "u; }");
                line(st(in.width, "a", std::string("fa ") + (in.kind ? "-" : "+") + " fb"));
                finish(in);
                break;
            case Op::bit_m: {
                address(in, true, in.kind != 3);
                const uint32_t b = 1u << in.count;
                if (in.kind == 3) {
                    line("{ const uint32_t t_ = " + ld(1, "a") + " & " + hex(b) + ";");
                    writer(Pending::tested, 8);
                    line("fa = t_; }");
                } else {
                    const char* op = in.kind == 0 ? " & ~" : in.kind == 1 ? " | " : " ^ ";
                    line(st(1, "a", ld(1, "a") + std::string(op) + hex(b)));
                }
                finish(in);
                break;
            }
            case Op::jump_m: case Op::call_m: case Op::ret_m: {
                const std::string c = condition(in.cc);
                flush_flags();
                line("const int c_ = " + c + ";");
                const bool call = in.op == Op::call_m, ret = in.op == Op::ret_m;
                address(in, false, false, call ? "(c_ && !ngp_can_write(r7 - 4u, 4))"
                                               : ret ? "(c_ && !ngp_can_read(r7, 4))" : "");
                line("(void)a;");
                line("ngp_rt.steps += " + num(done_ + 1) + ";");
                line("if (c_) {");
                if (call) {
                    line("r7 -= 4u;");
                    line(st(4, "r7", hex(in.next)));
                    line("pc = a;");
                } else if (ret) {
                    line("pc = ngp_ld32(r7);");
                    line("r7 += 4u;");
                } else {
                    line("pc = a;");
                }
                line(tick(in.taken, "pc", true));
                line("goto dispatch;");
                line("}");
                line(tick(in.cycles, hex(in.next), true));
                done_ = 0; /* counted above: the next instruction starts a block */
                break;
            }
        }
    }
};

/* is the instruction after this one reached other than by running into it? */
bool splits(const Insn& in) {
    return in.op == Op::slow || in.op == Op::jump || in.op == Op::jump_m || in.op == Op::ret ||
           in.op == Op::ret_m || in.op == Op::call || in.op == Op::call_m || in.op == Op::djnz;
}

/* a constant operand address the translated code never takes directly
 * (ngp_gen_rt.h): the instruction is the interpreter's */
bool device_operand(const Insn& in) {
    switch (in.op) {
        case Op::load: case Op::store: case Op::alu_rm: case Op::alu_mr: case Op::incdec_m:
        case Op::bit_m: case Op::push_m: break;
        default: return false;
    }
    if (in.mem.base >= 0 || in.mem.has_index) return false;
    const uint32_t a = in.mem.disp & 0xFFFFFFu;
    const bool reads = in.op != Op::store;
    if (a >= 0x4000u && a < 0x8000u) return false;
    if ((a >= 0x8200u && a < 0x8400u) || (a >= 0x8800u && a < 0x8900u) || (a >= 0x9000u && a < 0xC000u)) return false;
    if (reads && (a == 0x8009u || (a >= 0x200000u && a < 0x400000u))) return false;
    return true;
}

} // namespace

std::string emit_code(const std::vector<uint8_t>& rom, const EmitOptions& options, EmitStats& stats) {
    Decoder decoder(rom);
    std::vector<Insn> all;
    std::set<uint32_t> leaders;
    for (size_t off = 0; off < options.heads.size() && off < rom.size(); off++) {
        if (!options.heads[off]) continue;
        stats.reached++;
        if (options.max_instructions && all.size() >= options.max_instructions) continue;
        const uint32_t at = uint32_t(off < 0x200000u ? 0x200000u + off : 0x800000u + off - 0x200000u);
        all.push_back(decoder.decode(at));
        if (device_operand(all.back())) all.back().op = Op::slow;
        if (options.heads[off] & EmitOptions::entered) leaders.insert(at);
    }

    for (size_t i = 0; i < all.size(); ++i) all[i].poll = poll_loop(all, i);

    /* regions: runs of covered code, cut at holes and at a size gcc likes */
    std::vector<std::vector<Insn>> regions;
    int straight = 0;
    for (const Insn& in : all) {
        const bool cut = regions.empty() || regions.back().size() >= 96 ||
                         in.addr - regions.back().back().addr > 0x400u;
        if (cut) regions.emplace_back();
        /* an entry at least every eight instructions: an interrupt returns anywhere */
        const bool reads = (in.op == Op::jump || in.op == Op::jump_m || in.op == Op::call_m ||
                            in.op == Op::ret_m || in.op == Op::setcc) && in.cc != 8 && in.cc != 0;
        if (cut || splits(regions.back().back()) || regions.back().back().next != in.addr ||
            (++straight >= 8 && !reads))
            leaders.insert(in.addr);
        if (leaders.count(in.addr)) straight = 0;
        regions.back().push_back(in);
        if (in.op == Op::jump || in.op == Op::call || in.op == Op::djnz) leaders.insert(in.imm);
        if (in.op == Op::slow) stats.interpreted++;
    }

    std::ostringstream o;
    o << "/* Generated by m0recomp --system ngp" << (options.port ? " --ngp-port" : "") << ". Do not edit."
      << (options.port ? "\n * True port: direct C calls and returns, constant ports resolved, waits to events." : "")
      << " */\n"
      << "#include \"ngp_gen_rt.h\"\n\n";
    std::map<uint32_t, int> region_of;
    for (size_t r = 0; r < regions.size(); r++)
        for (const Insn& in : regions[r]) region_of[in.addr] = int(r);
    if (options.port) {
        for (size_t r = 0; r < regions.size(); r++)
            o << "static int region_" << r << "(void);\n";
        o << "\n";
        for (const Insn& in : all) {
            if (in.poll) {
                stats.waits++;
                char row[96];
                std::snprintf(row, sizeof row, "%06x -> %06x poll/idle loop", in.addr, in.imm);
                stats.wait_rows.emplace_back(row);
            } else if (in.op == Op::jump && in.cc == 8 && in.imm == in.addr) {
                stats.waits++;
                char row[96];
                std::snprintf(row, sizeof row, "%06x -> %06x self-jump", in.addr, in.imm);
                stats.wait_rows.emplace_back(row);
            }
        }
    }
    std::vector<std::pair<uint32_t, int>> entries;
    for (size_t r = 0; r < regions.size(); r++) {
        o << Region(regions[r], leaders, int(r), options.port, &region_of).emit() << "\n";
        for (const Insn& in : regions[r])
            if (leaders.count(in.addr)) entries.emplace_back(in.addr, int(r));
    }
    stats.compiled = all.size();
    stats.regions = regions.size();
    stats.entries = entries.size();

    unsigned bits = 4;
    while ((size_t(1) << bits) < entries.size() * 2) bits++;
    const size_t slots = size_t(1) << bits;
    std::vector<std::pair<uint32_t, int>> slot(slots, {0, -1});
    for (const auto& e : entries) {
        unsigned h = uint32_t(e.first * 0x9E3779B1u) >> (32 - bits);
        while (slot[h].second >= 0) h = (h + 1) & (slots - 1);
        slot[h] = e;
    }
    o << "static int (*const region_fn[" << std::max<size_t>(regions.size(), 1) << "])(void) = {";
    for (size_t r = 0; r < regions.size(); r++) o << (r % 8 ? " " : "\n    ") << "region_" << r << ",";
    if (regions.empty()) o << "0";
    o << "\n};\nstatic const struct { uint32_t pc; int32_t region; } entry_slot[" << slots << "] = {";
    for (size_t i = 0; i < slots; i++)
        o << (i % 4 ? " " : "\n    ") << "{" << hex(slot[i].first) << ", " << slot[i].second << "},";
    o << "\n};\n\n"
      << "static int entry_of(uint32_t pc) {\n"
      << "    uint32_t h = (uint32_t)(pc * 0x9E3779B1u) >> " << (32 - bits) << ";\n"
      << "    while (entry_slot[h].region >= 0 && entry_slot[h].pc != pc) h = (h + 1u) & " << (slots - 1) << "u;\n"
      << "    return entry_slot[h].region;\n"
      << "}\n\n"
      << "/* code the regions do not hold costs a lookup and nothing else */\n"
      << "void ngp_gen_run(void) {\n"
      << "    ngp_rt.steps = 0;\n"
      << "    int region = entry_of(machine.cpu.pc);\n"
      << "    if (region < 0) return;\n"
      << "    ngp_rt_begin();\n"
      << "    do {\n"
      << "        if (!region_fn[region]() || ngp_rt.stop || ngp_rt.idle) break;\n"
      << "        region = entry_of(machine.cpu.pc);\n"
      << "    } while (region >= 0);\n"
      << "    ngp_rt_end();\n"
      << "}\n";
    return o.str();
}

} // namespace m0boy::ngp
