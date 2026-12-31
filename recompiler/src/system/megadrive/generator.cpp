#include "m0boy/deepeel_cov.h"
#include "m0boy/megadrive_generator.h"
#include "m0boy/console_project.h"
#include "../../cpu/m68k/emitter.h"
#include "m0boy/cpu/z80/ram_code.h"
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <algorithm>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <vector>

#ifndef M0RECOMP_META_VERSION
#define M0RECOMP_META_VERSION "dev"
#endif
namespace m0boy::megadrive {
namespace fs = std::filesystem;
namespace {
void write(const fs::path &p, const std::string &s) {
    std::ofstream f(p);
    if (!f || !(f << s)) throw std::runtime_error("Cannot write " + p.string());
}
std::string read(const fs::path &p) {
    std::ifstream f(p);
    if (!f) throw std::runtime_error("Cannot read " + p.string());
    return {std::istreambuf_iterator<char>(f), {}};
}
void copy_template(const fs::path &a, const fs::path &b) { fs::copy_file(a, b, fs::copy_options::overwrite_existing); }
std::string replace(std::string s, const std::string &a, const std::string &b) {
    size_t at = 0;
    while ((at = s.find(a, at)) != std::string::npos) { s.replace(at, a.size(), b); at += b.size(); }
    return s;
}
void generate_full_native(const std::vector<uint8_t> &rom, const GenerateOptions &o) {
    const bool pc = o.target == TargetId::pc;
    const bool desktop = o.target == TargetId::desktop;
    const std::string marker_name = desktop ? "desktop\n" : pc ? "pc\n" : "aka\n";
    const fs::path marker = o.output / "megadrive-project.txt";
    if (fs::exists(o.output) && !fs::exists(marker) && !fs::is_empty(o.output))
        throw std::runtime_error("Output directory is not a Mega Drive project");
    if (fs::exists(marker) && read(marker) != marker_name)
        throw std::runtime_error("Use a separate output directory for each destination");
    fs::create_directories(o.output / "src");
    const fs::path src = o.output / "src", tpl = o.targets_dir / "megadrive";
    for (const char *n : {"md.h", "md.c", "md_code.c", "md_host.c"})
        fs::remove(src / n);
    fs::remove(o.output / "rom.md");
    for (const char *n : {"md_full.h", "md_dbg.h", "md_full_cpu.c", "md_full_bus.c", "md_full_video.c", "md_full_audio.c", "md_audio_core.h", "md_chip.h", "md_ym2612.h", "md_ym2612.c", "md_m68k.h"})
        copy_template(tpl / "runtime" / n, src / n);
    for (const char *n : {"md_m68k_time.h", "md_m68k_ops.h", "md_m68k_wait.h"})
        fs::remove(src / n);   // an older project's
    for (const char *n : {"m68k_cpu.h", "m68k_time.h", "m68k_trace.h", "m68k_ops.h", "m68k_wait.h", "m68k_interp.h", "m68k_native.h"})
        copy_template(o.targets_dir / "m68k/runtime" / n, src / n);
    copy_template(o.targets_dir / "common/runtime/m0_divide.h", src / "m0_divide.h");
    copy_template(o.targets_dir / "common/runtime/psg76489.h", src / "psg76489.h");
    copy_template(o.targets_dir / "common/runtime/m0_state_io.h", src / "m0_state_io.h");
    copy_template(o.targets_dir / "common/runtime/m0_train.h", src / "m0_train.h");
    copy_template(o.targets_dir / "common/runtime/m0_partial_cov.h", src / "m0_partial_cov.h");
    copy_template(o.targets_dir / "common/runtime/m0_desync.h", src / "m0_desync.h");
    if (o.target == TargetId::aka) {
        copy_template(tpl / "runtime/md_video_asm.S", src / "md_video_asm.S");
        copy_template(tpl / "runtime/md_audio_thread.h", src / "md_audio_thread.h");
    }
    for (const char *n : {"z80.h", "z80.c", "z80_ops.h", "z80_fast.h"})
        copy_template(o.targets_dir / "sg1000/runtime" / n, src / n);
    for (const char *n : {"z80_ram.h", "z80_region.h", "m0_idle.h"})
        copy_template(o.targets_dir / "common/runtime" / n, src / n);
    copy_template(tpl / "runtime" / "md_z80_ram.h", src / "md_z80_ram.h");
    if (pc) {
        copy_template(tpl / "platform/md_full_pc.c", src / "md_full_pc.c");
        /* the harness's --explore player */
        copy_template(o.targets_dir / "common/host" / "m0_explore.h", src / "m0_explore.h");
        copy_template(o.targets_dir / "common/host" / "m0_explore_host.h", src / "m0_explore_host.h");
        for (const char *n : {"pc_frontend.c", "pc_frontend.h"})
            copy_template(o.targets_dir / "consoles/pc" / n, src / n);
    } else if (desktop) {
        /* headless harness, same full runtime and shared 68000 regions */
        copy_template(tpl / "host" / "md_host_full.c", src / "md_host.c");
    } else {
        copy_template(tpl / "platform/md_esp32.cpp", src / "md_esp32.cpp");
        copy_template(tpl / "platform/md_audio.h", src / "md_audio.h");
    }
    /* deepeel's coverage v1: up to 4 MiB a ROM offset is the 68000 address.
     * A larger ROM is banked (SSF2): the translation is the view the reset
     * shows, where both are equal, and the other banks stay interpreted.  A
     * RAM-coded Z80 instruction is a v1 line
     * whose ~ token carries its bytes.  The emitter translates only the
     * instruction starts the coverage names (kStart): no vector or walk
     * seeding in m0recomp. */
    std::set<uint32_t> covered;
    std::vector<z80tr::RamInstruction> sound;
    std::set<std::string> sound_seen;
    // Keep the most frequently observed variant. Every fetch is guarded.
    std::map<uint32_t, std::map<std::string, uint64_t>> variants;
    for (const auto &path : o.coverage) {
        std::ifstream f(path);
        if (!f) throw std::runtime_error("Cannot read Mega Drive coverage: " + path.string());
        std::string first;
        if (!std::getline(f, first) || !m0boy::deepeel::is_cov_header(first))
            throw std::runtime_error("Expected a deepeel coverage v1 file: " + path.string());
        for (std::string line; std::getline(f, line); ) {
            if (line.compare(0, 11, "# m68k-ram ") != 0) continue;
            std::istringstream row(line.substr(11));
            uint32_t pc, hits;
            std::string bytes;
            if (row >> std::hex >> pc >> std::dec >> hits >> bytes &&
                pc >= 0xff0000 && pc <= 0xfffffe && !(pc & 1) && hits &&
                bytes.size() <= 20 && !(bytes.size() % 4) && pc + bytes.size()/2 <= 0x1000000 &&
                bytes.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos)
                variants[pc][bytes] += hits;
        }
        f.clear();
        f.seekg(0);
        std::vector<m0boy::deepeel::CovLine> heads;
        m0boy::deepeel::each_cov_line(f, [&](const m0boy::deepeel::CovLine &l) {
            uint16_t ram_addr = 0;
            std::vector<uint8_t> bytes;
            if (m0boy::deepeel::ram_insn(l, ram_addr, bytes)) {
                if (ram_addr >= 0x4000u || bytes.empty() || bytes.size() > 4 ||
                    ram_addr + bytes.size() > 0x4000u ||
                    (ram_addr & 0x1fffu) + bytes.size() > 0x2000u) return;
                for (const uint16_t at : {ram_addr, static_cast<uint16_t>(ram_addr ^ 0x2000u)}) {
                    std::string key = std::to_string(at) + ":";
                    for (uint8_t b : bytes) { char h[4]; snprintf(h, sizeof h, "%02x", b); key += h; }
                    if (!sound_seen.insert(key).second) continue;
                    sound.push_back({at, bytes});
                }
                return;
            }
            if (!l.code()) return;
            heads.push_back(l);
        });
        for (const auto &l : heads) {
            if (!(l.flags & m0boy::deepeel::kStart)) continue;
            const uint32_t pc = l.at();
            if (!(pc & 1u) && pc + 1u < rom.size()) covered.insert(pc);
        }
    }
    m68k::RamProgram ram;
    ram.name = "md_wram";
    ram.base = 0xff0000;
    ram.image.resize(65536);
    ram.known.resize(65536);
    for (const auto &[pc, choices] : variants) {
        const auto best = std::max_element(choices.begin(), choices.end(),
            [](const auto &a, const auto &b) { return a.second < b.second; });
        const auto &bytes = best->first;
        for (size_t i = 0; i < bytes.size(); i += 2) {
            const size_t at = pc - ram.base + i / 2;
            ram.image[at] = uint8_t(std::stoul(bytes.substr(i, 2), nullptr, 16));
            ram.known[at] = true;
        }
        ram.seeds.insert(pc);
    }
    m68k::EmitStats stats;
    const std::string code = m68k::emit_m68k(rom, covered, stats, o.port, &ram);
    write(src / "md_full_code.c", code);
    z80tr::EmitStats z80_stats;
    z80tr::RamLayout zlayout;
    zlayout.base = 0; zlayout.size = 0x4000; zlayout.phys_size = 0x2000;
    write(src / "md_full_z80.c", z80tr::emit_ram_code(sound, zlayout, "md_z80_ram.h", z80_stats,
                                                false, false, true, "sg1000_out", "sg1000_in", 0, o.port ? 64u : 0u));
    if (z80_stats.compiled || z80_stats.ram_page_omissions || z80_stats.ram_variant_omissions)
        std::printf("megadrive: %zu Z80 instructions in %zu regions; patched %zu, omitted variants %zu, omitted pages %zu\n",
                    z80_stats.compiled, z80_stats.regions, z80_stats.ram_patched,
                    z80_stats.ram_variant_omissions, z80_stats.ram_page_omissions);
    std::printf("megadrive: %zu instructions in %zu regions, %zu idle loops\n",
                stats.compiled, stats.regions, stats.idle_loops);
    if (o.port) {
        std::ostringstream w;
        w << "# Mega Drive port waits: " << stats.waits << " recognised\n";
        for (const auto &row : stats.wait_rows) w << row << "\n";
        write(o.output / "md_waits.txt", w.str());
        write(o.output / "port_waits.txt", w.str());
        write(src / "md_config.h", "#pragma once\n#ifndef MD_PORT\n#define MD_PORT 1\n#endif\n");
    }
    const bool external = pc && o.rom_external;
    if (external) {
        /* No cartridge bytes in the project: the executable loads the ROM at run time and checks it against this id. */
        uint32_t crc = 0xFFFFFFFFu;
        for (uint8_t byte : rom) {
            crc ^= byte;
            for (int k = 0; k < 8; ++k) crc = (crc & 1u) ? 0xEDB88320u ^ (crc >> 1) : crc >> 1;
        }
        crc = ~crc;
        char id[256];
        std::snprintf(id, sizeof id, "#pragma once\n#define MD_ROM_EXPECT_SIZE %zuu\n#define MD_ROM_EXPECT_CRC32 0x%08xu\n"
                      "#define MD_ROM_NAME \"%s\"\n", rom.size(), crc, o.name.c_str());
        write(src / "md_rom_id.h", id);
        copy_template(tpl / "runtime/md_rom_ext.c", src / "md_rom_ext.c");
        fs::remove(src / "md_rom.c");
    } else {
    std::ostringstream data;
    data << "#include <stdint.h>\nconst uint32_t md_rom_size = " << rom.size() << "u;\n"
            "const uint8_t md_rom[] = {\n";
    for (size_t at = 0; at < rom.size(); ++at) {
        char b[8]; std::snprintf(b, sizeof b, "0x%02x,", rom[at]); data << b;
        if ((at & 15u) == 15u) data << '\n';
    }
    data << "\n};\n";
    write(src / "md_rom.c", data.str());
    }
    if (pc) {
        for (const char* name : { "m0_vk.c", "m0_vk.h", "m0_vk_swapchain.c", "m0_vk_swapchain.h",
                                  "m0_vcapture.c", "m0_vcapture.h", "shaders/m0_present.vert",
                                  "shaders/m0_present.frag" })
            copy_template(o.targets_dir / "common" / "video" / name, src / fs::path(name).filename());
        for (const char* name : { "md_capture.c", "md_capture.h", "md_vdp.comp" })
            copy_template(o.targets_dir / "megadrive" / "video" / name, src / name);
        copy_template(o.targets_dir / "consoles" / "pc" / "pc_vulkan.c", src / "pc_vulkan.c");
        const std::vector<std::pair<std::string, std::string>> shaders = {
            {"m0_present.vert", "m0_present_vert_spirv"},
            {"m0_present.frag", "m0_present_frag_spirv"},
            {"md_vdp.comp", "md_vdp_spirv"}};
        const std::vector<std::string> vulkan_sources = {
            "pc_vulkan.c", "m0_vk.c", "m0_vk_swapchain.c", "m0_vcapture.c", "md_capture.c"};
        std::string vulkan_manifest = "needs vulkan glslang\n", vulkan_cmake, vulkan_headers, vulkan_files;
        for (const auto& [file, var] : shaders) {
            vulkan_manifest += "spirv src/" + file + " " + var + " " + var + ".h\n";
            vulkan_cmake += "    add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/" + var + ".h\n"
                            "        COMMAND ${GLSLANG} -V --target-env vulkan1.0 --vn " + var + " -o ${CMAKE_CURRENT_BINARY_DIR}/" + var +
                            ".h ${CMAKE_CURRENT_SOURCE_DIR}/src/" + file + "\n"
                            "        DEPENDS src/" + file + " VERBATIM)\n";
            vulkan_headers += " ${CMAKE_CURRENT_BINARY_DIR}/" + var + ".h";
        }
        vulkan_manifest += "def M0BOY_PC_VULKAN=1 MD_VIDEO_CAPTURE=1\nlib vulkan\nsrc";
        for (const auto& file : vulkan_sources) {
            vulkan_manifest += " src/" + file;
            vulkan_files += " src/" + file;
        }
        write(o.output / "m0_vulkan.cmake",
              "find_package(Vulkan QUIET)\nfind_program(GLSLANG glslangValidator)\n"
              "if(Vulkan_FOUND AND GLSLANG)\n" + vulkan_cmake +
              "    target_sources(md_pc PRIVATE" + vulkan_files + vulkan_headers + ")\n"
              "    target_include_directories(md_pc PRIVATE ${CMAKE_CURRENT_BINARY_DIR})\n"
              "    target_compile_definitions(md_pc PRIVATE M0BOY_PC_VULKAN=1 MD_VIDEO_CAPTURE=1)\n"
              "    target_link_libraries(md_pc PRIVATE Vulkan::Vulkan)\nendif()\n");
        write(o.output / "CMakeLists.txt",
            "cmake_minimum_required(VERSION 3.20)\nproject(md_native C)\n"
            "set(CMAKE_C_STANDARD 11)\nfind_package(PkgConfig REQUIRED)\n"
            "pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2)\n"
            "add_executable(md_pc src/md_full_pc.c src/pc_frontend.c src/md_full_code.c src/md_full_cpu.c "
            "src/md_full_bus.c src/md_full_video.c src/md_full_audio.c src/md_ym2612.c src/md_full_z80.c src/z80.c " + std::string(external ? "src/md_rom_ext.c" : "src/md_rom.c") + ")\n"
            + std::string(external ? "target_compile_definitions(md_pc PRIVATE MD_ROM_EXTERNAL=1)\n" : "") +
            "target_compile_options(md_pc PRIVATE -O3)\n"
            "target_link_libraries(md_pc PRIVATE PkgConfig::SDL2 m)\n"
            "include(\"${CMAKE_CURRENT_SOURCE_DIR}/m0_vulkan.cmake\" OPTIONAL)\n");
        {
            project::PcProgram prog; prog.exe = "md_pc";
            prog.sources = {"src/md_full_pc.c", "src/pc_frontend.c", "src/md_full_code.c", "src/md_full_cpu.c", "src/md_full_bus.c",
                            "src/md_full_video.c", "src/md_full_audio.c", "src/md_ym2612.c", "src/md_full_z80.c", "src/z80.c", external ? "src/md_rom_ext.c" : "src/md_rom.c"};
            if (external) prog.defines = {"MD_ROM_EXTERNAL=1"};
            prog.includes = {}; prog.olevel = "3";
            project::write_manifest(o.output, {prog});
            std::ofstream(o.output / "m0boy.build", std::ios::app) << vulkan_manifest << "\nend\n";
        }
    } else if (desktop) {
        write(o.output / "CMakeLists.txt",
            "cmake_minimum_required(VERSION 3.20)\nproject(md_native C)\n"
            "set(CMAKE_C_STANDARD 11)\n"
            "add_executable(md_host src/md_host.c src/md_full_code.c src/md_full_cpu.c src/md_full_bus.c "
            "src/md_full_video.c src/md_full_audio.c src/md_ym2612.c src/md_full_z80.c src/z80.c src/md_rom.c)\n"
            "target_compile_options(md_host PRIVATE -O2)\n"
            "target_link_libraries(md_host PRIVATE m)\n");
        project::PcProgram prog; prog.exe = "md_host";
        prog.sources = {"src/md_host.c", "src/md_full_code.c", "src/md_full_cpu.c", "src/md_full_bus.c",
                        "src/md_full_video.c", "src/md_full_audio.c", "src/md_ym2612.c", "src/md_full_z80.c",
                        "src/z80.c", "src/md_rom.c"};
        prog.includes = {}; prog.sdl2 = false; prog.olevel = "2"; prog.lto = false;
        project::write_manifest(o.output, {prog});
    } else {
        /* The ESP32 console project: the family's shared core, the console's
         * own drivers, the frontend and PlatformIO's files (every *.in of
         * the console's directory rendered to the root). */
        const fs::path platform = o.targets_dir / "consoles/aka";
        const fs::path core = o.targets_dir / "common/consoles/esp32";
        const fs::path common = o.targets_dir / "common/platform";
        for (const char *n : {"esp32_hw.cpp", "esp32_hw.h"})
            copy_template(core / n, src / n);
        copy_template(platform / "esp32_config.h", src / "esp32_config.h");
        for (const char *n : {"aka_hw.cpp", "aka_hw.h"})
            copy_template(platform / n, src / n);
        for (const char *n : {"m0_target.h", "m0_clock.h", "m0_lcd.h", "m0_menu.h", "m0_audio.h"})
            copy_template(common / n, src / n);
        copy_template(o.targets_dir / "common/runtime/m0_scale.h", src / "m0_scale.h");
        copy_template(o.targets_dir / "meta/runtime/gbl_board.h", src / "gbl_board.h");
        project::write_config(o.target, src);
        project::write_profile(o.target, src, {false, false, false}, false);
        write(src / "md_config.h",
              "#pragma once\n#define MD_ROM_SIZE " + std::to_string(rom.size()) + "u\n"
              "#define MD_ROWS 224u\n#define MD_PANEL_ROW0 8u\n"
              /* this file replaces the port's one written above */
              + std::string(o.port ? "#ifndef MD_PORT\n#define MD_PORT 1\n#endif\n" : "") +
              /* AKA only: the tile-run kernel is Xtensa there (md_video_asm.S,
               * copied below), the second core renders one batch behind, and
               * it also renders the sound (the machine posts its dated
               * writes, md_audio_thread.h).  They keep #ifndef so a bench
               * build can override them: a headless run then needs
               * -DMD_RENDER_THREAD=0 -DAKA_EMU_SYNC=1 (the emulator never
               * fires the transfers' done interrupt, see
               * docs/AKA_EMU_PROBLEMES.fr.md). */
              std::string(o.target == TargetId::aka ?
                    "#ifndef MD_VIDEO_ASM\n#define MD_VIDEO_ASM 1\n#endif\n"
                    "#ifndef MD_RENDER_THREAD\n#define MD_RENDER_THREAD 1\n#endif\n"
                    : "")
              + std::string(o.target == TargetId::aka && o.port ?
                    "#ifndef MD_AUDIO_THREAD\n#define MD_AUDIO_THREAD MD_RENDER_THREAD\n#endif\n" : ""));
        fs::create_directories(o.output / "boards");
        copy_template(platform / "boards" / "gamebuino_aka.json", o.output / "boards" / "gamebuino_aka.json");
        std::error_code list_error;
        for (const auto &entry : fs::directory_iterator(platform, list_error)) {
            if (entry.is_directory() || entry.path().extension() != ".in") continue;
            /* the 68000 core lives on hot loops: -O3, not PlatformIO's -Os */
            write(o.output / entry.path().stem(),
                  replace(replace(read(entry.path()), "@NAME@", o.name), "-Os", "-O3"));
        }
    }
    write(o.output / "README.md", desktop ?
        "# Mega Drive desktop runtime project: " + o.name + "\n\n"
        "The ROM's 68000 instruction heads named by the coverage profile are recompiled to C in "
        "`src/md_full_code.c` (regions behind a dispatcher); uncovered code runs on the in-tree "
        "68000 interpreter. This headless harness uses the same full runtime as md_pc without SDL.\n\n"
        "Build: `cmake -G Ninja -S . -B build && ninja -C build`.\n"
        "Run: `build/md_host --frames 60` (`--interp` as oracle, `--ppm FILE` for the last frame).\n"
        : pc ?
        "# Mega Drive native PC project: " + o.name + "\n\n"
        "The ROM's 68000 instruction heads named by the coverage profile are "
        "recompiled to C in `src/md_full_code.c` (regions behind a dispatcher); code "
        "it does not reach runs on the in-tree 68000 interpreter. The VDP (line by line), "
        "RAM, Z80 sound CPU, PSG and YM2612 are implemented in this project. "
        "SDL2 supplies the window, gamepad and audio output.\n\n"
        "Build: `cmake -G Ninja -S . -B build && ninja -C build`.\n"
        "Run: `build/md_pc` (arrows, X/Z/C, Enter; gamepad B/A/X and Start; Esc quits). "
        "The image is unfiltered by default. F8 cycles gm0-style filters; "
        "F10 changes scale; F11 toggles fullscreen. "
        "`--wav FILE` saves 44.1 kHz stereo audio.\n"
        "The cartridge SRAM ($200000, the battery) persists: `--save FILE` "
        "chooses the file, by default `<cartridge name>.sav` in the working "
        "directory — read at boot, written back about every two seconds of "
        "play and at exit.\n"
        "Profile: `build/md_pc --interp --frames 1200 --input start.input --coverage run.cov`, "
        "then regenerate with `m0recomp --coverage run.cov`.\n"
        : "# Mega Drive AKA project: " + o.name + "\n\n"
        "The full Mega Drive machine (68000 recompiled to C with interpreter fallback, "
        "VDP line by line, Z80, PSG, YM2612) on the Gamebuino AKA. The 320x224 picture "
        "sits centred on the 320x240 panel; audio is the console's 11025 Hz mono ring. "
        "A = B, B = C, MENU/C = C, RUN/D = Start; the joystick completes the D-pad. "
        "No options menu, no save states; the cartridge SRAM is volatile.\n\n"
        "Build: `pio run` (firmware in `.pio/build/aka/firmware.bin`).\n");
    write(marker, marker_name);
    write(o.output / "native-status.txt", "native-c\n");
}
}

bool generate(const fs::path &rom_path, const GenerateOptions &o, std::string &error) {
    try {
        if (o.target != TargetId::desktop && o.target != TargetId::pc && o.target != TargetId::aka)
            throw std::runtime_error("Mega Drive profile supports --target desktop, pc or aka");
        std::string inspect_error;
        if (!inspect(rom_path, inspect_error)) throw std::runtime_error(inspect_error);
        std::ifstream f(rom_path, std::ios::binary);
        const std::vector<uint8_t> rom{std::istreambuf_iterator<char>(f), {}};
        /* Past 4 MiB the cartridge is banked (SSF2): the full runtime used by
         * desktop, pc and aka maps 64 banks of 512 KiB. */
        if (rom.size() > 0x2000000u) throw std::runtime_error("Mega Drive ROM larger than the SSF2 mapper's 32 MiB");
        generate_full_native(rom, o);
        return true;
    } catch (const std::exception &e) { error = e.what(); return false; }
}
}
