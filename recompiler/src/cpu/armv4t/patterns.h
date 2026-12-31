#pragma once
#include "emitter.h"
#include "poll.h"

namespace m0boy::armv4t {
struct PollInputs : arm::Poll {
    void observe(uint32_t at, const Armv4tArm& op) {
        // Partial flag writes may preserve incoming C/V. Require a full
        // definition before testing NZCV and keep carry consumers iterative.
        const bool full = op.flags && (op.op == A4_CMP || op.op == A4_CMN ||
            op.op == A4_ADD || op.op == A4_SUB || op.op == A4_RSB);
        auto& in = instruction(at, reg(op.rn) | reg(op.rm) | reg(op.rs),
                               reg(op.rd) | (full ? nzcv : 0));
        if (op.cond != 14 || op.op == A4_ADC || op.op == A4_SBC ||
            op.op == A4_RSC || op.shift == A4_RRX)
            in.effect = arm::pat::Effect::unknown;
    }

    bool invariant() const {
        for (const auto& in : loop.body)
            if (in.reg_write & nzcv) return stable();
        return false;
    }
};
} // namespace m0boy::armv4t
