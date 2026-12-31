#pragma once
// SH-2 to C for the port build (SATURN_PORT): the game's operations and memory accesses, nothing of the CPU's
// micro-timing.  One C function per region, a set of basic blocks tied by direct branches: SH-2 registers are the
// context's, branches are gotos, calls are C calls.  Time advances once per block (`left -= n`).
// The input is deepeel Saturn coverage v1 (PC in @, 16 bytes in two ~ tokens), optionally with entry flags: addresses the
// port had to enter through its interpreter.  Several rows may give the same address (overlays): the rows are
// sorted into consistent images, and an address may then belong to several regions; the runtime picks the one
// whose bytes are in memory (saturn_port_core.h).
// A `saturn-edits-v1` file among the profiles changes what some instructions of one game do in the port: a wider field
// of view, for one.  Lines `pc opcode C code`, `@` is the instruction itself; `#` starts a comment.
#include "m0boy/pattern_loop.h"
#include "saturn_code.h"
#include "saturn_dsp.h"
#include <cstdlib>
#include <array>
#include <functional>
#include <unordered_map>

namespace saturn_port {

using saturn_code::Row;

constexpr const char* edits_header = "saturn-edits-v1";
struct Edit { uint16_t op; std::string code; };   // `op`: another overlay may have other code there

namespace detail {
// An instruction of an image: `length` says how many of `code` are bytes of the disc file (16 elsewhere).
struct Insn { uint16_t op = 0; uint64_t hits = 0; uint8_t code[16] = {}; uint8_t length = 16; };
using Image = std::map<uint32_t, Insn>;
}  // namespace detail

// The code deepeel found in one file of the disc (`deepeel saturn static`): a file is a coherent piece of memory, one
// image, so that two overlays that look alike are never confused.
struct DiscFile {
    detail::Image code;
    std::set<uint32_t> heads;   // addresses reached by something else than the previous instruction or a branch
};

// The third ~ token of a disc line: file number (from 1), bytes of the 16 inside the file, a mark for the forms the
// program writes over itself.
constexpr uint64_t disc_written = 1ull << 40;

struct Profile {
    std::vector<Row> rows;
    std::vector<unsigned> again;  // for each row, how many earlier files already had its instruction
    std::map<std::string, std::pair<unsigned, unsigned>> known;   // instruction: the files that had it, the last of them
    unsigned files = 0;
    std::set<uint32_t> entries;   // forced block heads
    std::set<saturn_dsp::Program> dsp;   // `D` rows: programs of the effect DSP
    std::vector<Row> sound;       // `M` rows: instructions of the sound 68000, addresses in the sound RAM (saturn_sound.h)
    std::map<uint32_t, Edit> edits;
    std::vector<DiscFile> disc;            // the code files of the disc: one image each
    std::vector<Row> written;              // what the files write over themselves (add_written)
    std::vector<std::vector<uint8_t>> drivers;   // the sound drivers of the disc, whole
    std::vector<std::set<uint32_t>> driver_heads;
};

// Adds a profile file (its header line included) to `profile`.
inline void read(std::istream& in, Profile& profile, std::string& error) {
    std::string line;
    // a file just created: nothing to add yet
    if (!std::getline(in, line) || m0boy::deepeel::torn_cov_line(in, line)) return;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line == edits_header) {
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            std::istringstream words(line);
            std::string first, code;
            uint32_t pc, op;
            if (!(words >> first) || first[0] == '#') continue;
            words.clear();
            words.str(line);
            if (!(words >> std::hex >> pc >> op) || op > 0xffff || !std::getline(words >> std::ws, code)) { error = "invalid edit " + line; return; }
            if (saturn_decode((uint16_t)op).kind != SATURN_SEQ) { error = "an edit cannot replace a branch: " + line; return; }
            if (!profile.edits.insert({pc, {(uint16_t)op, code}}).second) { error = "two edits of one instruction: " + line; return; }
        }
        return;
    }
    profile.files++;
    if (!saturn_code::is_profile_header(line)) { error = "the first line is not a deepeel Saturn coverage v1 header"; return; }
    // the file numbers of this profile's disc lines follow those of the earlier ones
    const size_t first_disc = profile.disc.size(), first_driver = profile.drivers.size();
    size_t rows = 0;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (m0boy::deepeel::torn_cov_line(in, line) || line.empty() || line[0] == '#') continue;
        m0boy::deepeel::CovLine l;
        if (!m0boy::deepeel::parse_cov_line(line, l)) { error = "invalid line " + line; return; }
        const uint32_t pc = saturn_code::line_pc(l);
        if (l.flags & saturn_code::kSaturnOpcode) continue;
        if ((l.flags & m0boy::deepeel::kData) && (l.flags & saturn_code::kSaturnDsp)) {
            if (l.context.size() != 128) { error = "invalid effect program line"; return; }
            saturn_dsp::Program program;
            for (unsigned w = 0; w < 128; w++)
                for (unsigned k = 0; k < 8; k++) program[w * 8 + k] = (uint8_t)(l.context[w] >> (8u * (7u - k)));
            profile.dsp.insert(program);
            continue;
        }
        if ((l.flags & m0boy::deepeel::kData) && (l.flags & saturn_code::kSaturnSound) && !l.context.empty()) {
            const size_t file = (size_t)(l.context[0] & 0xffffffffu), at = l.at();
            if (!file || file > 4096 || l.run > 1024 || at + l.run > 0x80000 || l.context.size() != 1 + (l.run + 7) / 8) { error = "invalid sound driver line"; return; }
            const size_t k = first_driver + file - 1;
            if (k >= profile.drivers.size()) { profile.drivers.resize(k + 1); profile.driver_heads.resize(k + 1); }
            auto& image = profile.drivers[k];
            if (image.size() < at + l.run) image.resize(at + l.run);
            for (unsigned b = 0; b < l.run; b++) image[at + b] = (uint8_t)(l.context[1 + b / 8] >> (8u * (7u - b % 8)));
            continue;
        }
        if (l.context.size() == 3) {   // a line of the static analysis of the disc
            const uint64_t mark = l.context[2];
            const size_t file = (size_t)(mark & 0xffffffffu), length = (size_t)(mark >> 32 & 31u);
            l.context.pop_back();
            Row row;
            row.pc = pc;
            row.hits = l.flags & m0boy::deepeel::kExecuted ? l.hits : 0;
            if (!file || file > 65536 || !saturn_code::code_tokens(l, row.code)) { error = "invalid disc line " + line; return; }
            if (l.flags & saturn_code::kSaturnSound) {
                if (first_driver + file > profile.driver_heads.size()) { error = "a sound head before its driver: " + line; return; }
                profile.driver_heads[first_driver + file - 1].insert(pc);
            } else if (mark & disc_written) {
                row.hits = l.hits;
                profile.written.push_back(row);
            } else {
                const size_t k = first_disc + file - 1;
                if (k >= profile.disc.size()) profile.disc.resize(k + 1);
                detail::Insn& insn = profile.disc[k].code[pc];
                insn.op = (uint16_t)(row.code[0] << 8 | row.code[1]);
                insn.hits = row.hits;
                insn.length = (uint8_t)std::min<size_t>(length, 16);
                std::copy_n(row.code, 16, insn.code);
                if (l.flags & m0boy::deepeel::kEntered) profile.disc[k].heads.insert(pc);
            }
            continue;
        }
        if (l.flags & m0boy::deepeel::kEntered) {
            profile.entries.insert(pc);
            if (l.context.empty()) continue;
        }
        if (l.flags & m0boy::deepeel::kData) { error = "invalid data line " + line; return; }
        if (l.context.empty()) { error = "invalid line " + line; return; }
        if (!(l.flags & m0boy::deepeel::kStart)) { error = "line has no instruction start mark: " + line; return; }
        Row row;
        row.pc = pc;
        row.hits = l.hits;
        if (!saturn_code::code_tokens(l, row.code)) { error = "invalid line " + line; return; }
        if (l.flags & saturn_code::kSaturnSound) {
            profile.sound.push_back(row);
            continue;
        }
        // the address and four words: what follows may be data
        std::string key(reinterpret_cast<const char*>(&row.pc), sizeof row.pc);
        key.append(reinterpret_cast<const char*>(row.code), 8);
        auto& [times, last] = profile.known[key];
        if (last != profile.files) { times++; last = profile.files; }
        rows++;
        profile.rows.push_back(row);
        profile.again.push_back(times - 1);
    }
    if (!rows && (profile.disc.size() > first_disc || profile.drivers.size() > first_driver)) profile.files--;   // no session
}

// What the programs of the disc write over themselves, as if a session had seen it run: rows of the other forms.  Once,
// after the profiles are read.
inline void add_written(Profile& profile) {
    for (const Row& row : profile.written) {
        if (row.pc & 1u) continue;
        if (std::any_of(profile.rows.begin(), profile.rows.end(), [&](const Row& r) { return r.pc == row.pc && std::equal(r.code, r.code + 2, row.code); })) continue;
        profile.rows.push_back(row);
        profile.again.push_back(0);
        profile.files = std::max(profile.files, 1u);
    }
}

namespace detail {

constexpr size_t max_region = 1200;     // instructions
constexpr size_t part_size = 6000;      // instructions per translation unit

// Unlike the runs of saturn_code.h, regions hold the bytes they were written from: the code the BIOS keeps where the HLE
// has its services is told from them by its bytes.
inline bool excluded(uint32_t pc) { return pc & 1u; }
inline bool in_rom(uint32_t pc) { return (pc & ~0x20000000u) < 0x80000u; }   // the BIOS, cached or not

inline unsigned word(const uint8_t* p) { return p[0] << 8 | p[1]; }

// The instructions the game writes over while it runs (`profile` has the same address with other opcodes and the same
// words after it).  They are matched apart from the code around them, which stays valid whatever they hold.
struct Patches {
    std::map<uint32_t, std::set<uint16_t>> any;   // sequential in every form: the generated code picks the form in memory
    std::set<uint32_t> split;                     // a branch in one form: each form is a region of its own
    bool at(uint32_t pc) const { return any.count(pc) || split.count(pc); }
};

inline bool consistent(const Image& image, const Patches& patches, uint32_t pc, const Row& row) {
    for (int d = -7; d <= 7; d++) {
        const auto it = image.find(pc + 2 * d);
        if (it == image.end()) continue;
        const auto forms = patches.any.find(pc + 2 * d);
        if (d ? forms != patches.any.end() || patches.split.count(pc + 2 * d) != 0
              : forms != patches.any.end() && forms->second.count((uint16_t)word(row.code)) && forms->second.count(it->second.op)) continue;
        if (d >= 0 ? word(row.code + 2 * d) != it->second.op : word(it->second.code - 2 * d) != word(row.code)) return false;
    }
    return true;
}

// Two overlays without a common address can fall in one image and be tied by a branch that means nothing: such a
// region is never whole in memory.  A build reports its instructions again, and an instruction a later file repeats
// (`level` times) is translated once more, in images of its own.
inline bool on_disc(const Profile& profile, const Patches& patches, const Row& row);
inline std::vector<Image> images(const Profile& profile, const Patches& patches, unsigned level) {
    // For a build that only explores (SATURN_PORT_AGAIN=1): a disc region the game no longer matches leaves such a row
    // interpreted for ever.  A game build keeps one translation: the second one changes how NiGHTS plays its film.
    static const bool translate_again = std::getenv("SATURN_PORT_AGAIN") != nullptr;
    std::vector<Row> rows;
    for (size_t k = 0; k < profile.rows.size(); k++)
        if (profile.again[k] == level && ((level && translate_again) || !on_disc(profile, patches, profile.rows[k]))) rows.push_back(profile.rows[k]);
    std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.pc < b.pc; });
    std::vector<Image> out;
    size_t last = 0;   // the image of the previous row first: an overlay stays in one piece
    for (const Row& row : rows) {
        if (excluded(row.pc)) continue;
        bool placed = false;
        for (size_t k = 0; k <= out.size() && !placed; k++) {
            const size_t i = k == 0 ? last : k - 1;
            if (i >= out.size() || !consistent(out[i], patches, row.pc, row)) continue;
            Insn& insn = out[i][row.pc];
            insn.op = (uint16_t)word(row.code);
            insn.hits += row.hits;
            std::copy(row.code, row.code + 16, insn.code);
            last = i;
            placed = true;
        }
        if (!placed) {
            out.emplace_back();
            Insn& insn = out.back()[row.pc];
            insn.op = (uint16_t)word(row.code);
            insn.hits = row.hits;
            std::copy(row.code, row.code + 16, insn.code);
            last = out.size() - 1;
        }
    }
    return out;
}

// Whether a disc file already has the instruction of a row, the ones the game writes over aside.
inline bool on_disc(const Profile& profile, const Patches& patches, const Row& row) {
    for (const auto& f : profile.disc) {
        const auto insn = f.code.find(row.pc);
        if (insn == f.code.end()) continue;
        bool same = true;
        for (uint32_t k = 0; k < 4 && same && 2 * k + 2 <= insn->second.length; k++) {
            const unsigned op = word(row.code + 2 * k), on = word(insn->second.code + 2 * k);
            if (on == op) continue;
            const auto forms = patches.any.find(row.pc + 2 * k);
            same = forms != patches.any.end() && forms->second.count((uint16_t)op) && forms->second.count((uint16_t)on);
        }
        if (same) return true;
    }
    return false;
}

struct Block {
    uint32_t pc = 0, end = 0;        // end: past the last instruction (the slot included)
    std::vector<uint32_t> body;      // the sequential instructions
    uint32_t branch = 0;             // the control transfer that ends it, 0 when none
    std::vector<uint32_t> next;      // direct successors (the fall through last)
    uint64_t hits = 0;
};

struct Region {
    size_t image = 0;
    std::vector<uint32_t> blocks;
    size_t size = 0;
    uint64_t hits = 0;
};

inline int32_t sext(unsigned value, unsigned bits) { return (int32_t)(value << (32 - bits)) >> (32 - bits); }

// Whether a sequential opcode takes its operand from the PC (illegal to move away from its own address).
inline bool pc_relative(unsigned op) { return (op >> 12) == 9 || (op >> 12) == 13 || (op >> 8) == 0xc7; }
// Instructions after which an interrupt may become acceptable: LDC Rn,SR and LDC.L @Rn+,SR.
inline bool writes_sr(unsigned op) { return (op & 0xf0ff) == 0x400e || (op & 0xf0ff) == 0x4007; }

inline Patches find_patches(const Profile& profile) {
    // Two files of the disc that look alike are two overlays: only words that no file has show that the game wrote them.
    std::map<uint32_t, std::set<std::array<uint16_t, 8>>> seen, stored;
    const auto add = [](auto& seen, uint32_t pc, const uint8_t* code) {
        std::array<uint16_t, 8> w;
        for (size_t k = 0; k < 8; k++) w[k] = (uint16_t)word(code + 2 * k);
        seen[pc].insert(w);
    };
    for (const Row& row : profile.rows) if (!excluded(row.pc)) add(seen, row.pc, row.code);
    for (const auto& f : profile.disc) for (const auto& [pc, insn] : f.code) if (seen.count(pc) && insn.length == 16) {
        add(seen, pc, insn.code);
        add(stored, pc, insn.code);
    }
    const auto delayed = [&](uint32_t pc) {   // a delay slot belongs to its branch
        const auto it = seen.find(pc);
        if (it != seen.end()) for (const auto& w : it->second) if (saturn_decode(w[0]).delay) return true;
        return false;
    };
    Patches out;
    for (const auto& [pc, forms] : seen) {
        std::set<uint16_t> ops;
        const auto& files = stored[pc];
        for (auto a = forms.begin(); a != forms.end(); ++a) for (auto b = std::next(a); b != forms.end(); ++b) {
            if ((*a)[0] == (*b)[0] || (ops.count((*a)[0]) && ops.count((*b)[0]))) continue;
            if (files.count(*a) && files.count(*b)) continue;
            unsigned same = 0;
            for (size_t k = 1; k < 8; k++) same += (*a)[k] == (*b)[k];
            if (same >= 4) { ops.insert((*a)[0]); ops.insert((*b)[0]); }
        }
        if (ops.size() < 2 || ops.size() > 16 || delayed(pc - 2)) continue;
        bool sequential = true;
        for (uint16_t op : ops) sequential &= saturn_decode(op).kind == SATURN_SEQ && !writes_sr(op);
        if (sequential) out.any.emplace(pc, std::move(ops));
        else out.split.insert(pc);
    }
    return out;
}

// The patches that concern an image: another overlay may have other code at the same address.
inline Patches patches_of(const Patches& patches, const Image& image) {
    Patches out;
    out.split = patches.split;
    for (const auto& [pc, forms] : patches.any) {
        const auto it = image.find(pc);
        if (it != image.end() && forms.count(it->second.op)) out.any.emplace(pc, forms);
    }
    return out;
}

inline bool terminal(const SaturnInsn& i) { return i.kind != SATURN_SEQ; }

// The delay slot of the branch at `pc`, or nullptr when the branch cannot be translated.
inline const Insn* slot_of(const Image& image, uint32_t pc, const Insn& insn) {
    (void)insn;
    const auto it = image.find(pc + 2);
    uint16_t op;
    static thread_local Insn synthetic;
    if (it != image.end()) return saturn_decode(it->second.op).kind == SATURN_SEQ && !pc_relative(it->second.op) && !writes_sr(it->second.op) ? &it->second : nullptr;
    op = (uint16_t)word(insn.code + 2);   // the profile rows carry the bytes that follow
    if (saturn_decode(op).kind != SATURN_SEQ || pc_relative(op) || writes_sr(op)) return nullptr;
    synthetic = Insn{};
    synthetic.op = op;
    return &synthetic;
}

inline std::set<uint32_t> leaders(const Image& image, const Patches& patches, const std::set<uint32_t>& forced) {
    std::set<uint32_t> out;
    const Insn* before = nullptr;
    uint32_t before_pc = 0;
    for (const auto& [pc, insn] : image) {
        const SaturnInsn i = saturn_decode(insn.op);
        // a ladder of the same shift is entered in its middle by a computed jump
        const auto up = image.find(pc - 4);
        if (before && before_pc + 2 == pc && (insn.op >> 12) == 4 && before->op == insn.op && up != image.end() && up->second.op == insn.op) out.insert(pc);
        if (!before || before_pc + 2 != pc || forced.count(pc) || patches.at(pc) || patches.any.count(before_pc)) out.insert(pc);
        else {
            const uint64_t a = before->hits, b = insn.hits, diff = a > b ? a - b : b - a;
            if (diff > 2 && diff * 200 > std::max(a, b)) out.insert(pc);   // another path joins or leaves here
            if (writes_sr(before->op)) out.insert(pc);
        }
        if (i.kind == SATURN_BRANCH || i.kind == SATURN_CONDITIONAL || (i.kind == SATURN_CALL && (insn.op >> 12) == 11)) {
            const uint32_t target = pc + 4 + i.displacement;
            if (image.count(target)) out.insert(target);
        }
        if (terminal(i)) {
            const uint32_t after = pc + (i.delay ? 4 : 2);
            if (image.count(after)) out.insert(after);
        }
        before = &insn;
        before_pc = pc;
    }
    return out;
}

inline std::map<uint32_t, Block> blocks(const Image& image, const std::set<uint32_t>& heads) {
    std::map<uint32_t, Block> out;
    for (uint32_t head : heads) {
        Block b;
        b.pc = head;
        uint32_t pc = head;
        for (;;) {
            const auto it = image.find(pc);
            if (it == image.end()) break;                         // leaves to an address without code
            if (pc != head && heads.count(pc)) { b.next.push_back(pc); break; }
            const SaturnInsn i = saturn_decode(it->second.op);
            b.hits = std::max(b.hits, it->second.hits);
            if (i.kind == SATURN_SEQ) {
                b.body.push_back(pc);
                pc += 2;
                if (writes_sr(it->second.op)) { if (heads.count(pc)) b.next.push_back(pc); break; }
                continue;
            }
            if (i.kind == SATURN_INVALID || i.kind == SATURN_HALT || i.kind == SATURN_TRAP) break;
            if (i.delay && !slot_of(image, pc, it->second)) break;
            b.branch = pc;
            pc += i.delay ? 4 : 2;
            if (i.kind == SATURN_BRANCH || i.kind == SATURN_CONDITIONAL) {
                const uint32_t target = b.branch + 4 + i.displacement;
                if (heads.count(target)) b.next.push_back(target);
            }
            if ((i.kind == SATURN_CONDITIONAL || i.kind == SATURN_CALL) && heads.count(pc)) b.next.push_back(pc);
            break;
        }
        b.end = pc;
        if (!b.body.empty() || b.branch) out.emplace(head, std::move(b));
    }
    return out;
}

// Regions: blocks joined by their direct edges, in address order, up to max_region instructions.
inline std::vector<Region> regions(size_t image, const Patches& patches, const std::map<uint32_t, Block>& all,
                                   const std::set<uint32_t>& cuts) {
    std::map<uint32_t, uint32_t> parent;
    std::map<uint32_t, size_t> size;
    for (const auto& [pc, b] : all) { parent[pc] = pc; size[pc] = b.body.size() + (b.branch ? 2 : 0); }
    std::function<uint32_t(uint32_t)> root = [&](uint32_t pc) {
        while (parent[pc] != pc) pc = parent[pc] = parent[parent[pc]];
        return pc;
    };
    std::vector<std::pair<uint32_t, std::pair<uint32_t, uint32_t>>> edges;
    for (const auto& [pc, b] : all) for (uint32_t n : b.next) if (all.count(n) && !patches.split.count(pc) && !patches.split.count(n)) edges.push_back({n > pc ? n - pc : pc - n, {pc, n}});
    std::sort(edges.begin(), edges.end());   // the short edges first: loops stay whole
    // A region answers only while all its bytes are in memory, and games reuse the memory next to code that goes on
    // running: nothing is merged across an address a run reported as not answered.
    const auto across = [&](uint32_t a, uint32_t b) { const auto it = cuts.upper_bound(std::min(a, b)); return it != cuts.end() && *it <= std::max(a, b); };
    for (const auto& e : edges) {
        if (e.second.second != all.at(e.second.first).end && across(e.second.first, e.second.second)) continue;   // jumps only: a fall through stays whole
        const uint32_t a = root(e.second.first), b = root(e.second.second);
        if (a == b || size[a] + size[b] > max_region) continue;
        parent[std::max(a, b)] = std::min(a, b);
        size[std::min(a, b)] += size[std::max(a, b)];
    }
    std::map<uint32_t, Region> grouped;
    for (const auto& [pc, b] : all) {
        Region& r = grouped[root(pc)];
        r.image = image;
        r.blocks.push_back(pc);
        r.size += b.body.size() + (b.branch ? 2 : 0);
        r.hits += b.hits;
    }
    std::vector<Region> out;
    for (auto& [pc, r] : grouped) out.push_back(std::move(r));
    return out;
}

// ---- one instruction ---------------------------------------------------------------------------------------------

enum : uint32_t { MACH = 1u << 16, MACL = 1u << 17, PR = 1u << 18, GBR = 1u << 19, T = 1u << 20, QM = 1u << 21 };

struct Use { uint32_t reads = 0, writes = 0; bool load = false, store = false; };

// The registers of a sequential opcode (bits 0-15 the GPRs) and its accesses.
inline Use use(unsigned op) {
    Use u;
    const unsigned n = (op >> 8) & 15, m = (op >> 4) & 15, low = op & 15;
    const uint32_t N = 1u << n, M = 1u << m, R0 = 1;
    const uint32_t special[3] = {MACH, MACL, PR}, control[3] = {0, GBR, 0};
    const auto rw = [&u](uint32_t r, uint32_t w) { u.reads |= r; u.writes |= w; };
    switch (op >> 12) {
    case 0:
        switch (low) {
        case 2: rw(m == 0 ? T | QM : control[m], N); break;
        case 10: rw(special[m], N); break;
        case 4: case 5: case 6: rw(N | M | R0, 0); u.store = true; break;
        case 7: rw(N | M, MACL); break;
        case 8: rw(0, op == 0x0028 ? MACH | MACL : T); break;
        case 9: if (op == 0x0019) rw(0, T | QM); else if (m == 2) rw(T, N); break;
        case 12: case 13: case 14: rw(M | R0, N); u.load = true; break;
        case 15: rw(N | M | MACH | MACL, N | M | MACH | MACL); u.load = true; break;
        }
        break;
    case 1: rw(N | M, 0); u.store = true; break;
    case 2:
        switch (low) {
        case 0: case 1: case 2: rw(N | M, 0); u.store = true; break;
        case 4: case 5: case 6: rw(N | M, N); u.store = true; break;
        case 7: rw(N | M, T | QM); break;
        case 8: case 12: rw(N | M, T); break;
        case 9: case 10: case 11: case 13: rw(N | M, N); break;
        case 14: case 15: rw(N | M, MACL); break;
        }
        break;
    case 3:
        switch (low) {
        case 0: case 2: case 3: case 6: case 7: rw(N | M, T); break;
        case 4: rw(N | M | T | QM, N | T | QM); break;
        case 5: case 13: rw(N | M, MACH | MACL); break;
        case 8: case 12: rw(N | M, N); break;
        case 10: case 14: rw(N | M | T, N | T); break;
        case 11: case 15: rw(N | M, N | T); break;
        }
        break;
    case 4:
        switch (op & 255) {
        case 0x00: case 0x20: case 0x01: case 0x21: case 0x04: case 0x05: case 0x10: rw(N, N | T); break;
        case 0x24: case 0x25: rw(N | T, N | T); break;
        case 0x08: case 0x09: case 0x18: case 0x19: case 0x28: case 0x29: rw(N, N); break;
        case 0x11: case 0x15: rw(N, T); break;
        case 0x1b: rw(N, T); u.load = u.store = true; break;
        default:
            switch (low) {
            case 2: rw(N | special[m], N); u.store = true; break;
            case 3: rw(N | (m == 0 ? T | QM : control[m]), N); u.store = true; break;
            case 6: rw(N, N | special[m]); u.load = true; break;
            case 7: rw(N, N | (m == 0 ? T | QM : control[m])); u.load = true; break;
            case 10: rw(N, special[m]); break;
            case 14: rw(N, m == 0 ? T | QM : control[m]); break;
            case 15: rw(N | M | MACH | MACL, N | M | MACH | MACL); u.load = true; break;
            }
        }
        break;
    case 5: rw(M, N); u.load = true; break;
    case 6:
        if (low < 3) { rw(M, N); u.load = true; }
        else if (low >= 4 && low <= 6) { rw(M, N | M); u.load = true; }
        else if (low == 10) rw(M | T, N | T);
        else rw(M, N);
        break;
    case 7: rw(N, N); break;
    case 8:
        if (n == 8) rw(R0, T);
        else if (n < 2) { rw(M | R0, 0); u.store = true; }
        else { rw(M, R0); u.load = true; }
        break;
    case 9: case 13: rw(0, N); u.load = true; break;
    case 12:
        if (n < 3) { rw(GBR | R0, 0); u.store = true; }
        else if (n < 7) { rw(GBR, R0); u.load = true; }
        else if (n == 7) rw(0, R0);
        else if (n == 8) rw(R0, T);
        else if (n < 12) rw(R0, R0);
        else if (n == 12) { rw(R0 | GBR, T); u.load = true; }
        else { rw(R0 | GBR, 0); u.load = u.store = true; }
        break;
    case 14: rw(0, N); break;
    }
    return u;
}

inline std::string hex(uint32_t value) {
    std::ostringstream out;
    out << "0x" << std::hex << value << "u";
    return out.str();
}

// The C statement of a sequential opcode at `pc`.  `dev` is a device address known at translation time: its
// memory access goes straight to the device path (`P_*_DEV`) instead of the work RAM map.
inline std::string statement(unsigned op, uint32_t pc, bool has_dev = false, uint32_t dev = 0) {
    const unsigned n = (op >> 8) & 15, m = (op >> 4) & 15, low = op & 15, imm = op & 255;
    const std::string N = "r" + std::to_string(n), M = "r" + std::to_string(m);
    const std::string S = std::to_string(sext(imm, 8));
    const char* const load[3] = {"P_RB", "P_RW", "P_RL"};
    const char* const store[3] = {"P_WB", "P_WW", "P_WL"};
    const char* const special[3] = {"mach", "macl", "pr"};
    const auto plus = [](const std::string& reg, unsigned offset) { return offset ? reg + " + " + std::to_string(offset) + "u" : reg; };
    const auto call = [&](const char* f, const std::string& a) {
        return has_dev ? std::string(f) + "_DEV(" + a + ", " + hex(dev) + ")" : std::string(f) + "(" + a + ")";
    };
    const auto put = [&](const char* f, const std::string& a, const std::string& v) {
        return has_dev ? std::string(f) + "_DEV(" + a + ", " + hex(dev) + ", " + v + ");"
                       : std::string(f) + "(" + a + ", " + v + ");";
    };
    switch (op >> 12) {
    case 0:
        switch (low) {
        case 2: return N + (m == 0 ? " = P_GET_SR;" : m == 1 ? " = gbr;" : " = c->vbr;");
        case 10: return N + " = " + special[m] + ";";
        case 4: case 5: case 6: return put(store[low - 4], N + " + r0", M);
        case 7: return "macl = " + N + " * " + M + ";";
        case 8: return op == 0x0028 ? "mach = macl = 0;" : op == 0x0018 ? "t = 1;" : "t = 0;";
        case 9: return op == 0x0019 ? "t = q = mm = 0;" : m == 2 ? N + " = t;" : ";";
        case 12: case 13: case 14: return N + " = " + call(load[low - 12], M + " + r0") + ";";
        case 15: return "P_MACL(" + N + ", " + M + ");";
        }
        break;
    case 1: return put("P_WL", plus(N, low * 4), M);
    case 2:
        switch (low) {
        case 0: case 1: case 2: return put(store[low], N, M);
        case 4: case 5: case 6: return "{ const uint32_t v = " + M + "; " + N + " -= " + std::to_string(1u << (low - 4)) + "u; " + put(store[low - 4], N, "v") + " }";
        case 7: return "q = " + N + " >> 31; mm = " + M + " >> 31; t = q ^ mm;";
        case 8: return n == m ? "t = !" + N + ";" : "t = !(" + N + " & " + M + ");";
        case 9: return N + " &= " + M + ";";
        case 10: return n == m ? N + " = 0;" : N + " ^= " + M + ";";
        case 11: return N + " |= " + M + ";";
        case 12: return "{ const uint32_t v = " + N + " ^ " + M + "; t = ((v - 0x01010101u) & ~v & 0x80808080u) != 0; }";
        case 13: return N + " = " + N + " >> 16 | " + M + " << 16;";
        case 14: return "macl = (uint32_t)(uint16_t)" + N + " * (uint16_t)" + M + ";";
        case 15: return "macl = (uint32_t)((int32_t)(int16_t)" + N + " * (int16_t)" + M + ");";
        }
        break;
    case 3:
        switch (low) {
        case 0: return "t = " + N + " == " + M + ";";
        case 2: return "t = " + N + " >= " + M + ";";
        case 3: return "t = (int32_t)" + N + " >= (int32_t)" + M + ";";
        case 4: return "P_DIV1(" + N + ", " + M + ");";
        case 5: return "{ const uint64_t v = (uint64_t)" + N + " * " + M + "; mach = (uint32_t)(v >> 32); macl = (uint32_t)v; }";
        case 6: return "t = " + N + " > " + M + ";";
        case 7: return "t = (int32_t)" + N + " > (int32_t)" + M + ";";
        case 8: return N + " -= " + M + ";";
        case 10: return "{ const uint64_t v = (uint64_t)" + N + " - " + M + " - t; " + N + " = (uint32_t)v; t = (uint32_t)(v >> 32) & 1; }";
        case 11: return "{ int32_t v; t = __builtin_sub_overflow((int32_t)" + N + ", (int32_t)" + M + ", &v); " + N + " = (uint32_t)v; }";
        case 12: return N + " += " + M + ";";
        case 13: return "{ const int64_t v = (int64_t)(int32_t)" + N + " * (int32_t)" + M + "; mach = (uint32_t)((uint64_t)v >> 32); macl = (uint32_t)v; }";
        case 14: return "{ const uint64_t v = (uint64_t)" + N + " + " + M + " + t; " + N + " = (uint32_t)v; t = (uint32_t)(v >> 32); }";
        case 15: return "{ int32_t v; t = __builtin_add_overflow((int32_t)" + N + ", (int32_t)" + M + ", &v); " + N + " = (uint32_t)v; }";
        }
        break;
    case 4:
        switch (op & 255) {
        case 0x00: case 0x20: return "t = " + N + " >> 31; " + N + " <<= 1;";
        case 0x01: return "t = " + N + " & 1; " + N + " >>= 1;";
        case 0x21: return "t = " + N + " & 1; " + N + " = (uint32_t)((int32_t)" + N + " >> 1);";
        case 0x04: return N + " = " + N + " << 1 | " + N + " >> 31; t = " + N + " & 1;";
        case 0x05: return "t = " + N + " & 1; " + N + " = " + N + " >> 1 | " + N + " << 31;";
        case 0x24: return "{ const uint32_t v = " + N + " >> 31; " + N + " = " + N + " << 1 | t; t = v; }";
        case 0x25: return "{ const uint32_t v = " + N + " & 1; " + N + " = " + N + " >> 1 | t << 31; t = v; }";
        case 0x08: return N + " <<= 2;";
        case 0x09: return N + " >>= 2;";
        case 0x18: return N + " <<= 8;";
        case 0x19: return N + " >>= 8;";
        case 0x28: return N + " <<= 16;";
        case 0x29: return N + " >>= 16;";
        case 0x10: return "t = !--" + N + ";";
        case 0x11: return "t = (int32_t)" + N + " >= 0;";
        case 0x15: return "t = (int32_t)" + N + " > 0;";
        case 0x1b: return "{ const uint32_t v = P_RB(" + N + "); t = !(uint8_t)v; P_WB(" + N + ", v | 0x80); }";
        }
        switch (low) {
        case 2: return N + " -= 4; P_WL(" + N + ", " + special[m] + ");";
        case 3: return "{ const uint32_t v = " + std::string(m == 0 ? "P_GET_SR" : m == 1 ? "gbr" : "c->vbr") + "; " + N + " -= 4; P_WL(" + N + ", v); }";
        case 6: return std::string(special[m]) + " = P_RL(" + N + "); " + N + " += 4;";
        case 7: return "{ const uint32_t v = P_RL(" + N + "); " + N + " += 4; " + (m == 0 ? "P_SET_SR(v);" : m == 1 ? "gbr = v;" : "c->vbr = v;") + " }";
        case 10: return std::string(special[m]) + " = " + N + ";";
        case 14: return m == 0 ? "P_SET_SR(" + N + ");" : m == 1 ? "gbr = " + N + ";" : "c->vbr = " + N + ";";
        case 15: return "P_MACW(" + N + ", " + M + ");";
        }
        break;
    case 5: return N + " = " + call("P_RL", plus(M, low * 4)) + ";";
    case 6:
        switch (low) {
        case 0: case 1: case 2: return N + " = " + call(load[low], M) + ";";
        case 3: return N + " = " + M + ";";
        case 4: case 5: case 6:
            if (n == m) return N + " = " + call(load[low - 4], M) + ";";
            return N + " = " + call(load[low - 4], M) + "; " + M + " += " + std::to_string(1u << (low - 4)) + "u;";
        case 7: return N + " = ~" + M + ";";
        case 8: return N + " = (" + M + " & 0xffff0000u) | (" + M + " & 0xffu) << 8 | (" + M + " >> 8 & 0xffu);";
        case 9: return N + " = " + M + " << 16 | " + M + " >> 16;";
        case 10: return "{ const uint64_t v = (uint64_t)0 - " + M + " - t; " + N + " = (uint32_t)v; t = (uint32_t)(v >> 32) & 1; }";
        case 11: return N + " = 0u - " + M + ";";
        case 12: return N + " = (uint8_t)" + M + ";";
        case 13: return N + " = (uint16_t)" + M + ";";
        case 14: return N + " = (uint32_t)(int32_t)(int8_t)" + M + ";";
        case 15: return N + " = (uint32_t)(int32_t)(int16_t)" + M + ";";
        }
        break;
    case 7: return N + " += (uint32_t)" + S + ";";
    case 8:
        if (n == 8) return "t = r0 == (uint32_t)" + S + ";";
        if (n < 2) return put(store[n], plus(M, low << n), "r0");
        return "r0 = " + call(load[n - 4], plus(M, low << (n - 4))) + ";";
    case 9: return N + (in_rom(pc) ? " = P_ROMW(" : " = P_LITW(") + hex(pc + 4 + imm * 2) + ");";
    case 12:
        switch (n) {
        case 0: case 1: case 2: return put(store[n], plus("gbr", imm << n), "r0");
        case 4: case 5: case 6: return "r0 = " + call(load[n - 4], plus("gbr", imm << (n - 4))) + ";";
        case 7: return "r0 = " + hex(((pc + 4) & ~3u) + imm * 4) + ";";
        case 8: return "t = !(r0 & " + std::to_string(imm) + "u);";
        case 9: return "r0 &= " + std::to_string(imm) + "u;";
        case 10: return "r0 ^= " + std::to_string(imm) + "u;";
        case 11: return "r0 |= " + std::to_string(imm) + "u;";
        case 12: return "t = !(P_RB(gbr + r0) & " + std::to_string(imm) + "u);";
        default: return "{ const uint32_t a = gbr + r0, v = P_RB(a) " + std::string(n == 13 ? "&" : n == 14 ? "^" : "|") + " " + std::to_string(imm) + "u; P_WB(a, v); }";
        }
    case 13: return N + (in_rom(pc) ? " = P_ROML(" : " = P_LITL(") + hex(((pc + 4) & ~3u) + imm * 4) + ");";
    case 14: return N + " = (uint32_t)" + S + ";";
    }
    return "#error opcode";
}

// The states charged for an instruction: its issue, the extra states of the multi-cycle ones, and one more for a
// load (the average of the hits, the misses and the interlocks; docs/cpu/SH2.md has the exact costs).
inline unsigned cost(unsigned op) {
    const Use u = use(op);
    return 1 + ((saturn_op_flags(op) >> 4) & 7u) + (u.load ? 1 : 0);
}

struct Waits { size_t blocks = 0, loops = 0, delays = 0, unknown = 0; };
struct Emitted { std::string text; std::vector<uint32_t> entries; std::vector<std::pair<uint32_t, uint32_t>> ranges; size_t direct_calls = 0; };

// A block that branches to itself, stores nothing and computes the same thing at every lap but for registers that
// only count: only an event outside it can end it.  `counters`: register, step.
inline bool idle_loop(const Image& image, const Block& b, std::vector<std::pair<unsigned, int32_t>>& counters) {
    if (!b.branch || b.next.empty() || b.next.front() != b.pc) return false;
    const Insn& branch = image.at(b.branch);
    const SaturnInsn i = saturn_decode(branch.op);
    if (i.kind != SATURN_CONDITIONAL && i.kind != SATURN_BRANCH) return false;
    std::vector<unsigned> ops;
    for (uint32_t pc : b.body) ops.push_back(image.at(pc).op);
    const size_t test = ops.size();
    if (i.delay) ops.push_back(slot_of(image, b.branch, branch)->op);
    uint32_t written = 0, carried = 0, all = 0;
    for (size_t k = 0; k <= ops.size(); k++) {
        if (k == test && i.kind == SATURN_CONDITIONAL) carried |= T & ~written;
        if (k == ops.size()) break;
        const Use u = use(ops[k]);
        if (u.store || (ops[k] & 0xf00f) == 0x4007 || (ops[k] & 0xf0ff) == 0x400e) return false;
        carried |= u.reads & ~written;
        written |= u.writes;
        all |= u.writes;
    }
    uint32_t moving = carried & all;
    for (unsigned r = 0; r < 16; r++) {
        if (!(moving >> r & 1)) continue;
        int32_t step = 0;
        unsigned count = 0, others = 0;
        for (unsigned op : ops) {
            if ((op >> 12) == 7 && ((op >> 8) & 15) == r) { step += sext(op & 255, 8); count++; }
            else { const Use u = use(op); others += ((u.reads | u.writes) >> r) & 1; }
        }
        if (!count || others) return false;
        counters.push_back({r, step});
        moving &= ~(1u << r);
    }
    return !moving;
}

// Constant register state for the wait-loop inventory: literal/immediate loads and adds only, conservative on writes.
struct RegConst {
    uint32_t value[16] = {};
    uint8_t known[16] = {};
};

inline bool image_bytes(const Image& image, uint32_t addr, unsigned count, uint8_t* out) {
    auto it = image.upper_bound(addr);
    if (it == image.begin()) return false;
    --it;
    const uint32_t off = addr - it->first;
    if (off + count > 16) return false;
    for (unsigned i = 0; i < count; i++) out[i] = it->second.code[off + i];
    return true;
}

inline void apply_const(RegConst& cs, uint32_t pc, unsigned op, const Image& image) {
    const unsigned n = (op >> 8) & 15;
    if ((op >> 12) == 14) {
        cs.value[n] = (uint32_t)sext(op & 255, 8); cs.known[n] = 1;
    } else if ((op >> 12) == 13) {
        uint8_t b[4];
        if (image_bytes(image, ((pc + 4u) & ~3u) + (op & 255u) * 4u, 4, b)) {
            cs.value[n] = (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
            cs.known[n] = 1;
        } else cs.known[n] = 0;
    } else if ((op >> 12) == 9) {
        uint8_t b[2];
        if (image_bytes(image, pc + 4u + (op & 255u) * 2u, 2, b)) {
            cs.value[n] = (uint32_t)(int32_t)(int16_t)(b[0] << 8 | b[1]); cs.known[n] = 1;
        } else cs.known[n] = 0;
    } else if ((op >> 8) == 0xc7) {
        cs.value[0] = ((pc + 4u) & ~3u) + (op & 255u) * 4u; cs.known[0] = 1;
    } else if ((op >> 12) == 7) {
        if (cs.known[n]) cs.value[n] += (uint32_t)sext(op & 255, 8); else cs.known[n] = 0;
    } else {
        const Use u = use(op);
        for (unsigned r = 0; r < 16; r++) if ((u.writes >> r) & 1u) cs.known[r] = 0;
    }
}

// A device address known at translation time: SCU, SMPC, CD, sound and VDP registers (and their memories).
inline bool known_device(uint32_t a)
{
    return (a - 0x00100000u < 0x80u) ||                                      // SMPC
           (a - 0x05818000u < 4u) || (a - 0x05890000u < 0x40u) ||             // CD data and registers
           (a - 0x05898000u < 4u) ||
           (a - 0x05a00000u < 0x80000u) || (a - 0x05b00000u < 0x1000u) ||     // sound RAM and SCSP
           (a - 0x05c00000u < 0x80000u) || (a - 0x05c80000u < 0x40000u) ||    // VDP1 VRAM and framebuffer
           (a - 0x05d00000u < 0x20u) || (a - 0x05e00000u < 0x80000u) ||       // VDP1 registers and VDP2 VRAM
           (a - 0x05f00000u < 0x1000u) || (a - 0x05f80000u < 0x200u) ||       // CRAM and VDP2 registers
           (a - 0x05fe0000u < 0x124u);                                        // SCU (timer, DMA, DSP, IST/IMS)
}

// The address of a load/store whose base register has a known constant value, when it lands on such a device.
inline bool device_access(unsigned op, const RegConst& cs, uint32_t& addr)
{
    const unsigned n = (op >> 8) & 15, m = (op >> 4) & 15, low = op & 15;
    const auto at = [&](unsigned r, int32_t off) {
        if (!cs.known[r]) return false;
        const uint32_t a = cs.value[r] + (uint32_t)off;
        if (!known_device(a)) return false;
        addr = a;
        return true;
    };
    switch (op >> 12) {
    case 0:
        if (low >= 4 && low <= 6) return cs.known[n] && cs.known[0] && at(n, (int32_t)cs.value[0]);       // Rm,@(R0,Rn)
        if (low >= 12 && low <= 14) return cs.known[m] && cs.known[0] && at(m, (int32_t)cs.value[0]);    // @(R0,Rm),Rn
        return false;
    case 1: return at(n, low * 4);                                         // MOV.L Rm,@(disp,Rn)
    case 2:
        if (low <= 2) return at(n, 0);                                     // MOV.x Rm,@Rn
        if (low >= 4 && low <= 6) return at(n, -(int32_t)(1u << (low - 4))); // MOV.x Rm,@-Rn
        return false;
    case 5: return at(m, low * 4);                                         // MOV.L @(disp,Rm),Rn
    case 6:
        if (low <= 2 || (low >= 4 && low <= 6)) return at(m, 0);           // MOV.x @Rm,Rn / @Rm+,Rn
        return false;
    case 8:
        if (n < 2) return at(m, (int32_t)low << n);                        // MOV.x R0,@(disp,Rn)
        if (n >= 4 && n <= 6) return at(m, (int32_t)low << (n - 4));       // MOV.x @(disp,Rm),R0
        return false;
    default: return false;
    }
}

// Constant propagation extended with MOV Rm,Rn and the base updates of predecrement stores and postincrement loads.
inline void apply_device_const(RegConst& cs, uint32_t pc, unsigned op, const Image& image)
{
    const unsigned n = (op >> 8) & 15, m = (op >> 4) & 15, low = op & 15;
    const bool pre = (op >> 12) == 2 && low >= 4 && low <= 6;
    const bool post = (op >> 12) == 6 && low >= 4 && low <= 6 && n != m;
    const bool old_n = cs.known[n], old_m = cs.known[m];
    const uint32_t val_n = cs.value[n], val_m = cs.value[m];
    const bool copy = (op >> 12) == 6 && low == 3;
    apply_const(cs, pc, op, image);
    if (copy && old_m) { cs.value[n] = val_m; cs.known[n] = 1; }
    if (pre && old_n) { cs.value[n] = val_n - (uint32_t)(1u << (low - 4)); cs.known[n] = 1; }
    if (post && old_m) { cs.value[m] = val_m + (uint32_t)(1u << (low - 4)); cs.known[m] = 1; }
}

// Inventory category of a wait loop from the hardware word it polls and the bit mask it tests.
inline std::string wait_kind(const Region& region, const Image& image, const std::map<uint32_t, Block>& all,
                             const std::set<uint32_t>& body, uint32_t header) {
    RegConst cs;
    for (uint32_t pc : region.blocks) {
        if (pc >= header) break;
        const Block& b = all.at(pc);
        for (uint32_t at : b.body) if (image.count(at)) apply_const(cs, at, image.at(at).op, image);
        if (b.branch && image.count(b.branch)) {
            const SaturnInsn bi = saturn_decode(image.at(b.branch).op);
            if (bi.delay && image.count(b.branch + 2u)) apply_const(cs, b.branch + 2u, image.at(b.branch + 2u).op, image);
        }
    }
    std::vector<std::pair<uint32_t, unsigned>> ops;
    for (uint32_t pc : body) {
        if (!all.count(pc)) continue;
        const Block& b = all.at(pc);
        for (uint32_t at : b.body) if (image.count(at)) ops.push_back({at, image.at(at).op});
        if (b.branch && image.count(b.branch)) {
            ops.push_back({b.branch, image.at(b.branch).op});
            const SaturnInsn bi = saturn_decode(image.at(b.branch).op);
            if (bi.delay && image.count(b.branch + 2u)) ops.push_back({b.branch + 2u, image.at(b.branch + 2u).op});
        }
    }
    std::sort(ops.begin(), ops.end());
    bool have_load = false, addr_known = false;
    uint32_t load_addr = 0, test_mask = 0;
    bool mask_known = false;
    unsigned load_dest = 16;
    for (const auto& [at, op] : ops) {
        if (!have_load) {
            if ((op & 0xf000u) == 0x6000u && (op & 15u) <= 2u) {          // MOV.x @Rm,Rn
                const unsigned m = (op >> 4) & 15u, n = (op >> 8) & 15u;
                if (cs.known[m]) { load_addr = cs.value[m]; addr_known = true; }
                have_load = true; load_dest = n;
            } else if ((op & 0xf000u) == 0x5000u) {                       // MOV.L @(disp,Rm),Rn
                const unsigned m = (op >> 4) & 15u, n = (op >> 8) & 15u;
                if (cs.known[m]) { load_addr = cs.value[m] + (op & 15u) * 4u; addr_known = true; }
                have_load = true; load_dest = n;
            } else if ((op & 0xf000u) == 0x0000u && ((op & 15u) == 12u || (op & 15u) == 13u || (op & 15u) == 14u)) {
                const unsigned m = (op >> 4) & 15u, n = (op >> 8) & 15u;    // MOV.x @(R0,Rm),Rn
                if (cs.known[m] && cs.known[0]) { load_addr = cs.value[m] + cs.value[0]; addr_known = true; }
                have_load = true; load_dest = n;
            }
        }
        if (have_load) {
            if ((op & 0xff00u) == 0xc800u) { test_mask = op & 255u; mask_known = true; }   // TST #imm,R0
            else if ((op & 0xf00fu) == 0x2008u) {                                          // TST Rm,Rn
                const unsigned n = (op >> 8) & 15u, m = (op >> 4) & 15u;
                const unsigned other = n == load_dest ? m : m == load_dest ? n : 16u;
                if (other < 16 && cs.known[other]) { test_mask = cs.value[other]; mask_known = true; }
            }
        }
        apply_const(cs, at, op, image);
    }
    if (!have_load || !addr_known) return "ambiguous";
    uint32_t a = load_addr;
    if ((a & 0xf0000000u) == 0x20000000u) a &= ~0x20000000u;
    if (a == 0x05f80004u) {
        if (mask_known && (test_mask & 0x08u) && !(test_mask & 0x04u)) return "vblank";
        if (mask_known && (test_mask & 0x04u) && !(test_mask & 0x08u)) return "hblank";
        return "ambiguous";
    }
    if (a == 0x05f80008u) return "hblank";
    if (a == 0x05f8000au) return "vblank";
    if (a == 0xfffffe11u) return "shared";
    if (a >= 0xfffffe10u && a < 0xfffffe20u) return "timer";
    if (a >= 0xfffffe80u && a < 0xfffffe90u) return "timer";
    if (a >= 0x05890000u && a < 0x05890040u) return "cd";
    if (a == 0x05818000u || a == 0x05898000u) return "cd";
    if (a >= 0x05b00000u && a < 0x05b01000u) return "sound";
    if (a >= 0x05d00000u && a < 0x05d00020u) return "drawing";
    if (a >= 0x05fe0000u && a < 0x05fe0124u) {
        const uint32_t off = a - 0x05fe0000u;
        if (off == 0xa4u) {                            // SCU IST
            if (!mask_known) return "ambiguous";
            if (test_mask & 0x2000u) return "drawing";
            if (test_mask & 0x0060u) return "sound";
            if (test_mask & 0x1e00u) return "dma";
            if (test_mask & 0x0003u) return "vblank";   // V-Blank-IN, V-Blank-OUT
            if (test_mask & 0x0004u) return "hblank";
            if (test_mask & 0x0018u) return "timer";
            return "ambiguous";
        }
        if (off == 0x7cu || off == 0x08u || off == 0x28u || off == 0x48u || (off >= 0x20u && off < 0x60u && (off & 0x1fu) == 8u))
            return "dma";
        if (off >= 0x84u && off < 0x8cu) return "sound";
        if (off >= 0x90u && off < 0xa0u) return "timer";
        return "ambiguous";
    }
    if ((a >= 0x06000000u && a < 0x06100000u) || (a >= 0x00200000u && a < 0x00300000u)) return "shared";
    return "ambiguous";
}

// A loop of a region (`body`, closed by a branch back to `header`) that only an outside event can end: it stores
// nothing and carries no value from a lap to the next but counters nothing else reads.  nullptr when it is one,
// else why not.
inline const char* wait_loop(const Image& image, const Patches& patches, const std::map<uint32_t, Block>& all,
                             const std::set<uint32_t>& body, uint32_t header, bool& loads, bool& stores) {
    struct Flow { uint32_t gen = 0, kill = 0, live = 0; std::vector<unsigned> ops; };
    std::map<uint32_t, Flow> flow;
    const char* why = nullptr;
    uint32_t written = 0;
    for (uint32_t pc : body) {
        const Block& b = all.at(pc);
        Flow& f = flow[pc];
        const auto add = [&](uint32_t reads, uint32_t writes) { f.gen |= reads & ~f.kill; f.kill |= writes; written |= writes; };
        const auto sequential = [&](uint32_t at, unsigned op) {
            const Use u = use(op);
            loads |= u.load && (op >> 12) != 9 && (op >> 12) != 13;   // literals are not the hardware
            stores |= u.store;
            if (patches.at(at)) why = "code written by the game";
            if (writes_sr(op)) why = "writes SR";
            add(u.reads, u.writes);
            f.ops.push_back(op);
        };
        for (uint32_t at : b.body) sequential(at, image.at(at).op);
        if (!b.branch) continue;
        const Insn& insn = image.at(b.branch);
        const SaturnInsn i = saturn_decode(insn.op);
        if (i.kind == SATURN_CALL) why = "call";
        else if (i.kind != SATURN_CONDITIONAL && i.kind != SATURN_BRANCH) why = "computed branch";
        if (i.kind == SATURN_CONDITIONAL) add(T, 0);
        if (i.delay) sequential(b.branch + 2, slot_of(image, b.branch, insn)->op);
    }
    if (stores) return "store";
    if (why) return why;
    for (bool again = true; again;) {
        again = false;
        for (auto& [pc, f] : flow) {
            uint32_t out = 0;
            for (uint32_t n : all.at(pc).next) if (flow.count(n)) out |= flow.at(n).live;
            const uint32_t live = f.gen | (out & ~f.kill);
            if (live != f.live) { f.live = live; again = true; }
        }
    }
    uint32_t moving = flow.at(header).live & written;
    for (unsigned r = 0; r < 16; r++) {
        if (!(moving >> r & 1)) continue;
        for (const auto& [pc, f] : flow) for (unsigned op : f.ops) {
            const Use u = use(op);
            if (((u.reads | u.writes) >> r & 1) && !((op >> 12) == 7 && ((op >> 8) & 15) == r)) return "state carried between laps";
        }
        moving &= ~(1u << r);
    }
    return moving ? "flags carried between laps" : nullptr;
}

// What the loops of a region are to the true port (SATURN_NATIVE_SYNC); the default build ignores it.
struct Loops {
    std::set<std::pair<uint32_t, uint32_t>> waits;   // (latch block, header) of the waits longer than one block
    std::map<std::pair<uint32_t, uint32_t>, std::pair<unsigned, unsigned>> delays;   // countdown: register, cost of a lap
    std::set<uint32_t> working;                      // headers of loops that store: work, seldom a wait
    std::map<std::pair<uint32_t, uint32_t>, std::string> kinds;   // wait category for the inventory
};

// A loop that only counts a register down to zero (`dt Rn`, or `add #-1,Rn; tst Rn,Rn`, then `bf`): a delay, the one
// wait whose length is in the code.
inline bool delay_loop(const Image& image, const std::map<uint32_t, Block>& all, const Block& latch, uint32_t header,
                       std::pair<unsigned, unsigned>& out) {
    if (!latch.branch || latch.next.empty() || latch.next.front() != header) return false;
    std::vector<unsigned> ops;
    if (header != latch.pc) {   // the two straight blocks of a loop entered at its test
        const Block& first = all.at(header);
        if (first.branch || first.next != std::vector<uint32_t>{latch.pc}) return false;
        for (uint32_t at : first.body) ops.push_back(image.at(at).op);
    }
    for (uint32_t at : latch.body) ops.push_back(image.at(at).op);
    const unsigned branch = image.at(latch.branch).op;
    if ((branch & 0xff00) != 0x8b00 || ops.empty()) return false;   // bf, no slot
    const unsigned n = (ops.front() >> 8) & 15;
    const bool dt = ops.size() == 1 && (ops[0] & 0xf0ff) == 0x4010;
    const bool add = ops.size() == 2 && ops[0] == (0x70ffu | n << 8) && ops[1] == (0x2008u | n << 8 | n << 4);
    if (!dt && !add) return false;
    // DT and ADD/TST both update T from the decremented result.
    m0::patterns::Loop loop;
    loop.flags = 1u << 16;
    loop.body.resize(2);
    auto& dec = loop.body.front();
    dec.at = header;
    dec.alu = m0::patterns::Alu::sub;
    dec.reg_read = 1u << n;
    dec.reg_write = dec.reg_read | loop.flags;
    dec.has_imm = true;
    dec.imm = 1;
    auto& bf = loop.body.back();
    bf.at = latch.branch;
    bf.target = header;
    bf.flow = m0::patterns::Flow::cond;
    bf.cond = m0::patterns::Cond::nonzero;
    bf.reg_read = loop.flags;
    if (m0::patterns::inspect(loop, "SH2").kind != m0::patterns::Kind::delay) return false;
    unsigned states = 3;   // the branch taken
    for (unsigned op : ops) states += cost(op);
    out = {n, states};
    return true;
}

// The wait loops of a region; `report` lists them and the loops that could be waits and were not recognised.
inline Loops wait_loops(const Region& region, const Image& image, const Patches& patches,
                                                          const std::map<uint32_t, Block>& all, std::ostream& report, Waits& found) {
    Loops out;
    std::set<uint32_t> idle;   // headers with a loop that stores nothing
    const std::set<uint32_t> inside(region.blocks.begin(), region.blocks.end());
    std::map<uint32_t, std::vector<uint32_t>> before;
    for (uint32_t pc : region.blocks) for (uint32_t n : all.at(pc).next) if (inside.count(n)) before[n].push_back(pc);
    for (uint32_t latch : region.blocks) {
        const Block& b = all.at(latch);
        for (uint32_t header : b.next) {
            if (header > latch || !inside.count(header)) continue;
            std::pair<unsigned, unsigned> delay;
            if (delay_loop(image, all, b, header, delay)) {
                found.delays++;
                out.delays[{latch, header}] = delay;
                idle.insert(header);
                report << "delay " << std::hex << header << '-' << b.end << std::dec << " kind=timer hits=" << b.hits << '\n';
                continue;
            }
            std::set<uint32_t> body{header};
            std::vector<uint32_t> work{latch};
            while (!work.empty() && body.size() <= 32) {
                const uint32_t pc = work.back();
                work.pop_back();
                if (body.insert(pc).second) for (uint32_t p : before[pc]) work.push_back(p);
            }
            if (body.size() > 32) continue;
            bool loads = false, stores = false;
            const char* why = wait_loop(image, patches, all, body, header, loads, stores);
            std::vector<std::pair<unsigned, int32_t>> counters;
            if (stores) out.working.insert(header);
            else idle.insert(header);
            const bool single = body.size() == 1 && idle_loop(image, b, counters);
            const std::string kind = wait_kind(region, image, all, body, header);
            if (single) { found.blocks++; out.kinds[{latch, header}] = kind; }
            else if (!why) { found.loops++; out.waits.insert({latch, header}); out.kinds[{latch, header}] = kind; }
            else if (!stores && (loads || std::string(why) == "call")) { found.unknown++; out.kinds[{latch, header}] = kind; }
            else continue;
            report << (single ? "block " : why ? "unrecognised " : "loop ") << std::hex << header << '-' << b.end << std::dec
                   << " kind=" << kind << " hits=" << b.hits << (single || !why ? "" : " (") << (single || !why ? "" : why) << (single || !why ? "" : ")") << " :";
            for (uint32_t pc : body) for (uint32_t at = pc; at < all.at(pc).end; at += 2)
                if (image.count(at)) report << ' ' << std::hex << image.at(at).op << std::dec;
            report << '\n';
        }
    }
    for (uint32_t header : idle) out.working.erase(header);
    return out;
}

// The same with the edits of the game (`done`: the addresses that had one).  An edit only touches the registers of its instruction.
inline std::string edited(const std::map<uint32_t, Edit>& edits, std::set<uint32_t>& done, unsigned op, uint32_t pc,
                          bool has_dev = false, uint32_t dev = 0) {
    const auto it = edits.find(pc);
    std::string text = statement(op, pc, has_dev, dev);
    if (it == edits.end() || it->second.op != op) return text;
    done.insert(pc);
    std::string out;
    for (char ch : it->second.code) out += ch == '@' ? text : std::string(1, ch);
    return out;
}

inline Emitted emit_region(size_t id, const Region& region, const Image& image, const Patches& patches, const std::map<uint32_t, Block>& all,
                           const std::map<uint32_t, Edit>& edits, std::set<uint32_t>& done, const Loops& loops,
                           const std::map<uint32_t, std::pair<size_t, size_t>>& fn_targets) {
    std::map<uint32_t, uint32_t> device;
    for (uint32_t bpc : region.blocks) {
        const Block& b = all.at(bpc);
        RegConst cs;
        const auto step = [&](uint32_t at) {
            if (!image.count(at)) return;
            const unsigned op = image.at(at).op;
            uint32_t addr;
            if (device_access(op, cs, addr)) device[at] = addr;
            apply_device_const(cs, at, op, image);
        };
        for (uint32_t at : b.body) step(at);
        if (b.branch) {
            const SaturnInsn bi = saturn_decode(image.at(b.branch).op);
            if (bi.delay) step(b.branch + 2u);
        }
    }
    const auto statement = [&](unsigned op, uint32_t pc) {
        const auto it = device.find(pc);
        return it == device.end() ? edited(edits, done, op, pc) : edited(edits, done, op, pc, true, it->second);
    };
    Emitted e;
    std::ostringstream out;
    const std::set<uint32_t> inside(region.blocks.begin(), region.blocks.end());
    uint32_t reads = 0, writes = 0;
    std::set<uint32_t> headers;   // targets of backward branches: the budget is tested there
    for (uint32_t pc : region.blocks) {
        const Block& b = all.at(pc);
        const auto forms = patches.any.find(pc);
        if (forms != patches.any.end()) for (uint16_t op : forms->second) { const Use u = use(op); reads |= u.reads; writes |= u.writes; }
        for (uint32_t at : b.body) { const Use u = use(image.at(at).op); reads |= u.reads; writes |= u.writes; }
        for (uint32_t n : b.next) if (n <= pc && inside.count(n)) headers.insert(n);
        if (!b.branch) continue;
        const Insn& insn = image.at(b.branch);
        const SaturnInsn i = saturn_decode(insn.op);
        if (i.delay) { const Use u = use(slot_of(image, b.branch, insn)->op); reads |= u.reads; writes |= u.writes; }
        if (i.kind == SATURN_CONDITIONAL) reads |= T;
        if (i.kind == SATURN_CALL) writes |= PR;
        if (insn.op == 0x000b) reads |= PR;
        if (insn.op == 0x002b) { reads |= 1u << 15; writes |= 1u << 15 | T | QM; }
        if (i.kind == SATURN_INDIRECT || (i.kind == SATURN_CALL && (insn.op >> 12) != 11)) reads |= 1u << i.reg;
    }
    const uint32_t used = reads | writes;
    // The guest GPRs live in C locals inside one region and are materialized in the context at every boundary
    // (entry, call, return).  T, Q and M, bits of SR, are locals too; MACH/MACL/PR/GBR stay in the context.
    std::vector<std::pair<unsigned, std::string>> gprs;
    for (unsigned r = 0; r < 16; r++) if (used >> r & 1) gprs.push_back({r, "r" + std::to_string(r)});
    std::vector<std::string> aliases;
    const std::pair<uint32_t, const char*> named[] = {{MACH, "mach"}, {MACL, "macl"}, {PR, "pr"}, {GBR, "gbr"}};
    for (const auto& [bit, name] : named) if (used & bit) aliases.push_back(std::string(name) + " c->" + name);
    // the merged SR takes T with Q and M: all three are loaded then
    const uint32_t loaded = used | (used & QM ? T : 0), dirty = writes | (writes & QM ? T : 0);
    std::string load, save;
    for (const auto& [r, name] : gprs) load += name + " = c->r[" + std::to_string(r) + "]; ";
    if (loaded & T) load += "t = c->sr & 1; ";
    if (loaded & QM) load += "q = c->sr >> 8 & 1; mm = c->sr >> 9 & 1; ";
    for (const auto& [r, name] : gprs) save += "c->r[" + std::to_string(r) + "] = " + name + "; ";
    if (dirty & QM) save += "c->sr = (c->sr & ~0x301u) | t | q << 8 | mm << 9; ";
    else if (dirty & T) save += "c->sr = (c->sr & ~1u) | t; ";
    out << "void f" << id << "(Saturn *s, SaturnCpu *c, unsigned entry)\n{\n    uint32_t out;\n";
    for (const auto& [r, name] : gprs) (void)r, out << "    uint32_t " << name << ";\n";
    if (loaded & T) out << "    uint32_t t;\n";
    if (loaded & QM) out << "    uint32_t q, mm;\n";
    for (const auto& a : aliases) out << "#define " << a << "\n";
    out << "#define LOAD " << load << "\n#define SAVE " << save << "\n    LOAD\n    switch (entry) {\n";
    for (uint32_t pc : region.blocks) {
        if (pc != region.blocks.front()) out << "    case " << e.entries.size() << ": goto L" << std::hex << pc << std::dec << ";\n";
        e.entries.push_back(pc);
    }
    out << "    default: break;\n    }\n";

    const auto go = [&](uint32_t target) -> std::string {
        std::ostringstream g;
        if (inside.count(target)) g << "goto L" << std::hex << target << ";";
        else g << "{ out = 0x" << std::hex << target << "u; goto leave; }";
        return g.str();
    };
    for (size_t at = 0; at < region.blocks.size(); at++) {
        const uint32_t pc = region.blocks[at];
        const Block& b = all.at(pc);
        const uint32_t following = at + 1 < region.blocks.size() ? region.blocks[at + 1] : 0;
        const auto fall = [&](uint32_t target) { return target == following ? std::string(";") : go(target); };
        out << "L" << std::hex << pc << std::dec << ":\n";
        if (headers.count(pc)) out << "    if (P_UNLIKELY(" << (loops.working.count(pc) ? "P_SPENT_WORK(" : "P_SPENT(") << hex(pc) << "))) { out = " << hex(pc) << "; goto leave; }\n";
        const auto forms = patches.any.find(pc);
        if (forms != patches.any.end()) {
            out << "    switch (P_LITW(" << hex(pc) << ") & 0xffff) {\n";
            for (uint16_t form : forms->second)
                out << "    case " << hex(form) << ": P_COST(" << cost(form) << "); P_BLOCK(" << hex(pc) << ", 1); " << statement(form, pc) << " break;\n";
            out << "    default: s->port.unknown = 1; out = " << hex(pc) << "; goto leave;\n    }\n    " << fall(b.end) << "\n";
            continue;
        }
        unsigned n = 0;
        for (uint32_t i : b.body) n += cost(image.at(i).op);
        SaturnInsn i{};
        const Insn* slot = nullptr;
        unsigned op = 0;
        if (b.branch) {
            const Insn& insn = image.at(b.branch);
            op = insn.op;
            i = saturn_decode((uint16_t)op);
            if (i.delay) { slot = slot_of(image, b.branch, insn); n += cost(slot->op); }
            n += i.kind == SATURN_CONDITIONAL ? 1 : op == 0x002b ? 4 : 2;
        }
        if (n) out << "    P_COST(" << n << ");\n";
        const size_t count = b.body.size() + (b.branch ? 1 : 0) + (slot ? 1 : 0);
        if (count) out << "    P_BLOCK(" << hex(pc) << ", " << count << ");\n";
        for (uint32_t k : b.body) out << "    " << statement(image.at(k).op, k) << "\n";
        e.ranges.push_back({b.pc, b.end});
        const std::string after = slot ? statement(slot->op, b.branch + 2) + " " : "";
        if (!b.branch) {
            if (!b.body.empty() && writes_sr(image.at(b.body.back()).op))
                out << "    if (P_LEFT < 0 || P_IRQ) { out = " << hex(b.end) << "; goto leave; }\n";
            out << "    " << fall(b.end) << "\n";
            continue;
        }
        const uint32_t target = b.branch + 4 + i.displacement;
        std::vector<std::pair<unsigned, int32_t>> counters;
        switch (i.kind) {
        case SATURN_CONDITIONAL: {
            std::string cond = (op & 0x0200) ? "!t" : "t";
            // a side the build does not hold: a scout may force it, in a fork of itself
            const bool taken_unheld = !all.count(target), fall_unheld = !all.count(b.end);
            if (taken_unheld || fall_unheld)
                cond = "P_FORK(" + hex(b.branch) + ", " + cond + ", " + (taken_unheld ? "1" : "0") + ", " + (fall_unheld ? "1" : "0") + ")";
            std::string taken = "P_COST(" + std::to_string(i.delay ? 1 : 2) + "); ";
            if (loops.waits.count({pc, target})) {
                const auto kind = loops.kinds.find({pc, target});
                taken += "P_WAIT(); /* " + (kind == loops.kinds.end() ? std::string("ambiguous") : kind->second) + " */ ";
            }
            if (const auto d = loops.delays.find({pc, target}); d != loops.delays.end())
                taken += "P_DELAY(r" + std::to_string(d->second.first) + ", " + std::to_string(d->second.second) + "); /* timer */ ";
            if (idle_loop(image, b, counters)) {   // laps to the end of the slice, at once
                std::ostringstream lap;
                const auto kind = loops.kinds.find({pc, target});
                lap << "{ const int32_t laps = P_IDLE(" << n + (i.delay ? 1 : 2) << "); (void)laps; ";
                for (const auto& [r, step] : counters) lap << "r" << r << " += (uint32_t)(" << step << " * laps); ";
                lap << "} /* " << (kind == loops.kinds.end() ? std::string("ambiguous") : kind->second) << " */ ";
                taken += lap.str();
            }
            if (slot && !(use(slot->op).writes & T)) out << "    " << after << "if (" << cond << ") { " << taken << go(target) << " }\n";
            else if (slot) out << "    { const uint32_t taken = " << cond << "; " << after << "if (taken) { " << taken << go(target) << " } }\n";
            else out << "    if (" << cond << ") { " << taken << go(target) << " }\n";
            out << "    " << fall(b.end) << "\n";
            break;
        }
        case SATURN_BRANCH:
            out << "    " << after;
            if (loops.waits.count({pc, target})) {
                const auto kind = loops.kinds.find({pc, target});
                out << "P_WAIT(); /* " << (kind == loops.kinds.end() ? std::string("ambiguous") : kind->second) << " */ ";
            }
            if (idle_loop(image, b, counters) && counters.empty()) {
                const auto kind = loops.kinds.find({pc, target});
                out << "(void)P_IDLE(" << n << "); /* " << (kind == loops.kinds.end() ? std::string("ambiguous") : kind->second) << " */ ";
            }
            out << fall(target) << "\n";
            break;
        case SATURN_CALL: {
            out << "    { ";
            if ((op >> 12) == 11) out << "const uint32_t to = " << hex(target) << "; ";
            else out << "const uint32_t to = r" << (unsigned)i.reg << (i.relative ? " + " + hex(b.branch + 4) : "") << "; ";
            out << "pr = " << hex(b.end) << "; " << after;
            const auto ft = (op >> 12) == 11 ? fn_targets.find(target) : fn_targets.end();
            if (ft != fn_targets.end()) {
                const size_t tid = ft->second.first, tentry = ft->second.second;
                out << "if (P_LIKELY(port_region_ready(s, to, " << tid << "u, " << tentry << "u))) { port_direct_calls++; SAVE c->pc = to; f"
                    << tid << "(s, c, " << tentry << "u); if (c->pc != " << hex(b.end) << " || P_LEFT < 0) return; LOAD } else { port_note_fallback(s, 4u, to); SAVE c->pc = to; port_call(s, c, "
                    << hex(b.end) << "); if (c->pc != " << hex(b.end) << " || P_LEFT < 0) return; LOAD } }\n    " << fall(b.end) << "\n";
                e.direct_calls++;
            } else {
                out << "{ unsigned call_entry = 0; PortFn *fn = port_resolve_fn(s, to, &call_entry); if (P_LIKELY(fn != NULL)) { port_indirect_calls++; SAVE c->pc = to; fn(s, c, call_entry); if (c->pc != "
                    << hex(b.end) << " || P_LEFT < 0) return; LOAD } else { port_note_fallback(s, 4u, to); SAVE c->pc = to; port_call(s, c, "
                    << hex(b.end) << "); if (c->pc != " << hex(b.end) << " || P_LEFT < 0) return; LOAD } } }\n    " << fall(b.end) << "\n";
            }
            break;
        }
        case SATURN_INDIRECT:
            out << "    out = r" << (unsigned)i.reg << (i.relative ? " + " + hex(b.branch + 4) : "") << "; " << after << "goto leave;\n";
            break;
        case SATURN_RETURN:
            if (op == 0x000b) out << "    out = pr; " << after << "goto leave;\n";
            else out << "    out = P_RL(r15); { const uint32_t v = P_RL(r15 + 4u); r15 += 8u; P_SET_SR(v); } " << after << "goto leave;\n";
            break;
        default: break;
        }
    }
    out << "leave:\n    SAVE\n    c->pc = out;\n}\n#undef LOAD\n#undef SAVE\n";
    for (const auto& a : aliases) out << "#undef " << a.substr(0, a.find(' ')) << "\n";
    e.text = out.str();
    // the literals are read from memory: only the instructions are guarded
    std::sort(e.ranges.begin(), e.ranges.end());
    std::vector<std::pair<uint32_t, uint32_t>> merged;
    for (const auto& r : e.ranges) {
        if (!merged.empty() && r.first <= merged.back().second) merged.back().second = std::max(merged.back().second, r.second);
        else merged.push_back(r);
    }
    e.ranges = merged;
    return e;
}

}  // namespace detail

struct Stats { size_t images = 0, regions = 0, instructions = 0, entries = 0, parts = 0, patches = 0, explored = 0, edits = 0, direct = 0; detail::Waits waits; };

// Writes the port code: `open(name)` gives the stream of each file; port_code_<n>.c hold the regions and
// port_table.c the tables saturn_port_core.h dispatches through.  Returns what was written.
inline Stats emit(const Profile& profile, const std::function<std::ostream&(const std::string&)>& open) {
    using namespace detail;
    Stats stats;
    const Patches patches = find_patches(profile);
    std::vector<Image> all_images;
    for (const auto& f : profile.disc) all_images.push_back(f.code);
    for (const auto& image : all_images) for (const auto& [pc, insn] : image) stats.explored += insn.hits == 0;
    for (unsigned level = 0; level < profile.files; level++)
        for (Image& image : images(profile, patches, level)) all_images.push_back(std::move(image));
    stats.patches = patches.any.size() + patches.split.size();
    stats.images = all_images.size();
    std::vector<std::map<uint32_t, Block>> all_blocks;
    std::vector<Patches> all_patches;
    std::vector<Region> all;
    for (size_t i = 0; i < all_images.size(); i++) {
        std::set<uint32_t> forced = profile.entries;
        all_patches.push_back(patches_of(patches, all_images[i]));
        if (i < profile.disc.size()) forced.insert(profile.disc[i].heads.begin(), profile.disc[i].heads.end());
        all_blocks.push_back(blocks(all_images[i], leaders(all_images[i], all_patches.back(), forced)));
        for (auto& r : regions(i, all_patches.back(), all_blocks.back(), profile.entries)) all.push_back(std::move(r));
    }
    std::stable_sort(all.begin(), all.end(), [](const Region& a, const Region& b) { return a.hits * b.size > b.hits * a.size; });
    std::map<uint32_t, std::vector<std::pair<size_t, size_t>>> candidates;
    for (size_t id = 0; id < all.size(); id++)
        for (size_t k = 0; k < all[id].blocks.size(); k++) candidates[all[id].blocks[k]].push_back({id, k});
    std::map<uint32_t, std::pair<size_t, size_t>> fn_targets;
    for (const auto& [pc, v] : candidates) if (v.size() == 1) fn_targets.emplace(pc, v.front());
    std::set<size_t> target_ids;   // functions actually reached by a resolved direct call
    for (size_t id = 0; id < all.size(); id++) {
        const Region& r = all[id];
        for (uint32_t bpc : r.blocks) {
            const Block& b = all_blocks[r.image].at(bpc);
            if (!b.branch) continue;
            const unsigned op = all_images[r.image].at(b.branch).op;
            const SaturnInsn si = saturn_decode(op);
            if (si.kind != SATURN_CALL || (op >> 12) != 11) continue;
            const auto ft = fn_targets.find(b.branch + 4 + (uint32_t)si.displacement);
            if (ft != fn_targets.end()) target_ids.insert(ft->second.first);
        }
    }
    std::ostringstream protos;
    for (size_t id : target_ids) protos << "void f" << id << "(Saturn *s, SaturnCpu *c, unsigned entry);\n";
    std::ostringstream table, declared, entry_rows, bytes, range_rows;
    size_t part = 0, filled = part_size, byte_count = 0, range_count = 0, part_first = 0;
    std::ostream* code = nullptr;
    std::vector<std::pair<uint32_t, std::string>> entries;
    std::set<uint32_t> edited;
    std::ostringstream waits;
    for (size_t id = 0; id < all.size(); id++) {
        const Region& r = all[id];
        if (filled >= part_size) {
            if (code) *code << "PortFn *const port_part" << part << "[] = {" << table.str() << "};\n";
            table.str("");
            part++;
            filled = 0;
            part_first = id;
            code = &open("port_code_" + std::to_string(part) + ".c");
            *code << "/* Written by m0recomp from a deepeel Saturn coverage v1 profile. */\n#include \"saturn_port.h\"\n" << protos.str();
        }
        const auto found = wait_loops(r, all_images[r.image], all_patches[r.image], all_blocks[r.image], waits, stats.waits);
        const Emitted e = emit_region(id, r, all_images[r.image], all_patches[r.image], all_blocks[r.image], profile.edits, edited, found, fn_targets);
        *code << e.text;
        stats.direct += e.direct_calls;
        table << " f" << id << ",";
        filled += r.size;
        stats.instructions += r.size;
        stats.entries += e.entries.size();
        for (size_t k = 0; k < e.entries.size(); k++)
            entries.push_back({e.entries[k], "{ " + hex(e.entries[k]) + ", " + std::to_string(id) + ", " + std::to_string(k) + " },"});
        declared << "    { " << part << ", " << id - part_first << ", " << range_count << ", " << e.ranges.size() << ", " << byte_count << " },\n";
        for (const auto& range : e.ranges) {
            range_rows << "    { " << hex(range.first) << ", " << range.second - range.first << " },\n";
            range_count++;
            for (uint32_t pc = range.first; pc < range.second; pc += 2) {
                const auto it = all_images[r.image].find(pc);
                const unsigned op = it != all_images[r.image].end() ? it->second.op : word(all_images[r.image].at(pc - 2).code + 2);
                bytes << (op >> 8) << "," << (op & 255) << ",";
                byte_count += 2;
            }
            bytes << "\n";
        }
    }
    if (code) *code << "PortFn *const port_part" << part << "[] = {" << table.str() << "};\n";
    std::stable_sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::ostream& out = open("port_table.c");
    out << "/* Written by m0recomp from a deepeel Saturn coverage v1 profile. */\n#include \"saturn_port.h\"\n";
    for (size_t k = 1; k <= part; k++) out << "extern PortFn *const port_part" << k << "[];\n";
    out << "PortFn *const *const port_parts[] = { 0,";
    for (size_t k = 1; k <= part; k++) out << " port_part" << k << ",";
    out << " };\nconst PortRegion port_regions[] = {\n" << declared.str() << "    { 0 } };\nconst PortRange port_ranges[] = {\n" << range_rows.str()
        << "    { 0 } };\nconst PortEntry port_entries[] = {\n";
    for (const auto& row : entries) out << "    " << row.second << "\n";
    out << "    { 0 } };\nconst PortPatch port_patches[] = {\n";
    size_t forms = 0;
    for (const auto& [pc, ops] : patches.any) for (uint16_t op : ops) { out << "    { " << hex(pc) << ", " << hex(op) << " },\n"; forms++; }
    out << "    { 0 } };\nconst uint32_t port_patch_count = " << forms << ";\nconst uint8_t port_bytes[] = {\n" << bytes.str() << "    0 };\nconst uint32_t port_region_count = " << all.size()
        << ", port_entry_count = " << entries.size() << ";\n";
    open("port_waits.txt") << "# wait loops: " << stats.waits.blocks << " one block, " << stats.waits.loops << " longer, " << stats.waits.delays << " delays; " << stats.waits.unknown
                           << " loops that may wait were not recognised\n" << waits.str();
    stats.regions = all.size();
    stats.parts = part;
    stats.edits = edited.size();
    return stats;
}

}  // namespace saturn_port
