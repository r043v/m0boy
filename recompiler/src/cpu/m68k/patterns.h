#pragma once
#include "m0boy/pattern_loop.h"
#include "../../../../targets/m68k/runtime/m68k_time.h"

namespace m0boy::m68k {

inline unsigned idle_length(const std::vector<uint8_t>& rom, uint32_t ram, uint32_t pc) {
    namespace pat = m0::patterns;
    M68kIdleTest test;
    const unsigned len = m68k_idle_test(rom.data(), uint32_t(rom.size()), pc, &test);
    if (!len || test.address < ram) return 0;
    pat::Loop loop;
    loop.flags = 1;
    loop.body.resize(2);
    auto& read = loop.body[0];
    read.at = pc;
    read.next = pc + len;
    read.reg_write = loop.flags;
    read.alu = rom[pc] == 8 ? pat::Alu::bit : pat::Alu::compare;
    read.mem[0] = {true, false, uint8_t(test.width), test.address, 0, pat::Nature::ram};
    auto& branch = loop.body[1];
    branch.at = read.next;
    branch.next = branch.at + 2;
    branch.target = test.target;
    branch.flow = pat::Flow::cond;
    branch.reg_read = loop.flags;
    return pat::analyse(loop).kind == pat::Kind::wait_event ? len : 0;
}

inline bool self_jump(uint32_t pc, uint32_t target) {
    namespace pat = m0::patterns;
    pat::Loop loop;
    pat::Ins jump;
    jump.at = pc;
    jump.target = target;
    jump.flow = pat::Flow::jump;
    loop.body.push_back(jump);
    return pat::analyse(loop).kind == pat::Kind::wait_forever;
}

} // namespace m0boy::m68k
