#ifndef M0BOY_MD_M68K_WAIT_H
#define M0BOY_MD_M68K_WAIT_H
/* Wait loops of any 68000 platform: a game waiting for its interrupt in a short
 * loop that only tests RAM (TST, BTST #n, CMPI on an absolute address), may
 * advance counters there (ADDQ) or clear flags (CLR), and branches back.  What
 * it tests is never what it writes, so only an interrupt can end it.  Once a
 * whole lap has run instruction by instruction, the following laps that end
 * before the horizon are accounted at once (cycles, instructions, counters),
 * keeping two laps of margin: the event itself is reached by stepping.
 * Interpreted and recompiled instructions are followed alike. */
#include "md_m68k_ops.h"

static inline uint16_t md_wait_peek(MdFull *m, uint32_t a) {
#ifdef MD_TRACE
    ++md_trace.quiet;
    const uint16_t v = md_rd16(m, a);
    --md_trace.quiet;
    return v;
#else
    return md_rd16(m, a);
#endif
}
/* The decoder only looks: it must not charge the wait states of a real bus read. */
static inline uint16_t md_wait_word(MdFull *m, uint32_t a) {
    const uint32_t cycles = m->cycles, frame = m->frame_cycles;
    const uint16_t v = md_wait_peek(m, a);
    m->cycles = cycles; m->frame_cycles = frame;
    return v;
}

/* Does the branch at `tail`, just taken to `head`, close a wait loop? */
static int md_wait_decode(MdFull *m, uint32_t head, uint32_t tail, MdWait *w) {
    struct { uint32_t at; unsigned size; uint8_t write; } use[MD_WAIT_MAX];
    unsigned uses = 0;
    uint32_t at = head;
    w->length = 0;
    w->adds = 0;
    while (w->length < MD_WAIT_MAX && at <= tail) {
        const unsigned op = md_wait_word(m, at), sz = (op >> 6) & 3u, ea = op & 0x3fu;
        w->pc[w->length++] = at;
        if ((op >> 12) == 6u) {
            const unsigned cc = (op >> 8) & 15u, wide = !(op & 0xffu);
            if (cc == 1u || (op & 0xffu) == 0xffu) return 0;   /* BSR, 32-bit branch */
            const uint32_t target = at + 2u + (uint32_t)(wide ? (int32_t)(int16_t)md_wait_word(m, at + 2u) : (int32_t)(int8_t)op);
            if (at == tail) {
                if (target != head) return 0;
                for (unsigned i = 0; i < uses; ++i) {
                    if (use[i].at < tail + 4u && head < use[i].at + use[i].size) return 0;   /* writes into itself */
                    for (unsigned j = 0; j < uses; ++j)   /* a written range is neither tested nor written twice */
                        if (i != j && use[i].write && use[i].at < use[j].at + use[j].size && use[j].at < use[i].at + use[i].size)
                            return 0;
                }
                return 1;
            }
            /* a branch in the middle must be an exit: following the loop in order proves it is not taken */
            if (!cc || (target >= head && target <= tail)) return 0;
            at += wide ? 4u : 2u;
            continue;
        }
        const int addq = (op & 0xf100u) == 0x5000u && sz != 3u, clr = (op & 0xff00u) == 0x4200u && sz != 3u;
        const int tst = (op & 0xff00u) == 0x4a00u && sz != 3u, cmpi = (op & 0xff00u) == 0x0c00u && sz != 3u;
        const int btst = (op & 0xffc0u) == 0x0800u;
        if (!(addq || clr || tst || cmpi || btst) || (ea != 0x38u && ea != 0x39u)) return 0;
        const unsigned size = btst ? 1u : 1u << sz;
        uint32_t ext = at + 2u + (btst ? 2u : cmpi ? (size == 4u ? 4u : 2u) : 0u);
        uint32_t addr = md_wait_word(m, ext);
        if (ea == 0x39u) addr = addr << 16 | md_wait_word(m, ext + 2u);
        else addr = (uint32_t)(int32_t)(int16_t)addr;
        addr &= 0xffffffu;
        at = ext + (ea == 0x39u ? 4u : 2u);
        if (size > 1u && (addr & 1u)) return 0;
        uint8_t *host = m->wait_ram(m->wait_user, addr, size);
        if (!host) return 0;
        if (addq) {
            if (w->adds == 4u) return 0;
            w->add[w->adds].at = host;
            w->add[w->adds].size = (uint8_t)size;
            w->add[w->adds].step = (uint8_t)((op >> 9) & 7u ? (op >> 9) & 7u : 8u);
            ++w->adds;
        }
        use[uses].at = addr;
        use[uses].size = size;
        use[uses++].write = (uint8_t)(addq || clr);
    }
    return 0;
}

/* After a taken backward branch: start following it if it closes a wait loop. */
static inline void md_wait_branch(MdFull *m, uint32_t tail) {
    MdWait *w = &m->wait;
    uint32_t *rejected = &w->rejected[(tail >> 1) & 15u];
    if (*rejected == tail) return;
    if (!md_wait_decode(m, m->pc, tail, w)) {
        w->length = 0;
        *rejected = tail;
        return;
    }
    w->next = 0;
    w->head_instructions = m->instructions + 1u;   /* no lap measured yet */
}

/* The instruction at `pc` is about to run while a loop is followed. */
static inline void md_wait_step(MdFull *m, uint32_t pc) {
    MdWait *w = &m->wait;
    if (pc != w->pc[w->next]) {
        w->length = 0;
        return;
    }
    if (!w->next) {
        const uint32_t period = m->cycles - w->head_cycles;
        if (m->instructions - w->head_instructions == w->length && period) {
            const int32_t left = (int32_t)(m->slice_limit - m->frame_cycles);
            const uint32_t horizon = m->wait_horizon ? m->wait_horizon(m->wait_user) : left > 0 ? (uint32_t)left : 0u;
            if (horizon / 3u >= period) {
                const uint32_t laps = horizon / period - 2u;
                for (unsigned i = 0; i < w->adds; ++i) {
                    uint32_t v = 0;
                    for (unsigned b = 0; b < w->add[i].size; ++b) v = v << 8 | w->add[i].at[b];
                    v += laps * w->add[i].step;
                    for (unsigned b = w->add[i].size; b--; v >>= 8) w->add[i].at[b] = (uint8_t)v;
                }
                md_spend(m, laps * period);
                m->instructions += laps * w->length;
                m->wait_skipped += (uint64_t)laps * w->length;
            }
        }
        w->head_cycles = m->cycles;
        w->head_instructions = m->instructions;
    }
    if (++w->next == w->length) w->next = 0;
}

#endif
