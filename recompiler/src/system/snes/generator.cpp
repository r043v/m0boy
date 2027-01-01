/* SNES project generation, after the PCE generator's plan: the cartridge
 * image as C data, the runtime with the recompiled 65C816 code (snes_gen.c,
 * or the interpreter alone with --nes-interp) and the desktop harness. */
#include "m0boy/deepeel_cov.h"
#include "m0boy/console_project.h"
#include "m0boy/rom_external.h"
#include "m0boy/snes_generator.h"
#include "m0boy/snes_emitter.h"
#include "m0boy/snes_spx_emitter.h"
#include "../../../../targets/snes/runtime/snes_header.h"
#include <algorithm>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace m0boy::snes {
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
 * "@address" and "~context" tokens carry the 24-bit K:PC address and the
 * packed K/DBR/D/M-X-E context the instruction ran under.  Same-address
 * instances merge (hits summed, contexts kept, dynamic kept). */
std::vector<CoverageEntry> read_coverage(const std::vector<fs::path>& files) {
    std::map<std::pair<uint32_t, std::pair<bool, uint64_t>>, CoverageEntry> sum;
    auto key_of = [&](uint32_t pc, bool ctxed, uint64_t ctx) {
        return std::make_pair(pc, std::make_pair(!ctxed, ctxed ? ctx : uint64_t(0)));
    };
    auto add = [&](uint32_t pc, bool ctxed, uint64_t ctx, uint64_t hits, bool dynamic) {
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
            const uint64_t hits = l.hits ? l.hits : 1;
            const bool dynamic = (l.flags & m0boy::deepeel::kEntered) != 0;
            if (l.cpu.empty()) return;
            for (size_t k = 0; k < l.cpu.size(); k++) {
                const uint32_t pc = l.cpu[k] & 0xFFFFFFu;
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

/* the header's map nibble: $20/$22/$23 LoROM, $21/$25 HiROM; the checksum
 * complement pairing tells a real header from noise.  Returns 0 LoROM,
 * 1 HiROM, 2 ExHiROM (the header at $40FFC0, a paired checksum and a map
 * nibble of 5). */
static int header_map(const std::vector<uint8_t>& rom, size_t at) {
    if (at + 0x40 > rom.size()) return -1;
    const unsigned comp = rom[at + 0x3C] | rom[at + 0x3D] << 8;
    const unsigned cksum = rom[at + 0x3E] | rom[at + 0x3F] << 8;
    const unsigned map = rom[at + 0x15] & 0x0F;
    if ((comp ^ cksum) == 0xFFFF && (comp != 0 || cksum != 0xFFFF)) return (int)map;
    if (map == 0 || map == 1 || map == 2 || map == 3 || map == 5 || map == 0xA) return (int)map;
    return -1;
}
static int detect_map(const std::vector<uint8_t>& rom) {
    if (rom.size() > 0x40FFC0u + 0x40) {
        const int ex = header_map(rom, 0x40FFC0);
        if (ex >= 0 && (ex & 0x0F) == 5) return 2;
    }
    const int hi = header_map(rom, 0xFFC0);
    const int lo = header_map(rom, 0x7FC0);
    if (hi == 1 || hi == 5 || hi == 0xA) return 1;
    if (lo == 0 || lo == 2 || lo == 3) return 0;
    return hi >= 0 && lo < 0 ? 1 : 0;
}

bool generate(const fs::path& cartridge, const GenerateOptions& o, GenerateStats& stats, std::string& error) {
    error.clear();
    stats = {};
    try {
        if (o.target != TargetId::desktop && o.target != TargetId::pc)
            throw std::runtime_error("SNES projects target the desktop harness or the PC window (--target desktop|pc)");
        const auto tpl = o.meta_templates.parent_path() / "snes";
        if (!fs::is_regular_file(tpl / "runtime" / "snes.c"))
            throw std::runtime_error("SNES templates missing next to targets/meta");

        /* the cartridge: the 512-byte header some collections carry, then
         * the image as the bus sees it */
        std::ifstream file(cartridge, std::ios::binary);
        if (!file) throw std::runtime_error("Cannot read " + cartridge.string());
        file.seekg(0, std::ios::end);
        const size_t file_bytes = size_t(file.tellg());
        if (file_bytes < 0x8000) throw std::runtime_error("SNES image too small: " + cartridge.string());
        const size_t skip = file_bytes % 0x8000 == 512 ? 512 : 0;
        const size_t image_bytes = file_bytes - skip;
        std::vector<uint8_t> rom(image_bytes);
        file.seekg(std::streamoff(skip));
        file.read(reinterpret_cast<char*>(rom.data()), std::streamsize(image_bytes));
        if (size_t(file.gcount()) != image_bytes)
            throw std::runtime_error("Truncated image: " + cartridge.string());
        const int map = detect_map(rom);
        const uint32_t sram_bytes = snes_header_sram_size(
            snes_header_byte(rom.data(), uint32_t(image_bytes), map, 0x18));
        /* the coprocessor, from the header's chipset byte */
        const int dsp1 = snes_header_dsp1(rom.data(), uint32_t(image_bytes), map);
        const int fx = snes_header_fx(rom.data(), uint32_t(image_bytes), map);
        const int sa1 = snes_header_sa1(rom.data(), uint32_t(image_bytes), map);
        const int sdd1 = snes_header_sdd1(rom.data(), uint32_t(image_bytes), map);
        const int mapper_overlay = snes_header_spc7110(rom.data(), uint32_t(image_bytes), map) ||
            snes_header_obc1(rom.data(), uint32_t(image_bytes), map) ||
            snes_header_srtc(rom.data(), uint32_t(image_bytes), map) ||
            snes_header_cx4(rom.data(), uint32_t(image_bytes), map) ||
            snes_header_st010(rom.data(), uint32_t(image_bytes), map) ||
            snes_header_st018(rom.data(), uint32_t(image_bytes), map) ||
            snes_header_dsp_kind(rom.data(), uint32_t(image_bytes), map) >= 2;

        const auto marker = o.output / "snes-project.txt";
        if (fs::exists(o.output) && !fs::exists(marker) && !fs::is_empty(o.output)) {
            bool foreign = false;
            for (const auto& e : fs::directory_iterator(o.output)) foreign = foreign || e.path().filename() != "compile.log";
            if (foreign) throw std::runtime_error("Output directory is not a SNES project; choose a fresh directory");
        }
        const std::string target_name = o.target == TargetId::pc ? "pc" : "desktop";
        if (fs::exists(marker)) {
            if (read(marker) != target_name + "\n")
                throw std::runtime_error("Use a separate output directory for each destination");
        }
        const auto src = o.output / "src";
        fs::create_directories(src);
        fs::create_directories(o.output / "host");

        const bool ext_rom = g_rom_external;
        if (ext_rom) {
            /* --rom-external: no cartridge bytes in the project; the PC window loads it (m0_rom_ext.h) */
            write(src / "snes_rom_id.h", rom_id_header("SNES", rom.data(), image_bytes, o.name));
            copy_template(o.meta_templates.parent_path() / "common/runtime/m0_rom_ext.h", src / "m0_rom_ext.h");
            write(src / "snes_cart.c", "#include <stdint.h>\nconst uint8_t *snes_rom; /* set at start-up from the ROM file */\n");
        } else
        write(src / "snes_cart.c",
              "/* The cartridge, generated by m0recomp. */\n"
              "#include <stdint.h>\n\n"
              "const uint8_t snes_rom[] = {\n" + rom_data(rom.data(), image_bytes) + "};\n");
        std::string config = "#pragma once\n"
              "#define SNES_ROM_SIZE " + std::to_string(image_bytes) + "u\n"
              "#define SNES_MAP " + std::to_string(map) + "\n"
              "#define SNES_SRAM_BYTES " + std::to_string(sram_bytes) + "u\n"
              "#define SNES_DSP1 " + std::to_string(dsp1) + "\n"
              "#define SNES_SA1 " + std::to_string(sa1) + "\n"
              "#define SNES_FX " + std::to_string(fx) + "\n"
              "#define SNES_SDD1 " + std::to_string(sdd1) + "\n";
        /* the recompiled code's dispatcher (snes_cpu.c) */
        if (!o.interpret) config += "#ifndef SNES_NATIVE\n#define SNES_NATIVE 1\n#endif\n";
        if (!o.spx.empty()) config += "#ifndef SNES_SMP_NATIVE\n#define SNES_SMP_NATIVE 1\n#endif\n";
        if (o.port) config += "#ifndef SNES_PORT\n#define SNES_PORT 1\n#endif\n";
        if (o.port) config += "#ifndef SNES_DSP_BLOCK\n#define SNES_DSP_BLOCK 1\n#endif\n";
        write(src / "snes_config.h", config);

        for (const char* name :
             { "snes_cpu.c", "snes.c", "snes_ppu.c", "snes_smp.c", "snes_dsp.c", "snes_dsp1.c",
               "snes_fx.c", "snes_sa1.c", "snes_sdd1.c", "snes_spc7110.c", "snes_obc1.c",
               "snes_rtc.c", "snes_upd.c", "snes_cx4.c", "snes_cx4_rom.inc", "snes_dsp_gauss.inc",
               "snes.h", "snes_gen.h", "snes_header.h", "snes_smp_gen.h" })
            copy_template(tpl / "runtime" / name, src / name);
        /* the S-SMP driver translation (deepeel's --spx file): the guard's
         * native gate rides on the same snes_config.h */
        if (!o.spx.empty()) {
            std::string spx_error;
            SpxEmitStats ss;
            const std::string spx_code = emit_spx_code(o.spx, (tpl / "runtime" / "snes_smp_gen.h").string(),
                                                       ss, spx_error);
            if (spx_code.empty()) throw std::runtime_error("SPC700 driver: " + spx_error);
            write(src / "snes_smp_gen.c", spx_code);
            stats.spx_regions = ss.regions;
            stats.spx_entries = ss.entries;
        }

        /* the idle loops' count (snes_gen.h, the dispatcher) */
        copy_template(o.meta_templates.parent_path() / "common" / "runtime" / "m0_idle.h", src / "m0_idle.h");
        copy_template(o.meta_templates.parent_path() / "common" / "runtime" / "m0_state_io.h", src / "m0_state_io.h");
        copy_template(o.meta_templates.parent_path() / "common" / "runtime" / "m0_partial_cov.h", src / "m0_partial_cov.h");
        copy_template(o.meta_templates.parent_path() / "common" / "runtime" / "m0_train.h", src / "m0_train.h");
        copy_template(o.meta_templates.parent_path() / "common" / "runtime" / "m0_desync.h", src / "m0_desync.h");

        /* the recompiled 65C816 code: the reset vector, the profile, what
         * they reach under the contexts the walk can prove */
        const bool native = !o.interpret;
        if (native) {
            EmitOptions emit;
            emit.rom_bytes = uint32_t(image_bytes);
            emit.hirom = map == 1;
            emit.exhirom = map == 2;
            emit.precise = o.precise;
            emit.port = o.port;
            emit.superfx = fx != 0;
            emit.sa1 = sa1 != 0;
            emit.dsp1 = dsp1 != 0;
            emit.sdd1 = sdd1 != 0;
            emit.mapper = mapper_overlay != 0;
            const unsigned bpi = o.bytes_per_instruction ? o.bytes_per_instruction : 24u;
            emit.max_instructions = o.code_budget_bytes ? o.code_budget_bytes / bpi : 0;
            EmitStats es;
            write(src / "snes_gen.c", emit_code(rom, read_coverage(o.coverage), emit, es));
            stats.compiled = es.compiled;
            stats.covered = es.covered;
            stats.regions = es.regions;
            stats.entries = es.entries;
            stats.waits = es.waits;
            if (o.port) {
                std::ostringstream w;
                w << "# SNES port waits: " << es.waits << " recognised\n";
                for (const auto& row : es.wait_rows) w << row << "\n";
                write(o.output / "snes_waits.txt", w.str());
                write(o.output / "port_waits.txt", w.str());
            }
        }

        /* the harness sits next to src/ in a generated project, not next to
         * ../runtime as in the checkout */
        write(o.output / "host" / "snes_host.c",
              replace(replace(read(tpl / "host" / "snes_host.c"),
                              "#include \"../runtime/snes.h\"\n#include \"../runtime/snes_header.h\"",
                              "#include \"../src/snes.h\"\n#include \"../src/snes_header.h\""),
                      "#ifdef SNES_EMBEDDED", "#include \"../src/snes_config.h\"\n#ifdef SNES_EMBEDDED"));
        copy_template(tpl / "host" / "snes_hash.h", o.output / "host" / "snes_hash.h");
        copy_template(tpl / "host" / "snes_firmware.h", o.output / "host" / "snes_firmware.h");
        copy_template(o.meta_templates.parent_path() / "consoles" / "pc" / "pc_input.h", o.output / "host" / "pc_input.h");
        for (const char* name : { "m0_explore.h", "m0_explore_host.h", "m0_rom_trace.h" })
            copy_template(o.meta_templates.parent_path() / "common" / "host" / name, o.output / "host" / name);
        const std::string sources =
            "${SRC}/snes.c ${SRC}/snes_cpu.c ${SRC}/snes_ppu.c ${SRC}/snes_smp.c ${SRC}/snes_dsp.c"
            " ${SRC}/snes_dsp1.c ${SRC}/snes_fx.c ${SRC}/snes_sa1.c ${SRC}/snes_sdd1.c"
            " ${SRC}/snes_spc7110.c ${SRC}/snes_obc1.c ${SRC}/snes_rtc.c ${SRC}/snes_upd.c"
            " ${SRC}/snes_cx4.c" + std::string(ext_rom ? "" : " ${SRC}/snes_cart.c") +
            std::string(native ? " ${SRC}/snes_gen.c" : "") + std::string(!o.spx.empty() ? " ${SRC}/snes_smp_gen.c" : "");
        write(o.output / "host" / "CMakeLists.txt",
              "cmake_minimum_required(VERSION 3.20)\nproject(" + o.name + "_snes_host C)\nset(CMAKE_C_STANDARD 11)\n"
              "if(NOT CMAKE_BUILD_TYPE)\n    set(CMAKE_BUILD_TYPE Release)\nendif()\n"
              "set(SRC ${CMAKE_CURRENT_SOURCE_DIR}/../src)\n"
              "add_executable(" + o.name + "_host snes_host.c " + sources + ")\n"
              "target_include_directories(" + o.name + "_host PRIVATE ${SRC})\n"
              "target_compile_definitions(" + o.name + "_host PRIVATE " + (ext_rom ? "" : "SNES_EMBEDDED ") + "SNES_TRACE)\n"
              "target_compile_options(" + o.name + "_host PRIVATE -w)\ntarget_link_libraries(" + o.name + "_host PRIVATE m)\n");

        if (o.target == TargetId::pc) {
            /* the SDL2 window: the shell next to src/, the ROM embedded,
             * the window at the source's native 256x224 */
            copy_template(tpl / "platform" / "snes_pc.c", src / "snes_pc.c");
            for (const char* name : { "pc_frontend.c", "pc_frontend.h", "pc_input.h" })
                copy_template(o.meta_templates.parent_path() / "consoles" / "pc" / name, src / name);
            copy_template(tpl / "host" / "snes_hash.h", src / "snes_hash.h");
            copy_template(tpl / "host" / "snes_firmware.h", src / "snes_firmware.h");
            const auto targets = o.meta_templates.parent_path();
            for (const char* name : { "m0_vk.c", "m0_vk.h", "m0_vk_swapchain.c", "m0_vk_swapchain.h",
                                      "m0_vcapture.c", "m0_vcapture.h", "shaders/m0_present.vert",
                                      "shaders/m0_present.frag" })
                copy_template(targets / "common" / "video" / name, src / fs::path(name).filename());
            for (const char* name : { "snes_capture.c", "snes_capture.h", "snes_ppu.comp" })
                copy_template(targets / "snes" / "video" / name, src / name);
            copy_template(targets / "consoles" / "pc" / "pc_vulkan.c", src / "pc_vulkan.c");
            const std::vector<std::pair<std::string, std::string>> shaders = {
                {"m0_present.vert", "m0_present_vert_spirv"},
                {"m0_present.frag", "m0_present_frag_spirv"},
                {"snes_ppu.comp", "snes_ppu_spirv"}};
            const std::vector<std::string> vulkan_sources = {
                "pc_vulkan.c", "m0_vk.c", "m0_vk_swapchain.c", "m0_vcapture.c", "snes_capture.c"};
            std::string vulkan_manifest = "needs vulkan glslang\n", vulkan_cmake, vulkan_headers, vulkan_files;
            for (const auto& [file, var] : shaders) {
                vulkan_manifest += "spirv src/" + file + " " + var + " " + var + ".h\n";
                vulkan_cmake += "    add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/" + var + ".h\n"
                                "        COMMAND ${GLSLANG} -V --target-env vulkan1.0 --vn " + var + " -o ${CMAKE_CURRENT_BINARY_DIR}/" + var +
                                ".h ${CMAKE_CURRENT_SOURCE_DIR}/src/" + file + "\n"
                                "        DEPENDS src/" + file + " VERBATIM)\n";
                vulkan_headers += " ${CMAKE_CURRENT_BINARY_DIR}/" + var + ".h";
            }
            vulkan_manifest += "def M0BOY_PC_VULKAN=1 SNES_VIDEO_CAPTURE=1\nlib vulkan\nsrc";
            for (const auto& file : vulkan_sources) {
                vulkan_manifest += " src/" + file;
                vulkan_files += " src/" + file;
            }
            write(o.output / "m0_vulkan.cmake",
                  "find_package(Vulkan QUIET)\nfind_program(GLSLANG glslangValidator)\n"
                  "if(Vulkan_FOUND AND GLSLANG)\n" + vulkan_cmake +
                  "    target_sources(" + o.name + "_pc PRIVATE" + vulkan_files + vulkan_headers + ")\n"
                  "    target_include_directories(" + o.name + "_pc PRIVATE ${CMAKE_CURRENT_BINARY_DIR})\n"
                  "    target_compile_definitions(" + o.name + "_pc PRIVATE M0BOY_PC_VULKAN=1 SNES_VIDEO_CAPTURE=1)\n"
                  "    target_link_libraries(" + o.name + "_pc PRIVATE Vulkan::Vulkan)\nendif()\n");
            write(o.output / "CMakeLists.txt",
                  "cmake_minimum_required(VERSION 3.20)\nproject(" + o.name + "_snes_pc C)\n"
                  "set(CMAKE_C_STANDARD 11)\n"
                  "find_package(PkgConfig REQUIRED)\n"
                  "pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2)\n"
                  "add_executable(" + o.name + "_pc src/snes_pc.c src/pc_frontend.c "
                  "${CMAKE_CURRENT_SOURCE_DIR}/src/snes.c ${CMAKE_CURRENT_SOURCE_DIR}/src/snes_cpu.c "
                  "${CMAKE_CURRENT_SOURCE_DIR}/src/snes_ppu.c ${CMAKE_CURRENT_SOURCE_DIR}/src/snes_smp.c "
                  "${CMAKE_CURRENT_SOURCE_DIR}/src/snes_dsp.c ${CMAKE_CURRENT_SOURCE_DIR}/src/snes_dsp1.c "
                  "${CMAKE_CURRENT_SOURCE_DIR}/src/snes_fx.c ${CMAKE_CURRENT_SOURCE_DIR}/src/snes_sa1.c "
                  "${CMAKE_CURRENT_SOURCE_DIR}/src/snes_sdd1.c "
                  "${CMAKE_CURRENT_SOURCE_DIR}/src/snes_spc7110.c ${CMAKE_CURRENT_SOURCE_DIR}/src/snes_obc1.c "
                  "${CMAKE_CURRENT_SOURCE_DIR}/src/snes_rtc.c ${CMAKE_CURRENT_SOURCE_DIR}/src/snes_upd.c "
                  "${CMAKE_CURRENT_SOURCE_DIR}/src/snes_cx4.c "
                  "${CMAKE_CURRENT_SOURCE_DIR}/src/snes_cart.c" +
                  std::string(native ? " ${CMAKE_CURRENT_SOURCE_DIR}/src/snes_gen.c" : "") +
                  std::string(!o.spx.empty() ? " ${CMAKE_CURRENT_SOURCE_DIR}/src/snes_smp_gen.c" : "") + ")\n"
                  "target_include_directories(" + o.name + "_pc PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)\n"
                  "target_compile_definitions(" + o.name + "_pc PRIVATE SNES_EMBEDDED" + (ext_rom ? " M0_ROM_EXTERNAL=1" : "") + ")\n"
                  "target_compile_options(" + o.name + "_pc PRIVATE -O2 -w -ffunction-sections -fdata-sections)\n"
                  "target_link_options(" + o.name + "_pc PRIVATE -Wl,--gc-sections -s)\n"
                  "target_link_libraries(" + o.name + "_pc PRIVATE PkgConfig::SDL2 m)\n"
                  "include(\"${CMAKE_CURRENT_SOURCE_DIR}/m0_vulkan.cmake\" OPTIONAL)\n");
            {
                project::PcProgram prog; prog.exe = o.name + "_pc";
                prog.sources = {"src/snes_pc.c", "src/pc_frontend.c", "src/snes.c", "src/snes_cpu.c", "src/snes_ppu.c", "src/snes_smp.c",
                                "src/snes_dsp.c", "src/snes_dsp1.c", "src/snes_fx.c", "src/snes_sa1.c", "src/snes_sdd1.c",
                                "src/snes_spc7110.c", "src/snes_obc1.c", "src/snes_rtc.c", "src/snes_upd.c",
                                "src/snes_cx4.c", "src/snes_cart.c"};
                if (native) prog.sources.push_back("src/snes_gen.c");
                prog.defines = {"SNES_EMBEDDED"};
                if (ext_rom) prog.defines.push_back("M0_ROM_EXTERNAL=1");
                prog.flags = {"-w", "-ffunction-sections", "-fdata-sections"}; prog.olevel = "2";
                prog.ldflags = {"-Wl,--gc-sections"}; prog.strip = true;
                project::write_manifest(o.output, {prog});
                std::ofstream(o.output / "m0boy.build", std::ios::app) << vulkan_manifest << "\nend\n";
            }
            write(marker, "pc\n");
            write(o.output / "README.md",
                  "# SNES project: " + o.name + "\n\n" +
                  (native ? std::string("The cartridge's 65C816 code recompiled to C (src/snes_gen.c) on the\n"
                                        "5A22/PPU/APU runtime, the interpreter for the rest.\n\n")
                          : std::string("The cartridge interpreted on the 5A22/PPU/APU runtime; "
                                        "SDL2 supplies the window, the keyboard and the sound.\n\n")) +
                  "Build: cmake -G Ninja -S . -B build && ninja -C build\n"
                  "Run: build/" + o.name + "_pc (arrows, Z = B, X = A, A = Y, S = X, Q/E = L/R, "
                  "Enter = Start, Shift = Select, Esc quits; the gamepad maps A/B/X/Y and the "
                  "shoulders the same). No filter by default; F8 cycles filters, F10 scaling, "
                  "F11 fullscreen. --frames N and --ppm shot.ppm provide a headless run; "
                  "--wav f writes the S-DSP's 32000 Hz stereo.\n");
            return true;
        }

        write(marker, "desktop\n");
        write(o.output / "README.md",
              "# SNES project: " + o.name + "\n\n" +
              (native ? std::string("The cartridge's 65C816 code recompiled to C (src/snes_gen.c) on the\n"
                                    "5A22/PPU/APU runtime, the interpreter for the rest.  A profile: host/build/" + o.name +
                                    "_host --interp --coverage cov.txt\n"
                                    "(then m0recomp --system snes ... --coverage cov.txt).\n\n")
                      : std::string("The cartridge interpreted on the 5A22/PPU/APU runtime.\n\n")) +
              "Build: cmake -G Ninja -S host -B host/build && ninja -C host/build\n"
              "Run: host/build/" + o.name + "_host --frames N [--interp] [--coverage f] [--input script.txt] "
              "[--capture screen.ppm] [--wav f]\n");
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}

} // namespace m0boy::snes
