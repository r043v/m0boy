/* External Z80 CPU corpus runner: SingleStepTests-style vectors on stdin
 * (interpreter and fast path, both compared with the corpus) and ZEXALL
 * .com binaries through a minimal CP/M BDOS harness.  No corpus is stored
 * in the tree. */
#include "z80.h"
#include "z80_ops.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

static uint8_t mem[65536];
static uint8_t rd(void *, uint16_t a) { return mem[a]; }
static void wr(void *, uint16_t a, uint8_t v) { mem[a] = v; }
static uint8_t io_in(void *, uint16_t) { return 0xff; }
static void io_out(void *, uint16_t, uint8_t) {}

static inline uint8_t z80_load(z80_t *z, uint16_t a) { (void)z; return mem[a]; }
static inline void z80_save(z80_t *z, uint16_t a, uint8_t v) { (void)z; mem[a] = v; }
#define Z80_NATIVE_READ z80_load
#define Z80_NATIVE_WRITE z80_save
#define Z80_FAST_FETCH(a) (mem[(uint16_t)(a)])
#include "z80_fast.h"

struct Regs {
    unsigned long v[17] = {0};
    // pc sp a b c d e f h l i r im iff1 iff2 ei_delay halted
};
static void apply(z80_t &c, const Regs &g) {
    memset(&c, 0, sizeof c);
    c.read = rd; c.write = wr; c.in = io_in; c.out = io_out;
    c.pc = (uint16_t)g.v[0]; c.sp = (uint16_t)g.v[1];
    c.a = (uint8_t)g.v[2]; c.b = (uint8_t)g.v[3]; c.c = (uint8_t)g.v[4];
    c.d = (uint8_t)g.v[5]; c.e = (uint8_t)g.v[6]; c.f = (uint8_t)g.v[7];
    c.h = (uint8_t)g.v[8]; c.l = (uint8_t)g.v[9];
    c.i = (uint8_t)g.v[10]; c.r = (uint8_t)g.v[11];
    c.im = (uint8_t)g.v[12]; c.iff1 = (uint8_t)g.v[13]; c.iff2 = (uint8_t)g.v[14];
    c.ei_delay = (uint8_t)g.v[15]; c.halted = (uint8_t)g.v[16];
}
static void grab(const z80_t &c, Regs &g) {
    g.v[0] = c.pc; g.v[1] = c.sp; g.v[2] = c.a; g.v[3] = c.b; g.v[4] = c.c;
    g.v[5] = c.d; g.v[6] = c.e; g.v[7] = c.f; g.v[8] = c.h; g.v[9] = c.l;
    g.v[10] = c.i; g.v[11] = c.r; g.v[12] = c.im; g.v[13] = c.iff1;
    g.v[14] = c.iff2; g.v[15] = c.ei_delay; g.v[16] = c.halted;
}
static void put16(uint16_t a, uint16_t v) { mem[a] = (uint8_t)v; mem[(uint16_t)(a + 1)] = (uint8_t)(v >> 8); }

static bool read_vals(std::istream &in, Regs &g) {
    for (int i = 0; i < 17; i++) if (!(in >> g.v[i])) return false;
    return true;
}
static bool read_regs(std::istream &in, Regs &g) {
    std::string tag;
    if (!(in >> tag)) return false;
    return read_vals(in, g);
}
static int vectors() {
    unsigned long cases = 0, failures = 0;
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) continue;
        if (line.rfind("CASE", 0) != 0) { std::cerr << "bad vector header: " << line << "\n"; return 2; }
        std::istringstream h(line);
        std::string tag, name;
        h >> tag; std::getline(h, name);
        Regs init, expected;
        if (!read_regs(std::cin, init)) { std::cerr << "bad I line\n"; return 2; }
        size_t nm = 0;
        std::string mt;
        if (!(std::cin >> mt >> nm)) return 2;
        std::vector<std::pair<uint16_t, uint8_t>> imem;
        for (size_t i = 0; i < nm; i++) {
            unsigned a, v;
            if (!(std::cin >> a >> v)) return 2;
            imem.emplace_back((uint16_t)a, (uint8_t)v);
        }
        std::string ft;
        if (!(std::cin >> ft)) return 2;
        unsigned long mask = 0;
        if (!(std::cin >> std::hex >> mask >> std::dec)) return 2;
        if (!read_vals(std::cin, expected)) return 2;
        size_t nw = 0; std::string wt;
        if (!(std::cin >> wt >> nw)) return 2;
        std::vector<std::pair<uint16_t, uint8_t>> fmem;
        for (size_t i = 0; i < nw; i++) {
            unsigned a, v;
            if (!(std::cin >> a >> v)) return 2;
            fmem.emplace_back((uint16_t)a, (uint8_t)v);
        }
        std::string end;
        if (!(std::cin >> end)) return 2;

        uint8_t ref_mem[65536];
        Regs got[2];
        int cyc[2];
        for (int fast = 0; fast < 2; fast++) {
            memset(mem, 0, sizeof mem);
            for (auto &kv : imem) mem[kv.first] = kv.second;
            z80_t c{};
            apply(c, init);
            cyc[fast] = fast ? (int)z80_step_fast(&c) : (int)z80_step(&c);
            grab(c, got[fast]);
            if (fast == 0) memcpy(ref_mem, mem, sizeof mem);
        }
        bool ok = true;
        for (int i = 0; i < 17; i++)
            if ((mask >> i) & 1) {
                if (got[0].v[i] != expected.v[i] || got[1].v[i] != expected.v[i]) {
                    if (failures < 20)
                        std::cerr << "seed " << name << " field " << i << ": got "
                                  << got[0].v[i] << "/" << got[1].v[i] << " expected " << expected.v[i] << "\n";
                    ok = false;
                }
            }
        for (auto &kv : fmem)
            if (mem[kv.first] != kv.second || ref_mem[kv.first] != kv.second) {
                if (failures < 20)
                    std::cerr << "seed " << name << " mem " << std::hex << kv.first << " got "
                              << (int)ref_mem[kv.first] << "/" << (int)mem[kv.first] << " expected " << (int)kv.second << std::dec << "\n";
                ok = false;
            }
        if (memcmp(ref_mem, mem, sizeof mem) != 0 || memcmp(&got[0], &got[1], sizeof(Regs)) != 0 || cyc[0] != cyc[1]) {
            if (failures < 20) std::cerr << "seed " << name << " interpreter/fast path differ\n";
            ok = false;
        }
        cases++;
        if (!ok) failures++;
    }
    std::cout << "z80 vectors: " << cases << " cases, " << failures << " failure(s), interpreter and fast path\n";
    return failures ? 1 : 0;
}

static bool bdos_run(const std::vector<uint8_t> &image, bool fast,
                     std::string &out, Regs &final_regs, std::string &err) {
    memset(mem, 0, sizeof mem);
    if (image.size() > 0xef00) { err = "program too large"; return false; }
    memcpy(mem + 0x100, image.data(), image.size());
    mem[0] = 0x76; mem[1] = 0x00;
    z80_t c{};
    memset(&c, 0, sizeof c);
    c.read = rd; c.write = wr; c.in = io_in; c.out = io_out;
    c.pc = 0x0100; c.sp = 0xdf00;
    uint64_t steps = 0;
    const uint64_t limit = 500000000ull;
    while (steps < limit) {
        if (c.pc == 0x0005) {
            const unsigned fn = c.c;
            if (fn == 2) out.push_back((char)c.e);
            else if (fn == 9) {
                uint16_t at = (uint16_t)(c.d << 8 | c.e);
                for (unsigned k = 0; k < 8192; k++) {
                    uint8_t ch = mem[at++];
                    if (ch == '$') break;
                    out.push_back((char)ch);
                }
            } else if (fn == 0) { grab(c, final_regs); return true; }
            else { /* unknown BDOS: return zero */ }
            uint16_t sp = c.sp;
            uint8_t lo = mem[sp++], hi = mem[sp++];
            c.sp = sp;
            c.pc = (uint16_t)(lo | (hi << 8));
            steps++;
            continue;
        }
        if (c.pc == 0 && steps > 0) { grab(c, final_regs); return true; }
        if (c.halted || c.fault) { grab(c, final_regs); return true; }
        unsigned t = fast ? z80_step_fast(&c) : z80_step(&c);
        if (!t && !c.halted && !c.fault) { err = "z80 made no progress"; return false; }
        steps++;
    }
    err = "instruction budget exhausted";
    return false;
}

static int zexall(const char *path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) { std::cerr << "cannot open " << path << "\n"; return 2; }
    std::vector<uint8_t> image((std::istreambuf_iterator<char>(f)), {});
    std::string out[2], err;
    Regs fin[2];
    for (int k = 0; k < 2; k++) {
        if (!bdos_run(image, k == 1, out[k], fin[k], err)) {
            std::cerr << "z80 com " << (k ? "fast" : "interp") << ": " << err << "\n";
            return 1;
        }
    }
    if (out[0] != out[1]) {
        std::cerr << "z80 com: interpreter/fast path output differs\n";
        return 1;
    }
    if (memcmp(&fin[0], &fin[1], sizeof(Regs)) != 0) {
        std::cerr << "z80 com: interpreter/fast path final state differs\n";
        return 1;
    }
    std::cout << out[0];
    bool have_complete = out[0].find("Tests complete") != std::string::npos ||
                         out[0].find("OK") != std::string::npos;
    bool error = out[0].find("ERROR") != std::string::npos;
    std::cerr << "z80 com: " << out[0].size() << " bytes of output, interpreter and fast path agree\n";
    if (!have_complete || error) {
        std::cerr << "z80 com: corpus did not report success\n";
        return 1;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--vectors")) return vectors();
    if (argc == 3 && !strcmp(argv[1], "--zexall")) return zexall(argv[2]);
    std::cerr << "usage: test_z80_corpus --vectors | --zexall FILE\n";
    return 2;
}
