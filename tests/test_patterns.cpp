/* The common loop analyser on hand-written instruction sequences: one accepted
 * and one refused case per condition of the plan's table. */
#include "m0boy/pattern_loop.h"
#include "../targets/pce/runtime/huc6280_poll.h"
#include "../recompiler/src/cpu/m68k/patterns.h"
#include "../recompiler/src/cpu/armv4t/patterns.h"
#include "m0boy/patterns.h"

#include <map>
#include <cstdio>
#include <cstring>

using namespace m0::patterns;

static int failures;
#define CHECK(x) \
    do { if (!(x)) { std::printf("%s:%d: %s\n", __FILE__, __LINE__, #x); failures++; } } while (0)

enum : uint64_t { A = 1, X = 2, P = 4, Z = 8 };

static Ins plain(uint32_t at, uint64_t rd, uint64_t wr) {
    Ins i;
    i.at = at; i.next = at + 1; i.reg_read = rd; i.reg_write = wr;
    return i;
}
static Ins load(uint32_t at, Nature n, uint64_t ptr = 0) {
    Ins i = plain(at, ptr, A | Z);
    i.mem[0].read = true; i.mem[0].nature = n; i.mem[0].address_regs = ptr;
    return i;
}
static Ins store(uint32_t at, uint64_t ptr = 0) {
    Ins i = plain(at, A | ptr, 0);
    i.mem[0].write = true; i.mem[0].nature = Nature::ram; i.mem[0].address_regs = ptr;
    return i;
}
static Ins count(uint32_t at, uint64_t reg, Alu alu) {
    Ins i = plain(at, reg, reg | Z);
    i.alu = alu; i.has_imm = true; i.imm = 1;
    return i;
}
static Ins branch(uint32_t at, uint32_t to, Cond c = Cond::nonzero) {
    Ins i = plain(at, Z, 0);
    i.flow = Flow::cond; i.target = to; i.cond = c;
    return i;
}
static Loop loop(std::initializer_list<Ins> body, bool port = false) {
    Loop l;
    l.body = body; l.flags = Z; l.port = port;
    return l;
}
static bool refused(const Loop& l, const char* why) {
    const Motif m = analyse(l);
    return m.kind == Kind::none && m.refusal && !std::strcmp(m.refusal, why);
}

static void arm_polls() {
    using namespace m0boy::armv4t;
    PollInputs poll;
    poll.load(0, 1, 0, 4);
    poll.observe(4, armv4t_arm(0xe3500000)); // cmp r0, #0
    poll.branch(8, 0);
    CHECK(poll.invariant());
    auto moving = poll;
    moving.loop.body.front().reg_write |= 1u << 1;
    CHECK(!moving.invariant());
    auto carried = poll;
    carried.loop.body.pop_back();
    carried.observe(8, armv4t_arm(0xe2822001)); // add r2, r2, #1
    carried.branch(12, 0);
    CHECK(!carried.invariant());
    PollInputs partial;
    partial.load(0, 1, 0, 4);
    partial.observe(4, armv4t_arm(0xe3100001)); // tst preserves V
    partial.branch(8, 0);
    CHECK(!partial.invariant());
    poll.loop.body.back().target = 16;
    poll.branch(12, 0, false);
    CHECK(poll.invariant());
    poll.loop.body[2].target = 4;
    CHECK(!poll.invariant());
}

int main() {
    {
        Ins imm = plain(0, 0, A);
        imm.alu = Alu::copy;
        imm.has_imm = true;
        Ins end = plain(4, 0, 0);
        end.flow = Flow::jump;
        Loop scan = loop({imm, store(1), load(2, Nature::ram), branch(3, 5), end});
        CHECK(idle_scan(scan));
        scan.body[3].target = 2;
        CHECK(idle_scan(scan));
        scan.body[3].target = 4;
        CHECK(!idle_scan(scan));
        scan.body[3].target = 5;
        scan.body[2].mem[0].nature = Nature::device_effect;
        CHECK(!idle_scan(scan));
        scan.body[2] = load(2, Nature::rom, X);
        CHECK(!idle_scan(scan));
        scan.body[2] = load(2, Nature::rom);
        scan.body[0] = load(0, Nature::ram);
        CHECK(!idle_scan(scan));
        scan.body[0] = imm;
        scan.body[1] = store(1, A);
        CHECK(!idle_scan(scan));
    }
    for (unsigned bit = 0; bit < 16; ++bit)
        CHECK(huc_poll_length(uint8_t((bit << 4) | 15)) == 3);
    CHECK(huc_poll_length(0xB5) == 4 && huc_poll_length(0xC5) == 4);
    CHECK(huc_poll_length(0xAD) == 5 && huc_poll_length(0xCD) == 5);
    CHECK(!huc_poll_length(0x85) && !huc_poll_length(0xBD));
    CHECK(HUC_POLL_BRANCH(0xD0) && HUC_POLL_BRANCH(0xF0) && !HUC_POLL_BRANCH(0x10));
    CHECK(HUC_POLL_BACK(3, 0xFD) && HUC_POLL_BACK(4, 0xFC) && HUC_POLL_BACK(5, 0xFB));
    CHECK(!HUC_POLL_BACK(4, 0xFB));
    arm_polls();
    {
        using namespace m0boy::m68k;
        CHECK(self_jump(4, 4));
        CHECK(!self_jump(4, 2));
        for (auto rom : std::vector<std::vector<uint8_t>>{
                 {0x4a,0x38,0x80,0,0x66,0xfa,0,0,0,0},
                 {0x08,0x39,0,3,0,0xff,0,4,0x67,0xf6},
                 {0x0c,0xb9,0,0,0,1,0,0xff,0,8,0x66,0xf4}}) {
            const unsigned len = idle_length(rom, 0xff0000, 0);
            CHECK(len && len == m68k_idle_loop(rom.data(), rom.size(), 0xff0000, 0));
            CHECK(!idle_length(rom, 0xffff00, 0));
            CHECK(!idle_length(rom, 0, 1));
            if (!len) continue;
            rom[len + 1] += 2;
            CHECK(!idle_length(rom, 0, 0));
            rom.resize(len);
            CHECK(!idle_length(rom, 0, 0));
        }
    }
    // Region waits require an uninterrupted path, even for pure opcodes.
    struct Slot {
        int region, index;
        unsigned next;
        bool falls = true, has_target = false;
    };
    std::map<unsigned, Slot> code{{10, {1, 0, 12}}, {12, {1, 1, 14}}};
    const std::vector<unsigned> keys{10, 12, 14};
    auto head = [&] {
        return region_wait(code, keys, 1, 2, 10, [](const Slot&) { return true; });
    };
    CHECK(head() == 0);
    CHECK(region_wait(code, keys, 1, 2, 10, [](const Slot& s) { return s.index == 0; }) < 0);
    code.at(12).has_target = true;
    CHECK(head() < 0);
    code.at(12).has_target = false;
    code.at(10).next = 11;
    CHECK(head() < 0);
    code.at(10).next = 12;
    code.at(10).region = 0;
    CHECK(head() < 0);
    CHECK(short_back_edge(20, 4, 16) && !short_back_edge(20, 3, 16) && !short_back_edge(20, 20, 16));

    Ins self = plain(0, 0, 0);
    self.flow = Flow::jump;
    CHECK(analyse(loop({self})).kind == Kind::wait_forever);

    const Loop poll = loop({load(0, Nature::ram), branch(1, 0)});
    CHECK(analyse(poll).kind == Kind::wait_event);
    CHECK(!analyse(poll).guard && analyse(poll).reads.size() == 1);
    CHECK(analyse(loop({load(0, Nature::runtime, X), branch(1, 0)})).guard);
    CHECK(analyse(loop({load(0, Nature::device_timed), branch(1, 0)})).kind == Kind::wait_timed);
    CHECK(refused(loop({load(0, Nature::device_effect), branch(1, 0)}), "read with an effect"));
    CHECK(refused(loop({load(0, Nature::unknown), branch(1, 0)}), "address of unknown nature"));
    CHECK(refused(loop({load(0, Nature::ram), store(1), branch(2, 0)}), "writes memory"));
    CHECK(refused(loop({load(0, Nature::ram, X), count(1, X, Alu::add), branch(2, 0)}), "moving pointer"));

    const Loop wait = loop({count(0, X, Alu::sub), branch(1, 0)});
    CHECK(analyse(wait).kind == Kind::delay && analyse(wait).step == -1 && analyse(wait).counters == X);
    /* a read between the decrement and the branch takes the flag over */
    CHECK(refused(loop({count(0, X, Alu::sub), load(1, Nature::rom), branch(2, 0)}), "branch not on the counter"));
    CHECK(refused(loop({count(0, X, Alu::sub), branch(1, 0, Cond::plus)}), "condition other than not-zero"));
    Ins by2 = count(0, X, Alu::sub);
    by2.imm = 2;
    CHECK(refused(loop({by2, branch(1, 0)}), "carried value that is not a plain counter"));
    /* a counter beside a poll: the poll alone decides */
    CHECK(analyse(loop({count(0, X, Alu::add), load(1, Nature::ram), branch(2, 0)})).kind == Kind::wait_counted);
    CHECK(refused(loop({load(0, Nature::ram), count(1, X, Alu::sub), branch(2, 0)}), "counter decides an exit"));
    Ins ora = load(0, Nature::ram);
    ora.reg_read |= A;
    ora.alu = Alu::logic;
    CHECK(analyse(loop({ora, branch(1, 0)})).kind == Kind::wait_event);
    ora.alu = Alu::other; /* XOR: a new value every lap */
    CHECK(analyse(loop({ora, branch(1, 0)})).kind == Kind::none);
    /* a write skipped by an internal branch is carried */
    CHECK(refused(loop({load(0, Nature::ram), branch(1, 3), plain(2, 0, X), plain(3, X, 0), branch(4, 0)}),
                  "carried value that is not a plain counter"));

    CHECK(analyse(loop({load(0, Nature::unknown), branch(1, 0)}, true)).kind == Kind::may_wait);
    CHECK(analyse(loop({load(0, Nature::ram), store(1, X), branch(2, 0)}, true)).kind == Kind::none);

    CHECK(analyse(poll).exit_watched);
    CHECK(port_poll(poll, "test", 42, true, false, "unsafe"));
    CHECK(!port_poll(poll, "test", 42, false, true, "unsafe"));
    CHECK(!self_wait(2, 1, "test"));
    CHECK(self_wait(2, 2, "test"));
    m0::patterns_off().insert("wait_forever");
    CHECK(!self_wait(2, 2, "test"));
    CHECK(self_yield(2, 2, "test", 0));
    m0::patterns_off().erase("wait_forever");
    CHECK(!analyse(loop({load(0, Nature::ram), count(1, X, Alu::sub), branch(2, 0)}, true)).exit_watched);

    struct Veto : Platform {
        bool accept(const Motif&) const override { return false; }
    };
    struct Own : Platform {
        Verdict own(const Loop&) const override { return {Decision::refuse, {}}; }
    };
    CHECK(recognise(poll, Veto{}).kind == Kind::none);
    CHECK(recognise(poll, Own{}).kind == Kind::none);
    CHECK(recognise(poll, Platform{}).kind == Kind::wait_event);
    m0::patterns_off().insert("wait_event");
    CHECK(refused(poll, "switched off"));

    CHECK(delay_laps(5, -1, 8) == 5 && delay_laps(0, -1, 8) == 256 && delay_laps(0, -1, 16) == 65536);
    CHECK(delay_laps(250, 1, 8) == 6 && delay_laps(0, 1, 8) == 256);

    std::printf("%s\n", failures ? "FAILED" : "patterns: all checks passed");
    return failures != 0;
}
