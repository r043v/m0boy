/* 68000 -> C, for every machine with a 68000.
 *
 * The instruction heads the coverage names (seeds) are grouped by address
 * into regions, one C function each, with gotos inside and a switch on the
 * entry at the top (region()).  No branch or fall-through is followed here
 * to discover code: deepeel's coverage already lists every head.  What differs between machines is in Form: the program in
 * ROM behind a dispatcher (run(), the Mega Drive), in ROM behind a table by
 * address and over several files (banked(), the Neo Geo) or in RAM, each
 * instruction checking its words (ram(), the sound CPU of the Saturn).
 *
 * Except for proved calls in port mode, exits return to the dispatcher: a known target in another region can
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
/* Use the region's word accesses and sample the register only once. */
std::string low_first(const std::string &addr, const std::string &value) {
    return "{ const uint32_t data_ = " + value + "; m68k_wr16(m, " + addr +
           " + 2u, (uint16_t)data_); if (!m->fault) m68k_wr16(m, " + addr + ", (uint16_t)(data_ >> 16)); } ";
}
const char *wr_c(unsigned size) { return size == 1 ? "m68k_wr8" : size == 2 ? "m68k_wr16" : "m68k_wr32"; }
const char *wr_cast(unsigned size) { return size == 1 ? "(uint8_t)" : size == 2 ? "(uint16_t)" : ""; }
const char *port_bits(unsigned size) { return size == 1 ? "8" : size == 2 ? "16" : "32"; }
/* Mega Drive hardware window served by the bus readers and writers (VDP, Z80, I/O). */
bool md_port_addr(uint32_t a) {
    a &= 0xffffffu;
    return (a & 0xf00000u) == 0xa00000u || (a >= 0xc00000u && a < 0xc00020u);
}
/* Neo Geo hardware, palette, SRAM and bank windows: never direct RAM/ROM. */
bool ng_port_addr(uint32_t a) { return (a & 0xffffffu) >= 0x200000u; }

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
    bool md_wait = false;
    bool exact = false;           /* the machine wants the instruction count, the last opcode and when an instruction started
                                     (M68K_INSN_CLOCK), and may correct an opcode's time (M68K_ADJUST) */
    bool fixed_bits = false;      /* BCHG/BCLR/BSET Dn at a constant time (M68K_FIXED_BIT_TIME) */
    bool port = false;            /* true-port mode: direct C calls/returns, wait report */
    bool direct_calls = true;     /* Bounded C calls, including local subroutines. */
    const char *region_fn = "r_"; /* name prefix of a generated region function */
    const char *result() const { return port && direct_calls ? "int" : "void"; }
    std::string depth_param() const { return port && direct_calls ? ", unsigned depth_" : ""; }
    const char *depth_init() const { return port && direct_calls ? ", 0u" : ""; }
    const char *hint = nullptr;   /* variable that receives the entry a region leaves for, for the dispatcher */
};

class Emitter {
public:
    Emitter(const std::vector<uint8_t> &rom, bool fold_reads = true, bool port = false) : rom_(rom), fold_reads_(fold_reads), port_(port) {}
    /* `image` is the vector rom_ refers to: each bank is copied into its window in turn. */
    std::string banked(std::vector<uint8_t> &image, const std::set<uint32_t> &seeds, const std::vector<M68kBank> &banks,
                       uint32_t first, EmitStats &stats, std::vector<std::string> &chunks);
    std::string run(const std::set<uint32_t> &seeds, EmitStats &stats, const std::string &ram);
    std::string ram(const RamProgram &program, unsigned wait, EmitStats &stats);

private:
    const std::vector<bool> *known_ = nullptr;   /* ram(): the bytes the image really has */
    const std::vector<uint8_t> &rom_;
    const bool fold_reads_;
    const bool port_;
    bool md_io_ = false;                          /* Mega Drive: constant hardware access helpers */
    bool ng_io_ = false;                          /* Neo Geo: constant hardware access helpers */
    /* Banked cartridges: addresses from switched_ on are windows of 1 << window_shift_ bytes that may show another
     * bank than the translated one.  Code only counts on the window it is in: the dispatcher checked that one. */
    uint32_t switched_ = UINT32_MAX;
    unsigned window_shift_ = 31;
    bool same_view(uint32_t from, uint32_t to) const { return to < switched_ || (to >> window_shift_) == (from >> window_shift_); }
    uint32_t first_ = 0;                         /* no code below this address */
    std::map<uint32_t, Ins> ins_;
    std::vector<std::vector<uint32_t>> regions_;
    unsigned tmp_ = 0;

    uint32_t base_ = 0;
    bool in_rom(uint32_t at, uint32_t bytes) const {
        if (at < base_ || size_t(at - base_) + bytes > rom_.size()) return false;
        for (uint32_t i = 0; known_ && i < bytes; ++i) if (!(*known_)[at - base_ + i]) return false;
        return true;
    }
    uint16_t w16(uint32_t at) const { at -= base_; return uint16_t(rom_[at] << 8 | rom_[at + 1]); }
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
    if (fold_reads_ && e.constant_addr() && (size == 1 || !(e.value & 1u)) && (e.value & 0xffffffu) + size <= rom_.size() &&
        (e.value & 0xffffffu) + size <= switched_) {   /* a bank window shows what is selected, not the image */
        const uint32_t at = e.value & 0xffffffu;
        const uint32_t k = size == 1 ? rom_[at] : size == 2 ? w16(at) : w32(at);
        pre += "const uint32_t " + v + " = " + hx(k) + "; ";
        return v;
    }
    if (e.constant_addr() && ((md_io_ && md_port_addr(e.value)) || (ng_io_ && ng_port_addr(e.value)))) {
        pre += "const uint32_t " + v + " = " + std::string(ng_io_ ? "ng_gen_port_rd" : "md_gen_port_rd") +
               port_bits(size) + "(m, " + hx(e.value & 0xffffffu) + ", M68K_CLOCK); ";
        return v;
    }
    pre += "const uint32_t " + v + " = " + rd_c(size) + "(m, " + a + "); ";
    return v;
}

std::string Emitter::store(const Ea &e, unsigned size, const std::string &value, const std::string &addr) {
    if (e.mode == 0) return "m68k_setd(m, " + std::to_string(e.reg) + ", " + value + ", " + std::to_string(size) + "); ";
    if (e.mode == 1) return "m->a[" + std::to_string(e.reg) + "] = m68k_sext(" + value + ", " + std::to_string(size) + "); ";
    if (e.constant_addr() && ((md_io_ && md_port_addr(e.value)) || (ng_io_ && ng_port_addr(e.value))))
        return std::string(ng_io_ ? "ng_gen_port_wr" : "md_gen_port_wr") + port_bits(size) + "(m, " +
               hx(e.value & 0xffffffu) + ", " + wr_cast(size) + "(" + value + "), M68K_CLOCK); ";
    return std::string(wr_c(size)) + "(m, " + addr + ", " + wr_cast(size) + "(" + value + ")); ";
}

/* Decodes the instruction at pc; with `code`, also writes its C (without
 * the time and the budget check, which run() adds).  False: left to the
 * interpreter. */
bool Emitter::decode(uint32_t pc, Ins &in, std::string *code) {
    if ((pc & 1u) || pc < first_ || !in_rom(pc, 2)) return false;
    in = Ins{};
    in.addr = pc;
    const uint16_t op = in.op = w16(pc);
    if (!m68k_legal(op)) return false;   /* the interpreter raises the exception */
    const unsigned top = op >> 12, reg = (op >> 9) & 7u, mode = (op >> 3) & 7u, ry = op & 7u;
    const std::string R = std::to_string(reg), RY = std::to_string(ry);
    uint32_t at = pc + 2;
    std::string c;
    Ea s, d;
    uint32_t read_end = 0;       /* MOVE: where the source's words end; 0: every word decoded so far */
    auto finish = [&](void) { in.next = at; if (code) *code = c; return true; };
    auto alterable = [&](const Ea &e) { return !(e.mode == 7 && e.reg >= 2); };
    auto data_alterable = [&](const Ea &e) { return e.mode != 1 && alterable(e); };
    auto memory_alterable = [&](const Ea &e) { return e.mode >= 2 && alterable(e); };
    auto control = [&](const Ea &e) { return m68k_control(e.mode, e.reg) >= 0; };
    auto transfer_guard = [&](const std::string &addr, unsigned size, unsigned phase, const std::string &value = "0") {
        if (size == 1) return std::string{};
        return "if (" + addr + " & 1u) { M68K_FLUSH(); m68k_transfer_error(m, " + hx(op) + ", " + hx(pc) +
               ", " + addr + ", " + std::to_string(size) + ", " + std::to_string(phase) + ", " + value + "); goto dyn; } ";
    };
    auto operand_guard = [&](const std::string &a, unsigned size) {
        /* UNREAD@n: the fixed time holds the wait of every word of the instruction, a fault here has read n of them */
        return "if (" + a + " & 1u) { fc_ += " + std::to_string(m68k_operand_fault_extra(op, size)) +
               "; fc_ -= UNREAD@" + std::to_string(((read_end ? read_end : at) - pc) / 2u) + "@; M68K_FLUSH(); m68k_operand_error(m, " + hx(op) + ", " + hx(pc) + ", " + a + ", " + std::to_string(size) + "); goto dyn; } ";
    };
    auto checked_load = [&](const Ea &e, unsigned size, std::string &pre, std::string &a) {
        std::string v;
        if (size != 1 && e.mode >= 2 && !(e.mode == 7 && e.reg == 4) &&
            (!e.constant_addr() || (e.value & 1u))) {
            a = address(e, size, pre);
            pre += operand_guard(a, size);
            v = fresh("v");
            pre += "const uint32_t " + v + " = " + rd_c(size) + "(m, " + a + "); ";
        } else v = load(e, size, pre, &a);
        return v;
    };
    auto rmw_store = [&](const Ea &dst, unsigned bytes, const std::string &addr) {
        return bytes == 4 && dst.memory() ? low_first(addr, "r_") : store(dst, bytes, "r_", addr);
    };
    switch (top) {
    case 1: case 2: case 3: {
        const unsigned size = top == 1 ? 1 : top == 2 ? 4 : 2, dmode = (op >> 6) & 7u;
        if (!parse(at, mode, ry, size, s) || (size == 1 && mode == 1)) return false;
        read_end = at;
        if (!parse(at, dmode, reg, size, d) || !alterable(d) || (size == 1 && dmode == 1)) return false;
        std::string pre, src;
        std::string v = checked_load(s, size, pre, src);
        if (mode == 1 && ry == reg && (dmode == 3 || dmode == 4)) {   /* MOVE An,-(An): the register before the step */
            const std::string before = fresh("v");
            pre += "const uint32_t " + before + " = " + v + "; ";
            v = before;
        }
        if (dmode == 1) c = pre + "m->a[" + R + "] = m68k_sext(" + v + ", " + std::to_string(size) + ");";
        else {
            std::string a;
            if (d.memory()) a = address(d, size, pre);
            const std::string write = size == 4 && dmode == 4 ? low_first(a, "r_") : store(d, size, "r_", a);
            const std::string guard = d.memory() && (!d.constant_addr() || (d.value & 1u))
                ? transfer_guard(a, size, at - pc, "r_") : "";
            c = pre + "{ const uint32_t r_ = " + v + "; " + guard + write + "m68k_logic(m, r_, " +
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
        in.target = pc + 2 + uint32_t(disp);
        in.has_target = true;
        if (cc == 0) in.falls = false;
        if (code) *code = "";
        in.next = at;
        return true;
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
                return true;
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
            const std::string v = checked_load(d, size, pre, a);
            c = pre + "{ const uint32_t r_ = " + (sub ? "m68k_sub" : "m68k_add") + "(m, " + v + ", " + std::to_string(q) +
                "u, " + std::to_string(size) + "); " + rmw_store(d, size, a) + "}";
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
        const std::string v = checked_load(d, size, pre, a);
        const std::string S = std::to_string(size), I = hx(imm);
        switch (k) {
        case 0: c = pre + "{ const uint32_t r_ = " + v + " | " + I + "; " + rmw_store(d, size, a) + "m68k_logic(m, r_, " + S + "); }"; break;
        case 1: c = pre + "{ const uint32_t r_ = " + v + " & " + I + "; " + rmw_store(d, size, a) + "m68k_logic(m, r_, " + S + "); }"; break;
        case 2: c = pre + "{ const uint32_t r_ = m68k_sub(m, " + v + ", " + I + ", " + S + "); " + rmw_store(d, size, a) + "}"; break;
        case 3: c = pre + "{ const uint32_t r_ = m68k_add(m, " + v + ", " + I + ", " + S + "); " + rmw_store(d, size, a) + "}"; break;
        case 5: c = pre + "{ const uint32_t r_ = " + v + " ^ " + I + "; " + rmw_store(d, size, a) + "m68k_logic(m, r_, " + S + "); }"; break;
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
            c = "{ const uint16_t s_ = m68k_pop16(m); m->pc = m68k_pop32(m); m68k_set_sr(m, s_); "
                "if (m->pc & 1u) { fc_ += 50u; M68K_FLUSH(); "
                "m68k_branch_error(m, " + hx(op) + ", " + hx(pc + 2u) + ", m->pc); } } goto dyn;";
            in.falls = false; return finish();
        case 0x4e75:
            c = "m->pc = m68k_pop32(m); if (m->pc & 1u) { fc_ += 50u; M68K_FLUSH(); "
                "m68k_branch_error(m, " + hx(op) + ", " + hx(pc + 2u) + ", m->pc); goto dyn; }";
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
            c = "{ const uint16_t c_ = m68k_pop16(m); m->sr = (uint16_t)((m->sr & 0xff00u) | (c_ & 0x1fu)); "
                "m->pc = m68k_pop32(m); if (m->pc & 1u) { fc_ += 50u; M68K_FLUSH(); "
                "m68k_branch_error(m, " + hx(op) + ", " + hx(pc + 2u) + ", m->pc); } } goto dyn;";
            in.falls = false; return finish();
        }
        if ((op & 0xfff8u) == 0x4e50u) {
            if (!in_rom(at, 2)) return false;
            c = "m68k_push32(m, m->a[" + RY + "]); m->a[" + RY + "] = m->a[7]; m->a[7] += " +
                hx(uint32_t(int32_t(int16_t(w16(at))))) + ";";
            at += 2; return finish();
        }
        if ((op & 0xfff8u) == 0x4e58u) {
            c = transfer_guard("m->a[" + RY + "]", 4, 0) +
                "m->a[7] = m->a[" + RY + "]; m->a[" + RY + "] = m68k_pop32(m);";
            return finish();
        }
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
                in.falls = call && !(in.target & 1u);
                in.next = at;
                if (code) *code = in.falls ? "m68k_push32(m, " + hx(at) + ");" : "";
                return true;
            }
            std::string pre;
            const std::string a = address(d, 4, pre);
            c = pre + "m->pc = " + a + "; if (m->pc & 1u) { fc_ += " + (call ? "42u" : "50u") +
                "; M68K_FLUSH(); m68k_branch_error(m, " + hx(op) + ", " + hx(call ? at : pc + 2u) + ", m->pc); }";
            if (call) c += " else { m68k_push32(m, " + hx(at) + "); }";
            c += " goto dyn;";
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
            std::string pre, a;
            const std::string v = checked_load(s, 2, pre, a);
            c = pre + "{ const int16_t b_ = (int16_t)" + v + ", x_ = (int16_t)m->d[" + R + "]; const unsigned t_ = m68k_chk(&m->sr, x_, b_); if (t_) { "
                "fc_ += t_; M68K_FLUSH(); m68k_exception(m, 6, " + hx(at) + "); goto dyn; } }";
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
                c = "{ uint32_t p_ = m->a[" + RY + "]; " +
                    (list ? transfer_guard("p_", size, at - pc) : "") + extra;
                for (unsigned r = 0; r < 16; ++r) if (list & (1u << r)) {
                    const std::string src = r < 8 ? "m->a[" + std::to_string(7 - r) + "]" : "m->d[" + std::to_string(15 - r) + "]";
                    c += "if (!m->fault) { p_ -= " + S + "u; ";
                    c += size == 4 ? low_first("p_", src) : "m68k_wr16(m, p_, (uint16_t)" + src + "); ";
                    c += "} ";
                }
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
            c = "{ " + pre + "uint32_t p_ = " + start + "; " +
                (list || to_regs ? transfer_guard("p_", size, at - pc) : "") + extra;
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
            if (d.memory()) pre += operand_guard(a, 2);
            c = pre + store(d, 2, "m->sr", a);
            return finish();
        }
        if ((op & 0xffc0u) == 0x44c0u || (op & 0xffc0u) == 0x46c0u) {
            if (!parse(at, mode, ry, 2, s) || s.mode == 1) return false;
            std::string pre, a;
            const std::string v = checked_load(s, 2, pre, a);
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
        const std::string v = checked_load(d, size, pre, a);
        const std::string S = std::to_string(size);
        std::string result;
        switch (k) {
        case 0: result = "m68k_subx(m, 0, " + v + ", " + S + ")"; break;
        case 2: result = "0u"; break;
        case 4: result = "m68k_sub(m, 0, " + v + ", " + S + ")"; break;
        case 6: result = "~" + v; break;
        default:
            c = pre + "m68k_logic(m, " + v + ", " + S + ");";
            return finish();
        }
        c = pre + "{ const uint32_t r_ = " + result + "; ";
        c += rmw_store(d, size, a);
        if (k == 2 || k == 6) c += "m68k_logic(m, r_, " + S + "); ";
        c += "}";
        return finish();
    }
    case 8: case 9: case 11: case 12: case 13: {
        const unsigned opmode = (op >> 6) & 7u;
        if ((top == 9 || top == 11 || top == 13) && (opmode == 3 || opmode == 7)) {
            const unsigned size = opmode == 3 ? 2 : 4;
            if (!parse(at, mode, ry, size, s)) return false;
            std::string pre, a;
            const std::string v = "m68k_sext(" + checked_load(s, size, pre, a) + ", " + std::to_string(size) + ")";
            c = pre + (top == 9 ? "m->a[" + R + "] -= " + v + ";" : top == 13 ? "m->a[" + R + "] += " + v + ";"
                                                                    : "m68k_cmp(m, m->a[" + R + "], " + v + ", 4);");
            return finish();
        }
        if ((top == 8 || top == 12) && (opmode == 3 || opmode == 7)) {
            if (!parse(at, mode, ry, 2, s) || s.mode == 1) return false;
            std::string pre, a;
            const std::string v = "(uint16_t)" + checked_load(s, 2, pre, a);
            if (top == 12) c = pre + (opmode == 3 ? "m68k_mulu" : "m68k_muls") + std::string("(m, ") + R + ", " + v +
                  "); M68K_FLUSH();";
            else c = pre + "if (!" + (opmode == 3 ? "m68k_divu" : "m68k_divs") + "(m, " + R + ", " + v + ", " + hx(at) +
                  ")) { M68K_FLUSH(); goto dyn; } M68K_FLUSH();";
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
                c = "{ m->a[" + RY + "] -= " + sy + "u; " + transfer_guard("m->a[" + RY + "]", size, 0) +
                    "const uint32_t s_ = " + rd_c(size) + "(m, m->a[" + RY + "]); m->a[" + R +
                    "] -= " + sx + "u; const uint32_t addr_ = m->a[" + R + "]; " + transfer_guard("addr_", size, 1) +
                    "const uint32_t d_ = " + rd_c(size) +
                    "(m, addr_); const uint32_t r_ = " + f + "(m, d_, s_, " + S + "); ";
                c += size == 4 ? low_first("addr_", "r_") : std::string(wr_c(size)) + "(m, addr_, " + wr_cast(size) + "r_); ";
                c += "}";
            }
            return finish();
        }
        if (top == 11 && opmode >= 4 && opmode <= 6 && mode == 1) {
            const unsigned size = 1u << (opmode - 4);
            const std::string sy = std::to_string(size == 1 && ry == 7 ? 2 : size), sx = std::to_string(size == 1 && reg == 7 ? 2 : size);
            c = "{ " + transfer_guard("m->a[" + RY + "]", size, 0) +
                "const uint32_t s_ = " + rd_c(size) + "(m, m->a[" + RY + "]); m->a[" + RY + "] += " + sy +
                "u; " + transfer_guard("m->a[" + R + "]", size, 1) + "const uint32_t d_ = " + rd_c(size) + "(m, m->a[" + R + "]); m->a[" + R + "] += " + sx +
                "u; m68k_cmp(m, d_, s_, " + std::to_string(size) + "); }";
            return finish();
        }
        if (top == 11 && opmode >= 4 && opmode <= 6) {
            const unsigned size = 1u << (opmode - 4);
            if (!parse(at, mode, ry, size, d) || !data_alterable(d)) return false;
            std::string pre, a;
            const std::string v = checked_load(d, size, pre, a);
            c = pre + "{ const uint32_t r_ = " + v + " ^ m->d[" + R + "]; " + rmw_store(d, size, a) + "m68k_logic(m, r_, " +
                std::to_string(size) + "); }";
            return finish();
        }
        if (opmode == 3 || opmode == 7) return false;
        const unsigned size = 1u << (opmode & 3u);
        const std::string S = std::to_string(size);
        if (top == 11) {
            if (!parse(at, mode, ry, size, s) || (size == 1 && mode == 1)) return false;
            std::string pre, a;
            const std::string v = checked_load(s, size, pre, a);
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
            std::string pre, a;
            const std::string v = checked_load(s, size, pre, a);
            c = pre + op_c("m->d[" + R + "]", v) + "m68k_setd(m, " + R + ", r_, " + S + "); }";
        } else {
            if (!parse(at, mode, ry, size, d) || !memory_alterable(d)) return false;
            std::string pre, a;
            const std::string v = checked_load(d, size, pre, a);
            const std::string write = rmw_store(d, size, a);
            c = pre + op_c(v, "m->d[" + R + "]") + write + "}";
        }
        return finish();
    }
    case 14: {
        if (((op >> 6) & 3u) == 3u) {
            if (op & 0x0800u) return false;
            if (!parse(at, mode, ry, 2, d) || !memory_alterable(d)) return false;
            std::string pre, a;
            const std::string v = checked_load(d, 2, pre, a);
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
    /* Decode only the heads the coverage gave: no recursive walk, no guessed
     * fall-through or branch targets. */
    for (uint32_t at : seeds) {
        if (ins_.count(at)) continue;
        Ins in;
        if (switched_ != UINT32_MAX && window_shift_ == 19 && at >= 0x400000u) continue;   /* past the cartridge space */
        if (!decode(at, in, nullptr)) continue;
        /* an instruction over two windows could read its end from another bank */
        if (at >= switched_ - 8u && !same_view(at, in.next - 1u)) continue;
        ins_[at] = in;
    }
}

void Emitter::plan() {
    /* regions: runs of neighbouring instructions; every instruction is an
     * entry, since the slice may end after any of them */
    const size_t cap = 256;
    for (auto &[a, in] : ins_) {
        if (in.region >= 0) continue;   /* planned by an earlier pass (banked) */
        const bool joins = !regions_.empty() && regions_.back().size() < cap && ins_.at(regions_.back().back()).next == a &&
                           (window_shift_ == 31 || (a >> window_shift_) == (regions_.back().back() >> window_shift_));
        if (!joins) regions_.emplace_back();
        in.region = int(regions_.size() - 1);
        in.local = unsigned(regions_.back().size());
        regions_.back().push_back(a);
    }
    unsigned global = 0;
    for (auto &[a, in] : ins_) in.global = global++;
}

/* The helpers that look at the clock or move it by themselves (mul, div, exception) or change the slice (SR): the region
 * commits its cycles around them.  Memory (VDP status, HV counter, the Z80 sync behind a bus read) does the same, but its
 * region form commits by itself, when an access leaves plain memory (m68k_native.h). */
bool reaches_clock(const std::string &body) {
    for (const char *h : {"m68k_exception(", "m68k_mulu(", "m68k_muls(", "m68k_divu(", "m68k_divs(", "m68k_set_sr("})
        if (body.find(h) != std::string::npos) return true;
    return false;
}
constexpr std::pair<const char *, const char *> memory_calls[] = {
    {"m68k_rd8(m, ", "RD8("}, {"m68k_rd16(m, ", "RD16("}, {"m68k_rd32(m, ", "RD32("}, {"m68k_wr8(m, ", "WR8("},
    {"m68k_wr16(m, ", "WR16("}, {"m68k_wr32(m, ", "WR32("}, {"m68k_push16(m, ", "PUSH16("}, {"m68k_push32(m, ", "PUSH32("},
    {"m68k_pop16(m", "POP16("}, {"m68k_pop32(m", "POP32("}};
std::string region_memory(std::string body) {
    for (const auto &[call, form] : memory_calls)
        for (size_t at = 0; (at = body.find(call, at)) != std::string::npos;) body.replace(at, std::strlen(call), form);
    return body;
}

/* A region keeps SR in the local sr_ (m68k_ops.h, _sr helpers).  Bodies that reach the machine's own helpers
 * (reaches_clock) are not rewritten: m->sr is written before them and read back after. */
void replace_all(std::string &s, const char *from, const std::string &to) {
    for (size_t at = 0; (at = s.find(from, at)) != std::string::npos; at += to.size()) s.replace(at, std::strlen(from), to);
}
std::string region_flags(std::string body) {
    for (const char *h : {"logic", "add", "sub", "cmp", "addx", "subx", "abcd", "sbcd", "shift"})
        replace_all(body, ("m68k_" + std::string(h) + "(m, ").c_str(), "m68k_" + std::string(h) + "_sr(&sr_, ");
    replace_all(body, "m68k_cc(m, ", "m68k_cc_sr(sr_, ");
    replace_all(body, "m->sr", "sr_");
    replace_all(body, "goto dyn;", "goto dyn_sr;");
    return body;
}

/* Address errors are cold paths that leave the region: SR is published there only, and read back for the ways on that
 * end in dyn_sr. */
void sync_faults(std::string &body) {
    for (const char *h : {"m68k_transfer_error(", "m68k_operand_error(", "m68k_branch_error("})
        for (size_t at = 0; (at = body.find(h, at)) != std::string::npos;) {
            body.insert(at, "m->sr = sr_, ");
            at += std::strlen("m->sr = sr_, ");
            size_t end = body.find('(', at), depth = 0;
            do depth += body[end] == '(' ? 1 : body[end] == ')' ? size_t(-1) : 0; while (++end < body.size() && depth);
            body.insert(end, ", sr_ = m->sr");
            at = end;
        }
}
/* The body without its odd-address guards, and where the last one ended in the original: their way out owes no flag of
 * this instruction as long as they come before its flag helper. */
std::string without_guards(std::string body, size_t &last) {
    size_t removed = 0;
    last = 0;
    for (size_t at; (at = body.find(" & 1u) {")) != std::string::npos;) {
        const size_t from = body.rfind("if (", at);
        size_t end = body.find('{', at), depth = 0;
        do depth += body[end] == '{' ? 1 : body[end] == '}' ? size_t(-1) : 0; while (++end < body.size() && depth);
        last = from + removed + (end - from);
        removed += end - from;
        body.erase(from, end - from);
    }
    return body;
}

/* Dead flags.  An instruction whose flags the next one overwrites without reading them does not compute them on the way
 * there: only when the region leaves in between (the slice's end, a changed word of the next instruction). */
enum { NZVC = 1, XNZVC = 3 };
struct Flags {
    unsigned set = 0;            /* 0: not one flag helper and nothing else of SR */
    std::string later;           /* the helper on saved operands */
};
/* The flags a body overwrites without reading any (0: none, or it reads SR). */
unsigned flags_killed(const std::string &body) {
    if (body.find("goto") != std::string::npos) return 0;
    unsigned kills = 0, calls = 0;
    for (size_t p = 0; (p = body.find("sr_", p)) != std::string::npos; ++p, ++calls) {
        if (!p || body[p - 1] != '&') return 0;
        const std::string before = body.substr(0, p);
        const auto after = [&](const char *h) {
            const std::string call = "m68k_" + std::string(h) + "_sr(&";
            return before.size() >= call.size() && !before.compare(before.size() - call.size(), call.size(), call);
        };
        if (after("add") || after("sub")) kills |= XNZVC;
        else if (after("logic") || after("cmp")) kills |= NZVC;
        else if (after("shift")) {
            if (!body.compare(p, 7, "sr_, 2,")) return 0;          /* ROX reads X */
            /* a count from a register may be 0, which leaves X; a rotation always does */
            kills |= body.compare(p, 7, "sr_, 3,") && body.find("n_") == std::string::npos ? XNZVC : NZVC;
        } else return 0;
    }
    return calls ? kills : 0;
}
/* Rewrites the body so that the operands of its flag helper are kept in locals named after `n`. */
Flags deferrable_flags(std::string &body, const std::string &n) {
    Flags f;
    size_t at = std::string::npos;
    std::string op;
    for (const char *h : {"logic", "add", "sub", "cmp"}) {
        const std::string call = "m68k_" + std::string(h) + "_sr(&sr_, ";
        const size_t p = body.find(call);
        if (p == std::string::npos) continue;
        if (!op.empty() || body.find(call, p + 1) != std::string::npos) return f;
        at = p;
        op = h;
    }
    size_t guarded = 0;
    const std::string plain = without_guards(body, guarded);
    if (op.empty() || at < guarded || !flags_killed(plain) || plain.find("sr_", plain.find("sr_") + 1) != std::string::npos) return f;
    /* the arguments, split at the commas outside parentheses */
    const size_t open = body.find('(', at), first = body.find(", ", open) + 2;
    std::vector<std::string> args{""};
    size_t end = first;
    for (int depth = 0; end < body.size(); ++end) {
        const char c = body[end];
        if (c == '(' || c == '[') ++depth;
        else if ((c == ')' || c == ']') && !depth--) break;
        if (c == ',' && !depth) { args.emplace_back(); ++end; }
        else args.back() += c;
    }
    const std::string size = args.back(), mask = size == "1" ? "0xffu" : size == "2" ? "0xffffu" : "0xffffffffu";
    args.pop_back();
    const std::string x = "fa" + n, y = "fb" + n;
    std::string decl = "uint32_t " + x + (args.size() > 1 ? ", " + y : "") + "; ", call;
    f.later = "m68k_" + op + "_sr(&sr_, " + x + (args.size() > 1 ? ", " + y : "") + ", " + size + ");";
    if (op == "add" || op == "sub")
        call = "(" + x + " = " + args[0] + ", " + y + " = " + args[1] + ", (" + x + (op == "add" ? " + " : " - ") + y + ") & " + mask + ")";
    else if (op == "cmp") call = "(" + x + " = " + args[0] + ", " + y + " = " + args[1] + ")";
    else call = "(" + x + " = " + args[0] + ")";
    body = decl + body.substr(0, at) + call + body.substr(end + 1);
    f.set = op == "add" || op == "sub" ? XNZVC : NZVC;
    return f;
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

/* BCHG, BCLR or BSET on a data register. */
bool dn_bit(uint16_t op) {
    return !(op & 0xf038u) && (op & 0x00c0u) && ((op & 0x0100u) || (op & 0x0f00u) == 0x0800u);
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
        if (in.target & 1u) {
            const bool jsr = (in.op & 0xffc0u) == 0x4e80u;
            const auto pc = jsr || (in.op >> 12) == 5 ? in.next : in.addr + 2u;
            return std::string("fc_ += ") + (jsr ? "42u" : "50u") +
                   "; M68K_FLUSH(); m->sr = sr_; m68k_branch_error(m, " + hx(in.op) +
                   ", " + hx(pc) + ", " + hx(in.target) + "); goto dyn;";
        }
        if (form.wait_loops && in.target <= in.addr && in.addr - in.target < 48u)
            s = "if (m->wait.rejected[" + std::to_string((in.addr >> 1) & 15u) + "] != " + hx(in.addr) + ") { m->branch_at = " + hx(in.addr) +
                "; pc_ = " + hx(in.target) + "; goto out; } ";
        return s + jump(in.target);
    };
    const bool calls = form.port && form.direct_calls;
    const char *const done = form.guard ? "return 1;" : calls ? "return 0;" : "return;";
    if (form.guard) o << "    const uint8_t *const code = M68K_CODE(m);\n";
    o << "    uint32_t pc_;\n    uint32_t fc_ = m->frame_cycles, st_ = fc_;\n"
      << "    uint32_t lim_ = m->slice_limit;\n    uint16_t sr_ = m->sr;\n";
    if (form.exact) o << "    uint32_t at_ = fc_, count_ = 0, op_ = 0;\n";
    o << "    switch (entry) {\n";
    for (uint32_t a : addrs) o << "    case " << ins_.at(a).local << ": goto " << lbl(a) << ";\n";
    o << "    default: __builtin_unreachable();\n    }\n";
    std::vector<std::string> bodies(addrs.size()), pending(addrs.size());   /* pending[i]: flags i owes if it leaves */
    std::vector<bool> clocked(addrs.size());
    for (size_t i = 0; i < addrs.size(); ++i) {
        Ins again;
        decode(addrs[i], again, &bodies[i]);
        /* a privileged one owes the flags before it: it may leave by its exception */
        clocked[i] = reaches_clock(bodies[i]) || m68k_privileged(again.op);
        bodies[i] = region_memory(bodies[i]);
        if (!clocked[i]) bodies[i] = region_flags(bodies[i]);
    }
    const auto straight = [&](size_t i) {
        const Ins &in = ins_.at(addrs[i]);
        return !clocked[i] && in.falls && !in.has_target && (in.op >> 12) != 6 && i + 1 < addrs.size() && in.next == addrs[i + 1] &&
               !(form.idle && in.addr < switched_ && m68k_idle_loop(rom_.data(), uint32_t(rom_.size()), form.ram, in.addr));
    };
    for (size_t i = 0; i < addrs.size(); ++i) {
        if (!straight(i)) continue;
        std::string mine = bodies[i];
        const Flags f = deferrable_flags(mine, std::to_string(i));
        if (!f.set) continue;
        /* the next one only: whoever enters further on has not computed the operands */
        if (clocked[i + 1] || (f.set & flags_killed(bodies[i + 1])) != f.set) continue;
        bodies[i] = mine;
        pending[i] = f.later;
    }
    // Cache only straight runs with no bus, stack, control or machine helper.
    // Every external entry reloads. Only fall-through may skip that reload.
    std::vector<std::string> load(addrs.size()), save(addrs.size());
    std::vector<bool> carry(addrs.size());
    if (form.port) {
        std::vector<unsigned> used(addrs.size());
        for (size_t i = 0; i < addrs.size(); ++i) {
            const auto &in = ins_.at(addrs[i]);
            if (clocked[i] || !in.falls || in.has_target || (in.op >> 12) == 6) continue;
            auto local = bodies[i];
            unsigned mask = 0;
            for (unsigned k = 0; k < 16; ++k) {
                const auto n = std::to_string(k % 8);
                const std::string reg = (k < 8 ? "m->d[" : "m->a[") + n + "]";
                if (k < 8) replace_all(local, ("m68k_setd(m, " + n + ", ").c_str(), "m68k_write_low(&" + reg + ", ");
                if (local.find(reg) == std::string::npos) continue;
                mask |= 1u << k;
                replace_all(local, reg.c_str(), "reg_" + std::to_string(k));
            }
            if (!mask || local.find("m->") != std::string::npos || local.find("(m,") != std::string::npos ||
                local.find("(m)") != std::string::npos || local.find("goto") != std::string::npos ||
                local.find("RD") != std::string::npos || local.find("WR") != std::string::npos ||
                local.find("PUSH") != std::string::npos || local.find("POP") != std::string::npos) continue;
            used[i] = mask;
            bodies[i] = local;
        }
        unsigned declared = 0;
        for (size_t i = 0; i < used.size();) {
            if (!used[i]) { ++i; continue; }
            size_t end = i + 1;
            unsigned mask = used[i];
            while (end < used.size() && used[end] && straight(end - 1)) mask |= used[end++];
            std::string read, write;
            for (unsigned k = 0; k < 16; ++k) if (mask & (1u << k)) {
                const std::string name = "reg_" + std::to_string(k);
                const std::string reg = (k < 8 ? "m->d[" : "m->a[") + std::to_string(k % 8) + "]";
                if (!(declared & (1u << k))) o << "    uint32_t " << name << ";\n";
                read += name + " = " + reg + "; ";
                write += reg + " = " + name + "; ";
            }
            declared |= mask;
            for (; i < end; ++i) {
                load[i] = read;
                save[i] = write;
                carry[i] = i + 1 < end;
            }
        }
    }
    for (size_t i = 0; i < addrs.size(); ++i)
        if (!clocked[i]) sync_faults(bodies[i]);
    const auto differs = [&](const Ins &in) {
        std::string s = "memcmp(code + " + hx(in.addr - base_) + ", \"";
        for (uint32_t k = in.addr; k < in.next; ++k) { char b[8]; std::snprintf(b, sizeof b, "\\%03o", rom_[k - base_]); s += b; }
        return s + "\", " + std::to_string(in.next - in.addr) + ")";
    };
    for (size_t i = 0; i < addrs.size(); ++i) {
        std::string &body_ = bodies[i];
        for (size_t at; (at = body_.find("UNREAD@")) != std::string::npos;) {
            const size_t end = body_.find('@', at + 7);
            const unsigned read = unsigned(std::stoul(body_.substr(at + 7, end - at - 7)));
            const unsigned words = (ins_.at(addrs[i]).next - addrs[i]) / 2u;
            body_.replace(at, end + 1 - at, std::to_string((words - read) * form.wait) + "u");
        }
    }
    for (size_t i = 0; i < addrs.size(); ++i) {
        const Ins in = ins_.at(addrs[i]);
        const std::string &body = bodies[i];
        const unsigned top = in.op >> 12, cc = (in.op >> 8) & 15u;
        const bool flushes = clocked[i];
        o << lbl(in.addr) << ": /* " << hx(in.op) << " */\n";
        if (form.guard) o << "    if (" << differs(in) << ") { pc_ = " << hx(in.addr) << "; goto stale; }\n";
        if (i && carry[i - 1]) o << "    " << load[i] << "\nG_" << lbl(in.addr) << ":;\n";
        else {
            if (i && !pending[i - 1].empty()) o << "G_" << lbl(in.addr) << ":;\n";
            if (!load[i].empty()) o << "    " << load[i] << "\n";
        }
        /* MOVEM's per-register time is folded into its code */
        if (form.exact) o << "    at_ = fc_; ++count_; op_ = " << hx(in.op) << ";\n";
        if (m68k_privileged(in.op))   /* user mode: privilege violation, the instruction's own address stacked; only the
                                         opcode was fetched */
            o << "    if (__builtin_expect(!(sr_ & M68K_S), 0)) { fc_ += " << 34u + form.wait << "u; M68K_FLUSH(); m->sr = sr_; m68k_privilege(m, " << hx(in.addr) << "); goto dyn; }\n";
        const std::string time = std::to_string(fixed_cycles(in, form.wait) + (form.fixed_bits && dn_bit(in.op) ? 2u : 0u)) + "u";
        /* Fixed ROM BRA.S -2 has no bus effects. MD schedules DMA and Z80
         * outside the slice. An already expired limit means one instruction
         * of IRQ latency. Keep the final branch and its normal overshoot. */
        if (form.md_wait && in.op == 0x60feu && in.addr < 0x80000u)
            o << "#ifndef MD_TRACE\n"
                 "    if (fc_ < lim_) {\n"
                 "        static int counted = -1;\n"
                 "        if (counted < 0) counted = getenv(\"MD_M68K_COUNTED\") != NULL;\n"
                 "        if (!counted) { const unsigned laps = (lim_ - fc_ - 1u) / " << time << ";"
                 " fc_ += laps * " << time << "; m->wait_skipped += laps; }\n"
                 "    }\n#endif\n";
        o << "    fc_ += " << (form.exact ? "M68K_ADJUST(m, " + hx(in.op) + ", " + time + ")" : time) << ";";
        if (flushes) o << " M68K_FLUSH(); m->sr = sr_;";
        const bool call = (top == 6 && cc == 1) || in.op == 0x4eb8u || in.op == 0x4eb9u || in.op == 0x4ebau;
        if (form.port && form.direct_calls && call && in.has_target && !(in.target & 1u)) {
            const auto ti = ins_.find(in.target);
            if (ti != ins_.end() && same_view(in.addr, in.target)) {
                o << " { const uint32_t sp_ = m->a[7]; PUSH32(" << hx(in.next) << "); m->sr = sr_; M68K_FLUSH();\n"
                  /* Yield with the guest return already stacked, even on recursive edges. */
                  << "    if (M68K_OVER || depth_ >= 16u) " << leave(in.target) << "\n"
                  << (form.exact ? "    m->instructions += count_; count_ = 0; m->last_opcode = (uint16_t)op_;\n" : "")
                  << "    /* direct call to translated function */\n"
                  << "    const int returned_ = " << form.region_fn << ti->second.region << "(m, " << ti->second.local << ", depth_ + 1u);\n"
                  << "    sr_ = m->sr; fc_ = st_ = m->frame_cycles; lim_ = m->slice_limit; pc_ = m->pc;\n";
                if (form.exact) o << "    at_ = fc_; op_ = m->last_opcode;\n";
                /* the callee may have switched a bank or spent the slice: nothing more starts here */
                o << "    if (pc_ != " << hx(in.next) << " || M68K_OVER) goto out;\n    if (!returned_ || m->a[7] != sp_) goto out; }\n";
                if (in.addr >= switched_ || i + 1 == addrs.size()) o << "    " << leave(in.next) << "\n";
                continue;
            }
        }
        if (top == 6) {
            if (cc == 1) o << " PUSH32(" << hx(in.next) << ");";
            if (cc <= 1) { o << " " << branch(in) << "\n"; continue; }
            o << " if (m68k_cc_sr(sr_, " << cc << ")) { fc_ += (unsigned)" << m68k_branch_taken(in.op) + int((in.op & 255u) ? form.wait : 0)
              << "; " << branch(in) << " }\n";
        } else if (top == 5 && (in.op & 0x00f8u) == 0x00c8u) {
            const unsigned dn = in.op & 7u;
            if (in.target & 1u)
                o << " if (!m68k_cc_sr(sr_, " << cc << ")) { fc_ += M68K_DBCC_LOOP; " << branch(in) << " }\n";
            else o << " if (!m68k_cc_sr(sr_, " << cc << ")) { const uint16_t v_ = (uint16_t)(m->d[" << dn << "] - 1u); m68k_setd(m, " << dn
              << ", v_, 2); if (v_ != 0xffffu) { fc_ += M68K_DBCC_LOOP; " << jump(in.target) << " } fc_ += M68K_DBCC_EXPIRED; }\n";
        } else if (in.has_target) {                  /* JMP/JSR to a constant */
            if (in.target & 1u) o << " " << branch(in) << "\n";
            else o << " " << body << (flushes ? " M68K_FLUSH(); sr_ = m->sr;" : "") << " " << jump(in.target) << "\n";
            continue;
        } else {
            if (in.op == 0x4e75u) {
                /* an unrewritten body left the flags in m->sr; otherwise they are still in sr_ */
                o << " " << body << (calls ? " /* direct return */ goto returned;\n" : flushes ? " goto dyn;\n" : " goto dyn_sr;\n");
                continue;
            }
            o << " " << body << "\n";
            if (flushes) o << "    M68K_FLUSH(); sr_ = m->sr;\n";
            if (!in.falls) continue;
        }
        if (!carry[i] && !save[i].empty()) o << "    " << save[i] << "\n";
        if (carry[i] || !pending[i].empty()) {
            /* the way on checks the next instruction itself, to compute the flags if it leaves */
            o << "    if (M68K_OVER" << (form.guard ? " || " + differs(ins_.at(in.next)) : std::string()) << ") { " << pending[i] << (carry[i] ? save[i] : "")
              << " pc_ = " << hx(in.next) << "; goto out; }\n    goto G_" << lbl(in.next) << ";\n";
            continue;
        }
        o << "    if (M68K_OVER) " << leave(in.next) << "\n";
        if (const unsigned len = form.idle && in.addr < switched_ ? m68k_idle_loop(rom_.data(), uint32_t(rom_.size()), form.ram, in.addr) : 0) {
            const uint16_t bop = w16(in.addr + len);
            o << "    if (m68k_cc_sr(sr_, " << ((bop >> 8) & 15u) << ")) { M68K_FLUSH(); m->sr = sr_; m68k_idle(m, " << m68k_cycles(in.op) << "u, 10u, "
              << hx(in.addr) << ", " << hx(in.addr + len) << "); " << done << " }\n";
            ++stats.idle_loops;
        }
        if (i + 1 == addrs.size()) o << "    " << go(in.next) << "\n";
    }
    const char *const left = form.exact ? "m->instructions += count_; m->last_opcode = (uint16_t)op_; " : "";
    o << "out:\n    M68K_FLUSH(); m->sr = sr_; m->pc = pc_; " << left << done << "\ndyn_sr:\n    m->sr = sr_;\ndyn:\n    M68K_FLUSH(); " << left
      << done << "\n";
    if (calls) o << "returned:\n    M68K_FLUSH(); m->sr = sr_; " << left << "return 1;\n";
    if (form.guard) o << "stale:\n    M68K_FLUSH(); m->sr = sr_; m->pc = pc_; return 0;\n";
    o << "}\n";
}

std::string Emitter::run(const std::set<uint32_t> &seeds, EmitStats &stats, const std::string &ram) {
    Form form;
    form.md_wait = true;
    form.hint = "md_gen_next";
    form.idle = true;
    form.ram = 0xff0000u;
    form.port = port_;
    md_io_ = port_;
    /* A ROM past the 4 MiB cartridge space is banked in 512 KiB windows (SSF2): translated code is the view the reset
     * shows, offset == address, checked by the dispatcher. */
    const bool mapped = rom_.size() > 0x400000u;
    if (mapped) switched_ = 0x80000u, window_shift_ = 19;
    select(seeds);
    plan();
    if (port_) {
        for (const auto &[a, in] : ins_) {
            if (in.op == 0x60feu || (in.op == 0x6000u && in.has_target && in.target == a) ||
                (in.op == 0x4ef9u && in.target == a)) {
                stats.waits++;
                char row[80];
                std::snprintf(row, sizeof row, "%06x -> %06x self-loop", a, a);
                stats.wait_rows.emplace_back(row);
            } else if (const unsigned len = m68k_idle_loop(rom_.data(), uint32_t(rom_.size()), 0xff0000u, a)) {
                (void)len;
                stats.waits++;
                char row[80];
                std::snprintf(row, sizeof row, "%06x -> %06x test+bcc idle loop", a, a);
                stats.wait_rows.emplace_back(row);
            }
        }
    }
    std::ostringstream o;
    o << "/* Generated by m0recomp --system megadrive --target pc" << (port_ ? " --md-port" : "") << ". Do not edit."
      << (port_ ? "\n * True port: direct C calls and returns, constant registers resolved, waits to events." : "") << " */\n"
         << (port_ ? "#include \"md_config.h\"\n" : "")
         << "#include \"md_m68k.h\"\n"
         << "#include \"m68k_native.h\"\n"
         << (port_ ?
            "/* Constant hardware accesses: flush around the bus, like the region accessors. */\n"
            "static inline __attribute__((always_inline)) uint8_t md_gen_port_rd8(M68kMachine *m, uint32_t a, M68K_CLOCK_ARGS) {\n"
            "    m68k_flush(m, M68K_CLOCK_PASS); const uint8_t v_ = md_full_read8(m, a); m68k_flush(m, M68K_CLOCK_PASS); return v_;\n}\n"
            "static inline __attribute__((always_inline)) uint16_t md_gen_port_rd16(M68kMachine *m, uint32_t a, M68K_CLOCK_ARGS) {\n"
            "    m68k_flush(m, M68K_CLOCK_PASS); const uint16_t v_ = md_full_read16(m, a); m68k_flush(m, M68K_CLOCK_PASS); return v_;\n}\n"
            "static inline __attribute__((always_inline)) uint32_t md_gen_port_rd32(M68kMachine *m, uint32_t a, M68K_CLOCK_ARGS) {\n"
            "    m68k_flush(m, M68K_CLOCK_PASS); const uint32_t v_ = md_full_read32(m, a); m68k_flush(m, M68K_CLOCK_PASS); return v_;\n}\n"
            "static inline __attribute__((always_inline)) void md_gen_port_wr8(M68kMachine *m, uint32_t a, uint8_t v, M68K_CLOCK_ARGS) {\n"
            "    m68k_flush(m, M68K_CLOCK_PASS); md_full_write8(m, a, v); m68k_flush(m, M68K_CLOCK_PASS);\n}\n"
            "static inline __attribute__((always_inline)) void md_gen_port_wr16(M68kMachine *m, uint32_t a, uint16_t v, M68K_CLOCK_ARGS) {\n"
            "    m68k_flush(m, M68K_CLOCK_PASS); md_full_write16(m, a, v); m68k_flush(m, M68K_CLOCK_PASS);\n}\n"
            "static inline __attribute__((always_inline)) void md_gen_port_wr32(M68kMachine *m, uint32_t a, uint32_t v, M68K_CLOCK_ARGS) {\n"
            "    m68k_flush(m, M68K_CLOCK_PASS); md_full_write32(m, a, v); m68k_flush(m, M68K_CLOCK_PASS);\n}\n"
            : std::string())
         << "#pragma GCC diagnostic ignored \"-Wunused-label\"\n"
         "#pragma GCC diagnostic ignored \"-Wunused-variable\"\n\n"
         "static int md_gen_next = -1;   /* the entry a region left for the dispatcher */\n";
    if (!ram.empty()) o << "#include <string.h>\n#define M68K_CODE(m) ((m)->ram)\n" << ram << "\n#undef M68K_CODE\n";
    for (size_t r = 0; r < regions_.size(); ++r)
        o << "static " << form.result() << " r_" << r << "(M68kMachine *m, unsigned entry" << form.depth_param() << ") __attribute__((noinline));\n";
    for (size_t r = 0; r < regions_.size(); ++r) {
        o << "\nstatic " << form.result() << " r_" << r << "(M68kMachine *m, unsigned entry" << form.depth_param() << ") {\n";
        region(o, r, form, stats);
    }
    std::vector<const Ins *> entries;
    for (const auto &[a, in] : ins_) entries.push_back(&in);
    stats.compiled += ins_.size();
    stats.regions += regions_.size();
    stats.entries += entries.size();
    const size_t count = std::max<size_t>(entries.size(), 1);
    o << "\ntypedef " << form.result() << " (*md_region_fn)(M68kMachine *, unsigned" << form.depth_param() << ");\nstatic const md_region_fn region_fn["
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
         "    if (e < 0" << (mapped ? " || !md_rom_identity(m, m->pc)" : "") << ") {\n"
         << (ram.empty() ? "" : "        if (md_wram_run(m)) { ++m->native_hits; return; }\n")
         << "        m68k_step_interp(m); return;\n    }\n"
         "    ++m->native_hits;\n"
         "    region_fn[entry_region[e]](m, entry_local[e]" << form.depth_init() << ");\n"
         "}\n";
    return o.str();
}

/* Regions over several files, found by address: `chunks` gets the files, the result is the one with the tables.  The
 * fixed program first, then one pass per bank of the window, each with its own tables: a bank's code is entered only
 * while the board shows that bank, and a write to the bank register ends the slice, so no region runs on past it. */
std::string Emitter::banked(std::vector<uint8_t> &image, const std::set<uint32_t> &seeds, const std::vector<M68kBank> &banks,
                            uint32_t first, EmitStats &stats, std::vector<std::string> &chunks) {
    first_ = first;
    switched_ = 0x200000u;      /* the P ROM bank window */
    window_shift_ = 20;
    Form form;
    form.wait_loops = form.exact = form.fixed_bits = true;
    form.port = port_;
    form.direct_calls = port_;
    form.region_fn = "ng68k_r";
    ng_io_ = port_;

    std::vector<std::string> bodies;   /* the files without the header, which needs every region's name */
    std::ostringstream chunk, tables;
    size_t held = 0;
    const auto close = [&] {
        if (held) bodies.push_back(chunk.str());
        chunk.str({});
        held = 0;
    };
    /* by page of 2 KiB, then by address / 2: 1 + (region << 8 | entry), 0 where nothing is compiled */
    const auto page_tables = [&](const std::string &name, uint32_t base) -> uint32_t {
        std::map<uint32_t, std::vector<uint32_t>> pages;
        for (const auto &[a, in] : ins_) {
            if (a < base || (!base && !banks.empty() && a >= switched_)) continue;
            auto &page = pages[(a - base) >> 11];
            page.resize(1024);
            page[(a & 0x7ffu) >> 1] = 1u + (unsigned(in.region) << 8 | in.local);
        }
        for (const auto &[at, page] : pages) {
            tables << "static const uint32_t " << name << at << "[1024] = {";
            for (size_t i = 0; i < page.size(); ++i) tables << (i % 32 ? "" : "\n    ") << page[i] << ",";
            tables << "\n};\n";
        }
        const uint32_t last = pages.empty() ? 0 : pages.rbegin()->first + 1;
        tables << "static const uint32_t *const " << name << "ages[" << last + 1 << "] = {";
        for (uint32_t p = 0; p < last; ++p) tables << (p % 16 ? " " : "\n    ") << (pages.count(p) ? name + std::to_string(p) : "0") << ",";
        tables << "\n    0\n};\n";
        return last;
    };
    size_t regions_done = 0;
    const auto pass = [&](const std::set<uint32_t> &heads) {
        select(heads);
        plan();
        if (port_) {
            for (const auto &[a, in] : ins_) {
                if (size_t(in.region) < regions_done) continue;
                if (in.op == 0x60feu || (in.op == 0x4ef9u && in.target == a)) {
                    stats.waits++;
                    char row[80];
                    std::snprintf(row, sizeof row, "%06x -> %06x self-loop", a, a);
                    stats.wait_rows.emplace_back(row);
                } else if (m68k_idle_loop(rom_.data(), uint32_t(rom_.size()), 0x100000u, a)) {
                    stats.waits++;
                    char row[80];
                    std::snprintf(row, sizeof row, "%06x -> %06x test+bcc idle loop", a, a);
                    stats.wait_rows.emplace_back(row);
                }
            }
        }
        /* a region's code is written while its bytes are in the image */
        for (size_t r = regions_done; r < regions_.size(); ++r) {
            chunk << "\n" << form.result() << " ng68k_r" << r << "(M68kMachine *m, unsigned entry" << form.depth_param() << ") {\n";
            region(chunk, r, form, stats);
            if ((held += regions_[r].size()) >= 6000) close();
        }
        close();
        for (auto &[a, in] : ins_) if (size_t(in.region) >= regions_done) ++stats.compiled;
        regions_done = regions_.size();
    };

    pass(seeds);
    const uint32_t fixed_last = page_tables("p", 0);
    std::map<uint32_t, uint32_t> shown;   /* bank number -> pages of its window */
    for (const auto &bank : banks) {
        /* what the previous view held in the window is not this one's */
        ins_.erase(ins_.lower_bound(switched_), ins_.end());
        std::fill(image.begin() + switched_, image.end(), 0xff);
        std::copy_n(bank.bytes.begin(), std::min(bank.bytes.size(), image.size() - switched_), image.begin() + switched_);
        pass(bank.seeds);
        const uint32_t k = bank.offset >> window_shift_;
        shown[k] = page_tables("b" + std::to_string(k) + "p", switched_);
    }
    stats.entries = stats.compiled;
    stats.regions = regions_.size();

    std::string header = "/* Generated by m0recomp --system neogeo";
    header += port_ ? " --neogeo-port" : "";
    header += ". Do not edit.";
    if (port_) header += "\n * True port: direct C calls and returns, constant hardware ports resolved, waits listed.";
    header += " */\n";
    if (port_) header += "#include \"neogeo_config.h\"\n";
    header += "#include \"neogeo_native.h\"\n"
              "#include \"m68k_native.h\"\n"
              "#pragma GCC diagnostic ignored \"-Wunused-label\"\n"
              "#pragma GCC diagnostic ignored \"-Wunused-variable\"\n";
    if (port_) {
        header +=
            "/* Constant hardware accesses: flush around the bus, like the region accessors. */\n"
            "static inline __attribute__((always_inline)) uint8_t ng_gen_port_rd8(M68kMachine *m, uint32_t a, M68K_CLOCK_ARGS) {\n"
            "    m68k_flush(m, M68K_CLOCK_PASS); const uint8_t v_ = (uint8_t)ng68k_bus_read(m, a, 1); m68k_flush(m, M68K_CLOCK_PASS); return v_;\n}\n"
            "static inline __attribute__((always_inline)) uint16_t ng_gen_port_rd16(M68kMachine *m, uint32_t a, M68K_CLOCK_ARGS) {\n"
            "    m68k_flush(m, M68K_CLOCK_PASS); const uint16_t v_ = (uint16_t)ng68k_bus_read(m, a, 2); m68k_flush(m, M68K_CLOCK_PASS); return v_;\n}\n"
            "static inline __attribute__((always_inline)) uint32_t ng_gen_port_rd32(M68kMachine *m, uint32_t a, M68K_CLOCK_ARGS) {\n"
            "    m68k_flush(m, M68K_CLOCK_PASS); const uint32_t v_ = (uint32_t)ng68k_bus_read(m, a, 2) << 16 | (uint32_t)ng68k_bus_read(m, a + 2u, 2); m68k_flush(m, M68K_CLOCK_PASS); return v_;\n}\n"
            "static inline __attribute__((always_inline)) void ng_gen_port_wr8(M68kMachine *m, uint32_t a, uint8_t v, M68K_CLOCK_ARGS) {\n"
            "    m68k_flush(m, M68K_CLOCK_PASS); ng68k_bus_write(m, a, 1, v); m68k_flush(m, M68K_CLOCK_PASS);\n}\n"
            "static inline __attribute__((always_inline)) void ng_gen_port_wr16(M68kMachine *m, uint32_t a, uint16_t v, M68K_CLOCK_ARGS) {\n"
            "    m68k_flush(m, M68K_CLOCK_PASS); ng68k_bus_write(m, a, 2, v); m68k_flush(m, M68K_CLOCK_PASS);\n}\n"
            "static inline __attribute__((always_inline)) void ng_gen_port_wr32(M68kMachine *m, uint32_t a, uint32_t v, M68K_CLOCK_ARGS) {\n"
            "    m68k_flush(m, M68K_CLOCK_PASS); ng68k_bus_write(m, a, 2, (uint16_t)(v >> 16)); ng68k_bus_write(m, a + 2u, 2, (uint16_t)v); m68k_flush(m, M68K_CLOCK_PASS);\n}\n";
    }
    for (size_t r = 0; r < regions_.size(); ++r)
        header += std::string(form.result()) + " ng68k_r" + std::to_string(r) + "(M68kMachine *, unsigned" + form.depth_param() + ");\n";
    for (const auto &body : bodies) chunks.push_back(header + body);

    std::ostringstream o;
    o << header << "\nstatic " << form.result() << " (*const regions[])(M68kMachine *, unsigned" << form.depth_param() << ") = {";
    for (size_t r = 0; r < regions_.size(); ++r) o << (r % 8 ? " " : "\n    ") << "ng68k_r" << r << ",";
    o << " 0 };\n/* by page of 2 KiB, then by address / 2: 1 + (region << 8 | entry), 0 where nothing is compiled */\n"
      << tables.str();
    o << "\n/* One region from m->pc; 0 when the instruction there is not compiled. */\n"
         "int ng68k_native(M68kMachine *m) {\n"
         "    const uint32_t pc = m->pc;\n"
         "    const uint32_t *page;\n"
         "    if (pc & 1u) return 0;\n";
    if (!banks.empty()) {
        o << "    if (pc - " << hx(switched_) << " < " << hx(1u << window_shift_) << ") {   /* the tables of the bank shown now */\n"
             "        const uint32_t at = pc - " << hx(switched_) << ";\n"
             "        switch (ng68k_bank((const NgMachine *)m->user) >> " << window_shift_ << ") {\n";
        for (const auto &[k, last] : shown)
            o << "        case " << k << ": if (at >= " << hx(last << 11) << ") return 0; page = b" << k << "pages[at >> 11]; break;\n";
        o << "        default: return 0;\n        }\n    } else {\n"
             "        if (pc >= " << hx(fixed_last << 11) << ") return 0;\n"
             "        page = pages[pc >> 11];\n    }\n";
    } else
        o << "    if (pc >= " << hx(fixed_last << 11) << ") return 0;\n"
             "    page = pages[pc >> 11];\n";
    o << "    if (!page) return 0;\n"
         "    const uint32_t e = page[(pc & 0x7ffu) >> 1];\n"
         "    if (!e) return 0;\n"
         "    regions[(e - 1u) >> 8](m, (e - 1u) & 255u" << form.depth_init() << ");\n"
         "    return 1;\n}\n";
    return o.str();
}

std::string Emitter::ram(const RamProgram &program, unsigned wait, EmitStats &stats) {
    const std::string &name = program.name;
    base_ = program.base;
    if (!program.known.empty()) known_ = &program.known;
    /* The program's heads are those deepeel's profile held (rows, or the
     * bytes it observed running from RAM); nothing follows a return here. */
    select(program.seeds);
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
    o << " 0 };\n/* by address / 2: words << 28 | 1 + (region << 8 | entry) */\nstatic const uint32_t " << name << "_entries[" << (end - base_) / 2 + 1 << "] = {";
    for (uint32_t a = base_; a < end; a += 2) {
        const auto p = ins_.find(a);
        o << (a % 32 ? "" : "\n    ") << (p == ins_.end() ? 0u : (p->second.next - a) / 2 << 28 | (1u + (unsigned(p->second.region) << 8 | p->second.local))) << "u,";
    }
    o << "\n};\nstatic const uint8_t " << name << "_image[" << end - base_ + 16 << "] = {";
    for (uint32_t a = 0; a < end - base_ + 8 && a < rom_.size(); ++a) o << (a % 32 ? "" : "\n    ") << unsigned(rom_[a]) << ",";
    o << "\n};\nstatic inline uint32_t " << name << "_at(uint32_t pc) { pc -= " << hx(base_) << "; return pc < " << hx(end - base_) << " && !(pc & 1u) ? " << name << "_entries[pc >> 1] : 0u; }"
      << "\nstatic int " << name << "_holds(uint32_t pc, const uint8_t *code) {\n    const uint32_t words = " << name
      << "_at(pc) >> 28;\n    return words && !memcmp(code, " << name << "_image + (pc - " << hx(base_) << "), 2 * words);";
    o << "\n}\nstatic int " << name << "_run(M68kMachine *m) {\n    const uint32_t e = " << name << "_at(m->pc) & 0xfffffffu;\n    return e ? " << name << "_regions[(e - 1u) >> 8](m, (e - 1u) & 255u) : 0;\n}\n";
    return o.str();
}

} // namespace

std::string emit_m68k_ram(const RamProgram &program, unsigned read_wait, EmitStats &stats) {
    return Emitter(program.image, false).ram(program, read_wait, stats);
}

std::string emit_m68k(const std::vector<uint8_t> &rom, const std::set<uint32_t> &seeds, EmitStats &stats, bool port, const RamProgram *ram) {
    Emitter e(rom, true, port);
    return e.run(seeds, stats, ram ? emit_m68k_ram(*ram, 0, stats) : std::string());
}

std::string emit_m68k_banked(const std::vector<uint8_t> &rom, const std::set<uint32_t> &seeds, uint32_t first,
                             EmitStats &stats, std::vector<std::string> &chunks, bool port,
                             const std::vector<M68kBank> &banks) {
    std::vector<uint8_t> image = rom;
    if (!banks.empty() && image.size() < 0x300000u) image.resize(0x300000u, 0xff);
    return Emitter(image, false, port).banked(image, seeds, banks, first, stats, chunks);
}

} // namespace m0boy::m68k
