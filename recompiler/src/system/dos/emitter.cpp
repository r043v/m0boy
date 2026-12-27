/* DOS flat 32-bit x86 -> C regions.  Modeled after the WonderSwan emitter:
 * the static walk decodes from the entry and deepeel coverage heads, the
 * regions keep guest registers and flags in C locals, each entry is guarded
 * by its original instruction bytes, and everything not in the translated
 * subset goes back to dos_x86_execute. */
#include "m0boy/dos_emitter.h"
#include "m0boy/cpu/x86.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <set>
#include <sstream>
#include <vector>

namespace m0boy::dos {
namespace {

std::string hex32(uint32_t v) {
    char b[16];
    snprintf(b, sizeof b, "0x%08Xu", v);
    return b;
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
};

bool supported(const x86::Insn& x) {
    if (!x.flat || !x.operand32 || !x.address32 || x.rep || x.string_op || x.lock_prefixes)
        return false;
    if (x.ext) {
        const uint8_t e = x.ext_op;
        if (e >= 0x80 && e <= 0x8f) return true;               /* Jcc rel16/32 */
        if (e == 0xb6 || e == 0xb7 || e == 0xbe || e == 0xbf) return true; /* MOVZX/MOVSX */
        return false;
    }
    const uint8_t op = x.op;
    if (op <= 0x3b && (op & 7) <= 3) return true;              /* ALU r/m,r and r,r/m */
    if (op < 0x40 && ((op & 7) == 4 || (op & 7) == 5)) return true; /* AL/AX imm */
    if (op == 0xa8 || op == 0xa9) return true;                 /* TEST AL/AX imm */
    if (op >= 0x40 && op <= 0x4f) return true;                 /* INC/DEC r32 */
    if (op >= 0x50 && op <= 0x5f) return true;                 /* PUSH/POP r32 */
    if (op == 0x68 || op == 0x6a) return true;                 /* PUSH imm */
    if (op >= 0x70 && op <= 0x7f) return true;                 /* Jcc rel8 */
    if (op == 0x80 || op == 0x81 || op == 0x83) return true;   /* ALU group 1 */
    if (op == 0x84 || op == 0x85) return true;                 /* TEST r/m,r */
    if (op == 0x88 || op == 0x89 || op == 0x8a || op == 0x8b) return true; /* MOV */
    if (op == 0x8d) return true;                               /* LEA */
    if (op == 0x90) return true;                               /* NOP */
    if (op >= 0xb0 && op <= 0xbf) return true;                 /* MOV r,imm */
    if (op == 0xc2 || op == 0xc3) return true;                 /* RET */
    if (op == 0xc6 || op == 0xc7) return true;                 /* MOV r/m,imm */
    if (op == 0xe8 || op == 0xe9 || op == 0xeb) return true;   /* CALL/JMP rel */
    if (op == 0xf5 || op == 0xf8 || op == 0xf9 || op == 0xfa ||
        op == 0xfb || op == 0xfc || op == 0xfd) return true;   /* flag ops */
    if (op == 0xfe || op == 0xff) return x.reg <= 1;           /* INC/DEC r/m */
    return false;
}

class Emitter {
public:
    Emitter(EmitOptions opt) : opt_(std::move(opt)) {}
    std::string run(EmitStats& stats);
private:
    EmitOptions opt_;
    std::map<uint32_t, Ins> all_;
    std::map<uint32_t, Ins> ins_;
    std::vector<std::vector<uint32_t>> regions_;
    std::vector<std::pair<uint32_t, std::pair<int, int>>> entries_; /* addr, (region,index) */
    std::set<uint32_t> seed_offsets_;
    mutable unsigned temp_ = 0;
    std::string tmp() const { return "t" + std::to_string(temp_++); }

    bool inside_decoded(uint32_t at) const;
    Ins make_ins(uint32_t at, const x86::Insn& x) const;
    void walk(EmitStats& stats);
    void plan();
    int target_in_region(uint32_t target, int region) const;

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
        if (x.has_sib) {
            const bool has_base = !(x.mod == 0 && x.sib_base == 5);
            if (has_base && (x.sib_base == 4 || x.sib_base == 5)) return 2; /* SS */
            return 3;                                                        /* DS */
        }
        if (!(x.mod == 0 && x.rm == 5) && (x.rm == 4 || x.rm == 5)) return 2;
        return 3;
    }
    static std::string offset_expr(const x86::Insn& x) {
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
        pre << "    if (!dos_gen_mem_ok(cpu, " << seg << "u, " << off << ", " << width
            << "u)) goto out;\n";
        pre << "    uint32_t " << lin << " = cpu->seg[" << seg << "u].base + " << off << ";\n";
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
    void emit_push(const std::string& value, std::ostringstream& pre, std::ostringstream& body) const {
        const std::string sp = tmp(), lin = tmp();
        pre << "    uint32_t " << sp << " = esp_ - 4u;\n";
        pre << "    if (!dos_gen_mem_ok(cpu, 2u, " << sp << ", 4u)) goto out;\n";
        pre << "    uint32_t " << lin << " = cpu->seg[2].base + " << sp << ";\n";
        body << "    dos_gen_wr(bus, " << lin << ", 4u, " << value << ");\n";
        body << "    esp_ = " << sp << ";\n";
    }
    void emit_pop(unsigned reg, std::ostringstream& pre, std::ostringstream& body) const {
        const std::string lin = tmp(), val = tmp(), sp = tmp();
        pre << "    if (!dos_gen_mem_ok(cpu, 2u, esp_, 4u)) goto out;\n";
        pre << "    uint32_t " << lin << " = cpu->seg[2].base + esp_;\n";
        body << "    { uint32_t " << val << " = dos_gen_rd(bus, " << lin << ", 4u);\n";
        body << "      uint32_t " << sp << " = esp_ + 4u;\n";
        if (reg == 4) body << "      esp_ = " << val << ";\n";
        else {
            body << "      esp_ = " << sp << ";\n";
            body << "      " << reg_store(reg, 4, val) << "\n";
        }
        body << "    }\n";
    }
    static void after_seq(std::ostringstream& body, uint32_t next, bool in_region) {
        body << "    ip_ = " << hex32(next) << ";\n";
        body << "    dos_gen_after(cpu, bus, ip_);\n";
        if (!in_region) body << "    goto out;\n";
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

Ins Emitter::make_ins(uint32_t at, const x86::Insn& x) const {
    Ins in;
    in.addr = at;
    in.next = at + x.len;
    in.x = x;
    in.translatable = supported(x);
    const uint8_t op = x.ext ? x.ext_op : x.op;
    auto rel_target = [&]() -> uint32_t {
        return (uint32_t)((int64_t)in.next + (int64_t)x.rel);
    };
    if (x.ext) {
        if (op >= 0x80 && op <= 0x8f) {
            in.falls = true; in.jcc = true; in.has_target = true; in.target = rel_target();
        } else if (op == 0xb6 || op == 0xb7 || op == 0xbe || op == 0xbf) {
            in.falls = true;
        } else {
            in.falls = true;
            in.translatable = false;
        }
        return in;
    }
    switch (op) {
    case 0x70: case 0x71: case 0x72: case 0x73:
    case 0x74: case 0x75: case 0x76: case 0x77:
    case 0x78: case 0x79: case 0x7a: case 0x7b:
    case 0x7c: case 0x7d: case 0x7e: case 0x7f:
        in.falls = true; in.jcc = true; in.has_target = true; in.target = rel_target(); break;
    case 0xe0: case 0xe1: case 0xe2: case 0xe3:
        in.falls = true; in.jcc = true; in.has_target = true; in.target = rel_target();
        in.translatable = false; break;
    case 0xeb: case 0xe9:
        in.falls = false; in.jmp = true; in.has_target = true; in.target = rel_target(); break;
    case 0xea:
        in.falls = false; in.jmp = true; in.translatable = false; break;
    case 0x9a:
        in.falls = true; in.translatable = false; break;
    case 0xe8:
        in.falls = true; in.call = true; in.has_target = true; in.target = rel_target(); break;
    case 0xc3: case 0xc2:
        in.falls = false; in.ret = true; break;
    case 0xcb: case 0xca: case 0xcf:
        in.falls = false; in.translatable = false; break;
    case 0xcc: case 0xcd: case 0xce:
        in.falls = true; in.translatable = false; break;
    case 0xf4:
        in.falls = false; in.translatable = false; break;
    case 0xff:
        if (x.reg == 2 || x.reg == 3) { in.falls = true; in.translatable = false; }
        else if (x.reg == 4 || x.reg == 5) { in.falls = false; in.translatable = false; }
        else if (x.reg == 6) { in.falls = true; in.translatable = false; }
        break;
    default:
        break;
    }
    return in;
}

void Emitter::walk(EmitStats& stats) {
    std::deque<uint32_t> queue;
    auto add = [&](uint32_t off) {
        if (off < opt_.memory.size()) queue.push_back(off);
    };
    seed_offsets_.insert(opt_.entry);
    add(opt_.entry);
    for (uint32_t s : opt_.starts) {
        if (s < opt_.memory.size()) {
            seed_offsets_.insert(s);
            add(s);
        }
    }
    auto expand = [&]() {
        while (!queue.empty()) {
            const uint32_t at = queue.front();
            queue.pop_front();
            if (at >= opt_.memory.size() || all_.count(at) || inside_decoded(at)) continue;
            x86::Insn x;
            if (!x86::decode(opt_.memory.data(), opt_.memory.size(), at, x, true) || !x.valid)
                continue;
            Ins in = make_ins(at, x);
            all_[at] = in;
            if (in.falls && in.next < opt_.memory.size()) queue.push_back(in.next);
            if (in.has_target && in.target < opt_.memory.size()) queue.push_back(in.target);
        }
    };
    expand();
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

int Emitter::target_in_region(uint32_t target, int region) const {
    auto it = ins_.find(target);
    if (it == ins_.end() || it->second.region != region) return -1;
    return it->second.index;
}

std::string Emitter::run(EmitStats& stats) {
    walk(stats);
    plan();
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
        o << "    uint32_t fl_ = cpu->eflags, ip_ = cpu->eip;\n";
        o << "    uint64_t n_ = 0;\n";
        o << "    (void)limit_; (void)executed;\n";
        o << "    switch (entry) {\n";
        for (uint32_t off : keys) {
            const Ins& in = ins_.at(off);
            if (in.label) o << "    case " << in.index << ": goto L_" << in.index << ";\n";
        }
        o << "    default: return 0;\n    }\n";
        for (size_t i = 0; i < keys.size(); ++i) {
            const Ins& in = ins_.at(keys[i]);
            std::ostringstream pre, body;
            emit_ins(pre, body, in, int(r), i, keys);
            o << "L_" << in.index << ":\n";
            o << "    ip_ = " << hex32(in.addr) << ";\n";
            o << "    if (n_ >= limit_) goto out;\n";
            o << pre.str();
            o << "    ++n_;\n";
            o << body.str();
        }
        o << "out:\n";
        o << "    cpu->reg[0] = eax_; cpu->reg[1] = ecx_; cpu->reg[2] = edx_; cpu->reg[3] = ebx_;\n";
        o << "    cpu->reg[4] = esp_; cpu->reg[5] = ebp_; cpu->reg[6] = esi_; cpu->reg[7] = edi_;\n";
        o << "    cpu->eflags = fl_; cpu->eip = ip_;\n";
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
    o << "    if (!(cpu->cr0 & 1u) || !cpu->seg[X86_CS].default32 || !cpu->seg[X86_SS].default32 ||\n";
    o << "        cpu->seg[X86_CS].base != 0) return 0;\n";
    o << "    const uint32_t pc = cpu->eip;\n";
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
    bool terminates = false;
    auto finish_seq = [&]() {
        body << "    ip_ = " << hex32(in.next) << ";\n";
        body << "    dos_gen_after(cpu, bus, ip_);\n";
        if (!seq_inside) body << "    goto out;\n";
    };
    auto branch_after = [&](std::ostringstream& b, uint32_t target, bool taken_exit) {
        b << "    ip_ = " << hex32(target) << ";\n";
        b << "    dos_gen_after(cpu, bus, ip_);\n";
        if (!taken_exit) return;
        const int ti = target_in_region(target, region);
        if (ti >= 0) b << "    goto L_" << ti << ";\n";
        else b << "    goto out;\n";
    };
    auto emit_jcc = [&](unsigned code) {
        uint32_t target = (uint32_t)((int64_t)in.next + (int64_t)x.rel);
        const std::string c = tmp();
        body << "    { int " << c << " = dos_gen_cond(fl_, " << code << "u);\n";
        body << "      if (" << c << ") {\n";
        const int ti = target_in_region(target, region);
        body << "        ip_ = " << hex32(target) << ";\n";
        body << "        dos_gen_after(cpu, bus, ip_);\n";
        if (ti >= 0) body << "        goto L_" << ti << ";\n";
        else body << "        goto out;\n";
        body << "      } else {\n";
        body << "        ip_ = " << hex32(in.next) << ";\n";
        body << "        dos_gen_after(cpu, bus, ip_);\n";
        if (!seq_inside) body << "        goto out;\n";
        body << "      }\n    }\n";
        terminates = true;
    };

    if (x.ext) {
        if (op >= 0x80 && op <= 0x8f) {
            emit_jcc(op & 15);
        } else if (op == 0xb6 || op == 0xb7 || op == 0xbe || op == 0xbf) {
            const unsigned sw = (op == 0xb6 || op == 0xbe) ? 1u : 2u;
            Rm rm = prepare_rm(in, sw, pre);
            const std::string v = tmp();
            body << "    { uint32_t " << v << " = (uint32_t)(" << rm_read(in, rm, sw) << ");\n";
            if (op == 0xbe) body << "      " << v << " = (uint32_t)(int32_t)(int8_t)" << v << ";\n";
            if (op == 0xbf) body << "      " << v << " = (uint32_t)(int32_t)(int16_t)" << v << ";\n";
            body << "      " << reg_store(x.reg, 4, v) << "\n    }\n";
            finish_seq();
        }
    } else if (op <= 0x3b && (op & 7) <= 3) {
        const unsigned width = (op & 1) ? 4u : 1u;
        const unsigned operation = (op >> 3) & 7;
        if (op & 2) {
            Rm rm = prepare_rm(in, width, pre);
            const std::string v = tmp();
            body << "    { uint32_t " << v << " = dos_gen_alu(&fl_, " << operation << "u, "
                 << width << "u, " << reg_expr(x.reg, width) << ", " << rm_read(in, rm, width)
                 << ");\n";
            if (operation != 7) body << "      " << reg_store(x.reg, width, v) << "\n";
            body << "    }\n";
        } else {
            Rm rm = prepare_rm(in, width, pre);
            const std::string v = tmp();
            body << "    { uint32_t " << v << " = dos_gen_alu(&fl_, " << operation << "u, "
                 << width << "u, " << rm_read(in, rm, width) << ", "
                 << reg_expr(x.reg, width) << ");\n";
            if (operation != 7) body << "      " << rm_write(in, rm, width, v) << "\n";
            body << "    }\n";
        }
        finish_seq();
    } else if ((op < 0x40 && ((op & 7) == 4 || (op & 7) == 5)) || op == 0xa8 || op == 0xa9) {
        const unsigned width = (op & 1) ? 4u : 1u;
        const unsigned operation = (op == 0xa8 || op == 0xa9) ? 4u : unsigned((op >> 3) & 7);
        const uint32_t imm = width == 4 ? x.imm_val : (x.imm_val & 0xffu);
        const std::string v = tmp();
        body << "    { uint32_t " << v << " = dos_gen_alu(&fl_, " << operation << "u, "
             << width << "u, " << reg_expr(0, width) << ", " << hex32(imm) << ");\n";
        if (op != 0xa8 && op != 0xa9 && operation != 7)
            body << "      " << reg_store(0, width, v) << "\n";
        body << "    }\n";
        finish_seq();
    } else if (op >= 0x40 && op <= 0x4f) {
        const int r = op & 7;
        const bool dec = (op & 8) != 0;
        const std::string v = tmp(), oldcf = tmp();
        body << "    { uint32_t " << oldcf << " = fl_ & 1u;\n";
        body << "      uint32_t " << v << " = dos_gen_alu(&fl_, " << (dec ? 5 : 0) << "u, 4u, "
             << reg_name(r) << ", 1u);\n";
        body << "      fl_ = (fl_ & ~1u) | " << oldcf << ";\n";
        body << "      " << reg_store(r, 4, v) << "\n    }\n";
        finish_seq();
    } else if (op >= 0x50 && op <= 0x57) {
        emit_push(reg_expr(op - 0x50, 4), pre, body);
        finish_seq();
    } else if (op >= 0x58 && op <= 0x5f) {
        emit_pop(op - 0x58, pre, body);
        finish_seq();
    } else if (op == 0x68 || op == 0x6a) {
        uint32_t value = x.imm_val;
        if (op == 0x6a) value = (uint32_t)(int32_t)(int8_t)x.imm[0];
        emit_push(hex32(value), pre, body);
        finish_seq();
    } else if (op >= 0x70 && op <= 0x7f) {
        emit_jcc(op & 15);
    } else if (op == 0x80 || op == 0x81 || op == 0x83) {
        const unsigned width = op == 0x80 ? 1u : 4u;
        const unsigned operation = x.reg & 7;
        uint32_t imm = x.imm_val;
        if (op == 0x83) imm = (uint32_t)(int32_t)(int8_t)imm;
        if (width == 1) imm &= 0xffu;
        Rm rm = prepare_rm(in, width, pre);
        const std::string v = tmp();
        body << "    { uint32_t " << v << " = dos_gen_alu(&fl_, " << operation << "u, "
             << width << "u, " << rm_read(in, rm, width) << ", " << hex32(imm) << ");\n";
        if (operation != 7) body << "      " << rm_write(in, rm, width, v) << "\n";
        body << "    }\n";
        finish_seq();
    } else if (op == 0x84 || op == 0x85) {
        const unsigned width = (op & 1) ? 4u : 1u;
        Rm rm = prepare_rm(in, width, pre);
        const std::string v = tmp();
        body << "    { uint32_t " << v << " = dos_gen_alu(&fl_, 4u, " << width << "u, "
             << rm_read(in, rm, width) << ", " << reg_expr(x.reg, width) << ");\n";
        body << "      (void)" << v << ";\n    }\n";
        finish_seq();
    } else if (op == 0x88 || op == 0x89 || op == 0x8a || op == 0x8b) {
        const unsigned width = (op & 1) ? 4u : 1u;
        Rm rm = prepare_rm(in, width, pre);
        if (op == 0x88 || op == 0x89) {
            body << "    " << rm_write(in, rm, width, reg_expr(x.reg, width)) << "\n";
        } else {
            body << "    " << reg_store(x.reg, width, rm_read(in, rm, width)) << "\n";
        }
        finish_seq();
    } else if (op == 0x8d) {
        body << "    " << reg_store(x.reg, 4, offset_expr(x)) << "\n";
        finish_seq();
    } else if (op == 0x90) {
        finish_seq();
    } else if (op >= 0xb0 && op <= 0xb7) {
        body << "    " << reg_store(op - 0xb0, 1, hex32(x.imm[0])) << "\n";
        finish_seq();
    } else if (op >= 0xb8 && op <= 0xbf) {
        body << "    " << reg_store(op - 0xb8, 4, hex32(x.imm_val)) << "\n";
        finish_seq();
    } else if (op == 0xc2 || op == 0xc3) {
        const std::string lin = tmp(), v = tmp();
        pre << "    if (!dos_gen_mem_ok(cpu, 2u, esp_, 4u)) goto out;\n";
        pre << "    uint32_t " << lin << " = cpu->seg[2].base + esp_;\n";
        const uint32_t adjust = op == 0xc2 ? (x.imm_val & 0xffffu) : 0u;
        body << "    { uint32_t " << v << " = dos_gen_rd(bus, " << lin << ", 4u);\n";
        body << "      esp_ = esp_ + 4u + " << hex32(adjust) << ";\n";
        body << "      ip_ = " << v << ";\n";
        body << "      dos_gen_after(cpu, bus, ip_);\n";
        body << "      goto out;\n    }\n";
        terminates = true;
    } else if (op == 0xc6 || op == 0xc7) {
        const unsigned width = (op & 1) ? 4u : 1u;
        const uint32_t imm = width == 4 ? x.imm_val : (x.imm_val & 0xffu);
        Rm rm = prepare_rm(in, width, pre);
        body << "    " << rm_write(in, rm, width, hex32(imm)) << "\n";
        finish_seq();
    } else if (op == 0xe8) {
        const std::string retv = tmp();
        pre << "    uint32_t " << retv << " = " << hex32(in.next) << ";\n";
        emit_push(retv, pre, body);
        const uint32_t target = (uint32_t)((int64_t)in.next + (int64_t)x.rel);
        body << "    ip_ = " << hex32(target) << ";\n";
        body << "    dos_gen_after(cpu, bus, ip_);\n";
        body << "    goto out;\n";
        terminates = true;
    } else if (op == 0xe9 || op == 0xeb) {
        const uint32_t target = (uint32_t)((int64_t)in.next + (int64_t)x.rel);
        const int ti = target_in_region(target, region);
        body << "    ip_ = " << hex32(target) << ";\n";
        body << "    dos_gen_after(cpu, bus, ip_);\n";
        if (ti >= 0) body << "    goto L_" << ti << ";\n";
        else body << "    goto out;\n";
        terminates = true;
    } else if (op == 0xf5 || op == 0xf8 || op == 0xf9 || op == 0xfa ||
               op == 0xfb || op == 0xfc || op == 0xfd) {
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
    } else if (op == 0xfe || op == 0xff) {
        const unsigned width = op == 0xfe ? 1u : 4u;
        const unsigned operation = x.reg & 7;
        Rm rm = prepare_rm(in, width, pre);
        const std::string v = tmp(), oldcf = tmp();
        body << "    { uint32_t " << oldcf << " = fl_ & 1u;\n";
        body << "      uint32_t " << v << " = dos_gen_alu(&fl_, " << (operation ? 5 : 0)
             << "u, " << width << "u, " << rm_read(in, rm, width) << ", 1u);\n";
        body << "      fl_ = (fl_ & ~1u) | " << oldcf << ";\n";
        body << "      " << rm_write(in, rm, width, v) << "\n    }\n";
        finish_seq();
    }
    (void)terminates;
}

} // namespace

std::string emit_code(const EmitOptions& options, EmitStats& stats) {
    Emitter emitter(options);
    return emitter.run(stats);
}

} // namespace m0boy::dos
