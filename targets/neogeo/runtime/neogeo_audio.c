#include "neogeo.h"

#include <string.h>

static int clamp(int value, int lo, int hi)
{
    return value < lo ? lo : value > hi ? hi : value;
}

static unsigned address(const uint8_t *regs, unsigned lo, unsigned hi)
{
    return (regs[lo] | regs[hi] << 8) * 512u;
}

void ng_ym_reset(NgAudioState *audio, uint64_t cycle)
{
    memset(audio, 0, sizeof *audio);
    md_ym_reset(&audio->fm);
    audio->mask = 0xbf;
    audio->noise = 1;
    audio->next = cycle - cycle % 216 + 216;
}

void ng_ym_write(NgAudioState *audio, unsigned bank, unsigned reg, uint8_t value)
{
    const uint8_t *r = audio->regs[bank];
    if (reg >= 0x30 || (!bank && reg >= 0x20 && reg != 0x2a && reg != 0x2b))
        md_ym_write(&audio->fm, bank, (uint8_t)reg, value);
    if (bank && reg == 0) {
        for (unsigned i = 0; i < 6; ++i) {
            if (!(value & (1u << i))) continue;
            NgAdpcm *ch = &audio->a[i];
            if (value & 0x80) ch->active = 0;
            else *ch = (NgAdpcm){.nibble = address(r, 0x10 + i, 0x18 + i), .active = 1};
        }
    }
    if (bank) return;
    if (reg == 0x10) {
        if (value & 1) audio->b = (NgAdpcm){0};
        else if (value & 0x80) {
            audio->b = (NgAdpcm){.nibble = address(r, 0x12, 0x13), .step = 127, .active = 1};
            audio->fraction = 0;
            audio->eos &= 0x3f;
        }
    } else if (reg == 0x1c) {
        audio->mask = (uint8_t)(~value & 0xbf);
        audio->eos &= audio->mask;
    } else if (reg == 0x0d) {
        audio->envelope_step = 31;
        audio->envelope_attack = (value & 4) ? 31 : 0;
        audio->envelope_hold = 0;
        audio->envelope_phase = 0;
    }
}

/* The chip interface: a write dated at OPNB samples, one in flight between
 * renders and reads.  The machine catches up before every access, so its
 * dates equal the sample `next` opens and a pending write is unobservable
 * until then — chip_write first applies the older one, which keeps a burst
 * of writes in issue order for the register edges the board clocks. */
void ng_chip_write(NgAudioState *a, uint64_t date, unsigned bank, unsigned reg, uint8_t value)
{
    ng_chip_apply(a);
    a->pend_n = 1;
    a->pend_date = date;
    a->pend_bank = (uint8_t)bank;
    a->pend_reg = (uint8_t)reg;
    a->pend_value = value;
}

/* The pending write: the register file, then the chip's state changes. */
void ng_chip_apply(NgAudioState *a)
{
    if (!a->pend_n) return;
    a->regs[a->pend_bank][a->pend_reg] = a->pend_value;
    ng_ym_write(a, a->pend_bank, a->pend_reg, a->pend_value);
    a->pend_n = 0;
}

static int delta(unsigned code, int step)
{
    int magnitude = (int)(2 * (code & 7) + 1) * step / 8;
    return (code & 8) ? -magnitude : magnitude;
}

static void clock_adpcm_a(NgAudioState *a, NgSampleRead read, void *user)
{
    static const uint16_t steps[49] = {
        16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73,
        80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
        337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060,
        1166, 1282, 1411, 1552
    };
    static const int8_t adjust[8] = {-1, -1, -1, -1, 2, 5, 7, 9};
    const uint8_t *r = a->regs[1];
    for (unsigned i = 0; i < 6; ++i) {
        NgAdpcm *ch = &a->a[i];
        if (!ch->active) continue;
        unsigned stop = address(r, 0x20 + i, 0x28 + i) + 512;
        if (((ch->nibble ^ stop) & 0x1fffff) == 0) {
            ch->active = 0;
            a->eos |= (uint8_t)(1u << i);
            continue;
        }
        unsigned code = read(user, ch, 0);
        int accumulator = (ch->sample + delta(code, steps[ch->step])) & 4095;
        ch->sample = (accumulator ^ 2048) - 2048;
        ch->step = clamp(ch->step + adjust[code & 7], 0, 48);
    }
}

static void clock_adpcm_b(NgAudioState *a, NgSampleRead read, void *user)
{
    static const uint8_t adjust[8] = {57, 57, 57, 57, 77, 102, 128, 153};
    NgAdpcm *ch = &a->b;
    const uint8_t *r = a->regs[0];
    if (!ch->active) return;
    a->fraction += r[0x19] | r[0x1a] << 8;
    if (a->fraction < 65536) return;
    a->fraction -= 65536;
    unsigned code = read(user, ch, 1);
    ch->previous = ch->sample;
    ch->sample = clamp(ch->sample + delta(code, ch->step), -32768, 32767);
    ch->step = clamp(ch->step * adjust[code & 7] / 64, 127, 24576);
    if (ch->nibble == address(r, 0x14, 0x15) + 512) {
        if (r[0x10] & 0x10)
            *ch = (NgAdpcm){.nibble = address(r, 0x12, 0x13), .step = 127, .active = 1};
        else {
            ch->active = 0;
            a->eos |= 0x80;
        }
    }
}

/* `listen` zero: only the generators advance and nothing is mixed. */
static int ssg_sample(NgAudioState *a, int listen)
{
    static const int volume[32] = {
        0, 0, 16, 20, 25, 31, 39, 49, 62, 78, 98, 124, 156, 196, 247, 311,
        392, 493, 621, 782, 984, 1239, 1560, 1964, 2472, 3112, 3918, 4932,
        6209, 7816, 9840, 12388
    };
    const uint8_t *r = a->regs[0];
    /* The SSG runs at 2 MHz. Keep counters in 8 MHz clocks. */
    unsigned period = (r[6] & 31) * 64;
    a->noise_phase += 144;
    while (a->noise_phase >= (period ? period : 64)) {
        a->noise_phase -= period ? period : 64;
        a->noise = (a->noise >> 1) | (((a->noise ^ (a->noise >> 3)) & 1) << 16);
    }
    period = (r[11] | r[12] << 8) * 32u;
    if (!a->envelope_hold) a->envelope_phase += 144;
    while (!a->envelope_hold && a->envelope_phase >= (period ? period : 32)) {
        a->envelope_phase -= period ? period : 32;
        if (--a->envelope_step >= 0) continue;
        unsigned shape = r[13] & 15;
        if (!(shape & 8) || (shape & 1)) {
            a->envelope_step = 0;
            a->envelope_hold = 1;
            if (!(shape & 8)) a->envelope_attack = 0;
            else if (shape & 2) a->envelope_attack ^= 31;
        } else {
            a->envelope_step = 31;
            if (shape & 2) a->envelope_attack ^= 31;
        }
    }
    int result = 0;
    for (unsigned i = 0; i < 3; ++i) {
        period = (r[i * 2] | (r[i * 2 + 1] & 15) << 8) * 32u;
        if (!period) period = 32;
        /* The counter is almost always within one wrap: no division. */
        unsigned t = a->tone[i] + 144, wrap = period * 2;
        if (t >= wrap) {
            t -= wrap;
            if (t >= wrap) t %= wrap;
        }
        a->tone[i] = t;
        if (!listen) continue;
        unsigned level = r[8 + i] & 15;
        if ((r[7] & (1u << i) || a->tone[i] < period) &&
            (r[7] & (8u << i) || a->noise & 1))
            result += volume[(r[8 + i] & 16) ? a->envelope_step ^ a->envelope_attack
                                             : level * 2 + !!level];
    }
    return result;
}

/* One OPNB sample: the chip's render entry, the dated write applied first
 * if its sample has come (the write precedes the sample it is dated). */
void ng_ym_sample(NgAudioState *a, NgSampleRead read, void *user, NgPcm sink, void *sink_user)
{
    if (a->pend_n && a->pend_date <= a->next / 216u) ng_chip_apply(a);
    a->next += 216;
    if (++a->divider == 3) {
        a->divider = 0;
        clock_adpcm_a(a, read, user);
    }
    clock_adpcm_b(a, read, user);
    if (!sink) {
        md_ym_clock_opnb(&a->fm);
        (void)ssg_sample(a, 0);
        return;
    }
    int left, right;
    md_ym_sample_opnb(&a->fm, &left, &right);
    int ssg = ssg_sample(a, 1) / 4;
    left += ssg;
    right += ssg;
    const uint8_t *r = a->regs[1];
    for (unsigned i = 0; i < 6; ++i) {
        unsigned pan = r[8 + i];
        int attenuation = (31 - (pan & 31)) + (63 - (r[1] & 63));
        if (!a->a[i].active || attenuation >= 63) continue;
        int value = (a->a[i].sample * (15 - (attenuation & 7))) >> (1 + attenuation / 8);
        if (pan & 0x80) left += value;
        if (pan & 0x40) right += value;
    }
    r = a->regs[0];
    if (a->b.active) {
        int value = (a->b.previous * (int)(65536 - a->fraction) +
                     a->b.sample * (int)a->fraction) >> 16;
        value = value * r[0x1b] / 512;
        if (r[0x11] & 0x80) left += value;
        if (r[0x11] & 0x40) right += value;
    }
    sink(sink_user, (int16_t)clamp(left, -32768, 32767), (int16_t)clamp(right, -32768, 32767));
}
