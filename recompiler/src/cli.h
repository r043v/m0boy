#pragma once
// The parts of the m0recomp command line that need no generator: help, error
// exits, file and name helpers, the Game Boy listing.
#include "recompiler/cpu/sm83/sm83.h"
#include "recompiler/rom.h"
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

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

inline void print_usage(const char* program) {
    std::cout << "Usage: " << program << " <rom> [options]\n\nOptions:\n"
                 R"help(  -o, --output <dir>    Output directory (default: <rom>_output)
  --output-prefix <id>  Stable generated target/file prefix
  --sd-name <NAME>      META/Pokitto: 8.3 base of the game's files on the SD card
                        (NAME.BIN, NAME.GB/.GG/.SMS, NAME.SAV, NAME.STA)
  -d, --disasm          Disassemble only (don't generate code)
  --limit <n>           Limit --disasm to n instructions
  --system auto|gameboy|sg1000|gg|sms|pico8|msx|nes|pce|vectrex|megadrive|snes|ngp|ws|gp32|gba|saturn|meta|pokitto  Source console (default auto; raw firmware needs explicit system)
  --cpu sm83|z80|6502|huc6280|6809|m68k|m0plus|arm920t  Check the CPU required by the source console
  --list-systems       List source consoles, CPUs and available pipelines
  --list-targets       List destination consoles and their hardware facts
  --info               Inspect a cartridge without generating code
  --target <t>          Destination (Game Boy default: pc; other sources: desktop)
  --target meta         Emit a compact gbl project for the Gamebuino META
                        (coverage-driven; see targets/meta/README.md)
  --target espboy       ESP8266, 128x128 LCD, no SD, 4 MiB flash (1 MiB firmware, ROM above 256 KiB beside it)
  --target pokitto      Same gbl project for the Pokitto (bare-metal Makefile build;
                        every --meta-* option applies)
  --target pc           PC: the same firmware as a SDL2 window (SD card as a file image)
  --target odroid       ODROID-GO (ESP32, ILI9341 320x240, SD, 4 MiB PSRAM)
  --target aka          Gamebuino AKA (ESP32-S3, 320x240, SD, 8 MiB PSRAM)
  --coverage <file>     coverage profile (repeatable); Saturn: deepeel --sh2-coverage
  --ram-code <file>     deepeel's executed-RAM-code variants (Game Boy WRAM/HRAM): compiled
                        and entered only while the RAM holds the recorded bytes
  --rtcode <file>       deepeel's runtime-code archive (rtcode v1: `pc bytes hits
                        rom_index producer`): executed RAM-code runs, converted to the
                        same variants (--ram-code's format, without the bridge script)
  --meta-compiler <gcc|clang>  Firmware compiler (default gcc)
  --meta-thumb          Experimental register-IR / Thumb-1 code generation
  --meta-precise        Poll interrupts before every instruction (differential tests)
  --cgb                 Game Boy: CGB colour mode (12 KiB VRAM + 16 KiB WRAM, pc target
                        only); CGB-only ROMs need it, DMG ROMs ignore it
  --meta-sync-cycles <n>  SG-1000/GG/SMS: also poll once n T-states ran since the last poll (default 40, 0: loop heads only)
  --nes-interp          NES, Vectrex: no recompiled code, the interpreter only (alias --interp)
  --gb-port             Game Boy true-port mode: direct calls, constant registers, waits to events
  --nes-port            NES true-port mode (same model; faithful build remains the default/oracle)
  --sms-port            Master System true-port mode (also --gg-port / --sg1000-port / --msx-port)
  --pce-port            PC Engine true-port mode
  --ngp-port            Neo Geo Pocket true-port mode
  --snes-port           SNES true-port mode
  --md-port             Mega Drive true-port mode (--megadrive-port)
  --neogeo-port         Neo Geo true-port mode (--ng-port)
  --gba-port            Game Boy Advance true-port mode (needs --coverage code maps)
  --gp32-port           GP32 true-port mode (--arm-port: both ARM systems)
  --ws-port             WonderSwan: native port, timed by the game's interrupts (no clock counted)
  --port                Apply the true-port mode to the source system
  --frame-hz <n>        NES: the build's display rate (60 default; the option menu switches 50/60 at run time)
  --rom-external        PC projects (all systems): do not embed the ROM; the executable loads it at run time (--rom FILE or next to it)
  --meta-all-entries    Every compiled instruction becomes a dispatch entry: a covered pc
                        reached mid-region (interrupt unwind, mismatched return) runs
                        compiled instead of falling back to the interpreter
  --bios <file>         Vectrex: the system ROM (4 or 8 KiB) a META firmware embeds
  --full-boot           Vectrex: keep the BIOS intro
  --meta-bytes-per-instruction <n>  Flash estimate per compiled instruction (default 20)
  --meta-fill-bytes <n>  Game Gear/SMS: spend n more bytes of flash on ROM sectors (code unchanged)
  --rom-plan <file>      Game Gear/SMS: SD reads saved per ROM block, from the simulated card cache
  --meta-code-budget <bytes>        Flash for generated code (default: 240 KiB - runtime - ROM)
  --meta-stream auto|on|off         Read the ROM from the SD card (auto: ROMs of 256 KiB or more)
  --rom-profile <file>              ROM data reads recorded by the host (--rom-profile-out)
  --meta-rom-resident-kib <n>       Streamed ROM kept in flash (default: up to half the free flash)
  --meta-pack                       Streamed ROM LZSS-compressed in flash instead of the SD card
  --meta-dir <dir>      gbl target templates (normally auto-detected)
  --comments            Include the disassembly comments (default: off, they
                        more than double the size of the generated C)
  --bank <n>            --disasm: the bank to list
  --version             Print the m0recomp version
  --meta-version        Print the Gamebuino META edition version (stamped into firmwares)
  --espboy-version      Print the ESPboy edition version
  --pokitto-version     Print the Pokitto edition version (stamped into firmwares)
  -h, --help            Show this help
)help";
}

/* Without the arguments it needs: help, failure status. */
inline int usage_error(const char* program) {
    print_usage(program);
    return 1;
}

/* Error exit of the command line. */
inline int fail(const std::string& message) {
    std::cerr << "Error: " << message << "\n";
    return 1;
}

/* A file stem as a C identifier / CMake target name. */
inline std::string sanitize_prefix(const std::string& name) {
    std::string id = !name.empty() && std::isdigit(static_cast<unsigned char>(name.front())) ? "_" : "";
    for (const unsigned char c : name) id += std::isalnum(c) ? static_cast<char>(c) : '_';
    return id;
}

inline bool write_text_file(const std::filesystem::path& path, const std::string& content) {
    std::error_code ignored; // a missing parent shows when the stream fails to open
    std::filesystem::create_directories(path.parent_path(), ignored);
    std::ofstream file(path);
    return static_cast<bool>(file << content << std::flush);
}

/* --disasm: diagnostic listing of one 16 KiB bank (not used by recompilation). */
inline int list_game_boy(const std::string& path, int requested_bank, size_t limit) {
    std::cout << "Loading ROM: " << path << std::endl;
    const auto cartridge = m0recomp::ROM::load(path);
    if (!cartridge->is_valid()) return fail(cartridge->error());
    m0recomp::print_rom_info(*cartridge);
    std::cout << "\nDisassembly:\n============\n";

    const auto bank = static_cast<m0recomp::BankId>(requested_bank < 0 ? 0 : requested_bank);
    if (bank >= cartridge->bank_count()) return 0;
    const unsigned start = bank ? 0x4000 : 0;
    size_t listed = 0;
    for (unsigned address = start; address < start + 0x4000;) {
        if (limit && listed++ == limit) break;
        const auto instruction = m0recomp::sm83::decode(*cartridge, static_cast<uint16_t>(address), bank);
        std::cout << instruction.disassemble() << "\n";
        address += instruction.length;
    }
    return 0;
}
