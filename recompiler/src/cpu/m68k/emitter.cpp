/* 68000 -> C, for every machine with a 68000.
 *
 * Instructions reached from the seeds are grouped by address into regions,
 * one C function each, with gotos inside and a switch on the entry at the
 * top (region()).  What differs between machines is in Form: the program in
 * ROM behind a dispatcher (run(), the Mega Drive) or in RAM, each
 * instruction checking its words (ram(), the sound CPU of the Saturn).  The
 * Neo Geo still has its own form, one function per page (bus()).
 *
 * Every exit returns to the dispatcher: a known target in another region can
 * leave its entry as a hint for the lookup; RTS, RTE, JMP/JSR through a
 * register and exceptions leave m->pc to be looked up; what has no entry
 * (the rare instructions listed in decode(), what the walk did not reach)
 * is the interpreter's.
 *
 * The semantics are the interpreter's (m68k_interp.h): the same helpers
 * (m68k_ops.h), the same cycle counts (m68k_time.h, included here so
 * the counts are folded from one table), the same order of bus accesses and
 * register side effects.  The slice may end after any instruction, so every
 * instruction is an entry and the budget is checked after each one, as the
 * interpreter's loop does; idle loops are spent at once like the
 * interpreter spends them (m68k_idle_loop, m68k_idle). */
#include "emitter.h"
#include "../../../../targets/m68k/runtime/m68k_time.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <sstream>
#include <utility>

namespace m0boy::m68k {
namespace {

std::string hx(uint32_t v) { char b[16]; std::snprintf(b, sizeof b, "0x%xu", v); return b; }
std::string lbl(uint32_t v) { char b[16]; std::snprintf(b, sizeof b, "L_%06x", v); return b; }
const char *mask_c(unsigned size) { return size == 1 ? "0xffu" : size == 2 ? "0xffffu" : "0xffffffffu"; }
const char *rd_c(unsigned size) { return size == 1 ? "m68k_rd8" : size == 2 ? "m68k_rd16" : "m68k_rd32"; }
const char *wr_c(unsigned size) { return size == 1 ? "m68k_wr8" : size == 2 ? "m68k_wr16" : "m68k_wr32"; }
const char *wr_cast(unsigned size) { return size == 1 ? "(uint8_t)" : size == 2 ? "(uint16_t)" : ""; }

/* An operand: mode/reg as encoded, with what its extension words hold. */
struct Ea {
    unsigned mode = 0, reg = 0;
    uint32_t value = 0;     /* address (abs, PC-relative), displacement, or immediate */
    uint16_t ext = 0;       /* brief extension word of the indexed modes */
    bool constant_addr() const { return mode == 7 && reg <= 2; }
    bool memory() const { return mode >= 2 && !(mode == 7 && reg == 4); }
};

struct Ins {
    uint32_t addr = 0, next = 0, target = 0;
    uint16_t op = 0;
    bool has_target = false, falls = true;
    int region = -1;
    unsigned local = 0, global = 0;
};

/* What a machine asks of its regions. */
struct Form {
    unsigned wait = 0;            /* cycles each read of the bus costs over the 68000's own time */
    bool guard = false;           /* program in RAM: each instruction compares its words, a region returns 0 on a difference */
    bool wait_loops = false;      /* short backward branches go once to the interpreter's wait loop detection */
    bool idle = false;            /* idle loops on a constant address are spent at once (program in ROM) */
    uint32_t ram = 0;             /* idle: where the RAM such a loop watches begins, up to the end of the bus */
    bool lazy = false;            /* memory is mostly direct: an access commits the cycles itself, when it leaves plain memory */
    const char *hint = nullptr;   /* variable that receives the entry a region leaves for, for the dispatcher */
};

class Emitter {
public:
    Emitter(const std::vector<uint8_t> &rom, bool fold_reads = true) : rom_(rom), fold_reads_(fold_reads) {}
    std::string bus(const std::set<uint32_t> &starts, EmitStats &stats, std::vector<std::string> &chunks);
    std::string run(const std::set<uint32_t> &seeds, EmitStats &stats);
    std::string ram(const RamProgram &program, unsigned wait, EmitStats &stats);

private:
    const std::vector<bool> *known_ = nullptr;   /* ram(): the bytes the image really has */
    const std::vector<uint8_t> &rom_;
    const bool fold_reads_;
    std::map<uint32_t, Ins> ins_;
    std::vector<std::vector<uint32_t>> regions_;
    unsigned tmp_ = 0;

    bool in_rom(uint32_t at, uint32_t bytes) const {
        if (at + bytes > rom_.size()) return false;
        for (uint32_t i = 0; known_ && i < bytes; ++i) if (!(*known_)[at + i]) return false;
        return true;
    }
    uint16_t w16(uint32_t at) const { return uint16_t(rom_[at] << 8 | rom_[at + 1]); }
    uint32_t w32(uint32_t at) const { return uint32_t(w16(at)) << 16 | w16(at + 2); }
    bool parse(uint32_t &at, unsigned mode, unsigned reg, unsigned size, Ea &e) const;
    bool decode(uint32_t pc, Ins &in, std::string *code);
    void select(const std::set<uint32_t> &seeds);
    void plan();
    void region(std::ostream &o, size_t r, const Form &form, EmitStats &stats);
    std::string fresh(const char *p) { return std::string(p) + std::to_string(tmp_++); }
    std::string address(const Ea &e, unsigned size, std::string &pre);
    std::string load(const Ea &e, unsigned size, std::string &pre, std::string *addr = nullptr);
    std::string store(const Ea &e, unsigned size, const std::string &value, const std::string &addr);
};

bool Emitter::parse(uint32_t &at, unsigned mode, unsigned reg, unsigned size, Ea &e) const {
    e = Ea{};
    e.mode = mode; e.reg = reg;
    switch (mode) {
    case 0: case 1: case 2: case 3: case 4: return true;
    case 5:
        if (!in_rom(at, 2)) return false;
        e.value = uint32_t(int32_t(int16_t(w16(at)))); at += 2; return true;
    case 6:
        if (!in_rom(at, 2)) return false;
        e.ext = w16(at); at += 2;
        return !(e.ext & 0x0700u);              /* 68000 brief format only */
    default:
        switch (reg) {
        case 0: if (!in_rom(at, 2)) return false; e.value = uint32_t(int32_t(int16_t(w16(at)))); at += 2; return true;
        case 1: if (!in_rom(at, 4)) return false; e.value = w32(at); at += 4; return true;
        case 2: if (!in_rom(at, 2)) return false; e.value = at + uint32_t(int32_t(int16_t(w16(at)))); at += 2; return true;
        case 3: if (!in_rom(at, 2)) return false; e.value = at; e.ext = w16(at); at += 2; return !(e.ext & 0x0700u);
        case 4:
            if (size == 4) { if (!in_rom(at, 4)) return false; e.value = w32(at); at += 4; }
            else { if (!in_rom(at, 2)) return false; e.value = w16(at) & (size == 1 ? 0xffu : 0xffffu); at += 2; }
            return true;
        default: return false;
        }
    }
}

/* The address of a memory operand, as a constant or a local computed in
 * `pre` at this point (side effects of (An)+ and -(An) included). */
std::string Emitter::address(const Ea &e, unsigned size, std::string &pre) {
    const unsigned step = size == 1 && e.reg == 7 ? 2 : size;
    const std::string a = fresh("a");
    auto index = [&](void) {
        const unsigned x = (e.ext >> 12) & 7u;
        std::string r = std::string(e.ext & 0x8000u ? "m->a[" : "m->d[") + std::to_string(x) + "]";
        if (!(e.ext & 0x0800u)) r = "(uint32_t)(int32_t)(int16_t)" + r;
        return r + " + " + hx(uint32_t(int32_t(int8_t(e.ext))));
    };
    switch (e.mode) {
    case 2: pre += "const uint32_t " + a + " = m->a[" + std::to_string(e.reg) + "]; "; break;
    case 3: pre += "const uint32_t " + a + " = m->a[" + std::to_string(e.reg) + "]; m->a[" + std::to_string(e.reg) +
                   "] += " + std::to_string(step) + "u; "; break;
    case 4: pre += "m->a[" + std::to_string(e.reg) + "] -= " + std::to_string(step) + "u; const uint32_t " + a +
                   " = m->a[" + std::to_string(e.reg) + "]; "; break;
    case 5: pre += "const uint32_t " + a + " = m->a[" + std::to_string(e.reg) + "] + " + hx(e.value) + "; "; break;
    case 6: pre += "const uint32_t " + a + " = m->a[" + std::to_string(e.reg) + "] + " + index() + "; "; break;
    default:
        if (e.reg == 3) pre += "const uint32_t " + a + " = " + hx(e.value) + " + " + index() + "; ";
        else return hx(e.value);
    }
    return a;
}

/* The operand's value (masked to `size`), read into a local in `pre`. */
std::string Emitter::load(const Ea &e, unsigned size, std::string &pre, std::string *addr) {
    switch (e.mode) {
    case 0: return "(m->d[" + std::to_string(e.reg) + "] & " + mask_c(size) + ")";
    case 1: return "(m->a[" + std::to_string(e.reg) + "] & " + mask_c(size) + ")";
    default: break;
    }
    if (e.mode == 7 && e.reg == 4) return hx(e.value);
    const std::string a = address(e, size, pre);
    if (addr) *addr = a;
    const std::string v = fresh("v");
    /* constant ROM words fold (m68k_rd* would read the same bytes) */
    if (fold_reads_ && e.constant_addr() && (size == 1 || !(e.value & 1u)) && (e.value & 0xffffffu) + size <= rom_.size()) {
        const uint32_t at = e.value & 0xffffffu;
        const uint32_t k = size == 1 ? rom_[at] : size == 2 ? w16(at) : w32(at);
        pre += "const uint32_t " + v + " = " + hx(k) + "; ";
        return v;
    }
    pre += "const uint32_t " + v + " = " + rd_c(size) + "(m, " + a + "); ";
    return v;
}

std::string Emitter::store(const Ea &e, unsigned size, const std::string &value, const std::string &addr) {
    if (e.mode == 0) return "m68k_setd(m, " + std::to_string(e.reg) + ", " + value + ", " + std::to_string(size) + "); ";
    if (e.mode == 1) return "m->a[" + std::to_string(e.reg) + "] = m68k_sext(" + value + ", " + std::to_string(size) + "); ";
    return std::string(wr_c(size)) + "(m, " + addr + ", " + wr_cast(size) + "(" + value + ")); ";
}

/* Decodes the instruction at pc; with `code`, also writes its C (without
 * the time and the budget check, which run() adds).  False: left to the
 * interpreter. */
bool Emitter::decode(uint32_t pc, Ins &in, std::string *code) {
    if ((pc & 1u) || !in_rom(pc, 2)) return false;
    in = Ins{};
    in.addr = pc;
    const uint16_t op = in.op = w16(pc);
    const unsigned top = op >> 12, reg = (op >> 9) & 7u, mode = (op >> 3) & 7u, ry = op & 7u;
    const std::string R = std::to_string(reg), RY = std::to_string(ry);
    uint32_t at = pc + 2;
    std::string c;
    Ea s, d;
    auto finish = [&](void) { in.next = at; if (code) *code = c; return true; };
    auto alterable = [&](const Ea &e) { return !(e.mode == 7 && e.reg >= 2); };
    auto data_alterable = [&](const Ea &e) { return e.mode != 1 && alterable(e); };
    auto memory_alterable = [&](const Ea &e) { return e.mode >= 2 && alterable(e); };
    auto control = [&](const Ea &e) { return m68k_control(e.mode, e.reg) >= 0; };
    switch (top) {
    case 1: case 2: case 3: {
        const unsigned size = top == 1 ? 1 : top == 2 ? 4 : 2, dmode = (op >> 6) & 7u;
        if (!parse(at, mode, ry, size, s) || (size == 1 && mode == 1)) return false;
        if (!parse(at, dmode, reg, size, d) || !alterable(d) || (size == 1 && dmode == 1)) return false;
        std::string pre;
        std::string v = load(s, size, pre);
        if (mode == 1 && ry == reg && (dmode == 3 || dmode == 4)) {   /* MOVE An,-(An): the register before the step */
            const std::string before = fresh("v");
            pre += "const uint32_t " + before + " = " + v + "; ";
            v = before;
        }
        if (dmode == 1) c = pre + "m->a[" + R + "] = m68k_sext(" + v + ", " + std::to_string(size) + ");";
        else {
            std::string a;
            if (d.memory()) a = address(d, size, pre);
            c = pre + "{ const uint32_t r_ = " + v + "; " + store(d, size, "r_", a) + "m68k_logic(m, r_, " +
                std::to_string(size) + "); }";
        }
        return finish();
    }
    case 7:
        if (op & 0x0100u) return false;
        c = "m->d[" + R + "] = " + hx(uint32_t(int32_t(int8_t(op)))) + "; m68k_logic(m, m->d[" + R + "], 4);";
        return finish();
    case 6: {
        const unsigned cc = (op >> 8) & 15u;
        int32_t disp = int8_t(op);
        if (!(op & 255u)) { if (!in_rom(at, 2)) return false; disp = int16_t(w16(at)); at += 2; }
        if ((op & 255u) == 0xffu) return false;               /* .l is 68020 */
        in.target = pc + 2 + uint32_t(disp);
        in.has_target = true;
        if (cc == 0) in.falls = false;
        if (code) *code = "";
        in.next = at;
        return !(in.target & 1u);
    }
    case 5:
        if ((op & 0x00c0u) == 0x00c0u) {
            const unsigned cc = (op >> 8) & 15u;
            if (mode == 1) {
                if (!in_rom(at, 2)) return false;
                in.target = at + uint32_t(int32_t(int16_t(w16(at))));
                at += 2;
                in.has_target = true;
                if (code) *code = "";
                in.next = at;
                return !(in.target & 1u);
            }
            if (!parse(at, mode, ry, 1, d) || !data_alterable(d)) return false;
            std::string pre, a;
            if (d.memory()) a = address(d, 1, pre);
            c = "{ const int t_ = m68k_cc(m, " + std::to_string(cc) + "); " +
                (mode == 0 ? "if (t_) fc_ += M68K_SCC_TRUE_DN; " : "") + pre +
                store(d, 1, "t_ ? 0xffu : 0u", a) + "}";
            return finish();
        } else {
            const unsigned size = 1u << ((op >> 6) & 3u), q = reg ? reg : 8;
            const bool sub = op & 0x0100u;
            if (mode == 1) {
                if (size == 1) return false;
                c = "m->a[" + RY + "] " + (sub ? "-= " : "+= ") + std::to_string(q) + "u;";
                return finish();
            }
            if (!parse(at, mode, ry, size, d) || !data_alterable(d)) return false;
            std::string pre, a;
            const std::string v = load(d, size, pre, &a);
            c = pre + "{ const uint32_t r_ = " + (sub ? "m68k_sub" : "m68k_add") + "(m, " + v + ", " + std::to_string(q) +
                "u, " + std::to_string(size) + "); " + store(d, size, "r_", a) + "}";
            return finish();
        }
    case 0: {
        if ((op & 0x0138u) == 0x0108u) {                     /* MOVEP */
            if (!in_rom(at, 2)) return false;
            const unsigned n = (op & 0x0040u) ? 4 : 2;
            c = "{ const uint32_t p_ = m->a[" + RY + "] + " + hx(uint32_t(int32_t(int16_t(w16(at))))) + "; ";
            at += 2;
            if (op & 0x0080u)
                for (unsigned i = 0; i < n; ++i)
                    c += "m68k_wr8(m, p_ + " + std::to_string(2 * i) + "u, (uint8_t)(m->d[" + R + "] >> " + std::to_string(8 * (n - 1 - i)) + ")); ";
            else {
                c += "uint32_t v_ = 0; ";
                for (unsigned i = 0; i < n; ++i) c += "v_ = v_ << 8 | m68k_rd8(m, p_ + " + std::to_string(2 * i) + "u); ";
                c += "m68k_setd(m, " + R + ", v_, " + std::to_string(n) + "); ";
            }
            c += "}";
            return finish();
        }
        if ((op & 0x0100u) || (op & 0x0f00u) == 0x0800u) {
            const unsigned kind = (op >> 6) & 3u, size = mode == 0 ? 4 : 1;
            std::string bit;
            if (op & 0x0100u) bit = "m->d[" + R + "]";
            else { if (!in_rom(at, 2)) return false; bit = hx(w16(at) & 0xffu); at += 2; }
            if (!parse(at, mode, ry, size, d) || d.mode == 1) return false;
            if (kind && !data_alterable(d)) return false;
            if (!kind && d.mode == 7 && d.reg == 4 && !(op & 0x0100u)) return false;
            std::string pre, a;
            const std::string v = load(d, size, pre, &a);
            c = "{ const uint32_t b_ = 1u << (" + bit + " & " + (size == 4 ? "31u" : "7u") + "); " +
                (mode == 0 && kind ? "fc_ += m68k_bit_surcharge(" + bit + "); " : std::string()) + pre +
                "m->sr = (uint16_t)((m->sr & ~M68K_Z) | (" + v + " & b_ ? 0 : M68K_Z)); ";
            if (kind) c += store(d, size, kind == 1 ? v + " ^ b_" : kind == 2 ? v + " & ~b_" : v + " | b_", a);
            c += "}";
            return finish();
        }
        if ((op & 0xffbfu) == 0x003cu || (op & 0xffbfu) == 0x023cu || (op & 0xffbfu) == 0x0a3cu) {
            if (!in_rom(at, 2)) return false;
            const uint16_t v = w16(at); at += 2;
            const unsigned k = (op >> 9) & 7u;
            const char *o = k == 0 ? " | " : k == 1 ? " & " : " ^ ";
            if (op & 0x0040u) c = std::string("m68k_set_sr(m, (uint16_t)(m->sr") + o + hx(v) + "));";
            else c = std::string("m->sr = (uint16_t)(m->sr") + o + hx(k == 1 ? 0xffe0u | (v & 0x1fu) : v & 0x1fu) + ");";
            return finish();
        }
        const unsigned k = (op >> 9) & 7u;
        unsigned size = (op >> 6) & 3u;
        if (size == 3 || k == 4 || k == 7) return false;
        size = 1u << size;
        uint32_t imm;
        if (size == 4) { if (!in_rom(at, 4)) return false; imm = w32(at); at += 4; }
        else { if (!in_rom(at, 2)) return false; imm = w16(at) & (size == 1 ? 0xffu : 0xffffu); at += 2; }
        if (!parse(at, mode, ry, size, d) || !data_alterable(d)) return false;
        std::string pre, a;
        const std::string v = load(d, size, pre, &a), S = std::to_string(size), I = hx(imm);
        switch (k) {
        case 0: c = pre + "{ const uint32_t r_ = " + v + " | " + I + "; " + store(d, size, "r_", a) + "m68k_logic(m, r_, " + S + "); }"; break;
        case 1: c = pre + "{ const uint32_t r_ = " + v + " & " + I + "; " + store(d, size, "r_", a) + "m68k_logic(m, r_, " + S + "); }"; break;
        case 2: c = pre + "{ const uint32_t r_ = m68k_sub(m, " + v + ", " + I + ", " + S + "); " + store(d, size, "r_", a) + "}"; break;
        case 3: c = pre + "{ const uint32_t r_ = m68k_add(m, " + v + ", " + I + ", " + S + "); " + store(d, size, "r_", a) + "}"; break;
        case 5: c = pre + "{ const uint32_t r_ = " + v + " ^ " + I + "; " + store(d, size, "r_", a) + "m68k_logic(m, r_, " + S + "); }"; break;
        default: c = pre + "m68k_cmp(m, " + v + ", " + I + ", " + S + ");"; break;
        }
        return finish();
    }
    case 4: {
        switch (op) {
        case 0x4e70: case 0x4e71: return finish();
        case 0x4e72:
            if (!in_rom(at, 2)) return false;
            c = "m68k_set_sr(m, " + hx(w16(at)) + "); m->stopped = 1;"; at += 2;
            return finish();
        case 0x4e73:
            c = "{ const uint16_t s_ = m68k_pop16(m); m->pc = m68k_pop32(m); m68k_set_sr(m, s_); } goto dyn;";
            in.falls = false; return finish();
        case 0x4e75:
            c = "m->pc = m68k_pop32(m); goto dyn;";
            in.falls = false; return finish();
        default: break;
        }
        if ((op & 0xfff0u) == 0x4e40u) {
            /* its handler usually returns to the next instruction: walk on */
            c = "m68k_exception(m, " + std::to_string(32 + (op & 15u)) + ", " + hx(at) + "); goto dyn;";
            return finish();
        }
        if (op == 0x4e76u) {
            c = "if (m->sr & M68K_V) { fc_ += 30u; M68K_FLUSH(); m68k_exception(m, 7, " + hx(at) + "); goto dyn; }";
            return finish();
        }
        if (op == 0x4e77u) {
            c = "{ const uint16_t c_ = m68k_pop16(m); m->sr = (uint16_t)((m->sr & 0xff00u) | (c_ & 0x1fu)); m->pc = m68k_pop32(m); } goto dyn;";
            in.falls = false; return finish();
        }
        if ((op & 0xfff8u) == 0x4e50u) {
            if (!in_rom(at, 2)) return false;
            c = "m68k_push32(m, m->a[" + RY + "]); m->a[" + RY + "] = m->a[7]; m->a[7] += " +
                hx(uint32_t(int32_t(int16_t(w16(at))))) + ";";
            at += 2; return finish();
        }
        if ((op & 0xfff8u) == 0x4e58u) { c = "m->a[7] = m->a[" + RY + "]; m->a[" + RY + "] = m68k_pop32(m);"; return finish(); }
        if ((op & 0xfff0u) == 0x4e60u) {
            c = (op & 8u) ? "m->a[" + RY + "] = m->usp;" : "m->usp = m->a[" + RY + "];";
            return finish();
        }
        if ((op & 0xffc0u) == 0x4e80u || (op & 0xffc0u) == 0x4ec0u) {
            if (!parse(at, mode, ry, 4, d) || !control(d)) return false;
            const bool call = !(op & 0x0040u);
            if (d.constant_addr()) {
                in.target = d.value;
                in.has_target = true;
                in.falls = call;
                in.next = at;
                if (code) *code = call ? "m68k_push32(m, " + hx(at) + ");" : "";
                return !(in.target & 1u);
            }
            std::string pre;
            const std::string a = address(d, 4, pre);
            c = pre + (call ? "m68k_push32(m, " + hx(at) + "); " : "") + "m->pc = " + a + "; goto dyn;";
            in.falls = false;
            return finish();
        }
        if ((op & 0xf1c0u) == 0x41c0u) {
            if (!parse(at, mode, ry, 4, d) || !control(d)) return false;
            std::string pre;
            const std::string a = address(d, 4, pre);
            c = pre + "m->a[" + R + "] = " + a + ";";
            return finish();
        }
        if ((op & 0xf1c0u) == 0x4180u) {                     /* CHK.W */
            if (!parse(at, mode, ry, 2, s) || s.mode == 1) return false;
            std::string pre;
            const std::string v = load(s, 2, pre);
            c = pre + "{ const int16_t b_ = (int16_t)" + v + ", x_ = (int16_t)m->d[" + R + "]; if (x_ < 0 || x_ > b_) { "
                "m->sr = (uint16_t)((m->sr & ~M68K_N) | (x_ < 0 ? M68K_N : 0)); fc_ += 30u; M68K_FLUSH(); m68k_exception(m, 6, " + hx(at) + "); goto dyn; } }";
            return finish();
        }
        if ((op & 0xfff8u) == 0x4840u) {
            c = "{ const uint32_t v_ = m->d[" + RY + "]; m->d[" + RY + "] = v_ << 16 | v_ >> 16; m68k_logic(m, m->d[" + RY + "], 4); }";
            return finish();
        }
        if ((op & 0xffc0u) == 0x4840u) {
            if (!parse(at, mode, ry, 4, d) || !control(d)) return false;
            std::string pre;
            const std::string a = address(d, 4, pre);
            c = pre + "m68k_push32(m, " + a + ");";
            return finish();
        }
        if ((op & 0xffb8u) == 0x4880u) {
            c = (op & 0x0040u) ? "m->d[" + RY + "] = (uint32_t)(int32_t)(int16_t)m->d[" + RY + "]; m68k_logic(m, m->d[" + RY + "], 4);"
                               : "m68k_setd(m, " + RY + ", (uint32_t)(int32_t)(int8_t)m->d[" + RY + "], 2); m68k_logic(m, m->d[" + RY + "], 2);";
            return finish();
        }
        if ((op & 0xfb80u) == 0x4880u) {                     /* MOVEM, unrolled */
            const unsigned size = (op & 0x0040u) ? 4 : 2;
            const bool to_regs = op & 0x0400u;
            if (!in_rom(at, 2)) return false;
            const uint16_t list = w16(at); at += 2;
            unsigned count = 0;
            for (uint16_t l = list; l; l &= uint16_t(l - 1)) ++count;
            const std::string S = std::to_string(size), extra = "fc_ += " + std::to_string(count * (size == 4 ? 8 : 4)) + "u; ";
            if (mode == 4) {
                if (to_regs) return false;
                c = extra + "{ uint32_t p_ = m->a[" + RY + "]; ";
                for (unsigned r = 0; r < 16; ++r) if (list & (1u << r))
                    c += "p_ -= " + S + "u; " + wr_c(size) + "(m, p_, " + wr_cast(size) + "(" +
                         (r < 8 ? "m->a[" + std::to_string(7 - r) + "]" : "m->d[" + std::to_string(15 - r) + "]") + ")); ";
                c += "m->a[" + RY + "] = p_; }";
                return finish();
            }
            if (mode == 3 && !to_regs) return false;
            if (mode != 3) {
                if (!parse(at, mode, ry, 4, d) || !control(d)) return false;
                if (!to_regs && (d.mode == 7 && d.reg >= 2)) return false;
            }
            std::string pre;
            const std::string start = mode == 3 ? "m->a[" + RY + "]" : address(d, 4, pre);
            c = extra + "{ " + pre + "uint32_t p_ = " + start + "; ";
            for (unsigned r = 0; r < 16; ++r) if (list & (1u << r)) {
                const std::string regname = r < 8 ? "m->d[" + std::to_string(r) + "]" : "m->a[" + std::to_string(r - 8) + "]";
                if (to_regs) c += regname + " = m68k_sext(" + rd_c(size) + "(m, p_), " + S + "); p_ += " + S + "u; ";
                else c += std::string(wr_c(size)) + "(m, p_, " + wr_cast(size) + "(" + regname + ")); p_ += " + S + "u; ";
            }
            if (mode == 3) c += "m->a[" + RY + "] = p_; ";
            c += "}";
            return finish();
        }
        if ((op & 0xffc0u) == 0x40c0u) {
            if (!parse(at, mode, ry, 2, d) || !data_alterable(d)) return false;
            std::string pre, a;
            if (d.memory()) a = address(d, 2, pre);
            c = pre + store(d, 2, "m->sr", a);
            return finish();
        }
        if ((op & 0xffc0u) == 0x44c0u || (op & 0xffc0u) == 0x46c0u) {
            if (!parse(at, mode, ry, 2, s) || s.mode == 1) return false;
            std::string pre;
            const std::string v = load(s, 2, pre);
            c = pre + ((op & 0x0200u) ? "m68k_set_sr(m, (uint16_t)" + v + ");"
                                      : "m->sr = (uint16_t)((m->sr & 0xff00u) | (" + v + " & 0x1fu));");
            return finish();
        }
        if ((op & 0xffc0u) == 0x4800u) {                     /* NBCD */
            if (!parse(at, mode, ry, 1, d) || !data_alterable(d)) return false;
            std::string pre, a;
            const std::string v = load(d, 1, pre, &a);
            c = pre + store(d, 1, "m68k_sbcd(m, 0, (uint8_t)" + v + ")", a);
            return finish();
        }
        if ((op & 0xffc0u) == 0x4ac0u) {
            if (!parse(at, mode, ry, 1, d) || !data_alterable(d)) return false;
            std::string pre, a;
            const std::string v = load(d, 1, pre, &a);
            c = pre + "m68k_logic(m, " + v + ", 1); " + store(d, 1, v + " | 0x80u", a);
            return finish();
        }
        const unsigned k = (op >> 8) & 15u;
        unsigned size = (op >> 6) & 3u;
        if (size == 3 || (k != 0 && k != 2 && k != 4 && k != 6 && k != 10)) return false;
        size = 1u << size;
        if (!parse(at, mode, ry, size, d)) return false;
        if (k == 10 ? (d.mode == 1 && size == 1) : !data_alterable(d)) return false;
        std::string pre, a;
        const std::string v = load(d, size, pre, &a), S = std::to_string(size);
        switch (k) {
        case 0: c = pre + "{ const uint32_t r_ = m68k_subx(m, 0, " + v + ", " + S + "); " + store(d, size, "r_", a) + "}"; break;
        case 2: c = pre + store(d, size, "0u", a) + "m68k_logic(m, 0, " + S + ");"; break;
        case 4: c = pre + "{ const uint32_t r_ = m68k_sub(m, 0, " + v + ", " + S + "); " + store(d, size, "r_", a) + "}"; break;
        case 6: c = pre + "{ const uint32_t r_ = ~" + v + "; " + store(d, size, "r_", a) + "m68k_logic(m, r_, " + S + "); }"; break;
        default: c = pre + "m68k_logic(m, " + v + ", " + S + ");"; break;
        }
        return finish();
    }
    case 8: case 9: case 11: case 12: case 13: {
        const unsigned opmode = (op >> 6) & 7u;
        if ((top == 9 || top == 11 || top == 13) && (opmode == 3 || opmode == 7)) {
            const unsigned size = opmode == 3 ? 2 : 4;
            if (!parse(at, mode, ry, size, s)) return false;
            std::string pre;
            const std::string v = "m68k_sext(" + load(s, size, pre) + ", " + std::to_string(size) + ")";
            c = pre + (top == 9 ? "m->a[" + R + "] -= " + v + ";" : top == 13 ? "m->a[" + R + "] += " + v + ";"
                                                                    : "m68k_cmp(m, m->a[" + R + "], " + v + ", 4);");
            return finish();
        }
        if ((top == 8 || top == 12) && (opmode == 3 || opmode == 7)) {
            if (!parse(at, mode, ry, 2, s) || s.mode == 1) return false;
            std::string pre;
            const std::string v = "(uint16_t)" + load(s, 2, pre);
            if (top == 12) c = pre + (opmode == 3 ? "m68k_mulu" : "m68k_muls") + std::string("(m, ") + R + ", " + v +
                  "); fc_ = st_ = m->frame_cycles;";
            else c = pre + "if (!" + (opmode == 3 ? "m68k_divu" : "m68k_divs") + "(m, " + R + ", " + v + ", " + hx(at) +
                  ")) { fc_ = st_ = m->frame_cycles; goto dyn; } fc_ = st_ = m->frame_cycles;";
            return finish();
        }
        if ((top == 8 || top == 12) && opmode == 4 && mode <= 1) {   /* SBCD/ABCD */
            const std::string f = top == 8 ? "m68k_sbcd" : "m68k_abcd";
            if (!mode) c = "m68k_setd(m, " + R + ", " + f + "(m, (uint8_t)m->d[" + R + "], (uint8_t)m->d[" + RY + "]), 1);";
            else c = "{ m->a[" + RY + "] -= " + (ry == 7 ? "2u" : "1u") + "; const uint8_t s_ = m68k_rd8(m, m->a[" + RY + "]); m->a[" + R +
                     "] -= " + (reg == 7 ? "2u" : "1u") + "; const uint8_t d_ = m68k_rd8(m, m->a[" + R + "]); m68k_wr8(m, m->a[" + R + "], " + f +
                     "(m, d_, s_)); }";
            return finish();
        }
        if (top == 12 && (op & 0x0130u) == 0x0100u && (opmode == 5 || opmode == 6)) {
            const std::string x = opmode == 5 && mode == 1 ? "m->a[" + R + "]" : "m->d[" + R + "]";
            const std::string y = mode == 1 ? "m->a[" + RY + "]" : "m->d[" + RY + "]";
            c = "{ const uint32_t t_ = " + x + "; " + x + " = " + y + "; " + y + " = t_; }";
            return finish();
        }
        if ((top == 9 || top == 13) && opmode >= 4 && opmode <= 6 && mode <= 1) {
            const unsigned size = 1u << (opmode - 4);
            const std::string S = std::to_string(size), f = top == 9 ? "m68k_subx" : "m68k_addx";
            if (!mode) c = "m68k_setd(m, " + R + ", " + f + "(m, m->d[" + R + "], m->d[" + RY + "], " + S + "), " + S + ");";
            else {
                const std::string sy = std::to_string(size == 1 && ry == 7 ? 2 : size), sx = std::to_string(size == 1 && reg == 7 ? 2 : size);
                c = "{ m->a[" + RY + "] -= " + sy + "u; const uint32_t s_ = " + rd_c(size) + "(m, m->a[" + RY + "]); m->a[" + R +
                    "] -= " + sx + "u; const uint32_t d_ = " + rd_c(size) + "(m, m->a[" + R + "]); " + wr_c(size) + "(m, m->a[" + R +
                    "], " + wr_cast(size) + "(" + f + "(m, d_, s_, " + S + "))); }";
            }
            return finish();
        }
        if (top == 11 && opmode >= 4 && opmode <= 6 && mode == 1) {
            const unsigned size = 1u << (opmode - 4);
            const std::string sy = std::to_string(size == 1 && ry == 7 ? 2 : size), sx = std::to_string(size == 1 && reg == 7 ? 2 : size);
            c = "{ const uint32_t s_ = " + std::string(rd_c(size)) + "(m, m->a[" + RY + "]); m->a[" + RY + "] += " + sy +
                "u; const uint32_t d_ = " + rd_c(size) + "(m, m->a[" + R + "]); m->a[" + R + "] += " + sx +
                "u; m68k_cmp(m, d_, s_, " + std::to_string(size) + "); }";
            return finish();
        }
        if (top == 11 && opmode >= 4 && opmode <= 6) {
            const unsigned size = 1u << (opmode - 4);
            if (!parse(at, mode, ry, size, d) || !data_alterable(d)) return false;
            std::string pre, a;
            const std::string v = load(d, size, pre, &a);
            c = pre + "{ const uint32_t r_ = " + v + " ^ m->d[" + R + "]; " + store(d, size, "r_", a) + "m68k_logic(m, r_, " +
                std::to_string(size) + "); }";
            return finish();
        }
        if (opmode == 3 || opmode == 7) return false;
        const unsigned size = 1u << (opmode & 3u);
        const std::string S = std::to_string(size);
        if (top == 11) {
            if (!parse(at, mode, ry, size, s) || (size == 1 && mode == 1)) return false;
            std::string pre;
            const std::string v = load(s, size, pre);
            c = pre + "m68k_cmp(m, m->d[" + R + "], " + v + ", " + S + ");";
            return finish();
        }
        auto op_c = [&](const std::string &x, const std::string &y) {
            if (top == 8) return "{ const uint32_t r_ = " + x + " | " + y + "; m68k_logic(m, r_, " + S + "); ";
            if (top == 12) return "{ const uint32_t r_ = " + x + " & " + y + "; m68k_logic(m, r_, " + S + "); ";
            return "{ const uint32_t r_ = " + std::string(top == 9 ? "m68k_sub" : "m68k_add") + "(m, " + x + ", " + y + ", " + S + "); ";
        };
        if (opmode <= 2) {
            if (!parse(at, mode, ry, size, s) || (mode == 1 && (size == 1 || top == 8 || top == 12))) return false;
            std::string pre;
            const std::string v = load(s, size, pre);
            c = pre + op_c("m->d[" + R + "]", v) + "m68k_setd(m, " + R + ", r_, " + S + "); }";
        } else {
            if (!parse(at, mode, ry, size, d) || !memory_alterable(d)) return false;
            std::string pre, a;
            const std::string v = load(d, size, pre, &a);
            c = pre + op_c(v, "m->d[" + R + "]") + store(d, size, "r_", a) + "}";
        }
        return finish();
    }
    case 14: {
        if (((op >> 6) & 3u) == 3u) {
            if (op & 0x0800u) return false;
            if (!parse(at, mode, ry, 2, d) || !memory_alterable(d)) return false;
            std::string pre, a;
            const std::string v = load(d, 2, pre, &a);
            c = pre + store(d, 2, "m68k_shift(m, " + std::to_string((op >> 9) & 3u) + ", " + ((op & 0x0100u) ? "1" : "0") +
                                  ", " + v + ", 1, 2)", a);
            return finish();
        }
        const unsigned size = 1u << ((op >> 6) & 3u);
        const std::string S = std::to_string(size), type = std::to_string((op >> 3) & 3u), left = (op & 0x0100u) ? "1" : "0";
        if (op & 0x0020u)
            c = "{ const unsigned n_ = m->d[" + R + "] & 63u; fc_ += 2u * n_; m68k_setd(m, " + RY + ", m68k_shift(m, " + type +
                ", " + left + ", m->d[" + RY + "], n_, " + S + "), " + S + "); }";
        else
            c = "m68k_setd(m, " + RY + ", m68k_shift(m, " + type + ", " + left + ", m->d[" + RY + "], " + std::to_string(reg ? reg : 8) +
                ", " + S + "), " + S + ");";
        return finish();
    }
    default:
        return false;
    }
}

void Emitter::select(const std::set<uint32_t> &seeds) {
    std::deque<uint32_t> work(seeds.begin(), seeds.end());
    std::set<uint32_t> seen;
    while (!work.empty()) {
        const uint32_t at = work.front();
        work.pop_front();
        if (!seen.insert(at).second) continue;
        Ins in;
        if (!decode(at, in, nullptr)) continue;
        ins_[at] = in;
        if (in.falls) work.push_back(in.next);
        if (in.has_target) work.push_back(in.target);
    }
}

void Emitter::plan() {
    /* regions: runs of neighbouring instructions; every instruction is an
     * entry, since the slice may end after any of them */
    const size_t cap = 256;
    for (auto &[a, in] : ins_) {
        const bool joins = !regions_.empty() && regions_.back().size() < cap && ins_.at(regions_.back().back()).next == a;
        if (!joins) regions_.emplace_back();
        in.region = int(regions_.size() - 1);
        in.local = unsigned(regions_.back().size());
        regions_.back().push_back(a);
    }
    unsigned global = 0;
    for (auto &[a, in] : ins_) in.global = global++;
}

/* What can look at the clock or move it: memory (VDP status, HV counter, the Z80 sync behind a bus read), and the
 * helpers that spend by themselves (mul, div, exception) or change the slice (SR).  The region commits its cycles
 * around them. */
enum class Reach { none, memory, clock };
constexpr std::pair<const char *, const char *> memory_calls[] = {   /* and their form that commits by itself (m68k_native.h) */
    {"m68k_rd8(m, ", "RD8("}, {"m68k_rd16(m, ", "RD16("}, {"m68k_rd32(m, ", "RD32("}, {"m68k_wr8(m, ", "WR8("},
    {"m68k_wr16(m, ", "WR16("}, {"m68k_wr32(m, ", "WR32("}, {"m68k_push16(m, ", "PUSH16("}, {"m68k_push32(m, ", "PUSH32("},
    {"m68k_pop16(m", "POP16("}, {"m68k_pop32(m", "POP32("}};
Reach reach(const std::string &body) {
    for (const char *h : {"m68k_exception(", "m68k_mulu(", "m68k_muls(", "m68k_divu(", "m68k_divs(", "m68k_set_sr("})
        if (body.find(h) != std::string::npos) return Reach::clock;
    for (const auto &call : memory_calls) if (body.find(call.first) != std::string::npos) return Reach::memory;
    return Reach::none;
}
std::string lazy_memory(std::string body) {
    for (const auto &[call, lazy] : memory_calls)
        for (size_t at = 0; (at = body.find(call, at)) != std::string::npos;) body.replace(at, std::strlen(call), lazy);
    return body;
}

/* The cycles of an instruction before its conditional part: its own, its fetches on a bus with wait states, and what
 * m68k_execute corrects there. */
unsigned fixed_cycles(const Ins &in, unsigned wait) {
    int time = int(m68k_cycles(in.op));
    if (!wait) return unsigned(time);
    time += int(wait * ((in.next - in.addr) / 2));
    if ((in.op & 0xfe00u) == 0x6000u && (in.op & 255u)) time += int(wait);   /* BRA.b/BSR.b: the prefetched word is dropped */
    if (in.op == 0x4e75u) time -= 4;
    if (in.op == 0x4e73u || in.op == 0x4e77u) time += int(wait);
    if ((in.op & 0xff80u) == 0x4e80u) {
        if (((in.op >> 3) & 7u) == 2u) time += int(wait);
        else if (!(in.op & 0x0040u)) time -= 2;
    }
    return unsigned(time);
}

/* One region as the body of `int|void name(M68kMachine *m, unsigned entry)`, for every machine (see Form). */
void Emitter::region(std::ostream &o, size_t r, const Form &form, EmitStats &stats) {
    const auto &addrs = regions_[r];
    const auto leave = [](uint32_t to) { return "{ pc_ = " + hx(to) + "; goto out; }"; };
    const auto go = [&](uint32_t to) -> std::string {
        const auto p = ins_.find(to);
        if (p == ins_.end()) return leave(to);
        if (p->second.region == int(r)) return "goto " + lbl(to) + ";";
        if (!form.hint) return leave(to);
        return "{ pc_ = " + hx(to) + "; " + form.hint + " = " + std::to_string(p->second.global) + "; goto out; }";
    };
    const auto jump = [&](uint32_t to) { return "if (M68K_OVER) " + leave(to) + " " + go(to); };
    /* the interpreter's wait loop detection sees every short backward branch once (m68k_wait.h) */
    const auto branch = [&](const Ins &in) {
        std::string s;
        if (form.wait_loops && in.target <= in.addr && in.addr - in.target < 48u)
            s = "if (m->wait.rejected[" + std::to_string((in.addr >> 1) & 15u) + "] != " + hx(in.addr) + ") { m->branch_at = " + hx(in.addr) +
                "; pc_ = " + hx(in.target) + "; goto out; } ";
        return s + jump(in.target);
    };
    const char *const done = form.guard ? "return 1;" : "return;";
    if (form.guard) o << "    const uint8_t *const code = m->win_rom;\n";
    o << "    uint32_t pc_;\n    uint32_t fc_ = m->frame_cycles, st_ = fc_;\n"
      << "    uint32_t lim_ = m->slice_limit;\n    switch (entry) {\n";
    for (uint32_t a : addrs) o << "    case " << ins_.at(a).local << ": goto " << lbl(a) << ";\n";
    o << "    default: __builtin_unreachable();\n    }\n";
    for (size_t i = 0; i < addrs.size(); ++i) {
        const Ins in = ins_.at(addrs[i]);
        Ins again;
        std::string body;
        decode(in.addr, again, &body);
        const unsigned top = in.op >> 12, cc = (in.op >> 8) & 15u;
        const bool movem = (in.op & 0xfb80u) == 0x4880u && ((in.op >> 3) & 7u) >= 2u;
        const Reach reached = reach(body);
        const bool flushes = reached == Reach::clock || (reached == Reach::memory && !form.lazy);
        if (form.lazy) {
            body = lazy_memory(body);
            /* its accesses happen before the time of its registers is spent */
            if (movem) { const size_t end = body.find("; ") + 2; body = body.substr(end) + " " + body.substr(0, end); }
        }
        o << lbl(in.addr) << ": /* " << hx(in.op) << " */\n";
        if (form.guard) {
            o << "    if (memcmp(code + " << hx(in.addr) << ", \"";
            for (uint32_t k = in.addr; k < in.next; ++k) { char b[8]; std::snprintf(b, sizeof b, "\\%03o", rom_[k]); o << b; }
            o << "\", " << in.next - in.addr << ")) { pc_ = " << hx(in.addr) << "; goto stale; }\n";
        }
        /* MOVEM's per-register time is folded into its code */
        o << "    fc_ += " << fixed_cycles(in, form.wait) << "u;";
        if (flushes) o << " M68K_FLUSH();";
        if (top == 6) {
            if (cc == 1 && form.lazy) o << " PUSH32(" << hx(in.next) << ");";
            else if (cc == 1) o << " M68K_FLUSH(); m68k_push32(m, " << hx(in.next) << "); M68K_FLUSH();";
            if (cc <= 1) { o << " " << branch(in) << "\n"; continue; }
            o << " if (m68k_cc(m, " << cc << ")) { fc_ += (unsigned)" << m68k_branch_taken(in.op) + int((in.op & 255u) ? form.wait : 0)
              << "; " << branch(in) << " }\n";
        } else if (top == 5 && (in.op & 0x00f8u) == 0x00c8u) {
            const unsigned dn = in.op & 7u;
            o << " if (!m68k_cc(m, " << cc << ")) { const uint16_t v_ = (uint16_t)(m->d[" << dn << "] - 1u); m68k_setd(m, " << dn
              << ", v_, 2); if (v_ != 0xffffu) { fc_ += M68K_DBCC_LOOP; " << jump(in.target) << " } fc_ += M68K_DBCC_EXPIRED; }\n";
        } else if (in.has_target) {                  /* JMP/JSR to a constant */
            o << " " << body << (flushes ? " M68K_FLUSH();" : "") << " " << jump(in.target) << "\n";
            continue;
        } else {
            o << " " << body << "\n";
            if (flushes) o << "    M68K_FLUSH();\n";
            if (!in.falls) continue;
        }
        o << "    if (M68K_OVER) " << leave(in.next) << "\n";
        if (const unsigned len = form.idle ? m68k_idle_loop(rom_.data(), uint32_t(rom_.size()), form.ram, in.addr) : 0) {
            const uint16_t bop = w16(in.addr + len);
            o << "    if (m68k_cc(m, " << ((bop >> 8) & 15u) << ")) { M68K_FLUSH(); m68k_idle(m, " << m68k_cycles(in.op) << "u, 10u, "
              << hx(in.addr) << ", " << hx(in.addr + len) << "); " << done << " }\n";
            ++stats.idle_loops;
        }
        if (i + 1 == addrs.size()) o << "    " << go(in.next) << "\n";
    }
    o << "out:\n    M68K_FLUSH(); m->pc = pc_; " << done << "\ndyn:\n    M68K_FLUSH(); " << done << "\n";
    if (form.guard) o << "stale:\n    M68K_FLUSH(); m->pc = pc_; return 0;\n";
    o << "}\n";
}

std::string Emitter::run(const std::set<uint32_t> &seeds, EmitStats &stats) {
    Form form;
    form.hint = "md_gen_next";
    form.idle = form.lazy = true;
    form.ram = 0xff0000u;
    select(seeds);
    plan();
    std::ostringstream o;
    o << "/* Generated by m0recomp --system megadrive --target pc. Do not edit. */\n"
         "#include \"md_m68k.h\"\n"
         "#include \"m68k_native.h\"\n"
         "#pragma GCC diagnostic ignored \"-Wunused-label\"\n"
         "#pragma GCC diagnostic ignored \"-Wunused-variable\"\n\n"
         "static int md_gen_next = -1;   /* the entry a region left for the dispatcher */\n";
    for (size_t r = 0; r < regions_.size(); ++r)
        o << "static void r_" << r << "(M68kMachine *m, unsigned entry) __attribute__((noinline));\n";
    for (size_t r = 0; r < regions_.size(); ++r) {
        o << "\nstatic void r_" << r << "(M68kMachine *m, unsigned entry) {\n";
        region(o, r, form, stats);
    }
    std::vector<const Ins *> entries;
    for (const auto &[a, in] : ins_) entries.push_back(&in);
    stats.compiled = ins_.size();
    stats.regions = regions_.size();
    stats.entries = entries.size();
    const size_t count = std::max<size_t>(entries.size(), 1);
    o << "\ntypedef void (*md_region_fn)(M68kMachine *, unsigned);\nstatic const md_region_fn region_fn["
      << std::max<size_t>(regions_.size(), 1) << "] = {";
    for (size_t r = 0; r < regions_.size(); ++r) o << (r % 8 ? " " : "\n    ") << "r_" << r << ",";
    if (regions_.empty()) o << "0";
    o << "\n};\nstatic const uint32_t entry_pc[" << count << "] = {";
    for (size_t i = 0; i < entries.size(); ++i) o << (i % 8 ? " " : "\n    ") << hx(entries[i]->addr) << ",";
    if (entries.empty()) o << "0xffffffffu";
    o << "\n};\nstatic const uint16_t entry_region[" << count << "] = {";
    for (size_t i = 0; i < entries.size(); ++i) o << (i % 16 ? " " : "\n    ") << entries[i]->region << ",";
    if (entries.empty()) o << "0";
    o << "\n};\nstatic const uint16_t entry_local[" << count << "] = {";
    for (size_t i = 0; i < entries.size(); ++i) o << (i % 16 ? " " : "\n    ") << entries[i]->local << ",";
    if (entries.empty()) o << "0";
    unsigned bits = 4;
    while ((size_t(1) << bits) < entries.size() * 2) ++bits;
    const size_t slots = size_t(1) << bits;
    std::vector<uint32_t> slot(slots, 0xffffffffu);
    for (size_t i = 0; i < entries.size(); ++i) {
        size_t h = uint32_t(entries[i]->addr * 0x9E3779B1u) >> (32 - bits);
        while (slot[h] != 0xffffffffu) h = (h + 1) & (slots - 1);
        slot[h] = uint32_t(i);
    }
    o << "\n};\nstatic const uint32_t entry_slot[" << slots << "] = {";
    for (size_t i = 0; i < slots; ++i) o << (i % 8 ? " " : "\n    ") << hx(slot[i]) << ",";
    o << "\n};\n\n"
         "static int lookup(uint32_t pc) {\n"
         "    const int hint = md_gen_next;\n"
         "    if (hint >= 0 && entry_pc[hint] == pc) return hint;\n"
         "    unsigned h = (pc * 0x9E3779B1u) >> " << (32 - bits) << ";\n"
         "    for (;;) {\n"
         "        const uint32_t i = entry_slot[h];\n"
         "        if (i == 0xffffffffu) return -1;\n"
         "        if (entry_pc[i] == pc) return (int)i;\n"
         "        h = (h + 1u) & " << (slots - 1) << "u;\n"
         "    }\n}\n\n"
         "/* One region from m->pc, or one interpreted instruction when there is none. */\n"
         "void m68k_step_native(M68kMachine *m) {\n"
         "    const int e = lookup(m->pc);\n"
         "    md_gen_next = -1;\n"
         "    if (e < 0) { m68k_step_interp(m); return; }\n"
         "    ++m->native_hits;\n"
         "    region_fn[entry_region[e]](m, entry_local[e]);\n"
         "}\n";
    return o.str();
}

std::string Emitter::bus(const std::set<uint32_t> &starts, EmitStats &stats, std::vector<std::string> &chunks) {
    std::ostringstream out;
    const char *header = "#include \"neogeo_native.h\"\n";
    out << header;
    /* An entry and the addresses it may continue at without leaving its page
     * function (a chain): the next instruction and a static target. */
    struct Entry { uint32_t pc; unsigned op; std::string body; std::vector<uint32_t> next; uint32_t back; };
    std::map<unsigned, std::vector<Entry>> pages;
    for (uint32_t pc : starts) {
        Ins in;
        std::string body;
        tmp_ = 0;
        if (!decode(pc, in, &body) || in.next <= pc ||
            (pc >> 17) != ((in.next - 1) >> 17) ||
            (pc < 0x80 && in.next > 0x80)) continue;
        const unsigned op = in.op, top = op >> 12, cc = (op >> 8) & 15u;
        // MOVEM needs the external bus interpreter's per-register ordering.
        if ((op & 0xfb80u) == 0x4880u && ((op >> 3) & 7u) >= 2u) continue;
        std::ostringstream entry;
        entry << "    ng_native_begin(m, " << hx(op) << ", m68k_cycles(" << hx(op) << "), " << in.next - pc - 2
              << ", " << hx(in.next) << ");\n"
              << "    uint32_t fc_ = m->frame_cycles;\n";
        // MUL/DIV helpers can spend cycles themselves and use the shared
        // emitter's cycle shadow synchronization.
        if (body.find("st_") != std::string::npos) {
            for (std::string::size_type at; (at = body.find("fc_ = st_ = ")) != std::string::npos;)
                body.erase(at + 6, 6);
        }
        if (top == 6) {
            if (cc == 1) entry << "    m68k_push32(m, m->pc);\n";
            if (cc < 2) entry << "    m->pc = " << hx(in.target) << ";\n";
            else entry << "    if (m68k_cc(m, " << cc << ")) { fc_ += (unsigned)"
                       << m68k_branch_taken(in.op) << "; m->pc = " << hx(in.target) << "; }\n";
        } else if (top == 5 && (op & 0xf8u) == 0xc8u) {
            entry << "    if (!m68k_cc(m, " << cc << ")) {\n"
                  << "        const uint16_t v = (uint16_t)(m->d[" << (op & 7u) << "] - 1u);\n"
                  << "        m68k_setd(m, " << (op & 7u) << ", v, 2);\n"
                  << "        if (v == 0xffffu) fc_ += M68K_DBCC_EXPIRED;\n"
                  << "        else { fc_ += M68K_DBCC_LOOP; m->pc = " << hx(in.target) << "; }\n"
                  << "    }\n";
        } else {
            // Dynamic exits already update m->pc. Finish only the current entry.
            for (std::string::size_type at; (at = body.find("goto dyn;")) != std::string::npos;)
                body.replace(at, 9, "{ M68K_FLUSH(); return 1; }");
            entry << "    " << body << "\n";
            if (in.has_target) entry << "    m->pc = " << hx(in.target) << ";\n";
        }
        entry << "    M68K_FLUSH();\n";
        Entry e{pc, op, entry.str(), {}, 0};
        const bool dbcc = top == 5 && (op & 0xf8u) == 0xc8u;
        const bool jumps = top == 6 || dbcc || in.has_target;
        /* A short backward branch hands back to the runtime: it watches
         * those for wait loops (m68k_wait.h). */
        const bool back = top == 6 && in.target <= pc && pc - in.target < 48u;
        if (back) e.back = in.target;
        if (op != 0x4e72u) {                       /* STOP never chains */
            if (!(top == 6 && cc < 2)) e.next.push_back(in.next);
            if (jumps && !back) e.next.push_back(in.target);
        }
        pages[pc >> 11].push_back(std::move(e));
        ++stats.compiled;
    }
    std::ostringstream chunk;
    unsigned pages_in_chunk = 0;
    for (const auto &[page, entries] : pages) {
        if (!pages_in_chunk)
            chunk << header << "#define M68K_FLUSH() ((void)(fc_ != m->frame_cycles && (m68k_spend(m, fc_ - m->frame_cycles), 1)))\n";
        out << "int ng_page_" << page << "(M68kMachine *, uint32_t, uint16_t);\n";
        chunk << "int ng_page_" << page << "(M68kMachine *m, uint32_t pc, uint16_t op) {\n"
              << "    switch (pc) {\n";
        std::set<uint32_t> here, labels;
        for (const auto &e : entries) here.insert(e.pc);
        /* $00-$7f is the vector window, mapped apart from what follows it. */
        const auto chains = [&](const Entry &e, uint32_t to) {
            return here.count(to) && (e.pc < 0x80) == (to < 0x80);
        };
        for (const auto &e : entries)
            for (uint32_t to : e.next)
                if (chains(e, to)) labels.insert(to);
        for (const auto &e : entries) {
            chunk << "case " << hx(e.pc) << ":\n    if (op != " << hx(e.op) << ") return 0;\n";
            if (labels.count(e.pc)) chunk << "at_" << hx(e.pc) << ":\n";
            chunk << "{\n" << e.body;
            if (e.back) chunk << "    if (m->pc == " << hx(e.back) << ") m->branch_at = " << hx(e.pc) << ";\n";
            for (uint32_t to : e.next)
                if (chains(e, to)) chunk << "    if (ng_chain(m, " << hx(to) << ")) goto at_" << hx(to) << ";\n";
            chunk << "    return 1;\n}\n";
        }
        chunk << "    default: return 0;\n    }\n}\n";
        if (++pages_in_chunk == 16) {
            chunks.push_back(chunk.str());
            chunk.str({});
            pages_in_chunk = 0;
        }
    }
    if (pages_in_chunk) chunks.push_back(chunk.str());
    out << "int ng_native_main(M68kMachine *m, uint32_t pc, uint16_t op) {\n"
        << "    if (!ng_native_main_mapped(m, pc)) return 0;\n"
        << "    switch (pc >> 11) {\n";
    for (const auto &[page, entries] : pages)
        out << "    case " << page << ": return ng_page_" << page << "(m, pc, op);\n";
    out << "    default: return 0;\n    }\n}\n";
    stats.regions = pages.size();
    return out.str();
}

std::string Emitter::ram(const RamProgram &program, unsigned wait, EmitStats &stats) {
    const std::string &name = program.name;
    if (!program.known.empty()) known_ = &program.known;
    /* What follows a return or a jump is most often the next function, or the case of a jump table: followed too.
     * A wrong guess costs nothing but its size, it is never entered. */
    std::set<uint32_t> seeds = program.seeds;
    for (size_t before = 0;;) {
        ins_.clear();
        select(seeds);
        if (ins_.size() == before) break;
        before = ins_.size();
        std::set<uint32_t> inside;
        for (const auto &[a, in] : ins_) for (uint32_t k = a + 2; k < in.next; k += 2) inside.insert(k);
        for (const auto &[a, in] : ins_) {
            Ins next;
            if (!in.falls && !ins_.count(in.next) && !inside.count(in.next) && decode(in.next, next, nullptr)) seeds.insert(in.next);
        }
    }
    plan();
    std::ostringstream o;
    Form form;
    form.wait = wait;
    form.guard = form.wait_loops = true;
    for (size_t r = 0; r < regions_.size(); ++r) {
        o << "\nstatic __attribute__((noinline)) int " << name << "_" << r << "(M68kMachine *m, unsigned entry) {\n";
        region(o, r, form, stats);
    }
    if (ins_.empty()) return {};
    stats.compiled += ins_.size();
    stats.regions += regions_.size();
    stats.entries += ins_.size();
    const uint32_t end = ins_.rbegin()->first + 2;
    o << "\nstatic int (*const " << name << "_regions[])(M68kMachine *, unsigned) = {";
    for (size_t r = 0; r < regions_.size(); ++r) o << (r % 8 ? " " : "\n    ") << name << "_" << r << ",";
    o << " 0 };\n/* by address / 2: words << 28 | 1 + (region << 8 | entry) */\nstatic const uint32_t " << name << "_entries[" << end / 2 + 1 << "] = {";
    for (uint32_t a = 0; a < end; a += 2) {
        const auto p = ins_.find(a);
        o << (a % 32 ? "" : "\n    ") << (p == ins_.end() ? 0u : (p->second.next - a) / 2 << 28 | (1u + (unsigned(p->second.region) << 8 | p->second.local))) << "u,";
    }
    o << "\n};\nstatic const uint8_t " << name << "_image[" << end + 16 << "] = {";
    for (uint32_t a = 0; a < end + 8 && a < rom_.size(); ++a) o << (a % 32 ? "" : "\n    ") << unsigned(rom_[a]) << ",";
    o << "\n};\nstatic inline uint32_t " << name << "_at(uint32_t pc) { return pc < " << hx(end) << " && !(pc & 1u) ? " << name << "_entries[pc >> 1] : 0u; }"
      << "\nstatic int " << name << "_holds(uint32_t pc, const uint8_t *code) {\n    const uint32_t words = " << name
      << "_at(pc) >> 28;\n    return words && !memcmp(code, " << name << "_image + pc, 2 * words);";
    o << "\n}\nstatic int " << name << "_run(M68kMachine *m) {\n    const uint32_t e = " << name << "_at(m->pc) & 0xfffffffu;\n    return e ? " << name << "_regions[(e - 1u) >> 8](m, (e - 1u) & 255u) : 0;\n}\n";
    return o.str();
}

} // namespace

std::string emit_m68k_ram(const RamProgram &program, unsigned read_wait, EmitStats &stats) {
    return Emitter(program.image, false).ram(program, read_wait, stats);
}

std::string emit_m68k(const std::vector<uint8_t> &rom, const std::set<uint32_t> &seeds, EmitStats &stats) {
    Emitter e(rom);
    return e.run(seeds, stats);
}

std::string emit_m68k_bus(const std::vector<uint8_t> &rom, const std::set<uint32_t> &starts,
                         EmitStats &stats, std::vector<std::string> &chunks) {
    return Emitter(rom, false).bus(starts, stats, chunks);
}

} // namespace m0boy::m68k
