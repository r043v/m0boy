/* NES project generation: the runtime, the recompiled 6502 code and the
 * cartridge as data (nes_prg[], nes_chr[]), the host harness, and for a
 * console the frontend and drivers the other systems share
 * (console_project.h): the META and the Pokitto. */
#include "m0boy/deepeel_cov.h"
#include "m0boy/rom_external.h"
#include "m0boy/nes_generator.h"
#include "m0boy/nes_emitter.h"
#include "m0boy/console_project.h"
#include <cctype>
#include <cstring>
#include <map>
#include <fstream>
#include <vector>
#include <sstream>
#include <stdexcept>

namespace m0boy::nes {
namespace fs = std::filesystem;
namespace {

using project::read;
using project::write;
using project::replace;
using project::copy_template;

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

std::string state_base(const std::string& name) {
    std::string out;
    for (unsigned char c : name) {
        if (std::isalnum(c) && out.size() < 8) out += static_cast<char>(std::toupper(c));
    }
    return out.empty() ? "CART" : out;
}

std::string name83(std::string base, std::string ext) {
    base.resize(8, ' ');
    ext.resize(3, ' ');
    return base + ext;
}

} // namespace

/* the harness's coverage files: "addr[:bank] hits [d]" lines, summed.  No
 * bank: the fixed window (all of NROM); with one: the switchable bank the
 * fetch ran under. */
std::vector<CoverageEntry> read_coverage(const std::vector<fs::path>& files, const std::vector<uint8_t>& prg,
                                         bool uxrom) {
    const uint32_t prg_size = uint32_t(prg.size());
    /* a 16 KiB NROM is mirrored: the reset vector says which copy it runs */
    const uint32_t reset = prg[prg_size - 4] | (prg[prg_size - 3] << 8);
    const uint32_t base = prg_size == 16384u && reset < 0xC000u ? 0x8000u : 0x10000u - std::min(prg_size, 32768u);
    std::map<uint32_t, CoverageEntry> sum;
    for (const auto& path : files) {
        std::ifstream in(path);
        if (!in) throw std::runtime_error("Cannot read coverage file: " + path.string());
        std::string line;
        /* deepeel's coverage records PRG offsets: on NROM and UxROM the CPU
         * address follows from the offset (the last 16 KiB at $C000, the
         * other UxROM banks at $8000) */
        if (!std::getline(in, line)) throw std::runtime_error("Empty coverage file: " + path.string());
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!m0boy::deepeel::is_cov_header(line))
            throw std::runtime_error("Expected a deepeel coverage v1 file: " + path.string());
        m0boy::deepeel::each_cov_head(in, [&](const m0boy::deepeel::CovLine& l) {
            const uint32_t at = l.at();
            if (at >= prg_size) return;
            uint16_t pc;
            unsigned bank = 0xFF;
            if (prg_size <= 32768u && !uxrom)
                pc = uint16_t(base + at);
            else if (at >= prg_size - 16384u)
                pc = uint16_t(0xC000u + (at & 0x3FFF));
            else {
                pc = uint16_t(0x8000u + (at & 0x3FFF));
                bank = at / 16384u;
            }
            const auto take = [&](uint16_t where, unsigned in_bank) {
                auto& e = sum[(uint32_t(in_bank) << 16) | where];
                e.pc = where;
                e.bank = uint8_t(in_bank);
                e.hits = uint32_t(std::min<uint64_t>(uint64_t(e.hits) + l.hits, 0xFFFFFFFFu));
                e.dynamic = e.dynamic || (l.flags & m0boy::deepeel::kEntered) != 0;
            };
            /* the last UxROM bank may also run through the switchable window: only its @ tokens tell */
            bool low = false, high = false;
            for (const uint32_t cpu : l.cpu) (cpu >= 0x8000u && cpu < 0xC000u ? low : high) = true;
            const bool last = (prg_size > 32768u || uxrom) && bank == 0xFF;
            if (last && low) take(uint16_t(0x8000u + (at & 0x3FFF)), prg_size / 16384u - 1u);
            if (!last || high || !low) take(pc, bank);
        });
    }
    std::vector<CoverageEntry> out;
    for (const auto& [k, e] : sum) out.push_back(e);
    return out;
}

bool generate(const fs::path& cartridge, const GenerateOptions& o, GenerateStats& stats, std::string& error) {
    error.clear();
    try {
        if (o.target != TargetId::meta && o.target != TargetId::pokitto &&
            o.target != TargetId::desktop && o.target != TargetId::pc)
            throw std::runtime_error("NES projects target the META, the Pokitto, the PC or the desktop harness");
        const bool pokitto = o.target == TargetId::pokitto;
        const auto tpl = o.meta_templates.parent_path() / "nes";
        const auto common_dir = o.meta_templates.parent_path() / "common";
        if (!fs::is_regular_file(tpl / "runtime" / "nes.c"))
            throw std::runtime_error("NES templates missing next to targets/meta");

        /* the cartridge: iNES header, PRG, CHR */
        std::ifstream file(cartridge, std::ios::binary);
        if (!file) throw std::runtime_error("Cannot read " + cartridge.string());
        char header[16];
        file.read(header, 16);
        if (!file || std::memcmp(header, "NES\x1a", 4) != 0)
            throw std::runtime_error("Not an iNES image: " + cartridge.string());
        const unsigned prg_size = (unsigned char)header[4] * 16384u;
        const unsigned chr_size = (unsigned char)header[5] * 8192u;
        const unsigned mapper = (unsigned char)((header[7] & 0xf0) | (header[6] >> 4));
        if (!prg_size || prg_size > (mapper == 4 ? 0x80000u : mapper == 7 || mapper == 1 ? 0x40000u : 0x20000u))
            throw std::runtime_error("Unsupported NES cartridge (" + std::to_string(prg_size) +
                                     " bytes of PRG; 16-128 KiB NROM or UxROM only): " + cartridge.string());
        if (mapper == 7 && (prg_size % 32768u || (prg_size & (prg_size - 1u)) || chr_size))
            throw std::runtime_error("AxROM needs a power-of-two PRG of 32 KiB banks and CHR-RAM: " + cartridge.string());
        if (mapper == 1 && (prg_size % 16384u || (prg_size & (prg_size - 1u)) || chr_size > 0x20000u ||
                            (chr_size & (chr_size - 1u)) || o.port))
            throw std::runtime_error("MMC1 needs a power-of-two PRG and CHR, at most 256 and 128 KiB,"
                                     " and no --port: " + cartridge.string());
        if (mapper == 4 && ((prg_size & (prg_size - 1u)) || chr_size > 0x40000u ||
                            (chr_size & (chr_size - 1u)) || o.port))
            throw std::runtime_error("MMC3 needs a power-of-two PRG and CHR, at most 512 and 256 KiB,"
                                     " and no --port: " + cartridge.string());
        if (mapper > 4 && mapper != 7)
            throw std::runtime_error("Unsupported NES mapper " + std::to_string(mapper) +
                                     " (NROM 0, UxROM 2, CNROM 3 or AxROM 7 only): " + cartridge.string());
        if (prg_size > 32768u && mapper != 1 && mapper != 2 && mapper != 4 && mapper != 7)
            throw std::runtime_error("PRG over 32 KiB needs UxROM (mapper 2): " + cartridge.string());
        const bool chr_banked = mapper == 3 && chr_size <= 0x200000u && !(chr_size & (chr_size - 1u));
        if (chr_size != 0 && chr_size != 8192u && !chr_banked && mapper != 1 && mapper != 4)
            throw std::runtime_error("Unsupported NES cartridge (" + std::to_string(chr_size) +
                                     " bytes of CHR; 8 KiB ROM, none (CHR-RAM) or a CNROM power of two only): " + cartridge.string());
        const bool chr_ram = chr_size == 0;
        /* the television system: NES 2.0 byte 12, else iNES byte 9 bit 0 */
        const bool nes2 = (header[7] & 0x0c) == 0x08;
        /* byte 9 of a dirty header (text in bytes 12-15) means nothing */
        const bool ines_pal = (header[9] & 1) != 0 && !(header[12] | header[13] | header[14] | header[15]);
        const bool pal = nes2 ? (header[12] & 3) == 1 : ines_pal;
                std::vector<uint8_t> prg(prg_size), chr(chr_ram ? 0u : chr_size);
        /* a copier's 512-byte trainer sits between the header and the PRG */
        if (header[6] & 0x04)
            file.ignore(512);
        file.read(reinterpret_cast<char*>(prg.data()), prg_size);
        if (file.gcount() != (std::streamsize)prg_size)
            throw std::runtime_error("Truncated cartridge: " + cartridge.string());
        if (!chr_ram) {
            file.read(reinterpret_cast<char*>(chr.data()), chr_size);
            if (file.gcount() != (std::streamsize)chr_size)
                throw std::runtime_error("Truncated cartridge: " + cartridge.string());
        }

        const auto marker = o.output / "nes-project.txt";
        if (fs::exists(o.output) && !fs::exists(marker) && !fs::is_empty(o.output)) {
            bool foreign = false; /* compile.sh writes its log into the project directory before generation */
            for (const auto& e : fs::directory_iterator(o.output)) foreign = foreign || e.path().filename() != "compile.log";
            if (foreign) throw std::runtime_error("Output directory is not a NES project; choose a fresh directory");
        }
        const std::string target = o.target == TargetId::meta ? "meta" : pokitto ? "pokitto" :
                                   o.target == TargetId::pc ? "pc" : "desktop";
        if (fs::exists(marker) && read(marker) != target + "\n")
            throw std::runtime_error("Use a separate output directory for each destination");
        const auto src = o.output / "src";
        fs::create_directories(src);
        fs::create_directories(o.output / "host");

        /* the cartridge data and the machine's facts */
        const bool ext_rom = g_rom_external && (o.target == TargetId::pc || o.target == TargetId::desktop);
        if (ext_rom) {
            /* --rom-external: no cartridge bytes in the project; the PC window loads it (m0_rom_ext.h): the image is PRG then CHR */
            std::vector<uint8_t> image(prg);
            if (!chr_ram) image.insert(image.end(), chr.begin(), chr.end());
            write(src / "nes_rom_id.h", rom_id_header("NES", image.data(), image.size(), o.name));
            copy_template(o.meta_templates.parent_path() / "common/runtime/m0_rom_ext.h", src / "m0_rom_ext.h");
            write(src / "nes_cart.c", std::string("#include <stdint.h>\nconst uint8_t *nes_prg; /* set at start-up from the ROM file */\n") +
                  (chr_ram ? "uint8_t nes_chr[8192]; /* CHR-RAM, the game uploads it */\n" : "const uint8_t *nes_chr;\n"));
        } else
        write(src / "nes_cart.c",
              std::string("/* The cartridge, generated by m0recomp (PRG then CHR").append(chr_ram ? " as CHR-RAM: the game fills it" : "").append("). */\n")
              + "#include <stdint.h>\n\n"
              "const uint8_t nes_prg[] = {\n" + rom_data(prg.data(), prg_size) + "};\n\n"
              + (chr_ram ? std::string("uint8_t nes_chr[8192]; /* CHR-RAM, the game uploads it */\n")
                         : "const uint8_t nes_chr[] = {\n" + rom_data(chr.data(), chr_size) + "};\n"));
        std::ostringstream config;
        config << "#pragma once\n"
               << (ext_rom ? "#define M0_ROM_EXTERNAL 1\n" : "")
               << "#define NES_PRG_SIZE " << prg_size << "u\n"
               << "#define NES_MAPPER " << mapper << "\n"
               << "#define NES_CHR_SIZE " << (chr_ram ? 8192u : chr_size) << "u\n"
               << "#define NES_CHR_RAM " << (chr_ram ? 1 : 0) << "\n"
               << "#define NES_VERTICAL_MIRROR " << (header[6] & 1) << "\n"
               /* the 8 KiB at $6000 without a battery: only the small devices
                * do without it */
               << "#define NES_NO_PRG_RAM " << ((o.target == TargetId::meta || pokitto) && !o.scout &&
                                                !(header[6] & 0x02) && mapper != 1 && mapper != 4 ? 1 : 0) << "\n"
               << "#define NES_BATTERY " << ((header[6] & 0x02) ? 1 : 0) << "\n"
               << "#define NES_PAL " << (pal ? 1 : 0) << "\n"
               << "/* the panel's byte order: the META's SPI takes the high byte first */\n"
               << "#define NES_PANEL_SWAP " << (o.target == TargetId::meta ? 1 : 0) << "\n";
        /* a scout loads the explorer's states: the same machine layout as its all-mapper build */
        if (o.scout) config << "#define NES_MMC3_ABLE 1\n";
        if (o.frame_hz)
            config << "#ifndef NES_FRAME_HZ\n#define NES_FRAME_HZ " << o.frame_hz << "\n#endif\n";
        if (o.port)
            config << "#ifndef NES_PORT\n#define NES_PORT 1\n#endif\n";
        if (o.target != TargetId::desktop) {
            const std::string sd = state_base(o.name);
            config << "#define NES_STATE_NAME \"" << sd << ".ST8\"\n"
                   << "#define NES_STATE_NAME83 \"" << name83(sd, "ST8") << "\"\n"
                   << "#define NES_BIN_NAME83 \"" << name83(sd, "BIN") << "\"\n"
                   << "#define NES_STATE_SLOTS 10\n#define NES_STATE_SLOT_SECTORS 16\n";
            if (o.target != TargetId::pc && !fs::exists(o.output / (sd + ".ST8")))
                write(o.output / (sd + ".ST8"), std::string(10u * 16u * 512u, char(0xff)));
        }
        /* the recompiled code's dispatcher (6502.c) */
        if (!o.interpret) config << "#ifndef NES_NATIVE\n#define NES_NATIVE 1\n#endif\n";
        /* the Pokitto runs the PPU's loops from SRAM (ppu_asm.S) */
        if (pokitto) config << "#ifndef NES_PPU_RAMFUNC\n#define NES_PPU_RAMFUNC 1\n#endif\n";
        write(src / "nes_config.h", config.str());

        for (const char* name : { "6502.c", "6502.h", "nes_native.h", "ppu.c", "ppu.h", "ppu_asm.S", "apu.c", "apu.h",
                                  "nes.c", "nes.h", "nes_gen.h" })
            copy_template(tpl / "runtime" / name, src / name);
        /* the panel renderer's box filter (ppu.c, and the harness's check) */
        copy_template(common_dir / "runtime" / "m0_scale.h", src / "m0_scale.h");
        /* the reference renderer's eight pixels at once, on hosts that can */
        copy_template(common_dir / "runtime" / "m0_pal16.h", src / "m0_pal16.h");
        copy_template(common_dir / "runtime" / "m0_oam.h", src / "m0_oam.h");
        copy_template(common_dir / "runtime" / "m0_partial_cov.h", src / "m0_partial_cov.h");
        copy_template(common_dir / "runtime" / "m0_train.h", src / "m0_train.h");
        /* the input scripts' reader (the harness's --input, the PC window's
         * M0_INPUT / M0_RECORD_INPUT) */
        copy_template(common_dir.parent_path() / "consoles" / "pc" / "pc_input.h", src / "pc_input.h");
        /* the idle loops' count (nes_gen.h) */
        copy_template(common_dir / "runtime" / "m0_idle.h", src / "m0_idle.h");
        /* the harness's --explore player */
        copy_template(common_dir / "host" / "m0_explore.h", src / "m0_explore.h");
        copy_template(common_dir / "host" / "m0_explore_host.h", src / "m0_explore_host.h");

        /* the recompiled 6502 code: the vectors, the profile, what they
         * reach; on a console, as much as the flash budget holds, played
         * code first */
        const bool native = !o.interpret;
        if (native) {
            EmitOptions emit;
            emit.prg_size = prg_size;
            emit.wide = mapper == 7;
            emit.mmc1 = mapper == 1;
            emit.mmc3 = mapper == 4;
            emit.uxrom = mapper == 2 && prg_size > 16384u;
            /* the PC has the time for the interpreter's own interrupt
             * timing; the port and the microcontrollers keep the block budget */
            emit.precise = o.precise || (!o.port && (o.target == TargetId::pc || o.target == TargetId::desktop));
            emit.port = o.port;
            const unsigned bpi = o.bytes_per_instruction ? o.bytes_per_instruction : 24u;
            /* the META's 256 KiB less the bootloader's 16, the Pokitto's
             * 228 below its loader: the runtime and the drivers (66, the
             * panel renderer's loops included), the cartridge (PRG, CHR
             * RAM included) and the lookup tables */
            const size_t flash = pokitto ? 0x39000u / 1024u : 256 - 16;
            const int64_t room = o.target == TargetId::desktop || o.target == TargetId::pc
                               ? 0 : int64_t(flash - 66) * 1024 - prg_size - 8192;
            const size_t budget = o.code_budget_bytes ? o.code_budget_bytes
                                : o.target == TargetId::desktop || o.target == TargetId::pc ? 0
                                : room > 0 ? size_t(room) : 0;
            if (o.target != TargetId::desktop && o.target != TargetId::pc && !o.code_budget_bytes && room <= 0)
                throw std::runtime_error("The cartridge leaves no flash budget for the recompiled code"
                                         " (use --nes-interp, or give --code-budget): " + cartridge.string());
            emit.max_instructions = budget ? budget / bpi : 0;
            EmitStats es;
            write(src / "nes_gen.c", emit_code(prg, read_coverage(o.coverage, prg, emit.uxrom), emit, es));
            stats.compiled = es.compiled;
            stats.covered = es.covered;
            stats.regions = es.regions;
            stats.entries = es.entries;
            stats.waits = es.waits;
            if (o.port) {
                std::ostringstream w;
                w << "# NES port waits: " << es.waits << " recognised\n";
                for (const auto& row : es.wait_rows) w << row << "\n";
                write(o.output / "nes_waits.txt", w.str());
                write(o.output / "port_waits.txt", w.str());
            }
        }

        /* the harness sits next to src/ in a generated project, not next to
         * ../runtime as in the checkout */
        write(o.output / "host" / "nes_host.c",
              replace(replace(read(tpl / "host" / "nes_host.c"),
                              "#include \"../runtime/nes.h\"", "#include \"../src/nes.h\""),
                      "#include \"../../consoles/pc/pc_input.h\"", "#include \"../src/pc_input.h\""));
        write(o.output / "host" / "CMakeLists.txt",
              "cmake_minimum_required(VERSION 3.20)\nproject(" + o.name + "_nes_host C)\nset(CMAKE_C_STANDARD 11)\n"
              "if(NOT CMAKE_BUILD_TYPE)\n    set(CMAKE_BUILD_TYPE Release)\nendif()\n"
              "set(SRC ${CMAKE_CURRENT_SOURCE_DIR}/../src)\n"
              "add_executable(" + o.name + "_host nes_host.c ${SRC}/nes.c ${SRC}/6502.c ${SRC}/ppu.c ${SRC}/apu.c ${SRC}/nes_cart.c" +
              (native ? " ${SRC}/nes_gen.c" : "") + ")\n"
              "target_include_directories(" + o.name + "_host PRIVATE ${SRC})\n"
              "target_compile_definitions(" + o.name + "_host PRIVATE NES_EMBEDDED NES_COVERAGE NES_PPU_REFERENCE)\n"
              "target_compile_options(" + o.name + "_host PRIVATE -w)\ntarget_link_libraries(" + o.name + "_host PRIVATE m)\n");

        if (o.target != TargetId::desktop) {
            const auto t = project::Templates::from_meta(o.meta_templates);
            copy_template(tpl / "platform" / "nes_main.cpp", src / "nes_main.cpp");
            project::copy_frontend(t, src);
            for (const char* name : {"m0_state.h", "m0_state.cpp", "m0_sd.h", "m0_fat.c", "m0_fat.h", "m0_card.h"})
                copy_template(t.frontend() / name, src / name);
            /* the audio driver: the frame's samples are 29781 CPU cycles at
             * 1789773 Hz */
            project::write_audio(t, o.target, src, "29781u", "1789773u", "nes.h", "nes_audio_render", "nes_audio_set_rate");
            project::write_config(o.target, src);
            /* the Pokitto: rows pushed and the audio interrupt in Thumb-1
             * from SRAM, its 2 KiB banks in use (the Game Gear's choice) */
            project::write_profile(o.target, src, {pokitto, pokitto, pokitto});
            if (o.target == TargetId::pc) {
                const auto pc = t.console(TargetId::pc);
                for (const char* name : {"pc_hw.c", "pc_hw.h", "pc_frontend.c", "pc_frontend.h", "pc_sd.c"})
                    copy_template(pc / name, src / name);
                write(src / "sg_audio.h", "#pragma once\n#include \"nes.h\"\n"
                                          "#define sg_platform_audio_rate nes_audio_set_rate\n"
                                          "#define sg_platform_audio_render nes_audio_render\n");
                /* the PC plays the NES's own 256x240: the reference renderer
                 * (NES_PPU_REFERENCE) is the display, the panel plan stays off */
                write(src / "nes_config.h", config.str() +
                      "#define PC_COLS 256\n#define PC_ROWS 240\n#define M0_SCREEN_ROWS 240\n"
                      "#define NES_PPU_REFERENCE 1\n");
                write(o.output / "CMakeLists.txt", replace(read(pc / "CMakeLists.txt.in"), "@NAME@", o.name));
                /* the optional Vulkan compositor: copied always, compiled when the
                 * build finds the Vulkan headers and glslangValidator */
                {
                    const fs::path targets = o.meta_templates.parent_path();
                    for (const char* name : { "m0_vk.c", "m0_vk.h", "m0_vk_swapchain.c", "m0_vk_swapchain.h",
                                              "m0_vcapture.c", "m0_vcapture.h", "shaders/m0_present.vert",
                                              "shaders/m0_present.frag" })
                        copy_template(targets / "common" / "video" / name, src / fs::path(name).filename());
                    for (const char* name : { "nes_capture.c", "nes_capture.h", "nes_ppu.comp" })
                        copy_template(targets / "nes" / "video" / name, src / name);
                    copy_template(targets / "consoles" / "pc" / "pc_vulkan.c", src / "pc_vulkan.c");
                    const std::vector<std::pair<std::string, std::string>> shaders = {
                        {"m0_present.vert", "m0_present_vert_spirv"},
                        {"m0_present.frag", "m0_present_frag_spirv"},
                        {"nes_ppu.comp", "nes_ppu_spirv"}};
                    const std::vector<std::string> vulkan_sources = {
                        "pc_vulkan.c", "m0_vk.c", "m0_vk_swapchain.c", "m0_vcapture.c", "nes_capture.c"};
                    std::string vulkan_manifest = "needs vulkan glslang\n", vulkan_cmake, vulkan_headers, vulkan_files;
                    for (const auto& [file, var] : shaders) {
                        vulkan_manifest += "spirv src/" + file + " " + var + " " + var + ".h\n";
                        vulkan_cmake += "    add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/" + var + ".h\n"
                                        "        COMMAND ${GLSLANG} -V --target-env vulkan1.0 --vn " + var + " -o ${CMAKE_CURRENT_BINARY_DIR}/" + var +
                                        ".h ${CMAKE_CURRENT_SOURCE_DIR}/src/" + file + "\n"
                                        "        DEPENDS src/" + file + " VERBATIM)\n";
                        vulkan_headers += " ${CMAKE_CURRENT_BINARY_DIR}/" + var + ".h";
                    }
                    vulkan_manifest += "def M0BOY_PC_VULKAN=1 NES_VIDEO_CAPTURE=1\nlib vulkan\nsrc";
                    for (const auto& file : vulkan_sources) {
                        vulkan_manifest += " src/" + file;
                        vulkan_files += " src/" + file;
                    }
                    write(o.output / "m0_vulkan.cmake",
                          "find_package(Vulkan QUIET)\nfind_program(GLSLANG glslangValidator)\n"
                          "if(Vulkan_FOUND AND GLSLANG)\n" + vulkan_cmake +
                          "    target_sources(" + o.name + " PRIVATE" + vulkan_files + vulkan_headers + ")\n"
                          "    target_include_directories(" + o.name + " PRIVATE ${CMAKE_CURRENT_BINARY_DIR})\n"
                          "    target_compile_definitions(" + o.name + " PRIVATE M0BOY_PC_VULKAN=1 NES_VIDEO_CAPTURE=1)\n"
                          "    target_link_libraries(" + o.name + " PRIVATE Vulkan::Vulkan)\nendif()\n");
                    // the same build without CMake (m0recomp's direct driver): every source of src/, the SD card protocol aside
                    project::PcProgram prog; prog.exe = o.name; prog.omit = {"m0_sd.c"};
                    prog.globs = {"src/*.c", "src/*.cpp"};
                    for (const auto& file : vulkan_sources)
                        prog.omit.insert(prog.omit.begin(), file);
                    project::write_manifest(o.output, {prog});
                    std::ofstream(o.output / "m0boy.build", std::ios::app) << vulkan_manifest << "\nend\n";
                }
            } else if (pokitto) {
                copy_template(t.frontend() / "m0_sd.c", src / "m0_sd.c");
                project::copy_pokitto_drivers(t, src, {"pokitto_lcd_asm.S", "pokitto_audio_asm.S", "pokitto_sd.c"});
                const std::string sources = "${SRC}/nes.c ${SRC}/6502.c ${SRC}/ppu.c ${SRC}/ppu_asm.S ${SRC}/apu.c ${SRC}/nes_cart.c" +
                                            std::string(native ? " ${SRC}/nes_gen.c" : "") +
                                            " ${SRC}/nes_main.cpp ${SRC}/m0_menu.cpp ${SRC}/m0_state.cpp ${SRC}/m0_sd.c ${SRC}/m0_fat.c";
                project::write_pokitto_project(t, o.output, o.name, o.compiler, "nes", sources, " ${SRC}/pokitto_*.S",
                                               project::pokitto_ld(t, o.name));
            } else {
                /* Every META firmware offers USB SD mode: the card's driver */
                copy_template(t.frontend() / "m0_sd.c", src / "m0_sd.c");
                copy_template(t.console(TargetId::meta) / "meta_sd_bus.cpp", src / "meta_sd_bus.cpp");
                /* the picture's columns are sampled 256 -> 160: the panel's
                 * full width, the meta_lcd.cpp column window patch is not
                 * needed */
                project::copy_meta_drivers(t, src);
                project::write_meta_project(t, o.output, o.name, o.compiler);
            }
        }
        write(marker, target + "\n");
        write(o.output / "README.md",
              "# NES project: " + o.name + "\n\n" +
              (native ? std::string("The cartridge's 6502 code recompiled to C (src/nes_gen.c) on the 2A03/2C02 runtime,\n"
                                    "the interpreter for the rest.  A profile: host/build/" + o.name + "_host --interp --coverage cov.txt\n"
                                    "(then m0recomp --system nes ... --coverage cov.txt).\n\n")
                      : std::string("The cartridge interpreted on the 2A03/2C02 runtime.\n\n")) +
              "Host: cmake -G Ninja -S host -B host/build && ninja -C host/build\n"
              "Run: host/build/" + o.name + "_host --frames 300 [--ppm shot.ppm] [--input script.txt] [--interp] [--coverage f]\n\n" +
              (o.target == TargetId::pc ? "The SDL2 window: M0_RECORD_INPUT=session.input records what the game receives\n"
                                         "(M0_INPUT=script.txt plays a script); the host replays it: --input session.input.\n\n"
               : "") +
              (o.target == TargetId::meta ? "Firmware: pio run  (flash with pio run -t upload)\n"
               : pokitto ? "Firmware: cmake -G Ninja -S . -B build -DCMAKE_TOOLCHAIN_FILE=arm-toolchain.cmake && ninja -C build\n" : "") +
              (o.target == TargetId::meta || pokitto ? "Copy the generated .ST8 file beside the .BIN on the SD card for ten save-state slots.\n" : ""));
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}

} // namespace m0boy::nes
