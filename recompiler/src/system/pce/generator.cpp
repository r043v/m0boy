/* PC Engine project generation, after the NES generator's plan: the
 * HuCard image as C data (the 128-byte header some collections carry is
 * dropped, the rest padded to 8 KiB pages), the runtime with the
 * recompiled HuC6280 code (pce_gen.c, or the interpreter alone with
 * --nes-interp) and the desktop harness or the PC window. */
#include "m0boy/deepeel_cov.h"
#include "m0boy/pce_generator.h"
#include "m0boy/pce_emitter.h"
#include "m0boy/console_project.h"
#include "m0boy/rom_external.h"
#include "../../../../targets/pce/runtime/huc6280.h"
#include <algorithm>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace m0boy::pce {
namespace fs = std::filesystem;
namespace {

std::string read(const fs::path& path) {
    std::ifstream file(path);
    if (!file) throw std::runtime_error("Cannot read template: " + path.string());
    return { std::istreambuf_iterator<char>(file), {} };
}
void write(const fs::path& path, const std::string& data) {
    std::ofstream file(path);
    if (!file || !(file << data)) throw std::runtime_error("Cannot write generated file: " + path.string());
}
void copy_template(const fs::path& from, const fs::path& to) {
    fs::copy_file(from, to, fs::copy_options::overwrite_existing);
}
std::string replace(std::string s, const std::string& what, const std::string& value) {
    size_t pos = 0;
    while ((pos = s.find(what, pos)) != std::string::npos) {
        s.replace(pos, what.size(), value);
        pos += value.size();
    }
    return s;
}
/* the ROM as C data, 16 bytes a line */
std::string rom_data(const uint8_t* data, size_t n) {
    std::ostringstream out;
    for (size_t i = 0; i < n; i++) {
        char b[8];
        snprintf(b, sizeof b, "0x%02X,", data[i]);
        out << b;
        if ((i & 15) == 15 || i + 1 == n) out << "\n";
    }
    return out.str();
}

} // namespace

/* deepeel's coverage v1, read directly: a line names a ROM byte, and the
 * "@address" and "~MPR" tokens carry the CPU address and the packed MPR
 * context the instruction ran under.  Same-address instances merge (hits
 * summed, contexts kept, dynamic kept). */
std::vector<CoverageEntry> read_coverage(const std::vector<fs::path>& files, size_t rom_bytes) {
    std::map<std::pair<uint16_t, std::pair<bool, uint64_t>>, CoverageEntry> sum;
    auto key_of = [&](uint16_t pc, bool ctxed, uint64_t ctx) {
        return std::make_pair(pc, std::make_pair(!ctxed, ctxed ? ctx : uint64_t(0)));
    };
    auto add = [&](uint16_t pc, bool ctxed, uint64_t ctx, uint64_t hits, bool dynamic) {
        auto& e = sum[key_of(pc, ctxed, ctx)];
        e.pc = pc;
        e.hits = uint32_t(std::min<uint64_t>(uint64_t(e.hits) + hits, 0xFFFFFFFFu));
        e.dynamic = e.dynamic || dynamic;
        if (ctxed && std::find(e.contexts.begin(), e.contexts.end(), ctx) == e.contexts.end())
            e.contexts.push_back(ctx);
    };
    for (const auto& path : files) {
        std::ifstream in(path);
        if (!in) throw std::runtime_error("Cannot read coverage file: " + path.string());
        std::string first;
        if (!std::getline(in, first) || !m0boy::deepeel::is_cov_header(first))
            throw std::runtime_error("Expected a deepeel coverage v1 file: " + path.string());
        m0boy::deepeel::each_cov_head(in, [&](const m0boy::deepeel::CovLine& l) {
            if (l.at() >= rom_bytes) return;
            const uint64_t hits = l.hits ? l.hits : 1;
            const bool dynamic = (l.flags & m0boy::deepeel::kEntered) != 0;
            if (l.cpu.empty()) return;
            for (size_t k = 0; k < l.cpu.size(); k++) {
                if (l.cpu[k] > 0xFFFFu) continue;
                const uint16_t pc = uint16_t(l.cpu[k]);
                if (l.context.empty()) {
                    add(pc, false, 0, hits, dynamic);
                } else if (l.context.size() == l.cpu.size()) {
                    add(pc, true, l.context[k], hits, dynamic);
                } else {
                    for (uint64_t ctx : l.context) add(pc, true, ctx, hits, dynamic);
                }
            }
        });
    }
    std::vector<CoverageEntry> out;
    for (const auto& [key, e] : sum) out.push_back(e);
    return out;
}

bool generate(const fs::path& cartridge, const GenerateOptions& o, GenerateStats& stats, std::string& error) {
    error.clear();
    stats = {};
    try {
        if (o.target != TargetId::desktop && o.target != TargetId::pc && o.target != TargetId::aka)
            throw std::runtime_error("PC Engine projects target the desktop harness, the PC window or the Gamebuino AKA (--target desktop|pc|aka)");
        const auto tpl = o.meta_templates.parent_path() / "pce";
        if (!fs::is_regular_file(tpl / "runtime" / "pce.c"))
            throw std::runtime_error("PC Engine templates missing next to targets/meta");

        /* the HuCard: the 128-byte header some collections carry, then
         * the image, padded to the MPR's 8 KiB pages.  A PC Engine CD
         * data track keeps its sectors unchanged and boots via the IPL. */
        std::ifstream file(cartridge, std::ios::binary);
        if (!file) throw std::runtime_error("Cannot read " + cartridge.string());
        file.seekg(0, std::ios::end);
        const size_t file_bytes = size_t(file.tellg());
        std::vector<uint8_t> raw(file_bytes);
        file.seekg(0);
        file.read(reinterpret_cast<char*>(raw.data()), std::streamsize(file_bytes));
        if (size_t(file.gcount()) != file_bytes)
            throw std::runtime_error("Truncated image: " + cartridge.string());
        const bool cd = is_cd_image(raw.data(), raw.size());
        const size_t header = cd ? 0 : pce_header_bytes(file_bytes);
        const size_t image_bytes = file_bytes - header;
        if (image_bytes < 0x2000) throw std::runtime_error("PC Engine image too small: " + cartridge.string());
        const size_t rom_bytes = cd ? image_bytes : (image_bytes + 0x1FFFu) & ~size_t(0x1FFFu);
        std::vector<uint8_t> rom(rom_bytes, 0xFF);
        std::copy(raw.begin() + std::streamoff(header), raw.end(), rom.begin());
        if (!cd) pce_unscramble(rom.data(), uint32_t(rom.size()));
        std::vector<int32_t> cd_source;
        bool cd_boot_ok = false;
        if (cd) {
            if (o.target == TargetId::aka)
                throw std::runtime_error("PC Engine CD projects target the desktop harness or the PC window");
            if (g_rom_external)
                throw std::runtime_error("PC Engine CD images cannot use --rom-external");
            size_t disc = rom.size();
            if (disc % 2048 == 16 && !std::memcmp(rom.data() + disc - 16, "DPPCECD1", 8)) disc -= 16;
            const uint8_t* ipl = rom.data() + 2048;
            const unsigned sector = (unsigned)ipl[0] << 16 | (unsigned)ipl[1] << 8 | ipl[2];
            const unsigned count = ipl[3];
            const unsigned addr = (unsigned)ipl[4] | (unsigned)ipl[5] << 8;
            const unsigned entry = (unsigned)ipl[6] | (unsigned)ipl[7] << 8;
            bool valid = count && sector + count <= disc / 2048u && addr >= 0x4000u && !(addr & 0x7FFu) &&
                         addr + count * 2048u <= 0xE000u && entry >= addr && entry < addr + count * 2048u;
            for (unsigned i = 0; valid && i < 5; i++) valid = ipl[8 + i] <= 7;
            if (!valid) throw std::runtime_error("Invalid PC Engine CD IPL in " + cartridge.string());
            cd_source.assign(0x40000u / 2048u, -1);
            uint8_t mpr[8] = {0xFF, 0xF8, 0, 0, 0, 0, 0, 0};
            for (unsigned i = 0; i < 5; i++) mpr[2 + i] = uint8_t(0x80u + ipl[8 + i]);
            for (unsigned i = 0; i < count; i++) {
                const unsigned dest = addr + i * 2048u;
                const unsigned page = mpr[dest >> 13];
                if (page < 0x68u || page > 0x87u) { valid = false; break; }
                const uint32_t off = (page - 0x68u) * 0x2000u + (dest & 0x1FFFu);
                cd_source[off >> 11] = int32_t((sector + i) * 2048u);
            }
            if (!valid) throw std::runtime_error("Invalid PC Engine CD load map in " + cartridge.string());
            cd_boot_ok = true;
        }
        (void)cd_boot_ok;

        const auto marker = o.output / "pce-project.txt";
        if (fs::exists(o.output) && !fs::exists(marker) && !fs::is_empty(o.output)) {
            bool foreign = false; /* compile.sh writes its log into the project directory before generation */
            for (const auto& e : fs::directory_iterator(o.output)) foreign = foreign || e.path().filename() != "compile.log";
            if (foreign) throw std::runtime_error("Output directory is not a PC Engine project; choose a fresh directory");
        }
        const std::string target_name = o.target == TargetId::pc ? "pc"
                                      : o.target == TargetId::aka ? "aka" : "desktop";
        if (fs::exists(marker)) {
            if (read(marker) != target_name + "\n")
                throw std::runtime_error("Use a separate output directory for each destination");
        }
        const bool pc_window = o.target == TargetId::pc;
        const bool ext_rom = g_rom_external && (pc_window || o.target == TargetId::desktop);
        const bool console = o.target == TargetId::aka;
        const auto src = o.output / "src";
        fs::create_directories(src);
        fs::create_directories(o.output / "host");

        std::string config = "#pragma once\n"
              "#define PCE_ROM_SIZE " + std::to_string(rom_bytes) + "u\n";
        if (cd) config += "#define PCE_CD 1\n";
        /* the recompiled code's dispatcher (huc6280.c) */
        if (!o.interpret) config += "#ifndef PCE_NATIVE\n#define PCE_NATIVE 1\n#endif\n";
        if (o.port) config += "#ifndef PCE_PORT\n#define PCE_PORT 1\n#endif\n";
        if (console) {
            /* the HuCard rides in the flash's rom partition (0x380000,
             * 3 MiB, aka.csv.in) and the runtime maps it at boot — the
             * app slot keeps the code alone, which buys -O2 for the
             * recompiled regions */
            if (rom_bytes > 0x300000u)
                throw std::runtime_error("HuCard too large for the AKA's rom partition (" +
                                         std::to_string(rom_bytes) + " bytes; 3 MiB fit)");
            write(o.output / "rom.bin", std::string(reinterpret_cast<const char*>(rom.data()), rom_bytes));
            config += "#define PCE_ROM_PARTITION 1\n";
            config += "#define PCE_GEN_O2 1\n";
            /* the panel doubles the 120 planned rows (aka_hw.cpp's zoom) */
            config += "#define M0_SCREEN_ROWS 120\n";
            /* the second core takes the VCE + box filter + LCD submits
             * (pce_main.cpp's render task, the Mega Drive's MD_RENDER_THREAD) */
            config += "#ifndef PCE_RENDER_THREAD\n#define PCE_RENDER_THREAD 1\n#endif\n";
        } else if (ext_rom) {
            /* --rom-external: no HuCard bytes in the project; the PC window loads it (m0_rom_ext.h) */
            write(src / "pce_rom_id.h", rom_id_header("PCE", rom.data(), rom_bytes, o.name));
            copy_template(o.meta_templates.parent_path() / "common/runtime/m0_rom_ext.h", src / "m0_rom_ext.h");
            write(src / "pce_cart.c", "#include <stdint.h>\nconst uint8_t *pce_rom; /* set at start-up from the ROM file */\n");
        } else {
            write(src / "pce_cart.c",
                  cd ? "/* The PC Engine CD data track, generated by m0recomp. */\n"
                       "#include <stdint.h>\n\n"
                       "const uint8_t pce_rom[] = {\n" + rom_data(rom.data(), rom_bytes) + "};\n"
                     : "/* The HuCard, generated by m0recomp (padded to the MPR's pages). */\n"
                       "#include <stdint.h>\n\n"
                       "const uint8_t pce_rom[] = {\n" + rom_data(rom.data(), rom_bytes) + "};\n");
        }
        write(src / "pce_config.h", config);

        for (const char* name :
             { "huc6280.c", "huc6280.h", "huc6280_poll.h", "vdc.c", "vdc.h", "psg.c", "psg.h", "pce.c", "pce.h", "pce_gen.h", "pce_bridge_state.h" })
            copy_template(tpl / "runtime" / name, src / name);
        /* the idle loops' count (pce_gen.h, the dispatcher) */
        copy_template(o.meta_templates.parent_path() / "common" / "runtime" / "m0_idle.h", src / "m0_idle.h");
        copy_template(o.meta_templates.parent_path() / "common" / "runtime" / "m0_state_io.h", src / "m0_state_io.h");
        copy_template(o.meta_templates.parent_path() / "common" / "runtime" / "m0_partial_cov.h", src / "m0_partial_cov.h");
        copy_template(o.meta_templates.parent_path() / "common" / "runtime" / "m0_train.h", src / "m0_train.h");
        /* the input scripts' reader (the harness's --input, the window's
         * --input / --record-input) */
        copy_template(o.meta_templates.parent_path() / "consoles" / "pc" / "pc_input.h", src / "pc_input.h");
        /* the harness's --explore player */
        copy_template(o.meta_templates.parent_path() / "common" / "host" / "m0_explore.h", src / "m0_explore.h");
        copy_template(o.meta_templates.parent_path() / "common" / "host" / "m0_explore_host.h", src / "m0_explore_host.h");

        /* the recompiled HuC6280 code: the vectors, the profile, what they
         * reach under the MPR contexts the walk can prove */
        const bool native = !o.interpret;
        std::string gen_parts_pc;
        std::vector<std::string> gen_parts; /* pce_gen_N.c: the regions of a split build */
        if (native) {
            EmitOptions emit;
            emit.rom_bytes = uint32_t(rom_bytes);
            emit.precise = o.precise;
            emit.port = o.port;
            const unsigned bpi = o.bytes_per_instruction ? o.bytes_per_instruction : 24u;
            emit.max_instructions = o.code_budget_bytes ? o.code_budget_bytes / bpi : 0;
            /* The AKA's app slot (3000K, the official partitions.csv) holds the code alone since the
             * HuCard moved to the rom partition (0x380000): the runtime measures ~0x30000, ~133 bytes
             * per instruction measured on Xtensa at -O2 (147 here for margin; the flag fixes grew it:
             * 3.16 MB for 15473 instructions at -Os, about 105 bytes more per instruction at the margin). */
            if (!emit.max_instructions && o.target == TargetId::aka) {
                const size_t app = 0x2EE000, runtime = 0x30000;
                emit.max_instructions = app > runtime ? (app - runtime) / 147 : 1;
            }
            /* thousands of regions: one C file of tens of MB needs more RAM than the compiler has */
            emit.regions_per_file = 4000;
            emit.cd_source = cd_source;
            EmitStats es;
            write(src / "pce_gen.c", emit_code(rom, read_coverage(o.coverage, rom.size()), emit, es));
            for (size_t k = 0; k < es.parts.size(); k++) {
                write(src / ("pce_gen_" + std::to_string(k + 1) + ".c"), es.parts[k]);
                gen_parts.push_back("pce_gen_" + std::to_string(k + 1) + ".c");
                gen_parts_pc += " ${CMAKE_CURRENT_SOURCE_DIR}/src/" + gen_parts.back();
            }
            stats.compiled = es.compiled;
            stats.covered = es.covered;
            stats.regions = es.regions;
            stats.entries = es.entries;
            stats.waits = es.waits;
            if (o.port) {
                std::ostringstream w;
                w << "# PC Engine port waits: " << es.waits << " recognised\n";
                for (const auto& row : es.wait_rows) w << row << "\n";
                write(o.output / "pce_waits.txt", w.str());
                write(o.output / "port_waits.txt", w.str());
            }
        }

        if (console) {
            /* The Gamebuino AKA (ESP32-S3): the shared frontend, the ESP32
             * core and the AKA's pins; PlatformIO builds and flashes the
             * project (every *.in rendered to the root).  The HuCard rides
             * in flash whole. */
            const auto t = project::Templates::from_meta(o.meta_templates);
            copy_template(tpl / "platform" / "pce_main.cpp", src / "pce_main.cpp");
            project::copy_frontend(t, src);
            /* the scaling helpers the core's adapter samples with
             * (m0_scale.h: m0_nearest, m0_row_of) */
            copy_template(o.meta_templates.parent_path() / "common" / "runtime" / "m0_scale.h",
                          src / "m0_scale.h");
            /* the card driver (m0_sd.c over esp32_sd.cpp's hooks) and the
             * save-state machinery's headers stay with the family */
            for (const char* name : { "m0_sd.c", "m0_sd.h", "m0_fat.c", "m0_fat.h", "m0_card.h" })
                copy_template(t.frontend() / name, src / name);
            const auto core = o.meta_templates.parent_path() / "common" / "consoles" / "esp32";
            for (const char* name : { "esp32_hw.cpp", "esp32_hw.h", "esp32_sd.cpp" })
                copy_template(core / name, src / name);
            const auto platform = t.console(TargetId::aka);
            copy_template(platform / "esp32_config.h", src / "esp32_config.h");
            copy_template(platform / "aka_hw.cpp", src / "aka_hw.cpp");
            copy_template(platform / "aka_hw.h", src / "aka_hw.h");
            fs::create_directories(o.output / "boards");
            copy_template(platform / "boards" / "gamebuino_aka.json",
                          o.output / "boards" / "gamebuino_aka.json");
            std::error_code list_error;
            for (const auto& entry : fs::directory_iterator(platform, list_error)) {
                if (entry.is_directory() || entry.path().extension() != ".in") continue;
                write(o.output / entry.path().stem(), replace(read(entry.path()), "@NAME@", o.name));
            }
            /* the audio hooks the ESP32 core finds by its sg_audio.h:
             * pce_audio_render/pce_audio_set_rate at the fixed 11025 Hz */
            write(src / "sg_audio.h", "#pragma once\n#include \"pce.h\"\n"
                                      "#define sg_platform_audio_rate pce_audio_set_rate\n"
                                      "#define sg_platform_audio_render pce_audio_render\n");
            /* m0_audio.h's constants: 119210 CPU cycles per frame (CSH) at
             * 7159090 Hz master */
            project::write_audio(t, o.target, src, "119210u", "7159090u", "pce.h",
                                 "pce_audio_render", "pce_audio_set_rate");
            project::write_config(o.target, src);
            project::write_profile(o.target, src, {false, false, false});
            write(marker, target_name + "\n");
            write(o.output / "README.md",
                  "# PC Engine project: " + o.name + " (Gamebuino AKA)\n\n" +
                  (native ? std::string("The HuCard's HuC6280 code recompiled to C (src/pce_gen.c) on the HuC6280/VDC\n"
                                        "runtime, the interpreter for the rest.\n\n")
                          : std::string("The HuCard interpreted on the HuC6280/VDC runtime.\n\n")) +
                  "Firmware: pio run  (flash with pio run -t upload)\n");
            return true;
        }

        /* the harness sits next to src/ in a generated project, not next to
         * ../runtime as in the checkout */
        write(o.output / "host" / "pce_host.c",
              replace(replace(read(tpl / "host" / "pce_host.c"),
                              "#include \"../runtime/pce.h\"", "#include \"../src/pce.h\""),
                      "#include \"../../consoles/pc/pc_input.h\"", "#include \"../src/pc_input.h\""));
        std::string sources = "${SRC}/pce.c ${SRC}/huc6280.c ${SRC}/vdc.c ${SRC}/psg.c" + std::string(ext_rom ? "" : " ${SRC}/pce_cart.c") +
                                    std::string(native ? " ${SRC}/pce_gen.c" : "");
        for (const auto& part : gen_parts) sources += " ${SRC}/" + part;
        write(o.output / "host" / "CMakeLists.txt",
              "cmake_minimum_required(VERSION 3.20)\nproject(" + o.name + "_pce_host C)\nset(CMAKE_C_STANDARD 11)\n"
              "if(NOT CMAKE_BUILD_TYPE)\n    set(CMAKE_BUILD_TYPE Release)\nendif()\n"
              "set(SRC ${CMAKE_CURRENT_SOURCE_DIR}/../src)\n"
              "add_executable(" + o.name + "_host pce_host.c " + sources + ")\n"
              "target_include_directories(" + o.name + "_host PRIVATE ${SRC})\n"
              "target_compile_definitions(" + o.name + "_host PRIVATE " + (ext_rom ? "" : "PCE_EMBEDDED ") + "PCE_TRACE)\n"
              "target_compile_options(" + o.name + "_host PRIVATE -w)\ntarget_link_libraries(" + o.name + "_host PRIVATE m)\n");

        if (pc_window) {
            /* the SDL2 window: the shell next to src/, the ROM embedded */
            copy_template(tpl / "platform" / "pce_pc.c", src / "pce_pc.c");
            for (const char* name : { "pc_frontend.c", "pc_frontend.h" })
                copy_template(o.meta_templates.parent_path() / "consoles" / "pc" / name, src / name);
            const auto targets = o.meta_templates.parent_path();
            for (const char* name : { "m0_vk.c", "m0_vk.h", "m0_vk_swapchain.c", "m0_vk_swapchain.h",
                                      "m0_vcapture.c", "m0_vcapture.h", "shaders/m0_present.vert",
                                      "shaders/m0_present.frag" })
                copy_template(targets / "common" / "video" / name, src / fs::path(name).filename());
            for (const char* name : { "pce_capture.c", "pce_capture.h", "pce_vdc.comp" })
                copy_template(targets / "pce" / "video" / name, src / name);
            copy_template(targets / "consoles" / "pc" / "pc_vulkan.c", src / "pc_vulkan.c");
            const std::vector<std::pair<std::string, std::string>> shaders = {
                {"m0_present.vert", "m0_present_vert_spirv"},
                {"m0_present.frag", "m0_present_frag_spirv"},
                {"pce_vdc.comp", "pce_vdc_spirv"}};
            const std::vector<std::string> vulkan_sources = {
                "pc_vulkan.c", "m0_vk.c", "m0_vk_swapchain.c", "m0_vcapture.c", "pce_capture.c"};
            std::string vulkan_manifest = "needs vulkan glslang\n", vulkan_cmake, vulkan_headers, vulkan_files;
            for (const auto& [file, var] : shaders) {
                vulkan_manifest += "spirv src/" + file + " " + var + " " + var + ".h\n";
                vulkan_cmake += "    add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/" + var + ".h\n"
                                "        COMMAND ${GLSLANG} -V --target-env vulkan1.0 --vn " + var + " -o ${CMAKE_CURRENT_BINARY_DIR}/" + var +
                                ".h ${CMAKE_CURRENT_SOURCE_DIR}/src/" + file + "\n"
                                "        DEPENDS src/" + file + " VERBATIM)\n";
                vulkan_headers += " ${CMAKE_CURRENT_BINARY_DIR}/" + var + ".h";
            }
            vulkan_manifest += "def M0BOY_PC_VULKAN=1 PCE_VIDEO_CAPTURE=1\nlib vulkan\nsrc";
            for (const auto& file : vulkan_sources) {
                vulkan_manifest += " src/" + file;
                vulkan_files += " src/" + file;
            }
            write(o.output / "m0_vulkan.cmake",
                  "find_package(Vulkan QUIET)\nfind_program(GLSLANG glslangValidator)\n"
                  "if(Vulkan_FOUND AND GLSLANG)\n" + vulkan_cmake +
                  "    target_sources(" + o.name + "_pc PRIVATE" + vulkan_files + vulkan_headers + ")\n"
                  "    target_include_directories(" + o.name + "_pc PRIVATE ${CMAKE_CURRENT_BINARY_DIR})\n"
                  "    target_compile_definitions(" + o.name + "_pc PRIVATE M0BOY_PC_VULKAN=1 PCE_VIDEO_CAPTURE=1)\n"
                  "    target_link_libraries(" + o.name + "_pc PRIVATE Vulkan::Vulkan)\nendif()\n");
            write(o.output / "CMakeLists.txt",
                  "cmake_minimum_required(VERSION 3.20)\nproject(" + o.name + "_pce_pc C)\n"
                  "set(CMAKE_C_STANDARD 11)\n"
                  "find_package(PkgConfig REQUIRED)\n"
                  "pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2)\n"
                  "add_executable(" + o.name + "_pc src/pce_pc.c src/pc_frontend.c "
                  "${CMAKE_CURRENT_SOURCE_DIR}/src/pce.c ${CMAKE_CURRENT_SOURCE_DIR}/src/huc6280.c "
                  "${CMAKE_CURRENT_SOURCE_DIR}/src/vdc.c ${CMAKE_CURRENT_SOURCE_DIR}/src/psg.c "
                  "${CMAKE_CURRENT_SOURCE_DIR}/src/pce_cart.c" +
                  std::string(native ? " ${CMAKE_CURRENT_SOURCE_DIR}/src/pce_gen.c" : "") + gen_parts_pc + ")\n"
                  "target_include_directories(" + o.name + "_pc PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)\n"
                  "target_compile_definitions(" + o.name + "_pc PRIVATE PCE_EMBEDDED" + (ext_rom ? " M0_ROM_EXTERNAL=1" : "") + ")\n"
                  "target_compile_options(" + o.name + "_pc PRIVATE -O2 -w -ffunction-sections -fdata-sections)\n"
                  "target_link_options(" + o.name + "_pc PRIVATE -Wl,--gc-sections -s)\n"
                  "target_link_libraries(" + o.name + "_pc PRIVATE PkgConfig::SDL2 m)\n"
                  "include(\"${CMAKE_CURRENT_SOURCE_DIR}/m0_vulkan.cmake\" OPTIONAL)\n");
            {
                project::PcProgram prog; prog.exe = o.name + "_pc";
                prog.sources = {"src/pce_pc.c", "src/pc_frontend.c", "src/pce.c", "src/huc6280.c", "src/vdc.c", "src/psg.c", "src/pce_cart.c"};
                if (native) prog.sources.push_back("src/pce_gen.c");
                for (const auto& part : gen_parts) prog.sources.push_back("src/" + part);
                prog.defines = {"PCE_EMBEDDED"};
                if (ext_rom) prog.defines.push_back("M0_ROM_EXTERNAL=1");
                prog.flags = {"-w", "-ffunction-sections", "-fdata-sections"}; prog.olevel = "2";
                prog.ldflags = {"-Wl,--gc-sections"}; prog.strip = true;
                project::write_manifest(o.output, {prog});
                std::ofstream(o.output / "m0boy.build", std::ios::app) << vulkan_manifest << "\nend\n";
            }
            write(marker, "pc\n");
            write(o.output / "README.md",
                  "# PC Engine project: " + o.name + "\n\n" +
                  (native ? std::string("The HuCard's HuC6280 code recompiled to C (src/pce_gen.c) on the HuC6280/VDC\n"
                                        "runtime, the interpreter for the rest.\n\n")
                          : std::string("The HuCard interpreted on the HuC6280/VDC runtime; "
                                        "SDL2 supplies the window, the keyboard and the sound.\n\n")) +
                  "Build: cmake -G Ninja -S . -B build && ninja -C build\n"
                  "Run: build/" + o.name + "_pc (arrows, X = I, Z = II, Enter = RUN, "
                  "Shift = SELECT, Esc quits; gamepad B/A = I/II, Start/Back = RUN/SELECT). "
                  "No filter by default; F8 cycles filters, F10 scaling, F11 fullscreen. "
                  "--frames N and --ppm shot.ppm provide a headless run. "
                  "--record-input session.input records what the game receives "
                  "(--input script.txt plays a script); the host harness replays it: "
                  "--input session.input.\n");
            return true;
        }

        write(marker, "desktop\n");
        write(o.output / "README.md",
              "# PC Engine project: " + o.name + "\n\n" +
              (native ? std::string(cd ? "The CD track's IPL-loaded HuC6280 code recompiled to C (src/pce_gen.c) on the HuC6280/VDC\n"
                                         "runtime, the interpreter for the rest."
                                       : "The HuCard's HuC6280 code recompiled to C (src/pce_gen.c) on the HuC6280/VDC\n"
                                         "runtime, the interpreter for the rest.") +
                                "  A profile: host/build/" + o.name +
                                "_host --interp --coverage cov.txt\n"
                                "(then m0recomp --system pce ... --coverage cov.txt).\n\n"
                      : std::string(cd ? "The CD track interpreted on the HuC6280/VDC runtime.\n\n"
                                       : "The HuCard interpreted on the HuC6280/VDC runtime.\n\n")) +
              "Host: cmake -G Ninja -S host -B host/build && ninja -C host/build\n"
              "Run: host/build/" + o.name + "_host --frames 300 [--ppm shot.ppm] [--input script.txt] [--interp] [--coverage f]\n");
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}

} // namespace m0boy::pce
