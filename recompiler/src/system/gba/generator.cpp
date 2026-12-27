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
              const fs::path& output, bool window, std::string& error, bool port) {
    try {
        const auto overwrite = fs::copy_options::overwrite_existing;
        copy_sources(targets / "gba/runtime", output / "gba/runtime", "gba_");
        copy_sources(targets / "common/runtime", output / "common/runtime", "armv4t_");
        for (const char* name : {"m0_train.h", "m0_partial_cov.h"})
            fs::copy_file(targets / "common/runtime" / name, output / "common/runtime" / name,
                          fs::copy_options::overwrite_existing);
        copy_sources(targets / "consoles/pc", output / "consoles/pc", "pc_frontend");
        fs::copy_file(targets / "gba/pc/CMakeLists.txt", output / "CMakeLists.txt", overwrite);
        std::string vulkan_manifest, vulkan_cmake;
        if (window) {
            fs::copy_file(targets / "consoles/pc/pc_vulkan.c", output / "consoles/pc/pc_vulkan.c", overwrite);
            fs::create_directories(output / "video");
            fs::create_directories(output / "gba/video");
            for (const char* name : {"m0_vk.c", "m0_vk.h", "m0_vk_swapchain.c", "m0_vk_swapchain.h",
                                     "m0_vcapture.c", "m0_vcapture.h", "shaders/m0_present.vert",
                                     "shaders/m0_present.frag"})
                fs::copy_file(targets / "common/video" / name,
                              output / "video" / fs::path(name).filename(), overwrite);
            for (const char* name : {"gba_capture.c", "gba_capture.h", "gba_ppu.comp"})
                fs::copy_file(targets / "gba/video" / name, output / "gba/video" / name, overwrite);
            const std::vector<std::pair<std::string, std::string>> shaders = {
                {"video/m0_present.vert", "m0_present_vert_spirv"},
                {"video/m0_present.frag", "m0_present_frag_spirv"},
                {"gba/video/gba_ppu.comp", "gba_ppu_spirv"}};
            const std::vector<std::string> vulkan_sources = {
                "consoles/pc/pc_vulkan.c", "video/m0_vk.c", "video/m0_vk_swapchain.c",
                "video/m0_vcapture.c", "gba/video/gba_capture.c"};
            vulkan_manifest = "needs vulkan glslang\n";
            std::string vulkan_headers, vulkan_files;
            for (const auto& [file, var] : shaders) {
                vulkan_manifest += "spirv " + file + " " + var + " " + var + ".h\n";
                vulkan_cmake += "    add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/" + var + ".h\n"
                                "        COMMAND ${GLSLANG} -V --target-env vulkan1.0 --vn " + var + " -o ${CMAKE_CURRENT_BINARY_DIR}/" + var +
                                ".h ${CMAKE_CURRENT_SOURCE_DIR}/" + file + "\n"
                                "        DEPENDS " + file + " VERBATIM)\n";
                vulkan_headers += " ${CMAKE_CURRENT_BINARY_DIR}/" + var + ".h";
            }
            vulkan_manifest += "inc video gba/video\ndef M0BOY_PC_VULKAN=1 GBA_VIDEO_CAPTURE=1\nlib vulkan\nsrc";
            for (const auto& file : vulkan_sources) {
                vulkan_manifest += " " + file;
                vulkan_files += " " + file;
            }
            vulkan_manifest += "\n";
            std::ofstream cmake(output / "m0_vulkan.cmake");
            cmake << "find_package(Vulkan QUIET)\nfind_program(GLSLANG glslangValidator)\n"
                     "if(Vulkan_FOUND AND GLSLANG)\n" << vulkan_cmake <<
                     "    target_sources(m0_gba PRIVATE" << vulkan_files << vulkan_headers << ")\n"
                     "    target_include_directories(m0_gba PRIVATE video gba/video ${CMAKE_CURRENT_BINARY_DIR})\n"
                     "    target_compile_definitions(m0_gba PRIVATE M0BOY_PC_VULKAN=1 GBA_VIDEO_CAPTURE=1)\n"
                     "    target_link_libraries(m0_gba PRIVATE Vulkan::Vulkan)\nendif()\n";
        }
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
            if (!gba_recompile(merged.string(), rom.string(), (output / "aot/game.c").string(), stats, error,
                               GbaAotOptions{port}))
                return false;
            std::cout << "  GBA: " << stats.arm << " ARM and " << stats.thumb << " Thumb instructions recompiled in "
                      << stats.parts << " parts, " << stats.ram << " of them in RAM\n";
            p.defines.push_back("M0_GBA_AOT");
            if (port) p.defines.push_back("M0_ARM_PORT");
            p.globs = {"aot/*.c"};
            if (port) {
                std::ofstream flag(output / "gba_port.cmake");
                flag << "set(M0_ARM_PORT ON CACHE BOOL \"\")\n";
                if (!flag) { error = "cannot write gba_port.cmake"; return false; }
            }
        }
        project::write_manifest(output, {p});
        if (window) {
            std::ofstream manifest(output / "m0boy.build", std::ios::app);
            manifest << vulkan_manifest << "end\n";
        }
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
    return true;
}

} // namespace m0boy::gba
