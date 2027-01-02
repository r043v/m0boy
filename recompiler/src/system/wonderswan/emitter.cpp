/* V30MZ -> C for the WonderSwan runtime (targets/wonderswan/runtime).
 *
 * Faithful machine model (docs/RECOMPILATION-MODELE-SATURN.fr.md):
 * regions of contiguous instructions, guest registers in C locals, flags
 * materialised only when read, time tested at basic-block heads with a
 * budget that runs to the next hardware event, wait loops skipped to the
 * next event, ordinary RAM accessed directly, and the interpreter as both
 * the fallback for anything not translated and the reference oracle
 * (--interp / WS_NATIVE off).  The decoder is the shared 16-bit x86 one in
 * recompiler/src/cpu/x86/ so the DOS target can reuse it. */
#include "m0boy/pattern_loop.h"
#include "m0boy/ws_emitter.h"
#include "m0boy/cpu/x86.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <set>
#include <unordered_map>
#include <sstream>
#include <iterator>
#include <vector>

namespace m0boy::wonderswan {
namespace {

constexpr uint16_t WS_CF = 1, WS_PF = 4, WS_AF = 16, WS_ZF = 64, WS_SF = 128, WS_OF = 2048;
constexpr uint16_t WS_ARITH = WS_CF | WS_PF | WS_AF | WS_ZF | WS_SF | WS_OF;

std::string hex16(uint32_t v) { char b[16]; snprintf(b, sizeof b, "0x%04X", v & 0xffffu); return b; }
std::string hex32(uint32_t v) { char b[16]; snprintf(b, sizeof b, "0x%08Xu", v); return b; }

uint16_t cond_reads(unsigned cc) {
    switch (cc >> 1) {
    case 0: return WS_OF;
    case 1: return WS_CF;
    case 2: return WS_ZF;
    case 3: return WS_CF | WS_ZF;
    case 4: return WS_SF;
    case 5: return WS_PF;
    case 6: return WS_SF | WS_OF;
    default: return WS_ZF | WS_SF | WS_OF;
    }
}

std::string cond_expr(unsigned cc) {
    const bool inv = (cc & 1) != 0;
    std::string e;
    switch (cc >> 1) {
    case 0: e = "(fl_ & WS_OF) != 0"; break;
    case 1: e = "(fl_ & WS_CF) != 0"; break;
    case 2: e = "(fl_ & WS_ZF) != 0"; break;
    case 3: e = "(fl_ & (WS_CF | WS_ZF)) != 0"; break;
    case 4: e = "(fl_ & WS_SF) != 0"; break;
    case 5: e = "(fl_ & WS_PF) != 0"; break;
    case 6: e = "((fl_ & WS_SF) != 0) != ((fl_ & WS_OF) != 0)"; break;
    default: e = "((fl_ & WS_ZF) != 0) || (((fl_ & WS_SF) != 0) != ((fl_ & WS_OF) != 0))"; break;
    }
    return inv ? "!(" + e + ")" : e;
}

unsigned disp_bytes(uint8_t mod, uint8_t rm) {
    if (mod == 1) return 1;
    if (mod == 2) return 2;
    if (mod == 0 && rm == 6) return 2;
    return 0;
}

struct InitialMap {
    uint32_t window[16] = {};
    uint32_t size = 0;
    static uint32_t bank_offset(unsigned bank, unsigned mask, unsigned banks) {
        return (((bank & mask) + banks - (mask + 1u)) << 16);
    }
    void build(const std::vector<uint8_t>& rom) {
        size = (uint32_t)rom.size();
        unsigned banks = size >> 16;
        unsigned mask = 0;
        while (mask + 1u < banks) mask = mask * 2u + 1u;
        unsigned mapper = size >= 3 ? rom[size - 3] : 0;
        bool mapper_2003 = mapper != 0 || size > 16u * 1024u * 1024u;
        unsigned last_bank = mapper_2003 ? 1023u : 255u;
        unsigned linear = last_bank >> 4;
        linear &= mapper_2003 ? 63u : 15u;
        for (unsigned w = 4; w < 16; ++w)
            window[w] = bank_offset(linear * 16u + w, mask, banks);
        window[1] = bank_offset(0, mask, banks);
        window[2] = bank_offset(last_bank, mask, banks);
        window[3] = bank_offset(last_bank, mask, banks);
    }
    bool off_of_linear(uint32_t linear, uint32_t& off) const {
        linear &= 0xfffffu;
        if (linear < 0x20000u) return false;
        uint32_t base = window[(linear >> 16) & 15u];
        if (base >= size) return false;
        off = base + (linear & 0xffffu);
        if (off >= size) return false;
        return true;
    }
};

struct Ins {
    uint32_t off = 0, next = 0;
    x86::Insn x;
    bool translatable = true;
    bool falls = true;
    bool has_target = false;
    bool target_dynamic = false;
    uint32_t target_off = 0;
    bool exits_region = false;
    bool end_of_bank = false;
    uint16_t flag_reads = 0, flag_writes = 0;
    uint16_t clocks = 0;          /* exact (or max for branches) incl. prefixes */
    uint16_t clocks_taken = 0, clocks_not_taken = 0;
    bool wait_skip = false;
    uint16_t wait_period = 0;
    int wait_head = -1; /* region index of the wait loop's first instruction */
    bool spin_self = false;
    int region = -1, index = -1, entry = -1;
    bool label = false;
    uint16_t live_out = WS_ARITH;
};

constexpr const char* kUntranslated = "untranslated opcode";

bool is_port_io(uint8_t op) { return (op >= 0xe4 && op <= 0xe7) || (op >= 0xec && op <= 0xef); }

/* A constant port whose access cannot change what the dispatcher checks
 * between two regions (interrupts, mapping, DMA, the next event): the true
 * port stays in the region after it. */
bool quiet_port(unsigned port, bool out) {
    if (port < 0x40 || (port >= 0x4a && port <= 0x52) || (port >= 0x64 && port <= 0x6b) ||
        (port >= 0x80 && port <= 0x9e))
        return true;
    if (port >= 0x40 && port <= 0x47) return true;          /* DMA setup; 0x48 starts it */
    if (port == 0xa2 || (port >= 0xa4 && port <= 0xa7)) return true;  /* timers tick at line ends */
    if (out) return false;
    return (port >= 0xa0 && port <= 0xab) || port == 0xb0 || port == 0xb2 || port == 0xb4 ||
           port == 0xb5 || (port >= 0xc0 && port <= 0xc3);
}

bool quiet_io(const x86::Insn& x) {
    const uint8_t op = x.op;
    if (op < 0xe4 || op > 0xe7) return false;               /* DX ports are only known at run time */
    const bool out = (op & 2) != 0;
    return quiet_port(x.imm[0], out) && (!(op & 1) || quiet_port((x.imm[0] + 1u) & 0xffffu, out));
}

/* A quiet IN whose value only changes at a hardware event: a wait loop may
 * poll it.  Audio read-backs move with the sound clock. */
bool stable_in(const x86::Insn& x) {
    const unsigned first = x.imm[0], last = first + (x.op & 1);
    auto audio = [](unsigned p) {
        return (p >= 0x4a && p <= 0x52) || (p >= 0x64 && p <= 0x6b) || (p >= 0x80 && p <= 0x9e);
    };
    return quiet_io(x) && !audio(first) && !audio(last);
}

class Emitter {
public:
    explicit Emitter(const std::vector<uint8_t>& rom) : rom_(rom) {}
    std::string run(const EmitOptions& opt, EmitStats& stats);
private:
    const std::vector<uint8_t>& rom_;
    InitialMap map_;
    std::map<uint32_t, Ins> all_;
    std::map<uint32_t, Ins> ins_;
    std::vector<std::vector<uint32_t>> region_keys_;
    std::vector<std::pair<uint32_t, int>> entries_; /* off, region */
    std::set<uint32_t> seed_offsets_;
    mutable unsigned temp_ = 0;
    bool port_ = false;
    bool returns_ = false;   /* the region being emitted returns locally */
    std::string tmp() const { char b[16]; snprintf(b, sizeof b, "t%u_", temp_++); return b; }

    bool inside_decoded(uint32_t off) const {
        auto it = all_.upper_bound(off);
        if (it == all_.begin()) return false;
        --it;
        return it->first <= off && off < it->second.next;
    }
    Ins make_ins(uint32_t off, const x86::Insn& x) const;
    void analyze(Ins& in) const;
    void select(const EmitOptions& opt, EmitStats& stats);
    void plan();
    void build_regions();
    void detect_wait_loops();
    void emit_region(std::ostream& o, int r);
    void emit_return_switch(std::ostream& o, int r, const std::vector<size_t>& sites);
    void emit_ins(std::ostream& o, const Ins& in);
    void emit_flags_update(std::ostream& o, const Ins& in, uint16_t need,
                           const std::string& call);

    std::string reg_expr(int r, bool word) const;
    std::string reg_store_stmt(int r, bool word, const std::string& value) const;
    std::string seg_expr(int seg) const;
    std::string offset_expr(const x86::Insn& x) const;
    std::string addr_expr(const x86::Insn& x) const;
    std::string read_rm_expr(const Ins& in, bool word, std::string& pre, std::string& addr) const;
    std::string write_rm_stmt(const Ins& in, bool word, const std::string& value,
                              std::string& addr) const;
    std::string moffs_addr(const Ins& in) const;
    bool default_ss(const x86::Insn& x) const;
    /* True port: a loop that no wait was recognised in still has to let time
     * pass, so each way back spends one unit of fuel; the dispatcher turns an
     * empty tank into one line. */
    std::string back_edge(uint32_t target, uint32_t from) const {
        return port_ && target <= from ? " if (--ws_gen_fuel < 0) { ws_gen_next = -1; goto out; }" : "";
    }
    /* In the port the clocks are written but never read: the compiler drops them. */
    void clock(std::ostream& o, unsigned n) const {
        if (n) o << " budget_ -= " << n << ";";
    }
    void ip_next(std::ostream& o, const Ins& in) const {
        o << " ip_ = (uint16_t)(ip_ + " << unsigned(in.x.len) << "u);";
    }
    std::string target_label(const Ins& in) const;
    int hint_for(uint32_t off) const;
    uint32_t off_of_key(size_t r, size_t i) const { return region_keys_[r][i]; }
};

std::string Emitter::reg_expr(int r, bool word) const {
    static const char* names[8] = {"ax_", "cx_", "dx_", "bx_", "sp_", "bp_", "si_", "di_"};
    if (word) return names[r & 7];
    const char* n = names[r & 3];
    if (r & 4) return std::string("(((uint32_t)") + n + " >> 8) & 0xffu)";
    return std::string("((uint32_t)") + n + " & 0xffu)";
}

std::string Emitter::reg_store_stmt(int r, bool word, const std::string& value) const {
    static const char* names[8] = {"ax_", "cx_", "dx_", "bx_", "sp_", "bp_", "si_", "di_"};
    if (word)
        return std::string(names[r & 7]) + " = (uint16_t)(" + value + ");";
    const char* n = names[r & 3];
    if (r & 4)
        return std::string(n) + " = (uint16_t)((" + n + " & 0x00FFu) | ((uint16_t)((uint8_t)(" + value + ")) << 8));";
    return std::string(n) + " = (uint16_t)((" + n + " & 0xFF00u) | (uint8_t)(" + value + "));";
}

std::string Emitter::seg_expr(int seg) const {
    static const char* names[4] = {"es_", "cs_", "ss_", "ds_"};
    return names[seg & 3];
}

bool Emitter::default_ss(const x86::Insn& x) const {
    if (x.direct) return false;
    return x.rm == 2 || x.rm == 3 || x.rm == 6;
}

std::string Emitter::offset_expr(const x86::Insn& x) const {
    if (x.mod == 3) return "0";
    if (x.direct) return hex16(x.addr16);
    std::string base;
    switch (x.rm) {
    case 0: base = "(uint32_t)bx_ + (uint32_t)si_"; break;
    case 1: base = "(uint32_t)bx_ + (uint32_t)di_"; break;
    case 2: base = "(uint32_t)bp_ + (uint32_t)si_"; break;
    case 3: base = "(uint32_t)bp_ + (uint32_t)di_"; break;
    case 4: base = "(uint32_t)si_"; break;
    case 5: base = "(uint32_t)di_"; break;
    case 6: base = "(uint32_t)bp_"; break;
    default: base = "(uint32_t)bx_"; break;
    }
    if (x.mod == 1 || x.mod == 2)
        base += " + (uint32_t)(int32_t)(" + std::to_string(x.disp) + ")";
    return "(uint16_t)(" + base + ")";
}

std::string Emitter::addr_expr(const x86::Insn& x) const {
    int seg = x.seg >= 0 ? x.seg : (default_ss(x) ? 2 : 3);
    return "ws_gen_addr(" + seg_expr(seg) + ", " + offset_expr(x) + ")";
}

std::string Emitter::read_rm_expr(const Ins& in, bool word, std::string& pre, std::string& addr) const {
    const x86::Insn& x = in.x;
    if (x.mod_is_reg) return "((uint32_t)" + reg_expr(x.rm, word) + ")";
    addr = tmp();
    pre += " const uint32_t " + addr + " = " + addr_expr(x) + ";";
    return std::string(word ? "ws_gen_rd16" : "ws_gen_rd8") + "(ws, " + addr + ")";
}

std::string Emitter::write_rm_stmt(const Ins& in, bool word, const std::string& value,
                                   std::string& addr) const {
    const x86::Insn& x = in.x;
    if (x.mod_is_reg) return reg_store_stmt(x.rm, word, value);
    const std::string at = addr.empty() ? addr_expr(x) : addr;
    return std::string(word ? "ws_gen_wr16" : "ws_gen_wr8") + "(ws, " + at +
           ", (uint" + std::string(word ? "16_t" : "8_t") + ")(" + value + "));";
}

std::string Emitter::moffs_addr(const Ins& in) const {
    int seg = in.x.seg >= 0 ? in.x.seg : 3;
    return "ws_gen_addr(" + seg_expr(seg) + ", " + hex16(in.x.addr16) + ")";
}

std::string Emitter::target_label(const Ins& in) const {
    return "L_" + std::to_string(in.index);
}

int Emitter::hint_for(uint32_t off) const {
    auto it = ins_.find(off);
    if (it == ins_.end() || !it->second.label) return -1;
    return it->second.entry;
}

/* ---- flow, flags, cycles ------------------------------------------------ */

static bool memory_transfer(const x86::Insn& x) {
    return !x.ext && (x.op == 0xa4 || x.op == 0xa5 || x.op == 0xaa || x.op == 0xab);
}

/* REP MOVS / CMPS / STOS / LODS / SCAS (not the port strings INS / OUTS) */
static bool memory_rep(const x86::Insn& x) {
    return x.rep && !x.ext && x.op >= 0xa4 && x.op <= 0xaf && x.op != 0xa8 && x.op != 0xa9;
}

Ins Emitter::make_ins(uint32_t off, const x86::Insn& x) const {
    Ins in;
    in.off = off;
    in.x = x;
    in.next = off + x.len;
    const uint8_t op = x.op;
    /* forms the faithful translator leaves to the interpreter */
    /* the port runs the repeated memory strings as plain loops */
    if ((x.string_op && !(port_ && (memory_rep(x) || memory_transfer(x)))) || op == 0xf4 || op == 0x62)
        in.translatable = false;
    if (op == 0xf4) in.falls = false;
    if ((off & 0xffffu) + x.len >= 0x10000u)
        in.end_of_bank = true;

    auto rel_target = [&](int32_t rel, uint32_t& target) {
        int64_t low = (int64_t)(off & 0xffffu) + (int64_t)x.len + rel;
        if (low < 0 || low > 0xffff) return false;
        target = (off & ~0xffffu) | (uint32_t)low;
        return target < rom_.size();
    };
    auto map_linear_target = [&](uint32_t linear, uint32_t& target) {
        return map_.off_of_linear(linear, target) && target < rom_.size();
    };

    auto relative = [&]() {
        if (!rel_target(x.rel, in.target_off)) in.target_dynamic = true;
        else in.has_target = true;
    };
    auto far = [&]() {
        const uint32_t linear = (((uint32_t)x.far_seg << 4) + x.far_off) & 0xfffffu;
        if (map_linear_target(linear, in.target_off)) in.has_target = true;
        else in.target_dynamic = true;
    };
    auto leave = [&](bool falls) { in.falls = falls; in.exits_region = true; in.target_dynamic = true; };
    switch (x86::flow(x)) {
    case x86::Flow::Jcc:
        in.falls = true;
        if (x.rep) in.translatable = false;
        else relative();
        break;
    case x86::Flow::Loop: in.falls = true; relative(); break;
    case x86::Flow::Jmp:
        in.falls = false;
        relative();
        if (in.has_target && in.target_off == off) in.spin_self = true;
        break;
    case x86::Flow::JmpFar: in.falls = false; in.exits_region = true; far(); break;
    case x86::Flow::CallFar: in.falls = true; in.exits_region = true; far(); break;
    case x86::Flow::Call: in.falls = true; in.exits_region = true; relative(); break;
    case x86::Flow::Ret: case x86::Flow::RetFar: case x86::Flow::Iret: leave(false); break;
    case x86::Flow::Int: leave(true); break; /* the return site is reachable through IRET */
    case x86::Flow::CallInd: case x86::Flow::CallFarInd: leave(true); break;
    case x86::Flow::JmpInd: case x86::Flow::JmpFarInd: leave(false); break;
    default: break;
    }
    /* privileged/control-side effects that end the region */
    /* port: a DX read changes nothing the dispatcher has to see at once */
    if (is_port_io(op) && !(port_ && (quiet_io(x) || op == 0xec || op == 0xed)))
        in.exits_region = true;
    if (op == 0x9d || op == 0xfb || op == 0xcf || op == 0x17) in.exits_region = true;
    if (op == 0x8e && x.reg == 2) in.exits_region = true;
    if (op == 0xf6 || op == 0xf7) {
        if (x.reg == 6 || x.reg == 7) in.exits_region = true; /* div faults jump */
    }
    if (op == 0xce) in.exits_region = true;
    if (in.end_of_bank) { in.falls = false; in.exits_region = true; }
    return in;
}

void Emitter::analyze(Ins& in) const {
    const x86::Insn& x = in.x;
    const uint8_t op = x.op;
    const bool m3 = x.mod_is_reg;
    unsigned clocks = 1;
    uint16_t fr = 0, fw = 0;
    auto alu_flags = [&](unsigned operation) {
        fw = WS_ARITH;
        if (operation == 2 || operation == 3) fr |= WS_CF;
    };

    if (op >= 0xb0 && op <= 0xbf) clocks = 1;
    else if (op >= 0x40 && op <= 0x4f) { clocks = 1; fw = WS_PF | WS_AF | WS_ZF | WS_SF | WS_OF; }
    else if (op >= 0x50 && op <= 0x5f) clocks = 1;
    else if (op >= 0x70 && op <= 0x7f) {
        fr = cond_reads(op & 15);
        in.clocks_not_taken = (uint16_t)(1 + x.seg_prefixes + x.lock_prefixes);
        in.clocks_taken = (uint16_t)(3 + x.seg_prefixes + x.lock_prefixes);
        clocks = in.clocks_taken;
    } else switch (op) {
    case 0x06: case 0x0e: case 0x16: case 0x1e: clocks = 2; break;
    case 0x07: case 0x17: case 0x1f: clocks = 3; break;
    case 0x60: clocks = 9; break;
    case 0x61: clocks = 8; break;
    case 0x27: case 0x2f: clocks = 10; fr = WS_CF | WS_AF | WS_OF; fw = WS_ARITH; break;
    case 0x37: case 0x3f: clocks = 9; fr = WS_AF; fw = WS_CF | WS_AF; break;
    case 0x62: clocks = 13; break;
    case 0xc8: {
        unsigned level = x.imm[2] & 31u;
        clocks = 19 + (level ? (level - 1u) * 4u : 0u);
        break;
    }
    case 0xc9: clocks = 2; break;
    case 0xd4: clocks = 17; fw = WS_ARITH; break;
    case 0xd5: clocks = 6; fw = WS_ARITH; break;
    case 0xd6: clocks = 3; fr = WS_CF; break;
    case 0xd7: clocks = 5; break;
    case 0x9b: clocks = 1; break;
    case 0x68: case 0x6a: clocks = 1; break;
    case 0x69: case 0x6b: clocks = m3 ? 3 : 4; fw = WS_CF | WS_OF; break;
    case 0x9c: clocks = 2; fr = WS_ARITH; break;
    case 0x9d: clocks = 3; fw = WS_ARITH; break;
    case 0x9e: clocks = 4; fw = WS_CF | WS_PF | WS_AF | WS_ZF | WS_SF; break;
    case 0x9f: clocks = 2; fr = WS_CF | WS_PF | WS_AF | WS_ZF | WS_SF; break;
    case 0x86: case 0x87: clocks = m3 ? 3 : 5; break;
    case 0x8d: clocks = 1; break;
    case 0xc4: case 0xc5: clocks = 6; break;
    case 0x8f: clocks = m3 ? 1 : 3; break;
    case 0x04: case 0x05: case 0x0c: case 0x0d:
    case 0x14: case 0x15: case 0x1c: case 0x1d:
    case 0x24: case 0x25: case 0x2c: case 0x2d:
    case 0x34: case 0x35: case 0x3c: case 0x3d:
        clocks = 1;
        if (op >= 0xa8) { /* handled below */ }
        alu_flags((op >> 3) & 7);
        break;
    case 0xa8: case 0xa9: clocks = 1; alu_flags(4); break;
    /* CMPS / SCAS: a repeat with CX = 0 keeps the flags, so they are read too */
    case 0xa6: case 0xa7: case 0xae: case 0xaf: fr = WS_ARITH; fw = WS_ARITH; break;
    case 0xe0: case 0xe1: {
        fr = WS_ZF;
        unsigned extra = 2;
        in.clocks_not_taken = (uint16_t)(1 + extra + x.seg_prefixes + x.lock_prefixes);
        in.clocks_taken = (uint16_t)(1 + 3 + extra + x.seg_prefixes + x.lock_prefixes);
        clocks = in.clocks_taken;
        break;
    }
    case 0xe2: {
        unsigned extra = 1;
        in.clocks_not_taken = (uint16_t)(1 + extra + x.seg_prefixes + x.lock_prefixes);
        in.clocks_taken = (uint16_t)(1 + 3 + extra + x.seg_prefixes + x.lock_prefixes);
        clocks = in.clocks_taken;
        break;
    }
    case 0xe3: {
        in.clocks_not_taken = (uint16_t)(1 + x.seg_prefixes + x.lock_prefixes);
        in.clocks_taken = (uint16_t)(1 + 3 + x.seg_prefixes + x.lock_prefixes);
        clocks = in.clocks_taken;
        break;
    }
    case 0x90: case 0x91: case 0x92: case 0x93:
    case 0x94: case 0x95: case 0x96: case 0x97: clocks = 3; break;
    case 0x98: case 0x99: clocks = 1; break;
    case 0xa0: case 0xa1: case 0xa2: case 0xa3: clocks = 1; break;
    case 0xcc: clocks = 9; fr = WS_ARITH; break;
    case 0xcd: clocks = 10; fr = WS_ARITH; break;
    case 0xce: clocks = 13; fr = WS_OF | WS_ARITH; break;
    case 0xcf: clocks = 13; fw = WS_ARITH; break;
    case 0xc2: case 0xc3: clocks = (op & 8) ? 8 : 6; break;
    case 0xca: case 0xcb: clocks = op == 0xca ? 9 : 8; break;
    case 0xd0: case 0xd1: case 0xd2: case 0xd3:
    case 0xc0: case 0xc1: {
        unsigned operation = x.reg & 7;
        if (op < 0xd0 || op >= 0xd2) clocks = m3 ? 3 : 5;
        else clocks = m3 ? 1 : 3;
        if (operation < 4) {
            fw = WS_CF | WS_OF;
            if (operation == 2 || operation == 3) fr |= WS_CF;
        } else {
            fw = WS_ARITH;
        }
        /* a zero count (CL, or a zero immediate) writes no flag: what was
         * live before stays live */
        if (op == 0xd2 || op == 0xd3 || ((op == 0xc0 || op == 0xc1) && !(x.imm[0] & 31u)))
            fr |= fw;
        break;
    }
    case 0xf6: case 0xf7: {
        unsigned operation = x.reg & 7;
        bool word = (op & 1) != 0;
        if (operation == 4 || operation == 5) { clocks = m3 ? 3 : 4; fw = WS_CF | WS_OF; }
        else if (operation >= 6) {
            clocks = word ? (m3 ? (operation == 6 ? 23 : 24) : (operation == 6 ? 24 : 25))
                          : (m3 ? (operation == 6 ? 15 : 17) : (operation == 6 ? 16 : 18));
            fr = WS_ARITH;
        } else if (operation == 0) { clocks = m3 ? 1 : 2; fw = WS_ARITH; }
        else { clocks = m3 ? 1 : 3; if (operation == 3) fw = WS_ARITH; }
        break;
    }
    case 0xfe: case 0xff: {
        unsigned operation = x.reg & 7;
        bool far = operation == 3 || operation == 5;
        if (far) clocks = operation == 3 ? 12 : 10;
        else if (operation == 2) clocks = m3 ? 5 : 6;
        else if (operation == 4) clocks = m3 ? 4 : 5;
        else if (operation == 6) clocks = m3 ? 1 : 2;
        else clocks = m3 ? 1 : 3;
        if (operation <= 1) fw = WS_PF | WS_AF | WS_ZF | WS_SF | WS_OF;
        break;
    }
    case 0xe4: case 0xe5: case 0xe6: case 0xe7:
    case 0xec: case 0xed: case 0xee: case 0xef: clocks = 6; break;
    case 0xe8: clocks = 5; break;
    case 0xe9: clocks = 4; break;
    case 0x9a: clocks = 10; break;
    case 0xea: clocks = 7; break;
    case 0xeb: clocks = 4; break;
    case 0xf4: clocks = 0; break;
    case 0xf5: clocks = 4; fr = WS_CF; fw = WS_CF; break;
    case 0xf8: clocks = 4; fw = WS_CF; break;
    case 0xf9: clocks = 4; fw = WS_CF; break;
    case 0xfa: case 0xfb: case 0xfc: case 0xfd: clocks = 4; break;
    default: {
        /* the big ModRM groups */
        const bool big = (op <= 0x3d) || (op >= 0x80 && op <= 0x8e) ||
                         (op >= 0xc6 && op <= 0xc7);
        if (big) {
            if ((op >= 0x88 && op <= 0x8c) || op == 0xc6 || op == 0xc7) clocks = 1;
            else if (op == 0x8e) clocks = m3 ? 2 : 3;
            else if ((op < 0x40 && (op & 2)) || op == 0x84 || op == 0x85 || (op >= 0x38 && op <= 0x3b))
                clocks = m3 ? 1 : 2;
            else clocks = m3 ? 1 : 3;
            if (op <= 0x3d && (op & 7) <= 3) alu_flags((op >> 3) & 7);
            else if (op == 0x80 || op == 0x81 || op == 0x82 || op == 0x83)
                alu_flags(x.reg & 7);
            else if (op == 0x84 || op == 0x85) alu_flags(4);
        } else {
            clocks = 1;
        }
        break;
    }
    }
    if ((op <= 0x3d && (op & 7) <= 3) || op == 0x80 || op == 0x81 || op == 0x82 || op == 0x83) {
        /* handled above */
    }
    in.flag_reads = fr;
    in.flag_writes = fw;
    if (!(op >= 0x70 && op <= 0x7f) && !(op >= 0xe0 && op <= 0xe3)) {
        clocks += x.seg_prefixes + x.lock_prefixes;
        in.clocks = (uint16_t)clocks;
        in.clocks_taken = in.clocks_not_taken = in.clocks;
    } else if (!in.spin_self) {
        in.clocks = in.clocks_taken;
    }
    if (in.spin_self) {
        in.clocks = (uint16_t)(4 + x.seg_prefixes + x.lock_prefixes);
        in.clocks_taken = in.clocks_not_taken = in.clocks;
    }
}

/* ---- selection of the coverage heads ----------------------------------- */

void Emitter::select(const EmitOptions& opt, EmitStats& stats) {
    map_.build(rom_);
    /* The instruction heads come from deepeel's coverage only: no reset
     * seed, no flow expansion and no guessed entry from executed bytes. */
    std::vector<uint32_t> seeds = opt.starts;
    std::sort(seeds.begin(), seeds.end());
    seeds.erase(std::unique(seeds.begin(), seeds.end()), seeds.end());
    for (uint32_t off : seeds) {
        if (off >= rom_.size() || inside_decoded(off) || all_.count(off)) continue;
        x86::Insn x;
        if (!x86::decode(rom_.data(), rom_.size(), off, x) || !x.valid) continue;
        Ins in = make_ins(off, x);
        analyze(in);
        all_[off] = in;
        seed_offsets_.insert(off);
    }
    stats.reached = all_.size();
    /* the translated subset (labels and regions work on this map) */
    for (const auto& [off, in] : all_)
        if (in.translatable) ins_[off] = in;
    if (opt.max_instructions && ins_.size() > opt.max_instructions) {
        while (ins_.size() > opt.max_instructions) ins_.erase(std::prev(ins_.end()));
    }
}

void Emitter::plan() {
    /* entries: reset, profile seeds and every static transfer target of the
     * translated subset; fallthrough after a call/int/exit resumes there too */
    auto mark = [&](uint32_t off) {
        auto it = ins_.find(off);
        if (it != ins_.end()) it->second.label = true;
    };
    for (uint32_t off : seed_offsets_) mark(off);
    for (const auto& [off, in] : all_) {
        if (!in.translatable) {
            if (in.falls && !in.end_of_bank) mark(in.next);
            if (in.has_target) mark(in.target_off);
        }
    }
    for (auto& [off, in] : ins_) {
        if (in.has_target) mark(in.target_off);
        if (!in.falls) continue;
        if (in.exits_region) mark(in.next);
    }
    build_regions();
    entries_.clear();
    int global = 0;
    for (size_t r = 0; r < region_keys_.size(); ++r) {
        for (size_t i = 0; i < region_keys_[r].size(); ++i) {
            Ins& in = ins_.at(region_keys_[r][i]);
            if (!in.label) continue;
            in.entry = global++;
            entries_.push_back({region_keys_[r][i], int(r)});
        }
    }
    detect_wait_loops();
}

/* Regions are C functions.  The unit is a run of instructions that fall into
 * each other (a routine, or a piece of one).  Runs that call or jump to each
 * other are gathered first, the transfers inside a loop weighing more, so that
 * a hot CALL and its RET stay in one function with the registers in locals.
 * Address-sorted slices would cut them apart and send every call through the
 * dispatcher.  The cap keeps the generated C compilable. */
void Emitter::build_regions() {
    const size_t cap = 512;
    std::vector<uint32_t> keys;
    keys.reserve(ins_.size());
    for (const auto& [off, in] : ins_) keys.push_back(off);
    std::sort(keys.begin(), keys.end());

    std::vector<std::vector<uint32_t>> runs;
    std::unordered_map<uint32_t, size_t> run_of;
    for (size_t k = 0; k < keys.size(); ++k) {
        const uint32_t off = keys[k];
        bool joins = !runs.empty() && runs.back().size() < cap &&
                     (off >> 16) == (runs.back().front() >> 16);
        if (joins) {
            const Ins& p = ins_.at(keys[k - 1]);
            joins = p.falls && p.next == off;
        }
        if (!joins) runs.emplace_back();
        runs.back().push_back(off);
        run_of[off] = runs.size() - 1;
    }

    /* loop depth from the backward branches */
    std::vector<int> depth(keys.size() + 1, 0);
    for (size_t k = 0; k < keys.size(); ++k) {
        const Ins& in = ins_.at(keys[k]);
        const uint8_t op = in.x.op;
        if (!in.has_target || op == 0xe8 || op == 0x9a || in.target_off > keys[k] ||
            keys[k] - in.target_off > 0x1000)
            continue;
        const size_t from = size_t(std::lower_bound(keys.begin(), keys.end(), in.target_off) - keys.begin());
        depth[from]++;
        depth[k + 1]--;
    }
    std::map<std::pair<size_t, size_t>, uint64_t> edges;
    int level = 0;
    for (size_t k = 0; k < keys.size(); ++k) {
        level += depth[k];
        const Ins& in = ins_.at(keys[k]);
        if (!in.has_target) continue;
        const auto to = run_of.find(in.target_off);
        const size_t from = run_of.at(keys[k]);
        if (to == run_of.end() || to->second == from ||
            (in.target_off >> 16) != (keys[k] >> 16))
            continue;
        edges[std::minmax(from, to->second)] += uint64_t(1) << (3 * std::min(level, 4));
    }

    std::vector<std::pair<uint64_t, std::pair<size_t, size_t>>> order;
    for (const auto& [pair, weight] : edges) order.push_back({weight, pair});
    std::stable_sort(order.begin(), order.end(),
                     [](const auto& a, const auto& b) { return a.first > b.first; });
    std::vector<size_t> parent(runs.size()), size(runs.size());
    for (size_t i = 0; i < runs.size(); ++i) { parent[i] = i; size[i] = runs[i].size(); }
    auto root = [&](size_t i) {
        while (parent[i] != i) i = parent[i] = parent[parent[i]];
        return i;
    };
    for (const auto& [weight, pair] : order) {
        const size_t a = root(pair.first), b = root(pair.second);
        if (a == b || size[a] + size[b] > cap) continue;
        parent[std::max(a, b)] = std::min(a, b);
        size[std::min(a, b)] += size[std::max(a, b)];
    }

    /* clusters in address order, small neighbours sharing a function */
    std::map<size_t, std::vector<uint32_t>> clusters;
    for (size_t i = 0; i < runs.size(); ++i) {
        auto& c = clusters[root(i)];
        c.insert(c.end(), runs[i].begin(), runs[i].end());
    }
    for (auto& [id, cluster] : clusters) {
        const bool joins = !region_keys_.empty() && region_keys_.back().size() + cluster.size() <= cap &&
                           (cluster.front() >> 16) == (region_keys_.back().front() >> 16);
        if (!joins) region_keys_.emplace_back();
        auto& region = region_keys_.back();
        region.insert(region.end(), cluster.begin(), cluster.end());
    }
    for (size_t r = 0; r < region_keys_.size(); ++r) {
        auto& region = region_keys_[r];
        std::sort(region.begin(), region.end());
        for (size_t i = 0; i < region.size(); ++i) {
            Ins& in = ins_.at(region[i]);
            in.region = int(r);
            in.index = int(i);
        }
        ins_.at(region.front()).label = true;
    }
}

void Emitter::detect_wait_loops() {
    for (size_t r = 0; r < region_keys_.size(); ++r) {
        auto& keys = region_keys_[r];
        for (size_t bi = 0; bi < keys.size(); ++bi) {
            Ins& br = ins_.at(keys[bi]);
            const uint8_t op = br.x.op;
            if (!(op >= 0x70 && op <= 0x7f)) continue;
            if (!br.has_target) continue;
            unsigned period = br.clocks_taken;
            const int hi = m0::patterns::region_wait(ins_, keys, int(r), int(bi), br.target_off, [&](const Ins& b) {
                if (b.exits_region || b.end_of_bank) return false;
                period += b.clocks;
                const auto& x = b.x;
                const unsigned op = x.op;
                if (op == 0xe4 || op == 0xe5) return stable_in(x);
                if (op == 0xec || op == 0xed) return port_;
                if (op == 0x8a || op == 0x8b) return !x.mod_is_reg && x.direct;
                if (op >= 0x80 && op <= 0x83) {
                    const unsigned group = x.reg & 7;
                    return group == 7 || ((group == 1 || group == 4) && x.mod_is_reg);
                }
                // AND/OR with ModRM: never skip a memory destination.
                if ((op >= 0x20 && op <= 0x23) || (op >= 8 && op <= 11)) return x.mod_is_reg;
                if (op == 0xf6 || op == 0xf7) return (x.reg & 7) == 0;
                return op == 0xa0 || op == 0xa1 || (op >= 0xb0 && op <= 0xbf) ||
                       (op >= 0x38 && op <= 0x3d) || op == 0x84 || op == 0x85 ||
                       op == 0xa8 || op == 0xa9 || op == 0x24 || op == 0x25 ||
                       op == 0x0c || op == 0x0d || op == 0x90 || op == 0x9b;
            });
            m0::patterns::record("V30MZ", r, keys[bi], br.target_off,
                                 hi < 0 ? m0::patterns::Kind::none : m0::patterns::Kind::wait_event,
                                 "common", "unsafe region or instruction");
            if (hi < 0 || period > 0xffff) continue;
            br.wait_skip = true;
            br.wait_head = hi;
            br.wait_period = (uint16_t)period;
        }
    }
}

void Emitter::emit_region(std::ostream& o, int r) {
    const auto& keys = region_keys_[size_t(r)];
    const size_t n = keys.size();
    /* block heads and their worst-case cycle lengths: the budget check sits
     * at every head/loop entry, and guarantees that no instruction of the
     * block crosses the next hardware event */
    /* A coverage names every executed instruction as an entry.  Only the
     * targets of the region's own gotos and the points after a transfer or
     * an exit start a block; the dispatcher reaches the other entries through
     * a stub that checks the rest of their block. */
    std::vector<bool> head(n, false), join(n, false);
    for (size_t i = 0; i < n; ++i) {
        const Ins& in = ins_.at(keys[i]);
        if (!in.has_target) continue;
        auto hit = ins_.find(in.target_off);
        if (hit != ins_.end() && hit->second.region == r) join[size_t(hit->second.index)] = true;
    }
    head[0] = true;
    for (size_t i = 1; i < n; ++i) {
        const Ins& in = ins_.at(keys[i]);
        const Ins& prev = ins_.at(keys[i - 1]);
        const uint8_t pop = prev.x.op;
        bool control = prev.exits_region || !prev.falls || prev.has_target ||
                       (pop >= 0x70 && pop <= 0x7f) || (pop >= 0xe0 && pop <= 0xe3) ||
                       (pop == 0xff && (prev.x.reg >= 2 && prev.x.reg <= 5));
        if (join[i] || control || prev.next != keys[i]) head[i] = true;
    }
    /* split long straight runs so a near-event fallback interprets only a
     * few instructions */
    {
        size_t start = 0;
        while (start < n) {
            size_t end = start + 1;
            unsigned sum = ins_.at(keys[start]).clocks;
            while (end < n && !head[end]) {
                unsigned c = ins_.at(keys[end]).clocks;
                if (sum + c > 32u) { head[end] = true; break; }
                sum += c;
                ++end;
            }
            start = end;
        }
    }
    /* rest[i]: worst-case cycles from instruction i to the end of its block */
    std::vector<unsigned> rest(n, 0);
    for (size_t i = n; i-- > 0;)
        rest[i] = ins_.at(keys[i]).clocks + (i + 1 < n && !head[i + 1] ? rest[i + 1] : 0u);
    /* flags liveness per block: every exit (the budget check at the next
     * head, a transfer, an I/O exit) leaves all flags live */
    for (size_t start = 0; start < n; ) {
        size_t end = start + 1;
        while (end < n && !head[end]) ++end;
        uint16_t live = WS_ARITH;
        for (size_t k = end; k-- > start; ) {
            Ins& in = ins_.at(keys[k]);
            std::ostringstream probe;
            emit_ins(probe, in);
            if (probe.str().find(kUntranslated) != std::string::npos) in.flag_reads = WS_ARITH;
            in.live_out = live;
            live = (uint16_t)(in.flag_reads | (live & (uint16_t)~in.flag_writes));
        }
        start = end;
    }

    /* the return sites of the region's calls, by cartridge offset */
    std::vector<size_t> sites;
    returns_ = false;
    bool returns = false;
    {
        for (size_t i = 0; i + 1 < n; ++i) {
            const Ins& in = ins_.at(keys[i]);
            const bool call = (!in.x.ext && in.x.op == 0xe8) || (in.x.op == 0xff && in.x.reg == 2);
            if (call && keys[i + 1] == in.next && ins_.at(keys[i + 1]).label) sites.push_back(i + 1);
        }
        if (!sites.empty())
            for (size_t i = 0; i < n; ++i) {
                const uint8_t op = ins_.at(keys[i]).x.op;
                if (op == 0xc2 || op == 0xc3) returns = true;
            }
        returns_ = returns;
    }

    o << "\nstatic void r_" << r << "(Ws *ws, int32_t budget, unsigned entry, "
      << "WsLineSink sink, void *context) {\n"
      << "    (void)budget; (void)entry; (void)sink; (void)context;\n"
      << "    uint16_t ax_ = ws->reg[0], cx_ = ws->reg[1], dx_ = ws->reg[2], bx_ = ws->reg[3];\n"
      << "    uint16_t sp_ = ws->reg[4], bp_ = ws->reg[5], si_ = ws->reg[6], di_ = ws->reg[7];\n"
      << "    uint16_t cs_ = ws->cs, ip_ = ws->ip, ds_ = ws->ds, es_ = ws->es, ss_ = ws->ss;\n"
      << "    uint16_t fl_ = ws->flags;\n"
      << "    int32_t budget_ = budget;\n"
      << "    int32_t mark_ = budget;\n"
      << (returns ? "    uint16_t ret_from_ = 0; uint32_t ret_off_ = 0;\n" : "")
      << "    (void)cx_; (void)dx_; (void)bx_; (void)bp_; (void)si_; (void)di_;\n"
      << "    (void)cs_; (void)ip_; (void)ds_; (void)es_; (void)ss_; (void)fl_;\n"
      << "    (void)mark_; (void)budget_;\n";
    /* a wait may only skip laps after its body ran here: an interrupt between
     * the body's read and the branch (then resumed at the branch) leaves a
     * stale condition */
    for (size_t i = 0; i < n; ++i) {
        const Ins& in = ins_.at(keys[i]);
        if (in.wait_skip) o << "    int lap_" << in.index << "_ = 0;\n";
    }
    o << "    switch (entry) {\n";
    for (size_t i = 0; i < n; ++i) {
        const Ins& in = ins_.at(keys[i]);
        if (in.label) o << "    case " << in.index << (head[i] || port_ ? ": goto L_" : ": goto E_") << in.index << ";\n";
    }
    o << "    default: return;\n    }\n";
        for (size_t i = 0; i < n; ++i) {
            const Ins& in = ins_.at(keys[i]);
            if (in.label && !head[i] && !port_)
                o << "E_" << in.index << ":\n    if (budget_ < " << rest[i]
                  << ") { ws_gen_status = 1; ws_gen_next = -1; goto out; }\n    goto L_" << in.index << ";\n";
        }
    for (size_t i = 0; i < n; ++i) {
        const Ins& in = ins_.at(keys[i]);
        if (in.label || join[i]) o << "L_" << in.index << ":\n";
        for (size_t k = i; k < n; ++k) {
            const Ins& br = ins_.at(keys[k]);
            if (br.wait_skip && br.wait_head == int(i)) o << "    lap_" << br.index << "_ = 1;\n";
        }
        if (head[i] && !port_) {
            o << "    if (budget_ < " << rest[i]
              << ") { ws_gen_status = 1; ws_gen_next = -1; goto out; }\n";
        }
        emit_ins(o, in);
        if (in.falls && (i + 1 >= n || keys[i + 1] != in.next))   /* INTO falls on one side */
            o << "    ws_gen_next = -1; goto out;\n";
    }
    if (returns) emit_return_switch(o, r, sites);
    o << "out:\n"
      << "    WS_GEN_SPEND();\n"
      << "    ws->reg[0] = ax_; ws->reg[1] = cx_; ws->reg[2] = dx_; ws->reg[3] = bx_;\n"
      << "    ws->reg[4] = sp_; ws->reg[5] = bp_; ws->reg[6] = si_; ws->reg[7] = di_;\n"
      << "    ws->cs = cs_; ws->ip = ip_; ws->ds = ds_; ws->es = es_; ws->ss = ss_;\n"
      << "    ws->flags = fl_;\n"
      << "}\n";
}

/* A near return: the same code segment, so inside one linear window the new IP
 * moves the cartridge offset by as much as it moves itself.  A return to one of
 * the region's call sites stays in C; anything else leaves to the dispatcher. */
void Emitter::emit_return_switch(std::ostream& o, int r, const std::vector<size_t>& sites) {
    const auto& keys = region_keys_[size_t(r)];
    o << "ret:\n"
      << "    if (((((uint32_t)cs_ << 4) + ip_) ^ (((uint32_t)cs_ << 4) + ret_from_)) & 0xF0000u) { ws_gen_next = -1; goto out; }\n"
      << "    switch (ret_off_ + (uint32_t)((int32_t)ip_ - (int32_t)ret_from_)) {\n";
    for (size_t i : sites) o << "    case " << hex32(keys[i]) << ": goto L_" << i << ";\n";
    o << "    default: ws_gen_next = -1; goto out;\n    }\n";
}

void Emitter::emit_ins(std::ostream& o, const Ins& in) {
    const x86::Insn& x = in.x;
    const uint8_t op = x.op;
    const bool m3 = x.mod_is_reg;
    const bool word = (op & 1) != 0;
    const uint16_t need = (uint16_t)(in.flag_writes & in.live_out);
    unsigned clocks = in.clocks;

    auto alu = [&](unsigned operation, bool w, const std::string& lexpr,
                   const std::string& rexpr, auto storeFn) {
        std::string l = tmp(), r = tmp(), raw = tmp(), res = tmp();
        o << "    { uint32_t " << l << " = (uint32_t)(" << lexpr << ");"
          << " uint32_t " << r << " = (uint32_t)(" << rexpr << ");";
        const unsigned mask = w ? 0xffffu : 0xffu;
        if (operation == 1 || operation == 4 || operation == 6) {
            const char opc = operation == 1 ? '|' : operation == 4 ? '&' : '^';
            o << " uint32_t " << res << " = (" << l << " " << opc << " " << r << ") & " << hex32(mask) << ";";
            if (need)
                o << " fl_ = ws_gen_flags_logic(fl_, " << res << ", " << (w ? "true" : "false")
                  << ", " << need << "u);";
        } else {
            const bool sub = operation == 3 || operation == 5 || operation == 7;
            const std::string cin = (operation == 2 || operation == 3)
                                        ? "((fl_ & WS_CF) ? 1u : 0u)" : "0u";
            o << " uint32_t " << raw << " = " << (sub ? "(" + l + " - " + r + " - " + cin + ")"
                                                      : "(" + l + " + " + r + " + " + cin + ")") << ";"
              << " uint32_t " << res << " = " << raw << " & " << hex32(mask) << ";";
            if (need)
                o << " fl_ = ws_gen_flags_add(fl_, " << l << ", " << r << ", " << raw << ", "
                  << (w ? "true" : "false") << ", " << (sub ? "true" : "false") << ", 0u, "
                  << need << "u);";
        }
        storeFn(res);
        o << " }\n";
    };
    auto emit_read_rm = [&](bool w, std::string& pre, std::string& addr) {
        pre.clear();
        addr.clear();
        std::string expr = read_rm_expr(in, w, pre, addr);
        if (!pre.empty()) o << "   " << pre << "\n";
        return expr;
    };
    auto store_value = [&](bool w, const std::string& value, std::string& addr) {
        std::string a = addr;
        o << "    " << write_rm_stmt(in, w, value, a) << "\n";
    };
    auto do_push = [&](const std::string& valueExpr) {
        std::string v = tmp();
        o << "    { uint16_t " << v << " = (uint16_t)(" << valueExpr << ");"
          << " ws_gen_push16(ws, &sp_, ss_, " << v << "); }\n";
    };
    auto clocks_line = [&](unsigned n) {
        if (n) o << " budget_ -= " << n << ";";
    };
    auto finish = [&](bool exit = false) {
        clock(o, clocks);
        ip_next(o, in);
        if (exit) o << " goto out;\n"; else o << "\n";
    };
    auto exit_now = [&](int hint) {
        o << " ws_gen_next = " << hint << "; goto out;\n";
    };
    auto emit_jump_taken = [&](int32_t rel, bool local_ok, uint32_t target_off,
                               unsigned nclocks) {
        /* ip was advanced to next before this; target = next + rel */
        clock(o, nclocks);
        o << " ip_ = (uint16_t)(ip_ + " << in.x.len << "u);";
        if (local_ok) {
            o << " ip_ = (uint16_t)(ip_ + (" << rel << ")); goto " << target_label(ins_.at(target_off)) << ";\n";
        } else {
            o << " ip_ = (uint16_t)(ip_ + (" << rel << ")); ws_gen_next = " << hint_for(target_off)
              << "; goto out;\n";
        }
    };

    /* ---- moves and simple 8/16-bit forms ------------------------------- */
    if (op >= 0xb0 && op <= 0xb7) {
        o << "    " << reg_store_stmt(op - 0xb0, false, std::to_string(x.imm[0]) + "u") << "\n";
        finish();
        return;
    }
    if (op >= 0xb8 && op <= 0xbf) {
        o << "    " << reg_store_stmt(op - 0xb8, true, std::to_string(x.imm_val & 0xffffu) + "u") << "\n";
        finish();
        return;
    }
    if (op >= 0x40 && op <= 0x4f) {
        const int r = op & 7;
        const bool dec = (op & 8) != 0;
        std::string l = tmp(), raw = tmp(), res = tmp();
        o << "    { uint32_t " << l << " = (uint32_t)" << reg_expr(r, true) << ";"
          << " uint32_t " << raw << " = " << l << (dec ? " - 1u;" : " + 1u;")
          << " uint32_t " << res << " = " << raw << " & 0xFFFFu;";
        if (need)
            o << " fl_ = ws_gen_flags_add(fl_, " << l << ", 1u, " << raw << ", true, "
              << (dec ? "true" : "false") << ", 0u, " << need << "u);";
        o << " " << reg_store_stmt(r, true, res) << " }\n";
        finish();
        return;
    }
    if (op >= 0x50 && op <= 0x57) {
        std::string v = tmp();
        o << "    { uint16_t " << v << " = (uint16_t)" << reg_expr(op - 0x50, true) << ";"
          << " ws_gen_push16(ws, &sp_, ss_, " << v << "); }\n";
        finish();
        return;
    }
    if (op >= 0x58 && op <= 0x5f) {
        const int r = op - 0x58;
        std::string v = tmp();
        o << "    { uint16_t " << v << " = ws_gen_pop16(ws, &sp_, ss_);"
          << " " << reg_store_stmt(r, true, v) << " }\n";
        finish();
        return;
    }
    if (op >= 0x90 && op <= 0x97) {
        const int r = op & 7;
        std::string v = tmp(), a = tmp();
        o << "    { uint16_t " << v << " = ax_; ax_ = " << reg_expr(r, true)
          << "; " << reg_store_stmt(r, true, v) << " }\n";
        (void)a;
        finish();
        return;
    }
    if (op == 0x98) {
        o << "    ax_ = (ax_ & 0x80u) ? (uint16_t)(ax_ | 0xFF00u) : (uint16_t)(ax_ & 0x00FFu);\n";
        finish(); return;
    }
    if (op == 0x99) {
        o << "    dx_ = (ax_ & 0x8000u) ? 0xFFFFu : 0u;\n";
        finish(); return;
    }
    if (op == 0x9b) { finish(); return; }
    if (op == 0xd6) {
        o << "    " << reg_store_stmt(0, false, "(fl_ & WS_CF) ? 255u : 0u") << "\n";
        finish(); return;
    }
    if (op == 0xd7) {
        int seg = x.seg >= 0 ? x.seg : 3;
        o << "    { uint16_t t_ = (uint16_t)(bx_ + (ax_ & 0xFFu));"
          << " ax_ = (uint16_t)((ax_ & 0xFF00u) | ws_gen_rd8(ws, ws_gen_addr("
          << seg_expr(seg) << ", t_))); }\n";
        finish(); return;
    }
    if (op >= 0xa0 && op <= 0xa3) {
        const std::string at = moffs_addr(in);
        const bool w = (op & 1) != 0;
        if (op & 2) {
            std::string v = tmp();
            o << "    { uint32_t " << v << " = (uint32_t)" << reg_expr(0, w) << ";"
              << " " << (w ? "ws_gen_wr16" : "ws_gen_wr8") << "(ws, " << at << ", "
              << (w ? "(uint16_t)" : "(uint8_t)") << v << "); }\n";
        } else {
            std::string v = tmp();
            o << "    { uint32_t " << v << " = " << (w ? "ws_gen_rd16" : "ws_gen_rd8")
              << "(ws, " << at << "); " << reg_store_stmt(0, w, v) << " }\n";
        }
        finish(); return;
    }
    if (op == 0x68 || op == 0x6a) {
        uint16_t v = op == 0x68 ? (uint16_t)x.imm_val
                                : (uint16_t)(int16_t)(int8_t)x.imm[0];
        do_push(std::to_string(v) + "u");
        finish(); return;
    }
    if (op == 0x69 || op == 0x6b) {
        std::string pre, addr;
        std::string expr = emit_read_rm(true, pre, addr);
        int32_t imm = op == 0x69 ? (int32_t)(int16_t)(x.imm_val & 0xffffu)
                                 : (int32_t)(int8_t)x.imm[0];
        const int r = x.reg & 7;
        std::string v = tmp(), prod = tmp();
        o << "    { int32_t " << v << " = (int32_t)(int16_t)" << expr << ";"
          << " int32_t " << prod << " = " << v << " * (int32_t)(" << imm << ");";
        if (need)
            o << " fl_ = ws_gen_flags_mul(fl_, " << prod << " < -32768 || " << prod << " > 32767, "
              << need << "u);";
        o << " " << reg_store_stmt(r, true, prod) << " }\n";
        finish(); return;
    }
    if (op == 0x06 || op == 0x0e || op == 0x16 || op == 0x1e) {
        int seg = op == 0x06 ? 0 : op == 0x0e ? 1 : op == 0x16 ? 2 : 3;
        do_push(seg_expr(seg));
        finish(); return;
    }
    if (op == 0x07 || op == 0x17 || op == 0x1f) {
        int seg = op == 0x07 ? 0 : op == 0x17 ? 2 : 3;
        std::string v = tmp();
        o << "    { uint16_t " << v << " = ws_gen_pop16(ws, &sp_, ss_); "
          << seg_expr(seg) << " = " << v << "; }\n";
        if (seg == 2) {
            o << "    ws->stack_shadow = true;\n";
            clock(o, clocks); ip_next(o, in); exit_now(-1); return;
        }
        finish(); return;
    }
    if (op == 0xf5) {
        o << "    fl_ ^= WS_CF;\n";
        finish(); return;
    }
    if (op == 0xf8) { o << "    fl_ &= (uint16_t)~WS_CF;\n"; finish(); return; }
    if (op == 0xf9) { o << "    fl_ |= WS_CF;\n"; finish(); return; }
    if (op == 0xfa) { o << "    fl_ &= (uint16_t)~WS_IF;\n"; finish(); return; }
    if (op == 0xfb) {
        o << "    { bool sh_ = !(fl_ & WS_IF); fl_ |= WS_IF; ws->irq_shadow = sh_; }\n";
        clock(o, clocks); ip_next(o, in); exit_now(-1); return;
    }
    if (op == 0xfc) { o << "    fl_ &= (uint16_t)~WS_DF;\n"; finish(); return; }
    if (op == 0xfd) { o << "    fl_ |= WS_DF;\n"; finish(); return; }
    /* ---- ALU groups ---------------------------------------------------- */
    if (op <= 0x3b && (op & 7) <= 3 && op != 0x06 && op != 0x07 && op != 0x0e &&
        op != 0x16 && op != 0x17 && op != 0x1e && op != 0x1f &&
        op != 0x26 && op != 0x27 && op != 0x2e && op != 0x2f &&
        op != 0x36 && op != 0x37 && op != 0x3e && op != 0x3f) {
        const unsigned operation = (op >> 3) & 7;
        const bool w = (op & 1) != 0;
        const bool dst_rm = (op & 2) == 0;
        std::string pre, addr;
        std::string rm = emit_read_rm(w, pre, addr);
        std::string reg = reg_expr(x.reg, w);
        if (dst_rm) {
            alu(operation, w, rm, reg, [&](const std::string& res) {
                if (operation != 7) o << " " << write_rm_stmt(in, w, res, addr);
            });
        } else {
            alu(operation, w, reg, rm, [&](const std::string& res) {
                if (operation != 7) o << " " << reg_store_stmt(x.reg, w, res);
            });
        }
        finish(); return;
    }
    if ((op >= 0x04 && op <= 0x05) || (op >= 0x0c && op <= 0x0d) ||
        (op >= 0x14 && op <= 0x15) || (op >= 0x1c && op <= 0x1d) ||
        (op >= 0x24 && op <= 0x25) || (op >= 0x2c && op <= 0x2d) ||
        (op >= 0x34 && op <= 0x35) || (op >= 0x3c && op <= 0x3d) ||
        op == 0xa8 || op == 0xa9) {
        const bool w = (op & 1) != 0;
        const unsigned operation = op >= 0xa8 ? 4 : (unsigned)((op >> 3) & 7);
        const uint32_t imm = w ? (x.imm_val & 0xffffu) : x.imm[0];
        const std::string left = reg_expr(0, w);
        const bool store = operation != 7 && op < 0xa8;
        alu(operation, w, left, std::to_string(imm) + "u", [&](const std::string& res) {
            if (store) o << " " << reg_store_stmt(0, w, res);
        });
        finish(); return;
    }
    if (op == 0x80 || op == 0x81 || op == 0x82 || op == 0x83) {
        const bool w = (op & 1) != 0;
        const unsigned operation = x.reg & 7;
        uint32_t imm = (op == 0x81) ? (x.imm_val & 0xffffu) : x.imm[0];
        if (op == 0x83 && imm >= 128) imm |= 0xff00u;
        std::string pre, addr;
        std::string rm = emit_read_rm(w, pre, addr);
        alu(operation, w, rm, std::to_string(imm) + "u", [&](const std::string& res) {
            if (operation != 7) o << " " << write_rm_stmt(in, w, res, addr);
        });
        finish(); return;
    }
    if (op == 0x84 || op == 0x85) {
        const bool w = (op & 1) != 0;
        std::string pre, addr;
        std::string rm = emit_read_rm(w, pre, addr);
        std::string reg = reg_expr(x.reg, w);
        alu(4, w, rm, reg, [&](const std::string&) {});
        finish(); return;
    }
    if (op == 0x86 || op == 0x87) {
        const bool w = (op & 1) != 0;
        std::string pre, addr;
        std::string rm = emit_read_rm(w, pre, addr);
        std::string old = tmp(), regv = tmp();
        o << "    { uint32_t " << old << " = (uint32_t)(" << rm << ");"
          << " uint32_t " << regv << " = (uint32_t)(" << reg_expr(x.reg, w) << ");"
          << " " << write_rm_stmt(in, w, regv, addr)
          << " " << reg_store_stmt(x.reg, w, old) << " }\n";
        finish(); return;
    }
    if (op == 0x88 || op == 0x89 || op == 0x8a || op == 0x8b) {
        const bool w = (op & 1) != 0;
        if (op == 0x88 || op == 0x89) {
            std::string addr;
            o << "    " << write_rm_stmt(in, w, reg_expr(x.reg, w), addr) << "\n";
        } else {
            std::string pre, addr;
            std::string rm = emit_read_rm(w, pre, addr);
            o << "    " << reg_store_stmt(x.reg, w, rm) << "\n";
        }
        finish(); return;
    }
    if (op == 0xc6 || op == 0xc7) {
        const bool w = (op & 1) != 0;
        uint32_t imm = w ? (x.imm_val & 0xffffu) : x.imm[0];
        std::string addr;
        o << "    " << write_rm_stmt(in, w, std::to_string(imm) + "u", addr) << "\n";
        finish(); return;
    }
    if (op == 0x8c || op == 0x8e) {
        if (op == 0x8c) {
            std::string addr;
            o << "    " << write_rm_stmt(in, true, seg_expr(x.reg), addr) << "\n";
            finish(); return;
        }
        std::string pre, addr;
        std::string rm = emit_read_rm(true, pre, addr);
        o << "    " << seg_expr(x.reg) << " = (uint16_t)(" << rm << ");\n";
        if (x.reg == 2) {
            o << "    ws->stack_shadow = true;\n";
            clock(o, clocks); ip_next(o, in); exit_now(-1); return;
        }
        finish(); return;
    }
    if (op == 0x8d) {
        o << "    " << reg_store_stmt(x.reg, true, offset_expr(x)) << "\n";
        finish(); return;
    }
    if (op == 0xc4 || op == 0xc5) {
        std::string at = tmp(), regv = tmp(), segv = tmp();
        o << "    { uint32_t " << at << " = " << addr_expr(x) << ";"
          << " uint16_t " << regv << " = ws_gen_rd16(ws, " << at << ");"
          << " uint16_t " << segv << " = ws_gen_rd16(ws, " << at << " + 2u);"
          << " " << reg_store_stmt(x.reg, true, regv)
          << " " << seg_expr(op == 0xc4 ? 0 : 3) << " = " << segv << "; }\n";
        finish(); return;
    }
    if (op == 0x8f) {
        const bool w = true;
        std::string saved, addr;
        if (!m3) { saved = tmp(); o << "    const uint32_t " << saved << " = " << addr_expr(x) << ";\n"; }
        std::string v = tmp();
        o << "    { uint16_t " << v << " = ws_gen_pop16(ws, &sp_, ss_);"
          << " " << write_rm_stmt(in, w, v, saved) << " }\n";
        finish(); return;
    }
    if (op == 0x9c) { /* pushf */
        std::string v = tmp();
        o << "    { uint16_t " << v << " = (uint16_t)(fl_ | WS_FLAGS_FIXED);"
          << " ws_gen_push16(ws, &sp_, ss_, " << v << "); }\n";
        finish(); return;
    }
    if (op == 0x9d) { /* popf */
        std::string v = tmp(), inf = tmp();
        o << "    { uint16_t " << v << " = ws_gen_pop16(ws, &sp_, ss_);"
          << " uint16_t " << inf << " = (uint16_t)(((" << v << " & WS_FLAGS_WRITABLE) | WS_FLAGS_FIXED));"
          << " bool irq_ = !(fl_ & WS_IF) && (" << inf << " & WS_IF);"
          << " fl_ = " << inf << "; ws->irq_shadow = irq_; }\n";
        clock(o, clocks); ip_next(o, in); exit_now(-1); return;
    }
    if (op == 0x9e) { /* sahf */
        o << "    fl_ = (uint16_t)((fl_ & ~0xFFu) | ((uint16_t)((ax_ >> 8) & 0xFFu) & 0xD5u) | 2u);\n";
        finish(); return;
    }
    if (op == 0x9f) { /* lahf */
        o << "    " << reg_store_stmt(4, false, "(fl_ | WS_FLAGS_FIXED)") << "\n";
        finish(); return;
    }
    if (op == 0x60 || op == 0x61) {
        if (op == 0x60) { /* pusha */
            std::string orig = tmp();
            o << "    { uint16_t " << orig << " = sp_;\n";
            const char* names[8] = {"ax_", "cx_", "dx_", "bx_", "sp_", "bp_", "si_", "di_"};
            for (int r = 0; r < 8; ++r) {
                std::string v = tmp();
                o << "      { uint16_t " << v << " = " << (r == 4 ? orig : names[r])
                  << "; ws_gen_push16(ws, &sp_, ss_, " << v << "); }\n";
            }
            o << "    }\n";
        } else { /* popa */
            o << "    {\n";
            for (int r = 7; r >= 0; --r) {
                std::string v = tmp();
                o << "      { uint16_t " << v << " = ws_gen_pop16(ws, &sp_, ss_);";
                if (r != 4) o << " " << reg_store_stmt(r, true, v);
                o << " }\n";
            }
            o << "    }\n";
        }
        finish(); return;
    }
    if (op == 0xc8) { /* enter */
        unsigned size = x.imm[0] | (unsigned)x.imm[1] << 8;
        unsigned level = x.imm[2] & 31u;
        o << "    ws_gen_enter_frame(ws, &sp_, &bp_, ss_, " << size << "u, " << level << "u);\n";
        finish(); return;
    }
    if (op == 0xc9) { /* leave */
        std::string v = tmp();
        o << "    { sp_ = bp_; uint16_t " << v << " = ws_gen_pop16(ws, &sp_, ss_); bp_ = "
          << v << "; }\n";
        finish(); return;
    }
    if (op == 0x27 || op == 0x2f || op == 0x37 || op == 0x3f) {
        bool subtract = (op & 8) != 0;
        bool ascii = (op & 16) != 0;
        o << "    ws_gen_decimal(&fl_, &ax_, " << (subtract ? "true" : "false") << ", "
          << (ascii ? "true" : "false") << ");\n";
        finish(); return;
    }
    if (op == 0xd4) { /* aam */
        std::string al = tmp(), axv = tmp();
        o << "    { unsigned " << al << " = ax_ & 0xFFu; ax_ = (uint16_t)(((" << al << " / 10u) << 8) | ("
          << al << " % 10u)); unsigned " << axv << " = ax_;";
        if (need) o << " fl_ = ws_gen_flags_logic(fl_, " << axv << ", true, " << need << "u);";
        o << " }\n";
        finish(); return;
    }
    if (op == 0xd5) { /* aad */
        std::string al = tmp(), ah = tmp(), axv = tmp();
        o << "    { unsigned " << al << " = ax_ & 0xFFu; unsigned " << ah
          << " = (ax_ >> 8) & 0xFFu; ax_ = (uint16_t)((" << al << " + " << ah << " * 10u) & 255u);"
          << " unsigned " << axv << " = ax_;";
        if (need) o << " fl_ = ws_gen_flags_logic(fl_, " << axv << ", false, " << need << "u);";
        o << " }\n";
        finish(); return;
    }
    /* ---- shifts -------------------------------------------------------- */
    if (op == 0xd0 || op == 0xd1 || op == 0xd2 || op == 0xd3 || op == 0xc0 || op == 0xc1) {
        const bool w = (op & 1) != 0;
        const unsigned operation = x.reg & 7;
        std::string pre, addr;
        std::string rm = emit_read_rm(w, pre, addr);
        std::string cnt;
        if (op == 0xc0 || op == 0xc1) cnt = std::to_string(x.imm[0]) + "u";
        else if (op == 0xd2 || op == 0xd3) cnt = "(cx_ & 31u)";
        else cnt = "1u";
        std::string c = tmp();
        o << "    { unsigned " << c << " = (unsigned)(" << cnt << ") & 31u;\n";
        o << "      if (" << c << ") { uint32_t res_ = ws_gen_shift(&fl_, (uint32_t)(" << rm
          << "), " << c << ", " << (w ? "true" : "false") << ", " << operation << "u, " << need
          << "u); " << write_rm_stmt(in, w, "res_", addr) << " }\n";
        o << "    }\n";
        finish(); return;
    }
    /* ---- F6/F7: test/not/neg/mul/imul/div/idiv ------------------------- */
    if (op == 0xf6 || op == 0xf7) {
        const bool w = (op & 1) != 0;
        const unsigned operation = x.reg & 7;
        if (operation == 0) { /* test r/m, imm */
            std::string pre, addr;
            std::string rm = emit_read_rm(w, pre, addr);
            uint32_t imm = w ? (x.imm_val & 0xffffu) : x.imm[0];
            alu(4, w, rm, std::to_string(imm) + "u", [&](const std::string&) {});
            finish(); return;
        }
        std::string pre, addr;
        std::string rm = emit_read_rm(w, pre, addr);
        const unsigned bits = w ? 16 : 8;
        const uint32_t mask = (1u << bits) - 1u;
        if (operation == 2) { /* not */
            std::string res = tmp();
            o << "    { uint32_t " << res << " = (~(uint32_t)(" << rm << ")) & " << hex32(mask) << ";"
              << " " << write_rm_stmt(in, w, res, addr) << " }\n";
            finish(); return;
        }
        if (operation == 3) { /* neg */
            alu(7, w, "0u", rm, [&](const std::string& res) {
                o << " " << write_rm_stmt(in, w, res, addr);
            });
            finish(); return;
        }
        if (operation == 4 || operation == 5) { /* mul / imul */
            std::string acc = tmp(), v = tmp(), prod = tmp();
            o << "    { uint32_t " << acc << " = (uint32_t)" << reg_expr(0, w) << ";"
              << " uint32_t " << v << " = (uint32_t)(" << rm << ");";
            if (operation == 4) {
                o << " uint32_t " << prod << " = " << acc << " * " << v << ";";
                if (need)
                    o << " fl_ = ws_gen_flags_mul(fl_, " << prod << " > " << hex32(mask) << ", "
                      << need << "u);";
                o << " ax_ = (uint16_t)" << prod << ";";
                if (w) o << " dx_ = (uint16_t)((" << prod << ") >> 16);";
            } else {
                std::string sv = tmp(), sr = tmp();
                o << " int32_t " << sv << " = ws_gen_signed_value(" << acc << ", " << bits << ");"
                  << " int32_t " << sr << " = ws_gen_signed_value(" << v << ", " << bits << ");"
                  << " int32_t " << prod << " = " << sv << " * " << sr << ";";
                if (need)
                    o << " fl_ = ws_gen_flags_mul(fl_, " << prod << " != ws_gen_signed_value("
                      << prod << ", " << bits << "), " << need << "u);";
                o << " ax_ = (uint16_t)" << prod << ";";
                if (w) o << " dx_ = (uint16_t)(((uint32_t)" << prod << ") >> 16);";
            }
            o << " }\n";
            finish(); return;
        }
        if (operation == 6 || operation == 7) { /* div / idiv */
            std::string start = tmp(), nxt = tmp();
            o << "    { uint16_t " << start << " = ip_; uint16_t " << nxt
              << " = (uint16_t)(ip_ + " << unsigned(x.len) << "u); ip_ = " << nxt << ";"
              << " ws_gen_div(ws, &ax_, &dx_, &sp_, ss_, &cs_, &ip_, &fl_, (uint32_t)(" << rm
              << "), " << (w ? "true" : "false") << ", " << (operation == 7 ? "true" : "false")
              << ", " << start << "); }\n";
            clock(o, clocks);
            exit_now(-1);
            return;
        }
    }
    /* ---- FE/FF --------------------------------------------------------- */
    if (op == 0xfe || op == 0xff) {
        const bool w = (op & 1) != 0;
        const unsigned operation = x.reg & 7;
        if (operation <= 1) {
            std::string pre, addr;
            std::string rm = emit_read_rm(w, pre, addr);
            std::string l = tmp(), raw = tmp(), res = tmp();
            const bool dec = operation == 1;
            o << "    { uint32_t " << l << " = (uint32_t)(" << rm << ");"
              << " uint32_t " << raw << " = " << l << (dec ? " - 1u;" : " + 1u;")
              << " uint32_t " << res << " = " << raw << " & " << (w ? "0xFFFFu;" : "0xFFu;");
            if (need)
                o << " fl_ = ws_gen_flags_add(fl_, " << l << ", 1u, " << raw << ", "
                  << (w ? "true" : "false") << ", " << (dec ? "true" : "false") << ", 0u, "
                  << need << "u);";
            o << " " << write_rm_stmt(in, w, res, addr) << " }\n";
            finish(); return;
        }
        if (operation == 6) { /* push r/m16 */
            std::string pre, addr;
            std::string rm = emit_read_rm(true, pre, addr);
            do_push(rm);
            finish(); return;
        }
        if (operation == 2 || operation == 4) { /* call/jmp r/m near */
            std::string pre, addr;
            std::string rm = emit_read_rm(true, pre, addr);
            std::string v = tmp();
            o << "    { uint16_t " << v << " = (uint16_t)(" << rm << ");";
            if (operation == 2)
                o << " ws_gen_push16(ws, &sp_, ss_, (uint16_t)(ip_ + " << unsigned(x.len) << "u));";
            o << " ip_ = " << v << "; }\n";
            clock(o, clocks);
            exit_now(-1);
            return;
        }
        if (operation == 3 || operation == 5) { /* far call/jmp */
            std::string pre, addr;
            std::string rm = emit_read_rm(true, pre, addr);
            std::string v = tmp(), t = tmp();
            o << "    { uint16_t " << v << " = (uint16_t)(" << rm << ");"
              << " uint16_t " << t << " = ws_gen_rd16(ws, " << addr << " + 2u);";
            if (operation == 3) {
                std::string oldcs = tmp(), oldip = tmp();
                o << " uint16_t " << oldcs << " = cs_; uint16_t " << oldip
                  << " = (uint16_t)(ip_ + " << unsigned(x.len) << "u);"
                  << " ws_gen_push16(ws, &sp_, ss_, " << oldcs << ");"
                  << " ws_gen_push16(ws, &sp_, ss_, " << oldip << ");";
            }
            o << " cs_ = " << t << "; ip_ = " << v << "; }\n";
            clock(o, clocks);
            exit_now(-1);
            return;
        }
    }
    /* ---- conditional branches and loops -------------------------------- */
    if (op >= 0x70 && op <= 0x7f) {
        auto target_label_local = [&](uint32_t target) -> bool {
            auto it = ins_.find(target);
            return it != ins_.end() && it->second.label && it->second.region == in.region;
        };
        const std::string cond = cond_expr(op & 15);
        const unsigned taken = in.clocks_taken, nottaken = in.clocks_not_taken;
        const bool local = in.has_target && target_label_local(in.target_off);
        const std::string fresh = in.wait_skip ? "lap_" + std::to_string(in.index) + "_" : std::string();
        o << "    if (" << cond << ") {\n";
        if (taken) o << "        budget_ -= " << taken << ";\n";
        if (in.wait_skip && port_)
            o << "        if (" << fresh << ") ws_gen_port_wait(ws, sink, context);\n";
        else if (in.wait_skip)
            o << "        if (" << fresh << ") ws_gen_wait_skip(&budget_, " << in.wait_period << "u);\n"
              << "        " << fresh << " = 0;\n";
        o << "        ip_ = (uint16_t)(ip_ + " << unsigned(x.len) << "u);"
          << " ip_ = (uint16_t)(ip_ + (" << x.rel << "));";
        if (in.wait_skip && port_) /* a line went by: interrupts are the dispatcher's */
            o << " if (" << fresh << ") { ws_gen_next = -1; goto out; }";
        else if (local)
            o << back_edge(in.target_off, in.off);
        if (local) {
            o << " goto " << target_label(ins_.at(in.target_off)) << ";\n";
        } else {
            o << " ws_gen_next = " << (in.has_target ? hint_for(in.target_off) : -1) << "; goto out;\n";
        }
        o << "    } else {\n";
        if (in.wait_skip) o << "        " << fresh << " = 0;\n";
        if (nottaken) o << "        budget_ -= " << nottaken << ";\n";
        o << "        ip_ = (uint16_t)(ip_ + " << unsigned(x.len) << "u);\n    }\n";
        return;
    }
    if (op >= 0xe0 && op <= 0xe3) {
        auto target_label_local = [&](uint32_t target) -> bool {
            auto it = ins_.find(target);
            return it != ins_.end() && it->second.label && it->second.region == in.region;
        };
        const bool local = in.has_target && target_label_local(in.target_off);
        std::string cond;
        if (op == 0xe3) cond = "cx_ == 0";
        else if (op == 0xe2) cond = "cx_ != 0";
        else if (op == 0xe1) cond = "cx_ != 0 && (fl_ & WS_ZF) != 0";
        else cond = "cx_ != 0 && (fl_ & WS_ZF) == 0";
        o << "    {\n";
        if (op != 0xe3) o << "        cx_ = (uint16_t)(cx_ - 1u);\n";
        o << "        if (" << cond << ") {\n";
        if (in.clocks_taken) o << "            budget_ -= " << in.clocks_taken << ";\n";
        o << "            ip_ = (uint16_t)(ip_ + " << unsigned(x.len) << "u);"
          << " ip_ = (uint16_t)(ip_ + (" << x.rel << "));";
        if (local) o << back_edge(in.target_off, in.off) << " goto " << target_label(ins_.at(in.target_off)) << ";\n";
        else o << " ws_gen_next = " << (in.has_target ? hint_for(in.target_off) : -1) << "; goto out;\n";
        o << "        } else {\n";
        if (in.clocks_not_taken) o << "            budget_ -= " << in.clocks_not_taken << ";\n";
        o << "            ip_ = (uint16_t)(ip_ + " << unsigned(x.len) << "u);\n        }\n    }\n";
        return;
    }
    if (op == 0xeb || op == 0xe9) {
        if (in.spin_self) {
            if (port_) o << "    ws_gen_port_wait(ws, sink, context);\n";
            else o << "    ws_gen_spin(&budget_, " << in.clocks << "u);\n";
            o << "    ip_ = (uint16_t)(ip_ + " << unsigned(x.len) << "u);"
              << " ip_ = (uint16_t)(ip_ + (" << x.rel << ")); ws_gen_next = -1; goto out;\n";
            return;
        }
        auto hit = ins_.find(in.target_off);
        bool local = in.has_target && hit != ins_.end() && hit->second.label && hit->second.region == in.region;
        clock(o, clocks);
        o << " ip_ = (uint16_t)(ip_ + " << unsigned(x.len) << "u);"
          << " ip_ = (uint16_t)(ip_ + (" << x.rel << "));";
        if (local) o << back_edge(in.target_off, in.off) << " goto " << target_label(hit->second) << ";\n";
        else o << " ws_gen_next = " << (in.has_target ? hint_for(in.target_off) : -1) << "; goto out;\n";
        return;
    }
    if (op == 0xea) {
        clock(o, clocks);
        o << " ip_ = " << hex16(x.far_off) << "; cs_ = " << hex16(x.far_seg) << ";";
        exit_now(in.has_target ? hint_for(in.target_off) : -1);
        return;
    }
    if (op == 0xe8) {
        o << " { uint16_t ret_ = (uint16_t)(ip_ + " << unsigned(x.len) << "u);"
          << " ws_gen_push16(ws, &sp_, ss_, ret_); ip_ = (uint16_t)(ret_ + (" << x.rel << ")); }";
        clock(o, clocks);
        auto callee = ins_.find(in.target_off);
        if (in.has_target && callee != ins_.end() && callee->second.label &&
            callee->second.region == in.region)
            o << " goto " << target_label(callee->second) << ";\n";
        else
            exit_now(in.has_target ? hint_for(in.target_off) : -1);
        return;
    }
    if (op == 0x9a) {
        std::string oldcs = tmp(), oldip = tmp();
        o << " { uint16_t " << oldcs << " = cs_; uint16_t " << oldip
          << " = (uint16_t)(ip_ + " << unsigned(x.len) << "u);"
          << " ws_gen_push16(ws, &sp_, ss_, " << oldcs << ");"
          << " ws_gen_push16(ws, &sp_, ss_, " << oldip << ");"
          << " cs_ = " << hex16(x.far_seg) << "; ip_ = " << hex16(x.far_off) << "; }";
        clock(o, clocks);
        exit_now(in.has_target ? hint_for(in.target_off) : -1);
        return;
    }
    if (op == 0xc2 || op == 0xc3 || op == 0xca || op == 0xcb) {
        const bool far = (op & 8) != 0;
        const bool immediate = (op & 1) == 0;
        uint16_t discard = immediate ? (uint16_t)(x.imm_val & 0xffffu) : 0;
        std::string v = tmp();
        const bool local = !far && returns_;
        if (local) o << "    ret_from_ = ip_; ret_off_ = " << hex32(in.off) << ";\n";
        o << "    { uint16_t " << v << " = ws_gen_pop16(ws, &sp_, ss_); ip_ = " << v << ";";
        if (far) {
            std::string s = tmp();
            o << " uint16_t " << s << " = ws_gen_pop16(ws, &sp_, ss_); cs_ = " << s << ";";
        }
        if (discard) o << " sp_ = (uint16_t)(sp_ + " << discard << "u);";
        o << " }\n";
        clock(o, clocks);
        if (local) { o << " goto ret;\n"; return; }
        exit_now(-1);
        return;
    }
    if (op == 0xcf) { /* iret */
        std::string v = tmp(), s = tmp(), f = tmp();
        o << "    { uint16_t " << v << " = ws_gen_pop16(ws, &sp_, ss_);"
          << " uint16_t " << s << " = ws_gen_pop16(ws, &sp_, ss_);"
          << " uint16_t " << f << " = ws_gen_pop16(ws, &sp_, ss_);"
          << " ip_ = " << v << "; cs_ = " << s
          << "; fl_ = (uint16_t)((" << f << " & WS_FLAGS_WRITABLE) | WS_FLAGS_FIXED); }\n";
        clock(o, clocks);
        exit_now(-1);
        return;
    }
    if (op == 0xcc || op == 0xcd || op == 0xce) {
        if (op == 0xce) {
            o << "    ip_ = (uint16_t)(ip_ + " << unsigned(x.len) << "u);\n";
            o << "    if (fl_ & WS_OF) {\n"
              << "        ws_gen_interrupt(ws, &sp_, ss_, &cs_, &ip_, &fl_, 4);\n"
              << "        budget_ -= " << clocks << ";\n"
              << "        ws_gen_next = -1; goto out;\n"
              << "    } else {\n"
              << "        budget_ -= " << (6u + x.seg_prefixes + x.lock_prefixes) << ";\n"
              << "    }\n";
            return;
        }
        unsigned vector = op == 0xcc ? 3u : x.imm[0];
        o << "    ip_ = (uint16_t)(ip_ + " << unsigned(x.len) << "u);\n";
        o << "    ws_gen_interrupt(ws, &sp_, ss_, &cs_, &ip_, &fl_, " << vector << "u);\n";
        clock(o, clocks);
        exit_now(-1);
        return;
    }
    /* ---- I/O ----------------------------------------------------------- */
    if (op == 0xe4 || op == 0xe5 || op == 0xe6 || op == 0xe7 ||
        op == 0xec || op == 0xed || op == 0xee || op == 0xef) {
        const bool w = (op & 1) != 0;
        const bool is_out = (op & 2) != 0;
        const bool dx_port = (op & 8) != 0;
        o << "    WS_GEN_SPEND();\n";
        if (port_ && !dx_port) {
            /* known constant port: the register access itself, no dispatch */
            const unsigned p = x.imm[0];
            if (is_out) {
                o << "    ws_gen_port_out_const(ws, " << p << "u, " << (w ? "true" : "false")
                  << ", (uint32_t)" << reg_expr(0, w) << ");\n";
            } else {
                std::string v = tmp();
                o << "    { uint32_t " << v << " = ws_gen_port_in_const(ws, " << p << "u, "
                  << (w ? "true" : "false") << "); " << reg_store_stmt(0, w, v) << " }\n";
            }
        } else {
            std::string port = tmp();
            if (dx_port)
                o << "    { uint16_t " << port << " = dx_;\n";
            else
                o << "    { uint16_t " << port << " = " << (unsigned)x.imm[0] << "u;\n";
            if (is_out) {
                o << "      ws_gen_out(ws, " << port << ", " << (w ? "true" : "false") << ", (uint32_t)"
                  << reg_expr(0, w) << ");\n";
            } else {
                std::string v = tmp();
                o << "      uint32_t " << v << " = ws_gen_in(ws, " << port << ", "
                  << (w ? "true" : "false") << "); " << reg_store_stmt(0, w, v) << "\n";
            }
            o << "    }\n";
        }
        clock(o, clocks); ip_next(o, in);
        if (in.exits_region) exit_now(-1); else o << "\n";
        return;
    }
    if (port_ && memory_transfer(x)) {
        /* MOVS and STOS share the same body with and without REP. */
        const bool copy = op <= 0xa5;
        const std::string w = word ? "16" : "8", step = word ? "2" : "1";
        o << "    { const uint16_t d_ = (fl_ & WS_DF) ? (uint16_t)-" << step << " : (uint16_t)" << step << ";\n"
          << (x.rep ? "      while (cx_) { " : "      ") << "ws_gen_wr" << w << "(ws, ws_gen_addr(es_, di_), ";
        if (copy)
            o << "ws_gen_rd" << w << "(ws, ws_gen_addr(" << seg_expr(x.seg >= 0 ? x.seg : 3) << ", si_))); "
                 "si_ = (uint16_t)(si_ + d_);";
        else
            o << (word ? "ax_" : "(uint8_t)ax_") << ");";
        o << " di_ = (uint16_t)(di_ + d_);";
        if (x.rep) o << " cx_ = (uint16_t)(cx_ - 1u); }";
        o << " }\n   ";
        ip_next(o, in);
        o << "\n";
        return;
    }
    if (port_ && memory_rep(x) && (op == 0xac || op == 0xad)) {
        const std::string step = word ? "2" : "1";
        const std::string src = seg_expr(x.seg >= 0 ? x.seg : 3);
        o << "    { const uint16_t d_ = (fl_ & WS_DF) ? (uint16_t)-" << step << " : (uint16_t)" << step << ";\n"
          << "      while (cx_) { ";
        if (word) o << "ax_ = (uint16_t)ws_gen_rd16(ws, ws_gen_addr(" << src << ", si_));";
        else o << "ax_ = (uint16_t)((ax_ & 0xFF00u) | ws_gen_rd8(ws, ws_gen_addr(" << src << ", si_)));";
        o << " si_ = (uint16_t)(si_ + d_); cx_ = (uint16_t)(cx_ - 1u); } }\n   ";
        ip_next(o, in);
        o << "\n";
        return;
    }
    if (port_ && memory_rep(x)) {
        /* REPE / REPNE CMPS and SCAS: the flags are those of the last pair */
        const bool cmps = op <= 0xa7;
        const std::string w = word ? "16" : "8", step = word ? "2" : "1";
        o << "    { const uint16_t d_ = (fl_ & WS_DF) ? (uint16_t)-" << step << " : (uint16_t)" << step << ";\n"
          << "      uint32_t l_ = 0, r_ = 0; const int any_ = cx_ != 0;\n"
          << "      while (cx_) { l_ = ";
        if (cmps) o << "ws_gen_rd" << w << "(ws, ws_gen_addr(" << seg_expr(x.seg >= 0 ? x.seg : 3) << ", si_));"
                    << " si_ = (uint16_t)(si_ + d_);";
        else o << (word ? "ax_;" : "(uint8_t)ax_;");
        o << " r_ = ws_gen_rd" << w << "(ws, ws_gen_addr(es_, di_)); di_ = (uint16_t)(di_ + d_);"
          << " cx_ = (uint16_t)(cx_ - 1u);"
          << " if (l_ " << (x.rep == 0xf3 ? "!=" : "==") << " r_) break; }\n";
        if (need)
            o << "      if (any_) fl_ = ws_gen_flags_add(fl_, l_, r_, l_ - r_, " << (word ? "true" : "false")
              << ", true, 0u, " << need << "u);\n";
        o << "    }\n   ";
        ip_next(o, in);
        o << "\n";
        return;
    }
    /* ---- byte/word strings without REP (REP stays interpreted) --------- */
    /* (all string opcodes are marked untranslatable in make_ins) */
    o << "    /* " << kUntranslated << " 0x" << std::hex << (unsigned)op << std::dec
      << " reached the emitter: leave to the interpreter */\n";
    o << "    ws_gen_next = -1; goto out;\n";
}

std::string Emitter::run(const EmitOptions& opt, EmitStats& stats) {
    port_ = opt.port;
    select(opt, stats);
    plan();
    stats = {};
    stats.reached = all_.size();
    stats.compiled = ins_.size();
    stats.regions = region_keys_.size();
    stats.entries = entries_.size();
    for (const auto& [off, in] : ins_) {
        if (in.wait_skip) stats.waits++;
        if (in.spin_self) stats.spins++;
    }
    std::ostringstream o;
    o << "/* Generated by m0recomp --system ws (WonderSwan V30MZ). Do not edit.\n"
      << " *\n"
      << " * Faithful model: regions of the coverage heads, guest registers\n"
      << " * in locals, lazy arithmetic flags (only the bits live at the use),\n"
      << " * budget checks at block/loop heads to the next event, wait loops\n"
      << " * skipped, direct work-RAM access, and the interpreter as fallback.\n"
      << " * The decoder is the shared 16-bit x86 decoder (cpu/x86/). */\n"
      << "#include \"ws_config.h\"\n#include \"ws_gen.h\"\n"
      << "#include <stddef.h>\n"
      << "#pragma GCC diagnostic ignored \"-Wunused-label\"\n"
      << "#pragma GCC diagnostic ignored \"-Wunused-variable\"\n"
      << "#pragma GCC diagnostic ignored \"-Wunused-but-set-variable\"\n"
      << "#if defined(__arm__)\n#pragma GCC optimize(\"Os\")\n#endif\n\n"
      << "int ws_gen_next = -1;\nint ws_gen_status = 0;\n"
      << "const int ws_gen_port = " << (port_ ? 1 : 0) << ";\nint32_t ws_gen_fuel = WS_GEN_FUEL;\n\n";
    for (size_t r = 0; r < region_keys_.size(); ++r) emit_region(o, int(r));
    const size_t count = entries_.size();
    o << "\ntypedef void (*ws_region_fn)(Ws *ws, int32_t budget, unsigned entry, WsLineSink sink, void *context);\n"
      << "static const ws_region_fn region_fn[" << (region_keys_.empty() ? 1 : region_keys_.size()) << "] = {";
    for (size_t r = 0; r < region_keys_.size(); ++r) o << (r % 8 ? " " : "\n    ") << "r_" << r << ",";
    if (region_keys_.empty()) o << "0";
    o << "\n};\nstatic const uint32_t entry_off[" << (count ? count : 1) << "] = {";
    for (size_t i = 0; i < count; ++i) o << (i % 8 ? " " : "\n    ") << hex32(entries_[i].first) << ",";
    if (!count) o << "0";
    o << "\n};\nstatic const uint32_t entry_word[" << (count ? count : 1) << "] = {";
    for (size_t i = 0; i < count; ++i) {
        const Ins& in = ins_.at(entries_[i].first);
        uint32_t w = 0;
        unsigned n = in.x.len < 4 ? in.x.len : 4;
        for (unsigned j = 0; j < n; ++j) w |= (uint32_t)rom_[in.off + j] << (8 * j);
        o << (i % 8 ? " " : "\n    ") << hex32(w) << ",";
    }
    if (!count) o << "0";
    o << "\n};\nstatic const uint32_t entry_mask[" << (count ? count : 1) << "] = {";
    for (size_t i = 0; i < count; ++i) {
        const Ins& in = ins_.at(entries_[i].first);
        unsigned n = in.x.len < 4 ? in.x.len : 4;
        uint32_t m = n == 4 ? 0xffffffffu : ((1u << (8 * n)) - 1u);
        o << (i % 8 ? " " : "\n    ") << hex32(m) << ",";
    }
    if (!count) o << "0";
    o << "\n};\nstatic const uint16_t entry_region[" << (count ? count : 1) << "] = {";
    for (size_t i = 0; i < count; ++i) o << (i % 12 ? " " : "\n    ") << entries_[i].second << ",";
    if (!count) o << "0";
    o << "\n};\nstatic const uint16_t entry_local[" << (count ? count : 1) << "] = {";
    for (size_t i = 0; i < count; ++i) o << (i % 12 ? " " : "\n    ") << ins_.at(entries_[i].first).index << ",";
    if (!count) o << "0";
    unsigned bits = 4;
    while ((size_t(1) << bits) < count * 2) bits++;
    const size_t slots = size_t(1) << bits;
    std::vector<uint32_t> slot(slots, 0xffffffffu);
    for (size_t i = 0; i < count; ++i) {
        uint32_t off = entries_[i].first;
        unsigned h = (unsigned)(((uint64_t)off * 0x9E3779B97F4A7C15ull) >> (64 - bits));
        while (slot[h] != 0xffffffffu) h = (h + 1u) & (slots - 1u);
        slot[h] = (uint32_t)i;
    }
    o << "\n};\nstatic const uint32_t entry_slot[" << slots << "] = {";
    for (size_t i = 0; i < slots; ++i) o << (i % 8 ? " " : "\n    ") << hex32(slot[i]) << ",";
    o << "\n};\n\n"
      << "int ws_gen_lookup(Ws *ws, uint32_t off, int hint) {\n"
      << "    const uint8_t *rom = ws->rom.data;\n"
      << "    if (!rom || off > ws->rom.size || ws->rom.size - off < 4u) return -1;\n"
      << "    const uint32_t w = (uint32_t)rom[off] | ((uint32_t)rom[off + 1] << 8) |\n"
      << "                       ((uint32_t)rom[off + 2] << 16) | ((uint32_t)rom[off + 3] << 24);\n"
      << "    if (hint >= 0 && entry_off[hint] == off && (w & entry_mask[hint]) == entry_word[hint])\n"
      << "        return hint;\n"
      << "    unsigned h = (unsigned)(((uint64_t)off * 0x9E3779B97F4A7C15ull) >> " << (64 - bits) << ");\n"
      << "    for (;;) {\n"
      << "        const uint32_t i = entry_slot[h];\n"
      << "        if (i == 0xFFFFFFFFu) return -1;\n"
      << "        if (entry_off[i] == off) return (w & entry_mask[i]) == entry_word[i] ? (int)i : -1;\n"
      << "        h = (h + 1u) & " << (slots - 1) << "u;\n"
      << "    }\n}\n\n"
      << "unsigned ws_gen_region(int entry) { return entry_region[entry]; }\n\n"
      << "void ws_gen_enter(Ws *ws, int entry, int32_t budget, WsLineSink sink, void *context) {\n"
      << "    region_fn[entry_region[entry]](ws, budget, entry_local[entry], sink, context);\n"
      << "}\n";
    return o.str();
}

} // namespace

std::string emit_code(const std::vector<uint8_t>& rom, const EmitOptions& options, EmitStats& stats) {
    Emitter e(rom);
    return e.run(options, stats);
}

} // namespace m0boy::wonderswan
