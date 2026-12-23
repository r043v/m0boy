/**
 * @file gp32_aot.cpp
 * @brief GP32 static recompiler: the port of targets/gp32/runtime/recompile.py's default mode.
 */
#include "m0boy/gp32_aot.h"
#include "../../../targets/common/runtime/armv4t_arm.h"
#include "../../../targets/common/runtime/armv4t_thumb.h"

#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <vector>

namespace fs = std::filesystem;

namespace m0boy {
namespace {

#include "gp32_aot_templates.inc"

constexpr uint32_t PAGE = 1024;
constexpr unsigned PART = 2500;   // instructions per generated part
const char* const PUBLIC[] = {"arm920t_set_status", "arm920t_reset", "arm920t_data_byte", "arm920t_step"};

enum Mode { ARM = 0, THUMB = 1 };
const char* const kMode[2] = {"arm", "thumb"};
const unsigned kWidth[2] = {4, 2};

using Instructions = std::map<uint32_t, uint32_t>;

struct Program {
    Instructions code[2];
    uint32_t base = 0x0C000000;
    size_t size = 0;
    std::string digest;
};

std::string fmt(const char* format, ...) __attribute__((format(printf, 1, 2)));
std::string fmt(const char* format, ...) {
    char buffer[512];
    va_list args;
    va_start(args, format);
    vsnprintf(buffer, sizeof buffer, format, args);
    va_end(args);
    return buffer;
}

// ---- SHA-1 (the map names the image it describes by its digest) -------------------------------------------------
std::string sha1_hex(const std::vector<uint8_t>& data) {
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    std::vector<uint8_t> msg(data);
    msg.push_back(0x80);
    while (msg.size() % 64 != 56) msg.push_back(0);
    const uint64_t bits = static_cast<uint64_t>(data.size()) * 8;
    for (int i = 7; i >= 0; i--) msg.push_back(static_cast<uint8_t>(bits >> (8 * i)));
    auto rol = [](uint32_t x, int n) { return (x << n) | (x >> (32 - n)); };
    for (size_t at = 0; at < msg.size(); at += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++)
            w[i] = uint32_t(msg[at + 4 * i]) << 24 | uint32_t(msg[at + 4 * i + 1]) << 16 |
                   uint32_t(msg[at + 4 * i + 2]) << 8 | msg[at + 4 * i + 3];
        for (int i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6; }
            const uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    char out[41];
    for (int i = 0; i < 5; i++) snprintf(out + 8 * i, 9, "%08x", h[i]);
    return out;
}

// ---- the routines gp32_hle.c writes into RAM, outside any application image -------------------------------------
Instructions hle_stubs() {
    std::vector<std::pair<uint32_t, std::vector<uint32_t>>> routines = {
        {0x0C7B1400, {0xEF7F0000, 0xE12FFF1E}},   // display flip
        {0x0C7B0400, {0xE92D503F, 0xE59F0020, 0xE5901000, 0xE2811001, 0xE5801000, 0xE5902004, 0xE3520000,
                      0x11A0E00F, 0x112FFF12, 0xE8BD503F, 0xE25EF004}},   // timer tick interrupt
        {0x0C7B0430, {0xE25EF004}},   // empty interrupt handler
    };
    for (uint32_t entry = 0; entry < 13; entry++)   // card pin routines
        routines.push_back({0x0C7AB800 + 8 * entry, {0xEF7F0010 + entry, 0xE12FFF1E}});
    Instructions found;
    for (const auto& [start, words] : routines)
        for (size_t i = 0; i < words.size(); i++) found[start + 4 * uint32_t(i)] = words[i];
    return found;
}

bool load(const std::string& map_path, const std::string& image_path, Program& program, std::string& error) {
    std::ifstream image_file(image_path, std::ios::binary);
    if (!image_file) { error = "cannot read " + image_path; return false; }
    const std::vector<uint8_t> image((std::istreambuf_iterator<char>(image_file)), std::istreambuf_iterator<char>());
    std::ifstream map(map_path);
    if (!map) { error = "cannot read " + map_path; return false; }
    const std::string digest = sha1_hex(image);
    bool have_base = false, have_bios = false;
    uint32_t base = 0, bios_a = 0, bios_b = 0;
    struct Section { uint64_t offset, length; std::string kind, mode; };
    std::vector<Section> sections;
    std::string line;
    while (std::getline(map, line)) {
        std::istringstream in(line);
        std::vector<std::string> fields;
        for (std::string f; in >> f;) fields.push_back(f);
        if (fields.empty() || fields[0][0] == '#') continue;
        if (fields[0] == "base" && fields.size() > 1) {
            base = static_cast<uint32_t>(std::stoul(fields[1], nullptr, 16));
            have_base = true;
        } else if (fields[0] == "image" && fields.size() > 2) {
            if (std::stoull(fields[1]) != image.size() || fields[2] != digest) {
                error = image_path + " is not the image described by " + map_path;
                return false;
            }
        } else if (fields[0] == "bios" && fields.size() > 2) {
            bios_a = static_cast<uint32_t>(std::stoul(fields[1], nullptr, 16));
            bios_b = static_cast<uint32_t>(std::stoul(fields[2], nullptr, 16));
            have_bios = true;
        } else if (fields.size() > 3) {
            sections.push_back({std::stoull(fields[0], nullptr, 16), std::stoull(fields[1], nullptr, 16), fields[2], fields[3]});
        }
    }
    if (!have_base) { error = map_path + ": no base line"; return false; }
    program.base = base;
    program.size = image.size();
    program.digest = digest;
    for (const Section& s : sections) {
        if (!(s.kind == "natural" || s.kind == "forced" || s.kind == "static")) continue;   // "inferred" is mostly padding
        const int mode = s.mode == "arm" ? ARM : s.mode == "thumb" ? THUMB : -1;
        if (mode < 0) continue;
        const uint64_t width = kWidth[mode];
        const uint64_t first = (s.offset + width - 1) & ~(width - 1);
        for (uint64_t at = first; at + width <= s.offset + s.length; at += width) {
            const uint64_t address = have_bios && at >= bios_a ? uint64_t(bios_b) + at - bios_a : uint64_t(base) + at;
            uint32_t word = 0;
            for (uint64_t i = 0; i < width && at + i < image.size(); i++) word |= uint32_t(image[at + i]) << (8 * i);
            program.code[mode][static_cast<uint32_t>(address)] = word;
        }
    }
    for (const auto& [address, word] : hle_stubs()) program.code[ARM].emplace(address, word);
    return true;
}

// ---- classification of instructions -----------------------------------------------------------------------------
bool leaves(int mode, uint32_t opcode) {
    return mode == ARM ? (opcode & 0x0F000000) == 0x0F000000 : (opcode & 0xFF00) == 0xDF00;
}

// An ARM data processing or multiply instruction that cannot reach memory, the PC, the mode or the interrupt masks.
bool pure(uint32_t opcode) {
    if (opcode >> 28 == 15 || (opcode & 0x0C000000)) return false;
    const uint32_t high = opcode >> 16 & 15, low = opcode >> 12 & 15;
    if (!(opcode & 0x02000000) && (opcode & 0x90) == 0x90) {
        if ((opcode & 0x60) || (opcode & 0x01000000)) return false;   // halfword and signed transfers, swaps
        if (opcode & 0x00800000) return high != 15 && low != 15;
        return !(opcode & 0x00400000) && high != 15;
    }
    const uint32_t operation = opcode >> 21 & 15;
    if (operation >= 8 && operation <= 11 && !(opcode & 0x00100000)) return false;   // status moves, branches
    return low != 15;
}

// Addresses entered by a branch: a run of instructions starts there.
std::set<uint32_t> branch_targets(const Instructions& arm) {
    std::set<uint32_t> found;
    for (const auto& [address, opcode] : arm) {
        const auto t = armv4t_arm(opcode);
        if (t.op == A4_B || t.op == A4_BL) found.insert(address + 8 + t.imm);
    }
    return found;
}

// {first address: length} of the inlined pure instructions which one check covers: consecutive, in one cache line,
// entered at the first only.
std::map<uint32_t, unsigned> runs(const Instructions& arm, const std::vector<uint32_t>& addresses,
                                  const std::set<uint32_t>& entries) {
    std::map<uint32_t, unsigned> found;
    std::vector<uint32_t> current;
    for (size_t i = 0; i <= addresses.size(); i++) {
        const bool has = i < addresses.size();
        const uint32_t address = has ? addresses[i] : 0;
        const bool fits = has && pure(arm.at(address));
        if (!current.empty() && (!fits || address != current.back() + 4 || !(address % 32) || entries.count(address))) {
            if (current.size() > 1) found[current[0]] = static_cast<unsigned>(current.size());
            current.clear();
        }
        if (fits) current.push_back(address);
    }
    return found;
}

// ---- generation -------------------------------------------------------------------------------------------------
using PageKey = std::pair<uint32_t, int>;   // page number, mode: ordered as Python's (page, "arm"/"thumb")
using PageList = std::vector<std::pair<PageKey, std::vector<uint32_t>>>;

std::string map_macros(const Program& p) {
    std::string header;
    if (p.size) header = fmt("base %08x\\nimage %zu ", p.base, p.size) + p.digest + "\\n";
    return fmt("\n#define MAP_BASE 0x%08xu\n#define MAP_BYTES %zuu\n", p.base, p.size) + "#define MAP_HEADER \"" + header + "\"\n";
}

std::string part_header(unsigned index) {
    std::string text;
    for (const char* name : PUBLIC) text += fmt("#define %s m0_part%u_%s\n", name, index, name);
    return text + kHEADER + "#define COUNT(at) ((void)0)\n" + kPART_HEADER;
}

std::string source_reg(unsigned reg, unsigned bias) {
    if (reg == A4_NONE) return "0u";
    return reg == 15 ? fmt("pc + %uu", bias) : fmt("cpu->r[%u]", reg);
}

std::string alu_body(unsigned op, unsigned rd, unsigned rn, const std::string& rhs,
                     bool flags, const char* carry, unsigned bias = 8) {
    const auto dest = rd == A4_NONE ? "" : rd == 15 ? "uint32_t target = " : fmt("cpu->r[%u] = ", rd);
    auto body = fmt("    %sgp32_alu(cpu, %u, %s, %s, %s, %s);\n", dest.c_str(), op,
                    source_reg(rn, bias).c_str(), rhs.c_str(), flags && rd != 15 ? "true" : "false", carry);
    if (rd == 15)
        body += flags ? "    armv4t_restore(cpu, target);\n" : "    armv4t_jump(cpu, target);\n";
    return body;
}

std::string generate_part(const Instructions code[2], const PageList& pages, const std::set<uint32_t>& entries) {
    std::string out;
    // One function per distinct opcode, shared by all of its addresses.
    for (int mode = ARM; mode <= THUMB; mode++) {
        std::set<uint32_t> used;
        for (const auto& [key, addresses] : pages) {
            if (key.second != mode) continue;
            for (uint32_t address : addresses) used.insert(code[mode].at(address));
        }
        for (uint32_t opcode : used) {
            unsigned condition;
            std::string body;
            std::string result;
            if (mode == ARM) {
                const auto t = armv4t_arm(opcode);
                condition = t.cond;
                if (t.op == A4_BX)
                    body = "    armv4t_exchange(cpu, " + source_reg(t.rm, 8) + ");\n";
                if (t.op <= A4_MVN && t.rm == A4_NONE) {
                    const char* carry = t.amount ? (t.imm >> 31 ? "true" : "false") : "(cpu->cpsr & C) != 0";
                    body = alu_body(t.op, t.rd, t.rn, fmt("0x%xu", t.imm), t.flags, carry);
                }
                if (t.op <= A4_MVN && t.rm != A4_NONE) {
                    const bool reg = t.rs != A4_NONE;
                    const unsigned bias = reg ? 12 : 8;
                    const auto amount = reg ? source_reg(t.rs, 8) : fmt("%uu", unsigned(t.amount));
                    body = fmt("    Armv4tShift rhs = armv4t_shift(%s, %u, %s, cpu->cpsr);\n",
                               source_reg(t.rm, bias).c_str(), unsigned(t.shift), amount.c_str());
                    body += alu_body(t.op, t.rd, t.rn, "rhs.value", t.flags, "rhs.carry", bias);
                }
                if (t.op == A4_BL) body = "    cpu->r[14] = pc + 4;\n";
                if (t.op == A4_B || t.op == A4_BL)
                    body += fmt("    cpu->r[15] = pc + 0x%xu;\n", 8u + t.imm);
            } else {
                const auto t = armv4t_thumb(static_cast<uint16_t>(opcode));
                condition = t.cond;
                if ((t.op == T4_LDR || t.op == T4_STR) && t.rm == T4_NONE)
                    result = fmt("gp32_thumb_word(cpu, pc, %s, %u, %u, %u)",
                                 t.op == T4_LDR ? "T4_LDR" : "T4_STR", unsigned(t.rd),
                                 unsigned(t.rn), unsigned(t.imm));
                if (t.op == T4_BX)
                    body = "    armv4t_exchange(cpu, " + source_reg(t.rm, 4) + ");\n";
                if (t.op == T4_ADDRESS || t.op == T4_ADJUST_SP) {
                    const char* base = t.rn == 15 ? "((pc + 4u) & ~3u)" : "cpu->r[13]";
                    body = fmt("    cpu->r[%u] = %s %c %uu;\n", unsigned(t.rd), base,
                               t.imm < 0 ? '-' : '+', unsigned(t.imm < 0 ? -t.imm : t.imm));
                }
                if (t.op >= T4_ADD_HI && t.op <= T4_MOV_HI) {
                    static constexpr unsigned ops[] = {A4_ADD, A4_CMP, A4_MOV};
                    const bool compare = t.op == T4_CMP_HI;
                    body = alu_body(ops[t.op - T4_ADD_HI], compare ? unsigned(A4_NONE) : t.rd,
                                    t.rn, source_reg(t.rm, 4), compare, "(cpu->cpsr & C) != 0", 4);
                }
                if (t.op >= T4_ADD && t.op <= T4_CMP) {
                    static constexpr unsigned ops[] = {A4_ADD, A4_SUB, A4_MOV, A4_CMP};
                    const auto rhs = t.rm == T4_NONE ? fmt("0x%xu", unsigned(t.imm)) : source_reg(t.rm, 4);
                    body = alu_body(ops[t.op - T4_ADD], t.op == T4_CMP ? unsigned(A4_NONE) : t.rd,
                                    t.rn, rhs, true, "(cpu->cpsr & C) != 0");
                }
                if ((t.op >= T4_LSL && t.op <= T4_ASR) ||
                    (t.op >= T4_LSL_REG && t.op <= T4_ASR_REG) || t.op == T4_ROR) {
                    const bool reg = t.rm != T4_NONE;
                    const unsigned type = t.op == T4_ROR ? 3 : t.op - (reg ? T4_LSL_REG : T4_LSL);
                    const auto amount = reg ? source_reg(t.rm, 4) : fmt("%uu", unsigned(t.imm));
                    body = fmt("    Armv4tShift rhs = armv4t_shift(%s, %u, %s, cpu->cpsr);\n",
                               source_reg(t.rn, 4).c_str(), type, amount.c_str());
                    body += fmt("    cpu->r[%u] = gp32_alu(cpu, 13, 0u, rhs.value, true, rhs.carry);\n", unsigned(t.rd));
                } else if (t.op == T4_MUL) {
                    body = fmt("    cpu->r[%u] *= cpu->r[%u];\n    gp32_nz(cpu, cpu->r[%u]);\n",
                               unsigned(t.rd), unsigned(t.rm), unsigned(t.rd));
                } else if (t.op >= T4_AND && t.op <= T4_MVN) {
                    static constexpr unsigned ops[] = {
                        A4_AND, A4_EOR, A4_NONE, A4_NONE, A4_NONE, A4_ADC, A4_SBC, A4_NONE,
                        A4_TST, A4_SUB, A4_CMP, A4_CMN, A4_ORR, A4_NONE, A4_BIC, A4_MVN};
                    const bool test = t.op == T4_TST || t.op == T4_CMP_REG || t.op == T4_CMN;
                    body = alu_body(ops[t.op - T4_AND], test ? unsigned(A4_NONE) : t.rd, t.rn,
                                    source_reg(t.rm, 4), true, "(cpu->cpsr & C) != 0");
                }
                if (t.op == T4_BRANCH || t.op == T4_BL_HIGH)
                    body = fmt("    cpu->r[%u] = pc + 0x%xu;\n", t.op == T4_BRANCH ? 15u : 14u, 4u + t.imm);
                if (t.op == T4_BL_LOW)
                    body = fmt("    cpu->r[15] = (cpu->r[14] + 0x%xu) & ~1u;\n", unsigned(t.imm)) +
                           "    cpu->r[14] = (pc + 2) | 1u;\n";
            }
            if (!result.empty()) body = "    return " + result + ";\n";
            else if (body.empty()) body = fmt("    return gp32_%s(cpu, 0x%xu, pc);\n", kMode[mode], opcode);
            else body += "    return ARM920T_INSTRUCTION;\n";
            std::string guard;
            if (condition != 14) guard = fmt("    if (!armv4t_pass(%u, cpu->cpsr)) return ARM920T_INSTRUCTION;\n", condition);
            out += fmt("static Arm920tStep %s_%x(Arm920t *cpu, uint32_t pc)\n{\n", kMode[mode], opcode) + guard +
                   body + "}\n";
        }
    }
    for (const auto& [key, addresses] : pages) {
        const int mode = key.second;
        const unsigned width = kWidth[mode];
        const char* thumb = mode == THUMB ? "true" : "false";
        const uint32_t start = key.first * PAGE;
        out += fmt("\nArm920tStep page_%s_%08x(Arm920t *cpu, Arm920tAot *run)\n{\nentry:\n    switch (cpu->r[15]) {\n",
                   kMode[mode], start);
        const std::map<uint32_t, unsigned> grouped = mode == ARM ? runs(code[ARM], addresses, entries) : std::map<uint32_t, unsigned>();
        bool in_group = false;
        uint32_t first = 0;
        unsigned length = 0;
        for (size_t index = 0; index < addresses.size(); index++) {
            const uint32_t address = addresses[index];
            const uint32_t opcode = code[mode].at(address);
            const char* stop = leaves(mode, opcode) ? "true" : "false";
            const auto run = grouped.find(address);
            if (run != grouped.end()) {
                in_group = true;
                first = address;
                length = run->second;
                std::string expected;
                for (unsigned i = 0; i < length; i++) expected += (i ? ", " : "") + fmt("0x%xu", code[ARM].at(first + 4 * i));
                out += fmt("    case 0x%08xu:\n    {\n        const void *code_ = run_ready(cpu, run, 0x%08xu, %u);\n", first, first, length);
                out += "        static const uint32_t expected_[] = {" + expected + "};\n";
                out += "        if (__builtin_expect(code_ && !memcmp(code_, expected_, sizeof expected_), 1)) {\n";
                for (unsigned i = 0; i < length; i++) {
                    const uint32_t word = code[ARM].at(first + 4 * i);
                    out += fmt("            cpu->r[15] = 0x%08xu;\n            arm_%x(cpu, 0x%08xu);\n", first + 4 * i + 4, word, first + 4 * i);
                }
                out += fmt("            run->left -= %u;\n            *run->steps += %u;\n            *run->budget -= %u * run->cost;\n"
                           "            *run->pending += %u * run->cost;\n            goto after_%08x;\n        }\n    }\n",
                           length, length, length, length, first);
            }
            const bool in_run = in_group && address < first + 4 * length;
            std::string step;
            if (!in_run)
                step = fmt("STEP(0x%08xu, 0x%xu, %u, %s, %s_%x(cpu, 0x%08xu), %s)", address, opcode, width, thumb, kMode[mode], opcode, address, stop);
            else
                step = fmt("COLD(0x%08xu, 0x%xu, %u, %s_%x, %s)", address, opcode, width, kMode[mode], opcode, stop);
            // the first instruction of a run follows the case label of the run
            if (!(in_group && address == first)) out += fmt("    case 0x%08xu:\n", address);
            out += "        " + step + ";\n";
            if (in_run && address == first + 4 * (length - 1)) {
                out += fmt("    after_%08x:;\n", first);
                in_group = false;
            }
            if (index + 1 >= addresses.size() || addresses[index + 1] != address + width) out += "        goto jumped;\n";
        }
        out += "    default:\n        return interpret(cpu, run);\n    }\njumped:\n";
        out += fmt("    if (cpu->r[15] - 0x%08xu < PAGE_BYTES && %s) goto entry;\n", start,
                   mode == ARM ? "!(cpu->cpsr & T)" : "(cpu->cpsr & T)");
        out += "    return AGAIN;\ndrained:\n    run->pc = cpu->r[15];\n    count_drained(cpu, run);\n    return step_drained(cpu);\n}\n";
    }
    return out;
}

} // namespace

bool gp32_recompile(const std::string& map_path, const std::string& image_path, const std::string& output,
                    Gp32AotStats& stats, std::string& error) {
    Program program;
    if (!load(map_path, image_path, program, error)) return false;
    const std::set<uint32_t> entries = branch_targets(program.code[ARM]);

    std::map<PageKey, std::vector<uint32_t>> pages;
    for (int mode = ARM; mode <= THUMB; mode++)
        for (const auto& [address, word] : program.code[mode]) { (void)word; pages[{address / PAGE, mode}].push_back(address); }
    std::vector<PageList> parts(1);
    size_t size = 0;
    for (auto& [key, addresses] : pages) {
        if (size >= PART) { parts.emplace_back(); size = 0; }
        std::sort(addresses.begin(), addresses.end());
        parts.back().push_back({key, addresses});
        size += addresses.size();
    }

    const fs::path path(output);
    const std::string stem = (path.parent_path() / path.stem()).string();
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(path.parent_path().empty() ? fs::path(".") : path.parent_path(), ec)) {
        const std::string name = e.path().filename().string(), prefix = path.stem().string() + ".part";
        if (name.size() == prefix.size() + 5 + 2 && name.compare(0, prefix.size(), prefix) == 0 &&
            name.compare(name.size() - 2, 2, ".c") == 0)
            fs::remove(e.path(), ec);
    }
    for (size_t index = 0; index < parts.size(); index++) {
        std::ofstream out(fmt("%s.part%03zu.c", stem.c_str(), index), std::ios::binary);
        if (!out) { error = "cannot write the parts of " + output; return false; }
        out << part_header(static_cast<unsigned>(index)) << generate_part(program.code, parts[index], entries);
    }

    std::ofstream out(output, std::ios::binary);
    if (!out) { error = "cannot write " + output; return false; }
    out << kHEADER << map_macros(program) << kMISSES;
    std::set<uint32_t> regions;
    for (const auto& [key, addresses] : pages) {
        (void)addresses;
        out << fmt("Arm920tStep page_%s_%08x(Arm920t *cpu, Arm920tAot *run);\n", kMode[key.second], key.first * PAGE);
        regions.insert(key.first);
    }
    out << "static Page find(uint32_t pc, bool is_thumb)\n{\n    switch (pc / PAGE_BYTES) {\n";
    for (uint32_t page : regions) {
        const std::string arm = pages.count({page, ARM}) ? fmt("page_arm_%08x", page * PAGE) : "0";
        const std::string thumb = pages.count({page, THUMB}) ? fmt("page_thumb_%08x", page * PAGE) : "0";
        out << fmt("    case 0x%xu: return is_thumb ? ", page) << thumb << " : " << arm << ";\n";
    }
    out << "    default: return 0;\n    }\n}\n\n"
           "Arm920tStep arm920t_aot_run(Arm920t *cpu, Arm920tAot *run)\n{\n    for (;;) {\n"
           "        Page page = find(cpu->r[15], (cpu->cpsr & T) != 0);\n        Arm920tStep result;\n"
           "        if (!page) {\n"
           "            run->pc = cpu->r[15];\n            ++*run->interpreted;\n"
           "            m0_gp32_missed(run->pc, (cpu->cpsr & T) != 0, MISS_UNCOVERED);\n"
           "            return arm920t_step(cpu);\n        }\n"
           "        result = page(cpu, run);\n        if (result != AGAIN) return result;\n    }\n}\n";
    stats.arm = static_cast<unsigned>(program.code[ARM].size());
    stats.thumb = static_cast<unsigned>(program.code[THUMB].size());
    stats.parts = static_cast<unsigned>(parts.size());
    return true;
}

} // namespace m0boy
