// m0boy ROM plays it (libm0boy_player).
// m0boy ROM target: drop a ROM, get a release and a source archive.
//
// Building is the front end of libm0recomp (m0boy/build.h): it runs deepeel when
// the ROM has no coverage yet, builds, and with --run starts what it built.  It writes
//   <out>/<name>-<target>-release.tar.gz   executable (or firmware) + README
//   <out>/<name>-<target>-source.tar.gz    generated C project + coverage used
// deepeel's map PNG is kept in <out>/ (and in the source archive).
#include "proc.h"
#include "driver.h"
#ifdef M0BOY_HAVE_PLAYER
#include "m0boy/play.h"
#endif
#ifdef M0BOY_HAVE_NEOGEO
extern "C" {
#include "neogeo_rom.h"
}
#endif

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <thread>

using namespace m0build;

namespace {

void usage() {
    std::cerr << "usage: m0boy ROM [--frames N] [--ppm FILE] [--input FILE] [--load-state FILE] [--save-state FILE]\n"
                 "      plays a Game Boy (Color), NES, PC Engine, Neo Geo Pocket, Game Gear,\n"
                 "      Master System, SG-1000, MSX (1), Super NES, WonderSwan, Mega Drive or\n"
                 "      Neo Geo (MAME zip) ROM\n"
                 "  to recompile a game for this machine: deepeel ROM\n"
                 "  m0boy ROM target [--out DIR] [--jobs N] [--no-deepeel] [--deepeel-dir DIR] [--pgo] [--suspect-max PCT] [--system S] [--run] [-- m0recomp options]\n"
                 "      builds for a target: pc, meta, pokitto, espboy, odroid, aka\n"
                 "      writes <ROM stem>.m0boy/<name>-<target>-release.tar.gz and -source.tar.gz\n"
                 "      --run starts the GP32, GBA or Saturn emulator after building it\n"
                 "  m0boy TOPHUNTR.ZIP --run [--bios FILE] [-- --frames N --ppm FILE]\n";
}

void explore(const M0BuildInfo& info, const fs::path& rom, unsigned jobs) {
    const std::string system = info.system, jobs_s = std::to_string(jobs);
    std::vector<std::string> args;
    if (system == "saturn")
        args = {"saturn", "explore", rom.string(), "--jobs", jobs_s, "--max-total", "1000000",
                "--sh2-coverage", (fs::path(info.out) / (std::string(info.name) + ".sh2")).string()};
    else
        args = {rom.string(), "--out", info.coverage_dir, "--jobs", jobs_s};
    const fs::path deepeel = find_tool("deepeel", "DEEPEEL");
    if (deepeel.empty()) {
        say("no coverage beside the ROM and no deepeel available (set DEEPEEL=/path): static walk only");
        return;
    }
    say("no coverage beside the ROM: running deepeel");
    args.insert(args.begin(), deepeel.string());
    if (int rc = run(args)) die("deepeel failed (" + std::to_string(rc) + ")");
}

#ifdef M0BOY_HAVE_PLAYER
// A ROM alone, or with the player's own options, is played.
bool wants_play(int argc, char** argv) {
    unsigned roms = 0;
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        if ((a == "--frames" || a == "--ppm" || a == "--input" || a == "--load-state" || a == "--save-state") &&
            i + 1 < argc) i++;
        else if (a.rfind("-", 0) == 0) return false;
        else roms++;
    }
    return roms == 1;
}
#endif

int front(int argc, char** argv) {
#ifdef M0BOY_HAVE_PLAYER
    if (wants_play(argc, argv)) return m0boy_play(argc, argv);
#endif
    std::string rom_arg, target, out_arg, forced, bios, deepeel_dir;
    unsigned jobs = 0; bool no_deepeel = false, pgo = false;
    std::vector<std::string> extra;
    bool passthru = false;
    bool run_after = false;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (passthru) extra.push_back(a);
        else if (a == "--") passthru = true;
        else if (a == "--out" && i + 1 < argc) out_arg = argv[++i];
        else if (a == "--jobs" && i + 1 < argc) jobs = (unsigned)atoi(argv[++i]);
        else if (a == "--system" && i + 1 < argc) forced = argv[++i];
        else if (a == "--bios" && i + 1 < argc) bios = argv[++i];
        else if (a == "--no-deepeel") no_deepeel = true;
        else if (a == "--deepeel-dir" && i + 1 < argc) deepeel_dir = argv[++i];
        else if (a == "--pgo") pgo = true;
        else if (a == "--suspect-max" && i + 1 < argc) setenv("M0_SUSPECT_MAX", argv[++i], 1);
        else if (a == "--run") run_after = true;
        else if (a == "-h" || a == "--help") { usage(); return 0; }
        else if (a.rfind("--", 0) == 0) extra.push_back(a);
        else if (rom_arg.empty()) rom_arg = a;
        else if (target.empty()) target = a;
        else extra.push_back(a);
    }
    if (rom_arg.empty()) { usage(); return 2; }
    const fs::path rom = fs::absolute(rom_arg);
    if (jobs == 0) jobs = std::max(1u, std::thread::hardware_concurrency() > 1 ? std::thread::hardware_concurrency() - 1 : 1);
    if (target.empty()) target = "pc";

    std::vector<const char*> options;
    for (const auto& e : extra) options.push_back(e.c_str());
    options.push_back(nullptr);
    M0BuildRequest rq{};
    rq.rom = rom.c_str();
    rq.system = forced.empty() ? nullptr : forced.c_str();
    rq.target = target.c_str();
    rq.coverage_dir = deepeel_dir.empty() ? nullptr : deepeel_dir.c_str();
    rq.out = out_arg.empty() ? nullptr : out_arg.c_str();
    rq.jobs = jobs;
    rq.pgo = pgo;
    rq.extra = options.data();
    auto info = std::make_unique<M0BuildInfo>();
    if (m0recomp_inspect(&rq, info.get())) return 1;
    const std::string system = info->system;

    if (system == "neogeo") {
        if (target != "pc") die("Neo Geo requires the pc target");
        if (!run_after) die("use --run to launch the Neo Geo runtime");
        const auto host = find_tool("neogeo_host", "NEOGEO_HOST");
        if (host.empty()) die("neogeo_host executable is missing");
        const auto bios_path = bios.empty() ? rom.parent_path() / "neogeo.zip" : fs::absolute(bios);
        std::vector<std::string> args = {host.string(), rom.string(), bios_path.string(), "--play"};
        args.insert(args.end(), extra.begin(), extra.end());
        return run(args);
    }
    if (!bios.empty()) die("--bios applies to Neo Geo");
    if (run_after && system != "gp32" && system != "gba" && system != "saturn")
        die("--run is currently available for GP32, GBA and Saturn");
    const bool given = std::find(extra.begin(), extra.end(), "--coverage") != extra.end();
    if (info->needs_coverage && !no_deepeel && !(system == "saturn" && given)) explore(*info, rom, jobs);

    auto result = std::make_unique<M0BuildResult>();
    if (m0recomp_build(&rq, result.get())) return 1;
    const std::string build = result->build_dir, program = result->program;
    int rc = 0;
    if (system == "saturn") {
        if (!run_after) say("Saturn emulator built at " + program);
        else if (target == "pc") rc = run({program, "saturn", "play", rom.string()});
        else rc = run({program, rom.string()});
    } else if (system == "gba") {
        // the cartridge sits beside the program (run.sh holds the command)
        const std::filesystem::path player = program;
        const std::string cart = rom.filename().string();
        if (run_after) {
            m0proc::Spec spec;
            spec.argv = {player.string(), cart};
            if (target == "pc") spec.argv.push_back("--play");
            spec.cwd = player.parent_path().string();
            rc = m0proc::run(spec);
        } else say("Run the GBA emulator: " + player.string() + " " + cart + " --play");
    } else if (system == "gp32") {
        // the player and the application sit together in the release directory (run.sh holds the command)
        const std::filesystem::path player = program;
        std::string app;
        for (const auto& e : std::filesystem::directory_iterator(player.parent_path()))
            if (e.path().stem() == "app") app = e.path().filename().string();
        if (run_after) {
            m0proc::Spec spec;
            spec.argv = {player.string(), "--hle", app, "--eeprom", "gp32.eeprom"};
            spec.cwd = player.parent_path().string();
            rc = m0proc::run(spec);
        } else say("Run the GP32 emulator: " + player.string() + " --hle " + app + " --eeprom gp32.eeprom");
    }
    return rc;
}

}  // namespace

int main(int argc, char** argv) {
    if (const int child = m0recomp_child(argc, argv); child >= 0) return child;   // started by m0proc::run_in_child
    try { return front(argc, argv); }
    catch (const std::exception& e) { std::cerr << "m0boy: " << e.what() << std::endl; return 1; }
}
