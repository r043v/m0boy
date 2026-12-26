/* Z80 -> C for the Sega and MSX Z80 runtimes (sg_gen.h): the platform part
 * of the shared translator (m0boy/cpu/z80/translate.h). */
#include "m0boy/sg1000_emitter.h"
#include "m0boy/code_scan.h"
#include "z80.h"
#include "m0_msx_layout.h"
#include "m0_msx_bios.h"
#include <algorithm>
#include <cstring>
#include <map>
#include <sstream>

namespace m0boy::sg1000 {
namespace {

using z80tr::hex;

/* The simulated BIOS routine a CALL to this address runs (msx.c: the stub is
 * OUT (id),A ; RET), when it can run without the stub: -1 if none. */
static int msx_bios_direct(unsigned address) {
#define X(name, a, id, direct) if (direct && address == (a)) return (id);
    M0_MSX_BIOS(X)
#undef X
    return -1;
}

/* ---- code view ----------------------------------------------------------- */
struct Sandbox {
    std::span<const uint8_t> rom;
    const std::vector<uint8_t>* ram = nullptr; ///< C000-DFFF snapshot (--ram-image)
    bool banked = false, fixed_kib = true;
    bool msx = false;       ///< zero-based image of the ROM window only
    unsigned rom_start = 0;
    unsigned bank_shift = 14;
    unsigned page = 0;      ///< page of the decoded instruction's slot
    int slot = -1;          ///< its slot (-1: fixed area)
    int defaults[6] = { 0, 1, 2, 3, 4, 5 };
    uint16_t pc = 0;        ///< the instruction being decoded or measured: its bytes are code
    uint8_t ram_byte(uint16_t a) const {
        return ram && a >= 0xc000 && a < 0xc000 + ram->size() ? (*ram)[a - 0xc000] : 0;
    }
    /* The snapshot's bytes feed the RAM code's own bus (fetch and data: the
     * interpreter runs it on live RAM, whose frame-N state the snapshot of
     * the same session holds).  A ROM instruction still reads RAM as 0, the
     * model its measured timing always used. */
    bool ram_bus(uint16_t a) const {
        return pc >= 0xc000;
    }
    /* Bus of the decoded instruction: its own slot at its page, the others
     * at their usual pages; RAM reads 0, or the snapshot with --ram-image. */
    uint8_t read(uint16_t a) const {
        const size_t n = rom.size();
        if (msx && !banked) return a >= 0xc000 ? 0 : a >= rom_start && a < n ? rom[a] : 0xff;
        if (msx && a < rom_start) return a >= 0xc000 ? 0 : 0xff; /* the BIOS */
        if (!banked) {
            if (a >= 0xc000) return ram_bus(a) ? ram_byte(a) : 0;
            if (n && !(n & (n - 1))) return rom[a & (n - 1)];
            return a < n ? rom[a] : 0xff;
        }
        if (a >= 0xc000) return ram_bus(a) ? ram_byte(a) : 0;
        if (a < 0x400 && fixed_kib) return a < n ? rom[a] : 0xff;
        const int s = a >> bank_shift;
        const unsigned page = s == slot ? this->page : static_cast<unsigned>(defaults[s] < 0 ? s : defaults[s]);
        const size_t off = (static_cast<size_t>(page) << bank_shift) + (a & ((1u << bank_shift) - 1));
        return n ? rom[off % n] : 0xff;
    }
};
uint8_t sb_read(void* u, uint16_t a) { return static_cast<Sandbox*>(u)->read(a); }

/* ---- Z80 adapter of the shared speculative sweep (m0boy/code_scan.h) ---- */
struct Z80ScanCtx {
    Sandbox* sb;
    const EmitOptions* opt;
    size_t rom_size;
    unsigned page;      ///< page of the region (banked), 0 otherwise
    int slot;           ///< slot whose view the region decodes in (banked), -1 unbanked
    uint16_t addr_base; ///< CPU address of the region start
};

/* Known hardware: PSG 40-7F, VDP 80-BF, controller ports C0-FF on every
 * board; the Game Gear registers 00-06; the Master System I/O 3E/3F.  An
 * access to a known port is evidence of code; writing ROM is evidence of
 * data. */
static int z80_port_signal(unsigned port, const EmitOptions& opt) {
    if (opt.msx) return port == 0x98 || port == 0x99 || (port >= 0xa0 && port <= 0xa2) || (port >= 0xa8 && port <= 0xab);
    if (port >= 0x40) return 1;
    if (opt.mastersystem) return (port == 0x3e || port == 0x3f) ? 1 : 0;
    if (opt.banked && port <= 0x06) return 1;
    return 0;
}

static int z80_store_signal(uint16_t a, const EmitOptions& opt) {
    if (opt.msx) return a >= 0xc000 && a >= 0x10000u - opt.msx_ram ? 1 : 0; /* below C000 a slot decides */
    if (a < 0x8000) return -1;         /* writing ROM never happens */
    if (a >= 0xc000) return 1;         /* RAM */
    return opt.cart_ram ? 1 : 0;       /* 8000-BFFF: cartridge RAM when enabled */
}

static int z80_target_signal(uint16_t a, const EmitOptions& opt, size_t rom_size) {
    if (a >= 0xc000) return 0;         /* RAM code: the dispatcher handles it */
    if (opt.msx && a < opt.rom_start) return 0; /* the BIOS */
    if (!opt.banked && a >= rom_size) return -1;
    return 0;
}

static bool z80_scan_step(const void* ctxp, size_t pc, size_t end, m0boy::ScanStep* out) {
    const Z80ScanCtx* ctx = static_cast<const Z80ScanCtx*>(ctxp);
    const EmitOptions& opt = *ctx->opt;
    const uint16_t addr = static_cast<uint16_t>(ctx->addr_base + pc);
    auto slot_of = [&](uint16_t a) {
        return (a < 0x400 && opt.fixed_kib) || a >= 0xc000 ? -1 : a >> opt.bank_shift;
    };
    ctx->sb->slot = opt.banked ? slot_of(addr) : -1;
    ctx->sb->page = ctx->page;
    ctx->sb->pc = addr;
    z80_t c{};
    c.user = ctx->sb;
    c.read = sb_read;
    c.pc = addr;
    z80_decoded_t d{};
    if (!z80_decode(&c, &d)) return false;
    if (pc + d.length > end) return false;
    const uint16_t last = static_cast<uint16_t>(addr + d.length - 1);
    if (opt.banked && (slot_of(addr) != slot_of(last) || last < addr)) return false;

    out->length = d.length;
    out->terminator = false;
    out->access = 0;
    const unsigned op = d.opcode, x = op >> 6, y = (op >> 3) & 7, z = op & 7, p = y >> 1, q = y & 1;
    const uint16_t next = static_cast<uint16_t>(addr + d.length);
    if (d.group == 0) {
        if (x == 0 && z == 0 && y >= 2) { /* DJNZ / JR (cc) */
            const uint16_t target = static_cast<uint16_t>(next + static_cast<int8_t>(d.immediate));
            out->access = z80_target_signal(target, opt, ctx->rom_size);
            if (y == 3) out->terminator = true;
        } else if (x == 3) switch (z) {
        case 1:
            if (q && p == 0) out->terminator = true; /* RET */
            if (q && p == 2) out->terminator = true; /* JP (HL)/(IX)/(IY) */
            break;
        case 2: /* JP cc,nn */
            out->access = z80_target_signal(d.immediate, opt, ctx->rom_size);
            break;
        case 3:
            if (y == 0) { /* JP nn */
                out->terminator = true;
                out->access = z80_target_signal(d.immediate, opt, ctx->rom_size);
            } else if (y == 2 || y == 3) { /* OUT (n),A / IN A,(n) */
                out->access = z80_port_signal(d.immediate, opt);
            }
            break;
        case 4: /* CALL cc,nn */
            out->access = z80_target_signal(d.immediate, opt, ctx->rom_size);
            break;
        case 5:
            if (q && p == 0) out->access = z80_target_signal(d.immediate, opt, ctx->rom_size);
            break;
        default:
            break;
        }
        if (x == 0 && z == 2 && !q && p >= 2) /* LD (nn),HL / LD (nn),A: (BC)/(DE) have no immediate */
            out->access = z80_store_signal(d.immediate, opt);
    } else if (d.group == 2) {
        if (x == 1 && z == 5) out->terminator = true; /* RETI/RETN */
        else if (x == 1 && z <= 1) out->access = 1;   /* IN/OUT (C) */
        else if (x == 1 && z == 3 && !q) out->access = z80_store_signal(d.immediate, opt); /* LD (nn),rr */
    }
    return true;
}

class SegaPlatform final : public z80tr::Platform {
public:
    SegaPlatform(std::span<const uint8_t> rom, const EmitOptions& opt) : rom_(rom), opt_(opt) {
        sb_.rom = rom;
        sb_.ram = opt.ram.empty() ? nullptr : &opt_.ram;
        sb_.banked = opt.banked;
        sb_.fixed_kib = opt.fixed_kib;
        sb_.bank_shift = opt.bank_shift;
        sb_.msx = opt.msx;
        sb_.rom_start = opt.rom_start;
    }

    void begin(const std::vector<HotLoc>& hot) override;
    void select(Loc loc) override {
        const uint16_t addr = addr_of(loc);
        sb_.slot = opt_.banked ? paged_slot(addr) : -1;
        sb_.page = page_of(loc);
        for (int s = 0; s < (0xc000 >> opt_.bank_shift); s++) sb_.defaults[s] = defaults_[s];
        sb_.pc = addr;
    }
    uint8_t bus_read(uint16_t a) const override { return sb_.read(a); }
    int slot_of(uint16_t a) const override { return opt_.banked ? paged_slot(a) : -1; }
    bool fits(Loc loc, unsigned length) const override {
        const uint16_t addr = addr_of(loc);
        if (!opt_.banked) return addr + length <= rom_.size();
        /* banked: an instruction must not straddle two slots (or leave the fixed KiB) */
        const uint16_t last = static_cast<uint16_t>(addr + length - 1);
        return paged_slot(addr) == paged_slot(last) && last >= addr;
    }
    static uint16_t addr_of(Loc l) { return static_cast<uint16_t>(l); }
    static unsigned page_of(Loc l) { return l >> 16; }
    int paged_slot(uint16_t a) const {
        if (opt_.msx && a < opt_.rom_start) return -1;
        return (a < 0x400 && opt_.fixed_kib) || a >= 0xc000 ? -1 : a >> opt_.bank_shift;
    }
    /* ROM byte at a location (bus semantics of the runtime); the RAM
     * snapshot's bytes with --ram-image */
    uint8_t byte_at(Loc l) const override {
        const uint16_t a = addr_of(l);
        if (!opt_.banked) return sb_.read(a);
        if (a >= 0xc000) return sb_.ram_byte(a);
        const size_t n = rom_.size();
        if (a < 0x400 && opt_.fixed_kib) return a < n ? rom_[a] : 0xff;
        const size_t off = (static_cast<size_t>(page_of(l)) << opt_.bank_shift) + (a & ((1u << opt_.bank_shift) - 1));
        return n ? rom_[off % n] : 0xff;
    }
    bool in_code(Loc l) const override {
        const uint16_t a = addr_of(l);
        if (a >= 0xc000) return sb_.ram && a < 0xc000 + sb_.ram->size(); /* compiled RAM with --ram-image */
        if (opt_.msx && a < opt_.rom_start) return false;
        if (!opt_.banked) return a < rom_.size();
        if (a < 0x400 && opt_.fixed_kib) return a < rom_.size();
        return (static_cast<size_t>(page_of(l)) << opt_.bank_shift) < rom_.size();
    }
    /* Inside a long run of FF (RST 38) or 00 (NOP) bytes of ROM: padding.
     * An explorer that forks both sides of every branch walks into those
     * ramps (one RST 38 after another, each a call and a return site); real
     * code never runs sixteen RST 38 in a row, and 33 NOPs is a delay no
     * game needs compiled.  The interpreter still runs them if they ever
     * play.  Same thresholds as deepeel's coverage filter. */
    bool is_padding_ramp(Loc l) const override {
        const uint16_t a = addr_of(l);
        if (a >= 0xc000 || !in_code(l)) return false;
        const uint8_t v = byte_at(l);
        if (v != 0x00 && v != 0xff) return false;
        const unsigned need = v == 0xff ? 16 : 33;
        const int s = paged_slot(a);
        unsigned n = 1;
        for (unsigned k = 1; k < need && n < need; k++, n++) {
            const uint16_t b = static_cast<uint16_t>(a - k);
            if (b > a || paged_slot(b) != s || byte_at((l & 0xffff0000u) | b) != v) break;
        }
        for (unsigned k = 1; k < need && n < need; k++, n++) {
            const uint16_t b = static_cast<uint16_t>(a + k);
            if (b < a || b >= 0xc000 || paged_slot(b) != s || byte_at((l & 0xffff0000u) | b) != v) break;
        }
        return n >= need;
    }
    /* Constant reads that can be folded: unbanked ROM, or the fixed first KiB */
    bool rom_const(uint16_t a) const {
        if (opt_.msx && !opt_.banked) return a >= opt_.rom_start && a < rom_.size();
        if (opt_.banked) return opt_.fixed_kib && a < 0x400 && a < rom_.size();
        return a < (opt_.cart_ram ? 0x8000u : 0xc000u);
    }
    z80tr::Dest resolve(Loc from, uint16_t a) const override;
    bool remaps(uint16_t pc, uint16_t a, unsigned n) const override;
    std::string mem_read(uint16_t a) const override;
    std::string mem_write(uint16_t a, const std::string& v) const override;
    bool polled_ram(uint16_t a) const override { return a >= 0xc000; }
    int direct_call(uint16_t a) const override { return opt_.msx ? msx_bios_direct(a) : -1; }
    std::vector<Loc> roots() const override { return { 0x0000u, 0x0038u, 0x0066u }; }
    std::vector<Loc> seeds() const override {
        std::vector<Loc> v = roots();
        if (opt_.msx && opt_.msx_init)
            v.push_back(opt_.banked ? (Loc(m0_msx_initial_unit(opt_.msx_mapper, opt_.msx_init >> 13)) << 16) | opt_.msx_init : Loc(opt_.msx_init));
        return v;
    }
    void sweep(const z80tr::Seed& seed, const std::function<void()>& walk, EmitStats& stats) override;
    std::string banner() const override;
    std::string lookup(const std::vector<z80tr::Entry>& entries) const override;

private:
    std::span<const uint8_t> rom_;
    EmitOptions opt_;
    Sandbox sb_;
    int defaults_[6] = { -1, -1, -1, -1, -1, -1 }; ///< usual page of each slot (banked), -1: unknown
};

void SegaPlatform::begin(const std::vector<HotLoc>& hot) {
    if (opt_.banked) { /* usual page of each slot: the most played one */
        std::map<unsigned, uint64_t> count[6];
        for (const HotLoc& h : hot) { const int s = paged_slot(addr_of(h.loc)); if (s >= 0) count[s][page_of(h.loc)] += h.hits; }
        for (int s = 0; s < (0xc000 >> opt_.bank_shift); s++) {
            uint64_t best = 0;
            defaults_[s] = opt_.msx ? (s >= 2 ? static_cast<int>(m0_msx_initial_unit(opt_.msx_mapper, static_cast<unsigned>(s))) : -1) : s; /* power-on mapping */
            for (auto& [page, n] : count[s]) if (n > best) { best = n; defaults_[s] = static_cast<int>(page); }
        }
    }
}

/* Destination of a transfer to address a from instruction from.  Banked: the
 * fixed area is page 0; the caller's own slot keeps its page; another slot
 * takes its usual page, checked at run time; RAM and unknown pages go
 * through the dispatcher. */
z80tr::Dest SegaPlatform::resolve(Loc from, uint16_t a) const {
    z80tr::Dest d;
    if (!opt_.banked) { if (a < 0xc000 && a >= opt_.rom_start) d.loc = a; return d; }
    if (a >= 0xc000) return d;
    if (opt_.msx && a < opt_.rom_start) return d; /* the BIOS: the interpreter */
    if (a < 0x400 && opt_.fixed_kib) { d.loc = a; return d; }
    const int s = a >> opt_.bank_shift;
    if (paged_slot(addr_of(from)) == s) { d.loc = (Loc(page_of(from)) << 16) | a; return d; }
    if (defaults_[s] < 0) return d;
    d.loc = (Loc(defaults_[s]) << 16) | a;
    d.guard_slot = s;
    d.guard_page = static_cast<unsigned>(defaults_[s]);
    return d;
}

/* A constant store of n bytes at a that pages the slot of the code at pc:
 * FFFD slot 0, FFFE slot 1, FFFF and FFFC (cartridge RAM) slot 2;
 * Codemasters: 0000, 4000, 8000. */
bool SegaPlatform::remaps(uint16_t pc, uint16_t a, unsigned n) const {
    if (opt_.msx && opt_.banked) { /* a bank register, from code in any window */
        for (unsigned k = 0; k < n; k++) if (m0_msx_is_register(opt_.msx_mapper, static_cast<uint16_t>(a + k))) return true;
        return false;
    }
    const int s = opt_.banked ? paged_slot(pc) : -1;
    if (s < 0) return false;
    for (unsigned k = 0; k < n; k++) {
        const uint16_t b = static_cast<uint16_t>(a + k);
        if (opt_.bank_shift == 13) { if (b == 0xfff3 || b == 0xfffc) return true; continue; }
        if (!opt_.fixed_kib) { if (b < 0xc000 && !(b & 0x3fff) && (b >> 14) == s) return true; continue; }
        if (b < 0xfffc) continue;
        if ((b == 0xfffd ? 0 : b == 0xfffe ? 1 : 2) == s) return true;
    }
    return false;
}

/* Constant addresses: ROM folded, RAM indexed directly.  Banked: only the
 * fixed KiB folds; paged ROM is read through the map, and the mapper
 * registers (FFFC-FFFF) and the cartridge window are written by the bus. */
std::string SegaPlatform::mem_read(uint16_t a) const {
    if (rom_const(a)) return hex(byte_at(a), 2);
    if (opt_.msx) /* RAM at the top of the address space; the slots decide the rest */
        return a >= 0xc000 && a >= 0x10000u - opt_.msx_ram ? "machine.ram[" + hex(a - (0x10000u - opt_.msx_ram)) + "]" : "RD(" + hex(a) + ")";
    if (opt_.banked) {
        if (a >= 0xc000) return "machine.ram[" + hex(a & 8191u) + "]";
        return "RD(" + hex(a) + ")";
    }
    if (a >= 0xc000) return "machine.ram[" + hex(a & 1023u, 3) + "]";
    return "machine.cart_ram[" + hex(a & 8191u) + "]";
}
std::string SegaPlatform::mem_write(uint16_t a, const std::string& v) const {
    if (opt_.msx)
        return a >= 0xc000 && a >= 0x10000u - opt_.msx_ram ? "machine.ram[" + hex(a - (0x10000u - opt_.msx_ram)) + "] = " + v + ";"
                                                           : "sg_wr(" + hex(a) + ", " + v + ");";
    if (opt_.banked) {
        if (a >= 0xc000 && a < 0xfffc && !(opt_.bank_shift == 13 && a == 0xfff3)) return "machine.ram[" + hex(a & 8191u) + "] = " + v + ";";
        return "sg_wr(" + hex(a) + ", " + v + ");";
    }
    if (rom_const(a)) return "/* ROM */";
    if (a >= 0xc000) return "machine.ram[" + hex(a & 1023u, 3) + "] = " + v + ";";
    return "machine.cart_ram[" + hex(a & 8191u) + "] = " + v + ";";
}
void SegaPlatform::sweep(const z80tr::Seed& seed, const std::function<void()>& walk, EmitStats& stats) {
    if (opt_.aggressive_scan || opt_.infer_data_zones) {
        struct SweptRegion {
            m0boy::ScanResult scan;
            unsigned page = 0;
            int slot = -1;
            uint16_t addr_base = 0;
        };
        std::vector<SweptRegion> swept;
        std::vector<m0boy::ScanZone> zones; /* (page << 16 | page offset) keys */
        m0boy::ScanOptions scan_options;
        scan_options.min_instructions = 2;
        scan_options.pointer_lo = opt_.msx ? opt_.rom_start : 0x0000;
        scan_options.pointer_hi = 0xc000;
        const size_t page_bytes = size_t(1) << opt_.bank_shift;
        const size_t page_count = opt_.banked ? (rom_.size() + page_bytes - 1) / page_bytes : 1;
        for (size_t pi = 0; pi < page_count; pi++) {
            const size_t base = opt_.banked ? pi * page_bytes : opt_.msx ? opt_.rom_start : 0;
            const size_t size = opt_.banked ? std::min<size_t>(page_bytes, rom_.size() - base) : rom_.size() - base;
            SweptRegion region;
            region.page = opt_.banked ? static_cast<unsigned>(pi) : 0;
            region.slot = opt_.banked ? (pi == 0 ? 0 : 1) : -1;
            region.addr_base = opt_.banked && pi > 0 ? static_cast<uint16_t>(page_bytes) : opt_.msx ? static_cast<uint16_t>(opt_.rom_start) : 0x0000;
            Z80ScanCtx ctx{&sb_, &opt_, rom_.size(), region.page, region.slot, region.addr_base};
            m0boy::ScanAdapter adapter{&ctx, z80_scan_step};
            m0boy::scan_region(rom_.data() + base, size, adapter, scan_options, region.scan);
            const uint32_t zone_base = opt_.banked ? static_cast<uint32_t>(pi) << 16 : opt_.msx ? opt_.rom_start : 0;
            for (const m0boy::ScanZone& z : m0boy::scan_data_zones(region.scan, 512)) {
                zones.push_back({zone_base + z.start, zone_base + z.end, z.dominant});
                stats.data_bytes += z.end - z.start;
            }
            swept.push_back(std::move(region));
        }
        stats.data_zones = zones.size();
        if (opt_.aggressive_scan) {
            size_t seeded = 0;
            for (const SweptRegion& region : swept) {
                const m0boy::ScanResult& scan = region.scan;
                for (size_t off = 0; off < scan.klass.size(); ) {
                    if (scan.klass[off] != m0boy::ScanClass::Code) { off++; continue; }
                    const size_t run_start = off;
                    while (off < scan.klass.size() && scan.klass[off] == m0boy::ScanClass::Code) off++;
                    /* seed the run instruction by instruction; the budget and
                     * the decoder decide how much of it compiles */
                    size_t cur = run_start;
                    while (cur < off) {
                        const Loc a = region.page == 0
                            ? static_cast<Loc>(region.addr_base + cur)
                            : (static_cast<Loc>(region.page) << 16) |
                                  static_cast<uint16_t>(region.addr_base + cur);
                        const int got = seed(a);
                        if (got < 0) break;
                        seeded++;
                        if (!got) break;
                        select(a);
                        z80_t cpu{};
                        cpu.user = &sb_;
                        cpu.read = sb_read;
                        cpu.pc = static_cast<uint16_t>(a);
                        z80_decoded_t d{};
                        z80_decode(&cpu, &d);
                        cur += d.length;
                    }
                }
            }
            stats.swept = seeded;
            walk();
        }
    }
}

std::string SegaPlatform::banner() const {
    std::ostringstream o;
    o << "/* Generated by m0recomp --system " << (opt_.banked ? "gg" : opt_.msx ? "msx" : "sg1000") << ". Do not edit. */\n#include \"sg_gen.h\"\n"
      << "#pragma GCC diagnostic ignored \"-Wunused-label\"\n";
    return o.str();
}

std::string SegaPlatform::lookup(const std::vector<z80tr::Entry>& entries) const {
    unsigned bits = 0;
    std::ostringstream o;
    o << z80tr::hash_tables(entries, opt_.banked, bits);
    const size_t slots = size_t(1) << bits;
    o << "sg_fn sg_gen_lookup(uint16_t pc) {\n";
    if (opt_.banked && opt_.msx) /* the unit each window shows, while the slots show the cartridge there */
        o << "    if (pc >= 0xc000 || pc < 0x4000 || !(machine.cart_vis >> (pc >> 13) & 1)) return 0;\n"
          << "    const uint32_t loc = (uint32_t)machine.page[pc >> 13] << 16 | pc;\n";
    else if (opt_.banked) { /* the location of pc under the current mapping; RAM compiles with --ram-image */
        o << (opt_.ram.empty() ? std::string("    if (pc >= 0xc000) return 0;\n")
                               : std::string("    if (pc >= 0xc000) { /* the RAM snapshot's code: the plain pc keys it */\n"
                                             "        const uint32_t rloc = pc;\n"
                                             "        unsigned rh = ((uint32_t)rloc * 0x9e3779b1u) >> ") + std::to_string(32 - bits) + ";\n"
                                             "        for (;;) {\n"
                                             "            const sg_slot_t i = entry_slot[rh];\n"
                                             "            if (i == (sg_slot_t)~0u) return 0;\n"
                                             "            if (entry_pc[i] == rloc) return entry_fn[i];\n"
                                             "            rh = (rh + 1) & " + std::to_string(slots - 1) + ";\n"
                                             "        }\n"
                                             "    }\n");
        o << (opt_.fixed_kib ? "    const uint32_t loc = pc < 0x400 ? pc : (uint32_t)machine.page[pc >> " + std::to_string(opt_.bank_shift) + "] << 16 | pc;\n"
                             : "    const uint32_t loc = (uint32_t)machine.page[pc >> " + std::to_string(opt_.bank_shift) + "] << 16 | pc;\n");
    }
    else if (opt_.msx) /* the cartridge, and only while the slots show it there */
        o << "    if (pc >= 0xc000 || pc < " << hex(opt_.rom_start) << ") return 0;\n"
          << "    if (machine.rd_win[pc >> 13] != machine.rom + ((pc & 0xe000u) - " << hex(opt_.rom_start) << ")) return 0;\n"
          << "    const uint16_t loc = pc;\n";
    else
        o << "    const uint16_t loc = pc;\n";
    o << "    unsigned h = ((uint32_t)loc * 0x9e3779b1u) >> " << (32 - bits) << ";\n"
      << "    for (;;) {\n"
      << "        const sg_slot_t i = entry_slot[h];\n"
      << "        if (i == (sg_slot_t)~0u) return 0;\n"
      << "        if (entry_pc[i] == loc) return entry_fn[i];\n"
      << "        h = (h + 1) & " << (slots - 1) << ";\n"
      << "    }\n}\n";
    return o.str();
}

} // namespace

std::string emit_code(std::span<const uint8_t> rom, const std::vector<HotLoc>& hot_first,
                      const EmitOptions& options, EmitStats& stats) {
    SegaPlatform platform(rom, options);
    return z80tr::translate(platform, hot_first, options, stats);
}

} // namespace m0boy::sg1000
