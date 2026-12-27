#include "m0boy/console_project.h"
#include "generator.h"
#include "../../cpu/m68k/emitter.h"
#include "../../z80_chain_emit.h"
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
uint8_t read_rom(void *user, uint16_t address)
{
    const auto &rom = *static_cast<const NgRom *>(user);
    return address < rom.size ? rom.bytes[address] : 0xff;
}

size_t banks(uint32_t size);

size_t emit_sound(std::ostream &out, const std::vector<uint8_t> &coverage,
                  const NgRoms &rom, size_t base)
{
    out << "#include \"neogeo_native.h\"\n"
           "#define Z80_NATIVE_INLINE __attribute__((always_inline))\n"
           "#include \"z80_ops.h\"\n";
    std::map<std::array<unsigned, 8>, unsigned> functions;
    std::ostringstream entries;
    size_t count = 0;
    for (const auto &[domain, region] : {std::pair{NG_M, rom.m}, std::pair{NG_SM1, rom.sm1}}) {
        const char *name = domain == NG_M ? "NG_M" : "NG_SM1";
        entries << "    case " << name << ":\n    switch (off) {\n";
        for (size_t off = 0; off < region.size; ++off) {
            if (!coverage[base + off]) continue;
            NgRom view = {region.bytes + off, region.size - uint32_t(off)};
            z80_t cpu{};
            cpu.user = &view;
            cpu.read = read_rom;
            z80_decoded_t d;
            if (!z80_decode(&cpu, &d) || d.length > view.size) continue;
            const std::array<unsigned, 8> fields{d.immediate, d.length, d.opcode, d.index,
                                                d.group, d.displacement, d.refresh, d.extra_cycles};
            const auto [it, fresh] = functions.emplace(fields, functions.size());
            const unsigned id = it->second;
            if (fresh) {
                out << "static unsigned z_" << id << "(z80_t *cpu) {\n"
                       "    const z80_decoded_t d = {";
                for (unsigned value : fields) out << value << ", ";
                out << "};\n    return z80_execute(cpu, &d);\n}\n";
            }
            entries << "    case " << off << ": return (NgNativeSound){ z_" << id << ", "
                    << d.length << ", " << unsigned(d.opcode) << " };\n";
            ++count;
        }
        entries << "    default: break;\n    }\n    break;\n";
        base += banks(region.size);
    }
    out << "NgNativeSound ng_native_sound(NgDomain domain, uint32_t off) {\n"
           "    switch (domain) {\n" << entries.str()
        << "    default: break;\n    }\n    return (NgNativeSound){0};\n}\n";
    return count;
}
// The fixed window below $8000, once for the cartridge sound ROM and once for
// the BIOS one: instructions chained up to the next deadline (z80_chain_emit.h).
bool write_sound_chain(const std::string &path, const std::vector<uint8_t> &coverage,
                       const NgRoms &rom, size_t base, size_t &count)
{
    const std::string preamble =
        "#include \"neogeo_native.h\"\n"
        "#define Z80_NATIVE_INLINE __attribute__((always_inline))\n"
        "#define Z80_NATIVE_READ(c, a) ng_z80_read(c, a)\n"
        "#define Z80_NATIVE_WRITE(c, a, v) ng_z80_write(c, a, v)\n"
        "#include \"z80_ops.h\"\n"
        "#include \"z80_chain.h\"\n";
    unsigned file = 0;
    for (const auto &[name, region] : {std::pair{"ng_z80_chain_m", rom.m}, std::pair{"ng_z80_chain_sm1", rom.sm1}}) {
        const m0boy::z80chain::Rom window{region.bytes, std::min<size_t>(region.size, 0x8000)};
        for (const std::string &text : m0boy::z80chain::emit(
                 name, window, [&, at = base](size_t pc) { return coverage[at + pc] != 0; },
                 preamble, count)) {
            std::ofstream out(path + "-" + std::to_string(file++) + ".c");
            out << text;
            if (!out) return false;
        }
        base += banks(region.size);
    }
    return true;
}

/* deepeel indexes the ROM regions one after the other, each on a 16 KiB
 * boundary: P, BIOS, M, SM1, then the graphics and sample ROMs. */
size_t banks(uint32_t size) { return (size_t(size) + 0x3fff) & ~size_t(0x3fff); }

// Which bytes of the program ROMs start an instruction, from deepeel's .cov.
std::vector<uint8_t> read_starts(const fs::path &path, const NgRoms &rom, std::string &error)
{
    std::ifstream in(path);
    std::vector<uint8_t> starts(banks(rom.p.size) + banks(rom.bios.size) + banks(rom.m.size) + banks(rom.sm1.size));
    size_t found = 0;
    deepeel::each_cov_line(in, [&](const deepeel::CovLine &line) {
        /* a static mark has no start bit: each of its bytes is offered */
        const bool static_only = line.code() && !(line.flags & deepeel::kExecuted);
        if (((line.flags & deepeel::kStart) || static_only) && line.at() < starts.size()) starts[line.at()] = 1, ++found;
    });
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
bool write_native(const fs::path &dir, const NgRoms &rom, const std::vector<uint8_t> &coverage, std::string &error)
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
    const size_t base = banks(rom.p.size) + banks(rom.bios.size);
    std::ostringstream sound_code;
    const size_t sound = emit_sound(sound_code, coverage, rom, base);
    ok &= write_file(dir / "sound.c", sound_code.str());
    size_t chained = 0;
    ok &= write_sound_chain((dir / "sound.c").string(), coverage, rom, base, chained);
    for (unsigned i = 0; fs::exists(dir / ("sound.c-" + std::to_string(i) + ".c")); ++i)
        names.push_back("sound.c-" + std::to_string(i) + ".c");
    std::string list = "set(NEOGEO_NATIVE_SOURCES\n";
    for (const auto &name : names) list += "    \"${CMAKE_CURRENT_LIST_DIR}/" + name + "\"\n";
    ok &= write_file(dir / "sources.cmake", list + ")\n");
    if (!ok) error = "cannot write " + dir.string();
    else std::cout << "68000=" << stats.compiled << '/' << starts.size() << " instructions/starts, " << stats.regions
                   << " regions; Z80=" << sound << " starts, " << chained << " chained\n";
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
    const std::vector<uint8_t> map = read_starts(coverage, rom, error);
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
        ok = write_native(output / "native", rom, map, error);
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
