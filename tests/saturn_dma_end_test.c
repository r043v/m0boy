#include "saturn.h"
#include <stdio.h>
#include <string.h>

/* A program starts an SCU DMA out of high work RAM, then arms its "transfer running" flag; the end interrupt marks
 * the flag "ended".  The machine lets those few instructions go first: were the interrupt taken before the store, the
 * program would wait for ever.  With and without the slave running, and with another request already captured. */
static Saturn machine;

static void put(uint8_t *to, uint32_t v) { for (int i = 0; i < 4; i++) to[i] = (uint8_t)(v >> (24 - 8 * i)); }

static int one(int slave, int pipe, unsigned pad)
{
    enum { CODE = SATURN_WRAM_H + 0x6000, HANDLER = SATURN_WRAM_H + 0x7000, FLAG = SATURN_WRAM_H + 0x8000 };
    static const uint8_t start[] = {0x13, 0x24,    // MOV.L R2,@(16,R3)   the enable register: the transfer starts
                                    0xe0, 0x08,    // MOV   #8,R0
                                    0x21, 0x00,    // MOV.B R0,@R1        "running"
                                    0xaf, 0xfe, 0, 9};
    static const uint8_t handler[] = {0xe4, 0x04, 0x21, 0x40, 0x00, 0x2b, 0, 9};   // "ended" from R4, RTE
    static const uint8_t spin[] = {0xaf, 0xfe, 0, 9};
    Saturn *s = &machine;
    saturn_reset(s, CODE + pad, SATURN_WRAM_H + 0x4000);
    uint8_t vector[4];
    put(vector, HANDLER);
    if (!saturn_load(s, CODE + pad, start, sizeof start) || !saturn_load(s, HANDLER, handler, sizeof handler) ||
        !saturn_load(s, HANDLER + 0x100, spin, sizeof spin) || !saturn_load(s, SATURN_WRAM_H + 0x49 * 4, vector, 4)) return 0;
    uint8_t *ch = s->state.scu + 0x40;
    put(ch, SATURN_WRAM_H + 0x9000);
    put(ch + 4, 0x05a7c000);
    put(ch + 8, 1536);
    put(ch + 12, 0x101);
    put(ch + 20, 7);
    put(s->state.scu + 0xa0, 0xfffffdff);   // only the end of channel 2
    SaturnCpu *c = &s->state.sh2[0].cpu;
    c->pc = CODE + pad;
    c->sr = 0;
    c->vbr = SATURN_WRAM_H;
    c->r[1] = FLAG;
    c->r[2] = 0x101;
    c->r[3] = 0x25fe0040;
    if (slave) {
        s->state.slave_on = 1;
        s->state.slave_wait = 0;
        s->state.sh2[1].cpu.pc = HANDLER + 0x100;
        s->state.sh2[1].cpu.stop = SATURN_RUNNING;
        s->state.sh2[1].cpu.sr = 0xf0;   // it takes HBlank-in and VBlank-in, and has no vector table here
    }
    s->state.sh2[0].irq_pipe = (uint8_t)pipe;
    saturn_run(s, 2000, ~0ull);
    const uint8_t flag = saturn_peek(s, FLAG);
    if (flag == 4) return 1;
    fprintf(stderr, "slave=%d pipe=%d pad=%u: flag %u, expected 4 (pc=%08x)\n", slave, pipe, pad, flag, c->pc);
    return 0;
}

int main(void)
{
    int ok = 1;
    for (int k = 0; k < 8; k++) ok &= one(k & 1, k >> 1 & 1, k & 4 ? 2 : 0);
    return !ok;
}
