/**
 * @file gp32_aot.cpp
 * @brief GP32 static recompiler: page layout and dispatch for the shared ARMv4T emitter.
 */
#include "m0boy/gp32_aot.h"
#include "../cpu/armv4t/emitter.h"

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

using armv4t::fmt;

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

// ---- generation -------------------------------------------------------------------------------------------------
using PageKey = std::pair<uint32_t, int>;   // page number, mode: ordered as Python's (page, "arm"/"thumb")
using PageList = std::vector<std::pair<PageKey, std::vector<uint32_t>>>;

bool direct_target(int mode, uint32_t pc, uint32_t opcode, uint32_t& target) {
    if (mode == ARM) {
        const auto t = armv4t_arm(opcode);
        if (t.op != A4_B && t.op != A4_BL) return false;
        target = pc + 8 + t.imm;
    } else {
        const auto t = armv4t_thumb(static_cast<uint16_t>(opcode));
        if (t.op != T4_BRANCH) return false;
        target = pc + 4 + t.imm;
    }
    return true;
}

// Keep the page table for dynamic entries. Merge pages linked by branches or
// fallthrough into bounded regions, independently for each instruction set.
using Owners = std::map<PageKey, PageKey>;
Owners join_regions(std::map<PageKey, std::vector<uint32_t>>& pages, const Instructions code[2]) {
    Owners owner;
    std::map<PageKey, std::vector<PageKey>> members;
    for (const auto& [key, addresses] : pages) {
        owner[key] = key;
        members[key].push_back(key);
    }
    for (int mode = ARM; mode <= THUMB; ++mode) {
        for (const auto& [pc, word] : code[mode]) {
            uint32_t dest = pc + kWidth[mode];
            direct_target(mode, pc, word, dest);
            if (dest / PAGE == pc / PAGE || !code[mode].count(dest)) continue;
            const auto from = owner.at({pc / PAGE, mode}), to = owner.at({dest / PAGE, mode});
            if (from == to || pages.at(from).size() + pages.at(to).size() > 768) continue;
            auto& merged = pages.at(from);
            const auto& other = pages.at(to);
            merged.insert(merged.end(), other.begin(), other.end());
            for (auto key : members.at(to)) {
                owner[key] = from;
                members.at(from).push_back(key);
            }
            members.erase(to);
            pages.erase(to);
        }
    }
    return owner;
}

std::string map_macros(const Program& p) {
    std::string header;
    if (p.size) header = fmt("base %08x\\nimage %zu ", p.base, p.size) + p.digest + "\\n";
    return fmt("\n#define MAP_BASE 0x%08xu\n#define MAP_BYTES %zuu\n", p.base, p.size) + "#define MAP_HEADER \"" + header + "\"\n";
}

// Each recording contributes the same weight regardless of duration.
bool select_hot(const Gp32AotOptions& options, std::set<uint32_t>& hot, std::string& error) {
    std::map<uint32_t, double> weights;
    for (const auto& path : options.measurements) {
        std::ifstream input(path);
        if (!input) { error = "cannot read " + path; return false; }
        std::map<uint32_t, double> hits;
        double total = 0;
        std::string line;
        while (std::getline(input, line)) {
            std::istringstream row(line);
            uint32_t pc;
            uint64_t n;
            std::string extra;
            if (!(row >> std::hex >> pc >> std::dec >> n) || row >> extra) {
                error = "invalid execution count in " + path;
                return false;
            }
            hits[pc] += n;
            total += n;
        }
        if (total)
            for (auto [pc, n] : hits) weights[pc] += n / total;
    }
    std::vector<std::pair<double, uint32_t>> order;
    double total = 0;
    for (auto [pc, weight] : weights) {
        order.emplace_back(-weight, pc);
        total += weight;
    }
    std::sort(order.begin(), order.end());
    double left = total * options.share / 100;
    for (auto [negative, pc] : order) {
        if (left <= 0 && options.share < 100) break;
        hot.insert(pc);
        left += negative;
    }
    for (auto [pc, word] : hle_stubs()) hot.insert(pc);
    return true;
}

unsigned compact_loop(std::ostream& out, bool profile, bool dispatch) {
    out << "typedef Arm920tStep (*Shape)(Arm920t *, uint32_t, uint32_t);\n";
    unsigned shapes = 0;
    for (int mode = ARM; mode <= THUMB; ++mode) {
        std::vector<std::string> table;
        std::map<unsigned, unsigned> masks;
        for (unsigned i = 0; i < (mode == ARM ? 4096u : 1024u); ++i) {
            unsigned key = i << 6, mask = 0xffc0;
            if (mode == ARM) {
                key = ((i & 0xff0) << 16) | ((i & 15) << 4);
                unsigned group = i >> 9;
                mask = group >= 5 ? 0x0f000000 : 0x0ff00000;
                if (group == 0 || group == 3) {
                    const bool misc = group == 0 && (key & 0x01900000) == 0x01000000;
                    mask |= !(key & 16) && !misc ? 0x70 : 0xf0;
                }
                key &= mask;
            }
            auto name = fmt("%s_%x", kMode[mode], key);
            table.push_back(name);
            if (!masks.emplace(key, mask).second) continue;
            ++shapes;
            out << fmt("static Arm920tStep %s(Arm920t *cpu, uint32_t ins, uint32_t pc)\n"
                       "{\n    return gp32_%s(cpu, (ins & ~0x%xu) | 0x%xu, pc);\n}\n",
                       name.c_str(), kMode[mode], mask, key);
        }
        out << fmt("static const Shape %s_shapes[%zu] = {\n", kMode[mode], table.size());
        for (size_t i = 0; i < table.size(); ++i)
            out << (i % 6 ? " " : "\n    ") << table[i] << ",";
        out << "\n};\n";
    }
    if (profile) out << kPROFILE;
    std::string loop = kCOMPACT_LOOP;
    loop.replace(loop.find("@PROFILE@"), 9, profile ? "        count_page(at);\n" : "");
    loop.replace(loop.find("@DISPATCH@"), 10, dispatch ? R"(
        Page page = find(at, (cpu->cpsr & T) != 0);
        if (page) {
            result = page(cpu, run);
            if (result == AGAIN) continue;
            if (result != MISS) return result;
            result = ARM920T_INSTRUCTION;
            at = cpu->r[15];
        }
)" : "");
    out << loop;
    return shapes;
}

std::string part_header(unsigned index, bool count, bool selective) {
    std::string text;
    for (const char* name : PUBLIC) text += fmt("#define %s m0_part%u_%s\n", name, index, name);
    text += kHEADER;
    text += count ? "void m0_gp32_count(uint32_t);\n#define COUNT(at) m0_gp32_count(at)\n"
                  : "#define COUNT(at) ((void)0)\n";
    text += kPART_HEADER;
    if (selective) text += kCOLD;
    return text;
}

// Only hits with no externally visible fetch effects can keep state local.
// A miss resumes the ordinary step at that exact PC, including a final
// budget slot whose accounting belongs to the caller.
size_t local_run(std::string& out, const Instructions& code, int mode,
                 const std::vector<uint32_t>& addresses, size_t first,
                 const std::set<uint32_t>* hot) {
    const unsigned width = kWidth[mode];
    Armv4tArm ops[6];
    size_t n = 0;
    while (n < 6 && first + n < addresses.size()) {
        const auto pc = addresses[first + n];
        if (pc != addresses[first] + n * width || (hot && !hot->count(pc)) ||
            !armv4t::LocalAlu::decode(mode == THUMB, code.at(pc), ops[n])) break;
        ++n;
    }
    if (n < 2) return first;
    armv4t::LocalAlu local;
    out += "        {\n";
    for (size_t i = 0; i < n; ++i) {
        const auto pc = addresses[first + i];
        out += fmt("            if (!local_fetch(cpu, run, 0x%08xu, %u, 0x%xu)) {\n", pc, width, code.at(pc));
        if (i) out += local.spill(pc);
        out += fmt("                goto slow_%08x;\n            }\n", pc);
        out += local.emit(ops[i], pc);
    }
    const auto last = addresses[first + n - 1];
    out += local.spill(last + width);
    out += fmt("            goto after_%08x;\n        }\n", last);
    return first + n;
}

std::string generate_part(const Instructions code[2], const PageList& pages, bool compact, bool local_alu,
                          const std::set<uint32_t>* hot) {
    std::string out;
    // One function per distinct opcode, shared by all of its addresses.
    for (int mode = ARM; mode <= THUMB; mode++) {
        std::set<uint32_t> used;
        for (const auto& [key, addresses] : pages) {
            if (key.second != mode) continue;
            for (uint32_t address : addresses) used.insert(code[mode].at(address));
        }
        for (uint32_t opcode : used) {
            const auto body = armv4t::handler(mode == THUMB, opcode, "gp32_", "ARM920T_INSTRUCTION");
            out += fmt("static Arm920tStep %s_%x(Arm920t *cpu, uint32_t pc)\n{\n", kMode[mode], opcode) +
                   body + "}\n";
        }
    }
    for (const auto& [key, addresses] : pages) {
        const int mode = key.second;
        const unsigned width = kWidth[mode];
        const char* thumb = mode == THUMB ? "true" : "false";
        const uint32_t start = key.first * PAGE;
        out += fmt("\nArm920tStep region_%s_%08x(Arm920t *cpu, Arm920tAot *run)\n{\nentry:\n    switch (cpu->r[15]) {\n",
                   kMode[mode], start);
        // Direct edges stay inside the region. Dynamic entries still use the switch.
        std::map<uint32_t, uint32_t> edges;
        std::set<uint32_t> labels;
        for (uint32_t address : addresses) {
            uint32_t target;
            if (!direct_target(mode, address, code[mode].at(address), target)) continue;
            if (!std::binary_search(addresses.begin(), addresses.end(), target)) continue;
            edges.emplace(address, target);
            labels.insert(target);
        }
        size_t local_end = 0;
        for (size_t index = 0; index < addresses.size(); index++) {
            const uint32_t address = addresses[index];
            const uint32_t opcode = code[mode].at(address);
            const char* stop = leaves(mode, opcode) ? "true" : "false";
            out += fmt("    case 0x%08xu:\n", address);
            if (labels.count(address)) out += fmt("    at_%08x:\n", address);
            if (local_alu && index >= local_end)
                local_end = local_run(out, code[mode], mode, addresses, index, hot);
            if (index < local_end) out += fmt("    slow_%08x:\n", address);
            const auto edge = edges.find(address);
            const auto target = edge == edges.end() ? "jumped" : fmt("at_%08x", edge->second);
            if (hot && !hot->count(address))
                out += fmt("        COLD(0x%08xu, 0x%xu, %u, %s_%x, %s, %s);\n",
                           address, opcode, width, kMode[mode], opcode, stop, target.c_str());
            else
                out += fmt("        STEP(0x%08xu, 0x%xu, %u, %s, %s_%x(cpu, 0x%08xu), %s, %s);\n",
                       address, opcode, width, thumb, kMode[mode], opcode, address, stop, target.c_str());
            if (index + 1 == local_end) out += fmt("    after_%08x: ;\n", address);
            if (index + 1 >= addresses.size() || addresses[index + 1] != address + width) out += "        goto jumped;\n";
        }
        out += compact ? "    default: return MISS;\n" : "    default: return interpret(cpu, run);\n";
        out += "    }\njumped:\n";
        out += fmt("    if (cpu->r[15] - 0x%08xu < PAGE_BYTES && %s) goto entry;\n", start,
                   mode == ARM ? "!(cpu->cpsr & T)" : "(cpu->cpsr & T)");
        out += "    return AGAIN;\ndrained:\n    run->pc = cpu->r[15];\n    count_drained(cpu, run);\n    return step_drained(cpu);\n}\n";
    }
    return out;
}

} // namespace

bool gp32_recompile(const std::string& map_path, const std::string& image_path, const std::string& output,
                    Gp32AotStats& stats, std::string& error, const Gp32AotOptions& options) {
    Program program;
    stats = {};
    if ((!options.compact || !map_path.empty()) && !load(map_path, image_path, program, error)) return false;
    std::set<uint32_t> hot;
    const bool selective = options.count || !options.measurements.empty();
    if (!options.measurements.empty() && !select_hot(options, hot, error)) return false;
    if (!options.pages.empty()) {
        std::ifstream input(options.pages);
        if (!input) { error = "cannot read " + options.pages; return false; }
        std::set<uint32_t> selected;
        std::string line;
        while (selected.size() < options.page_count && std::getline(input, line)) {
            if (line.find_first_not_of(" \t\r") == std::string::npos) continue;
            std::istringstream row(line);
            uint32_t address;
            if (!(row >> std::hex >> address) || address % PAGE) {
                error = "invalid page in " + options.pages;
                return false;
            }
            selected.insert(address / PAGE);
        }
        for (auto& code : program.code)
            for (auto it = code.begin(); it != code.end(); )
                if (!selected.count(it->first / PAGE)) it = code.erase(it);
                else ++it;
    }

    std::map<PageKey, std::vector<uint32_t>> pages;
    for (int mode = ARM; mode <= THUMB; mode++)
        for (const auto& [address, word] : program.code[mode]) { (void)word; pages[{address / PAGE, mode}].push_back(address); }
    const auto owner = join_regions(pages, program.code);
    std::vector<PageList> parts(1);
    size_t size = 0;
    for (auto& [key, addresses] : pages) {
        if (size >= PART) { parts.emplace_back(); size = 0; }
        std::sort(addresses.begin(), addresses.end());
        parts.back().push_back({key, addresses});
        size += addresses.size();
    }

    if (pages.empty()) parts.clear();
    const fs::path path(output);
    const std::string stem = (path.parent_path() / path.stem()).string();
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(path.parent_path().empty() ? fs::path(".") : path.parent_path(), ec)) {
        const std::string name = e.path().filename().string(), prefix = path.stem().string() + ".part";
        if (name.size() == prefix.size() + 5 && name.compare(0, prefix.size(), prefix) == 0 &&
            name.find_first_not_of("0123456789", prefix.size()) == prefix.size() + 3 &&
            name.compare(name.size() - 2, 2, ".c") == 0)
            fs::remove(e.path(), ec);
    }
    for (size_t index = 0; index < parts.size(); index++) {
        std::ofstream out(fmt("%s.part%03zu.c", stem.c_str(), index), std::ios::binary);
        if (!out) { error = "cannot write the parts of " + output; return false; }
        out << part_header(static_cast<unsigned>(index), options.count, selective)
            << generate_part(program.code, parts[index], options.compact, options.local_alu, selective ? &hot : nullptr);
        out.close();
        if (!out) { error = "cannot finish the parts of " + output; return false; }
    }

    std::ofstream out(output, std::ios::binary);
    if (!out) { error = "cannot write " + output; return false; }
    out << kHEADER << map_macros(program) << kMISSES;
    if (options.count) out << kCOUNTS;
    std::set<uint32_t> regions;
    for (const auto& [key, addresses] : pages) {
        (void)addresses;
        out << fmt("Arm920tStep region_%s_%08x(Arm920t *cpu, Arm920tAot *run);\n", kMode[key.second], key.first * PAGE);
    }
    for (const auto& item : owner) regions.insert(item.first.first);
    auto function = [&](uint32_t page, int mode) -> std::string {
        auto it = owner.find({page, mode});
        return it == owner.end() ? "0" : fmt("region_%s_%08x", kMode[mode], it->second.first * PAGE);
    };
    if (!regions.empty()) out << "static Page find(uint32_t pc, bool is_thumb)\n{\n    switch (pc / PAGE_BYTES) {\n";
    for (uint32_t page : regions) {
        const auto arm = function(page, ARM), thumb = function(page, THUMB);
        out << fmt("    case 0x%xu: return is_thumb ? ", page) << thumb << " : " << arm << ";\n";
    }
    if (!regions.empty()) out << "    default: return 0;\n    }\n}\n\n";
    stats.pages = static_cast<unsigned>(regions.size());
    if (options.compact)
        stats.shapes = compact_loop(out, options.profile, !regions.empty());
    else out << "Arm920tStep arm920t_aot_run(Arm920t *cpu, Arm920tAot *run)\n{\n    for (;;) {\n"
           "        Page page = find(cpu->r[15], (cpu->cpsr & T) != 0);\n        Arm920tStep result;\n"
           "        if (!page) {\n"
           "            run->pc = cpu->r[15];\n            ++*run->interpreted;\n"
           "            m0_gp32_missed(run->pc, (cpu->cpsr & T) != 0, MISS_UNCOVERED);\n"
           "            return arm920t_step(cpu);\n        }\n"
           "        result = page(cpu, run);\n        if (result != AGAIN) return result;\n    }\n}\n";
    out.close();
    if (!out) { error = "cannot finish " + output; return false; }
    stats.arm = static_cast<unsigned>(program.code[ARM].size());
    stats.thumb = static_cast<unsigned>(program.code[THUMB].size());
    stats.parts = static_cast<unsigned>(parts.size());
    return true;
}

} // namespace m0boy
