extern "C" {
#include "saturn.h"
}
#include "saturn_blocks.h"
#include "saturn_code.h"
#include "saturn_port.h"
#include "saturn_sound.h"
#include <bitset>
#include "m0boy/console_project.h"
#include "m0boy/gp32_aot.h"
#include "system/gba/generator.h"
/**
 * @file main.cpp
 * @brief m0recomp's command line: one ROM, one generated project
 */

#include "m0boy/rom_external.h"
#include "m0boy/system.h"
#include "m0boy/m0plus_generator.h"
#include "m0boy_optimise_cmake.h"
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
#include "m0boy/snes_generator.h"
#include "m0boy/megadrive_generator.h"
#include "m0boy/vectrex_generator.h"
#include "m0boy/cpu/huc6280/decoder.h"
#include "m0boy/cpu/m0plus/decoder.h"
#include "m0boy/cpu/m6502/decoder.h"
#include "m0boy/cpu/z80/decoder.h"
#include "recompiler/rom.h"
#include "recompiler/decoder.h"
#include "recompiler/codegen/meta_emitter.h"

#include <iostream>
#include <iomanip>
#include <string>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <vector>
#include <set>
#include <algorithm>
#include <filesystem>

namespace fs = std::filesystem;

#ifndef M0RECOMP_VERSION
#define M0RECOMP_VERSION "0.0.0"
#endif
#ifndef M0RECOMP_META_VERSION
#define M0RECOMP_META_VERSION "0.0.0"
#endif
#ifndef M0RECOMP_ESPBOY_VERSION
#define M0RECOMP_ESPBOY_VERSION "0.1.0"
#endif
#ifndef M0RECOMP_POKITTO_VERSION
#define M0RECOMP_POKITTO_VERSION "0.0.0"
#endif
#ifndef M0RECOMP_PC_VERSION
#define M0RECOMP_PC_VERSION "0.1.0"
#endif
#ifndef M0RECOMP_ODROID_VERSION
#define M0RECOMP_ODROID_VERSION "0.1.0"
#endif
#ifndef M0RECOMP_AKA_VERSION
#define M0RECOMP_AKA_VERSION "0.1.0"
#endif

void print_banner() {
    std::cout << "m0recomp " << M0RECOMP_VERSION << "\n\n";
}

void print_usage(const char* program) {
    std::cout << "Usage: " << program << " <rom> [options]\n\n";
    std::cout << "Options:\n";
    std::cout << "  -o, --output <dir>    Output directory (default: <rom>_output)\n";
    std::cout << "  --output-prefix <id>  Stable generated target/file prefix\n";
    std::cout << "  --sd-name <NAME>      META/Pokitto: 8.3 base of the game's files on the SD card\n"
                 "                        (NAME.BIN, NAME.GB/.GG/.SMS, NAME.SAV, NAME.STA)\n";
    std::cout << "  -d, --disasm          Disassemble only (don't generate code)\n";
    std::cout << "  --limit <n>           Limit --disasm to n instructions\n";
    std::cout << "  --system auto|gameboy|sg1000|gg|sms|pico8|msx|nes|pce|vectrex|megadrive|snes|ngp|ws|gp32|gba|saturn|meta|pokitto  Source console (default auto; raw firmware needs explicit system)\n";
    std::cout << "  --cpu sm83|z80|6502|huc6280|6809|m68k|m0plus|arm920t  Check the CPU required by the source console\n";
    std::cout << "  --list-systems       List source consoles, CPUs and available pipelines\n";
    std::cout << "  --list-targets       List destination consoles and their hardware facts\n";
    std::cout << "  --info               Inspect a cartridge without generating code\n";
    std::cout << "  --target <t>          Destination (Game Boy default: pc; other sources: desktop)\n";
    std::cout << "  --target meta         Emit a compact gbl project for the Gamebuino META\n";
    std::cout << "                        (coverage-driven; see targets/meta/README.md)\n";
    std::cout << "  --target espboy       ESP8266, 128x128 LCD, no SD, 4 MiB flash (1 MiB firmware, ROM above 256 KiB beside it)\n";
    std::cout << "  --target pokitto      Same gbl project for the Pokitto (bare-metal Makefile build;\n";
    std::cout << "                        every --meta-* option applies)\n";
    std::cout << "  --target pc           PC: the same firmware as a SDL2 window (SD card as a file image)\n";
    std::cout << "  --target odroid       ODROID-GO (ESP32, ILI9341 320x240, SD, 4 MiB PSRAM)\n";
    std::cout << "  --target aka          Gamebuino AKA (ESP32-S3, 320x240, SD, 8 MiB PSRAM)\n";
    std::cout << "  --coverage <file>     coverage profile (repeatable); Saturn: deepeel --sh2-coverage\n";
    std::cout << "  --ram-code <file>     deepeel's executed-RAM-code variants (Game Boy WRAM/HRAM): compiled\n"
                 "                        and entered only while the RAM holds the recorded bytes\n";
    std::cout << "  --rtcode <file>       deepeel's runtime-code archive (rtcode v1: `pc bytes hits\n"
                 "                        rom_index producer`): executed RAM-code runs, converted to the\n"
                 "                        same variants (--ram-code's format, without the bridge script)\n";
    std::cout << "  --coverage-map <file> deepeel's memory map (.map): every code range seeds the\n"
                 "                        SG-1000/GG/SMS/MSX walk (computed dispatch into a\n"
                 "                        switched bank is compiled, not interpreted)\n";
    std::cout << "  --meta-compiler <gcc|clang>  Firmware compiler (default gcc)\n";
    std::cout << "  --meta-thumb          Experimental register-IR / Thumb-1 code generation\n";
    std::cout << "  --meta-precise        Poll interrupts before every instruction (differential tests)\n";
    std::cout << "  --cgb                 Game Boy: CGB colour mode (12 KiB VRAM + 16 KiB WRAM, pc target\n"
                 "                        only); CGB-only ROMs need it, DMG ROMs ignore it\n";
    std::cout << "  --meta-sync-cycles <n>  SG-1000/GG/SMS: also poll once n T-states ran since the last poll (default 40, 0: loop heads only)\n";
    std::cout << "  --nes-interp          NES, Vectrex: no recompiled code, the interpreter only (alias --interp)\n";
    std::cout << "  --coverage-only       NES/PCE: compile only the supplied CPU contexts\n";
    std::cout << "  --frame-hz <n>        NES: the build's display rate (60 default; the option menu switches 50/60 at run time)\n";
    std::cout << "  --rom-external        PC projects (all systems): do not embed the ROM; the executable loads it at run time (--rom FILE or next to it)\n";
    std::cout << "  --meta-all-entries    Every compiled instruction becomes a dispatch entry: a covered pc\n"
                 "                        reached mid-region (interrupt unwind, mismatched return) runs\n"
                 "                        compiled instead of falling back to the interpreter\n";
    std::cout << "  --bios <file>         Vectrex: the system ROM (4 or 8 KiB) a META firmware embeds\n";
    std::cout << "  --full-boot           Vectrex: keep the BIOS intro\n";
    std::cout << "  --meta-bytes-per-instruction <n>  Flash estimate per compiled instruction (default 20)\n";
    std::cout << "  --meta-fill-bytes <n>  Game Gear/SMS: spend n more bytes of flash on ROM sectors (code unchanged)\n";
    std::cout << "  --rom-plan <file>      Game Gear/SMS: SD reads saved per ROM block, from the simulated card cache\n";
    std::cout << "  --meta-code-budget <bytes>        Flash for generated code (default: 240 KiB - runtime - ROM)\n";
    std::cout << "  --meta-stream auto|on|off         Read the ROM from the SD card (auto: ROMs of 256 KiB or more)\n";
    std::cout << "  --rom-profile <file>              ROM data reads recorded by the host (--rom-profile-out)\n";
    std::cout << "  --meta-rom-resident-kib <n>       Streamed ROM kept in flash (default: up to half the free flash)\n";
    std::cout << "  --meta-pack                       Streamed ROM LZSS-compressed in flash instead of the SD card\n";
    std::cout << "  --meta-dir <dir>      gbl target templates (normally auto-detected)\n";
    std::cout << "  --comments            Include the disassembly comments (default: off, they\n"
                 "                        more than double the size of the generated C)\n";
    std::cout << "  --bank <n>            --disasm: the bank to list\n";
    std::cout << "  --no-scan             Disable speculative code seeding (enabled by default)\n";
    std::cout << "  --no-infer-data       Disable the static code/data sweep (enabled by default)\n";
    std::cout << "  --version             Print the GB Recompiled version\n";
    std::cout << "  --meta-version        Print the Gamebuino META edition version (stamped into firmwares)\n";
    std::cout << "  --espboy-version      Print the ESPboy edition version\n";
    std::cout << "  --pokitto-version     Print the Pokitto edition version (stamped into firmwares)\n";
    std::cout << "  -h, --help            Show this help\n";
}

std::string sanitize_prefix(const std::string& name) {
    std::string result = name;
    for (char& c : result) {
        if (!isalnum(c) && c != '_') {
            c = '_';
        }
    }
    if (!result.empty() && isdigit(result[0])) {
        result = "_" + result;
    }
    return result;
}

static bool write_text_file(const fs::path& path, const std::string& content) {
    if (!path.parent_path().empty()) {
        std::error_code ec;
        fs::create_directories(path.parent_path(), ec);
        if (ec) {
            return false;
        }
    }
    std::ofstream out(path);
    if (!out) {
        return false;
    }
    out << content;
    return static_cast<bool>(out);
}

static fs::path resolve_meta_dir(const char* argv0, const fs::path& explicit_dir) {
    std::vector<fs::path> candidates;
    if (!explicit_dir.empty()) candidates.push_back(explicit_dir);
    if (const char* env = std::getenv("M0RECOMP_META_DIR")) {
        if (*env) candidates.emplace_back(env);
    }
    std::error_code error;
    const fs::path executable = fs::absolute(argv0, error);
    if (!error) {
        candidates.push_back(executable.parent_path() / "targets" / "meta");
        candidates.push_back(executable.parent_path().parent_path().parent_path() / "targets" / "meta");
    }
    candidates.push_back(fs::current_path() / "targets" / "meta");
#ifdef M0RECOMP_DEFAULT_META_DIR
    candidates.emplace_back(M0RECOMP_DEFAULT_META_DIR);
#endif
    for (const fs::path& candidate : candidates) {
        error.clear();
        if (fs::is_regular_file(candidate / "runtime" / "gbl.h", error) &&
            fs::is_regular_file(candidate / "platform" / "gb_main.cpp", error)) {
            return fs::weakly_canonical(candidate, error);
        }
    }
    // no checkout around: the copy the library carries
    const fs::path carried = m0boy::embedded_targets_dir();
    return carried.empty() ? fs::path() : carried / "meta";
}

static void copy_gp32_runtime(const fs::path& gp32, const fs::path& output) {
    const auto overwrite = fs::copy_options::overwrite_existing;
    for (const char *name : {"recompiler/src/cpu/armv4t/emitter.h", "recompiler/src/cpu/armv4t/regions.h",
                             "recompiler/src/system/gp32_aot.cpp",
                             "recompiler/src/system/gp32_aot_templates.inc", "recompiler/include/m0boy/gp32_aot.h"}) {
        fs::create_directories((output / name).parent_path());
        fs::copy_file(gp32.parent_path().parent_path() / name, output / name, overwrite);
    }
    fs::create_directories(output / "gp32/runtime");
    for (const char *name : {"consoles/pc/pc_frontend.h", "common/host/m0_native_code.h"}) {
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

/* A GP32 project recompiling the code deepeel found (`--coverage app.code`,
 * with the image it wrote next to it). Self contained: it carries the runtime,
 * the application and the map. */
static bool write_gp32_native_project(const fs::path& gp32, const fs::path& application,
                                      const fs::path& map, const fs::path& output, bool window,
                                      std::string& error) {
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
        if (!m0boy::gp32_recompile((output / "app/app.code").string(), (output / "app/app.image.bin").string(),
                                   (output / "aot/app_aot.c").string(), aot, error))
            return false;
        std::cout << "  GP32: " << aot.arm << " ARM and " << aot.thumb << " Thumb instructions recompiled in "
                  << aot.parts << " parts\n";
        const std::string rt = "gp32/runtime/";
        std::vector<m0boy::project::PcProgram> programs;
        for (const char* name : {window ? "m0_gp32_sdl" : "m0_gp32_boot", "m0_gp32_bench"}) {
            m0boy::project::PcProgram p;
            p.exe = name;
            p.cstd = "c11";
            p.includes = {"gp32/runtime"};
            p.defines = {"M0_GP32_AOT", "M0_GP32_PC_TOOLS=1"};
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
                p.sources.insert(p.sources.end(), {rt + "gp32_sdl.c", rt + "gp32_menu.c"});
#ifdef _WIN32
                p.libs.push_back("opengl32");
#else
                p.libs.push_back("GL");
#endif
            } else {
                p.sources.push_back(rt + (std::string(name) == "m0_gp32_bench" ? "gp32_bench.c" : "gp32_boot.c"));
            }
#ifdef _WIN32
            p.ldflags.insert(p.ldflags.end(), {"-static", "-Wl,--stack,8388608"});
#endif
            programs.push_back(p);
        }
        m0boy::project::write_manifest(output, programs);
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
                           bool sweep, const std::vector<fs::path>& rtcode_files, bool all_entries) {
    m0recomp::MetaTargetOptions options;
    options.sweep = sweep;
    options.all_entries = all_entries;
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
        std::cerr << "Error: " << error << "\n";
        return 1;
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

/* m0boy compiles deepeel's coverage and nothing it would find on its own: the
 * static discovery options (reachability walk, JSR/JMP sweeps) are gone. */
[[noreturn]] static void static_analysis_removed(const std::string& arg) {
    std::cerr << "Error: " << arg << " no longer exists: m0boy runs no static analysis, "
                 "the code to compile comes from deepeel's coverage (--coverage)\n";
    std::exit(1);
}

static int m0recomp_run(int argc, char* argv[]) {
    // Parse command line
    if (argc < 2) {
        print_banner();
        print_usage(argv[0]);
        return 1;
    }
    if (argc == 2 && std::string(argv[1]) == "--version") {
        std::cout << M0RECOMP_VERSION << "\n";
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--meta-version") {
        std::cout << M0RECOMP_META_VERSION << "\n";
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--espboy-version") {
        std::cout << M0RECOMP_ESPBOY_VERSION << "\n";
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--pokitto-version") {
        std::cout << M0RECOMP_POKITTO_VERSION << "\n";
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--pc-version") {
        std::cout << M0RECOMP_PC_VERSION << "\n";
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--odroid-version") {
        std::cout << M0RECOMP_ODROID_VERSION << "\n";
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--aka-version") {
        std::cout << M0RECOMP_AKA_VERSION << "\n";
        return 0;
    }
    std::string rom_path;
    std::string output_dir;
    std::string output_prefix;
    bool disasm_only = false;
    size_t limit_instructions = 0;
    bool emit_comments = false;
    bool aggressive_scan = true;
    bool infer_data_zones = true;
    int specific_bank = -1;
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
    bool nes_interp = false;
    unsigned nes_frame_hz = 0;
    bool pce_sweep = false;
    bool scout_build = false;
    bool coverage_only = true; // no static analysis of any kind: only what deepeel's coverage holds is compiled
    bool nes_sweep = false;
    bool snes_sweep = false;
    bool vectrex_sweep = false;
    bool megadrive_sweep = false;
    bool megadrive_rom_external = false;
    bool meta_sweep = false;
    bool meta_all_entries = false;
    size_t meta_bpi = 20;
    bool meta_bpi_set = false;
    size_t meta_fill = 0;
    fs::path rom_plan;
    fs::path coverage_map; /* --coverage-map FILE: deepeel's physical-bank map (SG-1000 family) */
    fs::path ram_image;    /* --ram-image FILE: a session's C000-DFFF snapshot, compiled in place */
    fs::path meta_dir;
    std::string msx_mapper_name;
    bool msx_pack = false;
    
    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];
        
        if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            return 0;
        } else if (arg == "-o" || arg == "--output") {
            if (i + 1 < argc) {
                output_dir = argv[++i];
                g_project_dir = output_dir;
            }
        } else if (arg == "--sd-name") {
            if (i + 1 < argc) {
                g_sd_name = argv[++i];
            }
        } else if (arg == "--output-prefix") {
            if (i + 1 < argc) {
                output_prefix = argv[++i];
            }
        } else if (arg == "-d" || arg == "--disasm") {
            disasm_only = true;
        } else if (arg == "--limit") {
            if (i + 1 < argc) {
                limit_instructions = std::stoul(argv[++i]);
            }
        } else if (arg == "--comments") {
            emit_comments = true;
        } else if (arg == "--bank") {
            if (i + 1 < argc) {
                specific_bank = std::stoi(argv[++i]);
            }
        } else if (arg == "--no-scan") {
            aggressive_scan = false;
        } else if (arg == "--no-infer-data") {
            infer_data_zones = false;
        } else if (arg == "--system" || arg == "--cpu") {
            if (i + 1 >= argc) {
                std::cerr << "Error: " << arg << " requires a value\n";
                return 1;
            }
            const std::string value = argv[++i];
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
            if (i + 1 < argc) {
                target = argv[++i];
            }
        } else if (arg == "--scout") {
            scout_build = true;   // Saturn: the explorer's binary
        } else if (arg == "--coverage") {
            if (i + 1 < argc) {
                coverage_paths.emplace_back(argv[++i]);
            }
        } else if (arg == "--coverage-map") {
            if (i + 1 < argc) {
                coverage_map = argv[++i];
            }
        } else if (arg == "--ram-code") {
            if (i + 1 < argc) {
                g_ram_code.emplace_back(argv[++i]);
            }
        } else if (arg == "--rtcode") {
            if (i + 1 < argc) {
                g_rtcode.emplace_back(argv[++i]);
            }
        } else if (arg == "--ram-image") {
            if (i + 1 < argc) {
                ram_image = argv[++i];
            }
        } else if (arg == "--meta-compiler") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --meta-compiler requires gcc or clang\n";
                return 1;
            }
            meta_compiler = argv[++i];
            if (meta_compiler != "gcc" && meta_compiler != "clang") {
                std::cerr << "Error: --meta-compiler requires gcc or clang\n";
                return 1;
            }
        } else if (arg == "--meta-thumb") {
            meta_thumb = true;
        } else if (arg == "--meta-precise") {
            meta_precise = true;
        } else if (arg == "--cgb") {
            g_cgb = true;
        } else if (arg == "--nes-interp" || arg == "--interp") {
            nes_interp = true;
        } else if (arg == "--coverage-only") {
            coverage_only = true; // kept for old callers: it is the only mode now
        } else if (arg == "--pce-sweep") {
            static_analysis_removed(arg);
        } else if (arg == "--frame-hz") {
            if (i + 1 >= argc) { std::cerr << "Error: --frame-hz needs a rate (25 to 120)\n"; return 1; }
            nes_frame_hz = std::strtoul(argv[++i], nullptr, 10);
            if (nes_frame_hz < 25 || nes_frame_hz > 120) {
                std::cerr << "Error: --frame-hz needs a rate of 25 to 120\n";
                return 1;
            }
        } else if (arg == "--snes-sweep") {
            static_analysis_removed(arg);
        } else if (arg == "--nes-sweep") {
            static_analysis_removed(arg);
        } else if (arg == "--vectrex-sweep") {
            static_analysis_removed(arg);
        } else if (arg == "--megadrive-sweep") {
            static_analysis_removed(arg);
        } else if (arg == "--rom-external") {
            megadrive_rom_external = true;
            m0boy::g_rom_external = true;
        } else if (arg == "--meta-sweep") {
            static_analysis_removed(arg);
        } else if (arg == "--meta-all-entries") {
            meta_all_entries = true;
        } else if (arg == "--bios") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --bios requires a file\n";
                return 1;
            }
            g_vectrex_bios = argv[++i];
        } else if (arg == "--full-boot") {
            g_vectrex_full_boot = true;
        } else if (arg == "--meta-static") {
            static_analysis_removed(arg);
        } else if (arg == "--meta-bytes-per-instruction") {
            if (i + 1 < argc) {
                meta_bpi = std::stoul(argv[++i]);
                meta_bpi_set = true;
            }
        } else if (arg == "--meta-fill-bytes") {
            if (i + 1 < argc) meta_fill = std::stoul(argv[++i]);
        } else if (arg == "--rom-plan") {
            if (i + 1 < argc) g_rom_plan = rom_plan = argv[++i];
        } else if (arg == "--meta-pack") {
            g_meta_pack = true;
        } else if (arg == "--meta-stream") {
            if (i + 1 < argc) {
                const std::string v = argv[++i];
                g_meta_stream = v == "on" ? 1 : v == "off" ? 0 : -1;
            }
        } else if (arg == "--rom-profile") {
            if (i + 1 < argc) g_rom_profiles.emplace_back(argv[++i]);
        } else if (arg == "--meta-rom-resident-kib") {
            if (i + 1 < argc) g_meta_resident = std::stoul(argv[++i]) * 1024u;
        } else if (arg == "--meta-code-budget") {
            if (i + 1 < argc) {
                g_meta_code_budget = std::stoul(argv[++i]);
            }
        } else if (arg == "--meta-sync-cycles") {
            if (i + 1 < argc) g_meta_sync_cycles = std::stol(argv[++i]);
        } else if (arg == "--msx-pack") {
            msx_pack = true;
        } else if (arg == "--msx-mapper") {
            if (i + 1 < argc) msx_mapper_name = argv[++i];
        } else if (arg == "--meta-dir") {
            if (i + 1 < argc) {
                meta_dir = argv[++i];
            }
        } else if (arg[0] != '-') {
            rom_path = arg;
        } else {
            std::cerr << "Unknown option: " << arg << "\n";
            return 1;
        }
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
    if (rom_path.empty()) {
        std::cerr << "Error: No ROM file specified\n";
        print_usage(argv[0]);
        return 1;
    }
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
            std::cerr << "Error: " << error << "\n";
            return 1;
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
        if (disasm_only || !coverage_map.empty() || coverage_paths.size() != 1) {
            std::cerr << "Error: a Neo Geo project takes one deepeel .cov through --coverage\n";
            return 1;
        }
        if (!source.supports(*m0boy::parse_target(target))) {
            std::cerr << "Error: Neo Geo supports --target pc and desktop\n";
            return 1;
        }
        const fs::path output = output_dir.empty()
            ? fs::path("output") / (fs::path(rom_path).stem().string() + "_neogeo") : fs::path(output_dir);
        std::string error;
        if (!m0boy::neogeo::generate(resolve_meta_dir(argv[0], meta_dir).parent_path(), rom_path,
                                     coverage_paths.front(), output, error)) {
            std::cerr << "Error: " << error << "\n";
            return 1;
        }
        std::cout << "Neo Geo project: " << output << "\n";
        g_project_dir = output;
        return 0;
    }
    if (source.id == m0boy::SystemId::saturn) {
        if (disasm_only || !coverage_map.empty()) {
            std::cerr << "Error: Saturn project generation accepts SH-2 profiles through --coverage\n";
            return 1;
        }
        if (!source.supports(*m0boy::parse_target(target))) {
            std::cerr << "Error: Saturn supports --target pc and desktop\n";
            return 1;
        }
        std::string error;
        if (!source.inspect(rom_path, error)) {
            std::cerr << "Error: " << error << "\n";
            return 1;
        }
        const fs::path output = output_dir.empty()
            ? fs::path("output") / (fs::path(rom_path).stem().string() + "_saturn") : fs::path(output_dir);
        const fs::path project = resolve_meta_dir(argv[0], meta_dir).parent_path() / "saturn";
        std::bitset<65536> native_ops;
        std::vector<std::string> block_rows;
        std::vector<saturn_code::Row> code_rows;
        saturn_port::Profile port_profile;   // the same rows, for the port build
        saturn_port::Stats port_stats;
        std::vector<std::string> port_sources;
        for (const auto& profile : coverage_paths) {
            std::ifstream input(profile);
            std::string line;
            std::getline(input, line);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const bool blocks = line == "saturn-blocks-v1";
            const bool code = line == saturn_code::header;
            if (line == saturn_port::edits_header) {
                std::string error;
                input.clear();
                input.seekg(0);
                saturn_port::read(input, port_profile, error);
                if (!error.empty()) {
                    std::cerr << "Error: " << profile << ": " << error << "\n";
                    return 1;
                }
                continue;
            }
            if (!blocks && !code && line != "deepeel-saturn-sh2-v1") {
                std::cerr << "Error: invalid Saturn coverage header in " << profile << "\n";
                return 1;
            }
            if (code) {   // every executed instruction: the recompiled runs (saturn_code.inc)
                std::string error;
                const auto rows = saturn_code::read_rows(input, error);
                if (!error.empty()) {
                    std::cerr << "Error: " << profile << ": " << error << "\n";
                    return 1;
                }
                code_rows.insert(code_rows.end(), rows.begin(), rows.end());
                input.clear();
                input.seekg(0);
                saturn_port::read(input, port_profile, error);
                if (!error.empty()) {
                    std::cerr << "Error: " << profile << ": " << error << "\n";
                    return 1;
                }
                continue;
            }
            unsigned line_number = 1;
            while (std::getline(input, line)) {
                ++line_number;
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (blocks) {
                    if (line.size() != 48 || line.find_first_not_of("0123456789abcdef") != std::string::npos) {
                        std::cerr << "Invalid Saturn block at " << profile << ":" << line_number << "\n";
                        return 1;
                    }
                    block_rows.push_back(line);
                    continue;
                }
                if (line.size() != 4 || line.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) {
                    std::cerr << "Error: invalid SH-2 word at " << profile << ':' << line_number << "\n";
                    return 1;
                }
                const auto op = static_cast<uint16_t>(std::stoul(line, nullptr, 16));
                if (saturn_decode(op).kind == SATURN_SEQ) native_ops.set(op);
            }
            if (!input.eof() || input.bad()) {
                std::cerr << "Error: reading Saturn coverage " << profile << "\n";
                return 1;
            }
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
            for (const char *name : {"consoles/pc/pc_frontend.h", "common/host/m0_native_code.h", "common/runtime/m0_partial_cov.h", "common/runtime/m0_train.h"})
                fs::copy_file(project.parent_path() / name, output / "host" / fs::path(name).filename(),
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
            const auto blocks_file = output / "runtime/saturn_blocks.inc";
            if (block_rows.empty()) fs::remove(blocks_file);
            else {
                unsigned limit = 0;
                if (const char *value = std::getenv("SATURN_BLOCK_LIMIT")) {
                    const std::string selection(value);
                    if (selection == "8") limit = 8;
                    else if (selection == "64") limit = 64;
                    else if (selection == "32") limit = 32;
                    else throw std::runtime_error("SATURN_BLOCK_LIMIT expects 8, 32 or 64");
                }
                std::ofstream out(blocks_file);
                saturn_blocks::emit(out, block_rows, limit);
                out.close();
                if (!out) throw std::runtime_error("Cannot write Saturn blocks");
            }
            const auto code_file = output / "runtime/saturn_code.inc";
            if (code_rows.empty()) fs::remove(code_file);
            else {
                std::ofstream out(code_file);
                saturn_code::emit(out, code_rows);
                out.close();
                if (!out) throw std::runtime_error("Cannot write Saturn recompiled code");
            }
            // The port build: the game's functions as C, one per region, from the profiles and the files of the disc
            const auto port_dir = output / "port";
            fs::remove_all(port_dir);
            // Without any profile too: the first program of the disc says where it starts.  Only the older block profiles go without.
            if (!code_rows.empty() || block_rows.empty()) {
                SaturnImage image{};
                char message[256];
                if (!saturn_image_open(&image, rom_path.c_str(), 0, 0, message, sizeof message)) throw std::runtime_error(message);
                const auto disc_files = saturn_disc::read(image);
                port_profile.disc = saturn_static::read_disc(disc_files);
                if (const char* bios = std::getenv("SATURN_BIOS")) port_profile.disc.push_back(saturn_static::read_bios(bios));
                auto sound = saturn_sound::read_disc(disc_files);
                saturn_dsp::read_disc(disc_files, port_profile.dsp);
                saturn_image_close(&image);
                saturn_static::explore(port_profile.disc, port_profile.rows);
                saturn_port::add_written(port_profile);
                fs::create_directories(port_dir);
                std::vector<std::unique_ptr<std::ofstream>> files;
                port_stats = saturn_port::emit(port_profile, [&](const std::string& name) -> std::ostream& {
                    port_sources.push_back("port/" + name);
                    files.push_back(std::make_unique<std::ofstream>(port_dir / name));
                    return *files.back();
                });
                saturn_sound::add_rows(sound, port_profile.sound);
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
                host.sources = {"host/saturn_host.c", "host/saturn_window.c", "runtime/saturn_bus.c", "runtime/saturn_scout.c", "runtime/sh2.c", "runtime/saturn_image.c", "runtime/saturn_pack.c", "runtime/saturn_files.c", "runtime/saturn_uses.c",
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
                    host.sources.erase(host.sources.begin(), host.sources.begin() + 2);
                    host.sources.insert(host.sources.begin(), "host/saturn_scout_host.c");
                    host.defines = {"SATURN_PORT_SCOUT=1"};
                } else host.defines = {"SATURN_HOST_SDL=1"};
                host.defines.push_back("_GNU_SOURCE=1");   // the direct build compiles as strict C11: fseeko, open_memstream
                if (!scout_build && *m0boy::parse_target(target) == m0boy::TargetId::pc) host.defines.push_back("SATURN_HOST_PLAYER=1");
                if (native_ops.any()) host.defines.push_back("SATURN_NATIVE_HEADER=\"saturn_native_ops.inc\"");
                const bool port = !port_sources.empty() && (scout_build || !std::getenv("SATURN_FAITHFUL"));   // else the cycle model
                if (port) {
                    host.defines.push_back("SATURN_PORT=1");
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
                manifest << "def SATURN_HOST_VULKAN=1 SATURN_VULKAN_PRESENT\nlib vulkan\nsrc video/saturn_vulkan.c video/saturn_present.c\nend\n";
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
                      << port_stats.explored << " of them only found in the files of the disc\n";
        return 0;
    }
    if (source.id == m0boy::SystemId::gba) {
        if (disasm_only || !coverage_map.empty()) {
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
                                  target == "pc", error)) {
            std::cerr << "Error: " << error << "\n";
            return 1;
        }
        std::cout << "GBA " << (maps.empty() ? "interpreted" : "native") << " project: " << output << "\n";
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
            std::cerr << "Error: " << error << "\n";
            return 1;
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
                                           target == "pc", error)) {
                std::cerr << "Error: " << error << "\n";
                return 1;
            }
            std::cout << "GP32 native project: " << output << "\n";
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
            std::cerr << "Error: " << error << "\n";
            return 1;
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
            std::cerr << "Error: " << error << "\n";
            return 1;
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
            std::cerr << "Error: " << error << "\n";
            return 1;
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
        if (disasm_only || (target != "pc" && target != "aka" && !coverage_paths.empty()) ||
            meta_thumb || g_meta_pack || g_meta_stream != -1 ||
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
        options.sweep = megadrive_sweep;
        options.rom_external = megadrive_rom_external;
        std::string error;
        if (!m0boy::megadrive::generate(rom_path, options, error)) {
            std::cerr << "Error: " << error << "\n";
            return 1;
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
                  << (native && meta_precise ? " (--meta-precise)" : "") << "\n";
        return 0;
    }
    if (source.id == m0boy::SystemId::pico8) {
        if (disasm_only || meta_thumb || g_meta_pack || !coverage_paths.empty() || meta_precise ||
            specific_bank > 0) {
            std::cerr << "Error: unsupported PICO-8 option; a cartridge is compiled to C, use --target and --meta-compiler\n";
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
        options.sd_name = g_sd_name;
        std::string error;
        if (!m0boy::pico8::generate(rom_path, options, error)) {
            std::cerr << "Error: " << error << "\n";
            return 1;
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
        options.coverage_map = coverage_map;
        options.ram_image = ram_image;
        options.code_budget_bytes = g_meta_code_budget;
        if (meta_bpi_set) options.bytes_per_instruction = meta_bpi;
        options.fill_bytes = meta_fill;
        options.rom_plan = rom_plan;
        options.precise = meta_precise;
        options.aggressive_scan = aggressive_scan;
        options.infer_data_zones = infer_data_zones;
        if (g_meta_sync_cycles >= 0) options.sync_cycles = static_cast<unsigned>(g_meta_sync_cycles);
        options.compiler = meta_compiler;
        std::string error;
        m0boy::sg1000::GenerateStats stats;
        if (!m0boy::sg1000::generate(rom_path, options, stats, error)) {
            std::cerr << "Error: " << error << "\n";
            return 1;
        }
        std::cout << "Generated " << system_label << " project for " << target << ": " << options.output << "\n"
                  << "  instructions:       " << stats.compiled << " compiled (" << stats.covered << " played, "
                  << stats.speculative << " reached statically, " << stats.swept << " swept)\n"
                  << "  static sweep:       " << stats.data_zones << " data zone(s), " << stats.data_bytes << " ROM byte(s)\n"
                  << "  regions:            " << stats.regions << ", " << stats.entries << " entries\n"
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
                  << (meta_precise ? "  mode:               precise (sync per instruction)\n" : "");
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
        options.precise = meta_precise;
        options.interpret = nes_interp;
        options.coverage_only = coverage_only;
        options.sweep = nes_sweep;
        options.code_budget_bytes = g_meta_code_budget;
        if (meta_bpi_set) options.bytes_per_instruction = meta_bpi;
        options.frame_hz = nes_frame_hz;
        std::string error;
        m0boy::nes::GenerateStats stats;
        if (!m0boy::nes::generate(rom_path, options, stats, error)) {
            std::cerr << "Error: " << error << "\n";
            return 1;
        }
        std::cout << "Generated NES project for " << target << ": " << options.output << "\n";
        if (nes_interp)
            std::cout << "  mode:               interpreter only (--nes-interp)\n";
        else
            std::cout << "  instructions:       " << stats.compiled << " compiled (" << stats.covered << " played)\n"
                      << "  regions:            " << stats.regions << ", " << stats.entries << " entries\n"
                      << (nes_sweep ? "  sweep:              the PRG's JSR/JMP targets outside the walk are compiled too\n" : "")
                      << (meta_precise ? "  mode:               precise (budget checked after every instruction)\n" : "");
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
        options.sweep = vectrex_sweep;
        options.code_budget_bytes = g_meta_code_budget;
        if (meta_bpi_set) options.bytes_per_instruction = unsigned(meta_bpi);
        std::string error;
        m0boy::vectrex::GenerateStats stats;
        if (!m0boy::vectrex::generate(rom_path, options, stats, error)) {
            std::cerr << "Error: " << error << "\n";
            return 1;
        }
        std::cout << "Generated Vectrex project for " << target << ": " << options.output << "\n";
        if (nes_interp)
            std::cout << "  mode:               interpreter only (--nes-interp)\n";
        else
            std::cout << "  instructions:       " << stats.compiled << " compiled (" << stats.covered << " played)"
                      << (stats.bios_compiled ? ", system ROM included" : ", cartridge only") << "\n"
                      << "  regions:            " << stats.regions << ", " << stats.entries << " entries\n"
                      << (vectrex_sweep ? "  sweep:              the JSR/JMP extended targets outside the walk are compiled too\n" : "")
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
        options.precise = meta_precise;
        options.interpret = nes_interp;
        options.coverage_only = coverage_only;
        options.sweep = pce_sweep;
        options.code_budget_bytes = g_meta_code_budget;
        if (meta_bpi_set) options.bytes_per_instruction = meta_bpi;
        std::string error;
        m0boy::pce::GenerateStats stats;
        if (!m0boy::pce::generate(rom_path, options, stats, error)) {
            std::cerr << "Error: " << error << "\n";
            return 1;
        }
        std::cout << "Generated PC Engine project for " << target << ": " << options.output << "\n";
        if (nes_interp)
            std::cout << "  mode:               interpreter only (--nes-interp)\n";
        else
            std::cout << "  instructions:       " << stats.compiled << " compiled (" << stats.covered << " played)\n"
                      << "  regions:            " << stats.regions << ", " << stats.entries << " entries\n"
                      << (pce_sweep ? "  sweep:              the card's JSR/JMP targets outside the walk are compiled too\n" : "")
                      << (meta_precise ? "  mode:               precise (budget checked after every instruction)\n" : "");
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
            meta_precise || pce_sweep || meta_bpi_set) {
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
        options.code_budget_bytes = g_meta_code_budget;
        options.coverage = coverage_paths;
        std::string error;
        m0boy::ngp::GenerateStats stats;
        if (!m0boy::ngp::generate(rom_path, options, stats, error)) {
            std::cerr << "Error: " << error << "\n";
            return 1;
        }
        std::cout << "Generated Neo Geo Pocket project for " << target << ": " << options.output << "\n"
                  << "  mode:               " << (options.interpret ? "interpreter (--interp)"
                        : stats.entries ? "TLCS-900H translated code + interpreter for the rest"
                                        : "interpreter (nothing translated)") << "\n"
                  << "  instructions:       " << stats.entries << " translated\n";
        return 0;
    }
    if (source.id == m0boy::SystemId::wonderswan) {
        if (!source.supports(*m0boy::parse_target(target))) {
            return refuse_target(source, *m0boy::parse_target(target), target);
        }
        if (meta_thumb || g_meta_pack ||
            g_meta_stream != -1 || !g_rom_profiles.empty() || g_meta_resident ||
            specific_bank > 0 ||
            meta_precise || pce_sweep || meta_bpi_set) {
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
        options.coverage = coverage_paths;
        std::string error;
        m0boy::wonderswan::GenerateStats stats;
        if (!m0boy::wonderswan::generate(rom_path, options, stats, error)) {
            std::cerr << "Error: " << error << "\n";
            return 1;
        }
        std::cout << "Generated WonderSwan project for " << target << ": " << options.output << "\n"
                  << "  mode:               interpreter (V30MZ)\n";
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
        options.precise = meta_precise;
        options.interpret = nes_interp;
        options.code_budget_bytes = g_meta_code_budget;
        if (meta_bpi_set) options.bytes_per_instruction = meta_bpi;
        options.sweep = snes_sweep;
        std::string error;
        m0boy::snes::GenerateStats stats;
        if (!m0boy::snes::generate(rom_path, options, stats, error)) {
            std::cerr << "Error: " << error << "\n";
            return 1;
        }
        std::cout << "Generated SNES project for " << target << ": " << options.output << "\n";
        if (nes_interp)
            std::cout << "  mode:               interpreter only (--nes-interp)\n";
        else
            std::cout << "  instructions:       " << stats.compiled << " compiled (" << stats.covered << " played"
                      << (snes_sweep ? ", " + std::to_string(stats.swept) + " swept" : std::string()) << ")\n"
                      << "  regions:            " << stats.regions << ", " << stats.entries << " entries\n"
                      << (meta_precise ? "  mode:               precise (budget checked after every instruction)\n" : "");
        return 0;
    }
    if (!source.supports(*m0boy::parse_target(target))) {
        return refuse_target(source, *m0boy::parse_target(target), target);
    }
    if (!disasm_only) { /* every wired console of the Game Boy pipeline */
        return run_meta_target(argv[0], rom_path, output_dir, output_prefix, meta_dir,
                               coverage_paths, meta_precise, meta_bpi, emit_comments,
                               *m0boy::parse_target(target), meta_thumb, meta_compiler, meta_sweep,
                               g_rtcode, meta_all_entries);
    }

    // Load ROM
    std::cout << "Loading ROM: " << rom_path << "\n";
    
    auto rom_opt = m0recomp::ROM::load(rom_path);
    if (!rom_opt) {
        std::cerr << "Error: Failed to load ROM\n";
        return 1;
    }
    
    auto& rom = *rom_opt;
    
    if (!rom.is_valid()) {
        std::cerr << "Error: " << rom.error() << "\n";
        return 1;
    }
    
    // Print ROM info
    m0recomp::print_rom_info(rom);

    std::cout << "\nDisassembly:\n";
    std::cout << "============\n";
    
    m0recomp::BankId bank = (specific_bank >= 0)
        ? static_cast<m0recomp::BankId>(specific_bank)
        : 0;
    auto instructions = m0recomp::decode_bank(rom, bank);
    
    for (const auto& instr : instructions) {
        std::cout << instr.disassemble() << "\n";
    }
    return 0;
}
