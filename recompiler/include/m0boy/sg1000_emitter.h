#pragma once
#include "m0boy/cpu/z80/translate.h"
#include "m0boy/sg1000.h"
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace m0boy::sg1000 {

using Loc = z80tr::Loc;
using HotLoc = z80tr::HotLoc;
using EmitStats = z80tr::EmitStats;

struct EmitOptions : z80tr::Options {
    bool cart_ram = false;      ///< 8 KiB of cartridge RAM at 8000-BFFF
    /// Sega mapper (Game Gear): 0000-03FF fixed, three 16 KiB slots paged
    /// by FFFD-FFFF, 8 KiB of RAM at C000-FFFF.
    bool banked = false;
    bool fixed_kib = true; ///< banked: 0000-03FF always page 0 (Sega); false: Codemasters
    unsigned bank_shift = 14; ///< 16 KiB pages; Korean 150-in-1 uses six 8 KiB slots (13)
    bool mastersystem = false; ///< ports 3E/3F instead of the Game Gear 00-06 registers
    /// MSX: the ROM image handed to emit_code is addressed like the Z80 bus (bytes below
    /// rom_start are never code); ports 98/99 VDP, A0-A2 PSG, A8-AB PPI; RAM is the top
    /// msx_ram bytes of the address space; the BIOS (0000-3FFF) runs in the interpreter.
    bool msx = false;
    unsigned rom_start = 0;    ///< msx: address of the first ROM byte
    unsigned msx_ram = 0x2000; ///< msx: bytes of RAM at the top of the address space
    unsigned msx_init = 0;     ///< msx: INIT routine, a code entry
    unsigned msx_mapper = 0;   ///< msx: bank mapper (m0_msx_layout.h, 0: unbanked); with `banked`, 8 KiB units (bank_shift 13)
    bool aggressive_scan = true;  ///< seed sweep-validated unreached courses (GB aggressive scan)
    bool infer_data_zones = true; ///< static code/data sweep of the ROM before seeding
    /// 8 KiB snapshot of C000-DFFF from a played session: code the game wrote
    /// in RAM compiles at its own addresses (locations stay the plain pc).
    /// A later session that rewrites that code would diverge — check the
    /// host's run_hash against --interp.
    std::vector<uint8_t> ram;
};

/// Z80 -> C for the Sega Z80 runtimes (sg_gen.h): regions of native code
/// for the played (hot first) and statically reachable instructions.
std::string emit_code(std::span<const uint8_t> rom, const std::vector<HotLoc>& hot_first,
                      const EmitOptions& options, EmitStats& stats);

} // namespace m0boy::sg1000
