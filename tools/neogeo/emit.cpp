#include "../../recompiler/src/system/megadrive/emitter.h"
#include "../../recompiler/src/z80_chain_emit.h"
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

namespace {
constexpr unsigned start_flags = 0xc0; // COV1 natural and forced instruction starts.

uint32_t read_u32(std::istream &in)
{
    uint32_t value = 0;
    for (unsigned shift = 0; shift < 32; shift += 8)
        value |= uint32_t(uint8_t(in.get())) << shift;
    return value;
}

uint8_t read_rom(void *user, uint16_t address)
{
    const auto &rom = *static_cast<const NgRom *>(user);
    return address < rom.size ? rom.bytes[address] : 0xff;
}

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
            if (!(coverage[base + off] & start_flags)) continue;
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
        base += region.size;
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
                 name, window, [&, at = base](size_t pc) { return (coverage[at + pc] & start_flags) != 0; },
                 preamble, count)) {
            std::ofstream out(path + "-" + std::to_string(file++) + ".c");
            out << text;
            if (!out) return false;
        }
        base += region.size;
    }
    return true;
}
} // namespace

int main(int argc, char **argv)
{
    if (argc != 6) {
        std::cerr << "usage: emit-neogeo cart.zip neogeo.zip coverage.bin main.c sound.c\n";
        return 2;
    }
    NgRoms rom;
    char error[256];
    if (!ng_cart_load(&rom, argv[1], argv[2], nullptr, nullptr, error, sizeof error)) {
        std::cerr << error << '\n';
        return 1;
    }
    std::ifstream profile(argv[3], std::ios::binary);
    char magic[4] = {};
    profile.read(magic, 4);
    const uint32_t size = read_u32(profile);
    const size_t expected = rom.p.size + rom.bios.size + rom.m.size + rom.sm1.size +
                            rom.s.size + rom.sfix.size + rom.c.size + rom.v.size + rom.lo.size;
    std::vector<uint8_t> coverage;
    if (profile && std::string(magic, 4) == "COV1" && size == expected) {
        coverage.resize(size);
        profile.read(reinterpret_cast<char *>(coverage.data()), size);
    }
    if (!profile || coverage.empty()) {
        std::cerr << "invalid Neo Geo COV1 coverage layout\n";
        ng_roms_free(&rom);
        return 1;
    }

    // Top Hunter exposes its first MiB directly and the second at $200000.
    // The BIOS appears at $c00000. Its vector and mirror aliases stay interpreted.
    constexpr uint32_t bank = 0x100000, bios = 0xc00000;
    std::vector<uint8_t> logical(bios + rom.bios.size, 0xff);
    std::copy_n(rom.p.bytes, bank, logical.begin());
    std::copy_n(rom.p.bytes + bank, rom.p.size - bank, logical.begin() + 2 * bank);
    std::copy_n(rom.bios.bytes, rom.bios.size, logical.begin() + bios);
    std::set<uint32_t> starts;
    for (uint32_t i = 0; i < rom.p.size; i += 2)
        if (coverage[i] & start_flags) starts.insert(i < bank ? i : i + bank);
    for (uint32_t i = 0; i < rom.bios.size; i += 2)
        if (coverage[rom.p.size + i] & start_flags) starts.insert(bios + i);

    m0boy::megadrive::EmitStats stats;
    std::ofstream main_code(argv[4]), sound_code(argv[5]);
    std::vector<std::string> chunks;
    main_code << m0boy::megadrive::emit_m68k_bus(logical, starts, stats, chunks);
    bool wrote_chunks = true;
    for (size_t i = 0; i < chunks.size(); ++i) {
        std::ofstream file(std::string(argv[4]) + "-" + std::to_string(i) + ".c");
        file << chunks[i];
        file.close();
        wrote_chunks &= bool(file);
    }
    const size_t sound = emit_sound(sound_code, coverage, rom, rom.p.size + rom.bios.size);
    size_t chained = 0;
    wrote_chunks &= write_sound_chain(argv[5], coverage, rom, rom.p.size + rom.bios.size, chained);
    ng_roms_free(&rom);
    main_code.close();
    sound_code.close();
    std::cout << "68000=" << stats.compiled << '/' << starts.size()
              << " starts, " << stats.regions << " pages; Z80=" << sound << " starts, " << chained << " chained\n";
    return main_code && sound_code && wrote_chunks && stats.compiled && sound ? 0 : 1;
}
