#include "m0boy/console_project.h"
#include "generator.h"
#include "../../cpu/m68k/emitter.h"
#include "z80_emitter.h"
#include "m0boy/deepeel_cov.h"
#include "m0boy/system.h"
extern "C" {
#include "neogeo_rom.h"
}
#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <vector>

namespace fs = std::filesystem;

namespace m0boy::neogeo {

std::optional<CartridgeInfo> inspect(const fs::path& path, std::string& error)
{
    if (!ng_cart_verify(path.string().c_str())) {
        error = "not a Neo Geo cartridge set";
        return std::nullopt;
    }
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    return CartridgeInfo{SystemId::neogeo, path.stem().string(), ec ? 0 : static_cast<size_t>(size), 0, "cartridge"};
}

namespace {
/* deepeel indexes the ROM regions one after the other, each on a 16 KiB
 * boundary: P, BIOS, M, SM1, then the graphics and sample ROMs. */
size_t banks(uint32_t size) { return (size_t(size) + 0x3fff) & ~size_t(0x3fff); }

// Which bytes of the program ROMs start an instruction, from deepeel's .cov;
// the sound ROMs' starts are collected with their physical offsets for the
// Z80 platform (m0boy/cpu/z80/translate.h).
std::vector<uint8_t> read_starts(const fs::path &path, const NgRoms &rom,
                                 std::vector<SoundCovLine> &m_lines,
                                 std::vector<SoundCovLine> &sm1_lines,
                                 std::string &error)
{
    std::ifstream in(path);
    std::vector<uint8_t> starts(banks(rom.p.size) + banks(rom.bios.size) + banks(rom.m.size) + banks(rom.sm1.size));
    const size_t mbase = banks(rom.p.size) + banks(rom.bios.size);
    const size_t sm1base = mbase + banks(rom.m.size);
    size_t found = 0;
    auto sound_line = [&](bool sm1, size_t at, const std::vector<uint32_t>& cpu, uint64_t hits) {
        const size_t base = sm1 ? sm1base : mbase;
        const size_t limit = sm1 ? banks(rom.sm1.size) : banks(rom.m.size);
        if (at < base || at >= base + limit) return;
        SoundCovLine l;
        l.off = static_cast<uint32_t>(at - base);
        l.cpu = cpu;
        l.hits = hits;
        (sm1 ? sm1_lines : m_lines).push_back(std::move(l));
    };
    deepeel::each_cov_line(in, [&](const deepeel::CovLine &line) {
        /* a static mark has no start bit: each of its bytes is offered */
        const bool static_only = line.code() && !(line.flags & deepeel::kExecuted);
        const bool start = (line.flags & deepeel::kStart) || static_only;
        if (start && line.at() < starts.size()) starts[line.at()] = 1, ++found;
        if (start) {
            sound_line(false, line.at(), line.cpu, line.hits);
            sound_line(true, line.at(), line.cpu, line.hits);
        }
    });
    /* "z80 ADDR BYTES" records (the same dialect as the Mega Drive profile):
     * match the bytes in the sound ROMs to recover their physical offset */
    in.clear();
    in.seekg(0);
    auto matches = [](NgRom r, size_t off, const std::vector<uint8_t>& bytes) {
        if (off >= r.size || bytes.empty()) return false;
        for (size_t k = 0; k < bytes.size(); ++k) {
            const size_t at = off + k;
            const uint8_t want = at < r.size ? r.bytes[at] : 0xff;
            if (want != bytes[k]) return false;
        }
        return true;
    };
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("z80 ", 0) != 0) continue;
        std::istringstream fields(line.substr(4));
        std::string address, hex, token;
        if (!(fields >> address >> hex)) continue;
        while (fields >> token) hex += token;
        if (hex.empty() || (hex.size() & 1u)) continue;
        unsigned long pc = 0;
        try { pc = std::stoul(address, nullptr, 16); } catch (...) { continue; }
        if (pc > 0xffffu) continue;
        std::vector<uint8_t> bytes;
        bool bad = false;
        for (size_t k = 0; k + 1 < hex.size(); k += 2) {
            try { bytes.push_back(static_cast<uint8_t>(std::stoul(hex.substr(k, 2), nullptr, 16))); }
            catch (...) { bad = true; break; }
        }
        if (bad || bytes.empty() || bytes.size() > 16) continue;
        if (pc < 0x8000u) {
            if (matches(rom.m, pc, bytes)) { m_lines.push_back({static_cast<uint32_t>(pc), {static_cast<uint32_t>(pc)}, 1}); ++found; }
            if (matches(rom.sm1, pc, bytes)) { sm1_lines.push_back({static_cast<uint32_t>(pc), {static_cast<uint32_t>(pc)}, 1}); ++found; }
        } else if (pc < 0xf800u && matches(rom.m, pc, bytes)) {
            m_lines.push_back({static_cast<uint32_t>(pc), {static_cast<uint32_t>(pc)}, 1});
            ++found;
        }
    }
    if (!found) {
        error = "no instruction start in " + path.string();
        starts.clear();
    }
    return starts;
}

bool write_file(const fs::path &path, const std::string &text)
{
    std::ofstream out(path, std::ios::binary);
    out << text;
    out.close();
    return bool(out);
}

// The C of both CPUs into `dir`, with the sources.cmake the runtime includes.
bool write_native(const fs::path &dir, const NgRoms &rom, const std::vector<uint8_t> &coverage,
                  const std::vector<SoundCovLine> &m_lines, const std::vector<SoundCovLine> &sm1_lines, std::string &error)
{
    // P-ROM: the first MiB at 0, the first bank at $200000 (the runtime only runs
    // it while that bank is mapped; the other banks stay interpreted).  Below $80
    // stand the vectors, which the BIOS can swap.  The build
    // boots the HLE BIOS, as deepeel does, so there is no BIOS code to compile.
    constexpr uint32_t bank = 0x100000;
    const uint32_t mapped = std::min<uint32_t>(rom.p.size, 2 * bank);
    std::vector<uint8_t> logical(mapped > bank ? 3 * bank : mapped, 0xff);
    std::copy_n(rom.p.bytes, std::min(mapped, bank), logical.begin());
    if (mapped > bank) std::copy_n(rom.p.bytes + bank, mapped - bank, logical.begin() + 2 * bank);
    std::set<uint32_t> starts;
    for (uint32_t i = 0; i < mapped; i += 2)
        if (coverage[i]) starts.insert(i < bank ? i : i + bank);

    m68k::EmitStats stats;
    std::vector<std::string> chunks;
    const std::string main_code = m68k::emit_m68k_banked(logical, starts, 0x80, stats, chunks);
    if (!stats.compiled) {
        error = "the coverage holds no 68000 code";
        return false;
    }
    std::vector<std::string> names{"main.c", "sound.c"};
    bool ok = write_file(dir / "main.c", main_code);
    for (size_t i = 0; i < chunks.size(); ++i) {
        names.push_back("main.c-" + std::to_string(i) + ".c");
        ok &= write_file(dir / names.back(), chunks[i]);
    }
    Z80EmitStats z80_stats;
    const std::string sound_code = emit_z80(
        {rom.m.bytes, rom.m.size}, {rom.sm1.bytes, rom.sm1.size}, m_lines, sm1_lines, z80_stats);
    ok &= write_file(dir / "sound.c", sound_code);
    std::string list = "set(NEOGEO_NATIVE_SOURCES\n";
    for (const auto &name : names) list += "    \"${CMAKE_CURRENT_LIST_DIR}/" + name + "\"\n";
    ok &= write_file(dir / "sources.cmake", list + ")\n");
    if (!ok) error = "cannot write " + dir.string();
    else std::cout << "68000=" << stats.compiled << '/' << starts.size() << " instructions/starts, " << stats.regions
                   << " regions; Z80=" << z80_stats.compiled << " instructions, " << z80_stats.regions
                   << " regions\n";
    return ok;
}
} // namespace

bool generate(const fs::path &targets, const fs::path &cart, const fs::path &coverage,
              const fs::path &output, std::string &error)
{
    NgRoms rom;
    char reason[256];
    if (!ng_cart_load(&rom, cart.string().c_str(), nullptr, nullptr, nullptr, reason, sizeof reason)) {
        error = reason;
        return false;
    }
    std::vector<SoundCovLine> m_lines, sm1_lines;
    const std::vector<uint8_t> map = read_starts(coverage, rom, m_lines, sm1_lines, error);
    bool ok = !map.empty();
    if (ok) {
        fs::remove_all(output / "native");
        fs::create_directories(output / "native");
        // the runtimes keep their places: they include each other by relative paths
        for (const char *dir : {"neogeo/runtime", "neogeo/host", "megadrive/runtime", "m68k/runtime", "sg1000/runtime",
                                "common/runtime", "consoles/pc"}) {
            fs::create_directories(output / dir);
            fs::copy(targets / dir, output / dir, fs::copy_options::recursive | fs::copy_options::overwrite_existing);
        }
        fs::copy_file(targets / "neogeo/pc/CMakeLists.txt", output / "CMakeLists.txt",
                      fs::copy_options::overwrite_existing);
        ok = write_native(output / "native", rom, map, m_lines, sm1_lines, error);
        if (ok) {
            project::PcProgram host; host.exe = "neogeo_host"; host.includes = {"neogeo/runtime", "m68k/runtime", "megadrive/runtime", "sg1000/runtime", "common/runtime", "consoles/pc"};
            host.sources = {"neogeo/host/neogeo_host.c", "neogeo/runtime/neogeo.c", "neogeo/runtime/neogeo_audio.c", "neogeo/runtime/neogeo_bios_hle.c",
                            "neogeo/runtime/neogeo_m68k.c", "neogeo/runtime/neogeo_rom.c", "megadrive/runtime/md_ym2612.c", "sg1000/runtime/z80.c",
                            "consoles/pc/pc_frontend.c"};
            host.globs = {"native/*.c"};
            host.defines = {"NG_NATIVE=1", "NEOGEO_HOST_SDL=1"};
            host.libs = {"archive", "z", "m"};
            project::write_manifest(output, {host});
        }
    }
    ng_roms_free(&rom);
    return ok;
}

} // namespace m0boy::neogeo
