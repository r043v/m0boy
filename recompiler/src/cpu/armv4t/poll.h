#pragma once
#include "m0boy/pattern_loop.h"

namespace m0boy::arm {
namespace pat = m0::patterns;

// Both Thumb profiles and ARM use register-indirect samples. The machine
// checks the effective address and the event horizon at runtime.
struct Poll {
    static constexpr unsigned nzcv = 1u << 16;
    pat::Loop loop;

    Poll() {
        loop.flags = nzcv;
        loop.exits_only = true;
    }

    static unsigned reg(unsigned r) { return r < 15 ? 1u << r : 0; }

    pat::Ins& instruction(uint32_t at, unsigned reads, unsigned writes) {
        auto& in = loop.body.emplace_back();
        in.at = at;
        in.reg_read = reads;
        in.reg_write = writes;
        return in;
    }

    void load(uint32_t at, unsigned rn, unsigned rd, unsigned width) {
        auto& in = instruction(at, reg(rn), reg(rd));
        in.mem[0] = {true, false, uint8_t(width), 0, reg(rn), pat::Nature::runtime};
    }

    void branch(uint32_t at, uint32_t target, bool conditional = true) {
        auto& in = instruction(at, conditional ? nzcv : 0, 0);
        in.flow = conditional ? pat::Flow::cond : pat::Flow::jump;
        in.target = target;
    }

    bool stable() const {
        return pat::inspect(loop, "ARM").kind == pat::Kind::wait_event;
    }
};
} // namespace m0boy::arm
