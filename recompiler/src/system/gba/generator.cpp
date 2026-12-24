#include "generator.h"
#include "m0boy/console_project.h"
#include "m0boy/gba_aot.h"
#include "m0boy/system.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <iterator>

namespace fs = std::filesystem;

namespace m0boy::gba {
namespace {
constexpr size_t header_size = 0xc0, largest = 0x2000000;

/* Nintendo's libraries leave their name in the cartridge, on a word boundary. */
struct Backup { std::string_view tag, name; size_t bytes; };
constexpr std::array backups = {
    Backup{"EEPROM_V", "EEPROM", 8192}, Backup{"SRAM_V", "SRAM", 32768}, Backup{"SRAM_F_V", "SRAM", 32768},
    Backup{"FLASH_V", "FLASH64", 65536}, Backup{"FLASH512_V", "FLASH64", 65536}, Backup{"FLASH1M_V", "FLASH128", 131072},
};

void copy_sources(const fs::path& from, const fs::path& to, std::string_view prefix) {
    fs::create_directories(to);
    for (const auto& entry : fs::directory_iterator(from)) {
        const std::string name = entry.path().filename().string(), type = entry.path().extension().string();
        if (name.starts_with(prefix) && (type == ".c" || type == ".h"))
            fs::copy_file(entry.path(), to / name, fs::copy_options::overwrite_existing);
    }
}
} // namespace

std::optional<CartridgeInfo> inspect(const fs::path& path, std::string& error) {
    std::ifstream file(path, std::ios::binary);
    const std::string rom{std::istreambuf_iterator<char>(file), {}};
    // The BIOS refuses a cartridge without this fixed byte.
    if (rom.size() < header_size || rom.size() > largest || static_cast<uint8_t>(rom[0xb2]) != 0x96) {
        error = "Not a Game Boy Advance cartridge";
        return std::nullopt;
    }
    std::string title;
    for (size_t i = 0xa0; i < 0xac && rom[i]; ++i)
        title += rom[i] >= 32 && rom[i] != 127 ? rom[i] : '?';
    if (title.empty()) title = path.stem().string();
    CartridgeInfo info{SystemId::gba, title, rom.size(), 0, "none"};
    size_t first = std::string::npos;
    for (const Backup& backup : backups) {
        size_t at = rom.find(backup.tag);
        while (at != std::string::npos && at % 4) at = rom.find(backup.tag, at + 1);
        if (at >= first) continue;
        first = at;
        info.mapper = backup.name;
        info.cartridge_ram_bytes = backup.bytes;
    }
    return info;
}

bool generate(const fs::path& targets, const fs::path& rom, const std::vector<fs::path>& maps,
              const fs::path& output, bool window, std::string& error) {
    try {
        const auto overwrite = fs::copy_options::overwrite_existing;
        copy_sources(targets / "gba/runtime", output / "gba/runtime", "gba_");
        copy_sources(targets / "common/runtime", output / "common/runtime", "armv4t_");
        for (const char* name : {"m0_train.h", "m0_partial_cov.h"})
            fs::copy_file(targets / "common/runtime" / name, output / "common/runtime" / name,
                          fs::copy_options::overwrite_existing);
        copy_sources(targets / "consoles/pc", output / "consoles/pc", "pc_frontend");
        fs::copy_file(targets / "gba/pc/CMakeLists.txt", output / "CMakeLists.txt", overwrite);
        fs::create_directories(output / "app");
        fs::copy_file(rom, output / "app/game.gba", overwrite);
        fs::remove_all(output / "aot");
        fs::remove(output / "app/game.code");
        project::PcProgram p;
        p.exe = "m0_gba";
        p.cstd = "c99";
        p.includes = {"gba/runtime", "consoles/pc"};
        p.sdl2 = window;
        for (const char* part : {"audio", "bios", "boot", "bus", "code", "ppu", "run", "save"})
            p.sources.push_back(std::string("gba/runtime/gba_") + part + ".c");
        if (window) {
            p.defines.insert(p.defines.end(), {"M0_GBA_SDL", "SDL_MAIN_HANDLED"});
            p.sources.insert(p.sources.end(), {"gba/runtime/gba_play.c", "consoles/pc/pc_frontend.c"});
        }
        if (!maps.empty()) {
            const fs::path merged = output / "app/game.code";
            std::ofstream all(merged, std::ios::binary);
            for (const fs::path& map : maps) {
                std::ifstream in(map, std::ios::binary);
                std::string line;
                while (std::getline(in, line)) all << line << '\n';
                if (!in.eof()) { error = "cannot read " + map.string(); return false; }
            }
            all.close();
            if (!all) { error = "cannot write " + merged.string(); return false; }
            fs::create_directories(output / "aot");
            GbaAotStats stats;
            if (!gba_recompile(merged.string(), rom.string(), (output / "aot/game.c").string(), stats, error))
                return false;
            std::cout << "  GBA: " << stats.arm << " ARM and " << stats.thumb << " Thumb instructions recompiled in "
                      << stats.parts << " parts, " << stats.ram << " of them in RAM\n";
            p.defines.push_back("M0_GBA_AOT");
            p.globs = {"aot/*.c"};
        }
        project::write_manifest(output, {p});
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
    return true;
}

} // namespace m0boy::gba
