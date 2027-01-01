/* The common loop analyser (docs/PLAN-MOTIFS-COMMUNS.fr.md, sections 3.0 to 3.3):
 * each CPU describes its instructions, each machine the nature of an address,
 * and one analyser says what a backward loop does. Emission stays with the
 * platform: it alone knows its registers, its cycle counters and how to leave
 * a region. */
#pragma once
#include "patterns.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace m0::patterns {

enum class Flow : uint8_t { seq, jump, cond, call, ret, stop, other };
/* logic: AND and OR only, which reach their fixed point in one lap on stable
 * memory; XOR is `other` */
enum class Alu : uint8_t { none, copy, add, sub, logic, compare, bit, shift, other };
/* dec_nonzero: decrement-and-branch in one instruction (DJNZ, DBRA, LOOP) */
enum class Cond : uint8_t { none, zero, nonzero, minus, plus, carry, no_carry, overflow, no_overflow, dec_nonzero };
/* runtime: the address comes through a register, ask at the loop entry */
enum class Nature : uint8_t { rom, ram, device_stable, device_timed, device_effect, runtime, unknown };
enum class Effect : uint8_t { none, irq_mask, port_io, bank, stack, unknown };

struct MemAccess {
    bool read = false, write = false;
    uint8_t width = 1;
    uint32_t address = 0;
    uint64_t address_regs = 0; /* registers the address is made of */
    Nature nature = Nature::unknown;
};

struct Ins {
    uint32_t at = 0, next = 0, target = 0; /* keys of the translator */
    Flow flow = Flow::seq;
    uint64_t reg_read = 0, reg_write = 0; /* registers and flags, address registers included */
    Alu alu = Alu::none;
    bool has_imm = false;
    int32_t imm = 0;
    Cond cond = Cond::none;
    MemAccess mem[2];
    uint16_t cycles = 0, cycles_taken = 0;
    Effect effect = Effect::none;
};

enum class Kind : uint8_t { none, wait_forever, wait_event, wait_timed, delay, wait_counted, may_wait };

struct Motif {
    Kind kind = Kind::none;
    bool guard = false;        /* a runtime address: check its nature on entry */
    uint64_t counters = 0;     /* registers carried from one lap to the next */
    int32_t step = 0;          /* of the delay counter: +1 or -1 */
    std::vector<size_t> reads; /* body indices of the watched reads */
    /* every conditional branch is decided by a read of memory, not by a count */
    bool exit_watched = false;
    const char* refusal = nullptr; /* why there is no proved shortcut */
};

struct Loop {
    std::vector<Ins> body;   /* address order, the closing branch last */
    uint64_t flags = 0;      /* which register bits are flags */
    bool port = false;       /* a port may fall back on may_wait */
    /* The adapter has proved a single decrement and its nonzero exit
     * (possibly a split register). Still check all other dependencies. */
    uint64_t decrement = 0;
    bool exits_only = false; /* forbid internal branches on the continuing path */
    bool register_wait = false; /* an interrupt can end a memory-free wait */
};

/* A scheduler scan ending in a jump to its head. The adapter supplies
 * deterministic instructions and classifies the entire indexed range.
 * No live-in registers, only fixed stores of constants. Forward branches
 * must exit, so the first pass cannot skip a definition. */
inline bool idle_scan(const Loop& loop) {
    if (loop.body.size() < 2) return false;
    const auto& end = loop.body.back();
    if (end.flow != Flow::jump || end.target != loop.body.front().at) return false;
    uint64_t defined = 0, constant = 0;
    uint32_t next = end.target;
    for (const auto& i : loop.body) {
        if (i.at != next || i.effect != Effect::none || (i.reg_read & ~defined)) return false;
        if (&i != &end) {
            if (i.next <= i.at || i.next > end.at) return false;
            if (i.flow == Flow::cond) {
                if (i.target <= end.at && (i.target < end.target || i.target >= i.at)) return false;
            } else if (i.flow != Flow::seq) return false;
        }
        next = i.next;
        bool load = false;
        for (const auto& a : i.mem) {
            if (a.read && a.nature != Nature::ram && a.nature != Nature::rom) return false;
            if (a.write && (a.nature != Nature::ram || a.address_regs || a.read ||
                            !i.reg_read || (i.reg_read & ~constant))) return false;
            load |= a.read;
        }
        const bool fixed = i.alu == Alu::copy && !load &&
                           (i.has_imm || (i.reg_read && !(i.reg_read & ~constant)));
        defined |= i.reg_write;
        constant &= ~i.reg_write;
        if (fixed) constant |= i.reg_write & ~loop.flags;
    }
    return true;
}

/* A platform's own pattern: pass leaves the loop to the common analyser,
 * refuse forbids every common pattern. */
enum class Decision : uint8_t { pass, take, refuse };
struct Verdict {
    Decision decision = Decision::pass;
    Motif motif;
};

struct Platform {
    virtual ~Platform() = default;
    virtual Verdict own(const Loop&) const { return {}; }
    virtual bool accept(const Motif&) const { return true; }
};

Motif analyse(const Loop& loop);
/* One record per decision, including repeated visits in different passes. */
void record(const char* cpu, uint64_t context, uint32_t from, uint32_t to,
            Kind kind, const char* origin, const char* refusal = nullptr);
Motif inspect(const Loop& loop, const char* cpu, uint64_t context = 0);
bool port_poll(const Loop& loop, const char* cpu, uint64_t context,
               bool safe, bool fixed, const char* reason);
/* Some ports require this yield even when optional shortcuts are off. */
bool self_yield(uint32_t pc, uint32_t target, const char* cpu, uint64_t context);
bool self_wait(uint32_t pc, uint32_t target, const char* cpu, uint64_t context = 0);
/* Port policy for a translator that charges register-only laps one at
 * a time. A poll whitelist is a scheduling hint, never a faithful proof. */
struct PortStep {
    bool poll, registers, falls, pointer_store;
};
struct PortLap {
    Kind kind = Kind::none;
    unsigned cycles = 0;
    bool off_poll = false;   // a poll loop left to the safety net by --no-pattern=wait_event
};
template<class Op, class Find, class Describe>
PortLap port_lap(const Op& back, const Op* cur, bool conditional, unsigned poll_limit,
                 unsigned spin_limit, Find next, Describe describe) {
    if (!cur || cur->region != back.region) return {};
    bool poll = conditional, delay = conditional, spin = true;
    unsigned cycles = 0;
    for (unsigned n = 1; cur && n <= spin_limit; ++n) {
        if (cur == &back) {
            const bool polls = poll && n <= poll_limit;
            if (polls && pattern_on("wait_event")) return {Kind::wait_event};
            if (polls) return {Kind::may_wait, 0, true};   // switched off: the safety net stays
            if (!spin) return {};
            if (delay && pattern_on("delay")) return {Kind::delay, cycles + back.taken};
            return {Kind::may_wait};
        }
        const PortStep step = describe(*cur);
        poll &= step.poll;
        spin &= cur->region == back.region && step.falls && !step.pointer_store;
        if (!poll && !spin) break;
        delay &= step.registers;
        cycles += cur->cycles;
        cur = next(*cur);
    }
    return {};
}

/* Straight region with a platform proof for each instruction. DOS checks
 * the complete register fixed point at runtime; V30MZ restricts the body
 * to stable reads and idempotent operations. Never cross a region edge. */
template<class Map, class Keys, class Pure>
int region_wait(const Map& code, const Keys& keys, int region, int branch,
                uint32_t target, Pure pure) {
    auto head = code.find(target);
    if (head == code.end() || head->second.region != region) return -1;
    const int first = head->second.index;
    if (first < 0 || first >= branch) return -1;
    for (int i = first; i < branch; ++i) {
        const auto& in = code.at(keys[size_t(i)]);
        if (!in.falls || in.has_target || in.next != keys[size_t(i + 1)] || !pure(in)) return -1;
    }
    return first;
}

/* A candidate only: the machine still has to validate the decoded RAM
 * reads and the return edge before it may skip time. */
inline bool short_back_edge(uint32_t from, uint32_t to, unsigned span) {
    return from > to && from - to <= span;
}

/* own, then common, then accept */
Motif recognise(const Loop& loop, const Platform& platform);
const char* kind_name(Kind kind);
/* laps of a delay until its counter reads zero, in the counter's own width */
uint32_t delay_laps(uint32_t start, int32_t step, unsigned bits);

}  // namespace m0::patterns
