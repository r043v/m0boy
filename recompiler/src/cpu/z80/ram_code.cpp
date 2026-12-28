/* Platform of the shared translator for code held in RAM (ram_code.h).
 * Instructions seen with different bytes at one address (two drivers, patched
 * operands) go to different pages: each page is one consistent image, and a
 * region runs only while RAM holds the bytes it was translated from. */
#include "m0boy/cpu/z80/ram_code.h"
#include "z80.h"
#include <algorithm>
#include <map>
#include <set>
#include <sstream>

namespace m0boy::z80tr {
namespace {

constexpr size_t MAX_PAGES = 16;

struct Page {
    std::vector<uint8_t> image;
    std::vector<uint8_t> used;
    std::set<uint16_t> starts;
    bool add(const RamInstruction &in) {
        if (starts.count(in.address)) return false;
        for (size_t k = 0; k < in.bytes.size(); k++)
            if (used[in.address + k] && image[in.address + k] != in.bytes[k]) return false;
        for (size_t k = 0; k < in.bytes.size(); k++) {
            image[in.address + k] = in.bytes[k];
            used[in.address + k] = 1;
        }
        starts.insert(in.address);
        return true;
    }
};

class RamPlatform final : public Platform {
public:
    RamPlatform(const std::vector<RamInstruction> &executed, unsigned size, std::string header, bool cache_guards)
        : size_(size), header_(std::move(header)), cache_guards_(cache_guards) {
        auto fresh = [&] { return Page{std::vector<uint8_t>(size_), std::vector<uint8_t>(size_), {}}; };
        /* One opcode seen with many operands at one address is a patched
         * operand: left to the interpreter, so that the code around it stays
         * translated whatever its value. */
        std::map<std::pair<uint16_t, uint8_t>, unsigned> variants;
        for (const RamInstruction &in : executed)
            if (!in.bytes.empty()) variants[{in.address, in.bytes[0]}]++;
        std::vector<const RamInstruction *> list;
        for (const RamInstruction &in : executed)
            if (!in.bytes.empty() && in.address + in.bytes.size() <= size_ && variants[{in.address, in.bytes[0]}] < 3)
                list.push_back(&in);
        for (const RamInstruction *in : list) {
            bool placed = false;
            for (Page &p : pages_)
                if ((placed = p.add(*in))) break;
            if (!placed && pages_.size() < MAX_PAGES) {
                pages_.push_back(fresh());
                pages_.back().add(*in);
            }
        }
        /* the variants' neighbours, so that their regions are not cut short */
        for (size_t k = 1; k < pages_.size(); k++) {
            const std::set<uint16_t> own = pages_[k].starts;
            for (const RamInstruction *in : list) {
                if (!pages_[0].starts.count(in->address)) continue;
                auto near = own.lower_bound(static_cast<uint16_t>(std::max(0, in->address - 32)));
                if (near != own.end() && *near <= in->address + 32) pages_[k].add(*in);
            }
        }
    }

    std::vector<HotLoc> locations() const {
        std::vector<HotLoc> v;
        for (size_t p = 0; p < pages_.size(); p++)
            for (uint16_t a : pages_[p].starts) v.push_back({static_cast<Loc>(p) << 16 | a, 1});
        return v;
    }

    void select(Loc loc) override { page_ = loc >> 16; }
    uint8_t bus_read(uint16_t a) const override {
        return page_ < pages_.size() && a < size_ ? pages_[page_].image[a] : 0;
    }
    bool in_code(Loc loc) const override {
        const size_t p = loc >> 16;
        return p < pages_.size() && pages_[p].starts.count(static_cast<uint16_t>(loc));
    }
    uint8_t byte_at(Loc loc) const override {
        const size_t p = loc >> 16;
        const uint16_t a = static_cast<uint16_t>(loc);
        return p < pages_.size() && a < size_ ? pages_[p].image[a] : 0;
    }
    bool fits(Loc loc, unsigned length) const override { return static_cast<uint16_t>(loc) + length <= size_; }
    bool may_read_wz() const override {
        for (const Page& p : pages_)
            for (unsigned a = 0; a + 1 < size_; a++)
                if (p.image[a] == 0xcb && (p.image[a + 1] & 0xc7) == 0x46) return true;
        return false;
    }
    bool may_read_q() const override { return true; }
    /* HALT, EI, the ports and RETI/RETN change what the run loop watches */
    bool translatable(unsigned group, unsigned op) const override {
        if (group == 0) return op != 0x76 && op != 0xfb && op != 0xd3 && op != 0xdb;
        if (group != 2) return true;
        const unsigned x = op >> 6, y = (op >> 3) & 7, z = op & 7;
        if (x == 1) return z != 0 && z != 1 && z != 5;
        return !(x == 2 && y >= 4 && (z == 2 || z == 3));
    }
    bool may_interrupt_li() const override { return true; }
    Dest resolve(Loc from, uint16_t a) const override {
        Dest d;
        for (Loc loc : {static_cast<Loc>((from & 0xffff0000u) | a), static_cast<Loc>(a)})
            if (in_code(loc)) { d.loc = loc; break; }
        return d;
    }
    std::string mem_read(uint16_t a) const override {
        return a < size_ ? "z80r.ram[" + hex(a) + "]" : "sg_rd(" + hex(a) + ")";
    }
    bool polled_ram(uint16_t a) const override { return a < size_; }
    std::string banner() const override {
        return "/* Generated by m0recomp: Z80 code of RAM. Do not edit. */\n#include \"" + header_ +
               "\"\n#pragma GCC diagnostic ignored \"-Wunused-label\"\n";
    }
    std::string region_guard(const std::vector<std::pair<Loc, unsigned>> &insns) const override {
        std::string test;
        const Page &page = pages_[insns.front().first >> 16];
        for (size_t i = 0; i < insns.size();) {
            const unsigned from = static_cast<uint16_t>(insns[i].first);
            unsigned to = from + insns[i].second;
            for (i++; i < insns.size() && static_cast<uint16_t>(insns[i].first) <= to; i++)
                to = std::max(to, static_cast<uint16_t>(insns[i].first) + insns[i].second);
            std::ostringstream o;
            o << "memcmp(z80r.ram + " << hex(from) << ", \"";
            for (unsigned a = from; a < to; a++) o << "\\x" << hex(page.image[a], 2).substr(2);
            o << "\", " << (to - from) << ")";
            test += (test.empty() ? "" : " || ") + o.str();
            for (unsigned a = from; a < to; a++) code_[a / 8] |= static_cast<uint8_t>(1u << (a & 7));
        }
        guards_.push_back(test);
        if (cache_guards_)
            return "    static _Thread_local uint32_t guard_epoch_ = ~0u;\n"
                   "    if (guard_epoch_ != z80r.epoch) { if (" + test + ") return; guard_epoch_ = z80r.epoch; }\n";
        return "    if (" + test + ") return;\n";
    }
    /* The dispatch tries, at each address, the regions that hold it. */
    std::string lookup(const std::vector<Entry> &entries) const override {
        std::ostringstream o;
        std::vector<Entry> sorted = entries;
        std::stable_sort(sorted.begin(), sorted.end(), [](const Entry &a, const Entry &b) {
            return static_cast<uint16_t>(a.loc) < static_cast<uint16_t>(b.loc);
        });
        std::set<int> needed_;
        for (size_t i = 0; i + 1 < sorted.size(); i++)
            if (static_cast<uint16_t>(sorted[i].loc) == static_cast<uint16_t>(sorted[i + 1].loc))
                needed_.insert({sorted[i].region, sorted[i + 1].region});
        o << "\n";
        for (size_t r = 0; r < guards_.size(); r++)
            if (needed_.count(static_cast<int>(r))) o << "static int g_" << r << "(void) { return !(" << guards_[r] << "); }\n";
        if (guards_.size() == 1) {
            /* the one region's switch tells whether pc is one of its entries;
             * a pc outside it returns without progress, like a 0 lookup */
            o << "static sg_fn sg_gen_lookup(uint16_t pc) { (void)pc; return r_0; }\n";
        } else {
            o << "static sg_fn sg_gen_lookup(uint16_t pc) {\n    switch (pc) {\n";
            for (size_t i = 0; i < sorted.size();) {
                const uint16_t a = static_cast<uint16_t>(sorted[i].loc);
                o << "    case " << hex(a) << ":";
                if (i + 1 == sorted.size() || static_cast<uint16_t>(sorted[i + 1].loc) != a) { /* the region checks */
                    o << " return r_" << sorted[i++].region << ";\n";
                    continue;
                }
                for (; i < sorted.size() && static_cast<uint16_t>(sorted[i].loc) == a; i++)
                    o << " if (g_" << sorted[i].region << "()) return r_" << sorted[i].region << ";";
                o << " return 0;\n";
            }
            o << "    default: return 0;\n    }\n}\n";
        }
        o << "const uint8_t z80_ram_code[" << code_.size() << "] = {";
        for (size_t i = 0; i < code_.size(); i++) o << (i % 16 ? " " : "\n    ") << unsigned(code_[i]) << ",";
        o << "\n};\nZ80_RAM_DISPATCH\n";
        return o.str();
    }
    size_t page_count() const { return pages_.size(); }
    void prepare() { code_.assign((size_ + 7) / 8, 0); }

private:
    unsigned size_;
    std::string header_;
    bool cache_guards_ = false;
    std::vector<Page> pages_;
    size_t page_ = 0;
    mutable std::vector<std::string> guards_;
    mutable std::vector<uint8_t> code_;
};

} // namespace

std::string emit_ram_code(const std::vector<RamInstruction> &executed, unsigned ram_size, const std::string &header,
                          EmitStats &stats, bool sync_each_instruction, bool cache_guards, bool stack_guard) {
    RamPlatform platform(executed, ram_size, header, cache_guards);
    platform.prepare();
    Options options;
    /* the faithful machine: the interpreter's time, instruction by instruction */
    options.precise = !sync_each_instruction;
    options.sync_each_instruction = sync_each_instruction;
    options.stack_guard = stack_guard;
    options.entry_all = true;   /* an event may stop anywhere: resume there */
    options.max_instructions = 60000;
    return translate(platform, platform.locations(), options, stats);
}

} // namespace m0boy::z80tr
