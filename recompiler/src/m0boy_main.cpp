// m0boy ROM [target]: drop a ROM, get a release and a source archive.
//
// One executable, no helper script: it finds the console from the file, looks
// for deepeel's coverage beside the ROM (or runs deepeel to make it), turns that
// coverage into what the generators read, runs m0recomp, builds the project for
// the target (the host PC by default) and writes
//   <out>/<name>-<target>-release.tar.gz   executable (or firmware) + README
//   <out>/<name>-<target>-source.tar.gz    generated C project + coverage used
// deepeel's map PNG is kept in <out>/ (and in the source archive).
#include <zlib.h>

#include "m0boy/m0recomp.h"
#ifdef M0BOY_HAVE_NEOGEO
extern "C" {
#include "neogeo_rom.h"
}
#endif
#ifdef M0BOY_HAVE_DEEPEEL
#include "deepeel.h"
#endif

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

[[noreturn]] void die(const std::string& m) { std::cerr << "m0boy: " << m << "\n"; std::exit(1); }
void say(const std::string& m) { std::cerr << "m0boy: " << m << std::endl; }

std::string quote(const std::string& s) { return s; }

// Runs argv (no shell). capture: stdout returned; otherwise stdout goes to /dev/null when quiet.
int run(const std::vector<std::string>& args, std::string* capture = nullptr, bool quiet = false) {
    std::string line;
    for (auto& a : args) line += (line.empty() ? "" : " ") + a;
    if (!capture) say(line);
    int pipefd[2] = {-1, -1};
    if (capture && pipe(pipefd) != 0) die("pipe failed");
    pid_t pid = fork();
    if (pid < 0) die("fork failed");
    if (pid == 0) {
        if (capture) { dup2(pipefd[1], 1); close(pipefd[0]); close(pipefd[1]); }
        else if (quiet) { int n = open("/dev/null", O_WRONLY); dup2(n, 1); }
        std::vector<char*> av;
        for (auto& a : args) av.push_back(const_cast<char*>(a.c_str()));
        av.push_back(nullptr);
        execvp(av[0], av.data());
        _exit(127);
    }
    if (capture) {
        close(pipefd[1]);
        char buf[4096]; ssize_t n;
        while ((n = read(pipefd[0], buf, sizeof buf)) > 0) capture->append(buf, (size_t)n);
        close(pipefd[0]);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128;
}
// Runs a library entry point (m0recomp_main, deepeel_main) in a forked child: the engines keep
// process-wide state and may call exit(), so each run is isolated; no executable is involved.
using EntryFn = int (*)(int, char**);
int run_fn(EntryFn fn, const std::string& label, std::vector<std::string> args, std::string* capture = nullptr) {
    args.insert(args.begin(), label);
    std::string line;
    for (auto& a : args) line += (line.empty() ? "" : " ") + a;
    if (!capture) say(line);
    int pipefd[2] = {-1, -1};
    if (capture && pipe(pipefd) != 0) die("pipe failed");
    fflush(nullptr);
    pid_t pid = fork();
    if (pid < 0) die("fork failed");
    if (pid == 0) {
        if (capture) { dup2(pipefd[1], 1); close(pipefd[0]); close(pipefd[1]); }
        std::vector<char*> av;
        for (auto& a : args) av.push_back(const_cast<char*>(a.c_str()));
        av.push_back(nullptr);
        int rc = fn((int)args.size(), av.data());
        fflush(nullptr);
        _exit(rc);
    }
    if (capture) {
        close(pipefd[1]);
        char buf[4096]; ssize_t n;
        while ((n = read(pipefd[0], buf, sizeof buf)) > 0) capture->append(buf, (size_t)n);
        close(pipefd[0]);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128;
}
int m0recomp_call(const std::vector<std::string>& a, std::string* capture = nullptr) {
    return run_fn(m0recomp_main, "m0recomp", a, capture);
}

void must(const std::vector<std::string>& args, bool quiet = false) {
    int rc = run(args, nullptr, quiet);
    if (rc) die("failed (" + std::to_string(rc) + "): " + args[0]);
}

fs::path self_dir() {
    std::error_code ec;
    fs::path p = fs::read_symlink("/proc/self/exe", ec);
    return ec ? fs::path(".") : p.parent_path();
}

bool executable(const fs::path& p) { return fs::is_regular_file(p) && access(p.c_str(), X_OK) == 0; }

fs::path find_tool(const char* name, const char* env) {
    if (const char* e = getenv(env)) if (executable(e)) return e;
    fs::path sib = self_dir() / name;
    if (executable(sib)) return sib;
    if (const char* path = getenv("PATH")) {
        std::stringstream ss(path); std::string d;
        while (std::getline(ss, d, ':')) if (!d.empty() && executable(fs::path(d) / name)) return fs::path(d) / name;
    }
    for (const char* rel : {"../memscan/build", "../deepeel/build"}) {
        fs::path p = self_dir() / "../.." / rel / name;   // <repo>/build/bin -> <repo>/..
        std::error_code ec;
        p = fs::weakly_canonical(p, ec);
        if (executable(p)) return p;
    }
    return {};
}

std::string lower(std::string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; }

std::string detect_system(const fs::path& rom, const std::string& forced) {
    if (!forced.empty()) return forced;
#ifdef M0BOY_HAVE_NEOGEO
    if (lower(rom.extension().string()) == ".zip" && ng_tophuntr_verify(rom.c_str()))
        return "neogeo";
#endif
    std::string out;
    m0recomp_call({rom.string(), "--info"}, &out);
    std::stringstream ss(out); std::string line;
    while (std::getline(ss, line)) if (line.rfind("system=", 0) == 0) return line.substr(7);
    die("cannot tell which console " + rom.filename().string() + " is for");
}

// ---- deepeel coverage -> m0boy profile (sg1000/gg/sms/msx) ----------------------------------------------

std::vector<uint8_t> read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}

// ROM indices (bank * 0x4000 + offset & 0x3FFF) inside a padding ramp: $FF x16+ or $00 x33+.
std::set<uint64_t> ramp_bytes(const std::vector<uint8_t>& rom) {
    std::set<uint64_t> out;
    size_t i = 0, n = rom.size();
    while (i < n) {
        size_t j = i; uint8_t v = rom[i];
        while (j < n && rom[j] == v) j++;
        if ((v == 0xFF && j - i >= 16) || (v == 0x00 && j - i >= 33)) for (size_t k = i; k < j; k++) out.insert(k);
        i = j;
    }
    return out;
}

/* Union of the partial coverage files named by `sources` (a file, or a
 * directory holding *.partial.cov), one line per address, written to `dst`.
 * Returns the number of addresses. */
size_t merge_partial(const std::vector<fs::path>& sources, const fs::path& dst) {
    /* every platform writes its recompiler's own format: the union of the
     * lines, in first-seen order so that a format's header stays on top */
    std::vector<std::string> lines;
    std::set<std::string> seen;
    size_t found = 0;
    auto take = [&](const fs::path& file) {
        std::ifstream f(file);
        std::string line;
        while (std::getline(f, line)) {
            if (line.empty() || !seen.insert(line).second) continue;
            if (line.rfind("# rom ", 0) == 0) found++;
            lines.push_back(line);
        }
    };
    for (const fs::path& source : sources) {
        std::error_code ec;
        if (fs::is_directory(source, ec)) {
            for (auto& entry : fs::directory_iterator(source, ec)) {
                const std::string file = entry.path().filename().string();
                if (file.size() > 12 && file.compare(file.size() - 12, 12, ".partial.cov") == 0)
                    take(entry.path());
            }
        } else if (fs::is_regular_file(source, ec)) take(source);
    }
    if (!found) return 0;
    std::ofstream out(dst);
    for (const std::string& line : lines) out << line << "\n";
    return found;
}

std::string bridge_profile(const std::string& sys, const fs::path& cov, const fs::path& rom, const fs::path& dst) {
    std::vector<uint8_t> image = read_file(rom);
    if (image.size() % 0x4000 == 512) image.erase(image.begin(), image.begin() + 512);
    std::set<uint64_t> ramps = ramp_bytes(image);
    const unsigned bank_shift = sys == "msx" ? 13 : 14;
    std::vector<std::string> body;
    std::vector<std::pair<uint64_t, uint32_t>> entries;
    size_t n = 0, dropped = 0;
    std::ifstream f(cov); std::string line;
    while (std::getline(f, line)) {
        std::istringstream in(line); std::string b, o, fl;
        if (!(in >> b >> o >> fl) || b[0] == '#') continue;
        unsigned bank = (unsigned)std::stoul(b, nullptr, 16), off = (unsigned)std::stoul(o, nullptr, 16);
        unsigned flags = (unsigned)std::stoul(fl, nullptr, 16);
        uint64_t hits = 1; in >> hits;
        if (!(flags & 1)) continue;
        if (ramps.count((uint64_t)bank << 14 | (off & 0x3FFF))) { dropped++; continue; }
        uint32_t loc = bank << 16 | off;
        char buf[48]; snprintf(buf, sizeof buf, "%06x %llu", loc, (unsigned long long)hits);
        body.push_back(buf);
        if (hits >= 8) entries.push_back({hits, loc});
        n++;
    }
    std::stable_sort(entries.begin(), entries.end(), [](auto& a, auto& b) { return a > b; });
    std::ofstream o(dst);
    o << "# m0boy." << sys << ".coverage.v2\n# bank-shift " << bank_shift << "\n# frames 600\n";
    std::set<uint32_t> seen; size_t seeds = 0;
    for (size_t i = 0; i < entries.size() && i < 5000; i++)
        if (seen.insert(entries[i].second).second) {
            char buf[32]; snprintf(buf, sizeof buf, "# entry %06x\n", entries[i].second);
            o << buf; seeds++;
        }
    for (auto& l : body) o << l << "\n";
    return std::to_string(n) + " executed pcs, " + std::to_string(seeds) + " entry seeds, " + std::to_string(dropped) + " padding-ramp heads dropped";
}

// ---- deepeel's map PNG: the embedded "deepeel_map" chunk (zTXt) ------------------------------------------

bool png_map(const fs::path& png, std::string& text) {
    std::vector<uint8_t> b = read_file(png);
    if (b.size() < 8) return false;
    size_t i = 8;
    while (i + 12 <= b.size()) {
        uint32_t n = (uint32_t)b[i] << 24 | b[i + 1] << 16 | b[i + 2] << 8 | b[i + 3];
        std::string type((const char*)&b[i + 4], 4);
        if (i + 12 + n > b.size()) break;
        if (type == "zTXt" && n > 13 && !strcmp((const char*)&b[i + 8], "deepeel_map")) {
            size_t k = 8 + strlen("deepeel_map") + 2;   // keyword, NUL, method
            uLongf cap = 1u << 24;
            std::string out(cap, 0);
            if (uncompress((Bytef*)out.data(), &cap, &b[i + k], (uLong)(n + 8 - k)) != Z_OK) return false;
            out.resize(cap); text = out; return true;
        }
        i += 12 + n;
    }
    return false;
}

// deepeel's text map (CPU-view addresses) -> physical-bank offsets (16 KiB, 0-3FFF), code classes only.
void physical_map(const std::string& raw, const fs::path& dst) {
    std::ofstream o(dst);
    o << "# physical-bank offset-start offset-end class\n";
    std::stringstream ss(raw); std::string line;
    while (std::getline(ss, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream in(line); std::string b, l, h, k;
        if (!(in >> b >> l >> h >> k) || k.rfind("code-", 0) != 0) continue;
        unsigned bank = (unsigned)std::stoul(b, nullptr, 16);
        unsigned lo = (unsigned)std::stoul(l, nullptr, 16), hi = (unsigned)std::stoul(h, nullptr, 16);
        while (lo <= hi) {
            unsigned end = std::min(hi, lo | 0x3fffu);
            char buf[96]; snprintf(buf, sizeof buf, "%x %x %x %s\n", bank, lo & 0x3fff, end & 0x3fff, k.c_str());
            o << buf; lo = end + 1;
        }
    }
}

// ---- tar.gz -----------------------------------------------------------------------------------------------

struct Tar {
    gzFile gz;
    explicit Tar(const fs::path& p) { gz = gzopen(p.c_str(), "wb9"); if (!gz) die("cannot write " + p.string()); }
    void header(const std::string& name, uint64_t size, char type, unsigned mode) {
        char h[512] = {0};
        std::string pre, nm = name;
        if (nm.size() > 100) {   // ustar prefix split at a '/'
            size_t cut = nm.rfind('/', 155);
            while (cut != std::string::npos && nm.size() - cut - 1 > 100) cut = nm.rfind('/', cut - 1);
            if (cut == std::string::npos || cut == 0) return;
            pre = nm.substr(0, cut); nm = nm.substr(cut + 1);
        }
        memcpy(h, nm.data(), std::min<size_t>(nm.size(), 100));
        snprintf(h + 100, 8, "%07o", mode); snprintf(h + 108, 8, "%07o", 0); snprintf(h + 116, 8, "%07o", 0);
        snprintf(h + 124, 12, "%011llo", (unsigned long long)size);
        snprintf(h + 136, 12, "%011llo", (unsigned long long)0);
        memset(h + 148, ' ', 8); h[156] = type; memcpy(h + 257, "ustar", 5); memcpy(h + 263, "00", 2);
        memcpy(h + 345, pre.data(), std::min<size_t>(pre.size(), 155));
        unsigned sum = 0; for (char c : h) sum += (unsigned char)c;
        snprintf(h + 148, 8, "%06o", sum); h[154] = 0; h[155] = ' ';
        gzwrite(gz, h, 512);
    }
    void add(const fs::path& src, const std::string& arc) {
        if (fs::is_directory(src)) {
            header(arc + "/", 0, '5', 0755);
            std::vector<fs::path> kids;
            for (auto& e : fs::directory_iterator(src)) kids.push_back(e.path());
            std::sort(kids.begin(), kids.end());
            for (auto& k : kids) {
                std::string nm = k.filename().string();
                if (nm == "build" || nm == ".pio") continue;   // build trees are not sources
                add(k, arc + "/" + nm);
            }
        } else if (fs::is_regular_file(src)) {
            std::vector<uint8_t> d = read_file(src);
            header(arc, d.size(), '0', executable(src) ? 0755 : 0644);
            if (!d.empty()) gzwrite(gz, d.data(), (unsigned)d.size());
            size_t pad = (512 - d.size() % 512) % 512;
            char z[512] = {0};
            if (pad) gzwrite(gz, z, (unsigned)pad);
        }
    }
    ~Tar() { char z[1024] = {0}; gzwrite(gz, z, 1024); gzclose(gz); }
};

void make_tar(const fs::path& out, const std::vector<std::pair<fs::path, std::string>>& items) {
    { Tar t(out); for (auto& [s, a] : items) t.add(s, a); }
    say("wrote " + out.string() + " (" + std::to_string(fs::file_size(out) / 1024) + " KiB)");
}

void usage() {
    std::cerr << "usage: m0boy ROM [target] [--out DIR] [--jobs N] [--no-deepeel] [--deepeel-dir DIR] [--pgo] [--system S] [--run] [-- m0recomp options]\n"
                 "  target: pc (default: this machine), meta, pokitto, espboy, odroid, aka\n"
                 "  writes <ROM stem>.m0boy/<name>-<target>-release.tar.gz and -source.tar.gz\n"
                 "  --run starts the GP32 or Saturn emulator after building it\n"
                 "  m0boy TOPHUNTR.ZIP --run [--bios FILE] [-- --frames N --ppm FILE]\n";
}

}  // namespace

int main(int argc, char** argv) {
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
        else if (a == "--run") run_after = true;
        else if (a == "-h" || a == "--help") { usage(); return 0; }
        else if (a.rfind("--", 0) == 0) extra.push_back(a);
        else if (rom_arg.empty()) rom_arg = a;
        else if (target.empty()) target = a;
        else extra.push_back(a);
    }
    if (rom_arg.empty()) { usage(); return 2; }
    fs::path rom = fs::absolute(rom_arg);
    if (!fs::is_regular_file(rom)) die(rom.string() + ": no such file");
    if (jobs == 0) jobs = std::max(1u, std::thread::hardware_concurrency() > 1 ? std::thread::hardware_concurrency() - 1 : 1);
    std::string system = detect_system(rom, forced);
    if (target.empty()) target = "pc";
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
    if (run_after && system != "gp32" && system != "saturn")
        die("--run is currently available for GP32 and Saturn");
    std::string name = rom.stem().string();
    fs::path out = out_arg.empty()
        ? (system == "gp32" ? fs::absolute("output") : rom.parent_path()) / (name + ".m0boy")
        : fs::absolute(out_arg);
    fs::create_directories(out);
    say(rom.filename().string() + ": " + system + " -> " + target);

    if (system == "saturn") {
        const fs::path project = out / "project";
        std::vector<std::string> args = {rom.string(), "--system", system, "--target", target,
                                         "-o", project.string()};
        if (std::find(extra.begin(), extra.end(), "--coverage") == extra.end()) {
            fs::path profile = rom.parent_path() / (name + ".sh2");
            if (!fs::is_regular_file(profile)) profile = out / (name + ".sh2");
            if (fs::is_regular_file(profile)) {
                args.insert(args.end(), {"--coverage", profile.string()});
            } else if (!no_deepeel) {
                std::vector<std::string> coverage = {"saturn", "explore", rom.string(), "--jobs",
                    std::to_string(jobs), "--max-total", "1000000", "--sh2-coverage", profile.string()};
#ifdef M0BOY_HAVE_DEEPEEL
                const int rc = run_fn(deepeel_main, "deepeel", coverage);
#else
                const auto deepeel = find_tool("deepeel", "DEEPEEL");
                int rc = 0;
                if (!deepeel.empty()) {
                    coverage.insert(coverage.begin(), deepeel.string());
                    rc = run(coverage);
                }
#endif
                if (rc) die("deepeel failed (" + std::to_string(rc) + ")");
                if (fs::is_regular_file(profile)) args.insert(args.end(), {"--coverage", profile.string()});
            }
        }
        args.insert(args.end(), extra.begin(), extra.end());
        if (int rc = m0recomp_call(args)) die("m0recomp failed (" + std::to_string(rc) + ")");
        const fs::path build = project / "build";
        std::vector<std::string> configure = {"cmake", "-G", "Ninja", "-S", project.string(),
                                              "-B", build.string(), "-DCMAKE_BUILD_TYPE=Release"};
        const bool pc = target == "pc";
        if (pc) {
            const char* source_dir = getenv("DEEPEEL_SOURCE_DIR");
            configure.push_back(std::string("-DDEEPEEL_SOURCE_DIR=") +
                                (source_dir ? source_dir : M0BOY_DEEPEEL_SOURCE_DIR));
        }
        must(configure, true);
        must({"cmake", "--build", build.string(), "-j", std::to_string(jobs)}, true);
        const fs::path runner = build / (pc ? "deepeel/deepeel" : "saturn_host");
        if (run_after) {
            if (pc) must({runner.string(), "saturn", "play", rom.string()}, true);
            else must({runner.string(), rom.string()}, true);
        } else say("Saturn emulator built at " + runner.string());
        return 0;
    }

    if (system == "gp32") {
        const fs::path project = out / "project";
        std::vector<std::string> args = {rom.string(), "--system", system, "--target", target,
                                         "-o", project.string()};
        args.insert(args.end(), extra.begin(), extra.end());
        if (int rc = m0recomp_call(args)) die("m0recomp failed (" + std::to_string(rc) + ")");
        const fs::path build = project / "build";
        must({"cmake", "-G", "Ninja", "-S", project.string(), "-B", build.string(),
              "-DCMAKE_BUILD_TYPE=Release"}, true);
        must({"cmake", "--build", build.string(), "-j", std::to_string(jobs)}, true);
        const std::string run_target = target == "pc" ? "run" : "run_headless";
        if (run_after) must({"cmake", "--build", build.string(), "--target", run_target}, true);
        else say("Run the GP32 emulator with ninja -C " + build.string() + " " + run_target);
        return 0;
    }

    // coverage: beside the ROM, else deepeel makes it
    auto locate = [&](const fs::path& dir, fs::path& cov, fs::path& png, fs::path& rt) {
        cov = dir / (name + ".cov");
        if (!fs::is_regular_file(cov)) { cov.clear(); return false; }
        png = dir / (name + ".map.png"); if (!fs::is_regular_file(png)) png.clear();
        rt = dir / (name + ".rtcode"); if (!fs::is_regular_file(rt)) rt.clear();
        return true;
    };
    fs::path cov, png, rt;
    fs::path ddir = deepeel_dir.empty() ? rom.parent_path() / (name + ".deepeel") : fs::absolute(deepeel_dir);
    bool have = locate(ddir, cov, png, rt) || locate(rom.parent_path(), cov, png, rt);
    static const std::set<std::string> covered = {"gameboy", "nes", "pce", "megadrive", "sg1000", "gg", "sms", "msx", "ngp"};
    if (have) say("coverage found: " + cov.string());
    else if (!no_deepeel && covered.count(system)) {
        std::vector<std::string> dargs = {rom.string(), "--out", ddir.string(), "--jobs", std::to_string(jobs)};
        int rc = -1;
#ifdef M0BOY_HAVE_DEEPEEL
        say("no coverage beside the ROM: running deepeel (built in) into " + ddir.string() + "/");
        rc = run_fn(deepeel_main, "deepeel", dargs);
#else
        fs::path deepeel = find_tool("deepeel", "DEEPEEL");
        if (!deepeel.empty()) {
            say("no coverage beside the ROM: running deepeel into " + ddir.string() + "/");
            dargs.insert(dargs.begin(), deepeel.string());
            rc = run(dargs);
        } else say("no coverage beside the ROM and no deepeel available (build with DEEPEEL_DIR or set DEEPEEL=/path): static walk only");
#endif
        if (rc > 0) die("deepeel failed (" + std::to_string(rc) + ")");
        if (rc == 0) have = locate(ddir, cov, png, rt);
    }

    // What earlier binaries of this game had to interpret (m0_partial_cov.h),
    // gathered before their directories are replaced.
    const fs::path partial = out / (name + ".partial.cov");
    const size_t discovered = merge_partial(
        {partial, rom.parent_path() / (name + ".partial.cov"), ddir / (name + ".partial.cov"),
         out / (name + "-" + target + "-release"), out / "project" / "build"},
        partial);

    fs::path project = out / "project";
    std::error_code ec;
    fs::remove_all(project, ec);
    std::string prefix = lower(name).substr(0, 24);
    for (auto& c : prefix) if (!isalnum((unsigned char)c)) c = '_';
    if (prefix.empty()) prefix = "game";
    std::vector<std::string> gen = {rom.string(), "--system", system, "--target", target,
                                    "--output-prefix", prefix, "-o", project.string(), "-j", std::to_string(jobs)};
    if (!png.empty()) { std::error_code e2; fs::copy_file(png, out / png.filename(), fs::copy_options::overwrite_existing, e2); }
    if (have && (system == "sg1000" || system == "gg" || system == "sms" || system == "msx")) {
        fs::path profile = out / (name + ".m0boy.cov");
        say(profile.string() + ": " + bridge_profile(system, cov, rom, profile));
        gen.insert(gen.end(), {"--coverage", profile.string()});
        std::string raw;
        if (!png.empty() && system != "msx" && png_map(png, raw)) {
            fs::path mp = out / (name + ".map");
            physical_map(raw, mp);
            gen.insert(gen.end(), {"--coverage-map", mp.string()});
        }
    } else if (have && system == "megadrive") {
        // deepeel's instruction starts (natural and forced both are code) seed the 68000 walk: one even PC per line
        fs::path profile = out / (name + ".m0boy.cov");
        fs::path js = cov; js.replace_extension(".json");
        std::ifstream jf(js); std::string text((std::istreambuf_iterator<char>(jf)), std::istreambuf_iterator<char>());
        size_t at = text.find("\"instruction_starts\""), n = 0;
        std::ofstream po(profile);
        for (size_t p = at; at != std::string::npos && (p = text.find("\"index\"", p)) != std::string::npos; ) {
            p += 7; while (p < text.size() && (text[p] == ' ' || text[p] == ':')) p++;
            unsigned long v = strtoul(text.c_str() + p, nullptr, 10);
            if (!(v & 1ul) && v + 1 < fs::file_size(rom)) { po << std::hex << v << "\n"; n++; }
        }
        say(profile.string() + ": " + std::to_string(n) + " instruction starts from deepeel");
        if (n) gen.insert(gen.end(), {"--coverage", profile.string()});
    } else if (system == "gameboy") {
        gen.push_back("--meta-static");
        if (!rt.empty()) gen.insert(gen.end(), {"--rtcode", rt.string()});
    } else if (system == "nes" || system == "pce") {
        gen.push_back("--meta-static");
    } else if (have && system == "ngp") {
        // the projects still interpret (the TLCS-900H emitter follows): deepeel's
        // coverage rides beside the ROM (cov + map PNG + rtcode) for the reports
        say(cov.string() + ": " + std::to_string(fs::file_size(cov)) + " bytes of coverage kept beside the ROM");
    }
    if (discovered) {
        say(partial.string() + ": " + std::to_string(discovered) + " instructions found by earlier binaries");
        gen.insert(gen.end(), {"--coverage", partial.string()});
    }
    gen.insert(gen.end(), extra.begin(), extra.end());
    if (int rc = m0recomp_call(gen)) die("m0recomp failed (" + std::to_string(rc) + ")");

    fs::path rel = out / (name + "-" + target + "-release");
    fs::remove_all(rel, ec);
    fs::create_directories(rel);
    bool shipped = false;
    if (target == "pc" && fs::is_regular_file(project / "CMakeLists.txt")) {
        fs::path b = project / "build";
        must({"cmake", "-S", project.string(), "-B", b.string(), "-DCMAKE_BUILD_TYPE=Release",
              "-DM0BOY_PGO=off"}, true);
        must({"cmake", "--build", b.string(), "-j", std::to_string(jobs)}, true);
        auto programs = [&b]() {
            std::vector<fs::path> found;
            for (auto& e : fs::directory_iterator(b))
                if (e.is_regular_file() && executable(e.path()) && (e.path().extension() == "" || e.path().extension() == ".exe"))
                    found.push_back(e.path());
            return found;
        };
        if (pgo) {
            const auto built = programs();
            const fs::path script = project / "m0boy_pgo.cmake";
            if (built.size() == 1 && fs::is_regular_file(script)) {
                // The game itself is the training run, headless, for 3600 frames.  The
                // windows built on pc_hw.c are bounded by M0_FRAMES, the others by
                // --frames; an unbounded one would never end.
                setenv("SDL_VIDEODRIVER", "dummy", 1);
                setenv("SDL_AUDIODRIVER", "dummy", 1);
                bool shared_hw = false;
                for (auto& e : fs::recursive_directory_iterator(project))
                    if (e.path().filename() == "pc_hw.c") shared_hw = true;
                std::string train = built[0].filename().string();
                // With deepeel's snapshots the training starts from all over the
                // game (m0_train.h), as deep as the exploration went.
                std::vector<std::string> states;
                std::error_code walk;
                if (system == "gameboy" || system == "nes")
                    for (fs::recursive_directory_iterator it(ddir / "data", walk), end; !walk && it != end; it.increment(walk))
                        if (it->path().extension() == ".state" && it->path().parent_path().filename() == "snaps")
                            states.push_back(it->path().string());
                if (!states.empty()) {
                    std::sort(states.begin(), states.end());
                    const size_t most = 600, step = states.size() > most ? states.size() / most : 1;
                    const fs::path list = out / "pgo.states";
                    std::ofstream lf(list);
                    size_t used = 0;
                    for (size_t i = 0; i < states.size() && used < most; i += step, used++) lf << states[i] << '\n';
                    say("pgo: training from " + std::to_string(used) + " of deepeel's " + std::to_string(states.size()) + " snapshots");
                    setenv("M0_TRAIN_STATES", list.c_str(), 1);
                }
                if (shared_hw) {
                    if (states.empty()) setenv("M0_FRAMES", "3600", 0);
                    setenv("M0_TURBO", "1", 1);
                } else train += ";--frames;3600";
                must({"cmake", "-DTRAIN=" + train, "-DOUT=" + b.string(),
                      "-DJOBS=" + std::to_string(jobs), "-P", script.string()});
            } else say("warning: --pgo: this project has no single program to train; built without a profile");
        }
        for (const auto& program : programs()) {
            fs::copy_file(program, rel / program.filename(), fs::copy_options::overwrite_existing); shipped = true;
        }
    } else if (target != "pc") {
        for (auto& e : fs::recursive_directory_iterator(project)) {
            std::string fn = e.path().filename().string(), full = e.path().string();
            if (e.is_regular_file() && (fn == "firmware.bin" || fn == "firmware.elf") && full.find("/src/") == std::string::npos) {
                fs::copy_file(e.path(), rel / fn, fs::copy_options::overwrite_existing); shipped = true;
            }
        }
    }
    if (pgo && target != "pc") say("warning: --pgo only applies to the pc target: a profile recorded here does not fit another compiler");
    if (!shipped) say("warning: no binary or firmware was produced for " + target + "; the project is in the source archive");
    if (!png.empty()) fs::copy_file(png, rel / png.filename(), fs::copy_options::overwrite_existing, ec);
    std::ofstream(rel / "README.txt") << name << " - " << system << " recompiled for " << target << " by m0boy\n"
        << "coverage: " << (have ? cov.filename().string() : std::string("none (static walk)")) << "\n"
        << "Controls and options: the in-game menu; states and saves go beside the executable.\n"
        << "Counts printed by the tools are observations of this build, not hardware measurements.\n";

    make_tar(out / (name + "-" + target + "-release.tar.gz"), {{rel, name + "-" + target + "-release"}});
    std::string root = name + "-" + target + "-source";
    std::vector<std::pair<fs::path, std::string>> items = {{project, root + "/project"}};
    if (have) items.push_back({cov, root + "/coverage/" + cov.filename().string()});
    if (!png.empty()) items.push_back({png, root + "/coverage/" + png.filename().string()});
    make_tar(out / (name + "-" + target + "-source.tar.gz"), items);
    say("done: " + out.string());
    return 0;
}
