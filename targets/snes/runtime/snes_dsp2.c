/* DSP-2 (NEC uPD7725) HLE: Dungeon Master's bitmap/tile and multiply commands. */
#include "snes.h"
#include <string.h>

static snes_dsp2_t *const d = &machine.dsp2;

void snes_dsp2_reset(void) {
    memset(d, 0, sizeof *d);
    d->waiting_for_command = 1;
}

int snes_dsp2_window(const snes_cpu_t *c, uint32_t at) {
    if (!machine.dsp2_attached) return 0;
    const unsigned bank = at >> 16, off = at & 0xffff;
    /* Dungeon Master's board maps the uPD7725 at 20-3f,a0-bf:8000-ffff
     * (mask 0x3fff); the other NEC LoROM boards use 30-3f,b0-bf. */
    if (c && !c->hirom && bank >= 0x20 && bank <= 0x3f) return off >= 0x8000;
    if (c && !c->hirom && bank >= 0xa0 && bank <= 0xbf) return off >= 0x8000;
    if (c && c->hirom && (bank <= 0x1f || (bank >= 0x80 && bank <= 0x9f))) return off >= 0x6000 && off < 0x8000;
    return 0;
}

static void op01(void) {
    uint8_t *p1 = d->parameters, *p2a = d->output, *p2b = d->output + 16;
    for (int j = 0; j < 8; j++) {
        const uint8_t c0 = *p1++, c1 = *p1++, c2 = *p1++, c3 = *p1++;
        *p2a++ = (uint8_t)((c0 & 0x10) << 3 | (c0 & 0x01) << 6 | (c1 & 0x10) << 1 |
                           (c1 & 0x01) << 4 | (c2 & 0x10) >> 1 | (c2 & 0x01) << 2 |
                           (c3 & 0x10) >> 3 | (c3 & 0x01));
        *p2a++ = (uint8_t)((c0 & 0x20) << 2 | (c0 & 0x02) << 5 | (c1 & 0x20) |
                           (c1 & 0x02) << 3 | (c2 & 0x20) >> 2 | (c2 & 0x02) << 1 |
                           (c3 & 0x20) >> 4 | (c3 & 0x02) >> 1);
        *p2b++ = (uint8_t)((c0 & 0x40) << 1 | (c0 & 0x04) << 4 | (c1 & 0x40) >> 1 |
                           (c1 & 0x04) << 2 | (c2 & 0x40) >> 3 | (c2 & 0x04) |
                           (c3 & 0x40) >> 5 | (c3 & 0x04) >> 2);
        *p2b++ = (uint8_t)((c0 & 0x80) | (c0 & 0x08) << 3 | (c1 & 0x80) >> 2 |
                           (c1 & 0x08) << 1 | (c2 & 0x80) >> 4 | (c2 & 0x08) >> 1 |
                           (c3 & 0x80) >> 6 | (c3 & 0x08) >> 3);
    }
}
static void op05(void) {
    const uint8_t color = d->op05transparent & 0x0f;
    const uint8_t *p1 = d->parameters, *p2 = d->parameters + d->op05len;
    uint8_t *p3 = d->output;
    for (int n = 0; n < d->op05len; n++) {
        const uint8_t c1 = *p1++, c2 = *p2++;
        *p3++ = (uint8_t)(((c2 >> 4) == color ? c1 & 0xf0 : c2 & 0xf0) |
                          ((c2 & 0x0f) == color ? c1 & 0x0f : c2 & 0x0f));
    }
}
static void op06(void) {
    for (int i = 0, j = d->op06len - 1; i < d->op06len; i++, j--)
        d->output[j] = (uint8_t)((d->parameters[i] << 4) | (d->parameters[i] >> 4));
}
static void op09(void) {
    d->out_count = 4;
    d->op09word1 = (uint16_t)(d->parameters[0] | d->parameters[1] << 8);
    d->op09word2 = (uint16_t)(d->parameters[2] | d->parameters[3] << 8);
    const uint32_t r = (uint32_t)d->op09word1 * d->op09word2;
    d->output[0] = (uint8_t)r; d->output[1] = (uint8_t)(r >> 8);
    d->output[2] = (uint8_t)(r >> 16); d->output[3] = (uint8_t)(r >> 24);
}
static void op0d(void) {
    uint32_t multiplier, pixloc = 0;
    uint8_t pixelarray[512];
    if (d->op0dinlen <= d->op0doutlen) multiplier = 0x10000;
    else multiplier = (uint32_t)(d->op0dinlen << 17) / (uint32_t)((d->op0doutlen << 1) + 1);
    for (int i = 0; i < d->op0doutlen * 2; i++) {
        const int j = (int)(pixloc >> 16);
        if (j & 1) pixelarray[i] = d->parameters[j >> 1] & 0x0f;
        else pixelarray[i] = (d->parameters[j >> 1] & 0xf0) >> 4;
        pixloc += multiplier;
    }
    for (int i = 0; i < d->op0doutlen; i++)
        d->output[i] = (uint8_t)((pixelarray[i << 1] << 4) | pixelarray[(i << 1) + 1]);
}

uint8_t snes_dsp2_read(uint16_t off) {
    if (off & 1) return 0;
    if (d->out_count) {
        const uint8_t v = d->output[d->out_index++ & 511];
        if (d->out_count == d->out_index) d->out_count = 0;
        return v;
    }
    return 0xff;
}

void snes_dsp2_write(uint16_t off, uint8_t v) {
    if (off & 1) return;
    if (d->waiting_for_command) {
        d->command = v;
        d->in_index = 0;
        d->waiting_for_command = 0;
        switch (v) {
        case 0x01: d->in_count = 32; break;
        case 0x03: case 0x05: case 0x06: d->in_count = 1; break;
        case 0x09: d->in_count = 4; break;
        case 0x0d: d->in_count = 2; break;
        default: d->in_count = 0; break;
        }
    } else {
        d->parameters[d->in_index++ & 511] = v;
    }
    if (d->in_count == d->in_index) {
        d->waiting_for_command = 1;
        d->out_index = 0;
        switch (d->command) {
        case 0x01: d->out_count = 32; op01(); break;
        case 0x03: d->op05transparent = d->parameters[0]; break;
        case 0x05:
            if (d->op05haslen) { d->op05haslen = 0; d->out_count = (uint16_t)d->op05len; op05(); }
            else { d->op05len = d->parameters[0]; d->in_index = 0; d->in_count = (uint16_t)(d->op05len * 2); d->op05haslen = 1; if (v) d->waiting_for_command = 0; }
            break;
        case 0x06:
            if (d->op06haslen) { d->op06haslen = 0; d->out_count = (uint16_t)d->op06len; op06(); }
            else { d->op06len = d->parameters[0]; d->in_index = 0; d->in_count = (uint16_t)d->op06len; d->op06haslen = 1; if (v) d->waiting_for_command = 0; }
            break;
        case 0x09: op09(); break;
        case 0x0d:
            if (d->op0dhaslen) { d->op0dhaslen = 0; d->out_count = (uint16_t)d->op0doutlen; op0d(); }
            else { d->op0dinlen = d->parameters[0]; d->op0doutlen = d->parameters[1]; d->in_index = 0; d->in_count = (uint16_t)((d->op0dinlen + 1) >> 1); d->op0dhaslen = 1; if (v) d->waiting_for_command = 0; }
            break;
        default: break;
        }
    }
}
