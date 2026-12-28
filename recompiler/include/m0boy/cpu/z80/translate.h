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
    bool port = false;          ///< true-port mode: direct calls, constant ports, waits to events, no cycles
    /// Without precise: still sync before every instruction, keeping the lazy
    /// flag analysis of the fast mode (exact stops with less flag work).
    bool sync_each_instruction = false;
    bool stack_guard = true;    ///< ENTER() at region entry (nested-region unwind)
    /// Without precise: also sync before an instruction once this many
    /// T-states have run since the last sync on the straight path (0: loop
    /// heads only), which bounds how late an interrupt is taken.
    unsigned sync_cycles = 0;
    /// Without precise: a sync right after each store that may reach a mapper
    /// register (any write but the stack's).
    bool sync_stores = false;
    /// Precise regions may keep the refresh counter in a local accumulator
    /// (SG_R_FLUSH, Neo Geo): ADV no longer masks and stores Z.r every
    /// instruction, only before a read of R, an event or a return.
    bool defer_refresh = false;
    std::string io_out = "sg1000_out", io_in = "sg1000_in";
    size_t max_instructions = 6000; ///< flash budget, in instructions
    size_t max_region_instructions = 200;
    std::vector<Loc> entries; ///< dynamic jump targets seen by profiling
    bool entry_all = false;   ///< every instruction is an entry of the dispatch
    std::string region_prefix = "r_"; ///< generated region function prefix (RAM code uses its own)
};

struct EmitStats {
    size_t covered = 0, compiled = 0, speculative = 0, regions = 0, entries = 0;
    size_t native = 0, generic = 0;
    size_t idle = 0;       ///< JR $, JP $ and flag-polling loops spent at once (SG_IDLE)
    size_t port_waits = 0; ///< true-port waits recognised (polling loops, self-jumps)
    std::vector<std::string> port_wait_rows;
    size_t ramps = 0;      ///< profiled instructions left out: runs of 00 (NOP) or FF (RST 38) padding
    size_t ram_variant_omissions = 0; ///< RAM instruction variants not statically compiled (>2 patches at one address)
    size_t ram_page_omissions = 0;    ///< RAM instructions left out after the 16 page limit
    size_t ram_patched = 0;           ///< RAM addresses whose patched operands are decoded at run time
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
    /// True for a RAM instruction whose operand bytes must be read at run time.
    virtual bool dynamic_operand(Loc) const { return false; }
    /// Bytes whose match guards the region: shorter for a dynamic instruction.
    virtual unsigned guarded_bytes(Loc, unsigned length) const { return length; }
    /// False: left to the interpreter whatever its place (group 0 base, 1 CB, 2 ED).
    virtual bool translatable(unsigned /*group*/, unsigned /*opcode*/) const { return true; }
    /// True when the program holds a BIT n,(HL) that can expose MEMPTR (WZ);
    /// otherwise the generated code need not maintain WZ at all.
    virtual bool may_read_wz() const { return true; }
    /// True when the program holds an SCF/CCF whose X/Y can depend on Q.
    virtual bool may_read_q() const { return true; }
    /// True when the program holds LD A,I or LD A,R (interrupt P/V case).
    virtual bool may_interrupt_li() const { return true; }
    /// Wait states added to each M1 cycle (MSX: one).
    virtual unsigned m1_wait() const { return 0; }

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
    /// Addresses the hardware enters (reset, interrupts): dispatch entries
    /// when the profile holds them.  Nothing is decoded on their account.
    virtual std::vector<Loc> vectors() const { return {}; }
    virtual std::string banner() const = 0;
    /// Statement(s) run on entry of a region made of these instructions
    /// (location, length): returns when the code is no longer there.
    virtual std::string region_guard(const std::vector<std::pair<Loc, unsigned>> &) const { return ""; }
    /// The dispatch from pc to a region function (r_<n>).
    virtual std::string lookup(const std::vector<Entry> &entries) const = 0;
};

/// Translate the instruction heads the profile holds (hottest first); no code is discovered here.
std::string translate(Platform &platform, const std::vector<HotLoc> &hot, const Options &options, EmitStats &stats);

std::string hex(unsigned v, int w = 4);
/// Open-addressing hash lookup over (key, region) pairs: tables and the
/// search loop of `fn sg_gen_lookup(uint16_t pc)`.
std::string hash_tables(const std::vector<Entry> &entries, bool wide_keys, unsigned &bits,
                        const std::string &region_prefix = "r_");

} // namespace m0boy::z80tr
