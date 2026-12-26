#pragma once
/* Z80 -> C, shared by every platform that recompiles Z80 code.
 *
 * The translator groups instructions into regions, one C function each,
 * computes flags only when read and adds cycles in batches.  The generated
 * code uses the runtime interface of targets/common/runtime/z80_region.h
 * (Z, CY/ADV, SYNC, sg_rd/sg_wr...); what differs between platforms --
 * where the code is, how addresses map, guards, the dispatch table -- is a
 * Platform. */
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace m0boy::z80tr {

/// Code location: page << 16 | Z80 address.  A page is a ROM bank, or a
/// version of code held in RAM; flat code uses page 0, a location is then
/// the address itself.
using Loc = uint32_t;
constexpr Loc NOLOC = 0xffffffffu;

/// A played location with the executions the profile recorded.
struct HotLoc {
    Loc loc;
    uint32_t hits;
};

struct Options {
    bool precise = false;       ///< sync before every instruction (faithful, differential tests)
    /// Without precise: also sync before an instruction once this many
    /// T-states have run since the last sync on the straight path (0: loop
    /// heads only), which bounds how late an interrupt is taken.
    unsigned sync_cycles = 0;
    /// Without precise: a sync right after each store that may reach a mapper
    /// register (any write but the stack's).
    bool sync_stores = false;
    std::string io_out = "sg1000_out", io_in = "sg1000_in";
    size_t max_instructions = 6000; ///< flash budget, in instructions
    size_t max_region_instructions = 200;
    std::vector<Loc> entries; ///< dynamic jump targets seen by profiling
    bool entry_all = false;   ///< every instruction is an entry of the dispatch
};

struct EmitStats {
    size_t covered = 0, compiled = 0, speculative = 0, regions = 0, entries = 0;
    size_t native = 0, generic = 0;
    size_t idle = 0;       ///< JR $, JP $ and flag-polling loops spent at once (SG_IDLE)
    size_t swept = 0;      ///< instructions added by the speculative sweep
    size_t data_zones = 0; ///< inferred data zones (>= 512 bytes)
    size_t data_bytes = 0; ///< ROM bytes inside those zones
    size_t ramps = 0;      ///< profiled instructions left out: runs of 00 (NOP) or FF (RST 38) padding
    std::vector<uint32_t> locations; ///< every compiled instruction (Loc), ascending
};

/* Where control goes: a location, and a slot whose page must be checked at
 * run time (guard_slot < 0: none; loc NOLOC: dispatch). */
struct Dest {
    Loc loc = NOLOC;
    int guard_slot = -1;
    unsigned guard_page = 0;
};

/// A location the dispatcher may enter, and the region function holding it.
struct Entry {
    Loc loc;
    int region;
};

/// Adds one swept instruction: -1 nothing added (present, budget, not
/// decodable), 0 added and control does not fall through, 1 added.
using Seed = std::function<int(Loc)>;

class Platform {
public:
    virtual ~Platform() = default;

    /* ---- code bytes --------------------------------------------------- */
    /// Following bus_read calls are those of the instruction at loc.
    virtual void select(Loc loc) = 0;
    /// Fetch and data bus of the instruction being decoded or measured.
    virtual uint8_t bus_read(uint16_t a) const = 0;
    virtual bool in_code(Loc loc) const = 0;
    virtual uint8_t byte_at(Loc loc) const = 0;
    /// The instruction of `length` bytes at loc may be compiled.
    virtual bool fits(Loc loc, unsigned length) const = 0;
    /// False: left to the interpreter whatever its place (group 0 base, 1 CB, 2 ED).
    virtual bool translatable(unsigned /*group*/, unsigned /*opcode*/) const { return true; }
    virtual bool is_padding_ramp(Loc) const { return false; }

    /* ---- memory map --------------------------------------------------- */
    /// Paged slot of an address, -1: the mapping does not move there.
    virtual int slot_of(uint16_t) const { return -1; }
    virtual Dest resolve(Loc from, uint16_t a) const = 0;
    /// A constant store of n bytes at a pages the slot of the code at pc.
    virtual bool remaps(uint16_t, uint16_t, unsigned) const { return false; }
    /// C expression / statement of a data access at a constant address.
    virtual std::string mem_read(uint16_t a) const;
    virtual std::string mem_write(uint16_t a, const std::string &v) const;
    /// Nothing but an interrupt handler or another bus master writes a.
    virtual bool polled_ram(uint16_t) const { return false; }
    /// A CALL the runtime serves without running guest code: its OUT id.
    virtual int direct_call(uint16_t) const { return -1; }

    /* ---- program layout ----------------------------------------------- */
    /// Before anything is decoded.
    virtual void begin(const std::vector<HotLoc> &) {}
    /// Vectors the hardware enters (reset, interrupts).
    virtual std::vector<Loc> roots() const = 0;
    /// Static entry points of the reachability walk.
    virtual std::vector<Loc> seeds() const { return roots(); }
    /// Adds instructions the walk did not reach.
    virtual void sweep(const Seed &, const std::function<void()> & /*walk*/, EmitStats &) {}
    virtual std::string banner() const = 0;
    /// Statement(s) run on entry of a region made of these instructions
    /// (location, length): returns when the code is no longer there.
    virtual std::string region_guard(const std::vector<std::pair<Loc, unsigned>> &) const { return ""; }
    /// The dispatch from pc to a region function (r_<n>).
    virtual std::string lookup(const std::vector<Entry> &entries) const = 0;
};

/// Translate what `hot` played (hottest first) and what is reachable from it.
std::string translate(Platform &platform, const std::vector<HotLoc> &hot, const Options &options, EmitStats &stats);

std::string hex(unsigned v, int w = 4);
/// Open-addressing hash lookup over (key, region) pairs: tables and the
/// search loop of `fn sg_gen_lookup(uint16_t pc)`.
std::string hash_tables(const std::vector<Entry> &entries, bool wide_keys, unsigned &bits);

} // namespace m0boy::z80tr
