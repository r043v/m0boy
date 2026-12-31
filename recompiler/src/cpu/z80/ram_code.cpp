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
    std::vector<uint8_t> image; ///< logical window, indexed by address - base
    std::vector<uint8_t> used;
    std::set<uint16_t> starts;  ///< guest addresses of instruction heads
    uint16_t base = 0;
    bool add(const RamInstruction &in) {
        if (starts.count(in.address)) return false;
        const size_t off = static_cast<size_t>(in.address - base);
        for (size_t k = 0; k < in.bytes.size(); k++)
            if (used[off + k] && image[off + k] != in.bytes[k]) return false;
        for (size_t k = 0; k < in.bytes.size(); k++) {
            image[off + k] = in.bytes[k];
            used[off + k] = 1;
        }
        starts.insert(in.address);
        return true;
    }
};

class RamPlatform final : public Platform {
public:
    RamPlatform(const std::vector<RamInstruction> &executed, RamLayout layout, std::string header,
                bool cache_guards, const std::string &io_out, const std::string &io_in, unsigned m1_wait, EmitStats &stats)
        : base_(layout.base), size_(layout.size), phys_size_(layout.phys_size),
          header_(std::move(header)), cache_guards_(cache_guards), io_out_(io_out), io_in_(io_in), m1_wait_(m1_wait) {
        mask_ = phys_size_ ? phys_size_ - 1u : 0u;
        auto fresh = [&] {
            Page p;
            p.image.assign(size_, 0);
            p.used.assign(size_, 0);
            p.base = base_;
            return p;
        };
        auto valid = [&](const RamInstruction &in) {
            if (in.bytes.empty() || in.bytes.size() > 4) return false;
            if (in.address < base_) return false;
            const uint32_t off = static_cast<uint32_t>(in.address - base_);
            if (off + in.bytes.size() > size_) return false;
            if (phys_size_ && (off & mask_) + in.bytes.size() > phys_size_) return false;
            return true;
        };
        /* Unique observed variants, by guest address. */
        std::map<uint16_t, std::vector<std::vector<uint8_t>>> variants;
        for (const RamInstruction &in : executed) {
            if (!valid(in)) continue;
            auto &v = variants[in.address];
            bool seen = false;
            for (const auto &b : v) if (b == in.bytes) { seen = true; break; }
            if (!seen) v.push_back(in.bytes);
        }
        std::vector<RamInstruction> list;
        for (auto &[address, all] : variants) {
            std::map<uint8_t, std::vector<std::vector<uint8_t>>> by_op;
            for (const auto &b : all) by_op[b[0]].push_back(b);
            bool dynamic = false;
            for (const auto &[op, v] : by_op) if (v.size() >= 3) dynamic = true;
            if (dynamic) {
                dynamic_.insert(address);
                stats.ram_patched++;
                for (auto &[op, v] : by_op) {
                    list.push_back({address, v.front()});
                    stats.ram_variant_omissions += v.size() - 1u;
                }
            } else {
                for (const auto &b : all) list.push_back({address, b});
            }
        }
        for (const RamInstruction &in : list) {
            bool placed = false;
            for (Page &p : pages_)
                if ((placed = p.add(in))) break;
            if (!placed && pages_.size() < MAX_PAGES) {
                pages_.push_back(fresh());
                pages_.back().add(in);
                placed = true;
            }
            if (!placed) stats.ram_page_omissions++;
        }
        /* the variants' neighbours, so that their regions are not cut short */
        for (size_t k = 1; k < pages_.size(); k++) {
            const std::set<uint16_t> own = pages_[k].starts;
            for (const RamInstruction &in : list) {
                if (!pages_[0].starts.count(in.address)) continue;
                auto near = own.lower_bound(static_cast<uint16_t>(std::max<int>(0, static_cast<int>(in.address) - 32)));
                if (near != own.end() && *near <= in.address + 32) pages_[k].add(in);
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
        if (page_ >= pages_.size() || a < base_) return 0;
        const size_t off = static_cast<size_t>(a - base_);
        return off < size_ ? pages_[page_].image[off] : 0;
    }
    bool in_code(Loc loc) const override {
        const size_t p = loc >> 16;
        return p < pages_.size() && pages_[p].starts.count(static_cast<uint16_t>(loc));
    }
    uint8_t byte_at(Loc loc) const override {
        const size_t p = loc >> 16;
        const uint16_t a = static_cast<uint16_t>(loc);
        if (p >= pages_.size() || a < base_) return 0;
        const size_t off = static_cast<size_t>(a - base_);
        return off < size_ ? pages_[p].image[off] : 0;
    }
    bool fits(Loc loc, unsigned length) const override {
        const uint16_t a = static_cast<uint16_t>(loc);
        if (a < base_) return false;
        const uint32_t off = static_cast<uint32_t>(a - base_);
        if (off + length > size_) return false;
        return !phys_size_ || (off & mask_) + length <= phys_size_;
    }
    bool dynamic_operand(Loc loc) const override {
        return dynamic_.count(static_cast<uint16_t>(loc)) != 0;
    }
    unsigned guarded_bytes(Loc loc, unsigned length) const override {
        return dynamic_operand(loc) ? 1u : length;
    }
    unsigned m1_wait() const override { return m1_wait_; }
    bool may_read_wz() const override {
        if (!dynamic_.empty()) return true;
        for (const Page& p : pages_)
            for (unsigned off = 0; off + 1 < size_; off++)
                if (p.image[off] == 0xcb && (p.image[off + 1] & 0xc7) == 0x46) return true;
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
        const uint32_t page = from & 0xffff0000u;
        /* Try the exact address, then its mirrors inside the logical window. */
        const std::vector<Loc> candidates = [&] {
            std::vector<Loc> c;
            c.push_back(page | a);
            c.push_back(a);
            if (phys_size_ && size_ > phys_size_) {
                for (uint32_t k = 1; (k * phys_size_) < size_; k++) {
                    const uint32_t alias = static_cast<uint32_t>(a - base_) + k * phys_size_;
                    if (alias < size_) {
                        const uint16_t aa = static_cast<uint16_t>(base_ + alias);
                        c.push_back(page | aa);
                        c.push_back(aa);
                    }
                }
            }
            return c;
        }();
        for (Loc loc : candidates)
            if (in_code(loc)) { d.loc = loc; break; }
        return d;
    }
    std::string mem_read(uint16_t a) const override { return "RD(" + hex(a) + ")"; }
    std::string mem_write(uint16_t a, const std::string &v) const override {
        return "WR(" + hex(a) + ", " + v + ");";
    }
    bool polled_ram(uint16_t a) const override {
        return a >= base_ && static_cast<uint32_t>(a - base_) < size_;
    }
    std::string banner() const override {
        return "/* Generated by m0recomp: Z80 code of RAM. Do not edit. */\n#include \"" + header_ +
               "\"\n#pragma GCC diagnostic ignored \"-Wunused-label\"\n";
    }
    std::string region_guard(const std::vector<std::pair<Loc, unsigned>> &insns) const override {
        std::string test;
        const Page &page = pages_[insns.front().first >> 16];
        struct Block { uint16_t from; unsigned len; };
        std::vector<Block> blocks;
        auto map = [&](uint16_t a) { return static_cast<uint32_t>(a - base_) & mask_; };
        for (size_t i = 0; i < insns.size();) {
            uint16_t from = static_cast<uint16_t>(insns[i].first);
            unsigned len = insns[i].second;
            if (!len) { i++; continue; }
            uint32_t phys_end = map(from) + len;
            for (i++; i < insns.size();) {
                const uint16_t nf = static_cast<uint16_t>(insns[i].first);
                const unsigned nl = insns[i].second;
                if (nf != static_cast<uint16_t>(from + len) || map(nf) != phys_end) break;
                len += nl;
                phys_end = map(nf) + nl;
                i++;
            }
            blocks.push_back({from, len});
        }
        for (const Block &b : blocks) {
            std::ostringstream o;
            const size_t off = static_cast<size_t>(b.from - base_);
            o << "z80_ram_guard(" << hex(b.from) << ", \"";
            for (unsigned k = 0; k < b.len; k++) o << "\\x" << hex(page.image[off + k], 2).substr(2);
            o << "\", " << b.len << ")";
            test += (test.empty() ? "" : " || ") + o.str();
            for (unsigned k = 0; k < b.len; k++) {
                const uint32_t phys = map(static_cast<uint16_t>(b.from + k));
                code_[phys >> 3] |= static_cast<uint8_t>(1u << (phys & 7));
            }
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
            o << "static sg_fn sg_gen_lookup(uint16_t pc) { (void)pc; return " << region_prefix_ << "0; }\n";
        } else {
            o << "static sg_fn sg_gen_lookup(uint16_t pc) {\n    switch (pc) {\n";
            for (size_t i = 0; i < sorted.size();) {
                const uint16_t a = static_cast<uint16_t>(sorted[i].loc);
                o << "    case " << hex(a) << ":";
                if (i + 1 == sorted.size() || static_cast<uint16_t>(sorted[i + 1].loc) != a) { /* the region checks */
                    o << " return " << region_prefix_ << sorted[i++].region << ";\n";
                    continue;
                }
                for (; i < sorted.size() && static_cast<uint16_t>(sorted[i].loc) == a; i++)
                    o << " if (g_" << sorted[i].region << "()) return " << region_prefix_ << sorted[i].region << ";";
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
    void prepare() {
        const size_t phys = phys_size_ ? phys_size_ : size_;
        code_.assign((phys + 7) / 8, 0);
    }
    const std::string &region_prefix() const { return region_prefix_; }

private:
    uint16_t base_;
    uint32_t size_;
    uint32_t phys_size_ = 0;
    uint32_t mask_ = 0;
    std::string header_;
    bool cache_guards_ = false;
    std::string io_out_, io_in_;
    unsigned m1_wait_ = 0;
    std::vector<Page> pages_;
    size_t page_ = 0;
    mutable std::vector<std::string> guards_;
    mutable std::vector<uint8_t> code_;
    std::set<uint16_t> dynamic_;
    std::string region_prefix_ = "zram_r_";
};
} // namespace

std::string emit_ram_code(const std::vector<RamInstruction> &executed, const RamLayout &layout,
                          const std::string &header, EmitStats &stats,
                          bool sync_each_instruction, bool cache_guards, bool stack_guard,
                          const std::string &io_out, const std::string &io_in, unsigned m1_wait, unsigned block_cycles) {
    RamPlatform platform(executed, layout, header, cache_guards, io_out, io_in, m1_wait, stats);
    platform.prepare();
    Options options;
    /* the faithful machine: the interpreter's time, instruction by instruction */
    /* block_cycles (true port): cycles counted by straight blocks, events
     * polled at loop heads, after stores and at most that many T-states apart */
    options.precise = !sync_each_instruction && !block_cycles;
    options.sync_cycles = block_cycles;
    options.sync_each_instruction = sync_each_instruction;
    options.stack_guard = stack_guard;
    options.entry_all = true;   /* an event may stop anywhere: resume there */
    /* RAM holds one program after another and a profile cannot tell their
     * bytes apart: a region is refused whole, so keep its guard short */
    options.max_region_instructions = 8;
    options.max_instructions = 60000;
    options.region_prefix = platform.region_prefix();
    options.io_out = io_out;
    options.io_in = io_in;
    const std::string code = translate(platform, platform.locations(), options, stats);
    return block_cycles ? "#define SG_PRECISE 0\n" + code : code;
}

std::string emit_ram_code(const std::vector<RamInstruction> &executed, unsigned ram_size,
                          const std::string &header, EmitStats &stats,
                          bool sync_each_instruction, bool cache_guards, bool stack_guard) {
    RamLayout layout;
    layout.base = 0;
    layout.size = ram_size;
    layout.phys_size = ram_size;
    return emit_ram_code(executed, layout, header, stats, sync_each_instruction, cache_guards, stack_guard);
}

} // namespace m0boy::z80tr
