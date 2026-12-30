/* DOS flat 32-bit x86 -> C regions.  The emitter decodes only the
 * instruction heads deepeel's coverage names (no static walk, no bounded
 * fallback, no guessed heads); the regions keep guest registers and flags in
 * C locals, each entry is guarded by its original instruction bytes, and
 * everything not in the translated subset goes back to dos_x86_execute. */
#include "m0boy/dos_emitter.h"
#include "m0boy/cpu/x86.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <set>
#include <sstream>
#include <utility>
#include <vector>

namespace m0boy::dos {
namespace {

std::string hex32(uint32_t v) {
    char b[16];
    snprintf(b, sizeof b, "0x%08Xu", v);
    return b;
}

uint32_t sx(uint32_t v, unsigned bytes) {
    if (bytes >= 4) return v;
    const unsigned bits = bytes * 8;
    const uint32_t sign = 1u << (bits - 1);
    v &= (1u << bits) - 1u;
    return (v ^ sign) - sign;
}

struct Ins {
    uint32_t addr = 0, next = 0;
    x86::Insn x;
    bool translatable = false;
    bool falls = true;
    bool has_target = false;
    uint32_t target = 0;
    bool jcc = false, jmp = false, call = false, ret = false;
    int region = -1, index = -1;
    bool label = false;
    int wait_branch = -1;
};

bool string_supported(const x86::Insn& x) {
    if (!x.string_op || x.ext) return false;
    const uint8_t op = x.op;
    return (op >= 0xa4 && op <= 0xa7) || (op >= 0xaa && op <= 0xaf);
}

bool supported(const x86::Insn& x, bool real16) {
    if (x.flat == real16 || x.lock_prefixes) return false;
    if (x.string_op) return string_supported(x);
    if (x.rep) return false;
    if (x.ext) {
        const uint8_t e = x.ext_op;
        if (e >= 0x80 && e <= 0x8f) return true;               /* Jcc rel16/32 */
        if (e == 0xb6 || e == 0xb7 || e == 0xbe || e == 0xbf) return true; /* MOVZX/MOVSX */
        if (e == 0xaf) return true;                            /* IMUL r,r/m */
        return false;
    }
    const uint8_t op = x.op;
    if (op <= 0x3b && (op & 7) <= 3) return true;              /* ALU r/m,r and r,r/m */
    if (op < 0x40 && ((op & 7) == 4 || (op & 7) == 5)) return true; /* AL/AX imm */
    if (op == 0xa8 || op == 0xa9) return true;                 /* TEST AL/AX imm */
    if (op >= 0xa0 && op <= 0xa3) return true;                 /* MOV AL/AX, moffs */
    if (op >= 0x40 && op <= 0x4f) return true;                 /* INC/DEC r */
    if (op >= 0x50 && op <= 0x5f) return true;                 /* PUSH/POP r */
    if (op == 0x68 || op == 0x6a) return true;                 /* PUSH imm */
    if (op == 0x69 || op == 0x6b) return true;                 /* IMUL r,r/m,imm */
    if (op >= 0x70 && op <= 0x7f) return true;                 /* Jcc rel8 */
    if (op >= 0xe0 && op <= 0xe3) return true;                 /* LOOPcc / JCXZ */
    if (op == 0x80 || op == 0x81 || op == 0x83) return true;   /* ALU group 1 */
    if (op == 0x84 || op == 0x85) return true;                 /* TEST r/m,r */
    if (op == 0x86 || op == 0x87) return true;                 /* XCHG r,r/m */
    if (op == 0x88 || op == 0x89 || op == 0x8a || op == 0x8b) return true; /* MOV */
    if (op == 0x8d) return true;                               /* LEA */
    if (op == 0x90) return true;                               /* NOP */
    if (op == 0x06 || op == 0x0e || op == 0x16 || op == 0x1e) return true;   /* PUSH sreg */
    if (op == 0x07 || op == 0x17 || op == 0x1f) return true;                 /* POP sreg */
    if (op == 0x8c) return (x.reg & 7) < 6;                                  /* MOV r/m,sreg */
    if (op == 0x8e) return (x.reg & 7) < 6 && (x.reg & 7) != 1;              /* MOV sreg,r/m, never CS */
    if (op == 0xcd) return true;                                             /* INT imm8 */
    if ((op >= 0xe4 && op <= 0xe7) || (op >= 0xec && op <= 0xef)) return true; /* IN / OUT */
    if (op >= 0x91 && op <= 0x97) return true;                 /* XCHG eAX,r */
    if (op >= 0xb0 && op <= 0xbf) return true;                 /* MOV r,imm */
    if (op == 0xc0 || op == 0xc1) return true;                 /* shifts imm8 */
    if (op == 0xc2 || op == 0xc3) return true;                 /* RET */
    if (op == 0xc6 || op == 0xc7) return true;                 /* MOV r/m,imm */
    if (op == 0xd0 || op == 0xd1 || op == 0xd2 || op == 0xd3) return true; /* shifts */
    if (op == 0xe8 || op == 0xe9 || op == 0xeb) return true;   /* CALL/JMP rel */
    if (op == 0xf5 || op == 0xf6 || op == 0xf7 || op == 0xf8 || op == 0xf9 ||
        op == 0xfa || op == 0xfb || op == 0xfc || op == 0xfd) return true;
    if (op == 0xfe || op == 0xff) {
        const unsigned group = x.reg;
        if (op == 0xfe) return group <= 1;
        return group == 0 || group == 1 || group == 2 || group == 4 || group == 6;
    }
    return false;
}

class Emitter {
public:
    Emitter(EmitOptions opt) : opt_(std::move(opt)) {}
    std::string run(EmitStats& stats);
private:
    struct WaitLoop {
        int region = -1;
        int head = -1;
        int branch = -1;
        uint32_t head_addr = 0;
    };
    EmitOptions opt_;
    std::map<uint32_t, Ins> all_;
    std::map<uint32_t, Ins> ins_;
    std::vector<std::vector<uint32_t>> regions_;
    std::vector<std::pair<uint32_t, std::pair<int, int>>> entries_; /* addr, (region,index) */
    std::set<uint32_t> seed_offsets_;
    std::vector<WaitLoop> waits_;
    std::map<std::pair<int, int>, std::vector<int>> wait_heads_;
    mutable unsigned temp_ = 0;
    std::string tmp() const { return "t" + std::to_string(temp_++); }
    /* the guest IP at a linear code address */
    std::string ipx(uint32_t linear) const {
        return opt_.real16 ? "((" + hex32(linear) + " - csb_) & 0xffffu)" : hex32(linear);
    }
    /* the stack offset, and ESP moved by delta: SP alone wraps in real mode */
    std::string sp_off() const { return opt_.real16 ? "(esp_ & 0xffffu)" : "esp_"; }
    std::string sp_add(const std::string& delta) const {
        if (!opt_.real16) return "esp_ + " + delta;
        return "(esp_ & 0xffff0000u) | ((esp_ + " + delta + ") & 0xffffu)";
    }

    bool inside_decoded(uint32_t at) const;
    Ins make_ins(uint32_t at, const x86::Insn& x) const;
    void select(EmitStats& stats);
    void plan();
    void detect_waits();
    int target_in_region(uint32_t target, int region) const;
    static bool pure_ins(const Ins& in);
    void emit_wait_skip(std::ostringstream& body, int id) const;

    static std::string reg_name(int r) {
        static const char* names[8] = {"eax_", "ecx_", "edx_", "ebx_", "esp_", "ebp_", "esi_", "edi_"};
        return names[r & 7];
    }
    static std::string reg_expr(int r, unsigned width) {
        const std::string n = reg_name(r);
        if (width == 4) return n;
        if (width == 2) return "(" + n + " & 0xffffu)";
        if (r < 4) return "(" + n + " & 0xffu)";
        return "((" + reg_name(r - 4) + " >> 8) & 0xffu)";
    }
    static std::string reg_store(int r, unsigned width, const std::string& value) {
        const std::string n = reg_name(r);
        if (width == 4) return n + " = (uint32_t)(" + value + ");";
        if (width == 2)
            return n + " = (uint32_t)((" + n + " & 0xffff0000u) | ((uint32_t)(" + value + ") & 0xffffu));";
        if (r < 4)
            return n + " = (uint32_t)((" + n + " & 0xffffff00u) | ((uint32_t)(" + value + ") & 0xffu));";
        const std::string base = reg_name(r - 4);
        return base + " = (uint32_t)((" + base + " & 0xffff00ffu) | (((uint32_t)(" + value + ") & 0xffu) << 8));";
    }
    static int default_segment(const x86::Insn& x) {
        if (!x.address32) {
            if (x.mod == 0 && x.rm == 6) return 3; /* DS */
            if (x.rm == 2 || x.rm == 3 || x.rm == 6) return 2; /* SS */
            return 3;
        }
        if (x.has_sib) {
            const bool has_base = !(x.mod == 0 && x.sib_base == 5);
            if (has_base && (x.sib_base == 4 || x.sib_base == 5)) return 2; /* SS */
            return 3;                                                        /* DS */
        }
        if (!(x.mod == 0 && x.rm == 5) && (x.rm == 4 || x.rm == 5)) return 2;
        return 3;
    }
    static std::string offset_expr(const x86::Insn& x) {
        if (x.mod_is_reg) return "0u";
        if (!x.address32) {
            if (x.mod == 0 && x.rm == 6) return hex32((uint32_t)x.disp & 0xffffu);
            static const int base_reg[8] = {3, 3, 5, 5, 6, 7, 5, 3};
            static const int idx_reg[8] = {6, 7, 6, 7, -1, -1, -1, -1};
            std::string e = reg_name(base_reg[x.rm]);
            if (idx_reg[x.rm] >= 0) e += " + " + reg_name(idx_reg[x.rm]);
            if (x.disp != 0) e += " + " + hex32((uint32_t)x.disp);
            return "(((" + e + ") & 0xffffu))";
        }
        std::string e;
        auto add = [&](const std::string& term) {
            if (!e.empty()) e += " + ";
            e += term;
        };
        if (x.has_sib) {
            if (!(x.mod == 0 && x.sib_base == 5)) add(reg_name(x.sib_base));
            if (x.sib_index != 4) {
                const std::string idx = reg_name(x.sib_index);
                if (x.sib_scale == 0) add(idx);
                else add("(" + idx + " << " + std::to_string(x.sib_scale) + ")");
            }
        } else if (!(x.mod == 0 && x.rm == 5)) {
            add(reg_name(x.rm));
        }
        if (x.disp != 0) add(hex32((uint32_t)x.disp));
        return e.empty() ? "0u" : "(" + e + ")";
    }
    struct Rm {
        bool mem = false;
        std::string lin;
    };
    Rm prepare_rm(const Ins& in, unsigned width, std::ostringstream& pre) const {
        Rm out;
        const x86::Insn& x = in.x;
        if (x.mod_is_reg) return out;
        out.mem = true;
        const std::string off = tmp(), lin = tmp();
        const int seg = x.seg >= 0 ? x.seg : default_segment(x);
        pre << "    uint32_t " << off << " = " << offset_expr(x) << ";\n";
        pre << "    uint32_t " << lin << ";\n";
        if (width == 1) {
            pre << "    if (flat" << seg << "_ && " << off << " <= 0xffffffffu) " << lin << " = " << off << ";\n";
        } else {
            const uint32_t top = 0xffffffffu - (width - 1u);
            pre << "    if (flat" << seg << "_ && " << off << " <= " << hex32(top) << ") " << lin << " = " << off << ";\n";
        }
        pre << "    else { if (!dos_gen_mem_ok(cpu, " << seg << "u, " << off << ", " << width
            << "u)) goto out; " << lin << " = cpu->seg[" << seg << "u].base + " << off << "; }\n";
        out.lin = lin;
        return out;
    }
    static std::string rm_read(const Ins& in, const Rm& rm, unsigned width) {
        if (rm.mem) return "dos_gen_rd(bus, " + rm.lin + ", " + std::to_string(width) + "u)";
        return reg_expr(in.x.rm, width);
    }
    static std::string rm_write(const Ins& in, const Rm& rm, unsigned width, const std::string& value) {
        if (rm.mem)
            return "dos_gen_wr(bus, " + rm.lin + ", " + std::to_string(width) + "u, (" + value + "));";
        return reg_store(in.x.rm, width, value);
    }
    void emit_push(const std::string& value, unsigned width, std::ostringstream& pre,
                   std::ostringstream& body) const {
        const std::string sp = tmp(), lin = tmp();
        const std::string off = opt_.real16 ? "(" + sp + " & 0xffffu)" : sp;
        pre << "    uint32_t " << sp << " = " << sp_add("(0u - " + std::to_string(width) + "u)") << ";\n";
        pre << "    if (!dos_gen_mem_ok(cpu, 2u, " << off << ", " << width << "u)) goto out;\n";
        pre << "    uint32_t " << lin << " = cpu->seg[2].base + " << off << ";\n";
        body << "    dos_gen_wr(bus, " << lin << ", " << width << "u, " << value << ");\n";
        body << "    esp_ = " << sp << ";\n";
    }
    void emit_pop(unsigned reg, unsigned width, std::ostringstream& pre,
                  std::ostringstream& body) const {
        const std::string lin = tmp(), val = tmp(), sp = tmp();
        pre << "    if (!dos_gen_mem_ok(cpu, 2u, " << sp_off() << ", " << width << "u)) goto out;\n";
        pre << "    uint32_t " << lin << " = cpu->seg[2].base + " << sp_off() << ";\n";
        body << "    { uint32_t " << val << " = dos_gen_rd(bus, " << lin << ", " << width << "u);\n";
        body << "      uint32_t " << sp << " = " << sp_add(std::to_string(width) + "u") << ";\n";
        if (reg == 4) {
            if (width == 4) body << "      esp_ = " << val << ";\n";
            else body << "      esp_ = (" << sp << " & 0xffff0000u) | (" << val << " & 0xffffu);\n";
        } else {
            body << "      esp_ = " << sp << ";\n";
            body << "      " << reg_store(reg, width, val) << "\n";
        }
        body << "    }\n";
    }
    static const char* lazy_flush() {
        return "dos_gen_lazy_flush(&fl_, &lf_cf_, &lf_cf_mask_, &lf_oth_, &lf_oth_mask_);";
    }
    static std::string lazy_need(unsigned mask) {
        return "dos_gen_lazy_need(&fl_, " + std::to_string(mask) +
               "u, &lf_cf_, &lf_cf_mask_, &lf_oth_, &lf_oth_mask_);";
    }
    static const char* lazy_alu_args() {
        return ", &lf_cf_, &lf_cf_mask_, &lf_oth_, &lf_oth_mask_";
    }
    static const char* spill() {
        return "dos_gen_lazy_flush(&fl_, &lf_cf_, &lf_cf_mask_, &lf_oth_, &lf_oth_mask_); "
               "cpu->reg[0] = eax_; cpu->reg[1] = ecx_; cpu->reg[2] = edx_; cpu->reg[3] = ebx_; "
               "cpu->reg[4] = esp_; cpu->reg[5] = ebp_; cpu->reg[6] = esi_; cpu->reg[7] = edi_; "
               "cpu->eflags = fl_; cpu->ticks = ticks_; cpu->repeated = false;";
    }
    static const char* reload() {
        return "eax_ = cpu->reg[0]; ecx_ = cpu->reg[1]; edx_ = cpu->reg[2]; ebx_ = cpu->reg[3]; "
               "esp_ = cpu->reg[4]; ebp_ = cpu->reg[5]; esi_ = cpu->reg[6]; edi_ = cpu->reg[7]; "
               "fl_ = cpu->eflags; ip_ = cpu->eip; ticks_ = cpu->ticks;"
               " lf_cf_mask_ = 0; lf_oth_mask_ = 0;"
               " flat0_ = dos_gen_seg_flat(cpu, 0u); flat1_ = dos_gen_seg_flat(cpu, 1u);"
               " flat2_ = dos_gen_seg_flat(cpu, 2u); flat3_ = dos_gen_seg_flat(cpu, 3u);"
               " flat4_ = dos_gen_seg_flat(cpu, 4u); flat5_ = dos_gen_seg_flat(cpu, 5u);";
    }
    /* A refused selector leaves the CPU at this instruction, for the interpreter to report. */
    static void emit_load_segment(std::ostringstream& body, unsigned seg, const std::string& selector) {
        body << "    cpu->ticks = ticks_;\n";
        body << "    if (dos_x86_load_segment(cpu, bus, " << seg << "u, (uint16_t)(" << selector
             << ")) != DOS_X86_OK) { --n_; goto out; }\n";
        body << "    flat" << seg << "_ = dos_gen_seg_flat(cpu, " << seg << "u);\n";
    }
    void emit_ins(std::ostringstream& pre, std::ostringstream& body, const Ins& in,
                  int region, size_t i, const std::vector<uint32_t>& keys) const;
};

bool Emitter::inside_decoded(uint32_t at) const {
    auto it = all_.upper_bound(at);
    if (it == all_.begin()) return false;
    --it;
    return it->first <= at && at < it->second.next;
}

bool Emitter::pure_ins(const Ins& in) {
    if (!in.translatable) return false;
    const x86::Insn& x = in.x;
    if (x.rep || x.lock_prefixes || x.string_op) return false;
    if (x.ext) {
        const uint8_t e = x.ext_op;
        if ((e >= 0xb6 && e <= 0xb7) || e == 0xbe || e == 0xbf || e == 0xaf) return true;
        return false;
    }
    const uint8_t op = x.op;
    if (op <= 0x3b && (op & 7) <= 3) {
        const unsigned operation = (op >> 3) & 7;
        if ((op & 2) == 0 && !x.mod_is_reg && operation != 7) return false;
        return true;
    }
    if (op < 0x40 && ((op & 7) == 4 || (op & 7) == 5)) return true;
    if (op == 0xa8 || op == 0xa9) return true;
    if (op == 0xa0 || op == 0xa1) return true;
    if (op >= 0x40 && op <= 0x4f) return true;
    if (op == 0x84 || op == 0x85) return true;
    if (op == 0x86 || op == 0x87) return x.mod_is_reg;
    if (op >= 0x88 && op <= 0x8b) {
        if ((op == 0x88 || op == 0x89) && !x.mod_is_reg) return false;
        return true;
    }
    if (op == 0x8d || op == 0x90) return true;
    if (op >= 0x91 && op <= 0x97) return true;
    if (op >= 0xb0 && op <= 0xbf) return true;
    if (op == 0x69 || op == 0x6b) return true;
    if (op == 0x80 || op == 0x81 || op == 0x83) {
        if (!x.mod_is_reg && (x.reg & 7) != 7) return false;
        return true;
    }
    if (op == 0xc0 || op == 0xc1 || op == 0xd0 || op == 0xd1 || op == 0xd2 || op == 0xd3) {
        if (!x.mod_is_reg && (x.reg & 7) >= 4) return false;
        return true;
    }
    if (op == 0xf6 || op == 0xf7) {
        const unsigned rf = x.reg & 7;
        if (rf == 0) return true;
        if ((rf == 4 || rf == 5) && !x.mod_is_reg) return true;
        if ((rf == 2 || rf == 3) && x.mod_is_reg) return true;
        return false;
    }
    if (op == 0xfe || op == 0xff) return (x.reg & 7) <= 1 && x.mod_is_reg;
    return false;
}

Ins Emitter::make_ins(uint32_t at, const x86::Insn& x) const {
    Ins in;
    in.addr = at;
    in.next = at + x.len;
    in.x = x;
    in.translatable = supported(x, opt_.real16);
    const uint8_t op = x.ext ? x.ext_op : x.op;
    auto rel_target = [&]() -> uint32_t {
        return (uint32_t)((int64_t)in.next + (int64_t)x.rel);
    };
    if (x.ext && !(op >= 0x80 && op <= 0x8f)) {
        in.falls = true;
        if (op != 0xb6 && op != 0xb7 && op != 0xbe && op != 0xbf && op != 0xaf) in.translatable = false;
        return in;
    }
    if (x.string_op) {
        in.falls = true;
        return in;
    }
    switch (x86::flow(x)) {
    case x86::Flow::Jcc: case x86::Flow::Loop:
        in.falls = true; in.jcc = true; in.has_target = true; in.target = rel_target();
        if (x.ext && !x.operand32) in.target &= 0xffffu;
        break;
    case x86::Flow::Jmp:
        in.falls = false; in.jmp = true; in.has_target = true; in.target = rel_target(); break;
    case x86::Flow::JmpFar:
        in.falls = false; in.jmp = true; in.translatable = false; break;
    case x86::Flow::CallFar:
        in.falls = true; in.translatable = false; break;
    case x86::Flow::Call:
        in.falls = true; in.call = true; in.has_target = true; in.target = rel_target(); break;
    case x86::Flow::Ret:
        in.falls = false; in.ret = true; break;
    case x86::Flow::RetFar: case x86::Flow::Iret: case x86::Flow::Halt:
        in.falls = false; in.translatable = false; break;
    case x86::Flow::Int:
        if (op != 0xcd) { in.falls = true; in.translatable = false; }
        break;
    case x86::Flow::CallInd:
        in.falls = true; in.call = true; break;
    case x86::Flow::JmpInd:
        in.falls = false; in.jmp = true; break;
    case x86::Flow::CallFarInd:
        in.translatable = false; break;
    case x86::Flow::JmpFarInd:
        in.falls = false; in.translatable = false; break;
    default:
        if (op == 0xff && x.reg == 7) in.translatable = false;
        break;
    }
    return in;
}

void Emitter::select(EmitStats& stats) {
    for (uint32_t s : opt_.starts) {
        if (s >= opt_.memory.size() || all_.count(s) || inside_decoded(s)) continue;
        x86::Insn x;
        if (!x86::decode(opt_.memory.data(), opt_.memory.size(), s, x, !opt_.real16) || !x.valid)
            continue;
        all_[s] = make_ins(s, x);
        seed_offsets_.insert(s);
    }
    stats.reached = all_.size();
}

void Emitter::plan() {
    for (const auto& [off, in] : all_)
        if (in.translatable) ins_[off] = in;
    auto mark = [&](uint32_t off) {
        auto it = ins_.find(off);
        if (it != ins_.end()) it->second.label = true;
    };
    for (uint32_t off : seed_offsets_) mark(off);
    for (const auto& [off, in] : all_) {
        if (in.translatable) continue;
        if (in.falls) mark(in.next);
        if (in.has_target) mark(in.target);
    }
    for (const auto& [off, in] : ins_) {
        if (in.jcc || in.jmp || in.call) {
            if (in.has_target) mark(in.target);
            if (in.call) mark(in.next);
        }
    }
    /* regions: contiguous sorted translated instructions, gaps split */
    std::vector<uint32_t> keys;
    keys.reserve(ins_.size());
    for (const auto& [off, in] : ins_) keys.push_back(off);
    const size_t cap = 128;
    uint32_t prev_end = 0xffffffffu;
    for (uint32_t off : keys) {
        Ins& in = ins_.at(off);
        bool joins = !regions_.empty() && regions_.back().size() < cap && prev_end == off;
        if (!joins) {
            regions_.emplace_back();
            in.label = true;
        }
        in.region = int(regions_.size() - 1);
        in.index = int(regions_.back().size());
        regions_.back().push_back(off);
        prev_end = in.next;
    }
    for (auto& [off, in] : ins_) {
        if (!in.label) continue;
        entries_.push_back({off, {in.region, in.index}});
    }
    std::sort(entries_.begin(), entries_.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
}

void Emitter::detect_waits() {
    waits_.clear();
    wait_heads_.clear();
    for (auto& [off, in] : ins_) in.wait_branch = -1;
    for (int r = 0; r < int(regions_.size()); ++r) {
        const auto& keys = regions_[size_t(r)];
        for (int bi = 0; bi < int(keys.size()); ++bi) {
            Ins& br = ins_.at(keys[size_t(bi)]);
            if (!br.translatable || !br.has_target || !(br.jcc || br.jmp)) continue;
            if (x86::flow(br.x) == x86::Flow::Loop) continue;   /* LOOP counts: never a wait */
            auto hit = ins_.find(br.target);
            if (hit == ins_.end() || hit->second.region != r) continue;
            const int hi = hit->second.index;
            if (hi < 0 || hi >= bi) continue;
            bool ok = true;
            for (int j = hi; j < bi; ++j) {
                const Ins& b = ins_.at(keys[size_t(j)]);
                if (!b.falls || b.jcc || b.jmp || b.call || b.ret || b.has_target || !pure_ins(b)) {
                    ok = false;
                    break;
                }
            }
            if (!ok) continue;
            WaitLoop w;
            w.region = r;
            w.head = hi;
            w.branch = bi;
            w.head_addr = br.target;
            const int id = int(waits_.size());
            waits_.push_back(w);
            br.wait_branch = id;
            wait_heads_[{r, hi}].push_back(id);
        }
    }
}

int Emitter::target_in_region(uint32_t target, int region) const {
    auto it = ins_.find(target);
    if (it == ins_.end() || it->second.region != region) return -1;
    return it->second.index;
}

void Emitter::emit_wait_skip(std::ostringstream& body, int id) const {
    if (id < 0 || id >= int(waits_.size())) return;
    const std::string w = "wl" + std::to_string(id);
    body << "    " << lazy_flush() << "\n";
    body << "    if (" << w << ".valid && " << w << ".r[0] == eax_ && " << w << ".r[1] == ecx_ && "
         << w << ".r[2] == edx_ && " << w << ".r[3] == ebx_ && " << w << ".r[4] == esp_ && "
         << w << ".r[5] == ebp_ && " << w << ".r[6] == esi_ && " << w << ".r[7] == edi_ && "
         << w << ".fl == fl_) {\n";
    body << "        uint64_t used_ = n_ - " << w << ".n;\n";
    body << "        uint32_t pt_ = cpu->ticks - " << w << ".ticks;\n";
    body << "        if (used_ && (uint64_t)pt_ == used_ && (uint64_t)(" << w
         << ".ticks & (DOS_AUDIO_CHUNK_STEPS - 1u)) + used_ < DOS_AUDIO_CHUNK_STEPS) {\n";
    body << "            uint64_t laps_ = (DOS_AUDIO_CHUNK_STEPS - 1u - (cpu->ticks & (DOS_AUDIO_CHUNK_STEPS - 1u))) / (uint32_t)used_;\n";
    body << "            const uint64_t room_ = limit_ > n_ ? (limit_ - n_) / used_ : 0u;\n";
    body << "            if (laps_ > room_) laps_ = room_;\n";
    body << "            if (laps_) { ticks_ += (uint32_t)(laps_ * used_); n_ += laps_ * used_; }\n";
    body << "        }\n    }\n";
}

std::string Emitter::run(EmitStats& stats) {
    select(stats);
    plan();
    detect_waits();
    stats.compiled = ins_.size();
    stats.regions = regions_.size();
    stats.entries = entries_.size();
    if (ins_.empty()) return {};
    std::ostringstream o;
    o << "/* Generated DOS x86 regions (m0recomp).  Do not edit. */\n";
    o << "#include \"dos_gen.h\"\n#include <stdint.h>\n\n";
    o << "static int dos_gen_dispatch(DosX86 *cpu, const DosX86Bus *bus, uint64_t limit, "
         "uint64_t *executed);\n\n";
    for (size_t r = 0; r < regions_.size(); ++r) {
        const auto& keys = regions_[r];
        o << "static int r_" << r << "(DosX86 *cpu, const DosX86Bus *bus, int entry, "
             "uint64_t limit_, uint64_t *executed) {\n";
        o << "    uint32_t eax_ = cpu->reg[0], ecx_ = cpu->reg[1], edx_ = cpu->reg[2], "
             "ebx_ = cpu->reg[3];\n";
        o << "    uint32_t esp_ = cpu->reg[4], ebp_ = cpu->reg[5], esi_ = cpu->reg[6], "
             "edi_ = cpu->reg[7];\n";
        o << "    uint32_t fl_ = cpu->eflags, ip_ = cpu->eip, ticks_ = cpu->ticks;\n";
        o << "    DosGenLazy lf_cf_ = {0}, lf_oth_ = {0};\n";
        o << "    uint16_t lf_cf_mask_ = 0, lf_oth_mask_ = 0;\n";
        o << "    uint64_t n_ = 0;\n";
        o << "    int repeated_ = cpu->repeated;\n";
        o << "    int flat0_ = dos_gen_seg_flat(cpu, 0u), flat1_ = dos_gen_seg_flat(cpu, 1u);\n";
        o << "    int flat2_ = dos_gen_seg_flat(cpu, 2u), flat3_ = dos_gen_seg_flat(cpu, 3u);\n";
        o << "    int flat4_ = dos_gen_seg_flat(cpu, 4u), flat5_ = dos_gen_seg_flat(cpu, 5u);\n";
        o << "    (void)limit_; (void)executed;\n";
        uint32_t end = 0;
        for (uint32_t off : keys) end = std::max<uint32_t>(end, off + ins_.at(off).x.len);
        o << "    const uint8_t *const ram_ = bus->direct && bus->direct_size >= " << hex32(end)
          << " ? bus->direct : 0;\n";
        if (opt_.real16) {
            o << "    const uint32_t csb_ = cpu->seg[1].base;\n";
            o << "    if (csb_ > " << hex32(keys.front()) << " || " << hex32(end)
              << " - csb_ > 0x10000u) return 0;\n";
        }
        for (size_t id = 0; id < waits_.size(); ++id) {
            if (waits_[id].region != int(r)) continue;
            o << "    struct { uint32_t r[8]; uint32_t fl; uint32_t ticks; uint64_t n; int valid; } wl"
              << id << " = {{0,0,0,0,0,0,0,0},0,0,0,0};\n";
        }
        std::vector<std::string> pres(keys.size()), bodies(keys.size());
        for (size_t i = 0; i < keys.size(); ++i) {
            std::ostringstream pre, body;
            emit_ins(pre, body, ins_.at(keys[i]), int(r), i, keys);
            pres[i] = pre.str();
            bodies[i] = body.str();
        }
        /* The entry guard covers one instruction and the region chains past it, so
         * each straight run checks its own bytes: a run starts at a jump target or
         * after an instruction that may write memory (self-modifying code). */
        auto writes = [&](size_t i) {
            const std::string text = pres[i] + bodies[i];       /* a software interrupt service writes too */
            return text.find("dos_gen_wr") != std::string::npos || text.find("dos_gen_int") != std::string::npos; };
        std::set<int> targets;          /* instructions some other one jumps to inside the region */
        for (size_t i = 0; i < keys.size(); ++i) {
            const std::string text = pres[i] + bodies[i];
            for (size_t at = text.find("goto L_"); at != std::string::npos; at = text.find("goto L_", at + 1))
                targets.insert(std::atoi(text.c_str() + at + 7));
        }
        auto starts_run = [&](size_t i) {
            return i == 0 || targets.count(ins_.at(keys[i]).index) || writes(i - 1) ||
                   ins_.at(keys[i - 1]).next != keys[i];
        };
        /* the condition under which the run from instruction i no longer holds its translated bytes */
        auto changed = [&](size_t i) {
                const Ins& in = ins_.at(keys[i]);
                std::ostringstream bytes;
                unsigned count = 0;
                for (size_t k = i; k < keys.size() && (k == i || !starts_run(k)); ++k)
                    for (unsigned b = 0; b < ins_.at(keys[k]).x.len; ++b, ++count) {
                        char hex[8];
                        snprintf(hex, sizeof hex, "\\x%02X", keys[k] + b < opt_.memory.size() ? opt_.memory[keys[k] + b] : 0);
                        bytes << hex;
                    }
                /* word compares: the last one overlaps the previous one, no byte loop */
                const std::string lit = bytes.str();
                std::ostringstream same;
                const unsigned word = count >= 8 ? 8 : count >= 4 ? 4 : count >= 2 ? 2 : 1;
                for (unsigned at = 0; at < count; at += word) {
                    const unsigned from = at + word > count ? count - word : at;
                    same << (at ? " && " : "") << "DOS_GEN_SAME(" << hex32(in.addr + from) << ", \""
                         << lit.substr(4 * from, 4 * word) << "\", " << word << "u)";
                }
                return "ram_ ? !(" + same.str() + ")\n             : !dos_gen_bytes_match(bus, " + hex32(in.addr) +
                       ", (const uint8_t *)\"" + lit + "\", " + std::to_string(count) + "u)";
        };
        o << "    switch (entry) {\n";
        for (size_t i = 0; i < keys.size(); ++i) {
            const Ins& in = ins_.at(keys[i]);
            if (!in.label) continue;
            if (starts_run(i)) o << "    case " << in.index << ": goto L_" << in.index << ";\n";
            else o << "    case " << in.index << ": if (" << changed(i) << ") return 0; goto L_" << in.index << ";\n";
        }
        o << "    default: return 0;\n    }\n";
        for (size_t i = 0; i < keys.size(); ++i) {
            const Ins& in = ins_.at(keys[i]);
            o << "L_" << in.index << ":\n";
            o << "    ip_ = " << ipx(in.addr) << ";\n";
            o << "    if (n_ >= limit_) goto out;\n";
            if (starts_run(i)) o << "    if (" << changed(i) << ") goto out;\n";
            auto wh = wait_heads_.find({int(r), in.index});
            if (wh != wait_heads_.end()) {
                o << "    " << lazy_flush() << "\n";
                for (int id : wh->second) {
                    o << "    wl" << id << ".r[0] = eax_; wl" << id << ".r[1] = ecx_; wl" << id
                      << ".r[2] = edx_; wl" << id << ".r[3] = ebx_; wl" << id << ".r[4] = esp_; wl"
                      << id << ".r[5] = ebp_; wl" << id << ".r[6] = esi_; wl" << id
                      << ".r[7] = edi_; wl" << id << ".fl = fl_; wl" << id
                      << ".ticks = ticks_; wl" << id << ".n = n_; wl" << id << ".valid = 1;\n";
                }
            }
            o << pres[i];
            o << "    ++n_;\n";
            o << "    repeated_ = 0;\n";
            o << bodies[i];
        }
        o << "out:\n";
        o << "    " << lazy_flush() << "\n";
        o << "    cpu->reg[0] = eax_; cpu->reg[1] = ecx_; cpu->reg[2] = edx_; cpu->reg[3] = ebx_;\n";
        o << "    cpu->reg[4] = esp_; cpu->reg[5] = ebp_; cpu->reg[6] = esi_; cpu->reg[7] = edi_;\n";
        o << "    cpu->eflags = fl_; cpu->eip = ip_; cpu->ticks = ticks_; cpu->repeated = repeated_ != 0;\n";
        o << "    *executed = n_;\n";
        o << "    return n_ != 0;\n}\n\n";
    }
    /* guard bytes and entry table */
    std::vector<uint8_t> guard;
    struct EntryRow { uint32_t addr; const Ins* in; uint32_t goff; uint8_t glen; };
    std::vector<EntryRow> rows;
    for (const auto& [addr, ri] : entries_) {
        const Ins& in = ins_.at(addr);
        EntryRow row{addr, &in, (uint32_t)guard.size(), in.x.len};
        for (unsigned k = 0; k < in.x.len && addr + k < opt_.memory.size(); ++k)
            guard.push_back(opt_.memory[addr + k]);
        rows.push_back(row);
    }
    o << "static const uint8_t dos_gen_guard[] = {\n";
    for (size_t i = 0; i < guard.size(); ++i) {
        char b[8]; snprintf(b, sizeof b, "0x%02X,", guard[i]);
        o << b;
        if ((i & 15) == 15 || i + 1 == guard.size()) o << "\n";
    }
    if (guard.empty()) o << "0\n";
    o << "};\n";
    o << "struct DosGenEntry { uint32_t addr; uint16_t region; uint16_t index; "
         "uint32_t guard; uint8_t len; };\n";
    o << "static const struct DosGenEntry dos_gen_entries[] = {\n";
    for (const auto& e : rows)
        o << "    {" << hex32(e.addr) << ", " << e.in->region << "u, " << e.in->index
          << "u, " << e.goff << "u, " << unsigned(e.glen) << "u},\n";
    o << "};\n";
    o << "static int dos_gen_dispatch(DosX86 *cpu, const DosX86Bus *bus, uint64_t limit, "
         "uint64_t *executed) {\n";
    if (opt_.real16) {
        o << "    if ((cpu->cr0 & 1u) || cpu->seg[X86_CS].default32 || cpu->seg[X86_SS].default32 ||\n";
        o << "        cpu->eip > 0xffffu) return 0;\n";
        o << "    const uint32_t pc = cpu->seg[X86_CS].base + cpu->eip;\n";
    } else {
        o << "    if (!(cpu->cr0 & 1u) || !cpu->seg[X86_CS].default32 || !cpu->seg[X86_SS].default32 ||\n";
        o << "        cpu->seg[X86_CS].base != 0) return 0;\n";
        o << "    const uint32_t pc = cpu->eip;\n";
    }
    o << "    int lo = 0, hi = (int)(sizeof dos_gen_entries / sizeof dos_gen_entries[0]) - 1;\n";
    o << "    while (lo <= hi) {\n";
    o << "        const int mid = (lo + hi) / 2;\n";
    o << "        if (dos_gen_entries[mid].addr < pc) lo = mid + 1;\n";
    o << "        else if (dos_gen_entries[mid].addr > pc) hi = mid - 1;\n";
    o << "        else { lo = mid; hi = -1; break; }\n";
    o << "    }\n";
    o << "    if (lo < 0 || lo >= (int)(sizeof dos_gen_entries / sizeof dos_gen_entries[0]) ||\n";
    o << "        dos_gen_entries[lo].addr != pc) return 0;\n";
    o << "    const struct DosGenEntry *e = &dos_gen_entries[lo];\n";
    o << "    if (!dos_gen_bytes_match(bus, pc, dos_gen_guard + e->guard, e->len)) return 0;\n";
    o << "    switch (e->region) {\n";
    for (size_t r = 0; r < regions_.size(); ++r)
        o << "    case " << r << ": return r_" << r << "(cpu, bus, e->index, limit, executed);\n";
    o << "    default: return 0;\n    }\n}\n\n";
    o << "int dos_gen_step(DosX86 *cpu, const DosX86Bus *bus, uint64_t limit, uint64_t *executed) {\n";
    o << "    *executed = 0;\n";
    o << "    return dos_gen_dispatch(cpu, bus, limit, executed);\n";
    o << "}\n";
    return o.str();
}

void Emitter::emit_ins(std::ostringstream& pre, std::ostringstream& body, const Ins& in,
                       int region, size_t idx, const std::vector<uint32_t>& keys) const {
    const x86::Insn& x = in.x;
    const bool seq_inside = (idx + 1 < keys.size() && keys[idx + 1] == in.next);
    const uint8_t op = x.ext ? x.ext_op : x.op;
    const unsigned ow = x.operand32 ? 4u : 2u;
    auto finish_seq = [&]() {
        body << "    ip_ = " << ipx(in.next) << ";\n";
        body << "    ++ticks_; dos_gen_after(cpu, bus, ip_, ticks_);\n";
        if (!seq_inside) body << "    goto out;\n";
    };
    /* a new SS may leave the flat 32-bit model the dispatcher checks */
    auto finish_segment = [&](std::ostringstream& out, unsigned seg) {
        finish_seq();
        if (seg == 2 && seq_inside && !opt_.real16) out << "    if (!cpu->seg[2].default32) goto out;\n";
    };
    auto emit_branch = [&](const std::string& cond, bool mask16) {
        uint32_t target = (uint32_t)((int64_t)in.next + (int64_t)x.rel);
        if (mask16 && !opt_.real16) target &= 0xffffu;
        const std::string c = tmp();
        body << "    { int " << c << " = " << cond << ";\n";
        body << "      if (" << c << ") {\n";
        const int ti = target_in_region(target, region);
        body << "        ip_ = " << ipx(target) << ";\n";
        body << "        ++ticks_; dos_gen_after(cpu, bus, ip_, ticks_);\n";
        if (in.wait_branch >= 0) emit_wait_skip(body, in.wait_branch);
        if (ti >= 0) body << "        goto L_" << ti << ";\n";
        else body << "        goto out;\n";
        body << "      } else {\n";
        body << "        ip_ = " << ipx(in.next) << ";\n";
        body << "        ++ticks_; dos_gen_after(cpu, bus, ip_, ticks_);\n";
        if (!seq_inside) body << "        goto out;\n";
        body << "      }\n    }\n";
    };

    auto emit_jcc = [&](unsigned code, bool mask16) {
        unsigned mask;
        switch (code) {
        case 0: case 1: mask = 2048u; break;
        case 2: case 3: mask = 1u; break;
        case 4: case 5: mask = 64u; break;
        case 6: case 7: mask = 1u | 64u; break;
        case 8: case 9: mask = 128u; break;
        case 10: case 11: mask = 4u; break;
        case 12: case 13: mask = 128u | 2048u; break;
        default: mask = 64u | 128u | 2048u; break;
        }
        body << "    " << lazy_need(mask) << "\n";
        emit_branch("dos_gen_cond(fl_, " + std::to_string(code) + "u)", mask16);
    };

    if (x.string_op) {
        const unsigned size = (op & 1) ? ow : 1u;
        const unsigned iw = x.address32 ? 4u : 2u;
        const uint32_t imask = iw == 4u ? 0xffffffffu : 0xffffu;
        const bool source = op <= 0xa7 || op == 0xac || op == 0xad;
        const bool dest = !(op == 0xac || op == 0xad);
        const bool compare = op == 0xa6 || op == 0xa7 || op == 0xae || op == 0xaf;
        const int seg = x.seg >= 0 ? x.seg : 3;
        const std::string cnt = tmp(), si = tmp(), di = tmp(), lin = tmp(), adv = tmp(),
                           val = tmp(), lins = tmp(), lind = tmp();
        pre << "    uint32_t " << cnt << " = " << reg_expr(1, iw == 4u ? 4u : 2u) << ";\n";
        pre << "    uint32_t " << si << " = " << reg_expr(6, iw == 4u ? 4u : 2u) << ";\n";
        if (dest) pre << "    uint32_t " << di << " = " << reg_expr(7, iw == 4u ? 4u : 2u) << ";\n";
        pre << "    uint32_t " << lins << " = 0, " << lind << " = 0;\n";
        pre << "    if (" << (x.rep ? cnt + " != 0u" : "1") << ") {\n";
        if (source) {
            pre << "        if (!dos_gen_mem_ok(cpu, " << seg << "u, " << si << ", " << size
                << "u)) goto out;\n";
            pre << "        " << lins << " = cpu->seg[" << seg << "u].base + " << si << ";\n";
        }
        if (dest) {
            pre << "        if (!dos_gen_mem_ok(cpu, 0u, " << di << ", " << size
                << "u)) goto out;\n";
            pre << "        " << lind << " = cpu->seg[0].base + " << di << ";\n";
        }
        pre << "    }\n";
        body << "    if (" << (x.rep ? cnt + " != 0u" : "1") << ") {\n";
        body << "        uint32_t " << val << " = "
             << (source ? "dos_gen_rd(bus, " + lins + ", " + std::to_string(size) + "u)" : reg_expr(0, size))
             << ";\n";
        body << "        uint32_t " << adv << " = (fl_ & 0x400u) ? (0u - " << size << "u) : " << size << "u;\n";
        if (source)
            body << "        " << reg_store(6, iw == 4u ? 4u : 2u, "(" + si + " + " + adv + ")") << "\n";
        if (dest) {
            if (compare) {
                const std::string cr = tmp();
                body << "        { uint32_t " << cr << " = dos_gen_lazy_alu(&fl_, 7u, " << size << "u, "
                     << val << ", dos_gen_rd(bus, " << lind << ", " << size << "u)"
                     << lazy_alu_args() << "); (void)" << cr << "; }\n";
            } else {
                body << "        dos_gen_wr(bus, " << lind << ", " << size << "u, " << val << ");\n";
            }
            body << "        " << reg_store(7, iw == 4u ? 4u : 2u, "(" + di + " + " + adv + ")") << "\n";
        } else {
            body << "        " << reg_store(0, size, val) << "\n";
        }
        if (x.rep) {
            const std::string rc = tmp();
            body << "        uint32_t " << rc << " = " << cnt << " - 1u;\n";
            body << "        " << reg_store(1, iw == 4u ? 4u : 2u, rc) << "\n";
            std::string more = rc + " != 0u";
            if (compare) {
                more += std::string(" && (((fl_ & 64u) != 0) == ") + (x.rep == 0xf3 ? "1" : "0") + ")";
                body << "        " << lazy_need(64u) << "\n";
            }
            body << "        if (" << more << ") { ip_ = " << ipx(in.addr)
                 << "; repeated_ = 1; ++ticks_; dos_gen_after(cpu, bus, ip_, ticks_); goto out; }\n";
        }
        body << "    }\n";
        finish_seq();
        return;
    }

    if (x.ext) {
        if (op >= 0x80 && op <= 0x8f) {
            emit_jcc(op & 15, ow == 2);
        } else if (op == 0xb6 || op == 0xb7 || op == 0xbe || op == 0xbf) {
            const unsigned sw = (op == 0xb6 || op == 0xbe) ? 1u : 2u;
            Rm rm = prepare_rm(in, sw, pre);
            const std::string v = tmp();
            body << "    { uint32_t " << v << " = (uint32_t)(" << rm_read(in, rm, sw) << ");\n";
            if (op == 0xbe) body << "      " << v << " = (uint32_t)dos_gen_sext(" << v << ", 1u);\n";
            if (op == 0xbf) body << "      " << v << " = (uint32_t)dos_gen_sext(" << v << ", 2u);\n";
            body << "      " << reg_store(x.reg, ow, v) << "\n    }\n";
            finish_seq();
        } else if (op == 0xaf) {
            Rm rm = prepare_rm(in, ow, pre);
            const std::string a = reg_expr(x.reg, ow), v = tmp();
            body << "    " << lazy_flush() << "\n";
            body << "    { uint32_t " << v << " = dos_gen_imul_r(&fl_, " << ow << "u, " << a
                 << ", " << rm_read(in, rm, ow) << ");\n";
            body << "      " << reg_store(x.reg, ow, v) << "\n    }\n";
            finish_seq();
        }
    } else if (op <= 0x3b && (op & 7) <= 3 && op >= 0x00 && (op & 0xf0) < 0x40) {
        /* The 0x00-0x3b ALU encodings; the range check above excludes
           segment pushes/pops and other opcodes. */
        const unsigned width = (op & 1) ? ow : 1u;
        const unsigned operation = (op >> 3) & 7;
        if (op & 2) {
            Rm rm = prepare_rm(in, width, pre);
            const std::string v = tmp();
            body << "    { uint32_t " << v << " = dos_gen_lazy_alu(&fl_, " << operation << "u, "
                 << width << "u, " << reg_expr(x.reg, width) << ", " << rm_read(in, rm, width)
                 << lazy_alu_args() << ");\n";
            if (operation != 7) body << "      " << reg_store(x.reg, width, v) << "\n";
            body << "    }\n";
        } else {
            Rm rm = prepare_rm(in, width, pre);
            const std::string v = tmp();
            body << "    { uint32_t " << v << " = dos_gen_lazy_alu(&fl_, " << operation << "u, "
                 << width << "u, " << rm_read(in, rm, width) << ", "
                 << reg_expr(x.reg, width) << lazy_alu_args() << ");\n";
            if (operation != 7) body << "      " << rm_write(in, rm, width, v) << "\n";
            body << "    }\n";
        }
        finish_seq();
    } else if ((op < 0x40 && ((op & 7) == 4 || (op & 7) == 5)) || op == 0xa8 || op == 0xa9) {
        const unsigned width = (op & 1) ? ow : 1u;
        const unsigned operation = (op == 0xa8 || op == 0xa9) ? 4u : unsigned((op >> 3) & 7);
        uint32_t imm = x.imm_val;
        if (width == 1) imm &= 0xffu;
        else if (width == 2) imm &= 0xffffu;
        const std::string v = tmp();
        body << "    { uint32_t " << v << " = dos_gen_lazy_alu(&fl_, " << operation << "u, "
             << width << "u, " << reg_expr(0, width) << ", " << hex32(imm) << lazy_alu_args() << ");\n";
        if (op != 0xa8 && op != 0xa9 && operation != 7)
            body << "      " << reg_store(0, width, v) << "\n";
        body << "    }\n";
        finish_seq();
    } else if (op >= 0xa0 && op <= 0xa3) {
        const unsigned width = (op & 1) ? ow : 1u;
        const int seg = x.seg >= 0 ? x.seg : 3;
        const std::string off = tmp(), lin = tmp();
        pre << "    uint32_t " << off << " = "
            << (x.address32 ? hex32(x.addr32) : hex32(x.addr16)) << ";\n";
        pre << "    if (!dos_gen_mem_ok(cpu, " << seg << "u, " << off << ", " << width
            << "u)) goto out;\n";
        pre << "    uint32_t " << lin << " = cpu->seg[" << seg << "u].base + " << off << ";\n";
        if (op == 0xa0 || op == 0xa1)
            body << "    " << reg_store(0, width, "dos_gen_rd(bus, " + lin + ", " + std::to_string(width) + "u)") << "\n";
        else
            body << "    dos_gen_wr(bus, " << lin << ", " << width << "u, "
                 << reg_expr(0, width) << ");\n";
        finish_seq();
    } else if (op >= 0x40 && op <= 0x4f) {
        const int r = op & 7;
        const bool dec = (op & 8) != 0;
        const std::string v = tmp();
        body << "    { uint32_t " << v << " = dos_gen_lazy_incdec(" << (dec ? 1 : 0) << "u, " << ow
             << "u, " << reg_expr(r, ow) << ", &lf_oth_, &lf_oth_mask_);\n";
        body << "      " << reg_store(r, ow, v) << "\n    }\n";
        finish_seq();
    } else if (op >= 0x50 && op <= 0x57) {
        emit_push(reg_expr(op - 0x50, ow), ow, pre, body);
        finish_seq();
    } else if (op >= 0x58 && op <= 0x5f) {
        emit_pop(op - 0x58, ow, pre, body);
        finish_seq();
    } else if (op == 0x68 || op == 0x6a) {
        uint32_t value = x.imm_val;
        if (op == 0x6a) value = (uint32_t)(int32_t)(int8_t)x.imm[0];
        emit_push(hex32(value), ow, pre, body);
        finish_seq();
    } else if (op == 0x69 || op == 0x6b) {
        Rm rm = prepare_rm(in, ow, pre);
        const unsigned size = op == 0x69 ? ow : 1u;
        uint32_t raw = x.imm_val;
        if (size == 1) raw &= 0xffu;
        else if (size == 2) raw &= 0xffffu;
        const uint32_t rhs = sx(raw, size);
        const std::string v = tmp();
        body << "    " << lazy_flush() << "\n";
        body << "    { uint32_t " << v << " = dos_gen_imul_r(&fl_, " << ow << "u, "
             << rm_read(in, rm, ow) << ", " << hex32(rhs) << ");\n";
        body << "      " << reg_store(x.reg, ow, v) << "\n    }\n";
        finish_seq();
    } else if (op >= 0x70 && op <= 0x7f) {
        emit_jcc(op & 15, false);
    } else if (op >= 0xe0 && op <= 0xe3) {
        const unsigned width = x.address32 ? 4u : 2u;
        const std::string n = tmp();
        body << "    uint32_t " << n << " = " << reg_expr(1, width) << ";\n";
        if (op == 0xe3) {
            emit_branch("!" + n, false);
        } else {
            body << "    " << n << " = (" << n << " - 1u) & " << (width == 4u ? "0xffffffffu" : "0xffffu") << ";\n";
            body << "    " << reg_store(1, width, n) << "\n";
            if (op == 0xe2) {
                emit_branch(n + " != 0u", false);
            } else {                                  /* LOOPE (ZF) / LOOPNE (!ZF) */
                body << "    " << lazy_need(64u) << "\n";
                emit_branch(n + " != 0u && dos_gen_cond(fl_, " + (op == 0xe1 ? "4u)" : "5u)"), false);
            }
        }
    } else if (op == 0x80 || op == 0x81 || op == 0x83) {
        const unsigned width = op == 0x80 ? 1u : ow;
        const unsigned operation = x.reg & 7;
        uint32_t imm = x.imm_val;
        if (op == 0x83) imm = (uint32_t)(int32_t)(int8_t)imm;
        if (width == 1) imm &= 0xffu;
        else if (width == 2) imm &= 0xffffu;
        Rm rm = prepare_rm(in, width, pre);
        const std::string v = tmp();
        body << "    { uint32_t " << v << " = dos_gen_lazy_alu(&fl_, " << operation << "u, "
             << width << "u, " << rm_read(in, rm, width) << ", " << hex32(imm) << lazy_alu_args() << ");\n";
        if (operation != 7) body << "      " << rm_write(in, rm, width, v) << "\n";
        body << "    }\n";
        finish_seq();
    } else if (op == 0x84 || op == 0x85) {
        const unsigned width = (op & 1) ? ow : 1u;
        Rm rm = prepare_rm(in, width, pre);
        const std::string v = tmp();
        body << "    { uint32_t " << v << " = dos_gen_lazy_alu(&fl_, 4u, " << width << "u, "
             << rm_read(in, rm, width) << ", " << reg_expr(x.reg, width) << lazy_alu_args() << ");\n";
        body << "      (void)" << v << ";\n    }\n";
        finish_seq();
    } else if (op == 0x86 || op == 0x87) {
        const unsigned width = (op & 1) ? ow : 1u;
        Rm rm = prepare_rm(in, width, pre);
        const std::string old = tmp(), rv = tmp();
        body << "    { uint32_t " << old << " = " << rm_read(in, rm, width) << ";\n";
        body << "      uint32_t " << rv << " = " << reg_expr(x.reg, width) << ";\n";
        body << "      " << rm_write(in, rm, width, rv) << "\n";
        body << "      " << reg_store(x.reg, width, old) << "\n    }\n";
        finish_seq();
    } else if (op == 0x88 || op == 0x89 || op == 0x8a || op == 0x8b) {
        const unsigned width = (op & 1) ? ow : 1u;
        Rm rm = prepare_rm(in, width, pre);
        if (op == 0x88 || op == 0x89) {
            body << "    " << rm_write(in, rm, width, reg_expr(x.reg, width)) << "\n";
        } else {
            body << "    " << reg_store(x.reg, width, rm_read(in, rm, width)) << "\n";
        }
        finish_seq();
    } else if (op == 0x8d) {
        body << "    " << reg_store(x.reg, ow, offset_expr(x)) << "\n";
        finish_seq();
    } else if (op == 0x90) {
        finish_seq();
    } else if (op == 0x06 || op == 0x0e || op == 0x16 || op == 0x1e) {
        emit_push("(uint32_t)cpu->seg[" + std::to_string(op >> 3) + "u].selector", ow, pre, body);
        finish_seq();
    } else if (op == 0x07 || op == 0x17 || op == 0x1f) {
        const std::string lin = tmp();
        pre << "    if (!dos_gen_mem_ok(cpu, 2u, " << sp_off() << ", " << ow << "u)) goto out;\n";
        pre << "    uint32_t " << lin << " = cpu->seg[2].base + " << sp_off() << ";\n";
        emit_load_segment(body, op >> 3, "dos_gen_rd(bus, " + lin + ", " + std::to_string(ow) + "u)");
        body << "    esp_ = " << sp_add(std::to_string(ow) + "u") << ";\n";
        finish_segment(body, op >> 3);
    } else if (op == 0x8c) {
        const unsigned width = x.mod_is_reg ? ow : 2u;
        Rm rm = prepare_rm(in, width, pre);
        body << "    " << rm_write(in, rm, width, "(uint32_t)cpu->seg[" + std::to_string(x.reg & 7) + "u].selector") << "\n";
        finish_seq();
    } else if (op == 0x8e) {
        Rm rm = prepare_rm(in, 2, pre);
        emit_load_segment(body, x.reg & 7, rm_read(in, rm, 2));
        finish_segment(body, x.reg & 7);
    } else if (op == 0xcd) {
        /* the services see and may change the whole CPU: the registers go there and come back */
        body << "    " << spill() << " cpu->eip = " << ipx(in.next) << ";\n";
        body << "    if (!dos_gen_int(cpu, bus, " << unsigned(x.imm[0]) << "u)) { --n_; goto out; }\n";
        body << "    " << reload() << "\n";
        body << "    if (cpu->halted || ip_ != " << ipx(in.next) << ") goto out;\n";
        if (opt_.real16) body << "    if (cpu->seg[1].base != csb_) goto out;\n";
        if (!seq_inside) body << "    goto out;\n";
    } else if ((op >= 0xe4 && op <= 0xe7) || (op >= 0xec && op <= 0xef)) {
        const unsigned width = (op & 1) ? ow : 1u;
        const bool output = (op & 2) != 0;
        const std::string port = op < 0xec ? std::to_string(unsigned(x.imm[0])) + "u" : "(edx_ & 0xffffu)";
        const std::string v = tmp();
        body << "    " << spill() << " cpu->eip = " << ipx(in.next) << ";\n";
        body << "    { uint32_t " << v << " = " << reg_expr(0, width) << ";\n";
        body << "      if (!bus->port || !bus->port(bus, cpu, (uint16_t)" << port << ", " << width << "u, "
             << (output ? "true" : "false") << ", &" << v << ")) { --n_; goto out; }\n";
        if (!output) body << "      " << reg_store(0, width, v) << "\n";
        body << "    }\n";
        finish_seq();
    } else if (op >= 0x91 && op <= 0x97) {
        const int r = op & 7;
        const std::string a = tmp();
        body << "    { uint32_t " << a << " = " << reg_expr(r, ow) << ";\n";
        body << "      " << reg_store(r, ow, reg_expr(0, ow)) << "\n";
        body << "      " << reg_store(0, ow, a) << "\n    }\n";
        finish_seq();
    } else if (op >= 0xb0 && op <= 0xb7) {
        body << "    " << reg_store(op - 0xb0, 1, hex32(x.imm[0])) << "\n";
        finish_seq();
    } else if (op >= 0xb8 && op <= 0xbf) {
        uint32_t imm = x.imm_val;
        if (ow == 2) imm &= 0xffffu;
        body << "    " << reg_store(op - 0xb8, ow, hex32(imm)) << "\n";
        finish_seq();
    } else if (op == 0xc0 || op == 0xc1 || op == 0xd0 || op == 0xd1 || op == 0xd2 || op == 0xd3) {
        const unsigned width = (op & 1) ? ow : 1u;
        const unsigned operation = x.reg & 7;
        std::string cnt;
        if (op == 0xc0 || op == 0xc1) cnt = std::to_string(x.imm[0]);
        else if (op == 0xd2 || op == 0xd3) cnt = "(ecx_ & 255u)";
        else cnt = "1";
        Rm rm = prepare_rm(in, width, pre);
        const std::string c = tmp(), r = tmp();
        body << "    " << lazy_flush() << "\n";
        body << "    { unsigned " << c << " = (unsigned)(" << cnt << ") & 31u;\n";
        body << "      if (" << c << ") {\n";
        body << "        uint32_t " << r << " = dos_gen_shift(&fl_, " << operation << "u, "
             << width << "u, " << rm_read(in, rm, width) << ", " << c << ");\n";
        body << "        " << rm_write(in, rm, width, r) << "\n";
        body << "      }\n    }\n";
        finish_seq();
    } else if (op == 0xc2 || op == 0xc3) {
        const std::string lin = tmp(), v = tmp();
        pre << "    if (!dos_gen_mem_ok(cpu, 2u, " << sp_off() << ", " << ow << "u)) goto out;\n";
        pre << "    uint32_t " << lin << " = cpu->seg[2].base + " << sp_off() << ";\n";
        const uint32_t adjust = op == 0xc2 ? (x.imm_val & 0xffffu) : 0u;
        body << "    { uint32_t " << v << " = dos_gen_rd(bus, " << lin << ", " << ow << "u);\n";
        body << "      esp_ = " << sp_add(std::to_string(ow) + "u + " + hex32(adjust)) << ";\n";
        body << "      ip_ = " << (ow == 4 ? v : "(" + v + " & 0xffffu)") << ";\n";
        body << "      ++ticks_; dos_gen_after(cpu, bus, ip_, ticks_);\n";
        body << "      goto out;\n    }\n";
    } else if (op == 0xc6 || op == 0xc7) {
        const unsigned width = (op & 1) ? ow : 1u;
        uint32_t imm = x.imm_val;
        if (width == 1) imm &= 0xffu;
        else if (width == 2) imm &= 0xffffu;
        Rm rm = prepare_rm(in, width, pre);
        body << "    " << rm_write(in, rm, width, hex32(imm)) << "\n";
        finish_seq();
    } else if (op == 0xe8) {
        const std::string retv = tmp();
        pre << "    uint32_t " << retv << " = " << ipx(in.next) << ";\n";
        emit_push(retv, ow, pre, body);
        uint32_t target = (uint32_t)((int64_t)in.next + (int64_t)x.rel);
        if (ow == 2 && !opt_.real16) target &= 0xffffu;
        body << "    ip_ = " << ipx(target) << ";\n";
        body << "    ++ticks_; dos_gen_after(cpu, bus, ip_, ticks_);\n";
        body << "    goto out;\n";
    } else if (op == 0xe9 || op == 0xeb) {
        uint32_t target = (uint32_t)((int64_t)in.next + (int64_t)x.rel);
        if (op == 0xe9 && ow == 2 && !opt_.real16) target &= 0xffffu;
        const int ti = target_in_region(target, region);
        body << "    ip_ = " << ipx(target) << ";\n";
        body << "    ++ticks_; dos_gen_after(cpu, bus, ip_, ticks_);\n";
        if (in.wait_branch >= 0) emit_wait_skip(body, in.wait_branch);
        if (ti >= 0) body << "    goto L_" << ti << ";\n";
        else body << "    goto out;\n";
    } else if (op == 0xf5 || op == 0xf8 || op == 0xf9 || op == 0xfa ||
               op == 0xfb || op == 0xfc || op == 0xfd) {
        if (op <= 0xf9) body << "    " << lazy_flush() << "\n";
        switch (op) {
        case 0xf5: body << "    fl_ ^= 1u;\n"; break;
        case 0xf8: body << "    fl_ &= ~1u;\n"; break;
        case 0xf9: body << "    fl_ |= 1u;\n"; break;
        case 0xfa: body << "    fl_ &= ~0x200u;\n"; break;
        case 0xfb: body << "    fl_ |= 0x200u;\n"; break;
        case 0xfc: body << "    fl_ &= ~0x400u;\n"; break;
        case 0xfd: body << "    fl_ |= 0x400u;\n"; break;
        default: break;
        }
        finish_seq();
    } else if (op == 0xf6 || op == 0xf7) {
        const unsigned width = (op & 1) ? ow : 1u;
        const unsigned group = x.reg & 7;
        if (group == 0) {
            const uint32_t imm = width == 1 ? (x.imm_val & 0xffu) :
                                 width == 2 ? (x.imm_val & 0xffffu) : x.imm_val;
            Rm rm = prepare_rm(in, width, pre);
            const std::string v = tmp();
            body << "    { uint32_t " << v << " = dos_gen_lazy_alu(&fl_, 4u, " << width << "u, "
                 << rm_read(in, rm, width) << ", " << hex32(imm) << lazy_alu_args() << ");\n";
            body << "      (void)" << v << ";\n    }\n";
            finish_seq();
        } else if (group == 2 || group == 3) {
            Rm rm = prepare_rm(in, width, pre);
            const std::string v = tmp();
            if (group == 2) {
                const uint32_t mask = width == 1 ? 0xffu : width == 2 ? 0xffffu : 0xffffffffu;
                body << "    { uint32_t " << v << " = (~(uint32_t)(" << rm_read(in, rm, width)
                     << ")) & " << hex32(mask) << ";\n";
                body << "      " << rm_write(in, rm, width, v) << "\n    }\n";
            } else {
                body << "    { uint32_t " << v << " = dos_gen_lazy_alu(&fl_, 5u, " << width
                     << "u, 0u, " << rm_read(in, rm, width) << lazy_alu_args() << ");\n";
                body << "      " << rm_write(in, rm, width, v) << "\n    }\n";
            }
            finish_seq();
        } else if (group == 4 || group == 5) {
            Rm rm = prepare_rm(in, width, pre);
            const std::string lo = tmp(), hi = tmp();
            body << "    " << lazy_flush() << "\n";
            body << "    { uint32_t " << lo << ", " << hi << ";\n";
            body << "      dos_gen_mul(&fl_, " << width << "u, " << reg_expr(0, width) << ", "
                 << rm_read(in, rm, width) << ", " << (group == 5 ? 1 : 0) << ", &" << lo << ", &" << hi << ");\n";
            if (width == 1) {
                body << "      " << reg_store(0, 2, "(" + lo + " | (" + hi + " << 8))") << "\n";
            } else {
                body << "      " << reg_store(0, width, lo) << "\n";
                body << "      " << reg_store(2, width, hi) << "\n";
            }
            body << "    }\n";
            finish_seq();
        } else if (group == 6 || group == 7) {
            Rm rm = prepare_rm(in, width, pre);
            const std::string val = tmp(), q = tmp(), r = tmp();
            pre << "    uint32_t " << val << " = (uint32_t)(" << rm_read(in, rm, width) << ");\n";
            pre << "    uint32_t " << q << " = 0, " << r << " = 0;\n";
            pre << "    if (!dos_gen_div(" << width << "u, eax_, edx_, " << val << ", "
                << (group == 7 ? 1 : 0) << ", &" << q << ", &" << r << ")) goto out;\n";
            if (width == 1) {
                body << "    " << reg_store(0, 1, q) << "\n";
                body << "    " << reg_store(4, 1, r) << "\n";
            } else {
                body << "    " << reg_store(0, width, q) << "\n";
                body << "    " << reg_store(2, width, r) << "\n";
            }
            finish_seq();
        }
    } else if (op == 0xfe || op == 0xff) {
        const unsigned width = op == 0xfe ? 1u : ow;
        const unsigned group = x.reg & 7;
        if (group <= 1) {
            Rm rm = prepare_rm(in, width, pre);
            const std::string v = tmp();
            body << "    { uint32_t " << v << " = dos_gen_lazy_incdec(" << (group ? 1 : 0) << "u, "
                 << width << "u, " << rm_read(in, rm, width)
                 << ", &lf_oth_, &lf_oth_mask_);\n";
            body << "      " << rm_write(in, rm, width, v) << "\n    }\n";
            finish_seq();
        } else if (op == 0xff && (group == 2 || group == 4)) {
            Rm rm = prepare_rm(in, width, pre);
            const std::string val = tmp();
            body << "    { uint32_t " << val << " = (uint32_t)(" << rm_read(in, rm, width) << ");\n";
            if (group == 2) {
                const std::string retv = tmp();
                pre << "    uint32_t " << retv << " = " << ipx(in.next) << ";\n";
                emit_push(retv, ow, pre, body);
            }
            if (width == 2) body << "      " << val << " &= 0xffffu;\n";
            body << "      ip_ = " << val << ";\n";
            body << "      ++ticks_; dos_gen_after(cpu, bus, ip_, ticks_);\n";
            body << "      goto out;\n    }\n";
        } else if (op == 0xff && group == 6) {
            Rm rm = prepare_rm(in, width, pre);
            const std::string val = tmp();
            body << "    { uint32_t " << val << " = (uint32_t)(" << rm_read(in, rm, width) << ");\n";
            emit_push(val, ow, pre, body);
            body << "    }\n";
            finish_seq();
        }
    }
}

} // namespace

std::string emit_code(const EmitOptions& options, EmitStats& stats) {
    Emitter emitter(options);
    return emitter.run(stats);
}

} // namespace m0boy::dos
