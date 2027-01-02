/* DOS flat LE project generation.  The generator loads the LE objects with
 * the same rules as targets/dos/runtime/dos_le.c, maps deepeel's coverage
 * (file offsets) back to the loaded guest addresses through the original
 * m0boy/deepeel_cov.h reader, and emits guarded C regions with the shared
 * x86 decoder.  The generated project embeds the LE program, runs the
 * regions first and falls back to dos_x86_execute for everything else
 * (--interp forces the interpreter oracle). */
#include "../../../../targets/dos/runtime/dos_mz.h"
#include "m0boy/dos_generator.h"
#include "m0boy/deepeel_cov.h"
#include "m0boy/dos_emitter.h"
#include "m0boy/console_project.h"
#include <cstdio>
#include <algorithm>
#include <cstring>
#include <fstream>
#include <set>
#include <sstream>
#include <stdexcept>

namespace m0boy::dos {
namespace fs = std::filesystem;
namespace {

std::string read(const fs::path& path) {
    std::ifstream file(path);
    if (!file) throw std::runtime_error("Cannot read template: " + path.string());
    return {std::istreambuf_iterator<char>(file), {}};
}
void write(const fs::path& path, const std::string& data) {
    std::ofstream file(path);
    if (!file || !(file << data)) throw std::runtime_error("Cannot write generated file: " + path.string());
}
void copy_template(const fs::path& from, const fs::path& to) {
    fs::copy_file(from, to, fs::copy_options::overwrite_existing);
}
std::string bytes_c(const uint8_t *data, size_t n) {
    std::ostringstream out;
    for (size_t i = 0; i < n; ++i) {
        char b[8];
        snprintf(b, sizeof b, "0x%02X,", data[i]);
        out << b;
        if ((i & 15) == 15 || i + 1 == n) out << "\n";
    }
    return out.str();
}
uint16_t u16(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
uint32_t u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
bool fits(size_t capacity, uint64_t offset, uint64_t length) {
    return offset <= capacity && length <= capacity - offset;
}

struct LoadedLe {
    std::vector<uint8_t> mem;            /* loaded guest linear memory */
    uint32_t entry = 0;
    uint32_t code_start = 0, code_end = 0;
    std::vector<int32_t> file_to_guest;  /* original file offset -> guest linear, -1 */
};

bool load_le(const std::string& file, LoadedLe& out, std::string& error) {
    const auto *bytes = reinterpret_cast<const uint8_t *>(file.data());
    const size_t size = file.size();
    if (size < 64 || bytes[0] != 'M' || bytes[1] != 'Z') {
        error = "DOS program is not an MZ file";
        return false;
    }
    const uint32_t header = u32(bytes + 60);
    if (!fits(size, header, 0x84) || std::memcmp(bytes + header, "LE\0\0", 4) != 0) {
        error = "DOS program is not a flat LE/DPMI image";
        return false;
    }
    const uint8_t *h = bytes + header;
    const uint32_t pages = u32(h + 0x14), page_size = u32(h + 0x28), tail = u32(h + 0x2c);
    const uint32_t objects = u32(h + 0x44), code = u32(h + 0x18), stack = u32(h + 0x20);
    const uint32_t ip = u32(h + 0x1c), sp = u32(h + 0x24), data = u32(h + 0x80);
    const uint64_t obj = (uint64_t)header + u32(h + 0x40);
    const uint64_t map = (uint64_t)header + u32(h + 0x48);
    const uint64_t fixpages = (uint64_t)header + u32(h + 0x68);
    const uint64_t records = (uint64_t)header + u32(h + 0x6c);
    if (u16(h + 8) != 2 || u32(h + 0x74) || objects > 255) {
        error = "unsupported LE header";
        return false;
    }
    if (!pages || !page_size || tail > page_size || !code || !stack ||
        code > objects || stack > objects || !fits(size, obj, 24ull * objects) ||
        !fits(size, map, 4ull * pages) || !fits(size, fixpages, 4ull * (pages + 1ull))) {
        error = "invalid LE tables";
        return false;
    }
    const uint32_t fixsize = u32(bytes + fixpages + 4ull * pages);
    if (records < fixpages + 4ull * (pages + 1ull) || !fits(size, records, fixsize) ||
        records + fixsize > data) {
        error = "invalid LE fixup tables";
        return false;
    }
    const uint8_t *code_obj = bytes + obj + 24u * (code - 1);
    const uint8_t *stack_obj = bytes + obj + 24u * (stack - 1);
    if (ip >= u32(code_obj) || sp > u32(stack_obj)) {
        error = "invalid LE entry or stack";
        return false;
    }
    const uint64_t capacity = 16ull << 20;
    uint32_t prior_end = 0, prior_page = 0;
    for (unsigned i = 0; i < objects; ++i) {
        const uint8_t *o = bytes + obj + 24u * i;
        uint32_t len = u32(o), base = u32(o + 4);
        uint32_t first = u32(o + 12), count = u32(o + 16);
        if (!fits(capacity, base, len) || (uint64_t)base + len > UINT32_MAX) {
            error = "LE object does not fit";
            return false;
        }
        if (base < prior_end || (count && (!first || first <= prior_page ||
            (uint64_t)first + count - 1 > pages || (uint64_t)(count - 1) * page_size >= len))) {
            error = "unsupported LE object layout";
            return false;
        }
        prior_end = base + len;
        if (count) prior_page = first + count - 1;
    }
    out.mem.assign(prior_end, 0);
    out.file_to_guest.assign(size, -1);
    std::vector<int32_t> guest_to_file(prior_end, -1);
    for (unsigned i = 0; i < objects; ++i) {
        const uint8_t *o = bytes + obj + 24u * i;
        uint32_t len = u32(o), base = u32(o + 4);
        uint32_t first = u32(o + 12), count = u32(o + 16);
        for (uint32_t j = 0; j < count; ++j) {
            uint32_t page = first - 1 + j, offset = j * page_size;
            const uint8_t *p = bytes + map + 4ull * page;
            uint32_t disk = ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
            if (p[3] || !disk || disk > pages) {
                error = "unsupported LE page map";
                return false;
            }
            uint32_t length = disk == pages && tail ? tail : page_size;
            uint64_t src = data + (uint64_t)(disk - 1) * page_size;
            if (!fits(size, src, length)) {
                error = "LE page outside the file";
                return false;
            }
            if (length > len - offset) length = len - offset;
            std::memcpy(out.mem.data() + base + offset, bytes + src, length);
            for (uint32_t k = 0; k < length; ++k) {
                guest_to_file[base + offset + k] = (int32_t)(src + k);
                out.file_to_guest[src + k] = (int32_t)(base + offset + k);
            }
            uint32_t begin = u32(bytes + fixpages + 4ull * page);
            uint32_t end = u32(bytes + fixpages + 4ull * (page + 1));
            if (begin > end || end > fixsize) {
                error = "invalid LE fixup page range";
                return false;
            }
            for (uint32_t at = begin; at < end;) {
                const uint8_t *r = bytes + records + at;
                if (end - at < 7) { error = "truncated LE fixup"; return false; }
                if (r[0] != 7 || (r[1] != 0 && r[1] != 0x10)) {
                    error = "unsupported LE fixup record";
                    return false;
                }
                unsigned rbytes = r[1] ? 9 : 7;
                if (end - at < rbytes || !r[4] || r[4] > objects) {
                    error = "invalid LE fixup record";
                    return false;
                }
                int32_t displacement = (int32_t)u16(r + 2);
                if (displacement >= 0x8000) displacement -= 0x10000;
                int64_t where = (int64_t)offset + displacement;
                const uint8_t *target = bytes + obj + 24u * (r[4] - 1);
                uint32_t dest = r[1] ? u32(r + 5) : u16(r + 5);
                if (where < 0 || !fits(len, (uint64_t)where, 4) || dest > u32(target)) {
                    error = "invalid LE relocation target";
                    return false;
                }
                const uint32_t value = u32(target + 4) + dest;
                for (unsigned k = 0; k < 4; ++k)
                    out.mem[base + (uint32_t)where + k] = (uint8_t)(value >> (8 * k));
                at += rbytes;
            }
        }
    }
    out.code_start = u32(code_obj + 4);
    out.code_end = out.code_start + u32(code_obj);
    out.entry = out.code_start + ip;
    return true;
}

/* MZ/COM real mode: the flat view is the first MiB as the host loads it. */
bool load_real(const std::string& file, bool com, LoadedLe& out, std::string& error) {
    out.mem.assign(0x100000, 0);
    DosMzEntry e;
    if (!dos_mz_load(reinterpret_cast<const uint8_t *>(file.data()), file.size(), com, out.mem.data(), &e)) {
        error = "DOS program is not a loadable MZ or COM file";
        return false;
    }
    out.mem.resize(DOS_MZ_BASE + e.load_size);
    out.file_to_guest.assign(file.size(), -1);
    for (uint32_t i = 0; i < e.load_size; ++i)
        out.file_to_guest[e.file_base + i] = (int32_t)(DOS_MZ_BASE + i);
    out.code_start = DOS_MZ_BASE;
    out.code_end = DOS_MZ_BASE + e.load_size;
    out.entry = ((uint32_t)e.cs << 4) + e.ip;
    return true;
}

} // namespace

bool generate(const fs::path& program, const GenerateOptions& o, GenerateStats& stats, std::string& error) {
    try {
        std::string note;
        const auto info = inspect(program, note);
        if (!info) { error = note; return false; }
        const bool le = info->mapper == "LE", com = info->mapper == "COM";
        std::ifstream in(program, std::ios::binary);
        if (!in) { error = "Cannot read " + program.string(); return false; }
        const std::string data((std::istreambuf_iterator<char>(in)), {});
        const size_t size = data.size();
        LoadedLe loaded;
        if (le ? !load_le(data, loaded, error) : !load_real(data, com, loaded, error)) return false;
        const auto tpl = o.meta_templates.parent_path() / "dos";
        if (!fs::is_regular_file(tpl / "runtime" / "dos_x86.c")) {
            error = "The DOS templates are missing at " + tpl.string();
            return false;
        }
        if (o.target != TargetId::desktop) {
            error = "DOS projects target the desktop harness (--target desktop)";
            return false;
        }
        if (fs::exists(o.output) && !fs::is_empty(o.output)) {
            const auto marker = o.output / "dos-project.txt";
            if (!fs::exists(marker))
                throw std::runtime_error("Output directory is not a DOS project; choose a fresh directory");
        }
        fs::create_directories(o.output / "src");
        fs::create_directories(o.output / "host");
        const fs::path src = o.output / "src";
        copy_template(tpl / "runtime" / "dos_x86.h", src / "dos_x86.h");
        copy_template(tpl / "runtime" / "dos_le.h", src / "dos_le.h");
        copy_template(tpl / "runtime" / "dos_mz.h", src / "dos_mz.h");
        copy_template(tpl / "runtime" / "dos_services.h", src / "dos_services.h");
        copy_template(tpl / "runtime" / "dos_stk.h", src / "dos_stk.h");
        copy_template(tpl / "runtime" / "dos_memext.h", src / "dos_memext.h");
        copy_template(tpl / "runtime" / "dos_console.h", src / "dos_console.h");
        copy_template(tpl / "runtime" / "dos_assets.h", src / "dos_assets.h");
        copy_template(tpl / "runtime" / "dos_hash.h", src / "dos_hash.h");
        copy_template(tpl / "runtime" / "dos_gen.h", src / "dos_gen.h");
        copy_template(o.meta_templates.parent_path() / "common" / "runtime" / "x86_gen.h", src / "x86_gen.h");
        for (const char *name : {"m0_partial_cov.h", "m0_train.h"})
            copy_template(o.meta_templates.parent_path() / "common" / "runtime" / name, src / name);
        for (const char *name : {"dos_x86.c", "dos_le.c", "dos_services.c", "dos_stk.c", "dos_assets.c", "dos_memext.c"})
            copy_template(tpl / "runtime" / name, src / name);
        write(src / "dos_cart.c",
              "/* The DOS program, generated by m0recomp. */\n#include <stdint.h>\n\n"
              "const uint8_t dos_program[] = {\n" +
              bytes_c(reinterpret_cast<const uint8_t *>(data.data()), size) + "};\n"
              "const unsigned dos_program_size = sizeof dos_program;\n"
              "const char dos_program_name[] = \"" + program.filename().string() + "\";\n");

        /* deepeel coverage: read through the one common reader; lines are
         * file offsets, mapped to the loaded guest addresses. */
        std::set<uint32_t> starts;
        std::set<uint32_t> executed;
        /* code the program built in RAM: the host's M0_RAMCODE records */
        std::vector<uint8_t> patched;
        for (const auto& path : o.coverage) {
            std::ifstream cov(path);
            if (!cov) { error = "Cannot read coverage file: " + path.string(); return false; }
            std::string head;
            std::getline(cov, head);
            if (!head.empty() && head.back() == '\r') head.pop_back();
            if (head.rfind("# m0 dos ramcode v1", 0) == 0) {
                for (std::string line; std::getline(cov, line);) {
                    unsigned at = 0;
                    char hex[31] = {};
                    if (std::sscanf(line.c_str(), "%x %30[0-9a-f]", &at, hex) != 2 || std::strlen(hex) != 30 ||
                        at > 0x100000u - 15u) {
                        error = path.string() + ": bad ramcode line: " + line;
                        return false;
                    }
                    if (loaded.mem.size() < at + 15u) loaded.mem.resize(at + 15u, 0);
                    if (patched.size() < at + 15u) patched.resize(at + 15u, 0);
                    /* the first record of a byte wins; the entry guards compare
                     * the bytes, so another version stays with the interpreter */
                    for (unsigned k = 0; k < 15; ++k) {
                        if (patched[at + k]) continue;
                        loaded.mem[at + k] = (uint8_t)std::stoul(std::string(hex + 2 * k, 2), nullptr, 16);
                        patched[at + k] = 1;
                    }
                    starts.insert(at);
                }
                continue;
            }
            if (!m0boy::deepeel::is_cov_header(head)) {
                error = path.string() + ": not a deepeel coverage v1 file";
                return false;
            }
            cov.clear();
            cov.seekg(0);
            m0boy::deepeel::each_cov_line(cov, [&](const m0boy::deepeel::CovLine& l) {
                const uint32_t at = l.at();
                if (at >= data.size()) return;
                if (loaded.file_to_guest[at] < 0) return;
                if (!l.code()) return;
                executed.insert(at);
                /* deepeel's kStart flag names the instruction heads; no
                 * start is guessed from the other code bytes */
                if (l.flags & m0boy::deepeel::kStart)
                    starts.insert((uint32_t)loaded.file_to_guest[at]);
            });
        }
        stats.covered = executed.size();

        std::string config = "#pragma once\n";
        std::string defs;
        std::string native_source;
        if (!o.interpret) {
            EmitOptions emit;
            emit.memory = loaded.mem;
            emit.real16 = !le;
            emit.starts.assign(starts.begin(), starts.end());
            EmitStats es;
            const std::string code = emit_code(emit, es);
            if (!code.empty()) {
                write(src / "dos_gen.c", code);
                config += "#ifndef DOS_GEN_NATIVE\n#define DOS_GEN_NATIVE 1\n#endif\n";
                defs += " DOS_GEN_NATIVE=1";
                native_source = "src/dos_gen.c";
                stats.compiled = es.compiled;
                stats.regions = es.regions;
                stats.entries = es.entries;
            }
        }
        if (com) config += "#define DOS_PROGRAM_COM 1\n";
        write(src / "dos_config.h", config);
        for (const char *name : {"dos_gen_host.c", "dos_scout.c", "dos_scout.h"})
            copy_template(tpl / "host" / name, o.output / "host" / name);
        /* the window every m0boy program opens */
        for (const char* name : {"dos_window.c", "dos_window.h"})
            copy_template(tpl / "host" / name, o.output / "host" / name);
        for (const char* name : {"pc_frontend.c", "pc_frontend.h"})
            copy_template(tpl.parent_path() / "consoles/pc" / name, o.output / "host" / name);
        std::string sources = "${SRC}/dos_x86.c ${SRC}/dos_le.c ${SRC}/dos_services.c "
                              "${SRC}/dos_stk.c ${SRC}/dos_memext.c ${SRC}/dos_assets.c ${SRC}/dos_cart.c";
        if (!native_source.empty()) sources += " ${SRC}/dos_gen.c";
        write(o.output / "host" / "CMakeLists.txt",
              "cmake_minimum_required(VERSION 3.20)\nproject(" + o.name + "_dos_host C)\n"
              "set(CMAKE_C_STANDARD 11)\n"
              "if(NOT CMAKE_BUILD_TYPE)\n    set(CMAKE_BUILD_TYPE Release)\nendif()\n"
              "set(SRC ${CMAKE_CURRENT_SOURCE_DIR}/../src)\n"
              "add_executable(" + o.name + "_host dos_gen_host.c dos_scout.c " + sources + ")\n"
              "target_include_directories(" + o.name + "_host PRIVATE ${SRC})\n"
              "target_compile_definitions(" + o.name + "_host PRIVATE" + defs + ")\n"
              "target_compile_options(" + o.name + "_host PRIVATE -O2 -w)\n"
              "target_link_libraries(" + o.name + "_host PRIVATE m)\n"
              "find_package(SDL2 QUIET)\n"
              "if(SDL2_FOUND)\n"
              "    target_sources(" + o.name + "_host PRIVATE dos_window.c pc_frontend.c)\n"
              "    target_compile_definitions(" + o.name + "_host PRIVATE DOS_HOST_SDL=1)\n"
              "    target_link_libraries(" + o.name + "_host PRIVATE SDL2::SDL2)\n"
              "endif()\n");
        write(o.output / "dos-project.txt", "desktop\n");
        write(o.output / "README.md",
              "# DOS project: " + o.name + "\n\n"
              "The " + info->mapper + " program on the shared x86 runtime (" +
              (native_source.empty() ? std::string("interpreter, --interp")
                                     : std::string("translated regions + interpreter fallback")) +
              ").\n\nHost: cmake -G Ninja -S host -B host/build && ninja -C host/build\n"
              "Run: host/build/" + o.name + "_host [--video] [--steps N] [--frames N] [--interp] "
              "[--ram-dump f] [--ppm f]\n");
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}

} // namespace m0boy::dos
