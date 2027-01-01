/* The S-SMP driver translation (see snes_spx_emitter.h).
 *
 * Input: the driver file deepeel's discovery writes (--spx, format
 * spx-driver v1): one `code` span per contiguous run of executed addresses,
 * padded so the run's last instruction is whole, with the A-RAM bytes as the
 * driver stored them.
 *
 * The walk decodes each span linearly from its start — a run of executed
 * starts is a run of real instructions, and the bytes are the driver's truth
 * — and stops at an unconditional transfer.  Every decoded pc becomes an
 * entry (a yield retry or a return can resume anywhere), regions group
 * neighbouring instructions, and each region is one C function over the
 * interpreter's own macro layer (snes_smp_gen.h): a translated instruction
 * is its interpreted self, cycle for cycle.
 *
 * The guard: each span's fnv1a64 is emitted with the code; the runtime
 * re-checks it (lazily, after any store touched it) before entering, and a
 * rewritten driver falls back to the interpreter. */
#include "m0boy/snes_spx_emitter.h"
#include "m0boy/cpu/regions.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace m0boy::snes {
namespace {

/* the cycles per opcode come straight from the runtime's own table: the
 * emitter parses smp_cycles out of snes_smp_gen.h so the emitted `cyc = N`
 * folds exactly what the interpreter computes — a hand copy here would one
 * day drift and every region would count wrong cycles */
bool parse_cycles_table(const std::string& header, uint8_t out[256], std::string& error) {
    const size_t at = header.find("smp_cycles[256]");
    if (at == std::string::npos) { error = "snes_smp_gen.h has no smp_cycles[256]"; return false; }
    const size_t brace = header.find('{', at);
    if (brace == std::string::npos) { error = "smp_cycles[256] has no initializer"; return false; }
    size_t i = brace + 1;
    for (unsigned n = 0; n < 256; n++) {
        while (i < header.size() && !isdigit((unsigned char)header[i])) {
            if (header[i] == '}') { error = "smp_cycles[256] holds fewer than 256 values"; return false; }
            i++;
        }
        if (i >= header.size()) { error = "smp_cycles[256] initializer unterminated"; return false; }
        out[n] = (uint8_t)strtoul(header.c_str() + i, nullptr, 10);
        while (i < header.size() && isdigit((unsigned char)header[i])) i++;
    }
    return true;
}

struct SpxKey {
    uint32_t pc;
    uint64_t ctx;   /* the S-SMP has none: always 0 */
    bool operator<(const SpxKey& o) const { return pc != o.pc ? pc < o.pc : ctx < o.ctx; }
};

struct SpxIns {
    uint32_t pc = 0;
    uint64_t ctx = 0;
    uint8_t op = 0;
    unsigned len = 1;
    bool falls = true;       /* pc+len follows in the walk */
    int target = -1;         /* branch/BRA/JMP-abs target when decidable */
    bool label = false;
    int region = -1;
    unsigned local = 0;
    unsigned global = 0;
    uint8_t snd_port = 0;    /* étape 6: a literal $F4-$F7 dp operand — the
                              * instruction reads a comm port: it emits the
                              * sound API's receive side (SMP_SND_DP) */
};

struct SpxSpan {
    uint16_t lo = 0, hi = 0;
    uint64_t ck = 0;
    std::vector<uint8_t> bytes;
};

std::string hex4(unsigned v) {
    char b[8];
    snprintf(b, sizeof b, "0x%04Xu", v & 0xFFFFu);
    return b;
}

/* unconditional transfers end a linear decode */
bool ends_walk(uint8_t op) {
    return op == 0x5F || op == 0x1F || op == 0x3F || op == 0x2F || op == 0x4F ||
           op == 0x6F || op == 0x7F || op == 0x0F || op == 0xEF || op == 0xFF ||
           (op & 0x0F) == 0x01;   /* TCALL */
}

bool is_alu(unsigned op) {
    if (op >= 0xC0) return false;
    const unsigned lo = op & 0x1Fu;
    return (lo >= 0x04 && lo <= 0x09) || (lo >= 0x14 && lo <= 0x19);
}

/* the conditional branches: opcode + offset */
bool branch_kind(uint8_t op, bool& shutdown) {
    shutdown = false;
    switch (op) {
    case 0x10: case 0x90: case 0xD0: shutdown = true; return true;   /* BPL/BCC/BNE */
    case 0x30: case 0xB0: case 0xF0: shutdown = true; return true;   /* BMI/BCS/BEQ */
    case 0x50: case 0x70: return true;                               /* BVC/BVS */
    case 0xFE: return true;                                          /* DBNZ Y */
    case 0x6E: return true;                                          /* DBNZ dp */
    case 0x2E: case 0xDE: shutdown = true; return true;              /* CBNE dp, dp+X */
    default:
        return (op & 0x0F) == 0x03 && op < 0x100;                    /* BBS/BBC dp.b */
    }
}

unsigned spx_len(uint8_t op) {
    if (is_alu(op)) {
        switch (op & 0x1Fu) {
        case 0x04: case 0x07: case 0x08: case 0x14: case 0x17: return 2;
        case 0x05: case 0x09: case 0x15: case 0x16: case 0x18: return 3;
        case 0x06: case 0x19: return 1;
        }
    }
    bool shut;
    if (branch_kind(op, shut)) {
        /* the flag branches, BRA and DBNZ Y are two bytes; DBNZ dp, the
         * CBNE forms and BBS/BBC carry a direct-page byte before the
         * relative offset: three */
        if (op == 0x6E || op == 0x2E || op == 0xDE || (op & 0x0F) == 0x03) return 3;
        return 2;
    }
    switch (op) {
    case 0x5F: case 0x1F: case 0x3F: case 0x0E: case 0x4E: return 3;
    case 0x2F: return 2;
    /* the immediate and direct-page forms */
    case 0xE8: case 0xE4: case 0xF4: case 0xF8: case 0xF9: case 0xCD: case 0x8D: case 0xEB: case 0xFB: case 0xBA:
    case 0xC4: case 0xD4: case 0xC7: case 0xD7: case 0xE7: case 0xF7:   /* the (!dp+X) forms */
    case 0xCB: case 0xD8: case 0xD9: case 0xDB: case 0xDA:
    case 0xAB: case 0xBB: case 0x8B: case 0x9B:
    case 0x7A: case 0x9A: case 0x5A: case 0x1A: case 0x3A:      /* the 16-bit dp ALU */
    case 0xC8: case 0x3E: case 0xAD: case 0x7E:
    case 0x4F:                                                  /* PCALL page */
    case 0x0B: case 0x1B: case 0x2B: case 0x3B:
    case 0x4B: case 0x5B: case 0x6B: case 0x7B: return 2;       /* the dp / dp+X shifts */
    /* the absolute forms (the accumulator shifts 1C/3C/5C/7C are one byte) */
    case 0xE5: case 0xF5: case 0xF6: case 0xE9: case 0xEC:
    case 0xC5: case 0xD5: case 0xD6: case 0xC9: case 0xCC:
    case 0x0C: case 0x2C: case 0x4C: case 0x6C:
    case 0x1E: case 0x5E: case 0xAC: case 0x8C: case 0xFA: case 0x8F: return 3;
    default: break;
    }
    const unsigned nib = op & 0x0F;
    if (nib == 0x02) return 2;                                  /* SET1/CLR1 */
    if (nib == 0x01) return 1;                                  /* TCALL */
    if (nib == 0x0A) return 3;                                  /* the 13-bit bit ops: opcode + word */
    return 1;
}

class SpxEmitter {
public:
    std::string run(const std::string& path, const std::string& header_path,
                    SpxEmitStats& stats, std::string& error);

private:
    std::map<SpxKey, SpxIns> ins_;
    std::vector<std::vector<SpxKey>> regions_;
    std::vector<SpxSpan> spans_;
    std::map<uint16_t, unsigned> pc_span_;   /* pc -> span index (the guard) */
    uint8_t cycles_[256] = {};               /* the runtime's smp_cycles, parsed */

    bool load(const std::string& path, std::string& error);
    void walk();
    void plan();
    void emit_region(std::ostream& o, int r);
    enum class Exit { fall, branch, go, stop };
    Exit exit_of(const SpxIns& in) const;
    void emit_exit(std::ostream& o, const SpxIns& in, int r);
    void emit_body(std::ostream& o, const SpxIns& in);
    /* the control flow into pc `target`: same region's label, another
     * region's chain hint, or dyn when nothing was decoded there */
    std::string go(int r, int target) const;
};

bool SpxEmitter::load(const std::string& path, std::string& error) {
    std::ifstream in(path);
    if (!in) { error = "Cannot read the driver file: " + path; return false; }
    std::string line;
    if (!std::getline(in, line) || line != "spx-driver v1") {
        error = "Expected a spx-driver v1 file: " + path;
        return false;
    }
    while (std::getline(in, line)) {
        if (line.compare(0, 5, "code ") != 0) continue;   /* the report holds the rest for the human */
        unsigned a, b;
        unsigned long long ck;
        if (sscanf(line.c_str(), "code %x %x %llx", &a, &b, &ck) != 3) {
            error = "Bad code line in " + path;
            return false;
        }
        SpxSpan s;
        s.lo = (uint16_t)a;
        s.hi = (uint16_t)b;
        s.ck = ck;
        const char* p = line.c_str();
        for (unsigned f = 0; f < 4 && p; f++) p = strchr(p + 1, ' ');   /* past "code", lo, hi and the checksum */
        if (!p) { error = "Code line without bytes in " + path; return false; }
        for (p++; p[0] && p[1]; p += 2) {
            unsigned v;
            if (sscanf(p, "%2x", &v) != 1) { error = "Bad byte in " + path; return false; }
            s.bytes.push_back((uint8_t)v);
        }
        if (s.bytes.size() != size_t(s.hi - s.lo) + 1) {
            error = "Span byte count mismatch in " + path;
            return false;
        }
        spans_.push_back(std::move(s));
    }
    if (spans_.empty()) { error = "No code spans in " + path; return false; }
    std::sort(spans_.begin(), spans_.end(),
              [](const SpxSpan& x, const SpxSpan& y) { return x.lo < y.lo; });
    return true;
}

void SpxEmitter::walk() {
    auto decode = [this](unsigned si, unsigned pc) {
        const SpxSpan& s = spans_[si];
        const uint8_t op = s.bytes[pc - s.lo];
        const unsigned len = spx_len(op);
        if (len > unsigned(s.hi) - pc + 1) return false;
        SpxIns in;
        in.pc = pc;
        in.op = op;
        in.len = len;
        in.falls = !ends_walk(op);
        if (len >= 2 && (op == 0xE4 || op == 0xEB || op == 0x7E)) {
            /* MOV A/CMP/MOV Y with a dp operand: a literal comm-port
             * byte means the driver's command reads (the receiver's
             * skeleton and any other port reader) */
            const uint8_t operand = s.bytes[pc - s.lo + 1];
            if (operand >= 0xF4 && operand <= 0xF7) in.snd_port = operand;
        }
        bool shut;
        if (branch_kind(op, shut) || op == 0x2F) {
            /* the relative offset sits behind the opcode — behind the
             * direct-page byte on the three-byte forms */
            const unsigned rel = len == 3 ? 2u : 1u;
            const int off = (int8_t)s.bytes[pc - s.lo + rel];
            in.target = (int)((pc + len + off) & 0xFFFFu);
        } else if (op == 0x3F || op == 0x5F) {
            /* JMP !a and JMP !a+X: the absolute target rides the
             * instruction (X adds at run time on 1F, the emitter keeps
             * it dynamic there) */
            in.target = (int)(s.bytes[pc - s.lo + 1] | s.bytes[pc - s.lo + 2] << 8);
        }
        ins_.emplace(SpxKey{pc, 0}, in);
        pc_span_[uint16_t(pc)] = si;
        return true;
    };
    /* The export marks instruction starts only: a span is one run of marked
     * addresses plus a three-byte pad, so lo..hi-3 were all executed.  Decoded
     * first, each is guarded by its own span, never by a neighbour whose pad
     * reaches over rewritten bytes. */
    for (unsigned si = 0; si < spans_.size(); si++)
        for (unsigned pc = spans_[si].lo; pc + 3 <= spans_[si].hi && pc < 0xFFC0; pc++)
            if (!ins_.count(SpxKey{pc, 0})) decode(si, pc);
    /* then the straight-line code behind them, not executed yet */
    for (unsigned si = 0; si < spans_.size(); si++) {
        unsigned pc = spans_[si].lo;
        while (pc <= spans_[si].hi && pc < 0xFFC0) {
            if (!ins_.count(SpxKey{pc, 0}) && !decode(si, pc)) break;
            const SpxIns& in = ins_.at(SpxKey{pc, 0});
            if (!in.falls) break;
            pc += in.len;
        }
    }
}

void SpxEmitter::plan() {
    for (auto& [key, in] : ins_) in.label = true;   /* every pc is an entry */
    auto joins = [this](const SpxKey& back, const SpxKey& key) {
        const SpxIns& b = ins_.at(back);
        return b.falls && b.pc + b.len == key.pc;
    };
    form_regions(ins_, regions_, joins);
    number_entries(ins_, regions_);
}

SpxEmitter::Exit SpxEmitter::exit_of(const SpxIns& in) const {
    bool shut;
    if (branch_kind(in.op, shut)) return Exit::branch;
    if (in.op == 0xEF || in.op == 0xFF) return Exit::stop;
    if (!in.falls) return Exit::go;               /* a transfer */
    return Exit::fall;
}

/* the control flow into `target` from region r */
std::string SpxEmitter::go(int r, int target) const {
    if (target < 0) return "goto dyn_;\n";
    const auto it = ins_.find(SpxKey{uint32_t(target), 0});
    if (it == ins_.end()) return "goto dyn_;\n";
    const SpxIns& t = it->second;
    if (t.region == r) return "goto L_" + hex4(target) + ";\n";
    std::ostringstream o;
    o << "ni = " << t.global << "u; goto chain_;\n";
    return o.str();
}

void SpxEmitter::emit_exit(std::ostream& o, const SpxIns& in, int r) {
    switch (exit_of(in)) {
    case Exit::fall:
        o << "    if (budget <= 0) goto out_;\n";
        break;
    case Exit::stop:
        o << "    goto out_;\n";
        break;
    case Exit::go:
        o << "    " << go(r, in.target);
        break;
    case Exit::branch:
        /* the branch's body left the taken state in bcv_: the taken path
         * checks the budget and follows the target, the not-taken path
         * falls to the next label (its own budget check follows) */
        o << "    if (bcv_) {\n"
          << "        if (budget <= 0) goto out_;\n"
          << "        " << go(r, in.target)
          << "    }\n"
          << "    if (budget <= 0) goto out_;\n";
        break;
    }
}

void SpxEmitter::emit_body(std::ostream& o, const SpxIns& in) {
    const unsigned op = in.op;
    const unsigned lo = op & 0x1Fu;

    if (is_alu(op)) {
        static const char* forms[] = {
            "src = SMP_RD(SMP_DP(SMP_P8()));",
            "src = SMP_RD(SMP_P16());",
            "SMP_IO(); src = SMP_RD(SMP_DP(x_));",
            "{ const uint8_t d = SMP_P8(); SMP_IO(); src = SMP_RD(SMP_PTR(d + x_)); }",
            "src = SMP_P8();",
            "src = SMP_RD(SMP_DP(SMP_P8())); dst = SMP_DP(SMP_P8());",
            "{ const uint8_t d = SMP_P8(); SMP_IO(); src = SMP_RD(SMP_DP(d + x_)); }",
            "{ const uint16_t w = SMP_P16(); SMP_IO(); src = SMP_RD(w + x_); }",
            "{ const uint16_t w = SMP_P16(); SMP_IO(); src = SMP_RD(w + y_); }",
            "{ const uint8_t d = SMP_P8(); SMP_IO(); src = SMP_RD(SMP_PTR(d) + y_); }",
            "src = SMP_P8(); dst = SMP_DP(SMP_P8());",
            "SMP_IO(); src = SMP_RD(SMP_DP(y_)); dst = SMP_DP(x_);",
        };
        unsigned fi;
        switch (lo) {
        case 0x04: fi = 0; break; case 0x05: fi = 1; break; case 0x06: fi = 2; break;
        case 0x07: fi = 3; break; case 0x08: fi = 4; break; case 0x09: fi = 5; break;
        case 0x14: fi = 6; break; case 0x15: fi = 7; break; case 0x16: fi = 8; break;
        case 0x17: fi = 9; break; case 0x18: fi = 10; break; default: fi = 11; break;
        }
        o << "        {\n            uint8_t src = 0; int dst = -1;\n            " << forms[fi] << "\n";
        o << "            uint8_t v = dst < 0 ? a_ : SMP_RD(dst);\n";
        const bool cmp = (op >> 5) == 3;
        switch (op >> 5) {
        case 0: o << "            v |= src; nz(v, &psw_);\n"; break;
        case 1: o << "            v &= src; nz(v, &psw_);\n"; break;
        case 2: o << "            v ^= src; nz(v, &psw_);\n"; break;
        case 3: o << "            (void)cmpv(v, src, &psw_);\n"; break;
        case 4: o << "            v = adc(v, src, &psw_);\n"; break;
        default: o << "            v = sbc(v, src, &psw_);\n"; break;
        }
        if (cmp) o << "            if (dst >= 0) SMP_IO();\n";
        else o << "            if (dst < 0) a_ = v; else SMP_WR(dst, v);\n";
        o << "        }\n";
        return;
    }

    /* the shifts: four families (ASL 0x, ROL 2x, LSR 4x, ROR 6x) over four
     * forms (0B dp, 1B dp+X, 0C abs, 1C A), only under $80 */
    if (op < 0x80 && (lo == 0x0B || lo == 0x1B || lo == 0x0C || lo == 0x1C)) {
        static const char* fam[4] = {
            "(SMP_SETF(PSW_C, m & 0x80), m << 1)",
            "({ const unsigned c_ = psw_ & PSW_C; SMP_SETF(PSW_C, m & 0x80); m << 1 | c_; })",
            "(SMP_SETF(PSW_C, m & 1), m >> 1)",
            "({ const unsigned c_ = psw_ & PSW_C; SMP_SETF(PSW_C, m & 1); m >> 1 | c_ << 7; })",
        };
        const char* e = fam[(op >> 5) & 3];
        if (lo == 0x0B) o << "        SMP_MODIFY(SMP_DP(SMP_P8()), " << e << ");\n";
        else if (lo == 0x1B) o << "        { const uint8_t d = SMP_P8(); SMP_IO(); SMP_MODIFY(SMP_DP(d + x_), " << e << "); }\n";
        else if (lo == 0x0C) o << "        SMP_MODIFY(SMP_P16(), " << e << ");\n";
        else {
            std::string a = e;
            size_t p = 0;
            while ((p = a.find('m', p)) != std::string::npos) {
                const bool bound = p == 0 || !(isalnum((unsigned char)a[p - 1]) || a[p - 1] == '_');
                if (bound) a.replace(p, 1, "a_"); else p++;
            }
            o << "        SMP_LOAD(a_, (uint8_t)(" << a << "));\n";
        }
        return;
    }

    // Shutdown is an S9x bus rule, including forward branches. The live
    // displacement and the two most recent port/timer reads decide it.
    bool shutdown;
    if (branch_kind(op, shutdown)) {
        switch (op) {
        case 0x10: o << "        { const int8_t off_ = (int8_t)SMP_P8(); bcv_ = !(psw_ & PSW_N);\n"; break;
        case 0x30: o << "        { const int8_t off_ = (int8_t)SMP_P8(); bcv_ = psw_ & PSW_N;\n"; break;
        case 0x50: o << "        { const int8_t off_ = (int8_t)SMP_P8(); bcv_ = !(psw_ & PSW_V);\n"; break;
        case 0x70: o << "        { const int8_t off_ = (int8_t)SMP_P8(); bcv_ = psw_ & PSW_V;\n"; break;
        case 0x90: o << "        { const int8_t off_ = (int8_t)SMP_P8(); bcv_ = !(psw_ & PSW_C);\n"; break;
        case 0xB0: o << "        { const int8_t off_ = (int8_t)SMP_P8(); bcv_ = psw_ & PSW_C;\n"; break;
        case 0xD0: o << "        { const int8_t off_ = (int8_t)SMP_P8(); bcv_ = !(psw_ & PSW_Z);\n"; break;
        case 0xF0: o << "        { const int8_t off_ = (int8_t)SMP_P8(); bcv_ = psw_ & PSW_Z;\n"; break;
        case 0x2E: o << "        { const uint8_t m = SMP_RD(SMP_DP(SMP_P8())); bcv_ = a_ != m;\n"
                     << "          const int8_t off_ = (int8_t)SMP_P8();\n"; break;
        case 0xDE: o << "        { const uint8_t d = SMP_P8(); SMP_IO(); const uint8_t m = SMP_RD(SMP_DP(d + x_)); bcv_ = a_ != m;\n"
                     << "          const int8_t off_ = (int8_t)SMP_P8();\n"; break;
        case 0xFE: o << "        { y_--; const int8_t off_ = (int8_t)SMP_P8(); bcv_ = y_;\n"; break;
        case 0x6E: o << "        { const uint16_t at = SMP_DP(SMP_P8());\n"
                     << "          const uint8_t v = (uint8_t)(SMP_RD(at) - 1); SMP_WR(at, v); bcv_ = v;\n"
                     << "          const int8_t off_ = (int8_t)SMP_P8();\n"; break;
        default: // BBS/BBC
            o << "        { const unsigned set = (SMP_RD(SMP_DP(SMP_P8())) >> " << (op >> 5)
              << "u) & 1u; bcv_ = " << (op & 0x10 ? "!set" : "set") << ";\n"
              << "          const int8_t off_ = (int8_t)SMP_P8();\n";
            break;
        }
        o << "          if (bcv_) { pc_ = (uint16_t)(pc_ + off_); cyc += 2;";
        if (shutdown) o << " smp_shutdown_check(pc_);";
        o << " } }\n";
        return;
    }

    switch (op) {
    /* ---- the loads ---- */
    case 0xE8: o << "        SMP_LOAD(a_, SMP_P8());\n"; break;
    case 0xE4:
        if (in.snd_port)
            o << "        SMP_LOAD(a_, SMP_SND_DP(SMP_P8()));\n";
        else
            o << "        SMP_LOAD(a_, SMP_RD(SMP_DP(SMP_P8())));\n";
        break;
    case 0xF4: o << "        { const uint8_t d = SMP_P8(); SMP_IO(); SMP_LOAD(a_, SMP_RD(SMP_DP(d + x_))); }\n"; break;
    case 0xE5: o << "        SMP_LOAD(a_, SMP_RD(SMP_P16()));\n"; break;
    case 0xF5: o << "        { const uint16_t w = SMP_P16(); SMP_IO(); SMP_LOAD(a_, SMP_RD(w + x_)); }\n"; break;
    case 0xF6: o << "        { const uint16_t w = SMP_P16(); SMP_IO(); SMP_LOAD(a_, SMP_RD(w + y_)); }\n"; break;
    case 0xE7: o << "        { const uint8_t d = SMP_P8(); SMP_IO(); SMP_LOAD(a_, SMP_RD(SMP_PTR(d + x_))); }\n"; break;
    case 0xF7: o << "        { const uint8_t d = SMP_P8(); SMP_IO(); SMP_LOAD(a_, SMP_RD(SMP_PTR(d) + y_)); }\n"; break;
    case 0xE6: o << "        SMP_IO(); SMP_LOAD(a_, SMP_RD(SMP_DP(x_)));\n"; break;
    case 0xBF: o << "        SMP_IO(); SMP_LOAD(a_, SMP_RD(SMP_DP(x_))); x_++; SMP_IO();\n"; break;
    case 0xCD: o << "        SMP_LOAD(x_, SMP_P8());\n"; break;
    case 0xF8: o << "        SMP_LOAD(x_, SMP_RD(SMP_DP(SMP_P8())));\n"; break;
    case 0xF9: o << "        { const uint8_t d = SMP_P8(); SMP_IO(); SMP_LOAD(x_, SMP_RD(SMP_DP(d + y_))); }\n"; break;
    case 0xE9: o << "        SMP_LOAD(x_, SMP_RD(SMP_P16()));\n"; break;
    case 0x8D: o << "        SMP_LOAD(y_, SMP_P8());\n"; break;
    case 0xEB:
        if (in.snd_port)
            o << "        SMP_LOAD(y_, SMP_SND_DP(SMP_P8()));\n";
        else
            o << "        SMP_LOAD(y_, SMP_RD(SMP_DP(SMP_P8())));\n";
        break;
    case 0xFB: o << "        { const uint8_t d = SMP_P8(); SMP_IO(); SMP_LOAD(y_, SMP_RD(SMP_DP(d + x_))); }\n"; break;
    case 0xEC: o << "        SMP_LOAD(y_, SMP_RD(SMP_P16()));\n"; break;
    case 0xBA: o << "        { const uint8_t d = SMP_P8(); const uint8_t lo = SMP_RD(SMP_DP(d)); SMP_IO();\n"
                 << "          const uint8_t hi = SMP_RD(SMP_DP(d + 1));\n"
                 << "          const uint16_t w = (uint16_t)(lo | (uint16_t)hi << 8);\n"
                 << "          a_ = (uint8_t)w; y_ = (uint8_t)(w >> 8); nz16(w, &psw_); }\n"; break;
    case 0x5D: o << "        SMP_IO(); SMP_LOAD(x_, a_);\n"; break;
    case 0x7D: o << "        SMP_IO(); SMP_LOAD(a_, x_);\n"; break;
    case 0xDD: o << "        SMP_IO(); SMP_LOAD(a_, y_);\n"; break;
    case 0xFD: o << "        SMP_IO(); SMP_LOAD(y_, a_);\n"; break;
    case 0x9D: o << "        SMP_IO(); SMP_LOAD(x_, sp_);\n"; break;
    case 0xBD: o << "        SMP_IO(); sp_ = x_;\n"; break;

    /* ---- the stores ---- */
    case 0xC4: o << "        { const uint8_t d = SMP_P8(); (void)SMP_RD(SMP_DP(d)); SMP_WR(SMP_DP(d), a_); }\n"; break;
    case 0xD4: o << "        { const uint8_t d = SMP_P8(); SMP_IO(); (void)SMP_RD(SMP_DP(d + x_)); SMP_WR(SMP_DP(d + x_), a_); }\n"; break;
    case 0xC5: o << "        { const uint16_t w = SMP_P16(); (void)SMP_RD(w); SMP_WR(w, a_); }\n"; break;
    case 0xD5: o << "        { const uint16_t w = SMP_P16(); SMP_IO(); (void)SMP_RD(w + x_); SMP_WR(w + x_, a_); }\n"; break;
    case 0xD6: o << "        { const uint16_t w = SMP_P16(); SMP_IO(); (void)SMP_RD(w + y_); SMP_WR(w + y_, a_); }\n"; break;
    case 0xC6: o << "        SMP_IO(); (void)SMP_RD(SMP_DP(x_)); SMP_WR(SMP_DP(x_), a_);\n"; break;
    case 0xAF: o << "        SMP_IO(); SMP_IO(); SMP_WR(SMP_DP(x_), a_); x_++;\n"; break;
    case 0xC7: o << "        { const uint8_t d = SMP_P8(); SMP_IO(); const uint16_t at = SMP_PTR(d + x_);\n"
                 << "          (void)SMP_RD(at); SMP_WR(at, a_); }\n"; break;
    case 0xD7: o << "        { const uint8_t d = SMP_P8(); const uint16_t p = SMP_PTR(d); SMP_IO();\n"
                 << "          const uint16_t at = (uint16_t)(p + y_); (void)SMP_RD(at); SMP_WR(at, a_); }\n"; break;
    case 0x8F: o << "        { const uint8_t v = SMP_P8(); const uint8_t d = SMP_P8();\n"
                 << "          (void)SMP_RD(SMP_DP(d)); SMP_WR(SMP_DP(d), v); }\n"; break;
    case 0xFA: o << "        { const uint8_t v = SMP_RD(SMP_DP(SMP_P8())); SMP_WR(SMP_DP(SMP_P8()), v); }\n"; break;
    case 0xCB: o << "        { const uint8_t d = SMP_P8(); (void)SMP_RD(SMP_DP(d)); SMP_WR(SMP_DP(d), y_); }\n"; break;
    case 0xCC: o << "        { const uint16_t w = SMP_P16(); (void)SMP_RD(w); SMP_WR(w, y_); }\n"; break;
    case 0xD8: o << "        { const uint8_t d = SMP_P8(); (void)SMP_RD(SMP_DP(d)); SMP_WR(SMP_DP(d), x_); }\n"; break;
    case 0xC9: o << "        { const uint16_t w = SMP_P16(); (void)SMP_RD(w); SMP_WR(w, x_); }\n"; break;
    case 0xD9: o << "        { const uint8_t d = SMP_P8(); SMP_IO(); (void)SMP_RD(SMP_DP(d + y_)); SMP_WR(SMP_DP(d + y_), x_); }\n"; break;
    case 0xDB: o << "        { const uint8_t d = SMP_P8(); SMP_IO(); (void)SMP_RD(SMP_DP(d + x_)); SMP_WR(SMP_DP(d + x_), y_); }\n"; break;
    case 0xDA: o << "        { const uint8_t d = SMP_P8();\n"
                 << "          if (!machine.s9x_idle_skip) (void)SMP_RD(SMP_DP(d));\n"
                 << "          SMP_WR(SMP_DP(d), a_); SMP_WR(SMP_DP(d + 1), y_); }\n"; break;

    /* ---- the inc/dec ---- */
    case 0xAB: o << "        SMP_MODIFY(SMP_DP(SMP_P8()), m + 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++;\n"; break;
    case 0xBB: o << "        { const uint8_t d = SMP_P8(); SMP_IO(); SMP_MODIFY(SMP_DP(d + x_), m + 1); } if (machine.s9x_idle_skip) machine.smp_wait_counter++;\n"; break;
    case 0xAC: o << "        SMP_MODIFY(SMP_P16(), m + 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++;\n"; break;
    case 0x8B: o << "        SMP_MODIFY(SMP_DP(SMP_P8()), m - 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++;\n"; break;
    case 0x9B: o << "        { const uint8_t d = SMP_P8(); SMP_IO(); SMP_MODIFY(SMP_DP(d + x_), m - 1); } if (machine.s9x_idle_skip) machine.smp_wait_counter++;\n"; break;
    case 0x8C: o << "        SMP_MODIFY(SMP_P16(), m - 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++;\n"; break;
    case 0xBC: o << "        SMP_LOAD(a_, a_ + 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++;\n"; break;
    case 0x9C: o << "        SMP_LOAD(a_, a_ - 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++;\n"; break;
    case 0x3D: o << "        SMP_LOAD(x_, x_ + 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++;\n"; break;
    case 0x1D: o << "        SMP_LOAD(x_, x_ - 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++;\n"; break;
    case 0xFC: o << "        SMP_LOAD(y_, y_ + 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++;\n"; break;
    case 0xDC: o << "        SMP_LOAD(y_, y_ - 1); if (machine.s9x_idle_skip) machine.smp_wait_counter++;\n"; break;
    case 0x3A: case 0x1A:
        o << "        { const uint8_t d = SMP_P8();\n"
          << "          const uint16_t w = (uint16_t)(SMP_RD(SMP_DP(d)) + "
          << (op == 0x3A ? "1" : "-1") << ");\n"
          << "          const uint8_t lw = (uint8_t)w; SMP_WR(SMP_DP(d), lw);\n"
          << "          const uint8_t hw = (uint8_t)((uint8_t)(w >> 8) + SMP_RD(SMP_DP(d + 1)));\n"
          << "          SMP_WR(SMP_DP(d + 1), hw); nz16((uint16_t)(lw | (uint16_t)hw << 8), &psw_); }\n";
        break;

    /* ---- the 16-bit ALU and the X/Y compares ---- */
    case 0x7A: o << "        { const uint8_t d = SMP_P8(); const unsigned lo = SMP_RD(SMP_DP(d)); SMP_IO();\n"
                 << "          const unsigned m = lo | (unsigned)SMP_RD(SMP_DP(d + 1)) << 8;\n"
                 << "          const unsigned ya = (unsigned)y_ << 8 | a_;\n"
                 << "          const unsigned r = ya + m;\n"
                 << "          SMP_SETF(PSW_V, (ya ^ r) & (m ^ r) & 0x8000);\n"
                 << "          SMP_SETF(PSW_H, (ya ^ m ^ r) & 0x1000);\n"
                 << "          SMP_SETF(PSW_C, r > 0xFFFF);\n"
                 << "          y_ = (uint8_t)(r >> 8); a_ = (uint8_t)r;\n"
                 << "          nz16((uint16_t)r, &psw_); }\n"; break;
    case 0x9A: o << "        { const uint8_t d = SMP_P8(); const unsigned lo = SMP_RD(SMP_DP(d)); SMP_IO();\n"
                 << "          const unsigned m = lo | (unsigned)SMP_RD(SMP_DP(d + 1)) << 8;\n"
                 << "          const unsigned ya = (unsigned)y_ << 8 | a_;\n"
                 << "          const unsigned r = ya - m;\n"
                 << "          SMP_SETF(PSW_V, (ya ^ r) & (ya ^ m) & 0x8000);\n"
                 << "          SMP_SETF(PSW_H, !((ya ^ m ^ r) & 0x1000));\n"
                 << "          SMP_SETF(PSW_C, ya >= m);\n"
                 << "          y_ = (uint8_t)(r >> 8); a_ = (uint8_t)r;\n"
                 << "          nz16((uint16_t)r, &psw_); }\n"; break;
    case 0x5A: o << "        { const uint8_t d = SMP_P8(); const unsigned lo = SMP_RD(SMP_DP(d));\n"
                 << "          const unsigned m = lo | (unsigned)SMP_RD(SMP_DP(d + 1)) << 8;\n"
                 << "          const unsigned ya = (unsigned)y_ << 8 | a_;\n"
                 << "          SMP_SETF(PSW_C, ya >= m);\n"
                 << "          nz16((uint16_t)(ya - m), &psw_); }\n"; break;
    case 0xC8: o << "        (void)cmpv(x_, SMP_P8(), &psw_);\n"; break;
    case 0x3E: o << "        (void)cmpv(x_, SMP_RD(SMP_DP(SMP_P8())), &psw_);\n"; break;
    case 0x1E: o << "        (void)cmpv(x_, SMP_RD(SMP_P16()), &psw_);\n"; break;
    case 0xAD: o << "        (void)cmpv(y_, SMP_P8(), &psw_);\n"; break;
    case 0x7E:
        if (in.snd_port)
            o << "        (void)cmpv(y_, SMP_SND_DP(SMP_P8()), &psw_);\n";
        else
            o << "        (void)cmpv(y_, SMP_RD(SMP_DP(SMP_P8())), &psw_);\n";
        break;
    case 0x5E: o << "        (void)cmpv(y_, SMP_RD(SMP_P16()), &psw_);\n"; break;

    /* ---- the special arithmetic ---- */
    case 0xCF: o << "        { const unsigned r = y_ * a_;\n"
                 << "          y_ = (uint8_t)(r >> 8); a_ = (uint8_t)r;\n"
                 << "          nz(y_, &psw_); }\n"; break;
    case 0x9E: o << "        { const unsigned ya = (unsigned)y_ << 8 | a_;\n"
                 << "          SMP_SETF(PSW_H, (y_ & 15) >= (x_ & 15));\n"
                 << "          SMP_SETF(PSW_V, y_ >= x_);\n"
                 << "          if (y_ < (unsigned)x_ << 1) {\n"
                 << "              a_ = (uint8_t)(ya / x_);\n"
                 << "              y_ = (uint8_t)(ya % x_);\n"
                 << "          } else {\n"
                 << "              const unsigned over = ya - ((unsigned)x_ << 9);\n"
                 << "              a_ = (uint8_t)(255u - over / (256u - x_));\n"
                 << "              y_ = (uint8_t)(x_ + over % (256u - x_));\n"
                 << "          }\n"
                 << "          nz(a_, &psw_); }\n"; break;
    case 0x9F: o << "        SMP_LOAD(a_, a_ >> 4 | a_ << 4);\n"; break;
    case 0xDF: o << "        if ((psw_ & PSW_C) || a_ > 0x99) { a_ += 0x60; psw_ |= PSW_C; }\n"
                 << "        if ((psw_ & PSW_H) || (a_ & 0x0F) > 9) a_ += 0x06;\n"
                 << "        nz(a_, &psw_);\n"; break;
    case 0xBE: o << "        if (!(psw_ & PSW_C) || a_ > 0x99) { a_ -= 0x60; psw_ &= (uint8_t)~PSW_C; }\n"
                 << "        if (!(psw_ & PSW_H) || (a_ & 0x0F) > 9) a_ -= 0x06;\n"
                 << "        nz(a_, &psw_);\n"; break;

    /* ---- the flags ---- */
    case 0x60: o << "        psw_ &= (uint8_t)~PSW_C;\n"; break;
    case 0x80: o << "        psw_ |= PSW_C;\n"; break;
    case 0xED: o << "        psw_ ^= PSW_C;\n"; break;
    case 0xE0: o << "        psw_ &= (uint8_t)~(PSW_V | PSW_H);\n"; break;
    case 0x20: o << "        psw_ &= (uint8_t)~PSW_P;\n"; break;
    case 0x40: o << "        psw_ |= PSW_P;\n"; break;
    case 0xA0: o << "        psw_ |= PSW_I;\n"; break;
    case 0xC0: o << "        psw_ &= (uint8_t)~PSW_I;\n"; break;

    /* ---- the stack ---- */
    case 0x2D: o << "        SMP_PUSH(a_);\n"; break;
    case 0x4D: o << "        SMP_PUSH(x_);\n"; break;
    case 0x6D: o << "        SMP_PUSH(y_);\n"; break;
    case 0x0D: o << "        SMP_PUSH(psw_);\n"; break;
    case 0xAE: o << "        a_ = SMP_POP();\n"; break;
    case 0xCE: o << "        x_ = SMP_POP();\n"; break;
    case 0xEE: o << "        y_ = SMP_POP();\n"; break;
    case 0x8E: o << "        psw_ = SMP_POP();\n"; break;

    /* ---- the transfers ---- */
    case 0x5F: o << "        pc_ = SMP_P16();\n"; break;
    case 0x3F: { const int t = in.target;
                 o << "        (void)SMP_P16(); SMP_CALL(" << hex4(unsigned(t)) << ");\n"; break; }
    case 0x4F: o << "        { const uint8_t d = SMP_P8(); SMP_CALL((uint16_t)(0xFF00u | d)); }\n"; break;
    case 0x01: case 0x11: case 0x21: case 0x31: case 0x41: case 0x51: case 0x61: case 0x71:
    case 0x81: case 0x91: case 0xA1: case 0xB1: case 0xC1: case 0xD1: case 0xE1: case 0xF1:   /* TCALL */
        o << "        SMP_CALL(SMP_WORD(" << hex4(0xFFDEu - 2u * (op >> 4)) << "));\n"; break;
    case 0x1F: o << "        { const uint16_t w = SMP_P16(); pc_ = SMP_WORD((uint16_t)(w + x_));\n"
                 << "          SNES_SINK(smp_ind, w, pc_); }\n"; break;
    case 0x6F: o << "        { const uint8_t l = SMP_POP(); pc_ = (uint16_t)(l | SMP_POP() << 8); }\n"; break;
    case 0x7F: o << "        psw_ = SMP_POP();\n        { const uint8_t l = SMP_POP(); pc_ = (uint16_t)(l | SMP_POP() << 8); }\n"; break;
    case 0x0F: o << "        SMP_PUSH(pc_ >> 8); SMP_PUSH(pc_); SMP_PUSH(psw_);\n"
                 << "        psw_ = (uint8_t)((psw_ | PSW_B) & ~PSW_I);\n"
                 << "        pc_ = SMP_WORD(0xFFDEu);\n"; break;
    case 0x2F: o << "        { const int8_t off = (int8_t)SMP_P8(); pc_ = (uint16_t)(pc_ + off); }\n"; break;
    case 0xFE: o << "        y_--;\n"; break;

    /* ---- the bit operations ---- */
    case 0x0E: o << "        { const uint16_t at = SMP_P16(); const uint8_t m = SMP_RD(at);\n"
                 << "          nz((uint8_t)(a_ - m), &psw_); (void)SMP_RD(at); SMP_WR(at, m | a_); }\n"; break;
    case 0x4E: o << "        { const uint16_t at = SMP_P16(); const uint8_t m = SMP_RD(at);\n"
                 << "          nz((uint8_t)(a_ - m), &psw_); (void)SMP_RD(at); SMP_WR(at, m & ~a_); }\n"; break;
    case 0x0A: case 0x2A: case 0x4A: case 0x6A: case 0x8A: case 0xAA: case 0xCA: case 0xEA:
        o << "        { const uint16_t w = SMP_P16(); const uint16_t at = w & 0x1FFF;\n"
          << "          const unsigned bit = w >> 13;\n"
          << "          const uint8_t m = SMP_RD(at);\n"
          << "          const unsigned b = (m >> bit) & 1u, c = psw_ & PSW_C;\n";
        switch (op) {
        case 0x0A: o << "          SMP_SETF(PSW_C, c | b);\n"; break;
        case 0x2A: o << "          SMP_SETF(PSW_C, c | !b);\n"; break;
        case 0x4A: o << "          SMP_SETF(PSW_C, c & b);\n"; break;
        case 0x6A: o << "          SMP_SETF(PSW_C, c & !b);\n"; break;
        case 0x8A: o << "          SMP_SETF(PSW_C, c ^ b);\n"; break;
        case 0xAA: o << "          SMP_SETF(PSW_C, b);\n"; break;
        case 0xCA: o << "          SMP_WR(at, (m & ~(1u << bit)) | c << bit);\n"; break;
        default: o << "          SMP_WR(at, m ^ (1u << bit));\n"; break;
        }
        o << "        }\n"; break;

    /* ---- the stops ---- */
    case 0xEF: o << "        machine.smp.halted = 1;\n"; break;
    case 0xFF: o << "        machine.smp.halted = 2;\n"; break;

    case 0x00: break;   /* NOP */
    default:
        /* SET1/CLR1 below; anything else left without a body must not build:
         * an empty one runs as a silent NOP */
        if ((op & 0x0F) != 0x02) o << "#error SPC700 opcode without a translation: " << unsigned(op) << "\n";
        break;
    }

    if ((op & 0x0F) == 0x02) {   /* SET1/CLR1 dp.bit */
        o << "        { const uint16_t at = SMP_DP(SMP_P8());\n"
          << "          SMP_WR(at, SMP_RD(at) " << (op & 0x10 ? "& " : "| ")
          << (op & 0x10 ? "~(1u" : "(1u") << " << " << (op >> 5) << "u));\n"
          << "        }\n";
    }
}

void SpxEmitter::emit_region(std::ostream& o, int r) {
    const auto& keys = regions_[size_t(r)];
    // Linear NOP regions can cover most of A-RAM. Keep every entry and
    // every instruction boundary, but emit the step body only once.
    const bool nops = keys.size() > 1 && std::all_of(keys.begin(), keys.end(),
        [&](const SpxKey& k) { return ins_.at(k).op == 0; });
    o << "\nstatic int32_t smp_r_" << r << "(int32_t budget, unsigned entry) {\n"
      << "    SNES_SMP_LOAD();\n";
    if (nops) {
        o << "    (void)entry;\n    do {\n";
    } else {
        o << "    int ni;\n    unsigned bcv_ = 0;\n    switch (entry) {\n";
        for (const SpxKey& k : keys) {
            const SpxIns& in = ins_.at(k);
            if (in.label)
                o << "    case " << in.local << "u: goto L_" << hex4(in.pc) << ";\n";
        }
        o << "    default: __builtin_unreachable();\n    }\n";
    }
    for (size_t i = 0; i < keys.size(); i++) {
        const SpxIns& in = ins_.at(keys[i]);
        if (!nops) o << "L_" << hex4(in.pc) << ":\n";
        /* the interpreter's contract: the body starts past its own opcode
         * (smp_exec runs with pc = instruction + 1) — the label re-anchors
         * it, whatever path reached the label */
        if (nops) o << "    pc_++;\n";
        else o << "    pc_ = " << hex4(in.pc + 1) << ";\n";
        /* this instruction's yield base: pause2 as it stands at the label
         * (zero after a completed instruction, the previous yield's
         * position on a retry) — the interpreter's own prev_pause2 */
        o << "    smp_yield_base2 = machine.smp.pause2;\n";
        o << "    smp_op_pc = (uint16_t)(pc_ - 1);\n";
        o << "    SNES_SINK(smp_exec, smp_op_pc, " << hex4(in.op) << ");\n";
        o << "    SNES_SINK(smp_timing, " << hex4(in.op) << ", (int32_t)budget);\n";
        o << "    {\n";
        o << "        smp_pos2 = 2; ticks_done = 0;\n";
        o << "        if (!machine.s9x_idle_skip) { smp_cycle_tick(); ticks_done = 1; }\n";
        /* MOVW dp,YA reads the low byte before the two writes: the table's
         * cycle count plus one outside the snes9x profile */
        if (in.op == 0xDA) o << "        cyc = machine.s9x_idle_skip ? 4u : 5u;\n";
        else o << "        cyc = " << unsigned(cycles_[in.op]) << "u;\n";
        emit_body(o, in);
        o << "        while (ticks_done < cyc) { smp_cycle_tick(); ticks_done++; }\n";
        o << "        { FILE *tf_ = snes_apu_trace_file(); if (tf_) fprintf(tf_, \"O pc_=%04x c=%u a=%u\\n\", smp_op_pc, cyc * 13u, (uint32_t)machine.cpu.cycles * 6u); }\n";
        /* the interpreter's per-instruction commit (the dispatcher loop's
         * own): the machine view advances every instruction, so a port
         * access that yields through the shared setjmp leaves pc at this
         * instruction's start for the retry */
        o << "        SNES_SMP_SAVE();\n";
        /* the interpreter's own per-instruction clock charge, so the port
         * checks inside the region see the same shrinking debt */
        o << "        machine.smp.debt -= ((int64_t)cyc * 2 - (int64_t)machine.smp.pause2) * (int64_t)smp_den_half;\n";
        o << "        machine.smp.pause2 = 0;\n";
        o << "        smp_gen_steps++;\n";
        o << "        budget -= (int32_t)cyc;\n";
        o << "        snes_smp_gen_mark(cyc, "
          << "(smp_op_pc & 0xFFF0u) != 0x00F0u);\n";
        o << "        if (smp_gen_touched) goto dyn_;\n";
        o << "    }\n";
        if (nops) {
            o << "    } while (budget > 0 && pc_ <= " << hex4(keys.back().pc) << ");\n"
              << "dyn_:\n    return budget;\n}\n";
            return;
        }
        emit_exit(o, in, r);
    }
    o << "out_:\n    return budget;\n"
      << "chain_:\n    smp_gen_next = ni; return budget;\n"
      << "dyn_:\n    return budget;\n"
      << "}\n";
}

std::string SpxEmitter::run(const std::string& path, const std::string& header_path,
                            SpxEmitStats& stats, std::string& error) {
    {
        std::ifstream h(header_path);
        if (!h) { error = "Cannot read the runtime header: " + header_path; return ""; }
        std::stringstream hb;
        hb << h.rdbuf();
        if (!parse_cycles_table(hb.str(), cycles_, error)) return "";
    }
    if (!load(path, error)) return "";
    walk();
    plan();
    if (ins_.empty()) { error = "The driver file decoded to nothing: " + path; return ""; }

    std::ostringstream o;
    o << "/* Generated by m0recomp --system snes --spx. Do not edit. */\n"
      << "#include \"snes_smp_gen.h\"\n"
      << "#pragma GCC diagnostic ignored \"-Wunused-label\"\n"
      << "#pragma GCC diagnostic ignored \"-Wunused-variable\"\n"
      << "#pragma GCC diagnostic ignored \"-Wunused-but-set-variable\"\n"
      << "static int smp_gen_next = -1;\n"
      << "uint32_t smp_gen_calls, smp_gen_steps, smp_gen_interp_steps;\n"
      << "typedef int32_t (*snes_smp_region_fn)(int32_t budget, unsigned entry);\n\n";
    for (size_t r = 0; r < regions_.size(); r++)
        o << "static int32_t smp_r_" << r << "(int32_t budget, unsigned entry) __attribute__((noinline));\n";
    for (size_t r = 0; r < regions_.size(); r++) emit_region(o, int(r));

    std::vector<const SpxIns*> entries;
    for (const auto& [key, in] : ins_)
        if (in.label) entries.push_back(&in);
    stats.regions = unsigned(regions_.size());
    stats.entries = unsigned(entries.size());
    stats.instructions = unsigned(ins_.size());
    stats.spans = unsigned(spans_.size());
    unsigned bytes = 0;
    for (const auto& s : spans_) bytes += s.hi - s.lo + 1;
    stats.bytes = bytes;

    const size_t count = entries.size();
    o << "\nstatic const snes_smp_region_fn region_fn[" << std::max<size_t>(regions_.size(), 1) << "] = {";
    for (size_t r = 0; r < regions_.size(); r++) o << (r % 8 ? " " : "\n    ") << "smp_r_" << r << ",";
    if (regions_.empty()) o << "0";
    o << "\n};\nstatic const uint16_t entry_pc[" << std::max<size_t>(count, 1) << "] = {";
    for (size_t i = 0; i < count; i++) o << (i % 12 ? " " : "\n    ") << hex4(entries[i]->pc) << ",";
    if (!count) o << "0";
    o << "\n};\nstatic const uint16_t entry_region[" << std::max<size_t>(count, 1) << "] = {";
    for (size_t i = 0; i < count; i++) o << (i % 16 ? " " : "\n    ") << entries[i]->region << ",";
    if (!count) o << "0";
    o << "\n};\nstatic const uint16_t entry_local[" << std::max<size_t>(count, 1) << "] = {";
    for (size_t i = 0; i < count; i++) o << (i % 16 ? " " : "\n    ") << entries[i]->local << "u,";
    if (!count) o << "0";
    /* the guard: each entry's span, re-checked when a store touched it */
    o << "\n};\nstatic const uint16_t entry_span[" << std::max<size_t>(count, 1) << "] = {";
    for (size_t i = 0; i < count; i++) o << (i % 16 ? " " : "\n    ") << pc_span_[entries[i]->pc] << "u,";
    if (!count) o << "0";
    o << "\n};\nstatic const struct { uint16_t lo, hi; uint64_t ck; } smp_gen_span["
      << std::max<size_t>(spans_.size(), 1) << "] = {";
    for (size_t i = 0; i < spans_.size(); i++)
        o << (i % 2 ? " " : "\n    ") << "{" << hex4(spans_[i].lo) << "," << hex4(spans_[i].hi)
          << ",0x" << std::hex << spans_[i].ck << std::dec << "ULL},";
    if (spans_.empty()) o << "{0,0,0}";
    o << "\n};\nstatic uint8_t smp_gen_span_state[" << std::max<size_t>(spans_.size(), 1) << "] = {";
    for (size_t i = 0; i < spans_.size(); i++) o << "255u,";   /* unknown: checked on first entry */
    if (spans_.empty()) o << "255u";
    uint16_t span_lo = 0xFFFFu, span_hi = 0;
    for (const SpxSpan& s : spans_) {
        span_lo = std::min(span_lo, s.lo);
        span_hi = std::max<uint16_t>(span_hi, s.hi);
    }
    unsigned longest = 1;
    for (const SpxSpan& sp : spans_) longest = std::max(longest, unsigned(sp.hi - sp.lo) + 1);
    o << "\n};\nstatic const uint16_t smp_gen_span_lo = " << hex4(span_lo)
      << ", smp_gen_span_hi = " << hex4(span_hi) << ";\n"
      << "uint8_t smp_gen_touched;   /* a store landed inside the driver's blocks */\n";
    /* open addressing over pc, twice as many slots as entries */
    unsigned bits = 4;
    while ((size_t(1) << bits) < count * 2) bits++;
    const size_t slots = size_t(1) << bits;
    auto slot_of = [&](uint32_t pc) {
        const uint64_t h64 = uint64_t(pc) * 0x9E3779B97F4A7C15ull;
        return unsigned((uint32_t(h64) ^ uint32_t(h64 >> 32)) >> (32 - bits));
    };
    std::vector<uint32_t> slot(slots, 0xFFFFFFFFu);
    for (size_t i = 0; i < count; i++) {
        unsigned h = slot_of(entries[i]->pc);
        while (slot[h] != 0xFFFFFFFFu) h = (h + 1) & (slots - 1);
        slot[h] = uint32_t(i);
    }
    const char* empty_s = count >= 0xFFFF ? "0xFFFFFFFFu" : "0xFFFFu";
    o << "static const uint" << (count >= 0xFFFF ? 32 : 16) << "_t entry_slot[" << slots << "] = {";
    for (size_t i = 0; i < slots; i++)
        o << (i % 12 ? " " : "\n    ") << (slot[i] == 0xFFFFFFFFu ? empty_s : std::to_string(slot[i])) << ",";
    o << "\n};\n\n"
      << "/* a span's bytes still match what was translated?  255: unknown */\n"
      << "static int smp_gen_entry_ok(unsigned i) {\n"
      << "    const unsigned si = entry_span[i];\n"
      << "    if (smp_gen_span_state[si] == 255u) {\n"
      << "        uint64_t ck = 0xcbf29ce484222325ull;\n"
      << "        for (unsigned x = smp_gen_span[si].lo; x <= smp_gen_span[si].hi; x++)\n"
      << "            ck = (ck ^ machine.smp.ram[x]) * 0x100000001b3ull;\n"
      << "        smp_gen_span_state[si] = ck == smp_gen_span[si].ck;\n"
      << "    }\n"
      << "    return smp_gen_span_state[si] != 0u;\n"
      << "}\n\n"
      << "int snes_smp_gen_lookup(uint16_t pc) {\n"
      << "    const int hint = smp_gen_next;\n"
      << "    if (hint >= 0 && entry_pc[hint] == pc) {\n"
      << "        if (smp_gen_entry_ok((unsigned)hint)) return hint;\n"
      << "        smp_gen_next = -1;\n"
      << "        return -1;\n"
      << "    }\n"
      << "    const uint64_t h64 = (uint64_t)pc * 0x9E3779B97F4A7C15ull;\n"
      << "    unsigned h = ((uint32_t)h64 ^ (uint32_t)(h64 >> 32)) >> " << (32 - bits) << ";\n"
      << "    for (;;) {\n"
      << "        const " << (count >= 0xFFFF ? "uint32_t" : "uint16_t") << " i = entry_slot[h];\n"
      << "        if (i == " << empty_s << ") return -1;\n"
      << "        if (entry_pc[i] == pc) return smp_gen_entry_ok(i) ? (int)i : -1;\n"
      << "        h = (h + 1u) & " << (slots - 1) << "u;\n"
      << "    }\n"
      << "}\n\n"
      << "int32_t snes_smp_gen_enter(int entry, int32_t budget) {\n"
      << "    smp_gen_calls++;\n"
      << "    return region_fn[entry_region[entry]](budget, entry_local[entry]);\n"
      << "}\n\n"
      << "/* every A-RAM store comes here: the spans are sorted by lo, so only those\n"
      << " * starting within the longest length below the address can hold it */\n"
      << "void snes_smp_gen_touch(uint16_t at) {\n"
      << "    if (at < smp_gen_span_lo || at > smp_gen_span_hi) return;\n"
      << "    unsigned lo = 0, hi = sizeof smp_gen_span / sizeof *smp_gen_span;\n"
      << "    while (lo < hi) {\n"
      << "        const unsigned mid = (lo + hi) / 2;\n"
      << "        if (smp_gen_span[mid].lo <= at) lo = mid + 1; else hi = mid;\n"
      << "    }\n"
      << "    while (lo-- && (unsigned)(at - smp_gen_span[lo].lo) < " << longest << "u)\n"
      << "        if (at <= smp_gen_span[lo].hi) { smp_gen_span_state[lo] = 255u; smp_gen_touched = 1; }\n"
      << "}\n";
    return o.str();
}

} // namespace

std::string emit_spx_code(const std::string& spx_path, const std::string& header_path,
                          SpxEmitStats& stats, std::string& error) {
    SpxEmitter e;
    return e.run(spx_path, header_path, stats, error);
}

} // namespace m0boy::snes
