#pragma once
// The code of a Saturn disc, file by file, for the port build (saturn_port.h).  A file (decompressed when it is PRS)
// is a coherent piece of memory: what the profile saw somewhere in it says where the game loads it, and following its
// code from there finds what no run has reached yet.
#include "saturn_code.h"
#include "saturn_disc.h"
#include <array>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <unordered_map>

namespace saturn_static {

struct File {
    std::string name;
    std::vector<uint8_t> bytes;
    uint32_t base = 0;                 // where it is loaded, 0 unknown
    uint32_t given = 0;                // where the disc says it goes, 0 when it does not
    uint32_t start = 0;                // its first instruction, when the console jumps there: the first program
    bool rom = false;                  // the BIOS: at 0 and nowhere else
    size_t votes = 0, pointers = 0;    // profile rows and own pointers that agree with it
    std::map<uint32_t, uint64_t> code; // instruction address: hits, 0 when only followed
    std::set<uint32_t> heads;          // addresses reached by something else than the previous instruction or a branch
    size_t executed = 0;
    std::set<uint32_t> slots;          // of `code`, only seen in the delay slot of a branch: not followed from there
    std::map<uint32_t, std::set<uint16_t>> written;   // instructions the program itself replaces, and by what

    bool holds(uint32_t pc) const { return (base || rom) && !(pc & 1) && pc >= base && pc - base + 2 <= bytes.size(); }
    unsigned word(uint32_t pc) const { return bytes[pc - base] << 8 | bytes[pc - base + 1]; }
    uint32_t longword(uint32_t pc) const { return word(pc) << 16 | word(pc + 2); }
};

inline uint32_t flat(uint32_t address) { return address & 0x07ffffffu; }   // without the cache bits

namespace detail {

inline uint64_t key_of(const uint8_t* p) {
    uint64_t k = 0;
    for (int i = 0; i < 8; i++) k = k << 8 | p[i];
    return k;
}

inline bool prologue(unsigned op) { return (op & 0xff0f) == 0x2f06 || op == 0x4f22; }   // MOV.L Rm,@-R15 ; STS.L PR,@-R15

// The longs of a file that may be the address of a function, by their place modulo 4: read once for all the bases tried.
using Pointers = std::array<std::vector<uint32_t>, 4>;
inline Pointers pointers_of(const File& f) {
    Pointers out;
    for (size_t at = 0; at + 4 <= f.bytes.size(); at++) {
        if ((f.bytes[at] != 0x06 && f.bytes[at] != 0x00 && f.bytes[at] != 0x26) || f.bytes[at + 3] & 1) continue;
        out[at & 3].push_back(flat((uint32_t)f.bytes[at] << 24 | f.bytes[at + 1] << 16 | f.bytes[at + 2] << 8 | f.bytes[at + 3]));
    }
    for (auto& of : out) { std::sort(of.begin(), of.end()); of.erase(std::unique(of.begin(), of.end()), of.end()); }
    return out;
}

// How many functions of the file it points to itself when it is at `base`.
inline size_t own_pointers(const File& f, const Pointers& pointers, uint32_t base) {
    const auto& of = pointers[(4 - (base & 3)) & 3];
    size_t count = 0;
    for (auto it = std::lower_bound(of.begin(), of.end(), base); it != of.end() && *it - base + 2 <= f.bytes.size(); ++it)
        count += prologue((unsigned)(f.bytes[*it - base] << 8 | f.bytes[*it - base + 1]));
    return count;
}

// Where a file nobody has seen run is loaded: a program holds pointers to its own functions, and only its true address
// makes most of them fall on one.  0 when no address stands out.
inline uint32_t own_base(const File& f) {
    std::vector<uint32_t> functions;
    std::set<uint32_t> pointers;
    unsigned before = 0;
    for (size_t at = 0; at + 2 <= f.bytes.size(); at += 2) {
        const unsigned op = f.bytes[at] << 8 | f.bytes[at + 1];
        if (prologue(op) && !prologue(before)) functions.push_back((uint32_t)at);
        before = op;
    }
    for (size_t at = 0; at + 4 <= f.bytes.size(); at += 2) {
        const uint32_t to = (uint32_t)f.bytes[at] << 24 | f.bytes[at + 1] << 16 | f.bytes[at + 2] << 8 | f.bytes[at + 3];
        const uint32_t bank = flat(to) >> 20;
        if (!(to & 1) && ((to >> 24 & 0xdf) == 0x06 ? bank == 0x60 : (to >> 24 & 0xdf) == 0 && bank == 2)) pointers.insert(flat(to));
    }
    if (functions.size() < 8 || functions.size() * pointers.size() > 200000000u) return 0;
    if (f.bytes.size() > 1u << 20) return 0;
    std::array<std::vector<uint32_t>, 4> same;   // the functions by their place modulo 4: the file is loaded on a long
    for (const uint32_t at : functions) same[at & 3].push_back(at);
    uint32_t base = 0;
    size_t best = 0, second = 0;
    for (const uint32_t bank : {0x06000000u, 0x00200000u}) {
        std::vector<uint32_t> count((1u << 20) / 4);
        for (const uint32_t to : pointers) {
            if (to >> 20 != bank >> 20) continue;
            const uint32_t end = to - bank, room = (1u << 20) - (uint32_t)f.bytes.size();
            const auto& of = same[end & 3];
            for (auto at = std::lower_bound(of.begin(), of.end(), end > room ? end - room : 0); at != of.end() && *at <= end; ++at) count[(end - *at) / 4]++;
        }
        for (size_t k = 0; k < count.size(); k++) {
            if (count[k] > best) { second = best; best = count[k]; base = bank + (uint32_t)k * 4; }
            else second = std::max<size_t>(second, count[k]);
        }
    }
    return best >= 8 && best >= 2 * second ? base : 0;
}

// What a register holds while a straight run is followed.
struct Value {
    enum Kind { None, Const, Table } kind = None;
    uint32_t value = 0;                      // the constant, or the address of the table
    uint8_t width = 0, zero = 0, shift = 0;  // of a table's elements
    uint32_t plus = 0;                       // added to the element
    bool exact = true;                       // false: an unknown index was added to the constant
};

class Follower {
public:
    explicit Follower(File& file) : f(file) {}

    // Follows the code from `pc`.  A guess is dropped whole when it meets something that is not code.
    bool from(uint32_t pc, bool sure) {
        if (!f.holds(pc)) return false;
        if (f.code.count(pc) && !f.slots.count(pc)) { f.heads.insert(pc); return true; }
        fresh.clear();
        delayed.clear();
        stores.clear();
        read.clear();
        returns = false;
        std::vector<uint32_t> work{pc}, calls;
        found.clear();
        while (!work.empty()) {
            const uint32_t at = work.back();
            work.pop_back();
            if (!run(at, work, calls, sure)) return false;
        }
        if (!sure && (!returns || fresh.size() < 4 || data())) return false;
        literals.insert(read.begin(), read.end());
        for (uint32_t k : fresh) { f.code.emplace(k, 0); f.slots.erase(k); }
        for (uint32_t k : delayed) if (!fresh.count(k) && f.code.emplace(k, 0).second) f.slots.insert(k);
        written.insert(written.end(), stores.begin(), stores.end());
        f.heads.insert(pc);
        f.heads.insert(joined.begin(), joined.end());
        joined.clear();
        called.insert(called.end(), calls.begin(), calls.end());
        guesses.insert(guesses.end(), found.begin(), found.end());
        return true;
    }

    // What starts after the end of a flow, its constants and its padding aside: a function nothing names, or the place
    // where one that sets PR itself comes back.
    uint32_t next(uint32_t pc) const {
        while (f.holds(pc) && !f.code.count(pc) && (literals.count(pc) || f.word(pc) == 0 || f.word(pc) == 9)) pc += 2;
        return f.holds(pc) && !f.code.count(pc) ? pc : 0;
    }

    // The instructions the program writes over: a constant stored at a constant address, both seen in one run.  A byte that
    // makes a BT of a BF has only that other value.  A longword, or what starts a function, is a variable that data
    // around it made look like code.
    void replaced() {
        for (const Store& s : written) {
            const uint32_t at = s.at & ~1u;
            if (s.width == 4 || !f.code.count(at) || f.heads.count(at)) continue;
            const unsigned now = f.word(at);
            unsigned op = s.value & 0xffff;
            if (s.width == 1) op = s.at & 1 ? (now & 0xff00) | (s.value & 0xff) : (s.value & 0xff) << 8 | (now & 0xff);
            if (!s.known) {
                if (s.width != 1 || s.at & 1 || (now >> 8 & 0xf9) != 0x89) continue;
                op = now ^ 0x200;
            }
            if (op != now && saturn_decode((uint16_t)op).kind != SATURN_INVALID) f.written[at].insert((uint16_t)op);
        }
        written.clear();
    }

    std::vector<uint32_t> called, guesses;   // targets still to follow: of calls, and constants that may be code

private:
    File& f;
    struct Store { uint32_t at; unsigned width; uint32_t value; bool known; };
    std::set<uint32_t> fresh, joined, delayed;
    std::vector<Store> stores, written;
    std::set<uint32_t> read, literals;   // halfwords read as constants: by the flow being followed, by all the others
    std::vector<uint32_t> found;
    bool returns = false;

    bool known(uint32_t pc) const { return f.code.count(pc) || fresh.count(pc) || delayed.count(pc); }
    bool followed(uint32_t pc) const { return fresh.count(pc) || (f.code.count(pc) && !f.slots.count(pc)); }

    // Whether a guess is data that happens to decode: pointers in a row, or constants other code reads.
    bool data() const {
        const auto pointer = [&](uint32_t at) {
            const uint32_t to = f.holds(at + 2) ? f.longword(at) : 1;
            return to >> 24 == flat(f.base) >> 24 && f.holds(to);
        };
        for (uint32_t pc : fresh) {
            if (literals.count(pc) || read.count(pc)) return true;
            if (!(pc & 3) && fresh.count(pc + 4) && pointer(pc) && pointer(pc + 4)) return true;
        }
        return false;
    }

    void store(const Value& to, uint32_t plus, unsigned width, const Value& value) {
        if (to.kind == Value::Const && to.exact && f.holds(flat(to.value + plus) & ~1u)) stores.push_back({flat(to.value + plus), width, value.value, value.kind == Value::Const && value.exact});
    }

    // One straight run: to the end of the flow, or to known code.
    bool run(uint32_t pc, std::vector<uint32_t>& work, std::vector<uint32_t>& calls, bool sure) {
        std::array<Value, 16> r{};
        while (!followed(pc)) {
            if (!f.holds(pc)) return sure;
            const unsigned op = f.word(pc);
            const SaturnInsn i = saturn_decode((uint16_t)op);
            if (i.kind == SATURN_INVALID || (i.kind == SATURN_TRAP && !sure)) return sure;
            unsigned slot = 9;
            if (i.delay) {
                if (!f.holds(pc + 2)) return sure;
                slot = f.word(pc + 2);
                if (saturn_decode((uint16_t)slot).kind != SATURN_SEQ) return sure;
            }
            fresh.insert(pc);
            const uint32_t after = pc + (i.delay ? 4 : 2), target = pc + 4 + (uint32_t)i.displacement;
            switch (i.kind) {
            case SATURN_SEQ:
                step(op, pc, r);
                pc += 2;
                continue;
            case SATURN_CONDITIONAL:
                if (!f.holds(target)) { if (!sure) return false; }
                else work.push_back(target);
                break;
            case SATURN_BRANCH:
                if (!f.holds(target)) return sure;
                work.push_back(target);
                returns = true;    // may be the loop or the tail call of a function
                break;
            case SATURN_CALL:
                if ((op >> 12) == 11) { if (f.holds(target)) calls.push_back(target); else if (!sure) return false; }
                else if (!i.relative && r[i.reg].kind == Value::Const) calls.push_back(flat(r[i.reg].value));
                break;
            case SATURN_INDIRECT:
                if (r[i.reg].kind == Value::Const) calls.push_back(flat(r[i.reg].value + (i.relative ? pc + 4 : 0)));
                else if (r[i.reg].kind == Value::Table) table(r[i.reg], i.relative ? pc + 4 : 0, after, work);
                returns = true;
                break;
            case SATURN_RETURN: returns = true; break;
            default: break;
            }
            if (i.delay) { delayed.insert(pc + 2); step(slot, pc + 2, r); }
            if (i.kind != SATURN_CONDITIONAL && i.kind != SATURN_CALL) return true;
            if (i.kind == SATURN_CALL) for (unsigned k = 0; k < 8; k++) r[k] = Value{};   // R0-R7 do not outlive a call
            pc = after;
        }
        returns |= f.code.count(pc) != 0;   // it goes on in a function already known
        return true;
    }

    void step(unsigned op, uint32_t pc, std::array<Value, 16>& r) {
        const unsigned n = (op >> 8) & 15, m = (op >> 4) & 15, imm = op & 255;
        switch (op >> 12) {
        case 13: {
            const uint32_t at = (pc & ~3u) + 4 + imm * 4;
            r[n] = Value{};
            if (f.holds(at) && f.holds(at + 2)) {
                r[n].kind = Value::Const;
                r[n].value = f.longword(at);
                read.insert({at, at + 2});
                found.push_back(flat(r[n].value));
            }
            return;
        }
        case 9: {
            const uint32_t at = pc + 4 + imm * 2;
            r[n] = Value{};
            if (f.holds(at)) { r[n].kind = Value::Const; r[n].value = (uint32_t)(int16_t)f.word(at); read.insert(at); }
            return;
        }
        case 14: r[n] = Value{Value::Const, (uint32_t)(int32_t)(int8_t)imm}; return;
        case 12:
            if (n == 7) r[0] = Value{Value::Const, (pc & ~3u) + 4 + imm * 4};
            else if (n >= 4 && n != 8 && n < 12) r[0] = Value{};
            return;
        case 0:
            if ((op & 15) >= 12 && (op & 15) < 15) {
                const Value a = r[0], b = r[m];
                const bool first = a.kind == Value::Const && f.holds(flat(a.value)), second = b.kind == Value::Const && f.holds(flat(b.value));
                r[n] = Value{};
                if (first != second) r[n] = Value{Value::Table, flat(first ? a.value : b.value), (uint8_t)(1u << ((op & 15) - 12)), 0, 0, 0};
                return;
            }
            if ((op & 15) == 2 || (op & 15) == 10 || ((op & 15) == 9 && m == 2)) r[n] = Value{};
            return;
        case 3:
            if ((op & 15) == 12) {
                const Value a = r[n], b = r[m];
                if (a.kind == Value::Const && b.kind == Value::Const) { r[n].value += b.value; r[n].exact = a.exact && b.exact; }
                else if (a.kind == Value::Table && b.kind == Value::Const) r[n].plus += b.value;
                else if (a.kind == Value::Const && b.kind == Value::Table) { r[n] = b; r[n].plus += a.value; }
                else if (a.kind != Value::Const && b.kind != Value::Const) r[n] = Value{};
                else if (a.kind == Value::Const) r[n].exact = false;
                else { r[n] = b; r[n].exact = false; }   // table address + index: what @Rn then reads
                return;
            }
            if ((op & 15) >= 8) r[n] = Value{};
            return;
        case 6:
            switch (op & 15) {
            case 3: r[n] = r[m]; return;
            case 0: case 1: case 2:
                if (r[m].kind == Value::Const && f.holds(flat(r[m].value))) r[n] = Value{Value::Table, flat(r[m].value), (uint8_t)(1u << (op & 3)), 0, 0, 0};
                else r[n] = Value{};
                return;
            case 12: case 13: r[n] = r[m]; if (r[n].kind == Value::Table) r[n].zero = 1; return;
            case 14: case 15: r[n] = r[m]; return;
            case 4: case 5: case 6: r[m] = Value{}; r[n] = Value{}; return;
            default: r[n] = Value{}; return;
            }
        case 7:
            if (r[n].kind == Value::Const) r[n].value += (uint32_t)(int32_t)(int8_t)imm;
            else if (r[n].kind == Value::Table) r[n].plus += (uint32_t)(int32_t)(int8_t)imm;
            return;
        case 5: r[n] = Value{}; return;
        case 1: store(r[n], (op & 15) * 4, 4, r[m]); return;
        case 8:
            if (n < 2) store(r[m], (op & 15) << n, 1u << n, r[0]);
            if (n == 4 || n == 5) r[0] = Value{}; return;
        case 4: {
            const unsigned by = imm == 0x00 || imm == 0x20 ? 1 : imm == 0x08 ? 2 : 0;
            if (by && r[n].kind == Value::Table && !r[n].plus) r[n].shift = (uint8_t)(r[n].shift + by);
            else if ((op & 15) != 11 && (op & 15) != 14 && (op & 15) != 10 && imm != 0x10 && imm != 0x11 && imm != 0x15) r[n] = Value{};
            return;
        }
        case 2:
            if ((op & 15) < 3) store(r[n], 0, 1u << (op & 3), r[m]);
            if ((op & 15) >= 4 && (op & 15) < 7) r[n] = Value{};
            if ((op & 15) >= 9 && (op & 15) <= 13 && (op & 15) != 12) r[n] = Value{};
            return;
        default: return;
        }
    }

    // A switch: every element until the first target, the end of the file or an element that leads nowhere.
    void table(const Value& t, uint32_t origin, uint32_t after, std::vector<uint32_t>& work) {
        uint32_t limit = ~0u;
        std::vector<uint32_t> targets;
        (void)after;
        for (unsigned k = 0; k < 512; k++) {
            const uint32_t at = t.value + k * t.width;
            if (at + t.width > limit || at - f.base + t.width > f.bytes.size() || known(at & ~1u)) break;
            uint32_t v = t.width == 1 ? (uint32_t)(int32_t)(int8_t)f.bytes[at - f.base] : t.width == 2 ? (uint32_t)(int32_t)(int16_t)f.word(at) : f.longword(at);
            if (t.zero) v &= t.width == 1 ? 0xffu : 0xffffu;
            const uint32_t to = flat((v << t.shift) + t.plus + origin);
            if (!f.holds(to) || saturn_decode((uint16_t)f.word(to)).kind == SATURN_INVALID) break;
            if (to > t.value) limit = std::min(limit, to);
            targets.push_back(to);
        }
        if (targets.size() < 2) return;
        for (uint32_t to : targets) { work.push_back(to); joined.insert(to); }
    }
};

}  // namespace detail

// The files of a disc, PRS ones decompressed.  Those that are plainly something else than code are left out.
inline std::vector<File> read_disc(const std::vector<saturn_disc::File>& disc) {
    std::vector<File> out;
    for (const saturn_disc::File& on : disc) {
        File f;
        f.name = on.path;
        if (on.kind == SATURN_FILE_LOADS && !on.boot) {   // each part has its address
            SaturnLoad loads[SATURN_LOADS_MAX];
            const unsigned parts = saturn_loads(on.bytes.data(), on.bytes.size(), loads);
            for (unsigned p = 0; p < parts; p++) {
                const uint8_t* bytes = &on.bytes[loads[p].offset];
                if (loads[p].place != SATURN_PLACE_WORK || loads[p].packing || saturn_file_kind(bytes, loads[p].size) != SATURN_FILE_SH2) continue;
                File part;
                part.name = f.name + "+" + std::to_string(p);
                part.given = flat(loads[p].address);
                part.bytes.assign(bytes, bytes + loads[p].size);
                out.push_back(std::move(part));
            }
            continue;
        }
        if (on.boot) f.given = f.start = flat(on.boot);   // what the header of the disc boots
        else if (on.kind != SATURN_FILE_PRS && on.kind != SATURN_FILE_UNKNOWN && on.kind != SATURN_FILE_SH2) continue;
        if (on.bytes.size() > 1u << 20) continue;         // a bank of work RAM
        f.bytes = on.bytes;
        out.push_back(std::move(f));
    }
    return out;
}

// The image of a console's BIOS.
inline File read_bios(const std::string& path) {
    std::ifstream input(path, std::ios::binary);
    File f;
    f.name = "BIOS";
    f.rom = true;
    f.bytes.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    if (f.bytes.size() != 0x80000) throw std::runtime_error(path + ": not a Saturn BIOS of 512 KiB");
    return f;
}

// Finds where the files that hold code are loaded, and their code.  The others leave the list.
inline void explore(std::vector<File>& files, const std::vector<saturn_code::Row>& rows) {
    std::unordered_map<uint64_t, std::vector<const saturn_code::Row*>> where;
    for (const auto& row : rows) {
        if (row.pc & 1) continue;
        auto& same = where[detail::key_of(row.code)];
        if (std::none_of(same.begin(), same.end(), [&](const auto* r) { return r->pc == row.pc; })) same.push_back(&row);
    }
    std::set<uint32_t> bases;
    std::vector<std::map<uint32_t, size_t>> votes(files.size());
    std::vector<uint32_t> found(files.size());
    saturn_disc::each(files.size(), [&](size_t k) {
        const File& f = files[k];
        if (f.rom) return;
        if (f.given) { found[k] = f.given; return; }
        for (size_t at = 0; at + 16 <= f.bytes.size(); at += 2) {
            const auto it = where.find(detail::key_of(&f.bytes[at]));
            if (it == where.end() || it->second.size() > 4) continue;
            for (const auto* row : it->second) if (std::equal(row->code, row->code + 16, &f.bytes[at])) votes[k][flat(row->pc) - (uint32_t)at]++;
        }
        const auto best = std::max_element(votes[k].begin(), votes[k].end(), [](const auto& a, const auto& b) { return a.second < b.second; });
        found[k] = best != votes[k].end() && best->second >= 32 ? best->first : detail::own_base(f);
    });
    for (const uint32_t base : found) if (base) bases.insert(base);
    // files that share a library agree with the profile at shifted addresses: their own pointers settle it
    saturn_disc::each(files.size(), [&](size_t k) {
        File& f = files[k];
        if (f.rom) return;
        if (f.given) { f.base = f.given; return; }
        const detail::Pointers pointers = detail::pointers_of(f);
        for (uint32_t base : bases) {
            const size_t p = detail::own_pointers(f, pointers, base), v = votes[k].count(base) ? votes[k][base] : 0;
            if (p + v / 16 > f.pointers + f.votes / 16) { f.base = base; f.pointers = p; f.votes = v; }
        }
    });
    files.erase(std::remove_if(files.begin(), files.end(), [](const File& f) {
        return !f.rom && !f.given && !(f.base && (f.pointers >= 6 || f.votes >= 32));
    }), files.end());

    std::set<uint32_t> outside;   // what a file calls in another one
    for (unsigned pass = 0; pass < 3; pass++) {
        const std::set<uint32_t> asked = outside;
        std::vector<std::set<uint32_t>> calls(files.size());
        saturn_disc::each(files.size(), [&](size_t k) {
            File& f = files[k];
            detail::Follower follow(f);
            const auto drain = [&] {
                std::set<uint32_t> tried;
                while (!follow.called.empty() || !follow.guesses.empty()) {
                    const bool sure = !follow.called.empty();
                    auto& from = sure ? follow.called : follow.guesses;
                    const uint32_t to = from.back();
                    from.pop_back();
                    if (!f.holds(to)) { if (sure) calls[k].insert(to); continue; }
                    if (sure) follow.from(to, saturn_decode((uint16_t)f.word(to)).kind != SATURN_INVALID);
                    else if (tried.insert(to).second && detail::prologue(f.word(to))) follow.from(to, false);
                }
            };
            if (pass == 0) {
                for (const auto& row : rows) {
                    const uint32_t pc = flat(row.pc);
                    if (pc & 1 || !f.holds(pc) || !f.holds(pc + 6) || !std::equal(row.code, row.code + 8, &f.bytes[pc - f.base])) continue;
                    if (!f.code.count(pc) || f.slots.count(pc)) follow.from(pc, true);
                    f.code[pc] = std::max<uint64_t>(f.code[pc], std::max<uint64_t>(row.hits, 1));
                }
                if (f.start) follow.from(f.start, true);
                if (f.rom) follow.from(flat(f.longword(0)), true);   // the reset
                drain();
                for (const auto& [pc, hits] : f.code) f.executed += hits != 0;
                for (uint32_t at = (f.base + 3) & ~3u; f.holds(at) && f.holds(at + 2); at += 4) follow.guesses.push_back(flat(f.longword(at)));
                drain();
                // what a pointer names without a prologue: leaf functions, the states of an object
                for (uint32_t at = (f.base + 3) & ~3u; f.holds(at) && f.holds(at + 2); at += 4)
                    if (const uint32_t to = f.longword(at); (to >> 24 & 0xdf) == flat(f.base) >> 24 && !f.code.count(at) && !f.code.count(flat(to))) follow.from(flat(to), false);
                drain();
                // functions no pointer names: a prologue nothing else explains, whose whole flow is valid code
                for (uint32_t at = f.base; f.holds(at); at += 2)
                    if (!f.code.count(at) && detail::prologue(f.word(at)) && (at == f.base || !detail::prologue(f.word(at - 2)))) follow.guesses.push_back(at);
                drain();
                std::set<uint32_t> tried;
                for (bool more = true; more;) {
                    more = false;
                    for (auto it = f.code.begin(); it != f.code.end(); ++it) {
                        const uint32_t at = f.code.count(it->first + 2) ? 0 : follow.next(it->first + 2);
                        if (at && tried.insert(at).second && follow.from(at, false)) more = true;
                    }
                    drain();
                }
            }
            for (uint32_t pc : asked) if (f.holds(pc)) follow.from(pc, false);
            drain();
            follow.replaced();
        });
        for (const auto& to : calls) outside.insert(to.begin(), to.end());
    }
}

}  // namespace saturn_static
