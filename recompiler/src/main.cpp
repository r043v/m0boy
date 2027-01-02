extern "C" {
#include "saturn.h"
}
#include "saturn_blocks.h"
#include "saturn_code.h"
#include "saturn_port.h"
#include "saturn_sound.h"
#include <bitset>
#include "m0boy/patterns.h"
#include "m0boy/console_project.h"
#include "m0boy/gp32_aot.h"
#include "system/gba/generator.h"
// m0recomp command line: one ROM in, one generated project out.
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <set>
#include <sstream>
#include <string>
#include <vector>
#include "cli.h"
#include "recompiler/rom.h"
#include "m0boy/rom_external.h"
#include "m0boy/system.h"
#include "m0boy/m0plus_generator.h"
#include "m0boy_optimise_cmake.h"
#include "m0boy_gp32_sources.h"
#include "system/neogeo/generator.h"
#include "embedded_targets.h"
#include "m0boy/sg1000.h"
#include "m0_msx_layout.h"
#include "m0boy/sg1000_generator.h"
#include "m0boy/pico8_generator.h"
#include "m0boy/nes_generator.h"
#include "m0boy/pce_generator.h"
#include "m0boy/ngp_generator.h"
#include "m0boy/ws_generator.h"
#include "m0boy/dos_generator.h"
#include "m0boy/snes_generator.h"
#include "m0boy/megadrive_generator.h"
#include "m0boy/vectrex_generator.h"
#include "m0boy/cpu/huc6280/decoder.h"
#include "m0boy/cpu/m0plus/decoder.h"
#include "m0boy/cpu/m6502/decoder.h"
#include "m0boy/cpu/z80/decoder.h"
#include "recompiler/codegen/meta_emitter.h"
namespace fs = std::filesystem; // every path below
/* The gbl templates: --meta-dir, the environment, beside the executable or the
 * working directory, the build's checkout, else the library's embedded copy. */
static fs::path resolve_meta_dir(const char* argv0, const fs::path& explicit_dir) {
    const char* environment = std::getenv("M0RECOMP_META_DIR");
    std::error_code ec;
    const fs::path program = fs::absolute(argv0, ec).parent_path();
    const fs::path relative = fs::path("targets") / "meta";
    for (const fs::path& dir : {explicit_dir, fs::path(environment ? environment : ""),
                                program.empty() ? fs::path() : program / relative,
                                program.empty() ? fs::path() : program.parent_path().parent_path() / relative,
                                fs::current_path() / relative,
#ifdef M0RECOMP_DEFAULT_META_DIR
                                fs::path(M0RECOMP_DEFAULT_META_DIR)
#else
                                fs::path()
#endif
         }) {
        if (!dir.empty() && fs::is_regular_file(dir / "runtime" / "gbl.h", ec) &&
            fs::is_regular_file(dir / "platform" / "gb_main.cpp", ec))
            return fs::weakly_canonical(dir, ec);
    }
    const fs::path carried = m0boy::embedded_targets_dir();
    return carried.empty() ? fs::path() : carried / "meta";
}

static void copy_gp32_runtime(const fs::path& gp32, const fs::path& output) {
    const auto overwrite = fs::copy_options::overwrite_existing;
    for (const char *name : M0BOY_GP32_SOURCES) {
        fs::create_directories((output / name).parent_path());
        fs::copy_file(gp32.parent_path().parent_path() / name, output / name, overwrite);
    }
    fs::create_directories(output / "gp32/runtime");
    for (const char *name : {"consoles/pc/pc_frontend.h", "consoles/pc/pc_frontend.c", "common/host/m0_native_code.h"}) {
        fs::create_directories((output / name).parent_path());
        fs::copy_file(gp32.parent_path() / name, output / name, overwrite);
    }
    fs::create_directories(output / "common/platform");
    fs::create_directories(output / "common/runtime");
    for (const auto& entry : fs::directory_iterator(gp32.parent_path() / "common/runtime"))
        if (entry.path().filename().string().starts_with("armv4t_") && entry.path().extension() == ".h")
            fs::copy_file(entry.path(), output / "common/runtime" / entry.path().filename(), overwrite);
    for (const auto& entry : fs::directory_iterator(gp32 / "runtime"))
        if (entry.is_regular_file())
            fs::copy_file(entry.path(), output / "gp32/runtime" / entry.path().filename(), overwrite);
    for (const char* file : {"make_card.py", "sync_card.py"})
        fs::copy_file(gp32 / file, output / "gp32" / file, overwrite);
    fs::copy_file(gp32.parent_path() / "common/platform/m0_font.h",
                  output / "common/platform/m0_font.h", overwrite);
}

/* The common Vulkan window for a GP32 player: the compositor draws the panel when
 * the build finds the Vulkan headers and glslang, else the player stays in software. */
static void append_gp32_vulkan(const fs::path& targets, const fs::path& output) {
    const auto overwrite = fs::copy_options::overwrite_existing;
    for (const char* dir : {"video", "gp32/video", "consoles/pc"}) fs::create_directories(output / dir);
    fs::copy_file(targets / "consoles/pc/pc_vulkan.c", output / "consoles/pc/pc_vulkan.c", overwrite);
    for (const char* name : {"m0_vk.c", "m0_vk.h", "m0_vk_swapchain.c", "m0_vk_swapchain.h", "m0_vcapture.c",
                             "m0_vcapture.h", "shaders/m0_present.vert", "shaders/m0_present.frag"})
        fs::copy_file(targets / "common/video" / name, output / "video" / fs::path(name).filename(), overwrite);
    for (const char* name : {"gp32_capture.c", "gp32_capture.h", "gp32_lcd.comp"})
        fs::copy_file(targets / "gp32/video" / name, output / "gp32/video" / name, overwrite);
    std::ofstream manifest(output / "m0boy.build", std::ios::app);
    manifest << "needs vulkan glslang\n";
    for (const auto& [file, var] : {std::pair{"video/m0_present.vert", "m0_present_vert_spirv"},
                                    std::pair{"video/m0_present.frag", "m0_present_frag_spirv"},
                                    std::pair{"gp32/video/gp32_lcd.comp", "gp32_lcd_spirv"}})
        manifest << "spirv " << file << " " << var << " " << var << ".h\n";
    manifest << "inc video gp32/video\ndef M0BOY_PC_VULKAN=1\nlib vulkan\n"
                "src consoles/pc/pc_vulkan.c video/m0_vk.c video/m0_vk_swapchain.c video/m0_vcapture.c "
                "gp32/video/gp32_capture.c\nend\n";
    if (!manifest) throw fs::filesystem_error("cannot write the manifest", output,
                                              std::make_error_code(std::errc::io_error));
}

/* A GP32 project recompiling the code deepeel found (`--coverage app.code`,
 * with the image it wrote next to it). Self contained: it carries the runtime,
 * the application and the map. */
static bool write_gp32_native_project(const fs::path& gp32, const fs::path& application,
                                      const fs::path& map, const fs::path& output, bool window,
                                      std::string& error, bool port = false) {
    std::string line;
    std::ifstream header(map);
    if (!std::getline(header, line) || line.rfind("# deepeel gp32 code v1", 0) != 0) {
        error = map.string() + " is not a deepeel GP32 code map (deepeel gp32 explore --code)";
        return false;
    }
    fs::path image = map;
    image += ".image.bin";
    if (!fs::is_regular_file(image)) {
        error = "missing the covered image " + image.string();
        return false;
    }
    std::string extension = application.extension().string();
    for (char& c : extension) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (extension != ".fxe" && extension != ".gxb" && extension != ".zpk") extension = ".fxe";
    try {
        const auto overwrite = fs::copy_options::overwrite_existing;
        fs::create_directories(output / "app");
        copy_gp32_runtime(gp32, output);
        for (const char* file : {"CMakeLists.txt", "build.sh", "run.sh"})
            fs::copy_file(gp32 / "native" / file, output / file, overwrite);
        if (port) {
            std::ofstream flag(output / "gp32_port.cmake");
            flag << "set(M0_ARM_PORT ON CACHE BOOL \"\")\n";
            if (!flag) { error = "cannot write gp32_port.cmake"; return false; }
        }
        fs::copy_file(application, output / "app" / ("app" + extension), overwrite);
        fs::copy_file(map, output / "app/app.code", overwrite);
        fs::copy_file(image, output / "app/app.image.bin", overwrite);
        std::ofstream settings(output / "app/settings.sh");
        settings << "app=app" << extension << "\ntargets=\"m0_gp32_bench "
                 << (window ? "m0_gp32_sdl" : "m0_gp32_boot") << "\"\n";
        settings.close();
        if (!settings) {
            error = "cannot write the project settings";
            return false;
        }
        // The application recompiled to C here (no Python, no CMake step), and the build of the programs for the
        // compiler-only driver: the machine's sources, the recompiled parts, then the player.
        fs::create_directories(output / "aot");
        m0boy::Gp32AotStats aot;
        m0boy::Gp32AotOptions aot_options;
        aot_options.port = port;
        if (!m0boy::gp32_recompile((output / "app/app.code").string(), (output / "app/app.image.bin").string(),
                                   (output / "aot/app_aot.c").string(), aot, error, aot_options))
            return false;
        std::cout << "  GP32: " << aot.arm << " ARM and " << aot.thumb << " Thumb instructions recompiled in "
                  << aot.parts << " parts\n";
        const std::string rt = "gp32/runtime/";
        std::vector<m0boy::project::PcProgram> programs;
        // the player last: the optional Vulkan block appended below belongs to the last program
        for (const char* name : {"m0_gp32_bench", window ? "m0_gp32_sdl" : "m0_gp32_boot"}) {
            m0boy::project::PcProgram p;
            p.exe = name;
            p.cstd = "c11";
            p.includes = {"gp32/runtime"};
            p.defines = {"M0_GP32_AOT", "M0_GP32_PC_TOOLS=1"};
            if (port) p.defines.push_back("M0_ARM_PORT");
            p.flags = {"-ffunction-sections", "-fdata-sections", "-fno-asynchronous-unwind-tables", "-fno-unwind-tables",
                       "-fno-ident", "-fno-stack-protector"};
            p.ldflags = {"-Wl,--gc-sections"};
            p.libs = {"m", "z"};
            p.sdl2 = false;
            p.globs = {"aot/*.c"};
            for (const char* f : {"s3c2400_bus.c", "gp32_smc.c", "gp32_exec.c", "gp32_hle.c", "gp32_state.c", "gp32_shot.c"})
                p.sources.push_back(rt + f);
            // every program of this build runs one machine
            p.groups.push_back({"", {rt + "s3c2400.c"}, {"-DM0_GP32_ONE_MACHINE"}});
            p.groups.push_back({"", {rt + "gp32_host.c"},
                                {"-DGP32_SYNC_CARD=\"" + (fs::absolute(output) / "gp32/sync_card.py").string() + "\""}});
            if (std::string(name) == "m0_gp32_sdl") {
                p.sdl2 = true;
                p.includes.push_back("common/platform");
                p.defines.push_back("SDL_MAIN_HANDLED");
                p.sources.insert(p.sources.end(), {rt + "gp32_sdl.c", rt + "gp32_menu.c", "consoles/pc/pc_frontend.c"});
            } else {
                p.sources.push_back(rt + (std::string(name) == "m0_gp32_bench" ? "gp32_bench.c" : "gp32_boot.c"));
            }
#ifdef _WIN32
            p.ldflags.insert(p.ldflags.end(), {"-static", "-Wl,--stack,8388608"});
#endif
            programs.push_back(p);
        }
        m0boy::project::write_manifest(output, programs);
        if (window) append_gp32_vulkan(gp32.parent_path(), output);
    } catch (const fs::filesystem_error& e) {
        error = e.what();
        return false;
    }
    return true;
}

/* --meta-code-budget: flash bytes for generated code (0 = derived from the
 * ROM size, see MetaTargetOptions::code_budget_bytes). */
static size_t g_meta_code_budget = 0;
/* Vectrex: the system ROM a console firmware embeds, the BIOS intro kept */
static fs::path g_vectrex_bios;
static bool g_vectrex_full_boot = false;
static long g_meta_sync_cycles = -1; /* SG/GG fast mode; -1: the emitter's default */
static int g_meta_stream = -1;                  /* --meta-stream auto|on|off */
static std::vector<fs::path> g_rom_profiles;    /* --rom-profile FILE */
static fs::path g_rom_plan;                     /* --rom-plan FILE (Game Boy too) */
static std::vector<fs::path> g_ram_code;        /* --ram-code FILE (repeatable) */
static std::vector<fs::path> g_rtcode;          /* --rtcode FILE (repeatable) */
static size_t g_meta_resident = 0;              /* --meta-rom-resident-kib */
static bool g_meta_pack = false;                /* --meta-pack */
static bool g_cgb = false;                      /* --cgb: CGB mode for Game Boy, pc target */
static std::string g_sd_name;                   /* --sd-name */

/* Refuse a (system, target) pair: when the hardware cannot run the runtime,
 * say so with the numbers; otherwise name the missing pipeline. */
// Where the project of this run goes; set wherever the output directory is decided.
static fs::path g_project_dir;

static int refuse_target(const m0boy::SystemDescriptor& source, m0boy::TargetId id,
                         const std::string& target) {
    const auto& facts = m0boy::target_descriptor(id);
    const std::string misfit = m0boy::target_misfit_reason(source, facts);
    if (!misfit.empty()) {
        std::cerr << "Error: --target " << target << " cannot run " << source.name
                  << ": " << misfit << "\n";
        return 1;
    }
    std::cerr << "Error: " << source.name << " code generation is not available for --target "
              << target << "\n";
    return 1;
}

static int run_meta_target(const char* argv0, const std::string& rom_path,
                           const std::string& output_dir, const std::string& output_prefix,
                           const fs::path& explicit_meta_dir,
                           const std::vector<fs::path>& coverage_paths, bool precise,
                           size_t bytes_per_instruction,
                           bool emit_comments, m0boy::TargetId target_id, bool thumb, const std::string& compiler,
                           const std::vector<fs::path>& rtcode_files, bool all_entries, bool port) {
    m0recomp::MetaTargetOptions options;
    options.all_entries = all_entries;
    options.port = port;
    options.pokitto = target_id == m0boy::TargetId::pokitto;
    options.espboy = target_id == m0boy::TargetId::espboy;
    options.pc = target_id == m0boy::TargetId::pc;
    options.odroid = target_id == m0boy::TargetId::odroid;
    options.aka = target_id == m0boy::TargetId::aka;
    options.cgb = g_cgb;
    options.template_dir = resolve_meta_dir(argv0, explicit_meta_dir);
    if (options.template_dir.empty()) {
        std::cerr << "Error: could not locate targets/meta. Use --meta-dir or M0RECOMP_META_DIR.\n";
        return 1;
    }
    auto rom = m0recomp::ROM::load(rom_path);
    if (!rom || !rom->is_valid()) {
        std::cerr << "Error: cannot load ROM " << rom_path;
        if (rom) std::cerr << ": " << rom->error();
        std::cerr << "\n";
        return 1;
    }
    options.name = output_prefix.empty() ? sanitize_prefix(fs::path(rom_path).stem().string())
                                         : output_prefix;
    options.sd_name = g_sd_name;
    options.output_dir = output_dir.empty()
                             ? fs::path(fs::path(rom_path).stem().string() + ("_" + std::string(m0boy::target_descriptor(target_id).name)))
                             : fs::path(output_dir);
    g_project_dir = options.output_dir;
    options.coverage_files = coverage_paths;
    options.ram_code_files = g_ram_code;
    options.rtcode_files = rtcode_files;
    options.bytes_per_instruction = bytes_per_instruction;
    options.code_budget_bytes = g_meta_code_budget;
    options.stream = g_meta_stream;
    options.rom_profile_files = g_rom_profiles;
    options.rom_plan = g_rom_plan;
    options.rom_resident_bytes = g_meta_resident;
    options.pack = g_meta_pack;
    options.compiler = compiler;
    options.thumb = thumb;
    options.precise = precise;
    options.emit_comments = emit_comments;

    m0recomp::MetaTargetStats stats;
    std::string error;
    if (!m0recomp::generate_meta_project(*rom, options, stats, error)) {
        return fail(error);
    }
    if (coverage_paths.empty()) {
        std::cout << "No --coverage profile: the project runs everything in the gbl interpreter.\n"
                     "Record a profile with host/build/" << options.name << "_profile --interp --coverage <file>\n"
                     "and regenerate with --coverage <file> (see targets/meta/README.md).\n";
    }
    const size_t cart_ram = rom->header().ram_size_bytes;
    if (cart_ram > 4096 && options.espboy) {
        std::cout << "Warning: " << cart_ram << " bytes of cartridge RAM are allocated in the "
                  << "ESPboy's 80 KiB; check the PlatformIO RAM report.\n";
    } else if (cart_ram > 4096 && (options.pokitto || options.espboy == false && options.pc == false &&
                                   options.odroid == false && options.aka == false)) {
        std::cout << "Warning: " << cart_ram << " bytes of cartridge RAM are allocated in the "
                  << (options.pokitto ? "Pokitto's 32 KiB; check the link map.\n"
                                      : "META's 32 KiB; check the PlatformIO RAM report.\n");
    }
    std::cout << std::dec;
    std::cout << "Flash budget: about " << stats.budget_instructions << " compiled instructions";
    if (stats.speculative)
        std::cout << " (static analysis contributes " << stats.speculative_kept << " of "
                  << stats.speculative << ")";
    std::cout << "\n";
    std::cout << "gbl project written to " << options.output_dir.string() << "\n"
              << "  coverage records:   " << stats.covered << "\n"
              << "  compiled:           " << stats.compiled << " instructions in "
              << stats.regions << " regions\n"
              << "  interpreter only:   " << stats.dropped << "\n"
              << (stats.data_skipped ? "  proven data:        " + std::to_string(stats.data_skipped) +
                                             " coverage records left as data (cov flag 8)\n"
                                     : "")
              << (stats.rtcode_runs ? "  rtcode:             " + std::to_string(stats.rtcode_runs) + " runs, " +
                    std::to_string(stats.rtcode_bytes) + " code bytes" +
                    (stats.rtcode_skipped ? ", " + std::to_string(stats.rtcode_skipped) +
                          " skipped (VRAM/malformed)" : "") + "\n"
                    : "")
              << (stats.rom_profile_source.empty() ? ""
                      : "  ROM read profile:   " + stats.rom_profile_source + "\n")
              << "  dispatch entries:   " << stats.dispatch_entries << "\n"
              << (thumb ? "  register IR:        " + std::to_string(stats.register_blocks) +
                          " blocks, " + std::to_string(stats.thumb_blocks) + " Thumb blocks\n" : "")
              << "  wait loops:         " << stats.spin_loops << " polling, " << stats.counted_loops
              << " delay (fast-forwarded)\n"
              << (stats.stream && stats.sd
                      ? "  ROM streaming:      " + std::to_string(stats.resident_chunks * 4) +
                            " KiB of banks 1+ in flash, " + std::to_string(stats.streamed_chunks * 4) +
                            " KiB read from the SD card as " + stats.stream_file + "\n"
                      : std::string())
              << (stats.packed
                      ? "  ROM packed:         " + std::to_string(stats.resident_chunks * 4) +
                            " KiB of banks 1+ raw, " + std::to_string(stats.packed_raw_bytes / 1024) +
                            " KiB LZSS-packed in flash into " + std::to_string((stats.packed_bytes + 1023) / 1024) +
                            " KiB\n"
                      : std::string())
              << (!stats.pack_note.empty() ? "  --meta-pack:        not applied, " + stats.pack_note + "\n"
                                           : std::string())
              << (options.port ? "  mode:               true port (direct calls, constant registers, waits to events)\n" : "")
              << (precise ? "  mode:               precise (interrupt poll per instruction)\n" : "")
              << (options.pc ? std::string("Build firmware:  cmake -B ") + (options.output_dir / "build").string() +
                                  " -S " + options.output_dir.string() + " && cmake --build " +
                                  (options.output_dir / "build").string() + "\n"
                     : options.pokitto ? "Build firmware:  make -C " + options.output_dir.string() + "\n"
                                       : "Build firmware:  pio run -d " + options.output_dir.string() + "\n")
              << "Build host test: cmake -G Ninja -S " << (options.output_dir / "host").string()
              << " -B " << (options.output_dir / "host" / "build").string() << "\n";
    return 0;
}

// Every generated host project gets link-time optimisation and the M0BOY_PGO option:
// cmake/optimise.cmake is copied next to its CMakeLists.txt and included after project().
// Firmware projects keep their own settings: only host/ and the SDL2 windows qualify.
static void add_optimise(const fs::path& dir, bool host) {
    const fs::path lists = dir / "CMakeLists.txt";
    std::ifstream in(lists, std::ios::binary);
    if (!in) return;
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    if ((!host && text.find("SDL2") == std::string::npos) ||
        text.find("idf_component_register") != std::string::npos ||
        text.find("include(\"${CMAKE_CURRENT_SOURCE_DIR}/m0boy_optimise.cmake\")") != std::string::npos)   // the include, not a comment naming the file
        return;
    const size_t project = text.find("\nproject(");
    if (project == std::string::npos) return;
    const size_t after = text.find('\n', project + 1);
    if (after == std::string::npos) return;
    std::string add;
    add += "include(\"${CMAKE_CURRENT_SOURCE_DIR}/m0boy_optimise.cmake\")\n";
    text.insert(after + 1, add);
    if (write_text_file(dir / "m0boy_optimise.cmake", M0BOY_OPTIMISE_CMAKE) &&
        write_text_file(dir / "m0boy_pgo.cmake", M0BOY_PGO_CMAKE))
        write_text_file(lists, text);
}

static int m0recomp_run(int argc, char* argv[]);

int m0recomp_main(int argc, char* argv[]) {
    g_project_dir.clear();
    const int status = m0recomp_run(argc, argv);
    if (status == 0 && !g_project_dir.empty()) {
        add_optimise(g_project_dir, false);
        add_optimise(g_project_dir / "host", true);
    }
    return status;
}

static int m0recomp_run(int argc, char* argv[]) {
    if (argc < 2) return std::cout << "m0recomp " << M0RECOMP_VERSION << "\n\n", usage_error(argv[0]);
    if (argc == 2) {
        const std::pair<const char*, const char*> versions[] = {
            {"--version", M0RECOMP_VERSION},
            {"--meta-version", M0RECOMP_META_VERSION},
            {"--espboy-version", M0RECOMP_ESPBOY_VERSION},
            {"--pokitto-version", M0RECOMP_POKITTO_VERSION},
            {"--pc-version", M0RECOMP_PC_VERSION},
            {"--odroid-version", M0RECOMP_ODROID_VERSION},
            {"--aka-version", M0RECOMP_AKA_VERSION},
        };
        for (const auto& [option, version] : versions) {
            if (std::string(argv[1]) != option) continue;
            std::cout << version << "\n";
            return 0;
        }
    }
    std::string rom_path, output_dir, output_prefix; // what to read, where to write
    bool disasm_only = false;
    bool retired_coverage_map = false;
    size_t limit_instructions = 0; // --limit, --disasm only
    int specific_bank = -1;        // --bank
    bool emit_comments = false;
    std::string system_name = "auto";
    std::optional<m0boy::CpuId> requested_cpu;
    bool list_systems = false;
    bool list_targets = false;
    bool info_only = false;
    std::string target;  // empty: the source's default, set once it is known
    std::vector<fs::path> coverage_paths;
    std::string meta_compiler = "gcc";
    bool meta_thumb = false;
    bool meta_precise = false;
    bool pico8_own = false;
    bool nes_interp = false;
    bool ws_port = false;
    bool gba_port = false, gp32_port = false;
    bool gb_port = false, nes_port = false, sg_port = false, pce_port = false, ngp_port = false, snes_port = false, md_port = false, neogeo_port = false;
    std::string spx_file;
    unsigned nes_frame_hz = 0;
    bool scout_build = false;
    bool megadrive_rom_external = false;
    bool meta_all_entries = false;
    size_t meta_bpi = 20;
    bool meta_bpi_set = false;
    size_t meta_fill = 0;
    fs::path rom_plan;
    fs::path meta_dir;
    std::string msx_mapper_name;
    bool msx_pack = false;
    for (int at = 1; at < argc; ++at) { // options and the ROM, in any order
        const std::string arg = argv[at];
        const bool valued = at + 1 < argc; // a trailing option without its value is ignored

        if (arg == "-h" || arg == "--help") return print_usage(argv[0]), 0;
        /* options taking a value, then plain switches */
        else if (valued && (arg == "-o" || arg == "--output")) g_project_dir = output_dir = argv[++at];
        else if (valued && arg == "--sd-name") g_sd_name = argv[++at];
        else if (valued && arg == "--output-prefix") output_prefix = argv[++at];
        else if (valued && arg == "--limit") limit_instructions = std::stoul(argv[++at]);
        else if (valued && arg == "--bank") specific_bank = std::stoi(argv[++at]);
        else if (arg == "-o" || arg == "--output" || arg == "--sd-name" || arg == "--output-prefix" ||
                 arg == "--limit" || arg == "--bank") continue; // trailing option without its value
        else if (arg == "-d" || arg == "--disasm") { disasm_only = true; }
        else if (arg == "--comments") { emit_comments = true; }
        else if (arg == "--system" || arg == "--cpu") {
            if (at + 1 >= argc) {
                std::cerr << "Error: " << arg << " requires a value\n";
                return 1;
            }
            const std::string value = argv[++at];
            if (arg == "--system") {
                if (value != "auto" && !m0boy::parse_system(value)) {
                    std::cerr << "Error: unknown --system '" << value << "'\n";
                    return 1;
                }
                system_name = value;
            } else {
                requested_cpu = m0boy::parse_cpu(value);
                if (!requested_cpu) {
                    std::cerr << "Error: unknown --cpu '" << value << "'\n";
                    return 1;
                }
            }
        } else if (arg == "--list-systems") {
            list_systems = true;
        } else if (arg == "--list-targets") {
            list_targets = true;
        } else if (arg == "--info") {
            info_only = true;
        } else if (arg == "--target") {
            if (at + 1 < argc) {
                target = argv[++at];
            }
        } else if (arg == "--scout") {
            scout_build = true;   // Saturn, NES: the explorer's binary
        } else if (arg == "--coverage") {
            if (at + 1 < argc) {
                coverage_paths.emplace_back(argv[++at]);
            }
        } else if (arg == "--coverage-map") {
            if (at + 1 < argc) {
                ++at; retired_coverage_map = true; /* retired: deepeel coverage v1 names the windows */
            }
        } else if (arg == "--ram-code") {
            if (at + 1 < argc) {
                g_ram_code.emplace_back(argv[++at]);
            }
        } else if (arg == "--rtcode") {
            if (at + 1 < argc) {
                g_rtcode.emplace_back(argv[++at]);
            }
        } else if (arg == "--meta-compiler") {
            if (at + 1 >= argc) {
                std::cerr << "Error: --meta-compiler requires gcc or clang\n";
                return 1;
            }
            meta_compiler = argv[++at];
            if (meta_compiler != "gcc" && meta_compiler != "clang") {
                std::cerr << "Error: --meta-compiler requires gcc or clang\n";
                return 1;
            }
        } else if (arg == "--meta-thumb") {
            meta_thumb = true;
        } else if (arg == "--p8n") {
            pico8_own = true;
        } else if (arg == "--meta-precise") {
            meta_precise = true;
        } else if (arg == "--cgb") {
            g_cgb = true;
        } else if (arg == "--nes-interp" || arg == "--interp") {
            nes_interp = true;
        } else if (arg == "--ws-port") {
            ws_port = true;
        } else if (arg == "--gba-port") {
            gba_port = true;
        } else if (arg == "--gp32-port") {
            gp32_port = true;
        } else if (arg == "--arm-port") {
            gba_port = gp32_port = true;
        } else if (arg == "--gb-port" || arg == "--gameboy-port") {
            gb_port = true;
        } else if (arg == "--nes-port") {
            nes_port = true;
        } else if (arg == "--sms-port" || arg == "--gg-port" || arg == "--master-system-port" ||
                   arg == "--sg1000-port" || arg == "--msx-port") {
            sg_port = true;
        } else if (arg == "--pce-port") {
            pce_port = true;
        } else if (arg == "--ngp-port") {
            ngp_port = true;
        } else if (arg == "--snes-port") {
            snes_port = true;
        } else if (arg == "--spx") {
            spx_file = at + 1 < argc ? argv[at + 1] : "";
            if (spx_file.empty()) { std::cerr << "Error: --spx needs a file\n"; return 1; }
            at++;
        } else if (arg.rfind("--no-pattern=", 0) == 0) {
            const std::string type = arg.substr(13);
            if (std::find(std::begin(m0::pattern_types), std::end(m0::pattern_types), type) ==
                std::end(m0::pattern_types)) {
                std::cerr << "Error: --no-pattern knows wait_forever, wait_event, wait_timed, delay, wait_counted, may_wait\n";
                return 1;
            }
            m0::patterns_off().insert(type);
        } else if (arg == "--md-port" || arg == "--megadrive-port") {
            md_port = true;
        } else if (arg == "--neogeo-port" || arg == "--ng-port") {
            neogeo_port = true;
        } else if (arg == "--port") {
            gb_port = nes_port = sg_port = pce_port = ngp_port = snes_port = md_port = neogeo_port = ws_port = true;
            gba_port = gp32_port = true;
        } else if (arg == "--frame-hz") {
            if (at + 1 >= argc) { std::cerr << "Error: --frame-hz needs a rate (25 to 120)\n"; return 1; }
            nes_frame_hz = std::strtoul(argv[++at], nullptr, 10);
            if (nes_frame_hz < 25 || nes_frame_hz > 120) {
                std::cerr << "Error: --frame-hz needs a rate of 25 to 120\n";
                return 1;
            }
        } else if (arg == "--rom-external") {
            megadrive_rom_external = true;
            m0boy::g_rom_external = true;
        } else if (arg == "--meta-all-entries") {
            meta_all_entries = true;
        } else if (arg == "--bios") {
            if (at + 1 >= argc) {
                std::cerr << "Error: --bios requires a file\n";
                return 1;
            }
            g_vectrex_bios = argv[++at];
        } else if (arg == "--full-boot") {
            g_vectrex_full_boot = true;
        } else if (arg == "--meta-bytes-per-instruction") {
            if (at + 1 < argc) {
                meta_bpi = std::stoul(argv[++at]);
                meta_bpi_set = true;
            }
        } else if (arg == "--meta-fill-bytes") {
            if (at + 1 < argc) meta_fill = std::stoul(argv[++at]);
        } else if (arg == "--rom-plan") {
            if (at + 1 < argc) g_rom_plan = rom_plan = argv[++at];
        } else if (arg == "--meta-pack") {
            g_meta_pack = true;
        } else if (arg == "--meta-stream") {
            if (at + 1 < argc) {
                const std::string v = argv[++at];
                g_meta_stream = v == "on" ? 1 : v == "off" ? 0 : -1;
            }
        } else if (arg == "--rom-profile") {
            if (at + 1 < argc) g_rom_profiles.emplace_back(argv[++at]);
        } else if (arg == "--meta-rom-resident-kib") {
            if (at + 1 < argc) g_meta_resident = std::stoul(argv[++at]) * 1024u;
        } else if (arg == "--meta-code-budget") {
            if (at + 1 < argc) {
                g_meta_code_budget = std::stoul(argv[++at]);
            }
        } else if (arg == "--meta-sync-cycles") {
            if (at + 1 < argc) g_meta_sync_cycles = std::stol(argv[++at]);
        } else if (arg == "--msx-pack") {
            msx_pack = true;
        } else if (arg == "--msx-mapper") {
            if (at + 1 < argc) msx_mapper_name = argv[++at];
        } else if (arg == "--meta-dir") {
            if (at + 1 < argc) {
                meta_dir = argv[++at];
            }
        } else if (!arg.starts_with('-')) {
            rom_path = arg; // the last one wins
        } else
            return std::cerr << "Unknown option: " << arg << "\n", 1;
    } // every argument consumed
    if (retired_coverage_map) {
        std::cerr << "Error: --coverage-map is retired; pass deepeel's coverage v1 with --coverage (its @ tokens name the CPU windows)\n";
        return 1;
    }

    if (list_systems) {
        for (const auto& system : m0boy::systems()) {
            std::cout << system.name << " cpu=" << m0boy::cpu_descriptor(system.cpu).name
                      << " inspect=yes disasm="
                      << (m0boy::cpu_descriptor(system.cpu).decoder_available ? "yes" : "no")
                      << " codegen=";
            bool any = false;
            for (const auto& facts : m0boy::targets()) {
                if (!system.supports(facts.id)) continue;
                std::cout << (any ? "," : "") << facts.name;
                any = true;
            }
            if (!any) std::cout << "unavailable";
            std::cout << "\n";
        }
        return 0;
    }
    if (list_targets) {
        for (const auto& facts : m0boy::targets()) {
            std::cout << facts.name
                      << (facts.host ? " host=yes" : " host=no")
                      << " ram=" << facts.ram_bytes / 1024 << "K"
                      << " psram=" << facts.psram_bytes / 1024 << "K"
                      << " flash=" << facts.flash_app_bytes / 1024 << "K"
                      << " screen=" << facts.screen_cols << "x" << facts.screen_rows
                      << " sd=" << (facts.has_sd ? "yes" : "no")
                      << " \"" << facts.description << "\"\n";
        }
        return 0;
    }
    if (rom_path.empty()) return fail("No ROM file specified"), usage_error(argv[0]);
    // Resolve the source before invoking any Game Boy parser or emitter.
    // Unknown extensions and directory batches keep the historical GB default.
    const auto system_id = system_name == "auto"
        ? m0boy::detect_system(rom_path).value_or(m0boy::SystemId::gameboy)
        : *m0boy::parse_system(system_name);
    if (target.empty()) target = system_id == m0boy::SystemId::gameboy ? "pc" : "desktop";
    if (!m0boy::parse_target(target)) {
        std::cerr << "Error: unknown --target '" << target << "' (expected";
        for (const auto& facts : m0boy::targets()) std::cerr << " " << facts.name;
        std::cerr << ")\n";
        return 1;
    }
    const auto& source = m0boy::system_descriptor(system_id);
    if (requested_cpu && *requested_cpu != source.cpu) {
        std::cerr << "Error: source system " << source.name << " requires CPU "
                  << m0boy::cpu_descriptor(source.cpu).name << "\n";
        return 1;
    }
    if (info_only) {
        if (disasm_only) {
            std::cerr << "Error: --info cannot be combined with --disasm\n";
            return 1;
        }
        std::string error;
        const auto cartridge = source.inspect(rom_path, error);
        if (!cartridge) {
            return fail(error);
        }
        std::cout << "system=" << source.name
                  << "\ncpu=" << m0boy::cpu_descriptor(source.cpu).name
                  << "\ntitle=" << cartridge->title
                  << "\nrom_bytes=" << cartridge->rom_bytes
                  << "\nwork_ram_bytes=" << source.work_ram_bytes
                  << "\ncartridge_ram_bytes=" << cartridge->cartridge_ram_bytes
                  << "\nmapper=" << cartridge->mapper;
        if (source.id == m0boy::SystemId::ngp || source.id == m0boy::SystemId::wonderswan)
            std::cout << "\ncolour=" << (cartridge->colour ? "yes" : "no");
        std::cout << "\n";
        return 0;
    }
    if (source.id == m0boy::SystemId::neogeo) {
        if (disasm_only || coverage_paths.empty()) {
            std::cerr << "Error: a Neo Geo project takes deepeel .cov files through --coverage\n";
            return 1;
        }
        if (!source.supports(*m0boy::parse_target(target))) {
            std::cerr << "Error: Neo Geo supports --target pc and desktop\n";
            return 1;
        }
        const fs::path output = output_dir.empty()
            ? fs::path("output") / (fs::path(rom_path).stem().string() + "_neogeo") : fs::path(output_dir);
        // --bios, else a neogeo.zip next to the cartridge, else none (BIOS HLE)
        fs::path neogeo_bios = g_vectrex_bios;
        if (neogeo_bios.empty()) {
            const fs::path beside = fs::path(rom_path).parent_path() / "neogeo.zip";
            std::error_code same;  // a cartridge that is itself named neogeo.zip is not a BIOS
            if (fs::exists(beside) && !fs::equivalent(beside, rom_path, same)) neogeo_bios = beside;
        }
        std::string error;
        if (!m0boy::neogeo::generate(resolve_meta_dir(argv[0], meta_dir).parent_path(), rom_path,
                                     coverage_paths, output, error, neogeo_port, neogeo_bios)) {
            return fail(error);
        }
        std::cout << "Neo Geo project: " << output << "\n";
        g_project_dir = output;
        return 0;
    }
    if (source.id == m0boy::SystemId::saturn) {
        if (disasm_only) {
            std::cerr << "Error: Saturn project generation accepts SH-2 profiles through --coverage\n";
            return 1;
        }
        if (!source.supports(*m0boy::parse_target(target))) {
            std::cerr << "Error: Saturn supports --target pc and desktop\n";
            return 1;
        }
        std::string error;
        if (!source.inspect(rom_path, error)) {
            return fail(error);
        }
        const fs::path output = output_dir.empty()
            ? fs::path("output") / (fs::path(rom_path).stem().string() + "_saturn") : fs::path(output_dir);
        const fs::path project = resolve_meta_dir(argv[0], meta_dir).parent_path() / "saturn";
        std::bitset<65536> native_ops;
        std::vector<saturn_code::Row> code_rows;
        saturn_port::Profile port_profile;   // the same rows, for the port build
        saturn_port::Stats port_stats;
        std::vector<std::string> port_sources;
        for (const auto& profile : coverage_paths) {
            std::ifstream input(profile);
            if (!input) {
                std::cerr << "Error: cannot read Saturn coverage " << profile << "\n";
                return 1;
            }
            std::string line;
            std::getline(input, line);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (saturn_code::is_profile_header(line)) {
                std::ifstream scan(profile);
                std::string row_line;
                while (std::getline(scan, row_line)) {
                    m0boy::deepeel::CovLine l;
                    if (!m0boy::deepeel::parse_cov_line(row_line, l) || !(l.flags & saturn_code::kSaturnOpcode)) continue;
                    const unsigned op = l.at();
                    if (op < 65536u && saturn_decode((uint16_t)op).kind == SATURN_SEQ) native_ops.set(op);
                }
            }
            input.clear();
            input.seekg(0);
            std::string error;
            saturn_port::read(input, port_profile, error);
            if (!error.empty()) {
                std::cerr << "Error: " << profile << ": " << error << "\n";
                return 1;
            }
            if (line == saturn_port::edits_header) continue;
            if (!saturn_code::is_profile_header(line)) {
                std::cerr << "Error: invalid Saturn coverage header in " << profile << "\n";
                return 1;
            }
        }
        code_rows = port_profile.rows;
        for (const auto& row : code_rows) {
            const auto op = (uint16_t)(row.code[0] << 8 | row.code[1]);
            if (saturn_decode(op).kind == SATURN_SEQ) native_ops.set(op);
        }
        try {
            fs::create_directories(output);
            fs::copy_file(project / "CMakeLists.txt", output / "CMakeLists.txt", fs::copy_options::overwrite_existing);
            for (const char* folder : {"runtime", "video", "video/shaders", "host", "tools"}) {
                fs::create_directories(output / folder);
                for (const auto& entry : fs::directory_iterator(project / folder)) {
                    const auto extension = entry.path().extension();
                    if (entry.is_regular_file() && (extension == ".c" || extension == ".h" || extension == ".comp" || extension == ".vert" || extension == ".frag" || extension == ".glsl" || extension == ".cmake" || extension == ".txt"))
                        fs::copy_file(entry.path(), output / folder / entry.path().filename(), fs::copy_options::overwrite_existing);
                }
            }
            for (const char *name : {"consoles/pc/pc_frontend.c", "consoles/pc/pc_frontend.h", "common/host/m0_native_code.h", "common/runtime/m0_partial_cov.h", "common/runtime/m0_train.h", "common/runtime/m0_desync.h"})
                fs::copy_file(project.parent_path() / name, output / "host" / fs::path(name).filename(),
                              fs::copy_options::overwrite_existing);
            for (const char *name : {"common/video/m0_vk_swapchain.c", "common/video/m0_vk_swapchain.h"})   // shared with other consoles
                fs::copy_file(project.parent_path() / name, output / "video" / fs::path(name).filename(),
                              fs::copy_options::overwrite_existing);
            {   // CHD discs: the runtime CMake builds the vendored libchdr from <dependencies>/saturn/runtime/libchdr
                const auto chd_src = project / "runtime/libchdr", chd_dst = output / "dependencies/saturn/runtime/libchdr";
                fs::remove_all(chd_dst);
                fs::create_directories(chd_dst.parent_path());
                fs::copy(chd_src, chd_dst, fs::copy_options::recursive | fs::copy_options::overwrite_existing);
            }
            for (const char* old : {"runtime/md_full.h", "runtime/md_full_cpu.c", "runtime/md_full_audio.c", "runtime/md_full_bus.c",
                    "runtime/md_full_video.c", "dependencies/megadrive", "dependencies/sg1000"})
                fs::remove_all(output / old);   // an older project's Mega Drive core
            for (const char* file : {"m68k/runtime/m68k_cpu.h", "m68k/runtime/m68k_time.h", "m68k/runtime/m68k_trace.h", "m68k/runtime/m68k_ops.h",
                    "m68k/runtime/m68k_wait.h", "m68k/runtime/m68k_interp.h", "m68k/runtime/m68k_native.h"}) {
                const auto dest = output / "dependencies" / file;
                fs::create_directories(dest.parent_path());
                fs::copy_file(project.parent_path() / file, dest, fs::copy_options::overwrite_existing);
            }
            const auto pc_config = output / "saturn_pc.cmake";
            if (*m0boy::parse_target(target) == m0boy::TargetId::pc) {
                std::ofstream config(pc_config);
                config << "set(SATURN_PC ON)\n";
                // what the `delivery` target packs (tools/delivery.cmake); [=[ ]=]: a path holds any character
                std::ofstream(output / "saturn_disc.cmake")   // apart: the path of this machine stays out of a source archive (build.cpp)
                       << "set(SATURN_DISC [=[" << fs::absolute(rom_path).string() << "]=] CACHE FILEPATH \"Disc of the delivery\")\n";
                config.close();
                if (!config) {
                    std::cerr << "Error: writing Saturn PC configuration " << pc_config << "\n";
                    return 1;
                }
            } else {
                fs::remove(pc_config);
            }
            const auto code_file = output / "runtime/saturn_code.inc";
            if (code_rows.empty()) fs::remove(code_file);
            else {
                std::ofstream out(code_file);
                saturn_code::emit(out, code_rows);
                out.close();
                if (!out) throw std::runtime_error("Cannot write Saturn recompiled code");
            }
            // The port build: the game's functions as C, one per region, from deepeel's coverage only: what sessions saw
            // and the static analysis of the disc (`deepeel saturn static`).  m0recomp runs no search of its own.
            const auto port_dir = output / "port";
            fs::remove_all(port_dir);
            if (!port_profile.rows.empty() || !port_profile.sound.empty() || !port_profile.dsp.empty() || !port_profile.edits.empty() ||
                !port_profile.disc.empty() || !port_profile.drivers.empty()) {
                std::vector<saturn_sound::Program> sound = saturn_sound::programs_of(port_profile);
                saturn_port::add_written(port_profile);
                fs::create_directories(port_dir);
                std::vector<std::unique_ptr<std::ofstream>> files;
                port_stats = saturn_port::emit(port_profile, [&](const std::string& name) -> std::ostream& {
                    if (name.ends_with(".c")) port_sources.push_back("port/" + name);   // port_waits.txt is a report
                    files.push_back(std::make_unique<std::ofstream>(port_dir / name));
                    return *files.back();
                });
                saturn_sound::add_rows(sound, port_profile.sound);
                // both tables are linked by the port, empty while nothing was recorded (an early scout)
                files.push_back(std::make_unique<std::ofstream>(port_dir / "port_sound.c"));
                saturn_sound::emit(*files.back(), sound);
                port_sources.push_back("port/port_sound.c");
                files.push_back(std::make_unique<std::ofstream>(port_dir / "port_dsp.c"));
                saturn_dsp::emit(*files.back(), port_profile.dsp);
                port_sources.push_back("port/port_dsp.c");
                for (auto& file : files) {
                    file->close();
                    if (!*file) throw std::runtime_error("Cannot write the Saturn port code");
                }
            }
            const auto header = output / "runtime/saturn_native_ops.inc";
            if (native_ops.any()) {
                std::ofstream out(header);
                for (unsigned op = 0; op < native_ops.size(); ++op)
                    if (native_ops.test(op)) out << "SATURN_NATIVE_OP(0x" << std::hex << op << ")\n";
                out.close();
                if (!out) {
                    std::cerr << "Error: writing Saturn native code " << header << "\n";
                    return 1;
                }
            } else {
                fs::remove(header);
            }
            {
                // the compiler-only build: the host and its runtime (the Vulkan renderer stays with CMake)
                using m0boy::project::PcProgram;
                PcProgram host; host.exe = "saturn_host"; host.includes = {"runtime", "dependencies/m68k/runtime"};
                host.sdl2 = !scout_build;
                host.flags = {"-fno-semantic-interposition", "-fno-plt"};
                host.sources = {"host/saturn_host.c", "host/saturn_window.c", "host/pc_frontend.c", "runtime/saturn_bus.c", "runtime/saturn_scout.c", "runtime/sh2.c", "runtime/saturn_image.c", "runtime/saturn_pack.c", "runtime/saturn_files.c", "runtime/saturn_uses.c",
                                "runtime/saturn_replay.c", "runtime/saturn_devices.c", "runtime/saturn_scudsp.c", "runtime/saturn_cd.c", "runtime/saturn_vdp.c", "runtime/saturn_m68k.c",
                                "runtime/saturn_hle_core.c", "runtime/saturn_hle_profile.c", "runtime/saturn_hle_mem.c",
                                "runtime/saturn_hle_rom.c", "runtime/saturn_hle_sys.c", "runtime/saturn_hle_bup.c",
                                "runtime/saturn_hle_cd.c", "runtime/saturn_hle_boot.c", "runtime/saturn_hle_devices.c",
                                "runtime/saturn_hle_smpc.c", "runtime/saturn_hle_sound.c",
                                "runtime/saturn_scsp_dsp.c", "runtime/saturn_scsp_sound.c",
                                "runtime/saturn_nvram.c", "runtime/saturn_chd.c"};
                if (scout_build) {   // the explorer's binary (host/saturn_scout_host.c)
                    host.exe = "saturn_scout";
                    host.includes.push_back("host");
                    host.sources.erase(host.sources.begin(), host.sources.begin() + 3);
                    host.sources.insert(host.sources.begin(), "host/saturn_scout_host.c");
                    host.defines = {"SATURN_PORT_SCOUT=1"};
                } else host.defines = {"SATURN_HOST_SDL=1"};
                host.defines.push_back("_GNU_SOURCE=1");   // the direct build compiles as strict C11: fseeko, open_memstream
                if (!scout_build && *m0boy::parse_target(target) == m0boy::TargetId::pc) host.defines.push_back("SATURN_HOST_PLAYER=1");
                if (native_ops.any()) host.defines.push_back("SATURN_NATIVE_HEADER=\"saturn_native_ops.inc\"");
                const bool port = !port_sources.empty() && (scout_build || !std::getenv("SATURN_FAITHFUL"));   // else the cycle model
                if (port) {
                    host.defines.push_back("SATURN_PORT=1");
                    if (std::getenv("SATURN_NATIVE_SYNC")) host.defines.push_back("SATURN_NATIVE_SYNC=1");   // saturn_port.h
                    host.sources.insert(host.sources.end(), port_sources.begin(), port_sources.end());
                } else if (!code_rows.empty()) host.defines.push_back("SATURN_CODE_HEADER=\"saturn_code.inc\"");
                m0boy::project::write_manifest(output, {host});
                std::ofstream manifest(output / "m0boy.build", std::ios::app);
                // the recompiled runs beyond what one translation unit holds: sh2.c again per part (saturn_code.h)
                if (const size_t parts = port ? 0 : saturn_code::parts(code_rows); parts > 1) {
                    manifest << "ldflags -Wl,--allow-multiple-definition\n";
                    for (size_t part = 1; part <= parts; part++) manifest << "opt -DSATURN_CODE_PART=" << part << "\nsrc runtime/sh2.c\nopt\n";
                }
                // CHD discs: the vendored libchdr with its three decompressors (zstd's reads the compressed packs too)
                {
                    const std::string chd = "dependencies/saturn/runtime/libchdr", lzma = chd + "/deps/lzma-26.02",
                                      miniz = chd + "/deps/miniz-3.1.2", zstd = chd + "/deps/zstd-1.5.7";
                    manifest << "inc " << chd << "/include " << lzma << "/include " << miniz << " " << zstd << "\n"
                             << "opt -DWANT_RAW_DATA_SECTOR=1 -DWANT_SUBCODE=1 -DVERIFY_BLOCK_CRC=1 -DLOWRAM_TARGET=0 -DMINIZ_NO_ARCHIVE_APIS"
                                " -DMINIZ_NO_DEFLATE_APIS -DMINIZ_NO_STDIO -DMINIZ_NO_TIME\n"
                             << "glob " << chd << "/src/*.c\nsrc " << lzma << "/src/LzmaDec.c " << miniz << "/miniz.c " << zstd
                             << "/zstddeclib.c\nopt\nlib pthread\n";
                }
                if (!scout_build) {
                manifest << "needs header:opus/opus.h\ndef SATURN_OPUS=1\nlib opus\nend\n";   // the audio tracks of a pack
                // the Vulkan renderer, when the Vulkan headers and glslangValidator are there (else the software one)
                manifest << "needs vulkan glslang\ninc video\n";
                std::ifstream shaders(project / "video/shaders.txt");
                for (std::string line; std::getline(shaders, line);) {
                    std::istringstream in(line);
                    std::string name, file, options;
                    in >> name >> file;
                    std::getline(in, options);
                    manifest << "spirv video/shaders/" << file << " saturn_" << name << "_spirv saturn_" << name << "_spirv.h" << options << "\n";
                }
                manifest << "def SATURN_HOST_VULKAN=1 SATURN_VULKAN_PRESENT\nlib vulkan\nsrc video/saturn_vulkan.c video/saturn_present.c video/m0_vk_swapchain.c\nend\n";
                }
            }
        } catch (const fs::filesystem_error& e) {
            std::cerr << "Error: " << e.what() << "\n";
            return 1;
        }
        const saturn_code::Stats code_stats = saturn_code::stats(code_rows);
        std::cout << "Saturn project: " << output << " (" << native_ops.count() << " native SH-2 words, "
                  << code_stats.runs << " recompiled runs, " << code_stats.instructions << " instructions)\n";
        if (port_stats.regions)
            std::cout << "Port code: " << port_stats.regions << " regions, " << port_stats.instructions << " instructions, "
                      << port_stats.explored << " of them only found in the files of the disc\n"
                      << "Wait loops: " << port_stats.waits.blocks + port_stats.waits.loops << " recognised, " << port_stats.waits.delays << " delay loops, " << port_stats.waits.unknown
                      << " loops that may wait left (port/port_waits.txt)\n";
        return 0;
    }
    if (source.id == m0boy::SystemId::gba) {
        if (disasm_only) {
            std::cerr << "Error: a GBA project takes its code maps through --coverage\n";
            return 1;
        }
        if (!source.supports(*m0boy::parse_target(target))) {
            std::cerr << "Error: GBA supports --target pc and desktop\n";
            return 1;
        }
        std::string error;
        const fs::path output = output_dir.empty()
            ? fs::path("output") / (fs::path(rom_path).stem().string() + "_gba_" + target) : fs::path(output_dir);
        const std::vector<fs::path> maps(coverage_paths.begin(), coverage_paths.end());
        if (!source.inspect(rom_path, error) ||
            !m0boy::gba::generate(resolve_meta_dir(argv[0], meta_dir).parent_path(), rom_path, maps, output,
                                  target == "pc", error, gba_port)) {
            return fail(error);
        }
        std::cout << "GBA " << (maps.empty() ? "interpreted" : gba_port ? "port" : "native") << " project: " << output << "\n";
        g_project_dir = output;
        return 0;
    }
    if (source.id == m0boy::SystemId::gp32) {
        if (disasm_only) {
            std::cerr << "Error: GP32 supports emulation only\n";
            return 1;
        }
        if (!source.supports(*m0boy::parse_target(target))) {
            std::cerr << "Error: GP32 supports desktop and pc targets\n";
            return 1;
        }
        std::string error;
        if (!source.inspect(rom_path, error)) {
            return fail(error);
        }
        const fs::path output = output_dir.empty()
            ? fs::path("output") / (fs::path(rom_path).stem().string() + "_gp32_" + target) : fs::path(output_dir);
        const fs::path project = resolve_meta_dir(argv[0], meta_dir).parent_path() / "gp32";
        if (!coverage_paths.empty()) {
            if (coverage_paths.size() != 1) {
                std::cerr << "Error: a GP32 native project takes one deepeel code map\n";
                return 1;
            }
            if (!write_gp32_native_project(project, rom_path, coverage_paths.front(), output,
                                           target == "pc", error, gp32_port)) {
                return fail(error);
            }
            std::cout << "GP32 " << (gp32_port ? "port" : "native") << " project: " << output << "\n";
            return 0;
        }
        try {
            fs::create_directories(output / "smartmedia/GAME");
            fs::create_directories(output / "smartmedia/GPMM");
            // The option is declared by the template after cmake_minimum_required.
            std::ofstream defaults(output / "gp32_defaults.cmake");
            defaults << "set(M0_GP32_WINDOW_DEFAULT " << (target == "pc" ? "ON" : "OFF") << ")\n";
            defaults.close();
            if (!defaults)
                throw std::runtime_error("Cannot write GP32 project defaults");
            copy_gp32_runtime(project, output);
            for (const char* file : {"CMakeLists.txt", "make_card.py"})
                fs::copy_file(project / file, output / file, fs::copy_options::overwrite_existing);
            fs::copy_file(rom_path, output / "game.fxe", fs::copy_options::overwrite_existing);
        } catch (const std::runtime_error& e) {
            std::cerr << "Error: " << e.what() << "\n";
            return 1;
        }
        std::cout << "GP32 interpreter project: " << output << "\n";
        return 0;
    }
    if (source.cpu == m0boy::CpuId::m0plus) {
        std::string error;
        if (!source.inspect(rom_path, error)) {
            return fail(error);
        }
        if (disasm_only) {
            if (specific_bank > 0) {
                std::cerr << "Error: M0+ firmware images have no banks\n";
                return 1;
            }
            std::ifstream file(rom_path, std::ios::binary);
            const std::vector<uint8_t> bytes(std::istreambuf_iterator<char>{file}, {});
            const uint32_t base = source.id == m0boy::SystemId::meta ? 0x4000u : 0u;
            const uint32_t reset = uint32_t(bytes[4]) | (uint32_t(bytes[5]) << 8) |
                                   (uint32_t(bytes[6]) << 16) | (uint32_t(bytes[7]) << 24);
            size_t offset = (reset & ~1u) - base, count = 0;
            while (offset < bytes.size() && (!limit_instructions || count < limit_instructions)) {
                try {
                    const auto instruction = m0boy::cpu::m0plus::decode(
                        std::span<const uint8_t>(bytes).subspan(offset), base + uint32_t(offset));
                    std::cout << std::hex << std::uppercase << std::setw(8) << std::setfill('0')
                              << base + offset << "  " << instruction.mnemonic << std::dec << "\n";
                    offset += instruction.length;
                    ++count;
                } catch (const std::runtime_error& e) {
                    std::cerr << "Error: " << e.what() << " at file offset " << offset << "\n";
                    return 1;
                }
            }
            return 0;
        }
        const bool aka = target == "aka" && source.id == m0boy::SystemId::meta;
        if (target != "pc" && !aka) return refuse_target(source, *m0boy::parse_target(target), target);
        const fs::path output = output_dir.empty()
            ? fs::path(fs::path(rom_path).stem().string() + "_" + std::string(source.name) + "_" + target)
            : fs::path(output_dir);
        const fs::path runtime = resolve_meta_dir(argv[0], meta_dir).parent_path() / "m0plus/runtime";
        if (!m0boy::m0plus::generate(rom_path, source.id, output, error, runtime, coverage_paths, aka)) {
            return fail(error);
        }
        std::cout << (aka ? "AKA" : "PC") << " firmware project written to " << output.string() << "\n";
        return 0;
    }
    if (disasm_only && source.id == m0boy::SystemId::sg1000) {
        if (specific_bank > 0) {
            std::cerr << "Error: SG-1000 unbanked cartridges only have bank 0\n";
            return 1;
        }
        std::string error;
        auto cartridge = m0boy::sg1000::Cartridge::load(rom_path, error);
        if (!cartridge) {
            return fail(error);
        }
        m0boy::cpu::z80::Decoder decoder(*cartridge);
        size_t offset = 0, count = 0;
        while (offset < cartridge->bytes().size() &&
               (!limit_instructions || count < limit_instructions)) {
            const auto instruction = decoder.decode(static_cast<uint16_t>(offset));
            if (instruction.length > cartridge->bytes().size() - offset) {
                std::cerr << "Error: truncated Z80 instruction at file offset " << offset << "\n";
                return 1;
            }
            std::cout << std::hex << std::uppercase << std::setw(4) << std::setfill('0')
                      << offset << "  " << instruction.mnemonic << std::dec << "\n";
            offset += instruction.length;
            ++count;
        }
        return 0;
    }
    if (disasm_only && source.id == m0boy::SystemId::nes) {
        /* the iNES header and the trainer are not code: the PRG banks
         * follow, mapped from $8000 (the vectors close the last one) */
        std::ifstream file(rom_path, std::ios::binary);
        uint8_t header[16];
        if (!file.read(reinterpret_cast<char*>(header), 16)) {
            std::cerr << "Error: truncated iNES header: " << rom_path << "\n";
            return 1;
        }
        file.seekg((header[6] & 0x04) ? 512 : 0, std::ios::cur);
        std::vector<uint8_t> prg(size_t(header[4]) * 16384);
        if (prg.empty() || !file.read(reinterpret_cast<char*>(prg.data()), std::streamsize(prg.size()))) {
            std::cerr << "Error: truncated PRG banks: " << rom_path << "\n";
            return 1;
        }
        class PrgReader : public m0boy::ByteReader {
        public:
            const std::vector<uint8_t>* bytes;
            uint8_t read_banked(m0boy::BankId, uint16_t address) const override {
                const size_t at = address - 0x8000u;
                return at < bytes->size() ? (*bytes)[at] : uint8_t(0xFF);
            }
        } reader;
        reader.bytes = &prg;
        m0boy::cpu::m6502::Decoder decoder(reader);
        size_t offset = 0, count = 0;
        while (offset < prg.size() && (!limit_instructions || count < limit_instructions)) {
            const auto instruction = decoder.decode(uint16_t(0x8000u + offset));
            std::cout << std::hex << std::uppercase << std::setw(4) << std::setfill('0')
                      << (0x8000u + offset) << "  " << instruction.mnemonic;
            if (instruction.target) std::cout << " $" << std::setw(4) << *instruction.target;
            std::cout << std::dec << "\n";
            offset += instruction.length;
            ++count;
        }
        return 0;
    }
    if (disasm_only && source.id == m0boy::SystemId::pce) {
        /* a raw HuCard image seen linearly: the socle's view of the first
         * bank, the vectors at the end of the address space come later */
        std::ifstream file(rom_path, std::ios::binary);
        std::vector<uint8_t> rom(std::min<size_t>(size_t(0x10000),
            std::filesystem::file_size(rom_path) - (std::filesystem::file_size(rom_path) % 0x20000 == 128 ? 128 : 0)));
        if (rom.empty() || !file.read(reinterpret_cast<char*>(rom.data()), std::streamsize(rom.size()))) {
            std::cerr << "Error: cannot read " << rom_path << "\n";
            return 1;
        }
        class RawReader : public m0boy::ByteReader {
        public:
            const std::vector<uint8_t>* bytes;
            uint8_t read_banked(m0boy::BankId, uint16_t address) const override {
                return address < bytes->size() ? (*bytes)[address] : uint8_t(0xFF);
            }
        } reader;
        reader.bytes = &rom;
        m0boy::cpu::huc6280::Decoder decoder(reader);
        size_t offset = 0, count = 0;
        while (offset < rom.size() && (!limit_instructions || count < limit_instructions)) {
            const auto instruction = decoder.decode(uint16_t(offset));
            std::cout << std::hex << std::uppercase << std::setw(4) << std::setfill('0')
                      << offset << "  " << instruction.mnemonic;
            if (instruction.target) std::cout << " $" << std::setw(4) << *instruction.target;
            std::cout << std::dec << "\n";
            offset += instruction.length;
            ++count;
        }
        return 0;
    }
    /* --sd-name: an 8.3 base, upper case (the FAT keeps short names so). */
    if (!g_sd_name.empty()) {
        for (char& c : g_sd_name) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        bool ok = g_sd_name.size() <= 8;
        for (char c : g_sd_name) ok = ok && (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-');
        if (!ok) {
            std::cerr << "Error: --sd-name must be 1 to 8 letters, digits, '_' or '-'\n";
            return 1;
        }
    }
    if (source.id == m0boy::SystemId::megadrive) {
        if (!source.supports(*m0boy::parse_target(target)))
            return refuse_target(source, *m0boy::parse_target(target), target);
        if (disasm_only || meta_thumb || g_meta_pack || g_meta_stream != -1 ||
            !g_rom_profiles.empty() || g_meta_resident || specific_bank > 0) {
            std::cerr << "Error: unsupported Mega Drive profile option; use --target, --coverage (PC) and --meta-compiler\n";
            return 1;
        }
        m0boy::megadrive::GenerateOptions options;
        options.target = *m0boy::parse_target(target);
        options.name = output_prefix.empty() ? sanitize_prefix(fs::path(rom_path).stem().string()) : output_prefix;
        if (options.name.empty() || sanitize_prefix(options.name) != options.name) {
            std::cerr << "Error: invalid Mega Drive output prefix\n";
            return 1;
        }
        options.output = output_dir.empty() ? fs::path(options.name + "_megadrive_" + target) : fs::path(output_dir);
        options.targets_dir = resolve_meta_dir(argv[0], meta_dir).parent_path();
        options.compiler = meta_compiler;
        options.coverage = coverage_paths;
        options.rom_external = megadrive_rom_external;
        options.port = md_port;
        std::string error;
        if (!m0boy::megadrive::generate(rom_path, options, error)) {
            return fail(error);
        }
        const bool native = [&] {
            std::ifstream status(options.output / "native-status.txt");
            std::string line;
            return bool(std::getline(status, line)) && (line == "native" || line == "native-c");
        }();
        std::cout << "Generated Mega Drive project for " << target << ": " << options.output
                  << "\n  mode:               "
                  << (target == "pc" ? "covered 68000 opcodes emitted as C, in-tree fallback" :
                      native ? "instruction-precise native profile" : "unsupported")
                  << (native && meta_precise ? " (--meta-precise)" : "")
                  << (md_port ? "\n  mode:               true port (direct calls, constant registers, waits to events)" : "") << "\n";
        return 0;
    }
    if (source.id == m0boy::SystemId::pico8) {
        if (disasm_only || meta_thumb || g_meta_pack || !coverage_paths.empty() || specific_bank > 0) {
            std::cerr << "Error: unsupported PICO-8 option; use --target, --p8n, --meta-precise and --meta-compiler\n";
            return 1;
        }
        if (!source.supports(*m0boy::parse_target(target))) {
            return refuse_target(source, *m0boy::parse_target(target), target);
        }
        m0boy::pico8::GenerateOptions options;
        options.target = *m0boy::parse_target(target);
        options.name = output_prefix.empty() ? sanitize_prefix(fs::path(rom_path).stem().stem().string()) : output_prefix;
        if (options.name.empty() || sanitize_prefix(options.name) != options.name) {
            std::cerr << "Error: invalid PICO-8 output prefix\n";
            return 1;
        }
        options.output = output_dir.empty() ? fs::path(options.name + "_pico8_" + target) : fs::path(output_dir);
        options.meta_templates = resolve_meta_dir(argv[0], meta_dir);
        options.compiler = meta_compiler;
        options.precise = meta_precise;
        options.own_chain = pico8_own;
        options.sd_name = g_sd_name;
        std::string error;
        if (!m0boy::pico8::generate(rom_path, options, error)) {
            return fail(error);
        }
        std::cout << "Generated PICO-8 project for " << target << ": " << options.output << "\n";
        return 0;
    }
    if (source.id == m0boy::SystemId::sg1000 || source.id == m0boy::SystemId::gamegear ||
        source.id == m0boy::SystemId::mastersystem || source.id == m0boy::SystemId::msx) {
        const bool msx = source.id == m0boy::SystemId::msx;
        const bool mastersystem = source.id == m0boy::SystemId::mastersystem;
        const bool gamegear = source.id == m0boy::SystemId::gamegear || mastersystem;
        const char* system_label = msx ? "MSX" : mastersystem ? "Master System" : gamegear ? "Game Gear" : "SG-1000";
        if (!source.supports(*m0boy::parse_target(target))) {
            return refuse_target(source, *m0boy::parse_target(target), target);
        }
        if (meta_thumb || g_meta_pack ||
            g_meta_stream != -1 || !g_rom_profiles.empty() || g_meta_resident ||
            nes_frame_hz ||
            specific_bank > 0) {
            std::cerr << "Error: unsupported " << system_label << " option; use --coverage, --target, --meta-precise, --meta-compiler, --meta-code-budget and --meta-bytes-per-instruction\n";
            return 1;
        }
        m0boy::sg1000::GenerateOptions options;
        options.gamegear = gamegear;
        options.mastersystem = mastersystem;
        options.msx = msx;
        options.msx_pack = msx_pack && msx;
        if (!msx_mapper_name.empty()) {
            int found = -1;
            for (int m = 0; m < 5; m++) if (msx_mapper_name == m0_msx_mapper_name(static_cast<unsigned>(m))) found = m;
            if (found < 0 || !msx) {
                std::cerr << "Error: --msx-mapper takes plain, ascii8, ascii16, konami or konami-scc, with a MSX cartridge\n";
                return 1;
            }
            options.msx_mapper = found;
        }
        options.target = *m0boy::parse_target(target);
        options.name = output_prefix.empty() ? sanitize_prefix(fs::path(rom_path).stem().string()) : output_prefix;
        if (options.name.empty() || sanitize_prefix(options.name) != options.name) {
            std::cerr << "Error: invalid " << system_label << " output prefix\n";
            return 1;
        }
        options.sd_name = g_sd_name;
        options.output = output_dir.empty() ? fs::path(options.name + (msx ? "_msx_" : mastersystem ? "_sms_" : gamegear ? "_gg_" : "_sg1000_") + target) : fs::path(output_dir);
        options.meta_templates = resolve_meta_dir(argv[0], meta_dir);
        options.coverage = coverage_paths;
        options.code_budget_bytes = g_meta_code_budget;
        if (meta_bpi_set) options.bytes_per_instruction = meta_bpi;
        options.fill_bytes = meta_fill;
        options.rom_plan = rom_plan;
        options.precise = !sg_port; /* faithful by default, the port is the fast mode */
        options.port = sg_port;
        if (g_meta_sync_cycles >= 0) options.sync_cycles = static_cast<unsigned>(g_meta_sync_cycles);
        options.compiler = meta_compiler;
        std::string error;
        m0boy::sg1000::GenerateStats stats;
        if (!m0boy::sg1000::generate(rom_path, options, stats, error)) {
            return fail(error);
        }
        std::cout << "Generated " << system_label << " project for " << target << ": " << options.output << "\n"
                  << "  instructions:       " << stats.compiled << " compiled (" << stats.covered << " from the coverage, "
                  << stats.speculative << " reached from it)\n"
                  << "  regions:            " << stats.regions << ", " << stats.entries << " entries\n"
                  << "  z80 RAM:            " << stats.z80_ram_compiled << " compiled in " << stats.z80_ram_regions
                  << " regions; patched " << stats.z80_ram_patched << ", omitted variants "
                  << stats.z80_ram_variant_omissions << ", omitted pages " << stats.z80_ram_page_omissions << "\n"
                  << (stats.ramps ? "  padding ramps:      " + std::to_string(stats.ramps) + " played instruction(s) of 00/FF runs left to the interpreter\n" : std::string())
                  << (stats.cart_ram ? (gamegear ? (target == "desktop" ? "  cartridge RAM:      32 KiB, 16 KiB window at 8000-BFFF\n"
                                                                            : target == "espboy" ? "  cartridge RAM:      8 KiB in RAM, saved in flash\n"
                                                                            : "  cartridge RAM:      32 KiB in the save file on the SD card\n")
                                                 : "  cartridge RAM:      8 KiB at 8000-BFFF\n") : "")
                  << (stats.streamed_pages && !stats.packed ? "  ROM streaming:      " + std::to_string(stats.streamed_pages) + (target == "espboy" ? " pages of 16 KiB read from the flash (rom.bin)" : " pages of 16 KiB read from the SD card")
                                                 + (stats.pool_sectors ? ", " + std::to_string(stats.pool_sectors) + " hot sectors of them kept in flash" : std::string()) + "\n" : std::string())
                  << (stats.pool_sectors ? "  ROM flash pool:     " + std::to_string(stats.pool_sectors) + " sectors, " +
                       std::to_string(stats.packed_sectors) + " LZSS, " + std::to_string(stats.pool_bytes) + " bytes" +
                       (stats.packed ? " (whole ROM in flash)\n" : " (SD fallback raw)\n") : std::string())
                  << (stats.pool_sectors && !rom_plan.empty() ? "  ROM plan:           " + rom_plan.string() + " (simulated card cache)\n" : std::string())
                  << (options.precise ? "  mode:               precise (sync per instruction)\n" : "")
                  << (options.port ? "  mode:               true port (direct calls, constant registers, waits to events)\n"
                                   "  waits skipped:      " + std::to_string(stats.waits) + "\n" : "");
        return 0;
    }
    /* PC Engine follows the NES interpreter pipeline's plan; its console
     * targets come once the picture's budget says where (see system.cpp). */
    if (source.id == m0boy::SystemId::nes) {
        if (!source.supports(*m0boy::parse_target(target))) {
            return refuse_target(source, *m0boy::parse_target(target), target);
        }
        m0boy::nes::GenerateOptions options;
        options.target = *m0boy::parse_target(target);
        options.name = output_prefix.empty() ? sanitize_prefix(fs::path(rom_path).stem().string()) : output_prefix;
        if (options.name.empty() || sanitize_prefix(options.name) != options.name) {
            std::cerr << "Error: invalid NES output prefix\n";
            return 1;
        }
        options.output = output_dir.empty() ? fs::path(options.name + "_nes_" + target) : fs::path(output_dir);
        options.meta_templates = resolve_meta_dir(argv[0], meta_dir);
        options.compiler = meta_compiler;
        options.coverage = coverage_paths;
        options.precise = !nes_port; /* faithful by default, the port is the fast mode */
        options.interpret = nes_interp;
        options.port = nes_port;
        options.scout = scout_build;
        options.code_budget_bytes = g_meta_code_budget;
        if (meta_bpi_set) options.bytes_per_instruction = meta_bpi;
        options.frame_hz = nes_frame_hz;
        std::string error;
        m0boy::nes::GenerateStats stats;
        if (!m0boy::nes::generate(rom_path, options, stats, error)) {
            return fail(error);
        }
        std::cout << "Generated NES project for " << target << ": " << options.output << "\n";
        if (nes_interp)
            std::cout << "  mode:               interpreter only (--nes-interp)\n";
        else
            std::cout << "  instructions:       " << stats.compiled << " compiled (" << stats.covered << " played)\n"
                      << "  regions:            " << stats.regions << ", " << stats.entries << " entries\n"
                      << (options.precise ? "  mode:               precise (budget checked after every instruction)\n" : "")
                      << (options.port ? "  mode:               true port (direct calls, constant registers, waits to events)\n" : "")
                      << (options.port ? "  waits skipped:      " + std::to_string(stats.waits) + "\n" : "");
        return 0;
    }
    if (source.id == m0boy::SystemId::vectrex) {
        if (!source.supports(*m0boy::parse_target(target)))
            return refuse_target(source, *m0boy::parse_target(target), target);
        if (disasm_only || meta_thumb || g_meta_pack || g_meta_stream != -1 ||
            !g_rom_profiles.empty() || g_meta_resident || specific_bank > 0 || nes_frame_hz) {
            std::cerr << "Error: unsupported Vectrex option; use --target, --bios, --full-boot, --coverage, "
                         "--meta-precise, --nes-interp and --meta-compiler\n";
            return 1;
        }
        m0boy::vectrex::GenerateOptions options;
        options.target = *m0boy::parse_target(target);
        options.name = output_prefix.empty() ? sanitize_prefix(fs::path(rom_path).stem().string()) : output_prefix;
        if (options.name.empty() || sanitize_prefix(options.name) != options.name) {
            std::cerr << "Error: invalid Vectrex output prefix\n";
            return 1;
        }
        options.output = output_dir.empty() ? fs::path(options.name + "_vectrex_" + target) : fs::path(output_dir);
        options.targets_dir = resolve_meta_dir(argv[0], meta_dir).parent_path();
        options.compiler = meta_compiler;
        options.bios = g_vectrex_bios;
        options.full_boot = g_vectrex_full_boot;
        options.coverage = coverage_paths;
        options.precise = meta_precise;
        options.interpret = nes_interp;
        options.code_budget_bytes = g_meta_code_budget;
        if (meta_bpi_set) options.bytes_per_instruction = unsigned(meta_bpi);
        std::string error;
        m0boy::vectrex::GenerateStats stats;
        if (!m0boy::vectrex::generate(rom_path, options, stats, error)) {
            return fail(error);
        }
        std::cout << "Generated Vectrex project for " << target << ": " << options.output << "\n";
        if (nes_interp)
            std::cout << "  mode:               interpreter only (--nes-interp)\n";
        else
            std::cout << "  instructions:       " << stats.compiled << " compiled (" << stats.covered << " played)"
                      << (stats.bios_compiled ? ", system ROM included" : ", cartridge only") << "\n"
                      << "  regions:            " << stats.regions << ", " << stats.entries << " entries\n"
                      << (meta_precise ? "  mode:               precise (slice checked after every instruction)\n" : "");
        return 0;
    }
    if (source.id == m0boy::SystemId::pce) {
        if (!source.supports(*m0boy::parse_target(target))) {
            return refuse_target(source, *m0boy::parse_target(target), target);
        }
        if (meta_thumb || g_meta_pack ||
            g_meta_stream != -1 || !g_rom_profiles.empty() || g_meta_resident ||
            specific_bank > 0) {
            std::cerr << "Error: unsupported PC Engine option; use --target, --coverage, --meta-precise, "
                         "--nes-interp, --meta-code-budget and --meta-bytes-per-instruction\n";
            return 1;
        }
        m0boy::pce::GenerateOptions options;
        options.target = *m0boy::parse_target(target);
        options.name = output_prefix.empty() ? sanitize_prefix(fs::path(rom_path).stem().string()) : output_prefix;
        if (options.name.empty() || sanitize_prefix(options.name) != options.name) {
            std::cerr << "Error: invalid PC Engine output prefix\n";
            return 1;
        }
        options.output = output_dir.empty() ? fs::path(options.name + "_pce_" + target) : fs::path(output_dir);
        options.meta_templates = resolve_meta_dir(argv[0], meta_dir);
        options.compiler = meta_compiler;
        options.coverage = coverage_paths;
        options.precise = !pce_port; /* faithful by default, the port is the fast mode */
        options.interpret = nes_interp;
        options.port = pce_port;
        options.code_budget_bytes = g_meta_code_budget;
        if (meta_bpi_set) options.bytes_per_instruction = meta_bpi;
        std::string error;
        m0boy::pce::GenerateStats stats;
        if (!m0boy::pce::generate(rom_path, options, stats, error)) {
            return fail(error);
        }
        std::cout << "Generated PC Engine project for " << target << ": " << options.output << "\n";
        if (nes_interp)
            std::cout << "  mode:               interpreter only (--nes-interp)\n";
        else
            std::cout << "  instructions:       " << stats.compiled << " compiled (" << stats.covered << " played)\n"
                      << "  regions:            " << stats.regions << ", " << stats.entries << " entries\n"
                      << (options.precise ? "  mode:               precise (budget checked after every instruction)\n" : "")
                      << (options.port ? "  mode:               true port (direct calls, constant registers, waits to events)\n"
                                         "  waits skipped:      " + std::to_string(stats.waits) + "\n" : "");
        if (!nes_interp && !stats.compiled)
            std::cerr << "warning: nothing was compiled, the project runs in the interpreter; "
                         "a PC Engine profile needs its MPR contexts (deepeel's .ctx.cov)\n";
        return 0;
    }
    /* Neo Geo Pocket: the interpreter pipeline (the TLCS-900H -> C emitter
     * follows); the desktop harness and the PC's SDL2 window, after the
     * PCE's plan. */
    if (source.id == m0boy::SystemId::ngp) {
        if (!source.supports(*m0boy::parse_target(target))) {
            return refuse_target(source, *m0boy::parse_target(target), target);
        }
        if (meta_thumb || g_meta_pack ||
            g_meta_stream != -1 || !g_rom_profiles.empty() || g_meta_resident ||
            specific_bank > 0 ||
            meta_precise || meta_bpi_set) {
            std::cerr << "Error: unsupported Neo Geo Pocket option; use --target, --coverage, --interp and "
                         "--meta-code-budget\n";
            return 1;
        }
        m0boy::ngp::GenerateOptions options;
        options.target = *m0boy::parse_target(target);
        options.name = output_prefix.empty() ? sanitize_prefix(fs::path(rom_path).stem().string()) : output_prefix;
        if (options.name.empty() || sanitize_prefix(options.name) != options.name) {
            std::cerr << "Error: invalid Neo Geo Pocket output prefix\n";
            return 1;
        }
        options.output = output_dir.empty() ? fs::path(options.name + "_ngp_" + target) : fs::path(output_dir);
        options.meta_templates = resolve_meta_dir(argv[0], meta_dir);
        options.interpret = nes_interp;
        options.port = ngp_port;
        options.code_budget_bytes = g_meta_code_budget;
        options.coverage = coverage_paths;
        std::string error;
        m0boy::ngp::GenerateStats stats;
        if (!m0boy::ngp::generate(rom_path, options, stats, error)) {
            return fail(error);
        }
        std::cout << "Generated Neo Geo Pocket project for " << target << ": " << options.output << "\n"
                  << "  mode:               " << (options.interpret ? "interpreter (--interp)"
                        : stats.entries ? "TLCS-900H regions from the coverage + interpreter for the rest"
                                        : "interpreter (no coverage to translate)") << "\n"
                  << "  instructions:       " << stats.compiled << " translated\n"
                  << "  regions:            " << stats.regions << " (" << stats.entries << " entries)\n"
                  << "  z80:                " << stats.z80_compiled << " translated in " << stats.z80_regions << " regions, omitted variants "
                  << stats.z80_omitted_variants << ", omitted pages " << stats.z80_omitted_pages << "\n"
                  << (options.port ? "  mode:               true port (direct calls, constant ports, waits to events)\n"
                                     "  waits skipped:      " + std::to_string(stats.waits) + "\n" : "");
        return 0;
    }
    if (source.id == m0boy::SystemId::dos) {
        if (!source.supports(*m0boy::parse_target(target))) {
            return refuse_target(source, *m0boy::parse_target(target), target);
        }
        if (meta_thumb || g_meta_pack ||
            g_meta_stream != -1 || !g_rom_profiles.empty() || g_meta_resident ||
            specific_bank > 0 ||
            meta_precise || meta_bpi_set) {
            std::cerr << "Error: unsupported DOS option; use --target, --coverage and --interp\n";
            return 1;
        }
        m0boy::dos::GenerateOptions options;
        options.target = *m0boy::parse_target(target);
        options.name = output_prefix.empty() ? sanitize_prefix(fs::path(rom_path).stem().string()) : output_prefix;
        if (options.name.empty() || sanitize_prefix(options.name) != options.name) {
            std::cerr << "Error: invalid DOS output prefix\n";
            return 1;
        }
        options.output = output_dir.empty() ? fs::path(options.name + "_dos_" + target) : fs::path(output_dir);
        options.meta_templates = resolve_meta_dir(argv[0], meta_dir);
        options.interpret = nes_interp;
        options.coverage = coverage_paths;
        std::string error;
        m0boy::dos::GenerateStats stats;
        if (!m0boy::dos::generate(rom_path, options, stats, error)) {
            return fail(error);
        }
        std::cout << "Generated DOS project for " << target << ": " << options.output << "\n"
                  << "  mode:               " << (options.interpret ? "interpreter (--interp)"
                                             : stats.entries ? "x86 regions + interpreter fallback" : "interpreter (nothing translated)") << "\n"
                  << "  instructions:       " << stats.compiled << " translated (" << stats.covered << " played bytes)\n"
                  << "  regions:            " << stats.regions << ", " << stats.entries << " entries\n";
        return 0;
    }
    if (source.id == m0boy::SystemId::wonderswan) {
        if (!source.supports(*m0boy::parse_target(target))) {
            return refuse_target(source, *m0boy::parse_target(target), target);
        }
        if (meta_thumb || g_meta_pack ||
            g_meta_stream != -1 || !g_rom_profiles.empty() || g_meta_resident ||
            specific_bank > 0 ||
            meta_precise || meta_bpi_set) {
            std::cerr << "Error: unsupported WonderSwan option; use --target, --coverage and --interp\n";
            return 1;
        }
        m0boy::wonderswan::GenerateOptions options;
        options.target = *m0boy::parse_target(target);
        options.name = output_prefix.empty() ? sanitize_prefix(fs::path(rom_path).stem().string()) : output_prefix;
        if (options.name.empty() || sanitize_prefix(options.name) != options.name) {
            std::cerr << "Error: invalid WonderSwan output prefix\n";
            return 1;
        }
        options.output = output_dir.empty() ? fs::path(options.name + "_ws_" + target) : fs::path(output_dir);
        options.meta_templates = resolve_meta_dir(argv[0], meta_dir);
        options.interpret = nes_interp;
        options.port = ws_port;
        options.coverage = coverage_paths;
        std::string error;
        m0boy::wonderswan::GenerateStats stats;
        if (!m0boy::wonderswan::generate(rom_path, options, stats, error)) {
            return fail(error);
        }
        std::cout << "Generated WonderSwan project for " << target << ": " << options.output << "\n"
                  << "  mode:               " << (options.interpret ? "interpreter (--interp)" : options.port ? "V30MZ port regions (time at waits) + interpreter for the rest" : stats.entries ? "V30MZ translated regions + interpreter for the rest" : "interpreter (nothing translated)") << "\n"
                  << "  instructions:       " << stats.compiled << " translated\n"
                  << "  regions:            " << stats.regions << "\n"
                  << "  entries:            " << stats.entries << "\n"
                  << (options.port ? "  waits skipped:      " + std::to_string(stats.waits) + "\n" : std::string());
        return 0;
    }
    /* SNES, phase 1: the 65C816's interpreter and recompiler on the
     * desktop harness, after the PCE's plan; the consoles wait on the
     * picture's budget (the PPU's 64 KiB VRAM, the APU's 64 KiB A-RAM). */
    if (source.id == m0boy::SystemId::snes) {
        if (!source.supports(*m0boy::parse_target(target))) {
            return refuse_target(source, *m0boy::parse_target(target), target);
        }
        if (meta_thumb || g_meta_pack ||
            g_meta_stream != -1 || !g_rom_profiles.empty() || g_meta_resident ||
            specific_bank > 0) {
            std::cerr << "Error: unsupported SNES option; use --target, --coverage, --meta-precise, "
                         "--nes-interp, --meta-code-budget and --meta-bytes-per-instruction\n";
            return 1;
        }
        m0boy::snes::GenerateOptions options;
        options.target = *m0boy::parse_target(target);
        options.name = output_prefix.empty() ? sanitize_prefix(fs::path(rom_path).stem().string()) : output_prefix;
        if (options.name.empty() || sanitize_prefix(options.name) != options.name) {
            std::cerr << "Error: invalid SNES output prefix\n";
            return 1;
        }
        options.output = output_dir.empty() ? fs::path(options.name + "_snes_" + target) : fs::path(output_dir);
        options.meta_templates = resolve_meta_dir(argv[0], meta_dir);
        options.compiler = meta_compiler;
        options.coverage = coverage_paths;
        /* Checking after every instruction is both exact and faster on real games: with checks at region heads
         * only, the end of every window between two events fell back to the interpreter. */
        options.precise = !snes_port;
        options.interpret = nes_interp;
        options.port = snes_port;
        options.code_budget_bytes = g_meta_code_budget;
        if (meta_bpi_set) options.bytes_per_instruction = meta_bpi;
        options.spx = spx_file;
        std::string error;
        m0boy::snes::GenerateStats stats;
        if (!m0boy::snes::generate(rom_path, options, stats, error)) {
            return fail(error);
        }
        std::cout << "Generated SNES project for " << target << ": " << options.output << "\n";
        if (nes_interp)
            std::cout << "  mode:               interpreter only (--nes-interp)\n";
        else
            std::cout << "  instructions:       " << stats.compiled << " compiled (" << stats.covered << " played)\n"
                      << "  regions:            " << stats.regions << ", " << stats.entries << " entries\n"
                      << (stats.spx_regions ? "  S-SMP driver:       " + std::to_string(stats.spx_regions) + " regions, "
                                                + std::to_string(stats.spx_entries) + " entries (--spx)\n" : std::string())
                      << (options.precise ? "  mode:               precise (budget checked after every instruction)\n" : "")
                      << (options.port ? "  mode:               true port (direct calls, constant registers, waits to events)\n"
                                         "  waits skipped:      " + std::to_string(stats.waits) + "\n" : "");
        return 0;
    }
    if (!source.supports(*m0boy::parse_target(target))) {
        return refuse_target(source, *m0boy::parse_target(target), target);
    }
    if (!disasm_only) { /* every wired console of the Game Boy pipeline */
        return run_meta_target(argv[0], rom_path, output_dir, output_prefix, meta_dir,
                               /* faithful by default on the PC, the port is the fast mode; the console
                                * targets keep the budgeted code until its flash cost is measured */
                               coverage_paths, meta_precise || (!gb_port && *m0boy::parse_target(target) == m0boy::TargetId::pc),
                               meta_bpi_set ? meta_bpi : 0, emit_comments, /* 0: the generator's own estimate */
                               *m0boy::parse_target(target), meta_thumb, meta_compiler,
                               g_rtcode, meta_all_entries, gb_port);
    }
    return list_game_boy(rom_path, specific_bank, limit_instructions);
} // m0recomp_main
