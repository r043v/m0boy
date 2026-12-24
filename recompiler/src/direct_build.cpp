// Direct build of a generated project; see direct_build.h.
#include "direct_build.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>

#include "proc.h"
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace m0build {
namespace {

constexpr const char* kManifest = "m0boy.build";

struct Source {
    fs::path file;
    std::vector<std::string> flags;
    bool cxx = false;
};

struct Spirv {
    fs::path shader;
    std::string var, header;
    std::vector<std::string> options;
};

// A program; the `needs ... / end` blocks of the manifest are optional parts (a renderer that wants the Vulkan
// headers and glslangValidator): each is a Program of its own, merged when the machine has what it needs.
struct Program {
    std::string name, cstd = "c11", cxxstd = "c++17";
    std::vector<std::string> includes, defines, libs, flags, ldflags;
    std::vector<Source> sources;
    bool sdl2 = false, strip = false, lto = true;
    std::vector<std::string> needs;
    std::vector<Spirv> spirv;
    std::vector<Program> blocks;
};

std::string lowered(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

bool is_cxx(const fs::path& p) {
    const std::string e = lowered(p.extension().string());
    return e == ".cpp" || e == ".cc" || e == ".cxx";
}

std::vector<std::string> words(const std::string& line, size_t from) {
    std::vector<std::string> out;
    std::istringstream in(line.substr(from));
    for (std::string w; in >> w;) out.push_back(w);
    return out;
}

// `dir/*.ext` expanded; `omit` substrings drop files.
void expand_glob(const fs::path& project, const std::string& pattern, const std::vector<std::string>& omit,
                 const std::vector<std::string>& opt, std::vector<Source>& out) {
    const fs::path pat(pattern);
    // the file name is `prefix*suffix` (one star at most)
    const std::string name = pat.filename().string();
    const size_t star = name.find('*');
    const std::string prefix = name.substr(0, star), suffix = star == std::string::npos ? "" : name.substr(star + 1);
    std::vector<fs::path> found;
    std::error_code ec;
    for (fs::directory_iterator it(project / pat.parent_path(), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string f = it->path().filename().string();
        if (it->is_regular_file() && f.size() >= prefix.size() + suffix.size() && f.compare(0, prefix.size(), prefix) == 0 &&
            f.compare(f.size() - suffix.size(), suffix.size(), suffix) == 0)
            found.push_back(it->path());
    }
    std::sort(found.begin(), found.end());
    for (const auto& f : found) {
        const std::string rel = f.string();
        bool skip = false;
        for (const auto& o : omit) if (rel.find(o) != std::string::npos) skip = true;
        if (!skip) out.push_back({fs::relative(f, project), opt, is_cxx(f)});
    }
}

std::vector<Program> parse(const fs::path& project) {
    std::ifstream in(project / kManifest);
    if (!in) throw std::runtime_error(std::string(kManifest) + ": not found in " + project.string());
    std::vector<Program> programs;
    std::vector<std::string> opt;
    std::vector<std::string> omit;
    std::string line;
    int lineno = 0;
    bool in_block = false;
    while (std::getline(in, line)) {
        lineno++;
        const size_t hash = line.find('#');
        if (hash != std::string::npos) line.erase(hash);
        std::istringstream ls(line);
        std::string key;
        if (!(ls >> key)) continue;
        const auto args = words(line, line.find(key) + key.size());
        if (key == "exe") {
            if (args.empty()) throw std::runtime_error(std::string(kManifest) + ": exe without a name");
            programs.push_back({});
            programs.back().name = args[0];
            opt.clear();
            omit.clear();
            continue;
        }
        if (programs.empty()) throw std::runtime_error(std::string(kManifest) + ":" + std::to_string(lineno) + ": " + key + " before exe");
        if (key == "needs") { programs.back().blocks.push_back({}); programs.back().blocks.back().needs = args; in_block = true; continue; }
        if (key == "end") { in_block = false; continue; }
        Program& p = in_block ? programs.back().blocks.back() : programs.back();
        if (key == "std" && !args.empty()) p.cstd = args[0];
        else if (key == "cxxstd" && !args.empty()) p.cxxstd = args[0];
        else if (key == "inc") p.includes.insert(p.includes.end(), args.begin(), args.end());
        else if (key == "def") p.defines.insert(p.defines.end(), args.begin(), args.end());
        else if (key == "ldflags") p.ldflags.insert(p.ldflags.end(), args.begin(), args.end());
        else if (key == "flags") p.flags.insert(p.flags.end(), args.begin(), args.end());
        else if (key == "opt") opt = args;
        else if (key == "olevel" && !args.empty()) {
            opt.erase(std::remove_if(opt.begin(), opt.end(), [](const std::string& f) { return f.size() == 3 && f.compare(0, 2, "-O") == 0; }), opt.end());
            opt.push_back("-O" + args[0]);
        }
        else if (key == "omit") omit = args;
        else if (key == "src") for (const auto& f : args) p.sources.push_back({f, opt, is_cxx(f)});
        else if (key == "glob") for (const auto& g : args) expand_glob(project, g, omit, opt, p.sources);
        else if (key == "lib") p.libs.insert(p.libs.end(), args.begin(), args.end());
        else if (key == "spirv" && args.size() >= 3) p.spirv.push_back({args[0], args[1], args[2], {args.begin() + 3, args.end()}});
        else if (key == "sdl2") p.sdl2 = true;
        else if (key == "strip") p.strip = true;
        else if (key == "lto") p.lto = !(args.size() && args[0] == "off");
        else throw std::runtime_error(std::string(kManifest) + ":" + std::to_string(lineno) + ": unknown directive " + key);
    }
    return programs;
}

// Runs argv with stdout and stderr in `log`; returns the exit status (128 if it did not exit normally).
int spawn_wait(const std::vector<std::string>& args, const fs::path& cwd, const fs::path& log) {
    m0proc::Spec spec;
    spec.argv = args;
    spec.cwd = cwd;
    spec.log = log;
    return m0proc::run(spec);
}

std::string slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// ---- the toolchain -----------------------------------------------------------------------------------------

fs::path self_dir() { return m0proc::self_dir(); }
bool runnable(const fs::path& p) { return m0proc::runnable(p); }
fs::path on_path(const std::string& name) { return m0proc::on_path(name); }

// Windows: with no compiler on the machine, the program fetches a reduced mingw-w64 GCC (and the SDL2 files) once into
// %LOCALAPPDATA%\\m0boy, checks its sha256, and uses it from then on.  M0BOY_NO_DOWNLOAD=1 forbids it.
#ifdef _WIN32
constexpr const char* kToolchainUrl = "https://github.com/r043v/deepeel/releases/download/toolchain-win64/m0boy-toolchain-win64.zip";
constexpr const char* kToolchainSha256 = "1e8b166f7e72da41898534fe1ed9b48d385f5af7118eab605172e26f4e057de7";

fs::path downloaded_root() {
    const char* base = getenv("LOCALAPPDATA");
    if (!base) base = getenv("USERPROFILE");
    if (!base) return {};
    return fs::path(base) / "m0boy" / (std::string("toolchain-") + std::string(kToolchainSha256).substr(0, 8));
}

// GCC expands default-manifest.o from its specs without quoting its installation path.
fs::path tool_path(const fs::path& file) {
    if (!file.has_parent_path()) return file;
    const DWORD size = GetShortPathNameW(file.c_str(), nullptr, 0);
    if (!size) return file;
    std::wstring name(size, L'\0');
    const DWORD n = GetShortPathNameW(file.c_str(), name.data(), size);
    if (!n || n >= size) return file;
    name.resize(n);
    return fs::path(name);
}

bool has_sdl(const fs::path& dir) {
    return fs::is_regular_file(dir / "flags.txt") && fs::is_regular_file(dir / "include/SDL.h")
        && fs::is_regular_file(dir / "lib/libSDL2.a") && fs::is_regular_file(dir / "lib/libSDL2main.a");
}

bool complete(const fs::path& dir) {
    for (const char* tool : {"gcc.exe", "g++.exe", "as.exe", "ld.exe"})
        if (!fs::is_regular_file(dir / "toolchain/bin" / tool)) return false;
    return has_sdl(dir / "sdl2");
}

bool win64_compiler(const fs::path& cc) {
    std::string target;
    m0proc::Spec probe;
    probe.argv = {cc.string(), "-dumpmachine"};
    return m0proc::run(probe, &target) == 0 && target.rfind("x86_64-", 0) == 0 &&
        (target.find("mingw") != std::string::npos || target.find("windows-gnu") != std::string::npos);
}

fs::path fetch_toolchain() {
    const fs::path cache = downloaded_root();
    if (cache.empty()) return {};
    if (complete(cache)) return cache;
    if (const char* off = getenv("M0BOY_NO_DOWNLOAD"); off && *off && std::string(off) != "0") return {};
    std::error_code ec;
    fs::create_directories(cache.parent_path(), ec);
    // Keep the lock outside the directory being published. Windows releases it on process exit.
    struct Lock {
        HANDLE handle = INVALID_HANDLE_VALUE;
        ~Lock() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
    } lock;
    const fs::path lockfile = cache.string() + ".lock";
    for (unsigned i = 0; ; ++i) {
        lock.handle = CreateFileW(lockfile.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (lock.handle != INVALID_HANDLE_VALUE) break;
        if (GetLastError() != ERROR_SHARING_VIOLATION || i >= 3000)
            throw std::runtime_error("cannot lock " + lockfile.string());
        Sleep(100);
    }
    if (complete(cache)) return cache;
    const fs::path root = cache.string() + ".partial";
    fs::remove_all(root, ec);
    if (!fs::create_directory(root, ec)) throw std::runtime_error("cannot create " + root.string());
    const fs::path zip = root / "toolchain.zip", log = root / "download.log";
    std::cerr << "m0boy: downloading the build toolchain once (87 MB) into " << root.string() << std::endl;
    if (spawn_wait({"curl.exe", "-fL", "--retry", "3", "-o", zip.string(), kToolchainUrl}, {}, log) != 0) {
        std::cerr << "m0boy: download failed (see " << log.string() << "); fetch " << kToolchainUrl << " and unpack it beside the program" << std::endl;
        return {};
    }
    std::string out;
    m0proc::Spec spec;
    spec.argv = {"certutil", "-hashfile", zip.string(), "SHA256"};
    if (m0proc::run(spec, &out) != 0) throw std::runtime_error("certutil SHA256 failed");
    std::string hash;   // the second line, spaces removed
    { std::istringstream in(out); std::string line; std::getline(in, line); std::getline(in, hash); }
    hash.erase(std::remove_if(hash.begin(), hash.end(), [](unsigned char c) { return std::isspace(c); }), hash.end());
    if (hash != kToolchainSha256) {
        std::cerr << "m0boy: the downloaded toolchain does not match its checksum; removed" << std::endl;
        fs::remove(zip, ec);
        return {};
    }
    if (spawn_wait({"tar.exe", "-xf", zip.string(), "-C", root.string()}, {}, log) != 0) {
        std::cerr << "m0boy: could not unpack the toolchain (see " << log.string() << ")" << std::endl;
        return {};
    }
    fs::remove(zip, ec);
    if (!complete(root)) throw std::runtime_error("incomplete MinGW/SDL2 archive");
    // Preserve a damaged installation for diagnosis instead of merging its files.
    if (fs::exists(cache)) fs::rename(cache, cache.string() + ".old-" + std::to_string(m0proc::process_id()));
    fs::rename(root, cache);
    return cache;
}
#endif

struct Toolchain {
    fs::path cc, cxx;
    bool gnu = true;
};

const Toolchain& toolchain() {
    static Toolchain tc = [] {
        Toolchain t;
        if (const char* e = getenv("M0BOY_CC")) t.cc = e;
        const std::string exe = m0proc::exe_name("");
        if (t.cc.empty()) {
            const fs::path bundled = self_dir() / "toolchain" / "bin";
            for (const char* n : {"gcc", "cc"})
                if (runnable(bundled / (std::string(n) + exe))) { t.cc = bundled / (std::string(n) + exe); break; }
        }
        if (t.cc.empty())
            for (const char* n : {"gcc", "cc", "x86_64-w64-mingw32-gcc", "clang"})
                if (auto candidate = on_path(n); !candidate.empty()
#ifdef _WIN32
                    && win64_compiler(candidate)
#endif
                ) { t.cc = candidate; break; }
#ifdef _WIN32
        if (t.cc.empty()) {
            const fs::path root = fetch_toolchain();
            if (!root.empty()) t.cc = root / "toolchain" / "bin" / "gcc.exe";
        }
#endif
        if (t.cc.empty()) return t;
        if (const char* e = getenv("M0BOY_CXX")) t.cxx = e;
        else {
            const std::string base = t.cc.filename().string();
            const std::string dir = t.cc.parent_path().string();
            std::string cxx = base;
            for (const auto& [from, to] : std::vector<std::pair<std::string, std::string>>{{"clang", "clang++"}, {"gcc", "g++"}, {"cc", "c++"}}) {
                const size_t at = base.rfind(from);
                if (at != std::string::npos) { cxx = base.substr(0, at) + to + base.substr(at + from.size()); break; }
            }
            t.cxx = dir.empty() ? fs::path(cxx) : fs::path(dir) / cxx;
        }
#ifdef _WIN32
        t.cc = tool_path(t.cc);
        t.cxx = tool_path(t.cxx);
#endif
        t.gnu = t.cc.filename().string().find("clang") == std::string::npos;
        // the tools beside a bundled compiler (as, ld, cc1) are found through PATH
        if (t.cc.has_parent_path()) {
            const std::string path = getenv("PATH") ? getenv("PATH") : "";
            m0proc::set_env("PATH", t.cc.parent_path().string() + (std::string(1, m0proc::path_separator())) + path);
        }
        return t;
    }();
    return tc;
}

// SDL2 flags: M0BOY_SDL2_CFLAGS / M0BOY_SDL2_LIBS, or <executable dir>/sdl2/flags.txt (two lines, @DIR@ is that
// directory), or sdl2-config, or the system default.
struct Sdl2 {
    std::vector<std::string> cflags, libs;
};

std::vector<std::string> split_words(const std::string& s) { return words(s, 0); }

Sdl2 sdl2_flags() {
    static const Sdl2 flags = [] {
        Sdl2 f;
        if (const char* c = getenv("M0BOY_SDL2_CFLAGS")) {
            f.cflags = split_words(c);
            if (const char* l = getenv("M0BOY_SDL2_LIBS")) f.libs = split_words(l);
            return f;
        }
        fs::path dir = self_dir() / "sdl2";
#ifdef _WIN32
        if (!fs::is_regular_file(dir / "flags.txt")) {
            const auto cache = fetch_toolchain();
            if (cache.empty()) throw std::runtime_error("SDL2 missing: install sdl2/ beside the executable or set M0BOY_SDL2_CFLAGS and M0BOY_SDL2_LIBS");
            dir = cache / "sdl2";
        }
        dir = tool_path(dir);
#endif
        if (fs::is_regular_file(dir / "flags.txt")) {
            std::istringstream in(slurp(dir / "flags.txt"));
            std::string c, l;
            std::getline(in, c);
            std::getline(in, l);
            auto expand = [&](std::string s) {
                auto args = split_words(s);
                const auto path = dir.generic_string();
                for (auto& arg : args) {
                    size_t at = arg.find("@DIR@");
                    while (at != std::string::npos) {
                        arg.replace(at, 5, path);
                        at = arg.find("@DIR@", at + path.size());
                    }
                }
                return args;
            };
            f.cflags = expand(c);
            f.libs = expand(l);
            return f;
        }
#ifndef _WIN32
        auto query = [](const char* tool, const char* arg) {
            std::string out;
            m0proc::Spec spec;
            spec.argv = {tool, arg};
            if (m0proc::run(spec, &out) != 0) out.clear();
            return out;
        };
        f.cflags = split_words(query("sdl2-config", "--cflags"));
        f.libs = split_words(query("sdl2-config", "--libs"));
        if (!f.libs.empty()) return f;
        f.cflags = {"-I/usr/include/SDL2"};
        f.libs = {"-lSDL2"};
#else
        throw std::runtime_error("missing SDL2 flags in " + dir.string());
#endif
        return f;
    }();
    return flags;
}

bool host_x86_64_v3() {
#if defined(__x86_64__) || defined(_M_X64)
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx2") && __builtin_cpu_supports("bmi2") && __builtin_cpu_supports("fma");
#else
    return false;
#endif
}

struct Flavour {
    std::vector<std::string> compile;   // every compile
    std::vector<std::string> both;      // compile and link: arch, profile
    bool lto = false;
};

Flavour flavour(const DirectOptions& o) {
    Flavour f;
    std::string arch;
    if (o.arch == "auto") {
        // the tools beside a cross compiler would not run here: only a native compiler is asked for the host's level
        const std::string cc = toolchain().cc.filename().string();
        if (cc.find("mingw") == std::string::npos && host_x86_64_v3()) arch = "x86-64-v3";
    } else if (o.arch != "off") arch = o.arch;
    if (!arch.empty()) {
        f.both.push_back("-march=" + arch);
        f.compile.push_back("-ffp-contract=off");   // no fused multiply-add: floating point gives what every build gives
    }
    if (o.pgo == "generate") {
        f.both.push_back("-fprofile-generate=" + o.pgo_dir.string());
        if (toolchain().gnu) f.both.push_back("-fprofile-update=prefer-atomic");
    } else if (o.pgo == "use") {
        f.both.push_back("-fprofile-use=" + o.pgo_dir.string());
        if (toolchain().gnu)
            for (const char* w : {"-fprofile-partial-training", "-fprofile-correction", "-Wno-missing-profile", "-Wno-coverage-mismatch"})
                f.both.push_back(w);
    }
    f.lto = o.lto;
    return f;
}

std::vector<fs::path> dependencies(const fs::path& depfile) {
    std::string text = slurp(depfile);
    std::vector<fs::path> deps;
    const size_t colon = text.find(": ");
    if (colon == std::string::npos) return deps;
    std::string cur;
    for (size_t i = colon + 2; i < text.size(); i++) {
        const char c = text[i];
        if (c == '\\' && i + 1 < text.size()) {
            if (text[i + 1] == '\n' || text[i + 1] == '\r') { i++; if (text[i] == '\r' && i + 1 < text.size()) i++; continue; }
            if (text[i + 1] == ' ') { cur += ' '; i++; continue; }
        }
        if (c == ' ' || c == '\n' || c == '\r' || c == '\t') { if (!cur.empty()) deps.push_back(cur); cur.clear(); }
        else cur += c;
    }
    if (!cur.empty()) deps.push_back(cur);
    return deps;
}

bool up_to_date(const fs::path& object, const fs::path& source, const std::string& command, const fs::path& cwd) {
    std::error_code ec;
    if (!fs::is_regular_file(object, ec) || slurp(object.string() + ".cmd") != command) return false;
    const auto stamp = fs::last_write_time(object, ec);
    if (fs::last_write_time(source, ec) > stamp) return false;
    for (const auto& d : dependencies(object.string() + ".d"))
        if (!fs::exists(cwd / d, ec) || fs::last_write_time(cwd / d, ec) > stamp) return false;
    return true;
}

// What an optional block can need: `vulkan` (the headers compile), `glslang` (glslangValidator runs), `header:NAME`.
fs::path glslang() {
    static const fs::path tool = [] {
        const std::string exe = m0proc::exe_name("");
        for (const fs::path& dir : {self_dir() / "toolchain" / "bin", self_dir()})
            if (runnable(dir / ("glslangValidator" + exe))) return dir / ("glslangValidator" + exe);
        return on_path("glslangValidator");
    }();
    return tool;
}

bool have_header(const std::string& name, const fs::path& scratch) {
    static std::map<std::string, bool> known;
    if (const auto it = known.find(name); it != known.end()) return it->second;
    std::error_code ec;
    fs::create_directories(scratch, ec);
    const fs::path probe = scratch / "header_probe.c";
    std::ofstream(probe) << "#include <" << name << ">\nint main(void){return 0;}\n";
    return known[name] = spawn_wait({toolchain().cc.string(), "-fsyntax-only", probe.string()}, {}, scratch / "header_probe.log") == 0;
}

bool satisfied(const std::vector<std::string>& needs, const fs::path& scratch) {
    for (const auto& n : needs) {
        if (n == "vulkan" && !have_header("vulkan/vulkan.h", scratch)) return false;
        if (n.compare(0, 7, "header:") == 0 && !have_header(n.substr(7), scratch)) return false;
        if (n == "glslang" && glslang().empty()) return false;
    }
    return true;
}

// The date of the last change in a folder: a shader may include another file of its own.
fs::file_time_type newest(const fs::path& folder) {
    std::error_code ec;
    auto last = fs::file_time_type::min();
    for (const auto& entry : fs::directory_iterator(folder, ec)) last = std::max(last, fs::last_write_time(entry, ec));
    return last;
}

// The optional blocks the machine can build are folded into the program; their shaders become headers.
void fold_blocks(Program& prog, const fs::path& project, const fs::path& build_dir) {
    const fs::path gen = build_dir / "gen";
    for (Program& b : prog.blocks) {
        if (!satisfied(b.needs, gen)) continue;
        bool ok = true;
        for (const Spirv& sp : b.spirv) {
            const fs::path header = gen / sp.header, shader = project / sp.shader;
            std::error_code ec;
            if (fs::is_regular_file(header, ec) && fs::last_write_time(header, ec) >= newest(shader.parent_path())) continue;
            std::vector<std::string> command{glslang().string(), "-V"};
            command.insert(command.end(), sp.options.begin(), sp.options.end());
            command.insert(command.end(), {"--target-env", "vulkan1.0", "--vn", sp.var, "-o", header.string(), shader.string()});
            if (spawn_wait(command, {}, header.string() + ".log") != 0) { ok = false; break; }
        }
        if (!ok) continue;
        auto add = [](auto& to, const auto& from) { to.insert(to.end(), from.begin(), from.end()); };
        add(prog.includes, b.includes); add(prog.defines, b.defines); add(prog.libs, b.libs);
        add(prog.flags, b.flags); add(prog.ldflags, b.ldflags); add(prog.sources, b.sources);
        if (!b.spirv.empty()) prog.includes.push_back(fs::absolute(gen).string());   // the others are relative to the project
        prog.sdl2 = prog.sdl2 || b.sdl2;
    }
    prog.blocks.clear();
}

}  // namespace

bool direct_possible(const fs::path& project) {
    if (getenv("M0BOY_CMAKE")) return false;   // the escape hatch back to CMake
    return fs::is_regular_file(project / kManifest) && !toolchain().cc.empty();
}

std::vector<std::string> direct_programs(const fs::path& project) {
    std::vector<std::string> names;
    for (const auto& p : parse(project)) names.push_back(p.name);
    return names;
}

int direct_run(const fs::path& program, const std::vector<std::string>& args, const fs::path& cwd, const fs::path& log) {
    std::vector<std::string> av = {program.string()};
    av.insert(av.end(), args.begin(), args.end());
    return spawn_wait(av, cwd, log);
}

static std::vector<fs::path> direct_build_in(const fs::path& project, const DirectOptions& options) {
    const Toolchain& tc = toolchain();
    if (tc.cc.empty()) throw std::runtime_error("no C compiler found (M0BOY_CC, toolchain/ beside the program, or gcc in PATH)");
    std::vector<Program> programs = parse(project);
    for (Program& prog : programs) fold_blocks(prog, project, options.build_dir);
    // Binutils may use the system code page even when the caller uses UTF-8.
    // Compile and train in the same directory so object and profile paths stay relative.
    fs::path cwd;
    DirectOptions flags = options;
#ifdef _WIN32
    cwd = fs::absolute(options.build_dir);
#endif
    const auto argument = [&](const fs::path& file) {
        if (cwd.empty()) return file.string();
        const auto relative = fs::absolute(file).lexically_relative(cwd);
        return relative.empty() ? file.string() : relative.generic_string();
    };
    if (!flags.pgo_dir.empty()) flags.pgo_dir = argument(flags.pgo_dir);
    const Flavour fl = flavour(flags);
    fs::create_directories(options.build_dir);
    std::vector<fs::path> built;

    for (const Program& prog : programs) {
        // programs compiled alike share their objects: a key of everything that shapes a compilation but the file
        std::string shape = prog.cstd + prog.cxxstd + (prog.sdl2 ? "sdl2" : "") + (fl.lto && prog.lto ? "lto" : "");
        for (const auto* v : {&prog.includes, &prog.defines, &prog.flags}) for (const auto& w : *v) shape += "\x01" + w;
        char key[24];
        snprintf(key, sizeof key, "%08zx", std::hash<std::string>{}(shape) & 0xffffffffu);
        const fs::path objdir = options.build_dir / "obj" / key;
        fs::create_directories(objdir);
        struct Job { Source src; fs::path object, source; std::vector<std::string> command; std::string line; };
        std::vector<Job> jobs;
        const bool lto = fl.lto && prog.lto && tc.gnu;
        for (const Source& s : prog.sources) {
            Job j;
            j.src = s;
            j.source = project / s.file;
            std::string id = s.file.generic_string();
            for (const auto& f : s.flags) id += "\x01" + f;
            char tag[24];
            snprintf(tag, sizeof tag, "%08zx", std::hash<std::string>{}(id) & 0xffffffffu);
            j.object = objdir / (s.file.filename().string() + "." + tag + ".o");
            std::vector<std::string>& c = j.command;
            c = {s.cxx ? tc.cxx.string() : tc.cc.string(), "-c", s.cxx ? "-std=" + prog.cxxstd : "-std=" + prog.cstd, "-O3", "-DNDEBUG"};
            c.insert(c.end(), fl.compile.begin(), fl.compile.end());
            c.insert(c.end(), fl.both.begin(), fl.both.end());
            if (lto) c.push_back("-flto=auto");
            for (const auto& i : prog.includes) c.push_back("-I" + argument(project / i));
            for (const auto& d : prog.defines) c.push_back("-D" + d);
            if (prog.sdl2) for (const auto& f : sdl2_flags().cflags) c.push_back(f);
            c.insert(c.end(), prog.flags.begin(), prog.flags.end());
            c.insert(c.end(), s.flags.begin(), s.flags.end());   // after the defaults: an -O of the source wins
            c.insert(c.end(), {"-MMD", "-MF", argument(j.object) + ".d", "-o", argument(j.object), argument(j.source)});
            for (const auto& a : c) j.line += a + " ";
            jobs.push_back(std::move(j));
        }

        std::atomic<size_t> next{0};
        std::atomic<size_t> rebuilt{0};
        std::mutex mu;
        std::string failure;
        auto worker = [&] {
            for (;;) {
                const size_t i = next++;
                if (i >= jobs.size()) return;
                {
                    std::lock_guard<std::mutex> lock(mu);
                    if (!failure.empty()) return;
                }
                Job& j = jobs[i];
                if (up_to_date(j.object, j.source, j.line, cwd)) continue;
                const fs::path log = j.object.string() + ".log";
                const int rc = spawn_wait(j.command, cwd, log);
                if (rc != 0) {
                    std::lock_guard<std::mutex> lock(mu);
                    if (failure.empty()) failure = j.source.string() + ": compile failed (" + std::to_string(rc) + ")\n" + slurp(log);
                    return;
                }
                std::ofstream(j.object.string() + ".cmd", std::ios::binary) << j.line;
                std::error_code ec;
                fs::remove(log, ec);
                rebuilt++;
                if (!options.quiet) std::cerr << "m0boy: compiled " << j.source.filename().string() << std::endl;
            }
        };
        std::vector<std::thread> pool;
        const unsigned n = std::max(1u, std::min<unsigned>(options.jobs, (unsigned)jobs.size() ? (unsigned)jobs.size() : 1u));
        for (unsigned t = 0; t < n; t++) pool.emplace_back(worker);
        for (auto& t : pool) t.join();
        if (!failure.empty()) throw std::runtime_error(failure);

        // link: C++ sources need the C++ driver
        bool any_cxx = false;
        for (const auto& j : jobs) any_cxx = any_cxx || j.src.cxx;
        const fs::path exe = options.build_dir / m0proc::exe_name(prog.name);
        std::vector<std::string> link = {any_cxx ? tc.cxx.string() : tc.cc.string()};
        for (const auto& j : jobs) link.push_back(argument(j.object));
        link.insert(link.end(), fl.both.begin(), fl.both.end());
        if (lto) link.insert(link.end(), {"-flto=auto", "-O3"});
        if (prog.strip) link.push_back("-s");
#ifdef _WIN32
        // the reduced toolchain ships no libgcc_s import library, and a game must run without any DLL next to it
        link.push_back("-static");
#endif
        link.insert(link.end(), prog.ldflags.begin(), prog.ldflags.end());
        link.insert(link.end(), {"-o", argument(exe)});
        for (const auto& l : prog.libs) link.push_back("-l" + l);
        if (prog.sdl2) for (const auto& l : sdl2_flags().libs) link.push_back(l);
        std::string line;
        for (const auto& a : link) line += a + " ";
        const fs::path cmdfile = exe.string() + ".cmd";
        std::error_code ec;
        const bool fresh = rebuilt == 0 && fs::is_regular_file(exe, ec) && slurp(cmdfile) == line;
        if (!fresh) {
            const fs::path log = exe.string() + ".log";
            const int rc = spawn_wait(link, cwd, log);
            if (rc != 0) throw std::runtime_error(exe.string() + ": link failed (" + std::to_string(rc) + ")\n" + slurp(log));
            std::ofstream(cmdfile, std::ios::binary) << line;
            fs::remove(log, ec);
        }
        built.push_back(exe);
    }
    return built;
}

/* gcc's lto-wrapper hands its commands to /bin/sh with a quoting that an
 * apostrophe in a path breaks ("Bonk's Big Adventure.deepeel"): such a build
 * directory is reached through a symlink with a plain name. */
std::vector<fs::path> direct_build(const fs::path& project, const DirectOptions& options) {
#ifdef _WIN32
    return direct_build_in(project, options);
#else
    const std::string real = options.build_dir.string();
    if (real.find_first_of("'\"`$\\") == std::string::npos) return direct_build_in(project, options);
    std::error_code ec;
    fs::create_directories(options.build_dir, ec);
    const char* tmp = std::getenv("TMPDIR");
    const fs::path base = tmp && *tmp ? fs::path(tmp) : fs::temp_directory_path(ec);
    const fs::path link = base / ("m0b-" + std::to_string(std::hash<std::string>{}(real)));
    /* the link stays: a PGO training run writes its profile to the path the
     * program was built with, and would recreate it as a plain directory */
    const fs::path target = fs::absolute(options.build_dir);
    if (!(fs::is_symlink(link, ec) && fs::read_symlink(link, ec) == target)) {
        fs::remove_all(link, ec);
        fs::create_directory_symlink(target, link, ec);
        if (ec) return direct_build_in(project, options);
    }
    DirectOptions o = options;
    o.build_dir = link;
    const std::string pgo = options.pgo_dir.string();
    if (pgo.compare(0, real.size(), real) == 0) o.pgo_dir = link / pgo.substr(real.size() + (pgo.size() > real.size()));
    std::vector<fs::path> out = direct_build_in(project, o);
    const std::string from = link.string();
    for (fs::path& f : out) {
        const std::string t = f.string();
        if (t.compare(0, from.size(), from) == 0) f = fs::path(real + t.substr(from.size()));
    }
    return out;
#endif
}

}  // namespace m0build
