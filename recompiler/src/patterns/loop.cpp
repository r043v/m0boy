#include "m0boy/pattern_loop.h"

#include "m0boy/patterns.h"
#include <cstdlib>

namespace m0::patterns {
namespace {

constexpr size_t max_body = 32;     /* longer loops do work */
constexpr size_t max_may_wait = 16; /* the port's safety net only */

bool skippable(const Loop& l, size_t i) {
    for (size_t j = 0; j < i; j++) {
        const Ins& b = l.body[j];
        if (b.flow == Flow::cond && b.target > l.body[i - 1].at && b.target > b.at) return true;
    }
    return false;
}

const char* control_flow(const Loop& l) {
    const uint32_t head = l.body.front().at, last = l.body.back().at;
    for (size_t i = 0; i + 1 < l.body.size(); i++) {
        const Ins& in = l.body[i];
        if (in.flow == Flow::seq) continue;
        if (in.flow != Flow::cond) return "call, return or jump inside the loop";
        if (l.exits_only && in.target >= head && in.target <= last) return "internal branch";
        if (in.target >= head && in.target <= in.at) return "inner loop";
    }
    const Ins& end = l.body.back();
    if ((end.flow != Flow::cond && end.flow != Flow::jump) || end.target != head || head > last)
        return "not closed by a branch to its head";
    return nullptr;
}

Motif prove(const Loop& l) {
    Motif m;
    auto refuse = [&](const char* why) {
        m.kind = Kind::none;
        m.refusal = why;
        return m;
    };
    if (l.body.empty()) return refuse("empty");
    const Ins& end = l.body.back();
    if (l.body.size() == 1 && end.flow == Flow::jump && end.target == end.at && !end.reg_write &&
        end.effect == Effect::none) {
        m.kind = Kind::wait_forever;
        return m;
    }
    if (l.body.size() > max_body) return refuse("too long");
    if (const char* why = control_flow(l)) return refuse(why);

    uint64_t written = 0, defined = 0, live_in = 0;
    for (size_t i = 0; i < l.body.size(); i++) {
        const Ins& in = l.body[i];
        if (in.effect != Effect::none) return refuse("effect (mask, port, bank, stack or unknown)");
        live_in |= in.reg_read & ~defined;
        written |= in.reg_write;
        if (l.exits_only || !skippable(l, i)) defined |= in.reg_write;
    }
    /* what a skipped write leaves is last lap's; a register only ANDed and
     * ORed settles in one lap */
    uint64_t moving = 0;
    for (const Ins& in : l.body)
        if (in.alu != Alu::logic) moving |= in.reg_write;
    const uint64_t carried = live_in & written & moving;

    size_t timed = 0;
    for (size_t i = 0; i < l.body.size(); i++)
        for (const MemAccess& a : l.body[i].mem) {
            if (a.write) return refuse("writes memory");
            if (!a.read) continue;
            if (a.address_regs & written) return refuse("moving pointer");
            switch (a.nature) {
            case Nature::rom: continue; /* never changes: not watched */
            case Nature::device_effect: return refuse("read with an effect");
            case Nature::unknown: return refuse("address of unknown nature");
            case Nature::runtime: m.guard = true; break;
            case Nature::device_timed: timed++; break;
            default: break;
            }
            m.reads.push_back(i);
        }

    if (l.decrement) {
        if (carried != l.decrement || timed || m.guard) return refuse("unsafe platform delay");
        m.kind = Kind::delay;
        m.counters = carried;
        m.step = -1;
        return m;
    }
    if (!carried) {
        if (m.reads.empty() && !l.register_wait) return refuse("nothing watched");
        if (timed > 1) return refuse("several timed reads");
        m.kind = timed ? Kind::wait_timed : Kind::wait_event;
        return m;
    }

    /* every carried register must be a counter: one add or sub of 1 per lap */
    if (carried & l.flags) return refuse("flag carried between laps");
    size_t update = l.body.size();
    unsigned counters = 0;
    for (size_t i = 0; i < l.body.size(); i++) {
        const Ins& in = l.body[i];
        const uint64_t w = in.reg_write & carried;
        if (!w) continue;
        if ((w & (w - 1)) || (in.alu != Alu::add && in.alu != Alu::sub) || !in.has_imm ||
            (in.imm != 1 && in.imm != -1) || !(in.reg_read & w) || (m.counters & w) || skippable(l, i))
            return refuse("carried value that is not a plain counter");
        m.counters |= w;
        m.step = in.alu == Alu::add ? in.imm : -in.imm;
        update = i;
        counters++;
    }
    for (size_t i = 0; i < l.body.size(); i++)
        for (size_t j = 0; j < l.body.size(); j++)
            if ((l.body[j].reg_write & m.counters) && i != j &&
                (l.body[i].reg_read & (l.body[j].reg_write & m.counters)))
                return refuse("counter used besides its update");

    /* who decides the branches */
    auto decided_by_counter = [&](size_t branch) {
        if (l.body[branch].cond == Cond::dec_nonzero) return branch == update;
        const uint64_t need = l.body[branch].reg_read & l.flags;
        for (size_t i = branch; i-- > 0;)
            if (l.body[i].reg_write & need) return i == update;
        return false;
    };
    if (!m.reads.empty()) {
        for (size_t i = 0; i < l.body.size(); i++)
            if (l.body[i].flow == Flow::cond && decided_by_counter(i)) return refuse("counter decides an exit");
        if (timed) return refuse("counted timed read");
        m.kind = Kind::wait_counted;
        return m;
    }
    if (counters != 1) return refuse("several counters in a delay");
    for (size_t i = 0; i + 1 < l.body.size(); i++)
        if (l.body[i].flow == Flow::cond) return refuse("second exit in a delay");
    if (end.cond != Cond::nonzero && end.cond != Cond::dec_nonzero) return refuse("condition other than not-zero");
    if (!decided_by_counter(l.body.size() - 1)) return refuse("branch not on the counter");
    m.kind = Kind::delay;
    return m;
}

/* not a proof: a short loop that writes no memory through a pointer and reads
 * nothing with an effect may be waiting for the machine */
bool may_wait(const Loop& l) {
    if (l.body.empty() || l.body.size() > max_may_wait) return false;
    for (const Ins& in : l.body)
        for (const MemAccess& a : in.mem)
            if ((a.write && a.address_regs) || (a.read && a.nature == Nature::device_effect)) return false;
    return true;
}

bool exits_watched(const Loop& l) {
    auto watched = [](const Ins& in) {
        for (const MemAccess& a : in.mem)
            if (a.read && a.nature != Nature::rom) return true;
        return false;
    };
    for (size_t b = 0; b < l.body.size(); b++) {
        if (l.body[b].flow != Flow::cond || watched(l.body[b])) continue;
        size_t i = b;
        while (i > 0 && !(l.body[i - 1].reg_write & l.body[b].reg_read & l.flags)) i--;
        if (i == 0 || !watched(l.body[i - 1])) return false;
    }
    return true;
}

}  // namespace

const char* kind_name(Kind kind) {
    static const char* names[] = {"none",  "wait_forever", "wait_event", "wait_timed",
                                  "delay", "wait_counted", "may_wait"};
    return names[static_cast<unsigned>(kind)];
}

Motif analyse(const Loop& loop) {
    Motif m = prove(loop);
    m.exit_watched = exits_watched(loop);
    if (m.kind != Kind::none && !pattern_on(kind_name(m.kind))) {
        m.kind = Kind::none;
        m.refusal = "switched off";
    }
    if (m.kind == Kind::none && loop.port && pattern_on("may_wait") && may_wait(loop)) m.kind = Kind::may_wait;
    return m;
}

void record(const char* cpu, uint64_t context, uint32_t from, uint32_t to,
            Kind kind, const char* origin, const char* refusal) {
    static const bool enabled = std::getenv("M0_PATTERN_REPORT") != nullptr;
    if (!enabled) return;
    const bool accepted = kind != Kind::none;
    std::fprintf(stderr, "pattern\t%s\t%llx\t%x\t%x\t%s\t%s\t%s\t%s\n",
                 cpu, static_cast<unsigned long long>(context), from, to, kind_name(kind), origin,
                 accepted ? "accepted" : "refused", accepted ? "-" : (refusal ? refusal : "no match"));
}

Motif inspect(const Loop& loop, const char* cpu, uint64_t context) {
    Motif m = analyse(loop);
    if (!loop.body.empty()) {
        const auto& end = loop.body.back();
        record(cpu, context, end.at, end.target, m.kind, "common", m.refusal);
    }
    return m;
}

bool port_poll(const Loop& loop, const char* cpu, uint64_t context,
               bool safe, bool fixed, const char* reason) {
    const auto m = inspect(loop, cpu, context);
    const bool proved = (m.kind == Kind::wait_event || m.kind == Kind::wait_timed) && !m.guard;
    const bool churn = m.kind == Kind::may_wait && m.exit_watched && fixed && pattern_on("wait_event");
    if (m.kind == Kind::none) return false;
    const bool take = safe && (proved || churn);
    const auto& end = loop.body.back();
    record(cpu, context, end.at, end.target, take ? m.kind : Kind::none, "platform",
           safe ? "unsupported poll or guard" : reason);
    return take;
}

bool self_yield(uint32_t pc, uint32_t target, const char* cpu, uint64_t context) {
    if (pc != target) return false;
    record(cpu, context, pc, target, Kind::wait_forever, "common");
    return true;
}

bool self_wait(uint32_t pc, uint32_t target, const char* cpu, uint64_t context) {
    if (pattern_on("wait_forever")) return self_yield(pc, target, cpu, context);
    if (pc == target) record(cpu, context, pc, target, Kind::none, "common", "switched off");
    return false;
}

Motif recognise(const Loop& loop, const Platform& platform) {
    Verdict v = platform.own(loop);
    if (v.decision == Decision::take) return v.motif;
    if (v.decision == Decision::refuse) {
        v.motif.kind = Kind::none;
        return v.motif;
    }
    Motif m = analyse(loop);
    if (m.kind != Kind::none && !platform.accept(m)) {
        m.kind = Kind::none;
        m.refusal = "vetoed by the platform";
    }
    return m;
}

uint32_t delay_laps(uint32_t start, int32_t step, unsigned bits) {
    const uint32_t mask = bits >= 32 ? 0xFFFFFFFFu : (1u << bits) - 1u;
    const uint32_t left = (step < 0 ? start : 0u - start) & mask;
    /* a counter that starts on zero goes all the way round (2^32 wraps to 0) */
    return left ? left : mask + 1u;
}

}  // namespace m0::patterns
