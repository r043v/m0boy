#include "../../cpu/armv4t/poll.h"
#include "m0boy/patterns.h"
#include "m0boy/console_project.h"
#include "m0boy/m0plus_generator.h"
#include "m0boy/deepeel_cov.h"
#include <algorithm>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <vector>

namespace m0boy::m0plus {
namespace fs = std::filesystem;
namespace {
uint16_t half(const std::vector<uint8_t>& bytes, size_t at) {
    return uint16_t(bytes[at]) | uint16_t(bytes[at + 1]) << 8;
}
uint32_t word(const std::vector<uint8_t>& bytes, size_t at) {
    return uint32_t(half(bytes, at)) | uint32_t(half(bytes, at + 2)) << 16;
}
std::set<uint32_t> coverage_heads(const std::vector<uint8_t>& bytes, uint32_t base,
                                  const std::vector<fs::path>& coverage, std::string& error) {
    /* Only the instruction heads deepeel's coverage names are translated.
     * No vector scan, pointer sweep, flow walk or jump-table discovery here:
     * all of that belongs to deepeel. */
    std::set<uint32_t> found;
    for (const auto& path : coverage) {
        std::ifstream file(path);
        if (!file) { error = "Cannot read M0+ coverage: " + path.string(); return {}; }
        std::string first;
        if (!std::getline(file, first)) { error = "Empty M0+ coverage: " + path.string(); return {}; }
        if (!first.empty() && first.back() == '\r') first.pop_back();
        if (!m0boy::deepeel::is_cov_header(first)) {
            error = "Expected a deepeel m0plus coverage v1 file: " + path.string();
            return {};
        }
        file.clear(); file.seekg(0);
        m0boy::deepeel::each_cov_head(file, [&](const m0boy::deepeel::CovLine& l) {
            const uint64_t idx = l.at();
            if (idx >= bytes.size()) return;
            const uint64_t addr = uint64_t(base) + idx;
            if (!(addr & 1u) && addr <= 0xffffffffu) found.insert(static_cast<uint32_t>(addr));
        });
    }
    return found;
}
}

/* "#ram ADDRESS OFFSET": an instruction deepeel saw running in RAM, whose bytes
 * a verbatim copy took from that offset of the firmware.  It is translated at
 * its RAM address; the translation compares the bytes before running. */
std::map<uint32_t, uint32_t> coverage_ram_heads(const std::vector<uint8_t>& bytes,
                                                const std::vector<fs::path>& coverage) {
    std::map<uint32_t, uint32_t> found;
    for (const auto& path : coverage) {
        std::ifstream file(path);
        for (std::string line; std::getline(file, line); ) {
            unsigned address = 0, offset = 0;
            if (std::sscanf(line.c_str(), "#ram %x %x", &address, &offset) != 2) continue;
            if ((address & 1u) || (offset & 1u) || offset + 2u > bytes.size()) continue;
            if ((half(bytes, offset) & 0xf800u) >= 0xe800u && offset + 4u > bytes.size()) continue;
            found.emplace(address, offset);   /* one translation per address */
        }
    }
    return found;
}

/* Straight-line blocks of the translated instructions.  A block starts at a
 * leader (branch target, return site, entry without a sequential
 * predecessor) and runs up to a branch or the next leader.  Each instruction
 * keeps the interpreter's timing: its own fetch through the NVM cache model,
 * the body of its entry, then the time is applied and the machine's events
 * are looked at, exactly where step() looks at them; only the dispatch
 * (page switch, op check, per-step bookkeeping) is paid once per block. */
bool write_blocks(const fs::path& path,
                  const std::map<uint32_t, std::pair<uint16_t, std::string>>& bodies) {
    auto next_of = [](uint32_t pc, uint16_t op) { return pc + ((op & 0xf800u) >= 0xe800u ? 4u : 2u); };
    auto terminator = [](const std::string& body) { return body.find("BRANCH(") != std::string::npos; };
    std::set<uint32_t> leaders, sequential;
    for (const auto& [pc, entry] : bodies) {
        const uint32_t next = next_of(pc, entry.first);
        if (!terminator(entry.second)) { sequential.insert(next); continue; }
        leaders.insert(next);
        for (size_t at = entry.second.find("BRANCH(0x"); at != std::string::npos;
             at = entry.second.find("BRANCH(0x", at + 1))
            leaders.insert(uint32_t(std::stoul(entry.second.substr(at + 9), nullptr, 16)));
    }
    for (const auto& [pc, entry] : bodies)
        if (!sequential.count(pc)) leaders.insert(pc);
    std::ofstream out(path);
    std::ostringstream dispatch;
    out << "/* Generated ARMv6-M blocks (META). */\n";
    size_t blocks = 0;
    for (uint32_t leader : leaders) {
        if (!bodies.count(leader)) continue;
        std::ostringstream code;
        code << std::hex;
        unsigned count = 0, bound = 0;
        uint32_t pc = leader;
        for (; count < 24; ++count) {
            const auto found = bodies.find(pc);
            if (found == bodies.end() || (count && leaders.count(pc))) break;
            const uint16_t op = found->second.first;
            const std::string& body = found->second.second;
            const bool branch = terminator(body);
            /* what can reach the machine: memory, the interrupt mask, a spin */
            const bool hardware = branch || body.find("LD") != std::string::npos ||
                                  body.find("ST") != std::string::npos || body.find("ldm_t") != std::string::npos ||
                                  body.find("stm_t") != std::string::npos || body.find("irq_work") != std::string::npos ||
                                  body.find("primask") != std::string::npos || body.find("stepTicks") != std::string::npos ||
                                  body.find("flash[") != std::string::npos;
            code << "{ const uint32_t pc = 0x" << pc << "u, op = 0x" << op << "u; (void)op;\n";
            if (hardware) {
                bound += 24;
                code << "w = nvm_miss(pc); fw0 = flashWaits; lastExecPc = pc; regs[15] = pc + 4u; cyc = 1;\n"
                     << "switch (0) { default: " << body << " goto ok" << count
                     << "; }\nregs[15] = pc + 2u; return 1;\nok" << count << ":\n"
                     << "w += flashWaits - fw0; step_flush(T, cyc + w); }\n";
            } else {
                /* nothing here can raise an event and the entry check left room
                 * for the whole block: the time is added without looking */
                bound += 2;
                code << "w = nvm_miss(pc); regs[15] = pc + 4u; cyc = 1;\n"
                     << "switch (0) { default: " << body << " goto ok" << count
                     << "; }\nregs[15] = pc + 2u; return 1;\nok" << count << ":\n"
                     << "tickCount += cyc + w; }\n";
            }
            pc = next_of(pc, op);
            if (branch) { ++count; break; }
            if (hardware && bodies.count(pc) && !leaders.count(pc))
                code << "if (__builtin_expect(((int32_t)(tickCount - evtAt) >= 0) | "
                        "((int32_t)(tickCount - emu_nextFrameTick) >= 0), 0)) return 1;\n";
        }
        if (!count) continue;
        out << std::dec << "static __attribute__((noinline)) int gm0_blk_" << leader << "(void) {\n"
               "const int T = TGT_META; uint32_t w, cyc, fw0 = 0;\n"
               "int32_t room = (int32_t)(timerDeadline - tickCount), r = (int32_t)(evtAt - tickCount);\n"
               "if (r < room) room = r;\n"
               "r = (int32_t)(emu_nextFrameTick - tickCount); if (r < room) room = r;\n"
               "if (room < " << bound << ") return 0;\n" << code.str() << "return 1;\n}\n";
        dispatch << "case 0x" << std::hex << leader << std::dec << "u: return gm0_blk_" << leader << "();\n";
        ++blocks;
    }
    out << "static int gm0_block_run(uint32_t pc) {\nswitch (pc) {\n" << dispatch.str()
        << "default: return 0; }\n}\n";
    return bool(out);
}


/* Standalone translation (META and the Pokitto CPU harness): one C function
 * per 1 KiB of flash.  Inside it every translated instruction has a label,
 * direct branches inside the page are gotos, and cycles are summed per chain.
 * See m0_native_glue.h for where the machine is consulted; the generic
 * M0Machine mode adds an exact instruction budget per m0_native_run call. */
struct Entry { uint32_t pc; uint16_t op; unsigned size; std::string body; };

static std::string strip_dialect(const std::string& in) {
    std::string text = in;
    /* the guard on the second halfword (flash is read-only here) */
    const std::regex guard("if \\(\\(uint32_t\\)flash\\[pc \\+ 2u\\] \\+ \\(\\(uint32_t\\)flash\\[pc \\+ 3u\\] << 8\\) != 0x[0-9a-f]+u\\) break; ");
    text = std::regex_replace(text, guard, "");
    /* r15 is only written when a chain ends */
    const std::regex pc_constant("regs\\[15\\] = 0x[0-9a-f]+u;");
    text = std::regex_replace(text, pc_constant, ";");
    /* REV: shifts, not a libgcc call (Xtensa has no byte-swap instruction) */
    for (size_t at = text.find("__builtin_bswap32("); at != std::string::npos; at = text.find("__builtin_bswap32(", at))
        text.replace(at, 18, "m0_bswap32(");
    return text;
}
static unsigned max_cycles(const std::string& body) {
    unsigned most = 1;
    static const std::regex number("cyc = (0x[0-9a-f]+|[0-9]+)u?;");
    for (std::sregex_iterator it(body.begin(), body.end(), number), end; it != end; ++it)
        most = std::max<unsigned>(most, unsigned(std::stoul((*it)[1], nullptr, 0)));
    if (body.find("BRANCH(") != std::string::npos || body.find("BRANCH_LOCAL(") != std::string::npos)
        most = std::max(most, 2u);
    return most;
}

struct BranchInfo { int kind; uint32_t target; };  /* 0 none, 1 direct, 2 checked, 3 local */
static BranchInfo branch_info(const Entry& e) {
    static const std::regex direct("BRANCH\\(0x([0-9a-f]+)u\\)");
    std::smatch m;
    const bool local = e.body.find("BRANCH_LOCAL(") != std::string::npos;
    size_t count = 0;
    for (size_t at = e.body.find("BRANCH("); at != std::string::npos; at = e.body.find("BRANCH(", at + 1)) ++count;
    if (local) return {3, 0};
    if (count == 1 && std::regex_search(e.body, m, direct))
        return {1, uint32_t(std::stoul(m[1], nullptr, 16))};
    return count ? BranchInfo{2, 0} : BranchInfo{0, 0};
}
static bool terminates(const Entry& e) {
    return e.body.find("BRANCH(") != std::string::npos || e.body.find("BRANCH_LOCAL(") != std::string::npos;
}

bool write_native_pages(const fs::path& source,
                        const std::map<uint32_t, std::pair<uint16_t, std::string>>& bodies,
                        uint32_t base, const std::vector<uint8_t>& rom, std::string& error,
                        bool generic, const std::map<uint32_t, uint32_t>& ram = {}) {
    const size_t rom_size = rom.size();
    auto value_at = [&](uint32_t offset, unsigned size) {
        uint32_t value = 0;
        for (unsigned k = size; k--; ) value = value << 8 | rom[offset + k];
        return value;
    };
    /* a load from a constant flash address (a literal pool word) is the constant */
    auto fold_literals = [&](std::string text) {
        static const std::regex literal("LD32\\(0x([0-9a-f]+)u\\)");
        std::string out;
        auto last = text.cbegin();
        for (std::sregex_iterator it(text.begin(), text.end(), literal), end; it != end; ++it) {
            const uint64_t at = std::stoull((*it)[1], nullptr, 16);
            out.append(last, text.cbegin() + it->position());
            last = text.cbegin() + it->position() + it->length();
            if (at >= base && at - base + 4 <= rom_size) {
                const uint32_t v = rom[at - base] | rom[at - base + 1] << 8 | rom[at - base + 2] << 16 |
                                   uint32_t(rom[at - base + 3]) << 24;
                char buffer[16];
                std::snprintf(buffer, sizeof buffer, "0x%xu", v);
                out += buffer;
            } else out.append(it->str());
        }
        out.append(last, text.cend());
        return out;
    };
    std::map<uint32_t, Entry> entries;
    for (const auto& [pc, e] : bodies)
        entries[pc] = {pc, e.first, (e.first & 0xf800u) >= 0xe800u ? 4u : 2u, fold_literals(strip_dialect(e.second))};
    auto branch_of = [](const Entry& e, uint32_t* target) {
        const BranchInfo info = branch_info(e);
        if (info.kind == 1 && target) *target = info.target;
        return info.kind;
    };
    auto unconditional = [&](const Entry& e) { return terminates(e) && e.body.rfind("if (", 0) != 0; };
    auto reaches_machine = [](const Entry& e) {
        for (const char* word : {"LD", "ST", "ldm_t", "stm_t", "irq_work", "primask", "idle_spin"})
            if (e.body.find(word) != std::string::npos) return true;
        return false;
    };
    /* leaders: branch targets, what follows a branch, what nothing falls into;
     * and every 24 straight-line instructions, so no chain outgrows its room */
    std::set<uint32_t> leaders;
    for (const auto& [pc, e] : entries) {
        uint32_t target = 0;
        const int kind = branch_of(e, &target);
        if (kind == 1 && entries.count(target)) leaders.insert(target);
        if (terminates(e)) leaders.insert(pc + e.size);
        const auto previous = entries.find(pc);
        bool fed = false;
        if (previous != entries.begin()) {
            const Entry& before = std::prev(previous)->second;
            fed = before.pc + before.size == pc && !unconditional(before);
        }
        if (!fed) leaders.insert(pc);
    }
    {
        unsigned run = 0;
        for (const auto& [pc, e] : entries) {
            if (leaders.count(pc)) run = 0;
            if (++run > 24) { leaders.insert(pc); run = 1; }
        }
    }
    /* bound: the longest a chain can run from here to its next check */
    std::map<uint32_t, unsigned> bound;
    for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
        const Entry& e = it->second;
        const unsigned own = max_cycles(e.body);
        const auto next = entries.find(e.pc + e.size);
        const bool ends = terminates(e) || next == entries.end() || leaders.count(e.pc + e.size);
        bound[e.pc] = own + (ends ? 0u : bound[e.pc + e.size]);
    }
    std::error_code ec;
    for (const auto& file : fs::directory_iterator(source)) {
        const auto name = file.path().filename().string();
        if (name.starts_with("m0_native_page_") && file.path().extension() == ".c") fs::remove(file.path(), ec);
    }
    std::map<uint32_t, std::vector<const Entry*>> pages;       /* 1 KiB pages */
    for (const auto& [pc, e] : entries) pages[pc >> 10].push_back(&e);
    std::map<uint32_t, std::ostringstream> files;              /* 4 KiB per file */
    std::ostringstream dispatch, header;
    if (generic) {
        dispatch << "#include \"m0_native_glue.h\"\n#include \"m0_native_pages.h\"\n"
                    "/* Flash is read-only here: translated code never re-reads its opcodes.\n"
                    " * A page returns 0 (nothing run), 1 (run and clock ticked: machine\n"
                    " * access or exception return), 2 (run, cycles on the clock), or 3\n"
                    " * (instruction budget exhausted, cycles on the clock). */\n"
                    "uint32_t m0_native_run(M0Cpu *m, uint32_t budget) {\n"
                    "  if (!budget || m->fault) return 0;\n"
                    "  uint32_t room = m0_machine_room((const M0Machine *)m->board);\n"
                    "  if (!room) return 0;\n"
                    "  const uint64_t start = m->cycles;\n"
                    "  uint32_t steps = budget, ran = 0;\n"
                    "  for (;;) {\n"
                    "    if (!steps) break;\n"
                    "    uint32_t pc = m->r[15];\n"
                    "    if (m->fault) break;\n"
                    "    if (pc - M0_FLASH_BASE < " << rom_size << "u &&\n"
                    "        m0_flash_dirty((const M0Machine *)m->board, pc - M0_FLASH_BASE)) break;\n"
                    "    uint32_t used = (uint32_t)(m->cycles - start);\n"
                    "    if (used >= room) break;\n"
                    "    uint32_t left = room - used, before = steps;\n"
                    "    int r;\n"
                    "    switch (pc >> 10) {\n";
    } else {
        dispatch << "#include \"m0_native_glue.h\"\n#include \"m0_native_pages.h\"\n#include \"samd21.h\"\n"
                    "/* Flash is read-only here: translated code never re-reads its opcodes.\n"
                    " * A page returns 0 (nothing run), 1 (run, the clock has been ticked: a\n"
                    " * machine access or an exception return) or 2 (run, cycles on the\n"
                    " * clock, nothing else can have happened inside `room`): the next page\n"
                    " * is entered at once, and the machine ticks once when the chain stops. */\n"
                    "int m0_native_step(M0Cpu *m) {\n"
                    "  uint32_t room = samd21_room((const Samd21 *)m->board);\n"
                    "  if (!room) return 0;\n"
                    "  const uint64_t start = m->cycles;\n  int ran = 0;\n"
                    "  for (;;) {\n"
                    "    uint32_t pc = m->r[15], used = (uint32_t)(m->cycles - start);\n"
                    "    if (used >= room) break;\n"
                    "    if (pc - M0_FLASH_BASE < " << rom_size << "u &&\n"
                    "        m0_flash_dirty((const M0Machine *)m->board, pc - M0_FLASH_BASE)) break;\n"
                    "    const uint32_t left = room - used;\n    int r;\n"
                    "    switch (pc >> 10) {\n";
    }
    for (const auto& [page, list] : pages) {
        std::ostringstream& out = files[(page << 10) >> 12];
        if (out.tellp() == 0) out << "#include \"m0_native_glue.h\"\n#include \"m0_native_pages.h\"\n";
        std::ostringstream name;
        name << "m0_page_" << std::hex << page;
        if (generic) {
            header << "int " << name.str() << "(M0Cpu *m, uint32_t pc, uint32_t room, uint32_t *steps);\n";
            dispatch << "    case 0x" << std::hex << page << "u: r = " << name.str() << "(m, pc, left, &steps); break;\n";
            out << "int " << name.str() << "(M0Cpu *m, uint32_t pc, uint32_t room, uint32_t *steps) {\n"
                   "uint32_t c = 0, left = *steps; int hw = 0; (void)hw;\nM0_STATE;\nM0_LOAD();\nswitch (pc) {\n";
            for (const Entry* e : list)
                out << "case 0x" << std::hex << e->pc << "u: if (room < " << std::dec << bound[e->pc]
                    << "u) return 0; goto i_" << std::hex << e->pc << ";\n";
            out << "default: return 0;\n}\n";
        } else {
            header << "int " << name.str() << "(M0Cpu *m, uint32_t pc, uint32_t room);\n";
            dispatch << "    case 0x" << std::hex << page << "u: r = " << name.str() << "(m, pc, left); break;\n";
            out << "int " << name.str() << "(M0Cpu *m, uint32_t pc, uint32_t room) {\n"
                   "uint32_t c = 0; int hw = 0; (void)hw;\nM0_STATE;\nM0_LOAD();\nswitch (pc) {\n";
            for (const Entry* e : list)
                out << "case 0x" << std::hex << e->pc << "u: if (room < " << std::dec << bound[e->pc]
                    << "u) return 0; goto i_" << std::hex << e->pc << ";\n";
            out << "default: return 0;\n}\n";
        }
        std::set<uint32_t> here;
        for (const Entry* e : list) here.insert(e->pc);
        for (size_t i = 0; i < list.size(); ++i) {
            const Entry& e = *list[i];
            const uint32_t next = e.pc + e.size;
            const BranchInfo info = branch_info(e);
            std::ostringstream line;
            line << std::hex;
            if (leaders.count(e.pc))
                line << "L_" << e.pc << ": if ((int32_t)(room - c) < " << std::dec << bound[e.pc] << std::hex
                     << ") { m->r[15] = 0x" << e.pc << "u; goto out_norm; }\n";
            if (!generic) {
                line << "i_" << e.pc << ": {";
                if (const auto copied = ram.find(e.pc); copied != ram.end())
                    line << " if (!m0_native_same(m, 0x" << e.pc << "u, 0x" << value_at(copied->second, e.size)
                         << "u, " << e.size << ")) { m->r[15] = 0x" << e.pc << "u; goto out_norm; }\n";
                if (info.kind == 3) line << " int blocal = 0; (void)blocal;";
                line << " uint32_t cyc = 1; int br = 0; uint32_t bt = 0; (void)bt; (void)br;\n"
                     << e.body << "\nc += cyc;\n";
                if (info.kind) {
                    line << "if (br) { ";
                    if (info.kind == 3) line << "m->r[15] = bt & ~1u; goto out_norm;";
                    else if (info.kind == 1 && here.count(info.target))
                        line << "if (hw) { m->r[15] = 0x" << info.target << "u; goto out_hw; } goto L_" << info.target << ";";
                    else if (info.kind == 1) line << "m->r[15] = 0x" << info.target << "u; goto out_norm;";
                    else line << "if (bt >= 0xfffffff0u) { m->cycles += c; c = 0; } m->r[15] = 0x" << next
                              << "u; M0_STORE(); m0_native_branch(m, bt); M0_LOAD(); if (m->fault || bt >= 0xfffffff0u) hw = 1; goto out_norm;";
                    line << " }\n";
                }
                if (reaches_machine(e)) line << "if (hw) { m->r[15] = 0x" << next << "u; goto out_hw; }\n";
                line << "}\n";
                const bool flows = !unconditional(e);
                const bool adjacent = i + 1 < list.size() && list[i + 1]->pc == next;
                if (flows && !adjacent) line << "m->r[15] = 0x" << next << "u; goto out_norm;\n";
                out << line.str();
                continue;
            }
            /* generic machine: bounded chain, per-instruction budget, exact PC/fault state */
            line << "i_" << e.pc << ": {\n";
            if (const auto copied = ram.find(e.pc); copied != ram.end()) {
                line << "if (!m0_native_same(m, 0x" << e.pc << "u, 0x" << value_at(copied->second, e.size) << "u, " << e.size
                     << ")) { m->r[15] = 0x" << e.pc << "u; if (left == *steps) return 0; goto out_norm; }\n";
            }
            line << "m->r[15] = 0x" << next << "u;\n"
                 << "--left;\n"
                 << "uint32_t cyc = 1; int br = 0; uint32_t bt = 0; int blocal = 0; (void)bt; (void)br; (void)blocal;\n"
                 << e.body << "\n";
            if (info.kind == 1) {
                line << "if (br) m->r[15] = 0x" << info.target << "u;\n";
            } else if (info.kind == 2) {
                line << "if (br) {\n"
                     << "  if (bt >= 0xfffffff0u) { m->cycles += c; c = 0; }\n"
                     << "  m->r[15] = 0x" << next << "u;\n"
                     << "  M0_STORE(); m0_native_branch(m, bt); M0_LOAD();\n"
                     << "  if (m->fault || bt >= 0xfffffff0u) hw = 1;\n"
                     << "}\n";
            } else if (info.kind == 3) {
                line << "if (br) m->r[15] = bt & ~1u;\n";
            }
            line << "c += cyc;\n"
                 << "if (hw) goto out_hw;\n"
                 << "if (left == 0) goto out_budget;\n";
            if (info.kind == 1) {
                if (here.count(info.target)) line << "if (br) goto L_" << info.target << ";\n";
                else line << "if (br) goto out_norm;\n";
            } else if (info.kind == 2 || info.kind == 3) {
                line << "if (br) goto out_norm;\n";
            }
            const bool adjacent = i + 1 < list.size() && list[i + 1]->pc == next;
            if (!adjacent) line << "goto out_norm;\n";
            line << "}\n";
            out << line.str();
        }
        if (generic)
            out << "out_hw: M0_STORE(); *steps = left; m0_native_finish(m, c); return 1;\n"
                   "out_budget: M0_STORE(); *steps = 0; m->cycles += c; return 3;\n"
                   "out_norm: M0_STORE(); *steps = left; m->cycles += c; return 2;\n}\n";
        else
            out << "out_hw: if (hw) { M0_STORE(); m0_native_finish(m, c); return 1; }\n"
                   "out_norm: M0_STORE(); m->cycles += c; return 2;\n}\n";
    }
    for (auto& [file, text] : files) {
        std::ofstream unit(source / ("m0_native_page_" + [&] { std::ostringstream n; n << std::hex << (file << 12); return n.str(); }() + ".c"));
        unit << text.str();
        if (!unit) { error = "Cannot write M0+ native page"; return false; }
    }
    if (generic) {
        dispatch << "    default: r = 0; break;\n    }\n"
                    "    if (!r) break;\n"
                    "    ran += before - steps;\n"
                    "    if (r == 1) return ran;\n"
                    "    if (r == 3) { if (m->event) m->event(m->board, m, 0); return ran; }\n"
                    "  }\n"
                    "  if (ran && m->event) m->event(m->board, m, 0);\n"
                    "  return ran;\n}\n"
                    "int m0_native_step(M0Cpu *m) { return m0_native_run(m, 1) != 0; }\n";
        /* what was translated: the host tells an unknown address from a budget refusal */
        dispatch << "int m0_native_emitted(uint32_t pc) {\n  static const uint32_t entries[] = {" << std::hex;
        for (const auto& [pc, e] : entries) dispatch << "0x" << pc << "u,";
        dispatch << "0xffffffffu};\n  unsigned lo = 0, hi = sizeof entries / sizeof *entries - 1;\n"
                    "  while (lo < hi) { const unsigned mid = (lo + hi) / 2; if (entries[mid] < pc) lo = mid + 1; else hi = mid; }\n"
                    "  return entries[lo] == pc;\n}\n" << std::dec;
    } else {
        dispatch << "    default: r = 0; break;\n    }\n"
                    "    if (!r) break;\n    ran = 1;\n    if (r == 1) return 1;\n  }\n"
                    "  if (ran && m->event) m->event(m->board, m, 0);\n  return ran;\n}\n";
    }
    std::ofstream(source / "m0_native.c") << dispatch.str();
    std::ofstream(source / "m0_native_pages.h") << header.str();
    (void)base;
    return true;
}

bool generate(const fs::path& firmware, SystemId system, const fs::path& output,
              std::string& error, const fs::path& runtime_dir,
              const std::vector<fs::path>& coverage, bool aka) {
    if (system != SystemId::meta && system != SystemId::pokitto) {
        error = "M0+ project requires --system meta or pokitto";
        return false;
    }
    if (aka && system != SystemId::meta) {
        error = "Only the META firmware has an AKA project";
        return false;
    }
    const auto inspector = system_descriptor(system).inspect;
    if (!inspector(firmware, error)) return false;
    std::error_code ec;
    if (fs::exists(output, ec) && !fs::is_directory(output, ec)) {
        error = "Output is not a directory: " + output.string();
        return false;
    }
    const fs::path marker = output / "m0plus-project.txt";
    if (fs::exists(output, ec) && !fs::is_empty(output, ec)) {
        std::ifstream previous(marker);
        std::string signature;
        std::getline(previous, signature);
        if (signature != std::string(system == SystemId::meta ? "meta" : "pokitto") + (aka ? "-aka" : "-pc")) {
            error = "Output directory belongs to another project";
            return false;
        }
    }
    fs::create_directories(output, ec);
    if (ec) { error = "Cannot create output directory: " + ec.message(); return false; }
    const fs::path destination = output / "firmware.bin";
    {   /* the project keeps the flash image alone: a loader .pop loses its records here */
        const std::vector<uint8_t> image = read_firmware(firmware);
        std::ofstream copy(destination, std::ios::binary | std::ios::trunc);
        copy.write(reinterpret_cast<const char*>(image.data()), static_cast<std::streamsize>(image.size()));
        if (!copy.flush()) { error = "Cannot copy firmware to " + destination.string(); return false; }
    }
    const char* board = system == SystemId::meta ? "meta" : "pokitto";
    if (!runtime_dir.empty()) {
        const fs::path source = output / "src";
        fs::create_directories(source, ec);
        if (ec) { error = "Cannot create native source directory: " + ec.message(); return false; }
        const fs::path host = runtime_dir.parent_path() / "host/m0_native_host.c";
        const fs::path partial = runtime_dir.parent_path().parent_path() / "common/runtime/m0_partial_cov.h";
        std::vector<fs::path> shared = {runtime_dir / "m0_cpu.h", runtime_dir / "m0_cpu.c",
                                        runtime_dir / "m0_machine.h", runtime_dir / "m0_machine.c",
                                        runtime_dir / "m0_sdcard.h", runtime_dir / "m0_sdcard.c",
                                        runtime_dir / "m0_dac.h",
                                        partial,
                                        runtime_dir.parent_path().parent_path() / "common/runtime/m0_train.h",
                                        runtime_dir.parent_path() / "host/m0_scout.h"};
        /* The gm0 board emulator goes along as a separate viewer when this
         * m0boy has it (loader services and card from a directory have no
         * other home yet).  The recompiled host does not depend on it. */
        const fs::path gm0 = runtime_dir.parent_path() / "gm0";
        const bool viewer = system == SystemId::pokitto && fs::exists(gm0 / "gm0.c");
        if (system != SystemId::meta) {
            shared.push_back(runtime_dir / "lpc11u68.h");
            shared.push_back(runtime_dir / "lpc11u68.c");
            shared.push_back(host);
            shared.push_back(runtime_dir / "m0_domains.h");   // the host's desync capture
            shared.push_back(runtime_dir / "samd21.h");
            shared.push_back(runtime_dir / "m0_machine_native.c");
            shared.push_back(runtime_dir / "m0_native_glue.h");
        }
        for (const fs::path& file : shared) {
            ec.clear();
            fs::copy_file(file, source / file.filename(), fs::copy_options::overwrite_existing, ec);
            if (ec) { error = "Cannot copy M0+ runtime " + file.string() + ": " + ec.message(); return false; }
        }
        const bool standalone = system == SystemId::meta;
        if (!aka) {
            /* the PC programs open the window every m0boy program opens */
            const fs::path frontend = runtime_dir.parent_path().parent_path() / "consoles/pc";
            for (const fs::path& file : {frontend / "pc_frontend.c", frontend / "pc_frontend.h",
                                         runtime_dir.parent_path() / "host/m0_window.h",
                                         runtime_dir.parent_path() / "host/m0_host_files.h"}) {
                ec.clear();
                fs::copy_file(file, source / file.filename(), fs::copy_options::overwrite_existing, ec);
                if (ec) { error = "Cannot copy the PC window " + file.string() + ": " + ec.message(); return false; }
            }
        }
        if (standalone) {
            const fs::path platform = runtime_dir.parent_path() / "platform";
            for (const fs::path& file : {runtime_dir / "samd21.h", runtime_dir / "samd21.c",
                                         runtime_dir / "m0_domains.h", runtime_dir / "lpc11u68.h",
                                         runtime_dir / "m0_native_glue.h", platform / (aka ? "m0_aka_native.cpp" : "m0_pc.c")}) {
                ec.clear();
                fs::copy_file(file, source / file.filename(), fs::copy_options::overwrite_existing, ec);
                if (ec) { error = "Cannot copy M0+ board " + file.string() + ": " + ec.message(); return false; }
            }
        } else if (viewer) {
        for (const char* name : {"gm0.c", "aka.c", "aka.h", "esp8266.h",
                                 "esp8266_xt.h", "esp8266_rom_syms.h"}) {
            ec.clear();
            fs::copy_file(gm0 / name, source / name, fs::copy_options::overwrite_existing, ec);
            if (ec) { error = "Cannot copy integrated gm0 component: " + ec.message(); return false; }
        }
        ec.clear();
        fs::copy_file(gm0 / "LICENSE", output / "GM0-LICENSE", fs::copy_options::overwrite_existing, ec);
        if (ec) { error = "Cannot copy integrated gm0 license: " + ec.message(); return false; }
        }
        std::ifstream binary(destination, std::ios::binary);
        const std::vector<uint8_t> bytes(std::istreambuf_iterator<char>{binary}, {});
        if (bytes.empty()) { error = "Cannot read firmware for M0+ C translation"; return false; }
        const uint32_t base = system == SystemId::meta ? 0x4000u : 0u;
        auto compiled = coverage_heads(bytes, base, coverage, error);
        if (!error.empty()) return false;
        std::map<uint32_t, uint32_t> ram_heads;
        ram_heads = coverage_ram_heads(bytes, coverage);
        for (const auto& [pc, offset] : ram_heads) compiled.insert(pc);
        /* where the bytes of an instruction are in the firmware */
        auto offset_of = [&](uint32_t pc) {
            const auto copied = ram_heads.find(pc);
            return size_t(copied == ram_heads.end() ? pc - base : copied->second);
        };
        /* Host coverage reporting skips heads this build already translates
         * (a boundary fallback must not be reported as a missing head). */
        {
            const size_t words = (bytes.size() + 1u) / 2u;
            std::vector<uint8_t> bits((words + 7u) / 8u, 0);
            for (uint32_t pc : compiled) {
                if (pc < base) continue;
                const size_t off = (pc - base) >> 1;
                if (off < words) bits[off >> 3] |= (uint8_t)(1u << (off & 7u));
            }
            std::ofstream header(source / "m0_native_compiled.h");
            header << "/* Generated: heads translated by this M0+ build. */\n"
                      "#ifndef M0_NATIVE_COMPILED_H\n#define M0_NATIVE_COMPILED_H\n#include <stdint.h>\n"
                      "#define M0_NATIVE_COMPILED_BASE 0x" << std::hex << base
                   << "u\n#define M0_NATIVE_COMPILED_SIZE 0x" << bytes.size() << "u\n"
                      "static const uint8_t m0_native_compiled_bits[] = {";
            for (size_t i = 0; i < bits.size(); ++i)
                header << (i ? "," : "") << "0x" << std::hex << unsigned(bits[i]);
            header << "};\nstatic inline int m0_native_compiled(uint32_t pc) {\n"
                      "    uint64_t off = (uint64_t)pc - M0_NATIVE_COMPILED_BASE;\n"
                      "    if ((uint64_t)pc < M0_NATIVE_COMPILED_BASE || off >= M0_NATIVE_COMPILED_SIZE) return 0;\n"
                      "    off >>= 1;\n"
                      "    return (m0_native_compiled_bits[off >> 3] >> (off & 7u)) & 1u;\n}\n"
                      "#endif\n";
            if (!header) { error = "Cannot write M0+ compiled-head table"; return false; }
        }
        size_t board_native = 0;
        {
            std::ofstream code, dispatch;
            if (viewer) {
                code.open(source / "gm0_native.inc");
                dispatch.open(source / "gm0_native_dispatch.inc");
            }
            std::map<uint32_t, std::string> pages;
            std::map<uint32_t, std::pair<uint16_t, std::string>> bodies;
            for (uint32_t pc : compiled) {
                const uint16_t op = half(bytes, offset_of(pc));
                std::ostringstream body;
                body << std::hex;
                const unsigned rd = (op >> 8) & 7u, imm = op & 255u;
                if ((op & 0xe000u) == 0 && (op & 0xf800u) < 0x1800u) {
                    const unsigned dst = op & 7u, src = (op >> 3) & 7u;
                    const unsigned kind = op >> 11, shift = (op >> 6) & 31u;
                    if (kind == 0) {
                        body << "{ uint32_t v = regs[" << src << "]; ";
                        if (shift) body << "fC = (v >> " << std::dec << 32u - shift << std::hex
                                        << ") & 1u; v <<= 0x" << shift << "u; ";
                        body << "regs[" << dst << "] = v; setNZ(v); }";
                    } else if (kind == 1) {
                        const unsigned n = shift ? shift : 32u;
                        body << "{ uint32_t v = regs[" << src << "]; fC = (v >> " << std::dec
                             << n - 1u << ") & 1u; " << std::hex;
                        if (n == 32) body << "v = 0; "; else body << "v >>= 0x" << n << "u; ";
                        body << "regs[" << dst << "] = v; setNZ(v); }";
                    } else {
                        const unsigned n = shift ? shift : 32u;
                        body << "{ int32_t v = (int32_t)regs[" << src << "]; fC = ((uint32_t)(v >> "
                             << std::dec << n - 1u << ")) & 1u; " << std::hex
                             << "regs[" << dst << "] = (uint32_t)(v >> " << std::dec
                             << (n == 32 ? 31 : n) << "); setNZ(regs[" << dst << "]); }" << std::hex;
                    }
                } else if ((op & 0xf800u) == 0x1800u) {
                    const unsigned dst = op & 7u, lhs = (op >> 3) & 7u, rhs = (op >> 6) & 7u;
                    const bool sub = op & 0x200u;
                    body << "regs[" << dst << "] = addSetCond(regs[" << lhs << "], "
                         << (sub ? "~" : "") << (op & 0x400u ? "0x" : "regs[") << rhs
                         << (op & 0x400u ? "u" : "]") << ", " << sub << ");";
                } else if ((op & 0xf800u) == 0x2000u)
                    body << "regs[" << rd << "] = 0x" << imm << "u; fN = 0; fZ = " << (imm == 0) << ";";
                else if ((op & 0xf800u) == 0x2800u)
                    body << "addSetCond(regs[" << rd << "], ~0x" << imm << "u, 1);";
                else if ((op & 0xf800u) == 0x3000u)
                    body << "regs[" << rd << "] = addSetCond(regs[" << rd << "], 0x" << imm << "u, 0);";
                else if ((op & 0xf800u) == 0x3800u)
                    body << "regs[" << rd << "] = addSetCond(regs[" << rd << "], ~0x" << imm << "u, 1);";
                else if ((op & 0xfc00u) == 0x4000u) {
                    const unsigned dst = op & 7u, src = (op >> 3) & 7u, fn = (op >> 6) & 15u;
                    const char* operators[] = {"&", "^", nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                                               nullptr, nullptr, nullptr, nullptr, "|", "*", "& ~", nullptr};
                    if (operators[fn]) body << "regs[" << dst << "] = regs[" << dst << "] " << operators[fn]
                                             << " regs[" << src << "]; setNZ(regs[" << dst << "]);";
                    else if (fn == 15) body << "regs[" << dst << "] = ~regs[" << src << "]; setNZ(regs[" << dst << "]);";
                    else if (fn == 8) body << "setNZ(regs[" << dst << "] & regs[" << src << "]);";
                    else if (fn == 9) body << "regs[" << dst << "] = addSetCond(0, ~regs[" << src << "], 1);";
                    else if (fn == 10 || fn == 11) body << "addSetCond(regs[" << dst << "], " << (fn == 10 ? "~" : "")
                                                           << "regs[" << src << "], " << (fn == 10) << ");";
                    else if (fn == 5 || fn == 6) body << "regs[" << dst << "] = addSetCond(regs[" << dst << "], "
                                                          << (fn == 6 ? "~" : "") << "regs[" << src << "], fC);";
                    else if (fn >= 2 && fn <= 4) {
                        body << "{ uint32_t a = regs[" << dst << "], sh = regs[" << src << "] & 255u, r = a; ";
                        if (fn == 2) body << "if (sh) { if (sh < 32) { fC = (a >> (32 - sh)) & 1; r = a << sh; } else { fC = sh == 32 ? a & 1 : 0; r = 0; } } ";
                        if (fn == 3) body << "if (sh) { if (sh < 32) { fC = (a >> (sh - 1)) & 1; r = a >> sh; } else { fC = sh == 32 ? a >> 31 : 0; r = 0; } } ";
                        if (fn == 4) body << "if (sh) { if (sh < 32) { fC = ((uint32_t)((int32_t)a >> (sh - 1))) & 1; r = (uint32_t)((int32_t)a >> sh); } else { fC = a >> 31; r = (uint32_t)((int32_t)a >> 31); } } ";
                        body << "regs[" << dst << "] = r; setNZ(r); }";
                    } else if (fn == 7) {
                        body << "{ uint32_t a = regs[" << dst << "], sh = regs[" << src
                             << "] & 255u, r = a; if (sh) { sh &= 31; if (sh) r = (a >> sh) | (a << (32 - sh)); fC = r >> 31; } regs["
                             << dst << "] = r; setNZ(r); }";
                    }
                } else if ((op & 0xff00u) >= 0x4400u && (op & 0xff00u) <= 0x4600u) {
                    const unsigned dst = (op & 7u) | ((op >> 4) & 8u), src = (op >> 3) & 15u;
                    const unsigned kind = (op >> 8) & 3u;
                    const std::string pcval = "0x" + [&] { std::ostringstream o; o << std::hex << (pc + 4u); return o.str(); }() + "u";
                    auto operand = [&](unsigned r) {
                        return r == 15 ? pcval : "regs[" + std::to_string(r) + "]";
                    };
                    if (kind == 1) body << "addSetCond(" << operand(dst) << ", ~" << operand(src) << ", 1);";
                    else {
                        body << "{ uint32_t v = ";
                        if (kind == 0) body << operand(dst) << " + ";
                        body << operand(src) << "; ";
                        if (dst == 15) body << "BRANCH_LOCAL(v);"; else body << "regs[" << std::to_string(dst) << "] = v;";
                        body << " }";
                    }
                } else if ((op & 0xff00u) == 0x4700u) {
                    const unsigned src = (op >> 3) & 15u;
                    const std::string srcval = src == 15
                        ? "0x" + [&] { std::ostringstream o; o << std::hex << (pc + 4u); return o.str(); }() + "u"
                        : "regs[" + std::to_string(src) + "]";
                    body << "{ uint32_t to = " << srcval << "; ";
                    if (op & 0x80u) body << "if (T == TGT_POKITTO) { pk_blx(op); stepTicks = 0; cyc = 2; } else { regs[14] = 0x"
                                             << ((pc + 2u) | 1u) << "u; BRANCH(to); }";
                    else body << "BRANCH(to);";
                    body << " }";
                }
                else if ((op & 0xf800u) == 0x4800u)
                    body << "regs[" << rd << "] = LD32(0x" << (((pc + 4u) & ~3u) + imm * 4u) << "u); cyc = 2;";
                else if ((op & 0xf000u) == 0x5000u) {
                    const unsigned dst = op & 7u, src = (op >> 3) & 7u, index = (op >> 6) & 7u;
                    const unsigned kind = (op >> 9) & 7u;
                    static const unsigned bits[] = {32,16,8,8,32,16,8,16};
                    if (kind < 3) body << "ST" << std::dec << bits[kind] << std::hex << "(regs[" << src << "] + regs[" << index << "], regs[" << dst << "]);";
                    else {
                        body << "regs[" << dst << "] = ";
                        if (kind == 3 || kind == 7) body << "(uint32_t)(int32_t)(int" << std::dec << bits[kind] << "_t)" << std::hex;
                        body << "LD" << std::dec << bits[kind] << std::hex << "(regs[" << src << "] + regs[" << index << "]);";
                    }
                    body << " cyc = 2;";
                }
                else if ((op & 0xe000u) == 0x6000u || (op & 0xf000u) == 0x8000u) {
                    const unsigned dst = op & 7u, src = (op >> 3) & 7u;
                    const unsigned width = (op & 0xf000u) == 0x8000u ? 2u : (op & 0x1000u ? 1u : 4u);
                    const unsigned offset = ((op >> 6) & 31u) * width;
                    if (op & 0x800u) body << "regs[" << dst << "] = LD" << std::dec << width * 8u << std::hex
                                          << "(regs[" << src << "] + 0x" << offset << "u);";
                    else body << "ST" << std::dec << width * 8u << std::hex << "(regs[" << src
                              << "] + 0x" << offset << "u, regs[" << dst << "]);";
                    body << " cyc = 2;";
                } else if ((op & 0xf000u) == 0x9000u) {
                    if (op & 0x800u) body << "regs[" << rd << "] = LD32(regs[13] + 0x" << imm * 4u << "u);";
                    else body << "ST32(regs[13] + 0x" << imm * 4u << "u, regs[" << rd << "]);";
                    body << " cyc = 2;";
                } else if ((op & 0xf800u) == 0xa000u)
                    body << "regs[" << rd << "] = 0x" << (((pc + 4u) & ~3u) + imm * 4u) << "u;";
                else if ((op & 0xf800u) == 0xa800u)
                    body << "regs[" << rd << "] = regs[13] + 0x" << imm * 4u << "u;";
                else if ((op & 0xff00u) == 0xb000u)
                    body << "regs[13] " << (op & 0x80u ? "-= " : "+= ") << "0x" << ((op & 0x7fu) * 4u) << "u;";
                else if ((op & 0xff00u) == 0xb200u) {
                    const unsigned dst = op & 7u, src = (op >> 3) & 7u, kind = (op >> 6) & 3u;
                    static const char* cast[] = {"(uint32_t)(int32_t)(int16_t)", "(uint32_t)(int32_t)(int8_t)", "(uint16_t)", "(uint8_t)"};
                    body << "regs[" << dst << "] = " << cast[kind] << "regs[" << src << "];";
                } else if ((op & 0xff00u) == 0xba00u) {
                    const unsigned dst = op & 7u, src = (op >> 3) & 7u, kind = (op >> 6) & 3u;
                    if (kind == 2) continue;
                    if (kind == 0) body << "regs[" << dst << "] = __builtin_bswap32(regs[" << src << "]);";
                    else if (kind == 1) body << "{ uint32_t v = regs[" << src << "]; regs[" << dst << "] = ((v & 0xff00ff00u) >> 8) | ((v & 0x00ff00ffu) << 8); }";
                    else body << "{ uint32_t v = regs[" << src << "]; regs[" << dst << "] = (uint32_t)(int32_t)(int16_t)(uint16_t)(((v & 255u) << 8) | ((v >> 8) & 255u)); }";
                } else if ((op & 0xff00u) == 0xb600u) {
                    if ((op & 0xffefu) != 0xb662u) continue;
                    body << "primask = " << !!(op & 0x10u) << "; ";
                    if (!(op & 0x10u)) body << "irq_work();";
                }
                else if ((op & 0xfe00u) == 0xb400u) {
                    const unsigned list = (op & 0xffu) | ((op & 0x100u) << 6);
                    const unsigned n = __builtin_popcount(list);
                    body << "{ uint32_t a = regs[13] - 0x" << n * 4u << "u; regs[13] = a; stm_t(T, a, 0x"
                         << list << "u, 0x" << n << "u); cyc = 0x" << n + 1u << "u; }";
                } else if ((op & 0xfe00u) == 0xbc00u) {
                    const unsigned list = (op & 0xffu) | ((op & 0x100u) << 7);
                    const unsigned n = __builtin_popcount(list);
                    body << "{ uint32_t a = regs[13]; ldm_t(T, a, 0x" << list << "u, 0x" << n
                         << "u, &w); regs[13] = a + 0x" << n * 4u << "u; ";
                    if (op & 0x100u) body << "BRANCH(regs[15]); cyc = 0x" << n + 3u << "u;";
                    else body << "cyc = 0x" << n + 1u << "u;";
                    body << " }";
                } else if ((op & 0xf000u) == 0xc000u) {
                    const unsigned list = op & 255u, n = __builtin_popcount(list);
                    body << "{ uint32_t a = regs[" << rd << "]; ";
                    if (op & 0x800u) {
                        body << "ldm_t(T, a, 0x" << list << "u, 0x" << n << "u, &w); ";
                        if (!(list & (1u << rd))) body << "regs[" << rd << "] = a + 0x" << n * 4u << "u; ";
                    } else body << "stm_t(T, a, 0x" << list << "u, 0x" << n << "u); regs[" << rd << "] = a + 0x" << n * 4u << "u; ";
                    body << "cyc = 0x" << n + 1u << "u; }";
                } else if ((op & 0xf000u) == 0xd000u && ((op >> 8) & 15u) < 14u) {
                    static const char* conditions[] = {"fZ", "!fZ", "fC", "!fC", "fN", "!fN", "fV", "!fV",
                        "fC && !fZ", "!fC || fZ", "fN == fV", "fN != fV", "!fZ && fN == fV", "fZ || fN != fV"};
                    const uint32_t to = pc + 4u + uint32_t(int32_t(int8_t(op)) * 2);
                    /* ldr/ldrb/ldrh rt,[rn,#i]; cmp rt,#n; bcond back: a poll on
                     * a RAM word that only an event can change.  The runtime
                     * spends the wait up to the next event (gm0 idle_spin). */
                    std::string spin;
                    if (to + 4u == pc && pc - base >= 4u && to >= base && !ram_heads.count(pc)) {
                        const uint16_t ld = half(bytes, to - base), cmp = half(bytes, to + 2u - base);
                        const unsigned kind = ld & 0xf800u;
                        if ((kind == 0x6800u || kind == 0x7800u || kind == 0x8800u) &&
                            (cmp & 0xf800u) == 0x2800u && ((cmp >> 8) & 7u) == (ld & 7u) &&
                            m0::pattern_on("wait_event")) {
                            const unsigned imm5 = (ld >> 6) & 31u, scale = kind == 0x6800u ? 4u : kind == 0x8800u ? 2u : 1u;
                            arm::Poll poll;
                            poll.load(to, (ld >> 3) & 7u, ld & 7u, scale);
                            poll.instruction(to + 2, arm::Poll::reg(ld & 7u), arm::Poll::nzcv);
                            poll.branch(pc, to);
                            std::ostringstream address;
                            address << "idle_spin(0x" << std::hex << pc << "u, regs[" << std::dec << ((ld >> 3) & 7u)
                                    << "] + " << imm5 * scale << "u); ";
                            if (poll.stable()) spin = address.str();
                        }
                    }
                    if (spin.empty() && to >= base && m0::patterns::short_back_edge(pc, to, 40u) &&
                        m0::pattern_on("may_wait") && !ram_heads.count(pc)) {
                        /* a short loop with no store of its own (calls aside) */
                        bool stores = false;
                        for (uint32_t at = to; at < pc; at += 2) {
                            const uint16_t w = half(bytes, at - base);
                            if ((w & 0xe000u) == 0x6000u && !(w & 0x0800u)) stores = true;           /* STR/STRB */
                            if ((w & 0xf000u) == 0x8000u && !(w & 0x0800u)) stores = true;           /* STRH */
                            if ((w & 0xf000u) == 0x9000u && !(w & 0x0800u)) stores = true;           /* STR sp */
                            if ((w & 0xf000u) == 0x5000u && ((w >> 9) & 7u) < 3u) stores = true;    /* STR reg */
                            if ((w & 0xf800u) == 0xc000u || (w & 0xfe00u) == 0xb400u) stores = true; /* STM, PUSH */
                        }
                        if (!stores) spin = "loop_spin(0x" + [&] { std::ostringstream n; n << std::hex << pc; return n.str(); }() + "u); ";
                    }
                    body << "if (" << conditions[(op >> 8) & 15u] << ") { " << spin << "BRANCH(0x" << to << "u); }";
                }
                else if ((op & 0xf800u) == 0xe000u) {
                    const int32_t off = int32_t((op & 0x7ffu) << 21) >> 20;
                    body << "BRANCH(0x" << pc + 4u + uint32_t(off) << "u);";
                } else if ((op & 0xf800u) == 0xf000u && offset_of(pc) + 3u < bytes.size() &&
                           (half(bytes, offset_of(pc) + 2u) & 0xd000u) == 0xd000u) {
                    const uint16_t op2 = half(bytes, offset_of(pc) + 2u);
                    const uint32_t s = (op >> 10) & 1u;
                    const uint32_t i1 = !(((op2 >> 13) & 1u) ^ s), i2 = !(((op2 >> 11) & 1u) ^ s);
                    const uint32_t bits = (s << 24) | (i1 << 23) | (i2 << 22) |
                                          ((op & 0x3ffu) << 12) | ((op2 & 0x7ffu) << 1);
                    const uint32_t to = pc + 4u + uint32_t(int32_t(bits << 7) >> 7);
                    body << "if ((uint32_t)flash[pc + 2u] + ((uint32_t)flash[pc + 3u] << 8) != 0x"
                         << op2 << "u) break; regs[14] = 0x" << ((pc + 4u) | 1u)
                         << "u; BRANCH(0x" << to << "u); cyc = 3;";
                } else if ((op & 0xff00u) == 0xbf00u || (op & 0xff00u) == 0xbe00u) body << ";";
                else continue;
                bodies[pc] = {op, body.str()};
                std::ostringstream entry;
                entry << "case 0x" << std::hex << pc << "u: if (op == 0x" << op
                      << "u) { " << body.str() << " goto gm0_native_done; } break;\n";
                pages[pc & ~0xfffu] += entry.str();
                ++board_native;
            }
            code << "/* Generated ARMv6-M entries, partitioned by flash page. */\n";
            for (const auto& [page, entries] : pages) {
                code << "static __attribute__((noinline)) int gm0_page_" << std::hex << page
                     << "(int T, uint32_t pc, uint32_t op, uint32_t *waits, uint32_t *cycles) {\n"
                        "uint32_t w = *waits, cyc = *cycles; switch (pc) {\n" << entries
                     << "default: break; } return 0;\ngm0_native_done: *waits = w; *cycles = cyc; return 1;\n}\n";
                dispatch << "case 0x" << std::hex << page << "u: return gm0_page_" << page
                         << "(T, pc, op, waits, cycles);\n";
            }
            if (viewer && (!code || !dispatch)) { error = "Cannot write gm0 native entries"; return false; }
            if (!write_native_pages(source, bodies, base, bytes, error, system != SystemId::meta, ram_heads))
                return false;
        }
        {
            std::ofstream rom(source / "m0_rom.c");
            rom << "#include <stdint.h>\nconst uint32_t m0_rom_size = " << bytes.size()
                << "u;\nconst uint8_t m0_rom[] = {\n";
            for (size_t i = 0; i < bytes.size(); ++i) {
                rom << "0x" << std::hex << std::setw(2) << std::setfill('0') << unsigned(bytes[i]) << ',';
                if ((i & 15u) == 15u) rom << '\n';
            }
            rom << "\n};\n";
            if (!rom) { error = "Cannot write embedded M0+ firmware"; return false; }
        }
        if (viewer) {
            std::ofstream bundle(source / "gm0_bundle.h");
            bundle << "#include <stdint.h>\nextern const uint8_t m0_rom[" << bytes.size()
                   << "];\n#define gm0_bundle_data m0_rom\n#define gm0_bundle_name \"firmware.bin\"\n";
            if (!bundle) { error = "Cannot write embedded firmware declaration"; return false; }
        }
        {
            std::ofstream status(output / "native-status.txt");
            status << "compiled_flash_entries=" << compiled.size() << "\n"
                   << "board_native_entries=" << board_native << "\n"
                   << "dynamic_or_ram_entries=interpreter\n";
        }
        if (aka) {
            /* the AKA's PlatformIO project: the same sources, the ESP32 core and
             * the AKA's pins and panel driver beside them */
            const fs::path targets = runtime_dir.parent_path().parent_path();
            const fs::path platform = runtime_dir.parent_path() / "platform";
            const fs::path core = targets / "common/consoles/esp32", common = targets / "common/platform";
            const fs::path aka_dir = targets / "consoles/aka";
            auto copy = [&](const fs::path& from, const fs::path& to) {
                std::error_code copy_error;
                fs::create_directories(to.parent_path(), copy_error);
                fs::copy_file(from, to, fs::copy_options::overwrite_existing, copy_error);
                if (copy_error) { error = "Cannot copy " + from.string() + ": " + copy_error.message(); return false; }
                return true;
            };
            for (const fs::path& file : {core / "esp32_hw.cpp", core / "esp32_hw.h", core / "esp32_sd.cpp",
                                         aka_dir / "esp32_config.h", aka_dir / "aka_hw.cpp", aka_dir / "aka_hw.h",
                                         platform / "md_audio.h", targets / "common/runtime/m0_scale.h",
                                         targets / "meta/runtime/gbl_board.h"})
                if (!copy(file, source / file.filename())) return false;
            for (const char* name : {"m0_target.h", "m0_clock.h", "m0_lcd.h", "m0_menu.h", "m0_audio.h", "m0_sd.h"})
                if (!copy(common / name, source / name)) return false;
            if (!copy(aka_dir / "boards/gamebuino_aka.json", output / "boards/gamebuino_aka.json")) return false;
            std::ofstream(source / "gbl_config.h") << "#pragma once\n#define GBL_TARGET_POKITTO 0\n#define GBL_TARGET_AKA 1\n"
                                                      "#define GBL_GEN_VERSION \"0.2.9\"\n";
            std::ofstream(source / "gbl_profile.h") << "#pragma once\n#include \"gbl_board.h\"\n#define META_OVERCLOCK 0\n"
                                                       "#define META_AUDIO_DMA 0\n";
            std::ofstream(source / "md_config.h") << "#pragma once\n";
            for (const auto& entry : fs::directory_iterator(aka_dir)) {
                if (entry.path().extension() != ".in") continue;
                std::ifstream in(entry.path());
                std::string text((std::istreambuf_iterator<char>(in)), {});
                for (size_t at = text.find("@NAME@"); at != std::string::npos; at = text.find("@NAME@", at))
                    text.replace(at, 6, "m0game");
                if (entry.path().filename() == "platformio.ini.in") {
                    const std::string flags = "-Os -Wno-unused-label";
                    const size_t at = text.find(flags);
                    if (at != std::string::npos)
                        text.replace(at, flags.size(), "-O2 -Wno-unused-label -DM0_FLASH_BASE=0x4000u");
                }
                std::ofstream(output / entry.path().stem()) << text;
            }
        } else if (system == SystemId::meta) {
            std::ofstream cmake(output / "CMakeLists.txt");
            cmake << "cmake_minimum_required(VERSION 3.20)\nproject(m0_native C)\n"
                     "set(CMAKE_C_STANDARD 11)\n"
                     "file(GLOB M0_PAGES CONFIGURE_DEPENDS src/m0_native_page_*.c)\n"
                     "set_property(GLOBAL PROPERTY JOB_POOLS m0_compile=4)\n"
                     "add_library(m0_core STATIC src/m0_native.c ${M0_PAGES} src/m0_rom.c "
                     "src/m0_cpu.c src/m0_machine.c src/samd21.c src/m0_sdcard.c)\n"
                     "target_include_directories(m0_core PUBLIC src)\n"
                     "target_compile_definitions(m0_core PUBLIC M0_FLASH_BASE=0x4000u)\n"
                     "target_compile_options(m0_core PRIVATE -O2)\n"
                     "set_property(TARGET m0_core PROPERTY JOB_POOL_COMPILE m0_compile)\n"
                     "add_executable(m0_headless src/m0_pc.c)\n"
                     "target_compile_definitions(m0_headless PRIVATE M0_NO_SDL)\n"
                     "target_link_libraries(m0_headless PRIVATE m0_core m)\n"
                     "find_package(SDL2 QUIET)\n"
                     "if(SDL2_FOUND)\n"
                     "  add_executable(m0_firmware_pc src/m0_pc.c src/pc_frontend.c)\n"
                     "  if(WIN32)\n    target_link_libraries(m0_firmware_pc PRIVATE SDL2::SDL2main)\n  endif()\n"
                     "  target_link_libraries(m0_firmware_pc PRIVATE m0_core SDL2::SDL2 m)\n"
                     "endif()\n";
            if (!cmake) { error = "Cannot write M0+ native build"; return false; }
            project::PcProgram core; core.cstd = "gnu11";   // m0_partial_cov.h: readlink
            core.globs = {"src/m0_native_page_*.c"};
            core.sources = {"src/m0_native.c", "src/m0_rom.c", "src/m0_cpu.c", "src/m0_machine.c", "src/samd21.c", "src/m0_sdcard.c"};
            core.defines = {"M0_FLASH_BASE=0x4000u"}; core.olevel = "2";
            project::PcProgram headless = core, firmware = core;
            headless.exe = "m0_headless"; headless.sources.push_back("src/m0_pc.c"); headless.defines.push_back("M0_NO_SDL"); headless.sdl2 = false;
            firmware.exe = "m0_firmware_pc"; firmware.sources.push_back("src/m0_pc.c"); firmware.sources.push_back("src/pc_frontend.c");
            project::write_manifest(output, {headless, firmware});
        } else {
            std::ofstream cmake(output / "CMakeLists.txt");
            cmake << "cmake_minimum_required(VERSION 3.20)\nproject(m0_native C)\n"
                     "set(CMAKE_C_STANDARD 11)\n"
                     "file(GLOB M0_PAGES CONFIGURE_DEPENDS src/m0_native_page_*.c)\n"
                     "set_property(GLOBAL PROPERTY JOB_POOLS m0_compile=4)\n"
                     "add_library(m0_core STATIC src/m0_native.c ${M0_PAGES} src/m0_rom.c src/m0_cpu.c "
                     "src/m0_machine.c src/m0_machine_native.c src/lpc11u68.c src/m0_sdcard.c)\n"
                     "set_property(TARGET m0_core PROPERTY JOB_POOL_COMPILE m0_compile)\n"
                     "target_include_directories(m0_core PUBLIC src)\n"
                     "target_compile_options(m0_core PRIVATE -O2)\n"
                     "target_compile_definitions(m0_core PUBLIC M0_FLASH_BASE="
                  << (system == SystemId::meta ? "0x4000u" : "0u")
                  << (system == SystemId::pokitto ? " M0_RAM_BYTES=0x8000u" : "") << ")\n"
                  << "add_executable(m0_native_pc src/m0_native_host.c)\n"
                     "target_compile_definitions(m0_native_pc PRIVATE M0_NO_SDL)\n"
                     "target_link_libraries(m0_native_pc PRIVATE m0_core)\n"
                     "  target_compile_options(m0_native_pc PRIVATE -O2)\n"
                     "find_package(SDL2 QUIET)\n"
                     "if(SDL2_FOUND)\n"
                     "  add_executable(m0_firmware_pc src/m0_native_host.c src/pc_frontend.c)\n"
                     "  if(WIN32)\n    target_link_libraries(m0_firmware_pc PRIVATE SDL2::SDL2main)\n  endif()\n"
                     "  target_link_libraries(m0_firmware_pc PRIVATE m0_core SDL2::SDL2 m)\n"
                     "  target_compile_options(m0_firmware_pc PRIVATE -O2)\n"
                     "endif()\n";
            if (viewer)
                cmake << "find_package(ZLIB QUIET)\n"
                     "if(SDL2_FOUND AND ZLIB_FOUND)\n"
                     "  add_executable(m0_gm0_viewer src/gm0.c src/aka.c src/m0_rom.c)\n"
                     "  target_compile_options(m0_gm0_viewer PRIVATE -O2)\n"
                     "  target_compile_definitions(m0_gm0_viewer PRIVATE GM0_NATIVE_TRANSLATION GM0_EMBEDDED_GAME)\n"
                     "  if(WIN32)\n"
                     "    target_link_libraries(m0_gm0_viewer PRIVATE SDL2::SDL2main)\n"
                     "  endif()\n"
                     "  target_link_libraries(m0_gm0_viewer PRIVATE SDL2::SDL2 ZLIB::ZLIB m)\n"
                     "  add_executable(m0_board_test EXCLUDE_FROM_ALL src/gm0.c src/aka.c)\n"
                     "  target_compile_options(m0_board_test PRIVATE -O2)\n"
                     "  target_compile_definitions(m0_board_test PRIVATE GM0_NATIVE_TRANSLATION EMU_NODE_HEADLESS)\n"
                     "  target_link_libraries(m0_board_test PRIVATE SDL2::SDL2 ZLIB::ZLIB m)\n"
                     "endif()\n";
            if (!cmake) { error = "Cannot write M0+ native build"; return false; }
            project::PcProgram host; host.exe = "m0_native_pc"; host.olevel = "2"; host.cstd = "gnu11";
            host.sources = {"src/m0_native_host.c", "src/m0_native.c", "src/m0_rom.c", "src/m0_cpu.c",
                            "src/m0_machine.c", "src/m0_machine_native.c", "src/lpc11u68.c", "src/m0_sdcard.c"};
            host.globs = {"src/m0_native_page_*.c"}; host.sdl2 = false;
            host.defines = {std::string("M0_FLASH_BASE=") + (system == SystemId::meta ? "0x4000u" : "0u"),
};
            if (system == SystemId::pokitto) host.defines.push_back("M0_RAM_BYTES=0x8000u");
            project::PcProgram firmware = host;
            firmware.exe = "m0_firmware_pc"; firmware.sdl2 = true;
            firmware.sources.push_back("src/pc_frontend.c"); firmware.libs = {"m"};
            host.defines.push_back("M0_NO_SDL");
            project::PcProgram gm0; gm0.exe = "m0_gm0_viewer"; gm0.olevel = "2";
            gm0.sources = {"src/gm0.c", "src/aka.c", "src/m0_rom.c"};
            gm0.defines = {"GM0_NATIVE_TRANSLATION", "GM0_EMBEDDED_GAME"}; gm0.libs = {"z", "m"};
            if (viewer) project::write_manifest(output, {host, firmware, gm0});
            else project::write_manifest(output, {host, firmware});
        }
    }
    {
        std::ofstream project(marker);
        project << board << (aka ? "-aka\n" : "-pc\n");
        if (!project) { error = "Cannot write project marker"; return false; }
    }
    if (aka) {
        /* README.md came from the AKA template */
    } else if (system == SystemId::meta) {
        {
            std::ofstream launcher(output / "run.py");
            launcher << "#!/usr/bin/env python3\n"
                        "\"\"\"Run the recompiled firmware (window with SDL2, or headless with --frames).\"\"\"\n"
                        "import subprocess\nimport sys\nfrom pathlib import Path\n\n"
                        "root = Path(__file__).resolve().parent\n"
                        "for name in ('m0_firmware_pc', 'm0_headless'):\n"
                        "    exe = root / 'build' / name\n"
                        "    if exe.is_file():\n"
                        "        sys.exit(subprocess.call([str(exe), *sys.argv[1:]], cwd=root))\n"
                        "sys.exit('build this project first: cmake -G Ninja -S . -B build && ninja -C build')\n";
            if (!launcher) { error = "Cannot write PC launcher"; return false; }
        }
        std::ofstream readme(output / "README.md");
        readme << "# meta firmware on PC (recompiled, no emulator)\n\n"
                  "The Thumb code of `firmware.bin` is translated to C at generation "
                  "(`src/m0_native_page_*.c`, the same cycles and side effects as the "
                  "fallback interpreter `m0_cpu.c`); code the coverage did not hold "
                  "(RAM code, unprofiled paths) runs in that interpreter. `samd21.c` is "
                  "the board: TC4/TC5, DMAC, SERCOM4 (ST7735 and pad), PORT, DAC, with "
                  "`m0_machine.c` for SysTick and the NVIC. Poll loops whose value only "
                  "an event changes (load, compare, branch back) are spent up to the next "
                  "event.\n\n"
                  "```sh\ncmake -G Ninja -S . -B build && ninja -C build\n"
                  "build/m0_firmware_pc                  # common m0boy window: arrows, J=A K=B U=menu I=home, pads;\n"
                  "                                      # F5 snapshot, F8 filter, F10 scale, F11 full screen, F12\n"
                  "build/m0_headless --frames 600 --ppm out.ppm --wav out.wav\n```\n\n"
                  "Headless runs print `run_hash`, `image_hash` and `audio_hash`; "
                  "`--interp` runs the interpreter only and must print the same line.\n\n"
                  "## Profile\n\n"
                  "```sh\nbuild/m0_headless --frames 3000 --random 1 --profile p1   # p1.cov p1.mmio p1.hot\n"
                  "m0recomp firmware.bin --system meta --target pc --coverage p1.cov -o <project>\n```\n\n"
                  "`.cov` is the executed code (what a regeneration translates), `.mmio` the "
                  "register accesses (`UNMODELLED-READ`: a register the board answers 0 for "
                  "without a model), `.hot` the instructions that spend the most cycles. "
                  "## Card and saves\n\n"
                  "`--sd card.img` (or a bare file name) puts a raw card image in the slot, "
                  "written in place; `--flash save.bin` keeps what the firmware writes to "
                  "its own flash.\n";
        if (!readme) { error = "Cannot write PC README"; return false; }
    } else {
        const bool viewer = !runtime_dir.empty() && fs::exists(output / "src" / "gm0.c") &&
                            fs::exists(runtime_dir.parent_path() / "gm0" / "gm0.c");
        {
            std::ofstream launcher(output / "run.py");
            if (viewer)
                launcher << "#!/usr/bin/env python3\n"
                            "\"\"\"Run the embedded firmware in the integrated gm0 board emulator.\"\"\"\n"
                            "import os\nimport shutil\nimport subprocess\nimport sys\n"
                            "from pathlib import Path\n\n"
                            "root = Path(__file__).resolve().parent\n"
                            "local = root / 'build' / 'm0_gm0_viewer'\n"
                            "gm0 = os.environ.get('GM0') or (str(local) if local.is_file() else shutil.which('gm0'))\n"
                            "if not gm0:\n"
                            "    sys.exit('build this project with CMake/Ninja (SDL2 and zlib required), or set GM0=/path/to/gm0')\n"
                            "args = [gm0]\n"
                            "if Path(gm0).resolve() != local.resolve():\n"
                            "    args.append(str(root / 'firmware.bin'))\n"
                            "sys.exit(subprocess.call([*args, "
                         << "'--target', '" << board << "', *sys.argv[1:]], cwd=root))\n";
            else
                launcher << "#!/usr/bin/env python3\n"
                            "\"\"\"Run the recompiled firmware (headless).\"\"\"\n"
                            "import subprocess\nimport sys\nfrom pathlib import Path\n\n"
                            "root = Path(__file__).resolve().parent\n"
                            "exe = root / 'build' / 'm0_native_pc'\n"
                            "if not exe.is_file():\n"
                            "    sys.exit('build this project first: cmake -G Ninja -S . -B build && ninja -C build')\n"
                            "sys.exit(subprocess.call([str(exe), *sys.argv[1:]], cwd=root))\n";
            if (!launcher) { error = "Cannot write PC launcher"; return false; }
        }
        std::ofstream readme(output / "README.md");
        readme << "# " << board << " firmware on PC\n\n"
                  "The recompiled program: the translated Thumb code "
                  "(`src/m0_native_page_*.c`), the fallback interpreter `m0_cpu.c` and the "
                  "LPC11U68 board `lpc11u68.c` (SRAM banks, GPIO and pad, CT32B timers, PLL, "
                  "DMA, SD card, IAP flash and EEPROM, panel, DAC, SysTick, NVIC).\n\n"
                  "```sh\ncmake -G Ninja -S . -B build && ninja -C build\n"
                  "build/m0_firmware_pc --sd card.img     # common m0boy window: arrows, J=A K=B U=C I=D, pads;\n"
                  "                                       # F5 snapshot, F8 filter, F10 scale, F11 full screen\n"
                  "build/m0_native_pc --frames 600 --ppm out.ppm --wav out.wav   # no window\n"
                  "build/m0_native_pc --steps 100000      # --interp must print the same line\n```\n\n"
                  "`--eeprom FILE` and `--flash FILE` keep what the firmware writes; "
                  "`--input pad.txt` holds \"frame mask\" lines, mask in hex.\n\n";
        if (viewer)
            readme << "## The gm0 viewer\n\n"
                      "`run.py` starts `m0_gm0_viewer`, the integrated gm0 board emulator (MIT, "
                      "third-party notices in `GM0-LICENSE`; SDL2 and zlib required). It is a "
                      "separate machine model, not a reference for the recompiled program. It "
                      "keeps what the common board lacks: a card made from a directory and the "
                      "loader services:\n\n"
                      "```sh\npython3 run.py [card.img or card/] [gm0 options]\n```\n\n"
                      "Pass `--target " << board << "` when running it directly. The raw `.bin` has "
                      "no card contents; a Pokitto loader `.pop` was converted to its "
                      "firmware image. `M0_INTERP=1` makes it interpret everything.\n";
        if (!readme) { error = "Cannot write PC README"; return false; }
    }
    error.clear();
    return true;
}
}
