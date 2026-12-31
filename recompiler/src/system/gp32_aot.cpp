/**
 * @file gp32_aot.cpp
 * @brief GP32 static recompiler: page layout and dispatch for the shared ARMv4T emitter.
 */
#include "m0boy/gp32_aot.h"
#include "../cpu/armv4t/patterns.h"
#include "../cpu/armv4t/regions.h"
#include "../cpu/armv4t/functions.h"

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

const char* const PUBLIC[] = {"arm920t_set_status", "arm920t_reset", "arm920t_data_byte", "arm920t_step"};

using namespace armv4t;

struct Program {
    Instructions code[2];
    std::set<uint32_t> executed;   // the exploration ran them
    std::vector<uint8_t> image;
    uint32_t base = 0x0C000000;
    size_t size = 0;
    std::string digest;
};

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
    const std::string digest = sha1_hex(image);
    program.image = image;
    armv4t::CodeMap map;
    if (!map.read(map_path, error)) return false;
    if (map.has_image && (map.image_size != image.size() || map.digest != digest)) {
        error = image_path + " is not the image described by " + map_path;
        return false;
    }
    const uint32_t base = map.base, bios_a = map.bios_a, bios_b = map.bios_b;
    const bool have_bios = map.has_bios;
    program.base = base;
    program.size = image.size();
    program.digest = digest;
    for (const auto& s : map.sections) {
        const int mode = s.mode;
        const uint64_t width = kWidth[mode];
        const uint64_t first = (s.offset + width - 1) & ~(width - 1);
        for (uint64_t at = first; at + width <= s.offset + s.length; at += width) {
            const uint64_t address = have_bios && at >= bios_a ? uint64_t(bios_b) + at - bios_a : uint64_t(base) + at;
            uint32_t word = 0;
            for (uint64_t i = 0; i < width && at + i < image.size(); i++) word |= uint32_t(image[at + i]) << (8 * i);
            program.code[mode][static_cast<uint32_t>(address)] = word;
            if (s.executed) program.executed.insert(static_cast<uint32_t>(address));
        }
    }
    for (const auto& [address, word] : hle_stubs()) {
        program.code[ARM].emplace(address, word);
        program.executed.insert(address);
    }
    return true;
}

// ---- classification of instructions -----------------------------------------------------------------------------
bool leaves(int mode, uint32_t opcode) {
    return mode == ARM ? (opcode & 0x0F000000) == 0x0F000000 : (opcode & 0xFF00) == 0xDF00;
}

// Whether the next instruction still fetches under the same permissions: a
// status write may change the mode without changing the register bank.
bool keeps_mode(int mode, uint32_t opcode) {
    if (mode == THUMB) return true;
    const auto t = armv4t_arm(opcode);
    if (t.op <= A4_MVN) return t.rd != 15 && !t.user;
    if (t.op == A4_LDM || t.op == A4_STM) return !t.user;
    return t.op == A4_B || t.op == A4_BL || (t.op >= A4_MUL && t.op <= A4_LDRSH && t.rd != 15);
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

std::string port_tokens(std::string text, bool port) {
    auto replace_all = [&](const char* token, const char* with) {
        const size_t length = strlen(token);
        for (size_t at; (at = text.find(token)) != std::string::npos;)
            text.replace(at, length, with);
    };
    if (port) {
        replace_all("@READY_BUDGET_TEST@", "");
        replace_all("@READY_BUDGET_DEBIT@", "");
        replace_all("@EXEC_BUDGET_STOP@", "");
        replace_all("@EXEC_WAIT_STOP@", " || run->wait_span");
        replace_all("@EXEC_BUDGET_DEBIT@", "");
        replace_all("@EXEC_LEFT@", "(run->left <= 1 && !stream_step(cpu, run))");
        replace_all("@EXEC_ADVANCE@", "if (run->left > 1) { --run->left; }");
        replace_all("@EXEC_PORT_VALVE@",
            "    if (__builtin_expect(!run->stream_mode && ++run->port_spins >= 4096u, 0)) { \\\n"
            "        run->port_spins = 0; \\\n"
            "        run->pc = (at); \\\n"
            "        run->wait_span = 16384u * run->cost; \\\n"
            "        return ARM920T_INSTRUCTION; \\\n"
            "    } \\\n");
        replace_all("@COMPACT_BUDGET_STOP@", "");
        replace_all("@COMPACT_WAIT_STOP@", " || run->wait_span");
        replace_all("@COMPACT_BUDGET_DEBIT@", "");
        replace_all("@COMPACT_LEFT@", "(run->left <= 1 && !stream_step(cpu, run))");
        replace_all("@COMPACT_ADVANCE@", "if (run->left > 1) { --run->left; }");
        replace_all("@COMPACT_PORT_VALVE@",
            "        if (__builtin_expect(!run->stream_mode && ++run->port_spins >= 4096u, 0)) {\n"
            "            run->port_spins = 0;\n"
            "            run->pc = at;\n"
            "            run->wait_span = 16384u * run->cost;\n"
            "            return result;\n"
            "        }\n");
    } else {
        replace_all("@READY_BUDGET_TEST@", " || *run->budget < count * run->cost");
        replace_all("@READY_BUDGET_DEBIT@", "    *run->budget -= count * run->cost;\n");
        replace_all("@EXEC_BUDGET_STOP@", " || run->cost > *run->budget");
        replace_all("@EXEC_WAIT_STOP@", "");
        replace_all("@EXEC_BUDGET_DEBIT@", "    *run->budget -= run->cost; \\\n");
        replace_all("@EXEC_PORT_VALVE@", "");
        replace_all("@EXEC_LEFT@", "run->left <= 1");
        replace_all("@EXEC_ADVANCE@", "--run->left;");
        replace_all("@COMPACT_BUDGET_STOP@", " || run->cost > *run->budget");
        replace_all("@COMPACT_WAIT_STOP@", "");
        replace_all("@COMPACT_BUDGET_DEBIT@", "        *run->budget -= run->cost;\n");
        replace_all("@COMPACT_PORT_VALVE@", "");
        replace_all("@COMPACT_LEFT@", "run->left <= 1");
        replace_all("@COMPACT_ADVANCE@", "--run->left;");
    }
    return text;
}

unsigned compact_loop(std::ostream& out, bool profile, bool dispatch, bool port) {
    out << "typedef Arm920tStep (*Shape)(Arm920t *, uint32_t, uint32_t);\n";
    unsigned shapes = 0;
    for (int mode = ARM; mode <= THUMB; ++mode) {
        std::vector<std::string> table;
        std::map<unsigned, unsigned> masks;
        for (unsigned i = 0; i < (mode == ARM ? 4096u : 1024u); ++i) {
            unsigned key = i << 6, mask = 0xffc0;
            const char* leaf = "";
            bool folded = true;
            if (mode == ARM) {
                key = ((i & 0xff0) << 16) | ((i & 15) << 4);
                unsigned group = i >> 9;
                mask = group >= 5 ? 0x0f000000 : 0x0ff00000;
                if (group == 0 || group == 3) {
                    const bool misc = group == 0 && (key & 0x01900000) == 0x01000000;
                    mask |= !(key & 16) && !misc ? 0x70 : 0xf0;
                }
                key &= mask;
                // The class of the instruction, when these bits alone decide it.
                const bool compare = (key & 0x01900000) == 0x01000000;
                const bool extra = group == 0 && (key & 0x90) == 0x90;
                const bool half = extra && (key & 0x00400000) && ((key & 0x60) == 0x20 || ((key & 0x60) && (key & 0x00100000)));
                if (group < 2 && !compare && !extra) leaf = "_data";
                if (group == 2 || group == 4 || (group == 3 && !(key & 16)) || half) leaf = "_memory";
                // Status registers, coprocessors, SWI and undefined words are
                // rare: they share the general core.
                folded = *leaf || extra || group == 5 || (key & 0x0ff000f0) == 0x01200010;
            }
            auto name = fmt("%s_%x", kMode[mode], key);
            table.push_back(name);
            if (!masks.emplace(key, mask).second) continue;
            ++shapes;
            out << fmt("%sstatic Arm920tStep %s(Arm920t *cpu, uint32_t ins, uint32_t pc)\n"
                       "{\n    return gp32_%s%s(cpu, (ins & ~0x%xu) | 0x%xu, pc);\n}\n",
                       folded ? "FOLDED " : "", name.c_str(), kMode[mode], leaf, mask, key);
        }
        out << fmt("static const Shape %s_shapes[%zu] = {\n", kMode[mode], table.size());
        for (size_t i = 0; i < table.size(); ++i)
            out << (i % 6 ? " " : "\n    ") << table[i] << ",";
        out << "\n};\n";
    }
    if (profile) out << kPROFILE;
    std::string loop = port_tokens(kCOMPACT_LOOP, port);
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

std::string part_header(unsigned index, bool count, bool selective, bool port) {
    std::string text;
    for (const char* name : PUBLIC) text += fmt("#define %s m0_part%u_%s\n", name, index, name);
    text += kHEADER;
    text += count ? "void m0_gp32_count(uint32_t);\n#define COUNT(at) m0_gp32_count(at)\n"
                  : "#define COUNT(at) ((void)0)\n";
    text += port_tokens(kPART_HEADER, port);
    if (selective) text += kCOLD;
    return text;
}

// How many instructions from `first` only touch registers, in one line of the
// instruction cache. A direct branch may end the run.
size_t local_length(const Instructions& code, int mode, const std::vector<uint32_t>& addresses,
                    size_t first, const std::set<uint32_t>* hot) {
    const unsigned width = kWidth[mode];
    Armv4tArm op;
    size_t n = 0;
    for (; first + n < addresses.size(); ++n) {
        const auto pc = addresses[first + n];
        if (pc != addresses[first] + n * width || pc / 32 != addresses[first] / 32 || (hot && !hot->count(pc))) break;
        uint32_t target;
        if (direct_target(mode, pc, code.at(pc), target) && !(mode == ARM && armv4t_arm(code.at(pc)).op == A4_BL))
            return n + 1;
        if (!armv4t::LocalAlu::decode(mode == THUMB, code.at(pc), op)) break;
    }
    return n;
}

// The run from `first`, already fetched, with its registers in local
// variables. The machine cannot tell it from the separate steps, which remain
// for the cases run_ready() refuses.
std::string local_run(const Instructions& code, int mode, const std::vector<uint32_t>& addresses,
                      size_t first, size_t n, const std::map<uint32_t, std::string>& targets, bool port) {
    const unsigned width = kWidth[mode];
    const auto start = addresses[first], last = addresses[first + n - 1];
    std::string words;
    for (size_t i = 0; i < n; ++i) words += fmt("%s0x%xu", i ? ", " : "", code.at(addresses[first + i]));
    auto out = fmt("        if (run_ready(cpu, run, &near, 0x%08xu, (const uint%u_t[]){", start, width * 8) + words +
               fmt("}, %zu, %zu)) {\n", n * width, n);
    // A register-only back edge cannot change the line or raise an IRQ.
    // Re-enter the arithmetic directly until the scheduler needs control.
    uint32_t back;
    const bool loop = direct_target(mode, last, code.at(last), back) && back == start;
    if (loop && port) out += fmt("        repeat_%08x: ;\n", start);
    else if (loop) out += fmt(R"(#ifdef M0_ARM_PORT_CLOCK
            // run_ready charged the first lap. No memory or IRQ observation
            // is possible before the next scheduler boundary.
            const uint64_t lap_cost = (uint64_t)run->cost * %zu;
            uint64_t limit = (run->left - 1) / %zu;
            if (lap_cost && limit > *run->budget / lap_cost)
                limit = *run->budget / lap_cost;
            uint64_t extra = 0;
#endif
        repeat_%08x: ;
)", n, n, start);
    armv4t::LocalAlu local;
    for (size_t i = 0; i < n; ++i) {
        const auto pc = addresses[first + i];
        uint32_t target;
        if (direct_target(mode, pc, code.at(pc), target)) {
            const unsigned cond = mode == ARM ? armv4t_arm(code.at(pc)).cond
                                              : armv4t_thumb(static_cast<uint16_t>(code.at(pc))).cond;
            const auto label = targets.find(pc);
            out += fmt("            const bool taken = armv4t_pass(%u, %s);\n", cond, local.status().c_str());
            out += local.spill(last + width);
            if (loop && port) {
                out += fmt(R"(            if (taken && run->left > %zu) {
                run->left -= %zu;
                cpu->r[15] = 0x%08xu;
                if (++run->port_spins >= 4096u) {
                    run->port_spins = 0;
                    run->pc = 0x%08xu;
                    run->wait_span = 4096u * %zuu * run->cost;
                    return ARM920T_INSTRUCTION;
                }
                goto repeat_%08x;
            }
)", n, n, start, start, n, start);
            } else if (loop) {
                out += fmt(R"(#ifdef M0_ARM_PORT_CLOCK
            if (taken && extra < limit) {
                ++extra;
                goto repeat_%08x;
            }
            run->left -= extra * %zu;
            *run->budget -= (unsigned)(extra * lap_cost);
#else
            if (taken && run->left > %zu && (uint64_t)run->cost * %zu <= *run->budget) {
                run->left -= %zu;
                *run->budget -= run->cost * %zu;
                goto repeat_%08x;
            }
#endif
)", start, n, n, n, n, n, start);
            }
            out += fmt("            if (taken) {\n                cpu->r[15] = 0x%08xu;\n                goto %s;\n            }\n",
                       target, label == targets.end() ? "jumped" : label->second.c_str());
            return out + fmt("            goto after_%08x;\n        }\n", last);
        }
        Armv4tArm op;
        armv4t::LocalAlu::decode(mode == THUMB, code.at(pc), op);
        out += local.emit(op, pc);
    }
    return out + local.spill(last + width) + fmt("            goto after_%08x;\n        }\n", last);
}

// A pair of guarded loads, e.g. a software timeout followed by an LCD
// counter. Only skip whole laps whose two branches have proven outcomes.
std::string paired_poll(const Instructions& code, uint32_t pc, bool port) {
    uint32_t words[6], target;
    std::string check;
    LocalAlu local;
    PollInputs inputs;
    std::string body;
    for (unsigned i = 0; i < 6; ++i) {
        const auto at = pc + i * 4;
        if (!code.count(at)) return {};
        const auto word = words[i] = code.at(at);
        auto op = armv4t_arm(word);
        if (i % 3 == 0) {
            if ((word & 0xfff00fff) != 0xe5900000 || op.rd >= 15 || op.rn >= 15) return {};
            inputs.load(at, op.rn, op.rd, 4);
            local.regs[op.rd] = i ? "second" : "first";
        } else if (i % 3 == 1) {
            if (op.op != A4_CMP || !op.flags || op.rd != A4_NONE) return {};
            inputs.observe(at, op);
            body += local.emit(op, at);
        } else {
            if (op.op != A4_B || op.cond >= 14 || !direct_target(ARM, at, word, target) ||
                (i == 5 && target != pc)) return {};
            inputs.branch(at, target);
            body += fmt("            bool pass%u = armv4t_pass(%u, %s);\n",
                        i, unsigned(op.cond), local.status().c_str());
        }
    }
    if (!inputs.invariant()) return {};
    for (unsigned i = 0; i < 6;) {
        const unsigned offset = (pc + 4 * i) & 31;
        std::string data = fmt("0x%xu", words[i++]);
        unsigned bytes = 4;
        while (i < 6 && offset + bytes < 32) {
            data += fmt(",0x%xu", words[i++]);
            bytes += 4;
        }
        check += fmt(" && !memcmp(%s + %u, (const uint32_t[]){%s}, %u)",
                     check.empty() ? "near.bytes" : "next_line", offset, data.c_str(), bytes);
    }
    std::string out = "        {\n";
    if ((pc & 31) + 24 > 32)
        out += fmt("        const uint8_t *next_line = near_line(cpu, 0x%xu);\n", pc+20);
    else out += "        const uint8_t *next_line = near.bytes;\n";
    out += "        if (near.bytes && near.effects == cpu->effects && next_line" + check + ") {\n";
    out += fmt(R"(            uint32_t first = 0, second = 0;
            unsigned span = poll_clocks(cpu, run, cpu->r[%u], &first);
            unsigned other = poll_clocks(cpu, run, cpu->r[%u], &second);
            if (span > other) span = other;
)", unsigned(armv4t_arm(words[0]).rn), unsigned(armv4t_arm(words[3]).rn));
    if (port) {
        return out + body + fmt(R"(            if (span && !pass2 && pass5 && run->left > 6) {
)") + local.spill(pc) + fmt(R"(                run->left -= 5;
                cpu->r[15] = 0x%08xu;
                run->wait_span = span;
                run->pc = 0x%08xu;
                return ARM920T_INSTRUCTION;
            }
        }
        }
)", pc, pc + 20);
    }
    return out + body + R"(            if (span && !pass2 && pass5) {
                uint64_t clocks = span < *run->budget ? span : *run->budget;
#ifdef M0_ARM_EVENT_WAIT
                uint64_t laps = clocks >= 6ull * run->cost;
#else
                uint64_t laps = clocks / (6ull * run->cost);
#endif
                if (laps > (run->left - 1) / 6) laps = (run->left - 1) / 6;
                if (laps) {
)" + local.spill(pc) + R"(                    run->left -= laps * 6;
#ifdef M0_ARM_EVENT_WAIT
                    // Resume at the same loop boundary as the timed path.
                    *run->budget -= (unsigned)(clocks - clocks % (6ull * run->cost));
#else
                    *run->budget -= (unsigned)(laps * 6 * run->cost);
#endif
                }
            }
        }
        }
)";
}

// Lower LDR [Rn], register operations and a back edge to a native loop.
// A write to the base would invalidate the invariant port address.
std::string poll_loop(WaitReport& waits, const Instructions& code, const std::vector<uint32_t>& addresses,
                      size_t first, const std::set<uint32_t>* hot, bool port) {
    const auto pc = addresses[first], word = code.at(pc);
    if ((word & 0xfff00fff) != 0xe5900000) return {};
    const auto load = armv4t_arm(word);
    if (load.rd >= 15 || load.rn >= 15 || load.rd == load.rn) return {};
    LocalAlu local;
    local.regs[load.rd] = "sample";
    PollInputs inputs;
    inputs.load(pc, load.rn, load.rd, 4);
    std::string body;
    std::vector<uint32_t> words = {word};
    for (size_t i = first + 1; i < addresses.size(); ++i) {
        const auto at = addresses[i];
        // A loop may straddle one cache line boundary; both lines are checked.
        if (at != pc + 4 * (i - first) || (hot && !hot->count(at)) ||
            (pc & 31) + 4 * (i - first + 1) > 64) break;
        const auto opcode = code.at(at);
        words.push_back(opcode);
        uint32_t target;
        if (direct_target(ARM, at, opcode, target)) {
            const auto branch = armv4t_arm(opcode);
            if (branch.op != A4_B || branch.cond >= 14) break;
            unsigned n = unsigned(i - first + 1);
            // Flag wait written as a conditional exit, then an unconditional
            // back edge: the port waits while the exit is not taken.
            const bool exits = target != pc;
            if (exits) {
                uint32_t back;
                if (!port || !code.count(at + 4) || (hot && !hot->count(at + 4)) ||
                    (pc & 31) + 4 * (n + 1) > 64 ||
                    !direct_target(ARM, at + 4, code.at(at + 4), back) || back != pc ||
                    armv4t_arm(code.at(at + 4)).op != A4_B || armv4t_arm(code.at(at + 4)).cond != 14) break;
                words.push_back(code.at(at + 4));
                ++n;
            }
            std::string check;
            for (size_t w = 0; w < n;) {
                const unsigned offset = (pc + 4 * unsigned(w)) & 31;
                std::string data = fmt("0x%xu", words[w++]);
                unsigned bytes = 4;
                while (w < n && offset + bytes < 32) {
                    data += fmt(",0x%xu", words[w++]);
                    bytes += 4;
                }
                check += fmt(" && !memcmp(%s + %u, (const uint32_t[]){%s}, %u)",
                             check.empty() ? "near.bytes" : "next_line", offset, data.c_str(), bytes);
            }
            inputs.branch(at, target);
            if (exits) inputs.branch(at + 4, pc, false);
            const bool stable = inputs.invariant();
            if (exits && !stable) break;
            waits.sites[{ARM, exits ? at + 4 : at}] = stable ? "stable" : "iterated";
            std::string skip;
            if (stable)
                skip = fmt(R"(                // The last load may precede the edge by just one clock.
#ifdef M0_ARM_EVENT_WAIT
                unsigned window = span - 1 < *run->budget ? span - 1 : *run->budget;
                *run->budget -= window - (unsigned)(window %% cost);
#else
                uint64_t extra = (span - 1) / cost;
                if (extra > *run->budget / cost) extra = *run->budget / cost;
                if (extra > (run->left - 1) / %u) extra = (run->left - 1) / %u;
                run->left -= extra * %u;
                *run->budget -= (unsigned)(extra * cost);
#endif
                goto near_%08x;
)", n, n, n, pc);
            std::string out = "        {\n";
            if ((pc & 31) + 4 * n > 32)
                out += fmt("        const uint8_t *next_line = near_line(cpu, 0x%xu);\n", pc + 32);
            else out += "        const uint8_t *next_line = near.bytes;\n";
            out += "        if (near.bytes && near.effects == cpu->effects && next_line" + check + ") {\n";
            out += fmt(R"(            uint32_t sample;
            unsigned span = poll_clocks(cpu, run, cpu->r[%u], &sample);
)", unsigned(load.rn));
            if (port && !skip.empty()) {
                // True-port clock: an invariant poll is one explicit hardware
                // wait. No lap or cycle budget is charged here.
                out += fmt(R"(            if (span && run->left >= %u) {
)", n) + body + fmt("                bool repeat = %sarmv4t_pass(%u, %s);\n", exits ? "!" : "", unsigned(branch.cond), local.status().c_str()) +
                    fmt(R"(                if (repeat) {
)") + local.spill(at + 4) + fmt(R"(                    run->left -= %u;
                    cpu->r[15] = 0x%08xu;
                    run->wait_span = span;
                    run->pc = 0x%08xu;
                    return ARM920T_INSTRUCTION;
                }
            }
        }
        }
)", n - 1, pc, at);
                return out;
            }
            if (port) {
                // Iterated poll: execute the loop in C without fetching or
                // counting instructions; a valve yields to the next event.
                const uint32_t next = at + 4;
                out += fmt(R"(            if (span && run->left > %u) {
                unsigned port_laps = 0;
                for (;;) {
)", n) + body + fmt("                    bool repeat = armv4t_pass(%u, %s);\n", unsigned(branch.cond), local.status().c_str()) +
                    local.spill(next) + fmt(R"(                    run->left -= %u;
                    if (!repeat) { cpu->r[15] = 0x%08xu; goto jumped; }
                    if (run->left <= %u || ++port_laps >= 4096u) {
                        cpu->r[15] = 0x%08xu;
                        run->pc = 0x%08xu;
                        if (port_laps >= 4096u)
                            run->wait_span = 4096u * %uu * run->cost;
                        return ARM920T_INSTRUCTION;
                    }
                    if (!poll_clocks(cpu, run, cpu->r[%u], &sample)) {
                        cpu->r[15] = 0x%08xu;
                        goto jumped;
                    }
                    cpu->r[15] = 0x%08xu;
                }
            }
        }
        }
)", n, next, n, pc, at, n, unsigned(load.rn), pc, pc);
                return out;
            }
            if (!skip.empty()) {
                // A proven invariant back edge is one scheduler request. Only
                // whole loops up to the next event are skipped; the remainder
                // runs normally so events see the exact loop instruction.
                out += fmt(R"(#ifdef M0_GP32_NATIVE_WAIT
            if (span && run->left >= %u) {
)", n) + body + fmt("                bool repeat = armv4t_pass(%u, %s);\n", unsigned(branch.cond), local.status().c_str()) +
                    fmt(R"(                if (repeat && run->cost) {
                    uint64_t lap = (uint64_t)run->cost * %u;
                    uint64_t safe = ((uint64_t)*run->budget + 1) / lap;
                    uint64_t laps = span == UINT32_MAX ? safe : (span + lap - 1) / lap;
                    if (laps > safe) laps = safe;
                    if (laps) {
)", n) +
                    local.spill(at + 4) + fmt(R"(                        run->left -= %u;
                        cpu->r[15] = 0x%08xu;
                        uint64_t advance = laps * lap;
                        run->wait_span = advance > UINT32_MAX ? UINT32_MAX : (unsigned)advance;
                        run->pc = 0x%08xu;
                        return ARM920T_INSTRUCTION;
                    }
                }
            }
#else
)", n - 1, pc, at);
            }
            out += fmt("            uint64_t cost = (uint64_t)run->cost * %u;\n", n);
            if (skip.empty())
                out += fmt(R"(#ifdef M0_ARM_PORT_CLOCK
            // The final sample may be read just before the stable interval ends.
            uint64_t limit = span && run->left ? (run->left - 1) / %u : 0;
            if (cost && limit > *run->budget / cost) limit = *run->budget / cost;
            if (cost && limit && limit > 1 + (span - 1) / cost)
                limit = 1 + (span - 1) / cost;
            uint64_t laps = 0;
            while (laps < limit) {
#else
)", n);
            out += fmt("            while (span && run->left > %u && cost <= *run->budget) {\n", n);
            if (skip.empty()) out += "#endif\n";
            out += body + fmt("                bool repeat = armv4t_pass(%u, %s);\n", unsigned(branch.cond), local.status().c_str()) +
                   local.spill(at + 4);
            if (skip.empty())
                out += fmt(R"(#ifdef M0_ARM_PORT_CLOCK
                ++laps;
                if (repeat) cpu->r[15] = 0x%08xu;
                if (repeat && laps < limit) continue;
                run->left -= laps * %u;
                *run->budget -= (unsigned)(laps * cost);
                if (!repeat) goto jumped;
                if (laps * cost >= span) goto near_%08x;
#else
)", pc, n, pc);
            out += fmt(R"(                run->left -= %u;
                *run->budget -= (unsigned)cost;
                if (!repeat) goto jumped;
                cpu->r[15] = 0x%08xu;
                if (span <= cost) goto near_%08x;
                span -= (unsigned)cost;
)", n, pc, pc);
            return out + (skip.empty() ? "#endif\n" : skip) + "            }\n" + (skip.empty() ? "" : "#endif\n") + "        }\n        }\n";
        }
        Armv4tArm op;
        if (!LocalAlu::decode(false, opcode, op) || op.rd == load.rn) break;
        inputs.observe(at, op);
        body += local.emit(op, at);
    }
    return {};
}

struct FixedMemory {
    bool active = false;
    unsigned size = 0;
    int base_reg = -1, offset_reg = -1;
    uint32_t address = 0, base_value = 0, offset_value = 0;
};

bool gp32_image_word(const Program& p, uint32_t address, uint32_t& value) {
    if (address < p.base || address - p.base > p.image.size() || p.image.size() - (address - p.base) < 4)
        return false;
    const uint32_t offset = address - p.base;
    value = uint32_t(p.image[offset]) | uint32_t(p.image[offset + 1]) << 8 |
            uint32_t(p.image[offset + 2]) << 16 | uint32_t(p.image[offset + 3]) << 24;
    return true;
}

FixedMemory fixed_memory_gp32(int mode, uint32_t pc, uint32_t word, const Constants& c, const Program& p) {
    FixedMemory f;
    uint32_t base = 0, offset = 0;
    bool have_base = false, have_offset = false;
    if (mode == ARM) {
        const Armv4tArm t = armv4t_arm(word);
        const bool load = t.op == A4_LDR || t.op == A4_LDRB || t.op == A4_LDRH || t.op == A4_LDRSB || t.op == A4_LDRSH;
        const bool store = t.op == A4_STR || t.op == A4_STRB || t.op == A4_STRH;
        if ((!load && !store) || t.rd >= 15 || !t.pre || t.writeback || t.user) return f;
        f.size = (t.op == A4_LDR || t.op == A4_STR) ? 4 :
                 (t.op == A4_LDRH || t.op == A4_STRH || t.op == A4_LDRSH) ? 2 : 1;
        if (t.rn == 15) { base = pc + 8; have_base = true; }
        else if (c.get(t.rn, base)) { have_base = true; f.base_reg = t.rn; }
        if (have_base) {
            if (t.rm == A4_NONE) { offset = t.imm; have_offset = true; }
            else if (t.rs == A4_NONE && t.shift != A4_RRX) {
                uint32_t rm = 0;
                if (t.rm == 15) { rm = pc + 8; have_offset = true; }
                else if (c.get(t.rm, rm)) { have_offset = true; f.offset_reg = t.rm; }
                if (have_offset) offset = armv4t_shift(rm, t.shift, t.amount, 0).value;
            }
        }
        if (!have_base || !have_offset) return f;
        f.address = t.up ? base + offset : base - offset;
        f.base_value = base;
        f.offset_value = offset;
    } else {
        const Armv4tThumb t = armv4t_thumb((uint16_t)word);
        const bool load = t.op == T4_LDR || t.op == T4_LDRB || t.op == T4_LDRH || t.op == T4_LDRSB || t.op == T4_LDRSH;
        const bool store = t.op == T4_STR || t.op == T4_STRB || t.op == T4_STRH;
        if ((!load && !store) || t.rd >= 15) return f;
        f.size = (t.op == T4_LDR || t.op == T4_STR) ? 4 :
                 (t.op == T4_LDRH || t.op == T4_STRH || t.op == T4_LDRSH) ? 2 : 1;
        if (t.rn == 15) { base = (pc + 4) & ~3u; have_base = true; }
        else if (c.get(t.rn, base)) { have_base = true; f.base_reg = t.rn; }
        if (have_base) {
            if (t.rm == T4_NONE) { offset = (uint32_t)t.imm; have_offset = true; }
            else if (t.rm == 15) { offset = pc + 4; have_offset = true; }
            else if (c.get(t.rm, offset)) { have_offset = true; f.offset_reg = t.rm; }
        }
        if (!have_base || !have_offset) return f;
        f.address = base + offset;
        f.base_value = base;
        f.offset_value = offset;
    }
    if (f.address & (f.size - 1u)) return f;
    bool supported = (f.address >= 0x0c000000u && f.address - 0x0c000000u < 0x02000000u) ||
                     (f.address >= 0x14000000u && f.address <= 0x1fffffffu);
    if (!supported) return f;
    f.active = true;
    return f;
}

std::string fixed_expression(int mode, uint32_t pc, uint32_t word, const Constants& c,
                             const Program& p, const std::string& fallback) {
    const FixedMemory f = fixed_memory_gp32(mode, pc, word, c, p);
    if (!f.active) return {};
    std::string guard;
    if (f.base_reg >= 0)
        guard = fmt("cpu->r[%u] == 0x%xu", unsigned(f.base_reg), f.base_value);
    if (f.offset_reg >= 0) {
        if (!guard.empty()) guard += " && ";
        guard += fmt("cpu->r[%u] == 0x%xu", unsigned(f.offset_reg), f.offset_value);
    }
    const char* fn = mode == ARM ? "gp32_fixed_arm" : "gp32_fixed_thumb";
    const std::string call = fmt("%s(cpu, 0x%08xu, 0x%xu, 0x%08xu)", fn, f.address, word, pc);
    std::string inner = guard.empty() ? call : fmt("(%s) ? %s : %s", guard.c_str(), call.c_str(), fallback.c_str());
    const unsigned cond = mode == ARM ? armv4t_arm(word).cond : armv4t_thumb((uint16_t)word).cond;
    if (cond != 14)
        inner = fmt("(armv4t_pass(%u, cpu->cpsr) ? %s : ARM920T_INSTRUCTION)", cond, inner.c_str());
    return inner;
}

std::string gp32_function_definition(const ArmFunctionPlan& plan, int mode,
                                     const std::map<uint32_t, ArmFunctionPlan>& functions,
                                     const std::map<uint32_t, ArmFunctionPlan>& thumb_functions) {
    static constexpr int RETURN = 0, LEAVE = 1, CHANGED = 2, EXCEPTION = 3;
    const unsigned width = kWidth[mode];
    std::string out = fmt("int m0_gp32_func_%s_%08x(Arm920t *cpu, Arm920tAot *run)\n{\n", kMode[mode], plan.entry);
    std::string addresses, words;
    for (size_t i = 0; i < plan.addresses.size(); ++i) {
        addresses += fmt("%s0x%08xu", i ? ", " : "", plan.addresses[i]);
        words += fmt("%s0x%xu", i ? ", " : "", plan.words[i]);
    }
    const char* expected_t = mode == ARM ? "(cpu->cpsr & A4_T)" : "!(cpu->cpsr & A4_T)";
    out += fmt("    if (%s || !gp32_function_guard(cpu, (const uint32_t[]){%s}, "
               "(const uint32_t[]){%s}, %zu, %u)) return %d;\n",
               expected_t, addresses.c_str(), words.c_str(), plan.addresses.size(), width, CHANGED);
    out += "    uint32_t r[16];\n";
    for (unsigned i = 0; i < 15; ++i) out += fmt("    r[%u] = cpu->r[%u];\n", i, i);
    out += "    r[15] = 0;\n    uint32_t psr = cpu->cpsr;\n";
    ArmFunctionSink sink;
    sink.count_stmt = "--run->left;";
    sink.leave_cond = "run->wait_span || interrupted(cpu)";
    sink.access = [](const std::string& address, unsigned size, bool write, const std::string& value) {
        return fmt("gp32_local_access(cpu, %s, %u, %s, &%s)", address.c_str(), size,
                   write ? "true" : "false", value.c_str());
    };
    sink.trap = [](uint32_t pc) {
        return fmt("            armv4t_exception(cpu, A4_DATA_ABORT, 0x%08xu);\n"
                   "            return %d;\n", pc, EXCEPTION);
    };
    if (plan.unbounded) {
        sink.enter = [](uint32_t pc) {
            return fmt("    if (run->left <= 2) {\n") +
                   arm_function_store(fmt("0x%08xu", pc), "psr") +
                   fmt("        return %d;\n    }\n", LEAVE);
        };
    }
    sink.backedge = [](uint32_t pc, uint32_t target) {
        (void)pc;
        return fmt("        if (++run->port_spins >= 4096u) {\n"
                   "            run->port_spins = 0;\n"
                   "            run->wait_span = 16384u * run->cost;\n") +
               arm_function_store(fmt("0x%08xu", target), "psr") +
               fmt("            return %d;\n        }\n", LEAVE);
    };
    sink.leave_to = [](const std::string& lr_expr, const std::string& pc_expr) {
        return fmt("            r[14] = %s;\n", lr_expr.c_str()) +
               arm_function_store(pc_expr, "psr") + fmt("            return %d;\n", LEAVE);
    };
    sink.call = [&](uint32_t pc, uint32_t target, uint32_t return_pc, bool thumb_target) -> std::string {
        (void)pc;
        const auto& table = thumb_target ? thumb_functions : functions;
        const auto found = table.find(target);
        const uint32_t lr_value = thumb_target ? (return_pc | 1u) : return_pc;
        const char* want_t = thumb_target ? "((cpu->cpsr & 32u) != 0)" : "((cpu->cpsr & 32u) == 0)";
        const char* want_t_ok = thumb_target ? "(cpu->cpsr & A4_T)" : "!(cpu->cpsr & A4_T)";
        std::string code = "        {\n";
        code += fmt("            r[14] = 0x%08xu;\n", lr_value);
        code += arm_function_store(fmt("0x%08xu", target), "psr");
        if (found == table.end()) {
            code += fmt("            return %d;\n        }\n", LEAVE);
            return code;
        }
        const unsigned callee_max = found->second.max_steps;
        code += fmt("            if ((%s) && !interrupted(cpu) && %s) {\n", 
                    callee_max ? fmt("run->left > %uu", callee_max + 1u).c_str()
                               : "run->left > 2u", want_t);
        code += fmt("                int fr = m0_gp32_func_%s_%08x(cpu, run);\n",
                    kMode[thumb_target ? THUMB : ARM], target);
        code += fmt("                if (fr == %d && cpu->r[15] == 0x%08xu && %s) {\n", RETURN, return_pc, want_t_ok);
        code += arm_function_load();
        code += fmt("                } else if (fr == %d) {\n", CHANGED);
        code += fmt("                    r[14] = 0x%08xu;\n", lr_value);
        code += arm_function_store(fmt("0x%08xu", target), "psr");
        code += fmt("                    return %d;\n                } else {\n                    return fr;\n                }\n",
                    LEAVE);
        code += fmt("            } else {\n                return %d;\n            }\n        }\n", LEAVE);
        return code;
    };
    out += mode == ARM ? emit_arm_function_body(plan, sink) : emit_thumb_function_body(plan, sink);
    out += fmt("    return %d;\n}\n\n", CHANGED);
    return out;
}

std::string generate_part(WaitReport& waits, const Instructions code[2], const PageList& pages, bool compact,
                          const std::set<uint32_t>* hot, bool port, const Program& program,
                          const std::map<uint32_t, ArmFunctionPlan>& functions,
                          const std::map<uint32_t, ArmFunctionPlan>& thumb_functions) {
    std::string out;
    // One function per distinct opcode, shared by all of its addresses.
    for (int mode = ARM; mode <= THUMB; mode++) {
        std::set<uint32_t> used, seldom;
        for (const auto& [key, addresses] : pages) {
            if (key.second != mode) continue;
            for (uint32_t address : addresses) {
                used.insert(code[mode].at(address));
                if (hot && !hot->count(address)) seldom.insert(code[mode].at(address));
            }
        }
        for (uint32_t opcode : used) {
            const auto body = armv4t::handler(mode == THUMB, opcode, "gp32_", "ARM920T_INSTRUCTION");
            out += fmt("static Arm920tStep %s_%x(Arm920t *cpu, uint32_t pc)\n{\n", kMode[mode], opcode) +
                   body + "}\n";
            // Cold code takes an address: a function of its own leaves the
            // compiler free to fold the other one into the hot code.
            if (seldom.count(opcode))
                out += fmt("static NOINLINE Arm920tStep cold_%s_%x(Arm920t *cpu, uint32_t pc)\n{\n    return %s_%x(cpu, pc);\n}\n",
                           kMode[mode], opcode, kMode[mode], opcode);
        }
    }
    for (const auto& [key, addresses] : pages) {
        const int mode = key.second;
        const unsigned width = kWidth[mode];
        const char* thumb = mode == THUMB ? "true" : "false";
        const uint32_t start = key.first * PAGE;
        out += fmt("\nArm920tStep region_%s_%08x(Arm920t *cpu, Arm920tAot *run)\n{\n    Near near = {0, 0};\nentry:\n    near.bytes = 0;\n    switch (cpu->r[15]) {\n",
                   kMode[mode], start);
        // Direct edges stay inside the region. Dynamic entries still use the switch.
        const auto cold = [&](uint32_t address) { return hot && !hot->count(address); };
        // Falling through or branching inside one cache line keeps the line already looked up.
        std::map<uint32_t, std::string> targets;
        std::set<uint32_t> labels, near;
        for (size_t index = 1; index < addresses.size(); index++) {
            const uint32_t address = addresses[index], before = addresses[index - 1];
            if (address % 32 && before == address - width && !cold(before) && !cold(address) &&
                keeps_mode(mode, code[mode].at(before))) near.insert(address);
        }
        const std::set<uint32_t> follows = near;
        for (uint32_t address : addresses) {
            uint32_t target;
            if (!direct_target(mode, address, code[mode].at(address), target)) continue;
            if (!std::binary_search(addresses.begin(), addresses.end(), target)) continue;
            const bool same = target / 32 == address / 32 && !cold(address) && !cold(target);
            targets.emplace(address, fmt("%s_%08x", same ? "near" : "at", target));
            (same ? near : labels).insert(target);
        }
        // Small targets keep one copy of each instruction.
        const bool runs = !compact;
        size_t run_end = 0;
        std::set<uint32_t> after;
        Constants constants;
        for (size_t index = 0; index < addresses.size(); index++) {
            const uint32_t address = addresses[index];
            const uint32_t opcode = code[mode].at(address);
            if (index == 0) constants.clear();
            const char* stop = leaves(mode, opcode) ? "true" : "false";
            if (follows.count(address)) out += fmt("        goto near_%08x;\n", address);
            out += fmt("    case 0x%08xu:\n", address);
            if (labels.count(address)) out += fmt("    at_%08x:\n", address);
            if (near.count(address)) out += fmt("        near.bytes = 0;\n    near_%08x:\n", address);
            const auto found = targets.find(address);
            std::string target = found == targets.end() ? "jumped" : found->second;
            bool direct_call = false, thumb_call = false;
            uint32_t call_target = 0;
            if (port && mode == ARM) {
                const Armv4tArm bt = armv4t_arm(opcode);
                if (bt.op == A4_BL && bt.cond == 14) {
                    call_target = address + 8 + bt.imm;
                    if (functions.count(call_target)) {
                        direct_call = true;
                        target = "jumped";
                    }
                }
            } else if (port && mode == THUMB) {
                const Armv4tThumb low = armv4t_thumb(static_cast<uint16_t>(opcode));
                if (low.op == T4_BL_LOW && code[THUMB].count(address - 2)) {
                    const Armv4tThumb high = armv4t_thumb(static_cast<uint16_t>(code[THUMB].at(address - 2)));
                    if (high.op == T4_BL_HIGH) {
                        call_target = (address + 2 + uint32_t(high.imm) + uint32_t(low.imm)) & ~1u;
                        if (thumb_functions.count(call_target)) {
                            direct_call = true;
                            thumb_call = true;
                            target = "jumped";
                        }
                    }
                }
            }
            if (cold(address)) {
                out += fmt("        COLD(0x%08xu, 0x%xu, %u, cold_%s_%x, %s, %s);\n",
                           address, opcode, width, kMode[mode], opcode, stop, target.c_str());
            } else {
                // The fetch of the first instruction stands for the whole run.
                const size_t n = runs && index >= run_end ? local_length(code[mode], mode, addresses, index, hot) : 0;
                const char* fetch = near.count(address) ? "REFETCH" : "FETCH";
                auto poll = runs && mode == ARM && near.count(address)
                    ? poll_loop(waits, code[mode], addresses, index, hot, port) : std::string{};
                if (poll.empty() && runs && mode == ARM && near.count(address) &&
                    (opcode & 0xfff00fff) == 0xe5900000)
                {
                    poll = paired_poll(code[mode], address, port);
                    if (!poll.empty()) waits.sites[{ARM, address + 20}] = "paired";
                }
                if (!poll.empty()) {
                    out += fmt("        REFETCH(0x%08xu, 0x%xu, 4, false);\n", address, opcode) + poll;
                    out += fmt("        EXECUTE(0x%08xu, 4, arm_%x(cpu, 0x%08xu), false, jumped);\n",
                               address, opcode, address);
                } else if (n > 1) {
                    run_end = index + n;
                    after.insert(addresses[run_end - 1]);
                    out += fmt("        %s(0x%08xu, 0x%xu, %u, %s);\n", fetch, address, opcode, width, thumb);
                    out += local_run(code[mode], mode, addresses, index, n, targets, port);
                    out += fmt("        EXECUTE(0x%08xu, %u, %s_%x(cpu, 0x%08xu), %s, %s);\n",
                               address, width, kMode[mode], opcode, address, stop, target.c_str());
                } else {
                    const std::string fallback = fmt("%s_%x(cpu, 0x%08xu)", kMode[mode], opcode, address);
                    std::string handler;
                    if (direct_call && thumb_call) {
                        handler = fmt("gp32_call_func(m0_gp32_func_thumb_%08x, cpu, run, 0x%08xu, 0x%08xu, %u, true)",
                                      call_target, (address + 2) | 1u, call_target,
                                      thumb_functions.at(call_target).max_steps);
                    } else if (direct_call) {
                        handler = fmt("gp32_call_func(m0_gp32_func_arm_%08x, cpu, run, 0x%08xu, 0x%08xu, %u, false)",
                                      call_target, address + 4, call_target,
                                      functions.at(call_target).max_steps);
                    } else {
                        handler = port ? fixed_expression(mode, address, opcode, constants, program, fallback)
                                       : std::string{};
                        if (handler.empty()) handler = fallback;
                    }
                    out += fmt("        %s(0x%08xu, 0x%xu, %u, %s, %s, %s, %s);\n",
                               near.count(address) ? "NEXT" : "STEP", address, opcode, width, thumb,
                               handler.c_str(), stop, target.c_str());
                }
            }
            if (mode == ARM) track_arm(constants, address, opcode, [&](uint32_t at, unsigned width, uint32_t& v) {
                return width == 4 && gp32_image_word(program, at, v);
            });
            else track_thumb(constants, address, opcode, [&](uint32_t at, unsigned width, uint32_t& v) {
                return width == 4 && gp32_image_word(program, at, v);
            });
            if (after.count(address)) out += fmt("    after_%08x: ;\n", address);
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
    // Code only proven reachable is seldom run: written inline, it fills the
    // host instruction cache and most of the compilation time.
    std::set<uint32_t> hot;
    const bool selective = !options.compact;
    if (selective && !options.count) hot = program.executed;
    if (!options.measurements.empty()) hot.clear();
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

    WaitReport waits;
    Owners owner;
    const std::vector<PageList> parts = split_regions(program.code, owner);
    std::map<uint32_t, ArmFunctionPlan> functions, thumb_functions;
    std::string definitions;
    if (options.port) {
        for (const auto& [pc, word] : program.code[ARM]) {
            const Armv4tArm t = armv4t_arm(word);
            if (t.op != A4_BL) continue;
            const uint32_t target = pc + 8 + t.imm;
            if (functions.count(target) || !program.code[ARM].count(target)) continue;
            ArmFunctionPlan plan;
            if (!analyze_arm_function(program.code[ARM], target, plan)) continue;
            functions.emplace(target, std::move(plan));
        }
        for (const auto& [pc, word] : program.code[THUMB]) {
            const Armv4tThumb high = armv4t_thumb(static_cast<uint16_t>(word));
            if (high.op != T4_BL_HIGH) continue;
            auto low_it = program.code[THUMB].find(pc + 2);
            if (low_it == program.code[THUMB].end()) continue;
            const Armv4tThumb low = armv4t_thumb(static_cast<uint16_t>(low_it->second));
            if (low.op != T4_BL_LOW) continue;
            const uint32_t target = (pc + 4 + uint32_t(high.imm) + uint32_t(low.imm)) & ~1u;
            if (thumb_functions.count(target) || !program.code[THUMB].count(target)) continue;
            ArmFunctionPlan plan;
            if (!analyze_thumb_function(program.code[THUMB], target, plan)) continue;
            thumb_functions.emplace(target, std::move(plan));
        }
        for (auto it = functions.begin(); it != functions.end();) {
            const std::string def = gp32_function_definition(it->second, ARM, functions, thumb_functions);
            if (def.empty()) { it = functions.erase(it); continue; }
            definitions += def;
            ++it;
        }
        for (auto it = thumb_functions.begin(); it != thumb_functions.end();) {
            const std::string def = gp32_function_definition(it->second, THUMB, functions, thumb_functions);
            if (def.empty()) { it = thumb_functions.erase(it); continue; }
            definitions += def;
            ++it;
        }
    }
    std::string prototypes;
    for (const auto& [entry, plan] : functions) {
        (void)plan;
        prototypes += fmt("int m0_gp32_func_arm_%08x(Arm920t *, Arm920tAot *);\n", entry);
    }
    for (const auto& [entry, plan] : thumb_functions) {
        (void)plan;
        prototypes += fmt("int m0_gp32_func_thumb_%08x(Arm920t *, Arm920tAot *);\n", entry);
    }
    const fs::path path(output);
    const std::string stem = (path.parent_path() / path.stem()).string();
    armv4t::remove_parts(path);
    for (size_t index = 0; index < parts.size(); index++) {
        std::ofstream out(fmt("%s.part%03zu.c", stem.c_str(), index), std::ios::binary);
        if (!out) { error = "cannot write the parts of " + output; return false; }
        out << part_header(static_cast<unsigned>(index), options.count, selective, options.port)
            << prototypes
            << generate_part(waits, program.code, parts[index], options.compact, selective ? &hot : nullptr,
                             options.port, program, functions, thumb_functions);
        out.close();
        if (!out) { error = "cannot finish the parts of " + output; return false; }
    }

    std::ofstream out(output, std::ios::binary);
    if (!out) { error = "cannot write " + output; return false; }
    out << waits.render(program.code);
    if (options.compact) out << kFOLDED;
    out << kHEADER << map_macros(program) << kMISSES;
    if (options.port) out << prototypes;
    out << definitions;
    if (options.count) out << kCOUNTS;
    std::set<uint32_t> regions;
    for (const auto& part : parts)
        for (const auto& [key, addresses] : part) {
            (void)addresses;
            out << fmt("Arm920tStep region_%s_%08x(Arm920t *cpu, Arm920tAot *run);\n", kMode[key.second], key.first * PAGE);
        }
    for (const auto& item : owner) regions.insert(item.first.first);
    auto function = [&](uint32_t page, int mode) -> std::string {
        auto it = owner.find({page, mode});
        return it == owner.end() ? "0" : fmt("region_%s_%08x", kMode[mode], it->second.first * PAGE);
    };
    if (!regions.empty()) out << "static Page find(uint32_t pc, bool is_thumb)\n{\n";
    // Use one range check on the port's hot path. Keep sparse outliers
    // in the switch and limit the table to two slots per covered page per ISA.
    uint32_t base = 0, span = 0;
    if (options.port) {
        size_t best = 0;
        for (auto first = regions.begin(); first != regions.end();) {
            const uint32_t start = *first;
            auto last = first++;
            size_t count = 1;
            while (first != regions.end() && *first - *last <= 16) {
                last = first++;
                ++count;
            }
            const uint32_t length = *last - start + 1;
            if (count >= 8 && length <= 2 * count && count > best) {
                best = count;
                base = start;
                span = length;
            }
        }
    }
    if (span) {
        // A single-ISA range needs only one pointer per page. Check the
        // mode inside the range so outliers can still use either ISA.
        bool arm = false, thumb = false;
        const auto first = regions.find(base);
        const auto end = regions.lower_bound(base + span);
        for (auto it = first; it != end; ++it) {
            arm |= owner.count({*it, ARM}) != 0;
            thumb |= owner.count({*it, THUMB}) != 0;
        }
        const bool mixed = arm && thumb;
        out << "    static Page const table[]" << (mixed ? "[2]" : "") << " = {\n";
        for (auto it = first; it != end; ++it) {
            out << fmt("        [%u] = ", *it - base);
            if (mixed) out << "{" << function(*it, ARM) << ", " << function(*it, THUMB) << "}";
            else out << function(*it, arm ? ARM : THUMB);
            out << ",\n";
        }
        out << "    };\n"
               "    unsigned page = pc / PAGE_BYTES;\n"
            << fmt("    unsigned index = page - 0x%xu;\n", base)
            << "    if (index < sizeof table / sizeof *table) return "
            << (mixed ? "table[index][is_thumb]" : arm ? "is_thumb ? 0 : table[index]"
                                                       : "is_thumb ? table[index] : 0")
            << ";\n    switch (page) {\n";
    } else if (!regions.empty()) out << "    switch (pc / PAGE_BYTES) {\n";
    for (uint32_t page : regions) {
        if (page - base < span) continue;
        const auto arm = function(page, ARM), thumb = function(page, THUMB);
        out << fmt("    case 0x%xu: return is_thumb ? ", page) << thumb << " : " << arm << ";\n";
    }
    if (!regions.empty()) out << "    default: return 0;\n    }\n}\n\n";
    stats.pages = static_cast<unsigned>(regions.size());
    if (options.compact)
        stats.shapes = compact_loop(out, options.profile, !regions.empty(), options.port);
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
