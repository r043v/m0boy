// m0recomp_build: ROM + coverage directory -> generated project -> binary, release and
// source archives.  It never runs the explorer: the caller provides the coverage.
#include <zlib.h>

#include "direct_build.h"
#include "driver.h"
#include "m0boy/deepeel_cov.h"
#include "m0boy/m0recomp.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>

#include "proc.h"

namespace m0build {

[[noreturn]] void die(const std::string& m) { throw std::runtime_error(m); }
void say(const std::string& m) { std::cerr << "m0boy: " << m << std::endl; }

// Runs argv (no shell). capture: stdout returned; otherwise stdout goes to /dev/null when quiet.
int run(const std::vector<std::string>& args, std::string* capture, bool quiet) {
    std::string line;
    for (auto& a : args) line += (line.empty() ? "" : " ") + a;
    if (!capture) say(line);
    m0proc::Spec spec;
    spec.argv = args;
    spec.quiet = quiet && !capture;
    return m0proc::run(spec, capture);
}
// Runs a library entry point (m0recomp_main) in a process of its own: the generators keep
// process-wide state and may call exit(), so each run is isolated.
static int run_fn(int (*fn)(int, char**), const std::string& label, std::vector<std::string> args, std::string* capture) {
    std::string line = label;
    for (auto& a : args) line += " " + a;
    if (!capture) say(line);
    return m0proc::run_in_child(fn, label, args, capture);
}
static int m0recomp_call(const std::vector<std::string>& a, std::string* capture = nullptr) {
    return run_fn(m0recomp_main, "m0recomp", a, capture);
}

static void must(const std::vector<std::string>& args, bool quiet = false) {
    int rc = run(args, nullptr, quiet);
    if (rc) die("failed (" + std::to_string(rc) + "): " + args[0]);
}

static fs::path self_dir() { return m0proc::self_dir(); }

bool executable(const fs::path& p) { return m0proc::runnable(p); }

fs::path find_tool(const char* name, const char* env) {
    if (const char* e = getenv(env)) if (executable(e)) return e;
    fs::path sib = self_dir() / m0proc::exe_name(name);
    if (executable(sib)) return sib;
    if (fs::path p = m0proc::on_path(name); !p.empty()) return p;
    for (const char* rel : {"../memscan/build", "../deepeel/build"}) {
        fs::path p = self_dir() / "../.." / rel / m0proc::exe_name(name);   // <repo>/build/bin -> <repo>/..
        std::error_code ec;
        p = fs::weakly_canonical(p, ec);
        if (executable(p)) return p;
    }
    return {};
}

std::string lower(std::string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; }

std::string detect_system(const fs::path& rom, const std::string& forced) {
    if (!forced.empty()) return forced;
    std::string out;
    m0recomp_call({rom.string(), "--info"}, &out);
    std::stringstream ss(out); std::string line;
    while (std::getline(ss, line)) if (line.rfind("system=", 0) == 0) return line.substr(7);
    die("cannot tell which console " + rom.filename().string() + " is for");
}

std::vector<uint8_t> read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}

/* How much suspect code a build takes, in percent of the proven code:
 * M0_SUSPECT_MAX (m0boy --suspect-max), 10 by default.  Suspect code comes from
 * paths deepeel forced; most of it is code not reached yet and costs nothing
 * but size, but an explorer that wandered into data could drown the game. */
unsigned suspect_max() {
    const char* s = std::getenv("M0_SUSPECT_MAX");
    return s && *s ? (unsigned)std::strtoul(s, nullptr, 10) : 10u;
}

/* What deepeel's own coverage says of each ROM offset: how often it ran on a
 * played path (its heat), and whether a natural path read it as data. */
struct Played { std::map<unsigned long, unsigned long long> heat; std::set<unsigned long> data; };
Played played_offsets(const fs::path& cov) {
    Played p;
    std::ifstream f(cov);
    m0boy::deepeel::each_cov_line(f, [&](const m0boy::deepeel::CovLine& l) {
        if (l.flags & m0boy::deepeel::kData) p.data.insert(l.at());
        else if (l.played() && (l.flags & m0boy::deepeel::kExecuted)) p.heat[l.at()] += l.hits;
    });
    return p;
}

/* deepeel's coverage as the build takes it, whatever the platform: all the
 * proven bytes, and the suspect ones up to suspect_max(), those never read as
 * data first.  `cov` itself when everything fits, else a trimmed copy in `dst`. */
fs::path capped_cov(const fs::path& cov, const fs::path& dst) {
    using namespace m0boy::deepeel;
    size_t proven = 0, suspect = 0;
    std::ifstream f(cov);
    each_cov_line(f, [&](const CovLine& l) {
        if (l.flags & kSuspect) suspect += l.run;
        else if (l.flags & (kExecuted | kSpeculative)) proven += l.run;
    });
    const size_t room = proven * suspect_max() / 100;
    if (suspect <= room) return cov;
    size_t as_code = 0;
    f.clear(); f.seekg(0);
    each_cov_line(f, [&](const CovLine& l) { if ((l.flags & kSuspect) && !(l.flags & kData)) as_code += l.run; });
    size_t left_code = std::min(room, as_code), left_data = room - left_code, kept = 0;
    f.clear(); f.seekg(0);
    std::ofstream out(dst);
    std::string line;
    while (std::getline(f, line)) {
        CovLine l;
        if (parse_cov_line(line, l) && (l.flags & kSuspect)) {
            size_t& left = l.flags & kData ? left_data : left_code;
            if (left < l.run) continue;
            left -= l.run;
            kept += l.run;
        }
        out << line << "\n";
    }
    say("suspect code over the " + std::to_string(suspect_max()) + " % limit (--suspect-max): " +
        std::to_string(kept) + " of " + std::to_string(suspect) + " bytes taken");
    return dst;
}

/* The executions of a context line ("... COUNT [d]"): where they are written. */
std::pair<size_t, size_t> count_field(const std::string& line) {
    size_t end = line.size();
    if (end > 2 && line.compare(end - 2, 2, " d") == 0) end -= 2;
    const size_t space = line.rfind(' ', end - 1);
    const size_t start = space == std::string::npos ? end : space + 1;
    return {start, end - start};
}
/* The same for a deepeel v1 line: the fourth field is the hit count. */
std::pair<size_t, size_t> count_field_v1(const std::string& line) {
    size_t i = 0;
    for (int f = 0; f < 4; f++) {
        while (i < line.size() && line[i] == ' ') i++;
        const size_t start = i;
        while (i < line.size() && line[i] != ' ') i++;
        if (f == 3) return {start, i - start};
    }
    return {line.size(), 0};
}

/* Union of the partial coverage files named by `sources` (a file, or a
 * directory holding *.partial.cov) written to `dst`, one record per line: a
 * deepeel v1 line, then its metadata line ("# rom OFFSET" or "# ram ADDRESS").
 * Every proven record, then the suspect ones up to suspect_max(), those never
 * read as data first.  A line takes its heat from deepeel's coverage: the
 * generators rank code by it. */
struct Merged { size_t proven = 0, suspect = 0, left_out = 0; };
Merged merge_partial(const std::vector<fs::path>& sources, const fs::path& dst, const fs::path& cov) {
    /* the union of the lines, in first-seen order so the v1 header stays on top */
    struct Record { std::string line, meta; bool proven, v1; unsigned long long count; };
    std::vector<std::string> headers;
    std::vector<Record> records;
    std::set<std::string> seen_headers;
    std::map<std::string, size_t> known;
    auto take = [&](const fs::path& file) {
        std::ifstream f(file);
        std::string line, pending;
        bool file_v1 = false;
        auto add = [&](const std::string& meta, bool proven) {
            /* every record owns a "# rom" or "# ram" line: one without it was
             * cut by a concurrent write, and the generators cannot parse it */
            if (meta.empty()) { pending.clear(); return; }
            /* the same instruction whatever its count */
            const auto [start, size] = file_v1 ? count_field_v1(pending) : count_field(pending);
            if (!size) { pending.clear(); return; }
            const unsigned long long count = std::strtoull(pending.c_str() + start, nullptr, 10);
            std::string key = pending;
            key.replace(start, size, "1");
            const auto [at, fresh] = known.emplace(key, records.size());
            if (fresh) records.push_back({key, meta, proven, file_v1, count});
            else {
                Record& r = records[at->second];
                r.proven |= proven;
                r.count = std::max(r.count, count);
            }
            pending.clear();
        };
        auto is_meta = [](const std::string& l) {
            return l.rfind("# rom ", 0) == 0 || l.rfind("# ram ", 0) == 0;
        };
        while (std::getline(f, line)) {
            if (line.empty()) continue;
            if (is_meta(line)) {
                if (!pending.empty()) {
                    const size_t mark = line.find(" suspect");
                    add(line.substr(0, mark), mark == std::string::npos);
                }
                continue;
            }
            if (!pending.empty()) add("", true);
            if (line[0] == '#') {
                if (line.rfind("# deepeel ", 0) == 0 && line.find(" coverage v1") != std::string::npos) file_v1 = true;
                if (seen_headers.insert(line).second) headers.push_back(line);
            } else pending = line;
        }
        if (!pending.empty()) add("", true);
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
    Merged m;
    if (records.empty()) return m;
    std::ofstream out(dst);
    for (const std::string& line : headers) out << line << "\n";
    const Played played = played_offsets(cov);
    auto offset = [](const Record& r) {
        return r.meta.rfind("# rom ", 0) == 0 ? std::strtoul(r.meta.c_str() + 6, nullptr, 16) : ~0ul;
    };
    auto write = [&](const Record& r) {
        std::string line = r.line;
        const auto [start, size] = r.v1 ? count_field_v1(line) : count_field(line);
        const auto heat = played.heat.find(offset(r));
        line.replace(start, size, std::to_string(heat != played.heat.end() ? std::max(heat->second, r.count) : r.count));
        out << line << "\n";
    };
    for (const Record& r : records)
        if (r.proven) { write(r); out << r.meta << "\n"; m.proven++; }
    const size_t room = m.proven * suspect_max() / 100;
    for (const bool as_data : {false, true})
        for (const Record& r : records) {
            if (r.proven || (played.data.count(offset(r)) != 0) != as_data) continue;
            if (m.suspect < room) { write(r); out << r.meta << " suspect\n"; m.suspect++; }
            else m.left_out++;
        }
    return m;
}

// ---- tar.gz -----------------------------------------------------------------------------------------------

struct Tar {
    gzFile gz;
    explicit Tar(const fs::path& p) { gz = gzopen(p.string().c_str(), "wb9"); if (!gz) die("cannot write " + p.string()); }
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
                if (nm == "build" || nm == ".pio" || nm == "saturn_disc.cmake") continue;   // build trees and local paths are not sources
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

// What is already known about a game: the request resolved to paths.
struct Plan { fs::path rom, out, ddir; std::string system, target, name; };

static Plan plan_of(const M0BuildRequest& rq) {
    if (!rq.rom) die("no ROM");
    Plan p;
    p.rom = fs::absolute(rq.rom);
    if (!fs::is_regular_file(p.rom)) die(p.rom.string() + ": no such file");
    p.system = detect_system(p.rom, rq.system ? rq.system : "");
    p.target = rq.target ? rq.target : "pc";
    p.name = p.rom.stem().string();
    p.out = rq.out ? fs::absolute(rq.out)
        : (p.system == "gp32" ? fs::absolute("output") : p.rom.parent_path()) / (p.name + ".m0boy");
    p.ddir = rq.coverage_dir ? fs::absolute(rq.coverage_dir) : p.rom.parent_path() / (p.name + ".deepeel");
    return p;
}

// The Saturn profile (SH-2 coverage): the campaign's merged one, else one beside the ROM or in the output directory.
static fs::path saturn_profile(const Plan& p) {
    if (fs::is_regular_file(p.ddir / "coverage.sh2")) return p.ddir / "coverage.sh2";
    for (const fs::path& dir : {p.rom.parent_path(), p.out})
        if (fs::is_regular_file(dir / (p.name + ".sh2"))) return dir / (p.name + ".sh2");
    return {};
}

// The GP32 or GBA code map deepeel writes beside its coverage; its image sits next to it.
static fs::path arm_map(const Plan& p) {
    for (const fs::path& dir : {p.ddir, p.rom.parent_path()})
        if (fs::is_regular_file(dir / (p.name + ".code"))) return dir / (p.name + ".code");
    return {};
}

// Consoles whose project is one host program, built and shipped by the short path.
static bool takes_own_profile(const std::string& system) {
    return system == "saturn" || system == "gp32" || system == "gba" || system == "neogeo";
}

static fs::path own_profile(const Plan& p) {
    if (p.system == "saturn") return saturn_profile(p);
    if (p.system == "gp32" || p.system == "gba") return arm_map(p);
    for (const fs::path& dir : {p.ddir, p.rom.parent_path()})
        if (fs::is_regular_file(dir / (p.name + ".cov"))) return dir / (p.name + ".cov");
    return {};
}

static bool locate(const fs::path& dir, const std::string& name, fs::path& cov, fs::path& png, fs::path& rt) {
    cov = dir / (name + ".cov");
    if (!fs::is_regular_file(cov)) { cov.clear(); return false; }
    png = dir / (name + ".map.png"); if (!fs::is_regular_file(png)) png.clear();
    rt = dir / (name + ".rtcode"); if (!fs::is_regular_file(rt)) rt.clear();
    return true;
}

// The release directory and the two archives, the same for every console.  `files`
// is what the release holds, the program first; `command` runs it from there when
// it needs arguments (written as run.sh).
static void ship(const Plan& p, const fs::path& project, const std::vector<fs::path>& files, const std::string& command,
                 const fs::path& cov, const fs::path& png, M0BuildResult* result) {
    const std::string stem = p.name + "-" + p.target;
    const fs::path rel = p.out / (stem + "-release");
    std::error_code ec;
    fs::remove_all(rel, ec);
    fs::create_directories(rel);
    for (const auto& file : files)
        fs::copy_file(file, rel / file.filename(), fs::copy_options::overwrite_existing);
    if (!command.empty()) {
#ifdef _WIN32
        std::ofstream(rel / "run.cmd") << "@echo off\nsetlocal DisableDelayedExpansion\ncd /d \"%~dp0\" || exit /b 1\n" << command.substr(2) << " %*\n";
#else
        std::ofstream(rel / "run.sh") << "#!/bin/sh\ncd \"$(dirname \"$0\")\" && exec " << command << " \"$@\"\n";
        fs::permissions(rel / "run.sh", fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                        fs::perm_options::add);
#endif
    }
    if (!files.empty() && p.target == "pc" && result)
        snprintf(result->program, sizeof result->program, "%s", (rel / files.front().filename()).string().c_str());
    if (files.empty()) say("warning: no binary or firmware was produced for " + p.target + "; the project is in the source archive");
    if (!png.empty()) {
        fs::copy_file(png, p.out / png.filename(), fs::copy_options::overwrite_existing, ec);
        fs::copy_file(png, rel / png.filename(), fs::copy_options::overwrite_existing, ec);
    }
    std::ofstream(rel / "README.txt") << p.name << " - " << p.system << " recompiled for " << p.target << " by m0boy\n"
        << "coverage: " << (!cov.empty() ? cov.filename().string() : std::string("none (interpreter only)")) << "\n"
        << (command.empty() ? "Controls and options: the in-game menu; states and saves go beside the executable.\n"
#ifdef _WIN32
                            : "Run: run.cmd\n")
#else
                            : "Run: ./run.sh\n")
#endif
        << "Counts printed by the tools are observations of this build, not hardware measurements.\n";
    make_tar(p.out / (stem + "-release.tar.gz"), {{rel, stem + "-release"}});
    const std::string root = stem + "-source";
    std::vector<std::pair<fs::path, std::string>> items = {{project, root + "/project"}};
    if (!cov.empty()) items.push_back({cov, root + "/coverage/" + cov.filename().string()});
    if (!png.empty()) items.push_back({png, root + "/coverage/" + png.filename().string()});
    make_tar(p.out / (stem + "-source.tar.gz"), items);
    say("done: " + p.out.string());
}

// One filename in the generated launcher.
static std::string launcher_quote(const std::string& word) {
#ifdef _WIN32
    std::string out = "\"";
    for (char c : word) { if (c == '%') out += '%'; out += c; }
    return out + "\"";
#else
    std::string out = "'";
    for (char c : word) out += c == '\'' ? std::string("'\\''") : std::string(1, c);
    return out + "'";
#endif
}

// The reference build (M0BOY_CMAKE=1, to compare a binary with the compiler-only one): the only use of CMake left.
static void require_driver(const fs::path& project) {
    if (std::getenv("M0BOY_CMAKE")) return;
    die(std::string("no C compiler found for ") + project.string() +
        " (set M0BOY_CC, put a toolchain/ next to the executable, or a C compiler in the PATH)");
}

static void cmake_build(const fs::path& project, const fs::path& build_dir, unsigned jobs, bool lto = true) {
    // the compiler alone when the project carries a manifest; CMake otherwise (GP32, firmwares, Vulkan Saturn)
    if (direct_possible(project)) {
        DirectOptions dopt;
        dopt.jobs = jobs;
        dopt.lto = lto;
        dopt.build_dir = build_dir;
        dopt.pgo_dir = build_dir / "pgo";
        direct_build(project, dopt);
        return;
    }
    require_driver(project);
    must({"cmake", "-S", project.string(), "-B", build_dir.string(), "-DCMAKE_BUILD_TYPE=Release"}, true);
    must({"cmake", "--build", build_dir.string(), "-j", std::to_string(jobs)}, true);
}

static void build(const M0BuildRequest& rq, M0BuildResult* result) {
    const Plan p = plan_of(rq);
    const fs::path rom = p.rom, out = p.out, ddir = p.ddir;
    const std::string system = p.system, target = p.target, name = p.name;
    const bool pgo = rq.pgo != 0;
    unsigned jobs = rq.jobs;
    if (jobs == 0) jobs = std::max(1u, std::thread::hardware_concurrency() > 1 ? std::thread::hardware_concurrency() - 1 : 1);
    std::vector<std::string> extra;
    for (const char* const* e = rq.extra; e && *e; e++) extra.push_back(*e);
    fs::create_directories(out);
    say(rom.filename().string() + ": " + system + " -> " + target);

    if (takes_own_profile(system)) {
        const fs::path project = out / "project";
        std::error_code ec;
        fs::remove_all(project, ec);
        std::vector<std::string> args = {rom.string(), "--system", system, "--target", target,
                                         "-o", project.string()};
        fs::path profile = own_profile(p);
        // the .cov takes the same cap on suspect code as on every other console
        if (system == "neogeo" && !profile.empty()) profile = capped_cov(profile, out / (name + ".capped.cov"));
        const bool given = std::find(extra.begin(), extra.end(), "--coverage") != extra.end();
        if (!profile.empty() && !given) args.insert(args.end(), {"--coverage", profile.string()});
        // deepeel's static analysis of the disc (`deepeel saturn static`): after the sessions' profile
        if (system == "saturn" && !given && fs::is_regular_file(ddir / "static.sh2"))
            args.insert(args.end(), {"--coverage", (ddir / "static.sh2").string()});
        if ((system == "saturn" || system == "gba") && !given && fs::is_directory(ddir))   // what the scouts of the campaign had to interpret
            for (const auto& e : fs::directory_iterator(ddir)) {
                const std::string file = e.path().filename().string();
                if (file.size() > 12 && !file.compare(file.size() - 12, 12, ".partial.cov") && e.file_size()) {
                    args.insert(args.end(), {"--coverage", e.path().string()});
                    if (profile.empty()) profile = e.path();
                }
            }
        args.insert(args.end(), extra.begin(), extra.end());
        const bool scout = rq.scout && (system == "saturn" || system == "neogeo");
        if (scout && system == "saturn") args.push_back("--scout");
        if (int rc = m0recomp_call(args)) die("m0recomp failed (" + std::to_string(rc) + ")");
        const fs::path build = project / "build";
        if (scout) {   // nothing to deliver: the program stays where it was built
            if (!direct_possible(project)) require_driver(project);
            DirectOptions dopt;
            dopt.jobs = jobs;
            dopt.lto = false;   // rebuilt often, beside a campaign: its link would take every core and much memory
            dopt.build_dir = build;
            const auto made = direct_build(project, dopt);
            if (result) {
                snprintf(result->build_dir, sizeof result->build_dir, "%s", build.string().c_str());
                snprintf(result->program, sizeof result->program, "%s", fs::absolute(made.at(0)).string().c_str());
            }
            return;
        }
        cmake_build(project, build, jobs);
        if (result) snprintf(result->build_dir, sizeof result->build_dir, "%s", build.string().c_str());
        fs::path cov, png, rt;
        locate(ddir, name, cov, png, rt);
        std::vector<fs::path> files;
        std::string command;
        if (system == "saturn") {
            files = {build / m0proc::exe_name("saturn_host")};
            command = "./saturn_host " + launcher_quote(rom.string());
        } else if (system == "neogeo") {
            files = {build / m0proc::exe_name("neogeo_host"), rom};
            command = "./neogeo_host " + launcher_quote(rom.filename().string()) + " --play";
        } else if (system == "gba") {
            files = {build / m0proc::exe_name("m0_gba"), rom};
            command = "./m0_gba " + launcher_quote(rom.filename().string()) + (target == "pc" ? " --play" : "");
            if (profile.empty() && !given) say("warning: no deepeel code map: the project interprets the cartridge");
        } else if (fs::is_regular_file(project / "app/settings.sh")) {
            // the recompiled application: the player and the application it runs
            std::string app;
            for (const auto& e : fs::directory_iterator(project / "app"))
                if (e.path().stem() == "app" && e.path().extension() != ".code") app = e.path().filename().string();
            const fs::path player = build / (target == "pc" ? m0proc::exe_name("m0_gp32_sdl") : "m0_gp32_boot");
            files = {player, project / "app" / app};
            command = "./" + player.filename().string() + " --hle " + launcher_quote(app) + " --eeprom gp32.eeprom";
        } else say("warning: no deepeel code map: the project interprets the application");
        ship(p, project, files, command, cov, png, result);
        return;
    }

    fs::path cov, png, rt;
    // m0boy runs no static analysis of its own: GB, NES and PCE compile what deepeel's coverage holds, nothing else.
    const bool strict = system == "gameboy" || system == "nes" || system == "pce" || system == "snes";
    const bool have = locate(ddir, name, cov, png, rt) ||
                      (!strict && locate(rom.parent_path(), name, cov, png, rt));
    if (strict && !have)
        die("missing deepeel coverage: " + (ddir / (name + ".cov")).string());
    if (have) say("coverage found: " + cov.string());

    // PC Engine and SNES read deepeel's coverage v1 directly (context tokens
    // included): the explorer's file, the runtime trace and the partial files
    // of earlier binaries all go to the generator untouched, no merge pass.
    const bool direct_v1 = system == "pce" || system == "snes";
    std::vector<fs::path> v1_files;
    if (direct_v1) {
        std::set<fs::path> seen;
        auto add_file = [&](const fs::path& path) {
            std::error_code e;
            if (!fs::is_regular_file(path, e)) return;
            const fs::path canon = fs::weakly_canonical(path, e);
            if (seen.insert(canon).second) v1_files.push_back(path);
        };
        auto add_dir = [&](const fs::path& dir) {
            std::error_code e;
            if (!fs::is_directory(dir, e)) return;
            for (const auto& entry : fs::directory_iterator(dir, e)) {
                const std::string file = entry.path().filename().string();
                if (file.size() > 12 && file.compare(file.size() - 12, 12, ".partial.cov") == 0)
                    add_file(entry.path());
            }
        };
        add_file(ddir / (name + ".ctx.cov"));
        add_file(ddir / (name + ".partial.cov"));
        add_file(rom.parent_path() / (name + ".partial.cov"));
        add_file(out / (name + ".partial.cov"));
        add_dir(ddir);
        add_dir(out / (name + "-" + target + "-release"));
        add_dir(out / "project" / "build");
    }
    // What earlier binaries of this game had to interpret, and what deepeel ran
    // with its context (<name>.ctx.cov, both written through m0_partial_cov.h),
    // gathered before their directories are replaced.
    const fs::path partial = out / (name + ".partial.cov");
    Merged discovered;
    if (!direct_v1)
        discovered = merge_partial(
            {partial, rom.parent_path() / (name + ".partial.cov"), ddir / (name + ".partial.cov"), ddir / (name + ".ctx.cov"),
             out / (name + "-" + target + "-release"), out / "project" / "build"},
            partial, have ? cov : fs::path());

    fs::path project = out / "project";
    std::error_code ec;
    fs::remove_all(project, ec);
    std::string prefix = lower(name).substr(0, 24);
    for (auto& c : prefix) if (!isalnum((unsigned char)c)) c = '_';
    if (prefix.empty()) prefix = "game";
    // the DOS generator names this machine "desktop"
    const std::string gen_target = system == "dos" && target == "pc" ? "desktop" : target;
    std::vector<std::string> gen = {rom.string(), "--system", system, "--target", gen_target,
                                    "--output-prefix", prefix, "-o", project.string()};
    // what the generators read; `cov` stays the explorer's own file
    const fs::path code = have ? capped_cov(cov, out / (name + ".build.cov")) : cov;
    if (have && (system == "sg1000" || system == "gg" || system == "sms" || system == "msx")) {
        // deepeel's v1 lines as they are: the @ tokens name the CPU windows
        gen.insert(gen.end(), {"--coverage", code.string()});
    } else if (have && system == "megadrive") {
        // deepeel's v1 lines carry the instruction starts (kStart) directly
        gen.insert(gen.end(), {"--coverage", code.string()});
    } else if (have && (system == "nes" || system == "vectrex" || system == "meta" ||
                        system == "pokitto" || system == "dos")) {
        // deepeel's v1 coverage is read directly, no converter or parallel format
        gen.insert(gen.end(), {"--coverage", code.string()});
    } else if (system == "gameboy") {
        // the machine deepeel explores: Color whenever the header allows it
        // (bit 7 of 0x143), so that its snapshots load as they are
        const std::vector<uint8_t> image = read_file(rom);
        if (target == "pc" && image.size() > 0x143 && (image[0x143] & 0x80)) gen.push_back("--cgb");
        // deepeel's lines as they are: what was played, and what is proven data
        if (have) gen.insert(gen.end(), {"--coverage", code.string()});
        if (!rt.empty()) gen.insert(gen.end(), {"--rtcode", rt.string()});
    } else if (have && (system == "ngp" || system == "ws")) {
        // the executed bytes seed the TLCS-900H walk: deepeel's lines as they are
        gen.insert(gen.end(), {"--coverage", code.string()});
    } else if (have && (system == "pce" || system == "snes")) {
        // deepeel's v1 coverage and its context tokens, read directly
        gen.insert(gen.end(), {"--coverage", code.string()});
    }
    for (const fs::path& extra_cov : v1_files) gen.insert(gen.end(), {"--coverage", extra_cov.string()});
    if (rq.scout && system == "nes") gen.push_back("--scout");   // loads the explorer's states: its layout of the machine
    if (discovered.proven + discovered.suspect) {
        say(partial.string() + ": " + std::to_string(discovered.proven) + " instructions with their context, " +
            std::to_string(discovered.suspect) + " suspect ones with them" +
            (discovered.left_out ? ", " + std::to_string(discovered.left_out) + " left out over the " +
                                       std::to_string(suspect_max()) + " % limit (--suspect-max)" : std::string()));
        gen.insert(gen.end(), {"--coverage", partial.string()});
    }
    gen.insert(gen.end(), extra.begin(), extra.end());
    if (int rc = m0recomp_call(gen)) die("m0recomp failed (" + std::to_string(rc) + ")");

    std::vector<fs::path> files;
    std::string command; // empty: the program is its own launcher
    const fs::path host = system == "dos" ? project / "host" : project; // where the CMake project is
    if (target == "pc" && fs::is_regular_file(host / "CMakeLists.txt")) {
        fs::path b = host / "build";
        // the compiler alone when the project carries a manifest; CMake otherwise (or with M0BOY_CMAKE set)
        const bool direct = direct_possible(host);
        DirectOptions dopt;
        dopt.jobs = jobs;
        dopt.build_dir = b;
        dopt.lto = !rq.scout;   // a scout is rebuilt often: no link that takes every core
        dopt.pgo_dir = b / "pgo";
        if (direct && !pgo) direct_build(host, dopt);
        else if (!direct) {
            if (system != "dos") require_driver(host); // the DOS project is a CMake one
            must({"cmake", "-S", host.string(), "-B", b.string(), "-DCMAKE_BUILD_TYPE=Release",
                  "-DM0BOY_PGO=off"}, true);
            must({"cmake", "--build", b.string(), "-j", std::to_string(jobs)}, true);
        }
        auto programs = [&b]() {
            std::vector<fs::path> found;
            for (auto& e : fs::directory_iterator(b))
                if (e.is_regular_file() && executable(e.path()) && (e.path().extension() == "" || e.path().extension() == ".exe"))
                    found.push_back(e.path());
            return found;
        };
        // A packed DOS program only exists in RAM once it has run: the host records
        // the code that is not in the file, and it is generated a second time with it.
        if (system == "dos" && !rq.scout) {
            const std::vector<fs::path> made = programs();
            if (made.size() == 1) {
                const fs::path ramcode = out / (name + ".ramcode");
                m0proc::set_env("M0_RAMCODE", fs::absolute(ramcode).string());
                direct_run(made[0], {"--steps", "20000000"}, b, b / "ramcode.log");
                m0proc::set_env("M0_RAMCODE", "");
                std::ifstream records(ramcode);
                std::string line;
                if (std::getline(records, line) && std::getline(records, line)) {
                    say("dos: the program builds code in RAM; generating it too");
                    gen.insert(gen.end(), {"--coverage", ramcode.string()});
                    if (int rc = m0recomp_call(gen)) die("m0recomp failed (" + std::to_string(rc) + ")");
                    must({"cmake", "--build", b.string(), "-j", std::to_string(jobs)}, true);
                }
            }
        }
        if (pgo) {
            std::vector<fs::path> built;
            if (direct) for (const auto& n : direct_programs(project)) built.push_back(b / n);
            else built = programs();
            const fs::path script = project / "m0boy_pgo.cmake";
            if (built.size() == 1 && (direct || fs::is_regular_file(script))) {
                // The game itself is the training run, headless, for 3600 frames.  The
                // windows built on pc_hw.c are bounded by M0_FRAMES, the others by
                // --frames; an unbounded one would never end.
                m0proc::set_env("SDL_VIDEODRIVER", "dummy");
                m0proc::set_env("SDL_AUDIODRIVER", "dummy");
                bool shared_hw = false;
                for (auto& e : fs::recursive_directory_iterator(project))
                    if (e.path().filename() == "pc_hw.c") shared_hw = true;
                std::string train = built[0].filename().string();
                // With deepeel's snapshots the training starts from all over the
                // game (m0_train.h), as deep as the exploration went.
                std::vector<std::string> states;
                std::error_code walk;
                static const std::set<std::string> trained = {"gameboy", "nes", "sg1000", "gg", "sms", "msx", "ngp"};
                if (trained.count(system))
                    for (fs::recursive_directory_iterator it(ddir / "data", walk), end; !walk && it != end; it.increment(walk))
                        if (it->path().extension() == ".state" && it->path().parent_path().filename() == "snaps")
                            states.push_back(it->path().string());
                if (!states.empty()) {
                    std::sort(states.begin(), states.end());
                    const size_t most = 600, step = states.size() > most ? states.size() / most : 1;
                    const fs::path list = out / "pgo.states";
                    // The generated player runs in b and may use a different code page.
                    const auto training_path = [&](const fs::path& path) {
#ifdef _WIN32
                        if (direct) {
                            auto rel = path.lexically_relative(b);
                            if (!rel.empty()) return rel.string();
                        }
#endif
                        return path.string();
                    };
                    std::ofstream lf(list);
                    size_t used = 0;
                    for (size_t i = 0; i < states.size() && used < most; i += step, used++) lf << training_path(states[i]) << '\n';
                    say("pgo: training from " + std::to_string(used) + " of deepeel's " + std::to_string(states.size()) + " snapshots");
                    m0proc::set_env("M0_TRAIN_STATES", training_path(list));
                }
                if (shared_hw) {
                    if (states.empty()) m0proc::set_env("M0_FRAMES", "3600", false);
                    m0proc::set_env("M0_TURBO", "1");
                } else if (states.empty()) train += ";--frames;3600"; // else the list ends it
                if (direct) {
                    // instrumented build, the training run in the build directory, optimised build: the same objects
                    std::error_code gone;
                    fs::remove_all(dopt.pgo_dir, gone);   // a profile of older sources would only mislead
                    dopt.pgo = "generate";
                    const std::vector<fs::path> made = direct_build(project, dopt);
                    std::vector<std::string> targs;
                    for (size_t from = 0, at; from <= train.size(); from = at + 1) {
                        at = train.find(';', from);
                        if (at == std::string::npos) at = train.size();
                        targs.push_back(train.substr(from, at - from));
                    }
                    targs.erase(targs.begin());   // the program's own name
                    say("pgo: training run");
                    const int rc = direct_run(made[0], targs, b, b / "pgo-train.log");
                    if (rc != 0) die("pgo: the training run failed (" + std::to_string(rc) + "), see " + (b / "pgo-train.log").string());
                    dopt.pgo = "use";
                    direct_build(project, dopt);
                } else
                must({"cmake", "-DTRAIN=" + train, "-DOUT=" + b.string(),
                      "-DJOBS=" + std::to_string(jobs), "-P", script.string()});
            } else {
                say("warning: --pgo: this project has no single program to train; built without a profile");
                if (direct) direct_build(project, dopt);
            }
        }
        files = programs();
        // the LE program is embedded in the host: the launcher only opens its window
        if (system == "dos" && !files.empty()) command = "./" + files.front().filename().string() + " --video";
        if (result) snprintf(result->build_dir, sizeof result->build_dir, "%s", b.string().c_str());
        if (rq.scout && !files.empty()) {   // nothing to deliver: the program stays where it was built
            auto chosen = files.front();   // M0+ builds several programs; the firmware's own plays the scout
            for (const auto& f : files) if (f.stem() == "m0_firmware_pc") chosen = f;
            if (result) snprintf(result->program, sizeof result->program, "%s", fs::absolute(chosen).string().c_str());
            return;
        }
    } else if (target != "pc") {
        for (auto& e : fs::recursive_directory_iterator(project)) {
            std::string fn = e.path().filename().string(), full = e.path().string();
            if (e.is_regular_file() && (fn == "firmware.bin" || fn == "firmware.elf") && full.find("/src/") == std::string::npos) {
                files.push_back(e.path());
            }
        }
    }
    if (pgo && target != "pc") say("warning: --pgo only applies to the pc target: a profile recorded here does not fit another compiler");
    ship(p, project, files, command, have ? cov : fs::path(), png, result);
}

}  // namespace m0build

extern "C" int m0recomp_build(const M0BuildRequest* rq, M0BuildResult* result) {
    if (result) { result->program[0] = 0; result->build_dir[0] = 0; }
    try { m0build::build(*rq, result); }
    catch (const std::exception& e) { std::cerr << "m0boy: " << e.what() << std::endl; return 1; }
    return 0;
}

extern "C" int m0recomp_inspect(const M0BuildRequest* rq, M0BuildInfo* info) {
    try {
        using namespace m0build;
        const Plan p = plan_of(*rq);
        static const std::set<std::string> covered = {"gameboy", "nes", "pce", "snes", "megadrive", "sg1000", "gg", "sms", "msx", "ngp", "ws"};
        fs::path cov, png, rt;
        snprintf(info->system, sizeof info->system, "%s", p.system.c_str());
        snprintf(info->name, sizeof info->name, "%s", p.name.c_str());
        snprintf(info->out, sizeof info->out, "%s", p.out.c_str());
        snprintf(info->coverage_dir, sizeof info->coverage_dir, "%s", p.ddir.c_str());
        info->needs_coverage = takes_own_profile(p.system) ? own_profile(p).empty()
            : covered.count(p.system) && !locate(p.ddir, p.name, cov, png, rt) && !locate(p.rom.parent_path(), p.name, cov, png, rt);
    } catch (const std::exception& e) { std::cerr << "m0boy: " << e.what() << std::endl; return 1; }
    return 0;
}
