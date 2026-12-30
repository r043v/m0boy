/* Z80 -> C for the Neo Geo sound CPU, through the shared translator
 * (m0boy/cpu/z80/translate.h).  A location is page << 16 | Z80 address: the
 * page carries bit 15 for SM1 and the physical ROM offset / 2 KiB, which
 * recovers the exact banked bytes the instruction was fetched from while the
 * low 11 bits of the address are the low bits of that offset.  The runtime
 * computes the same location from the live bank registers before each
 * dispatch.  Port instructions, HALT and RETN/RETI stay with the
 * interpreter, which also services interrupts and updates the banks. */
#include "z80_emitter.h"
#include "m0boy/cpu/z80/translate.h"
#include "z80.h"
#include <algorithm>
#include <set>
#include <sstream>

namespace m0boy::neogeo {
namespace {

using z80tr::Loc;
constexpr uint32_t SM1 = 0x8000u; /* page bit: SM1 instead of M */

int window_bits(uint16_t pc) {
    if (pc >= 0x8000u && pc < 0xc000u) return 14;
    if (pc >= 0xc000u && pc < 0xe000u) return 13;
    if (pc >= 0xe000u && pc < 0xf000u) return 12;
    if (pc >= 0xf000u && pc < 0xf800u) return 11;
    return -1;
}

uint32_t window_low(uint16_t pc) {
    if (pc < 0xc000u) return 0x8000u;
    if (pc < 0xe000u) return 0xc000u;
    if (pc < 0xf000u) return 0xe000u;
    return 0xf000u;
}

class NeoPlatform final : public z80tr::Platform {
public:
    NeoPlatform(RomView m, RomView sm1) : m_(m), sm1_(sm1) {}

    Loc make_loc(bool sm1, uint32_t off, uint16_t pc) const {
        return (((sm1 ? SM1 : 0u) | ((off >> 11) & 0x7fffu)) << 16) | pc;
    }
    static bool is_sm1(Loc l) { return ((l >> 16) & SM1) != 0; }
    static uint32_t off_of(Loc l) { return (((l >> 16) & 0x7fffu) << 11) | (static_cast<uint16_t>(l) & 0x7ffu); }

    /* a physical offset of M/SM1 really sitting at pc in the fixed or banked
     * windows */
    bool valid_loc(bool sm1, uint32_t off, uint16_t pc) const {
        if (pc >= 0xf800u) return false;
        if (pc < 0x8000u) return off == pc && off < 0x8000u && off < (sm1 ? sm1_.size : m_.size);
        if (sm1) return false;
        const int bits = window_bits(pc);
        if (bits < 0) return false;
        const uint32_t mask = (1u << bits) - 1u;
        if ((off & mask) != (pc & mask)) return false;
        return (off >> bits) <= 0xffu && m_.size != 0;
    }

    void select(Loc loc) override {
        sel_ = loc;
        sel_sm1_ = is_sm1(loc);
        sel_off_ = off_of(loc);
        sel_pc_ = static_cast<uint16_t>(loc);
    }
    uint8_t bus_read(uint16_t a) const override {
        const uint16_t pc = static_cast<uint16_t>(sel_);
        /* the instruction's own fetch: relative in the selected window */
        if (a < 0x8000u && sel_pc_ < 0x8000u) return fixed_byte(sel_sm1_, a);
        if (sel_pc_ >= 0x8000u && sel_pc_ < 0xf800u && a >= 0x8000u && a < 0xf800u &&
            window_bits(a) == window_bits(sel_pc_)) {
            const int64_t off = static_cast<int64_t>(sel_off_) + (static_cast<int64_t>(a) - sel_pc_);
            return m_byte(static_cast<uint32_t>(off));
        }
        /* a data access during the cycle measurement: fixed window under the
         * selected code's domain, RAM as zero, other banks by the power-on
         * identity mapping */
        if (a >= 0xf800u) return 0;
        if (a < 0x8000u) return fixed_byte(sel_sm1_, a);
        (void)pc;
        return m_byte(a);
    }
    bool in_code(Loc l) const override {
        if (!is_sm1(l)) {
            const uint16_t pc = static_cast<uint16_t>(l);
            if (pc < 0x8000u) return pc < m_.size && pc < 0x8000u;
            if (m_.size == 0 || pc >= 0xf800u) return false;
            const int bits = window_bits(pc);
            const uint32_t off = off_of(l);
            if (bits < 0) return false;
            const uint32_t mask = (1u << bits) - 1u;
            return (off & mask) == (pc & mask) && (off >> bits) <= 0xffu;
        }
        const uint16_t pc = static_cast<uint16_t>(l);
        return pc < 0x8000u && pc < sm1_.size;
    }
    uint8_t byte_at(Loc l) const override {
        const bool sm1 = is_sm1(l);
        const uint16_t pc = static_cast<uint16_t>(l);
        if (pc < 0x8000u) return fixed_byte(sm1, pc);
        if (sm1) return 0xff;
        return m_byte(off_of(l));
    }
    bool fits(Loc l, unsigned length) const override {
        const uint16_t pc = static_cast<uint16_t>(l);
        if (pc < 0x8000u) {
            const size_t sz = is_sm1(l) ? sm1_.size : m_.size;
            const size_t bound = std::min<size_t>(0x8000u, sz);
            return static_cast<size_t>(pc) + length <= bound;
        }
        if (pc >= 0xf800u) return false;
        const int bits = window_bits(pc);
        if (bits < 0) return false;
        const uint32_t win = 1u << bits;
        const uint32_t lo = window_low(pc);
        return static_cast<uint32_t>(pc) + length <= lo + win;
    }
    /* the run loop watches port writes (which move the banks), HALT and
     * RETI/RETN; everything else is the translator's */
    bool may_read_wz() const override {
        auto has_bit_hl = [](const uint8_t* p, size_t n) {
            for (size_t i = 0; i + 1 < n; i++)
                if (p[i] == 0xcb && (p[i + 1] & 0xc7) == 0x46) return true;
            return false;
        };
        return has_bit_hl(m_.bytes, m_.size) || has_bit_hl(sm1_.bytes, sm1_.size);
    }
    bool may_read_q() const override {
        auto has_scf = [](const uint8_t* p, size_t n) {
            for (size_t i = 0; i < n; i++) if (p[i] == 0x37 || p[i] == 0x3f) return true;
            return false;
        };
        return has_scf(m_.bytes, m_.size) || has_scf(sm1_.bytes, sm1_.size);
    }
    bool may_interrupt_li() const override {
        auto has_li = [](const uint8_t* p, size_t n) {
            for (size_t i = 0; i + 1 < n; i++)
                if (p[i] == 0xed && (p[i + 1] == 0x57 || p[i + 1] == 0x5f)) return true;
            return false;
        };
        return has_li(m_.bytes, m_.size) || has_li(sm1_.bytes, sm1_.size);
    }
    bool translatable(unsigned group, unsigned op) const override {
        if (group == 0) return op != 0x76 && op != 0xd3 && op != 0xdb;
        if (group != 2) return true;
        const unsigned x = op >> 6, y = (op >> 3) & 7, z = op & 7;
        if (x == 1) return z != 0 && z != 1 && z != 5;
        return !(x == 2 && y >= 4 && (z == 2 || z == 3));
    }
    z80tr::Dest resolve(Loc from, uint16_t a) const override {
        z80tr::Dest d;
        if (a >= 0xf800u) return d;
        const uint16_t fpc = static_cast<uint16_t>(from);
        if (a < 0x8000u) {
            if (fpc >= 0x8000u) return d; /* fixed domain unknown from banked code */
            const bool sm1 = is_sm1(from);
            if (valid_loc(sm1, a, a)) d.loc = make_loc(sm1, a, a);
            return d;
        }
        if (fpc < 0x8000u || fpc >= 0xf800u) return d;
        const int fb = window_bits(fpc), tb = window_bits(a);
        if (fb < 0 || tb < 0 || fb != tb) return d;
        const uint32_t mask = (1u << fb) - 1u;
        const uint32_t base = off_of(from) - (fpc & mask);
        const uint32_t off = base | (a & mask);
        if (valid_loc(false, off, a)) d.loc = make_loc(false, off, a);
        return d;
    }
    std::string banner() const override {
        return "/* Generated by m0recomp --system neogeo: Z80 sound CPU. Do not edit. */\n"
               "#include \"neogeo_z80.h\"\n"
               "#pragma GCC diagnostic ignored \"-Wunused-label\"\n";
    }
    std::string lookup(const std::vector<z80tr::Entry>& entries) const override {
        unsigned bits = 0;
        std::ostringstream o;
        o << z80tr::hash_tables(entries, true, bits);
        const size_t slots = size_t(1) << bits;
        o << "sg_fn ng_z80_lookup(uint32_t loc) {\n"
             "    unsigned h = ((uint32_t)loc * 0x9e3779b1u) >> " << (32 - bits) << ";\n"
             "    for (;;) {\n"
             "        const sg_slot_t i = entry_slot[h];\n"
             "        if (i == (sg_slot_t)~0u) return 0;\n"
             "        if (entry_pc[i] == loc) return entry_fn[i];\n"
             "        h = (h + 1) & " << (slots - 1) << ";\n"
             "    }\n}\n\n"
             "void ng_z80_sound_run(z80_t *cpu, uint64_t stop) {\n"
             "    ng_z80_cpu_ = cpu;\n"
             "    ng_z80_next_ = stop;\n"
             "    sg_stack_limit = SG_SP() - 32768u;\n"
             "    ng_z80_prepare_bus(cpu);\n"
             "    while (cpu->cycles < ng_z80_next_) { /* EI with an IRQ pending pulls it in */\n"
             "        const sg_fn f = ng_z80_lookup(ng_z80_loc(cpu, cpu->pc));\n"
             "        if (!f) break;\n"
             "        f();\n"
             "    }\n}\n";
        return o.str();
    }

private:
    uint8_t fixed_byte(bool sm1, uint16_t a) const {
        const RomView& r = sm1 ? sm1_ : m_;
        return a < r.size ? r.bytes[a] : 0xff;
    }
    uint8_t m_byte(uint32_t off) const {
        if (!m_.size) return 0xff;
        if (m_.size & (m_.size - 1)) off %= static_cast<uint32_t>(m_.size);
        else off &= static_cast<uint32_t>(m_.size - 1);
        return m_.bytes[off];
    }
    RomView m_, sm1_;
    Loc sel_ = 0;
    bool sel_sm1_ = false;
    uint32_t sel_off_ = 0;
    uint16_t sel_pc_ = 0;
};

std::vector<z80tr::HotLoc> hot_locations(const NeoPlatform& platform, bool sm1,
                                         const std::vector<SoundCovLine>& lines) {
    std::vector<z80tr::HotLoc> hot;
    std::set<z80tr::Loc> seen;
    for (const SoundCovLine& line : lines) {
        const uint32_t hits = line.hits > 0xffffffffu ? 0xffffffffu
                            : line.hits ? static_cast<uint32_t>(line.hits) : 1u;
        auto add = [&](uint16_t pc) {
            if (!platform.valid_loc(sm1, line.off, pc)) return;
            const z80tr::Loc loc = platform.make_loc(sm1, line.off, pc);
            if (!platform.in_code(loc) || !seen.insert(loc).second) return;
            hot.push_back({ loc, hits });
        };
        bool mapped = false;
        for (uint32_t cpu : line.cpu) {
            if (cpu > 0xffffu) continue;
            const uint16_t pc = static_cast<uint16_t>(cpu);
            if (platform.valid_loc(sm1, line.off, pc)) { add(pc); mapped = true; }
        }
        if (mapped) continue;
        /* no @ token: the power-on mapping, where M/SM1 below 8000 is at its
         * own address and the initial banks show M[8000-F7FF] at the same
         * addresses */
        if (line.off < 0x8000u) add(static_cast<uint16_t>(line.off));
        else if (!sm1 && line.off < 0xf800u) add(static_cast<uint16_t>(line.off));
    }
    return hot;
}

} // namespace

std::string emit_z80(RomView m, RomView sm1, const std::vector<SoundCovLine>& m_lines,
                     const std::vector<SoundCovLine>& sm1_lines, Z80EmitStats& stats) {
    NeoPlatform platform(m, sm1);
    std::vector<z80tr::HotLoc> hot = hot_locations(platform, false, m_lines);
    for (const z80tr::HotLoc& h : hot_locations(platform, true, sm1_lines)) hot.push_back(h);
    z80tr::Options options;
    options.precise = true; /* same instruction boundaries and time as the interpreter */
    /* Every instruction is a possible resume point: a region stops at the
     * sync before any instruction when the budget ends, and the next run
     * enters there. */
    options.entry_all = true;
    options.defer_refresh = true;
    options.max_instructions = 60000;
    options.io_out = "ng_z80_out";
    options.io_in = "ng_z80_in";
    z80tr::EmitStats es;
    std::string text = z80tr::translate(platform, hot, options, es);
    stats.compiled = es.compiled;
    stats.covered = es.covered;
    stats.speculative = es.speculative;
    stats.regions = es.regions;
    stats.entries = es.entries;
    stats.native = es.native;
    stats.generic = es.generic;
    return text;
}

} // namespace m0boy::neogeo
