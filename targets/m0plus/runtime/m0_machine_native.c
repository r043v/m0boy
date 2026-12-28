/* Runtime support for the translated M0+ pages when the board is the plain
 * M0Machine bus (no SAMD21 peripherals): room to the next event, slow bus
 * accesses and conservative poll/loop hooks. */
#include "m0_machine.h"
#include <string.h>

uint32_t m0_machine_room(const M0Machine *m) {
    if (m->cpu.fault || m0_machine_pending_exception(m)) return 0;
    /* a board callback may change state on any tick: unless the board says when,
     * let the interpreter step */
    if (m->peripheral_tick && !m->peripheral_room) return 0;
    const uint64_t now = m->cpu.cycles;
    uint64_t limit = UINT64_MAX;
    if (m->peripheral_room) {
        const uint32_t board = m->peripheral_room(m->peripheral);
        if (board < 0x7fffffffu) limit = now + board;
    }
    if (m->systick_ctrl & 1u) {
        const uint64_t st = m->accounted_cycles +
                            (m->systick_val ? m->systick_val : (uint64_t)m->systick_load + 1u);
        if (st < limit) limit = st;
    }
    if (limit == UINT64_MAX) return 0x7fffffffu;
    if (limit <= now) return 0;
    const uint64_t room = limit - now;
    return room > 0x7fffffffu ? 0x7fffffffu : (uint32_t)room;
}

uint32_t m0_native_ld_slow(M0Cpu *m, uint32_t a, unsigned n, uint32_t *c, int *hw) {
    const M0Machine *b = (const M0Machine *)m->board;
    const uint64_t off = (uint64_t)a - (uint64_t)b->flash_base;
    if (a >= b->flash_base && off < b->flash_size && b->flash_size - off >= n) {
        uint32_t v = 0;
        memcpy(&v, b->flash + off, n);
        return v;
    }
    m->cycles += *c;
    *c = 0;
    *hw = 1;
    return m->read(m->board, a, n);
}

void m0_native_st_slow(M0Cpu *m, uint32_t a, uint32_t v, unsigned n, uint32_t *c, int *hw) {
    m->cycles += *c;
    *c = 0;
    *hw = 1;
    m->write(m->board, a, v, n);
}

void m0_native_idle(M0Cpu *m, uint32_t pc, uint32_t addr) {
    (void)m; (void)pc; (void)addr;
}

uint32_t m0_native_loop(M0Cpu *m, uint32_t pc, uint32_t pending) {
    (void)m; (void)pc; (void)pending;
    return 0;
}
