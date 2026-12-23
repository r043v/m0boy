/* S-DD1, after fullsnes' "SNES Cart S-DD1": four 1 MiB ROM windows at
 * $C0-$FF, and a decompressor that answers the general DMA reads of the
 * channels enabled in both $4800 and $4801.
 *
 * The stream is a header byte then Golomb run lengths.  Each of the 32
 * contexts adapts between run sizes; a run of 2^k agreeing bits costs one
 * bit, an earlier disagreement costs k more bits telling where. */
#include "snes.h"
#include <string.h>

static const uint8_t run_bits[33] = {
    0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3,
    4, 4, 5, 5, 6, 6, 7, 7, 0, 1, 2, 3, 4, 5, 6, 7};
static const uint8_t after_run[33] = {
    25, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17,
    18, 19, 20, 21, 22, 23, 24, 24, 26, 27, 28, 29, 30, 31, 32, 24};
static const uint8_t after_miss[33] = {
    25, 1, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
    16, 17, 18, 19, 20, 21, 22, 23, 1, 2, 4, 8, 12, 16, 18, 22};

void snes_sdd1_reset(void) {
    memset(&machine.sdd1, 0, sizeof machine.sdd1);
    for (unsigned i = 0; i < 4; ++i) machine.sdd1.bank[i] = (uint8_t)i;
}

uint8_t snes_sdd1_io_read(uint16_t at) {
    const snes_sdd1_t *d = &machine.sdd1;
    return at == 0x4800 ? d->r4800 : at == 0x4801 ? d->r4801 : d->bank[at & 3];
}

void snes_sdd1_io_write(uint16_t at, uint8_t v) {
    snes_sdd1_t *d = &machine.sdd1;
    if (at == 0x4800) d->r4800 = v;
    else if (at == 0x4801) d->r4801 = v;
    else d->bank[at & 3] = v & 0x8f;
}

/* The ROM offset of a cartridge address.  Outside $C0-$FF the board is a
 * LoROM whose second half-megabyte pairs can be folded on the first by bit 7
 * of $4805 (banks $20-$3F) or $4807 ($A0-$BF). */
uint32_t snes_sdd1_rom_index(uint32_t at) {
    const uint8_t *bank = machine.sdd1.bank;
    if (at >= 0xc00000u) return (uint32_t)(bank[(at >> 20) & 3] & 7) << 20 | (at & 0xfffffu);
    const uint8_t fold = bank[at & 0x800000u ? 3 : 1] & 0x80;
    const uint32_t half_bank = (at >> 16) & (fold ? 0x1fu : 0x3fu);
    return half_bank << 15 | (at & 0x7fffu);
}

static uint8_t stream_byte(snes_sdd1_t *d) {
    const uint32_t at = d->source++;
    return at < machine.cpu.rom_bytes ? machine.cpu.rom[at] : 0;
}

/* The next run of size 2^k: its length, with bit 7 set when it ends without
 * a disagreement.  (The full run of 128 is bit 7 plus 128: zero.) */
static uint8_t next_run(snes_sdd1_t *d, unsigned k) {
    if (!d->ready) { d->window |= stream_byte(d); d->ready = 8; }
    d->window = (uint16_t)(d->window << 1);
    --d->ready;
    if (!(d->window & 0x8000u)) return (uint8_t)(0x80u + (1u << k));
    /* the k bits under the flag, first bit lowest, count back from 2^k */
    unsigned back = 0;
    for (unsigned i = 0; i < k; ++i) back |= (unsigned)((d->window >> (14 - i)) & 1u) << i;
    d->window = (uint16_t)(d->window << k);
    d->ready = (int8_t)(d->ready - (int)k);
    if (d->ready < 0) {
        d->window |= (uint16_t)(stream_byte(d) << -d->ready);
        d->ready = (int8_t)(d->ready + 8);
    }
    return (uint8_t)((1u << k) - back);
}

static unsigned context_bit(snes_sdd1_t *d, unsigned context) {
    snes_sdd1_ctx_t *c = &d->context[context];
    const unsigned state = c->state, k = run_bits[state];
    unsigned bit = c->likely;
    if (!(d->run[k] & 0x7f)) d->run[k] = next_run(d, k);
    const uint8_t left = --d->run[k];
    if (left == 0x80) c->state = after_run[state];
    else if (!left) {
        c->state = after_miss[state];
        bit ^= 1;
        if (state < 2) c->likely = (uint8_t)bit;
    }
    return bit;
}

/* The context: the plane's parity over a few of the plane's earlier bits,
 * the two or three above the pixel and the one or two before it. */
static unsigned plane_bit(snes_sdd1_t *d, unsigned plane) {
    const unsigned past = d->past[plane];
    const unsigned bit = context_bit(d, (plane & 1) << 4 | (past & d->above) >> 5 | (past & d->before));
    d->past[plane] = (uint16_t)(past << 1 | bit);
    return bit;
}

static void stream_open(snes_sdd1_t *d, uint32_t source) {
    static const uint8_t planes[4] = {2, 8, 4, 0};
    static const uint16_t above[4] = {0x1c0, 0x180, 0x0c0, 0x180};
    d->source = source;
    const uint8_t head = stream_byte(d);
    d->planes = planes[head >> 6];
    d->above = above[(head >> 4) & 3];
    d->before = (head & 0x30) == 0x30 ? 3 : 1;
    d->window = (uint16_t)(head << 11 | stream_byte(d) << 3);
    d->ready = 5;
    d->plane = d->row = 0;
    memset(d->run, 0, sizeof d->run);
    memset(d->past, 0, sizeof d->past);
    memset(d->context, 0, sizeof d->context);
}

static uint8_t stream_out(snes_sdd1_t *d) {
    if (!d->planes) { /* packed: one bit from each plane, lowest first */
        unsigned v = 0;
        for (unsigned plane = 0; plane < 8; ++plane) v |= plane_bit(d, plane) << plane;
        return (uint8_t)v;
    }
    const unsigned plane = d->plane;
    d->plane ^= 1;
    if (!(plane & 1)) { /* a row of the pair: both bits of each pixel */
        for (unsigned x = 0; x < 8; ++x) { plane_bit(d, plane); plane_bit(d, plane + 1); }
    } else if (++d->row == 8) {
        d->row = 0;
        d->plane = (uint8_t)((d->plane + 2) & (d->planes - 1));
    }
    return (uint8_t)d->past[plane];
}

/* A read of $C0-$FF.  It is a decompressed byte when the running DMA channel
 * asked for it: the channel's own address (the DMA leaves it in place or
 * steps it, the stream follows its first value). */
int snes_sdd1_dma_read(uint32_t at, uint8_t *out) {
    snes_sdd1_t *d = &machine.sdd1;
    const unsigned enabled = d->r4800 & d->r4801;
    if (!(enabled & machine.mdma_mask) || !machine.mdma_left) return 0;
    unsigned channel = 0;
    while (!(machine.mdma_mask >> channel & 1)) ++channel;
    const uint8_t *dma = machine.dma[channel];
    if (!(enabled >> channel & 1) || (dma[0] & 0x80) ||
        at != ((uint32_t)dma[4] << 16 | (uint32_t)dma[3] << 8 | dma[2])) return 0;
    if (!d->active) {
        stream_open(d, snes_sdd1_rom_index(at));
        d->active = 1;
    }
    *out = stream_out(d);
    if (machine.mdma_left == 1) { /* the last byte disarms the channel */
        d->active = 0;
        d->r4801 &= (uint8_t)~(1u << channel);
    }
    return 1;
}
