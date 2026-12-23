/* The four tone channels and the two sample FIFOs of the GBA. Everything is
   rendered late, up to the date at which a register or a sample changes. */
#include "gba_core.h"

#define REG(a) (g->io[(a) / 2])
/* First register of each channel: envelope or volume, then rate and trigger. */
static const uint8_t level_register[4] = {0x62, 0x68, 0x72, 0x78};
static const uint8_t rate_register[4] = {0x64, 0x6c, 0x74, 0x7c};

void gba_audio_reset(GbaBus *g)
{
    REG(0x88) = 0x200;
}

static uint32_t tone_period(GbaBus *g, unsigned i)
{
    unsigned rate = REG(rate_register[i]);
    if (i == 3) {
        unsigned divisor = rate & 7;
        return (divisor ? divisor * 32 : 16) << ((rate >> 4 & 15) + 1);
    }
    return (2048 - (rate & 2047)) * (i == 2 ? 8 : 16);
}

/* A channel whose converter is off cannot run. */
static unsigned powered(GbaBus *g, unsigned i)
{
    return i == 2 ? REG(0x70) & 0x80 : REG(level_register[i]) & 0xf800;
}

static void trigger(GbaBus *g, unsigned i)
{
    GbaTone *t = &g->audio.tone[i];
    if (!t->length) t->length = i == 2 ? 256 : 64;
    t->period = tone_period(g, i);
    t->phase = 0;
    t->volume = (uint8_t)(REG(level_register[i]) >> 12);
    t->envelope = (REG(level_register[i]) >> 8) & 7;
    if (i == 2) t->step = 0;
    if (i == 3) t->lfsr = REG(0x7c) & 8 ? 0x7f : 0x7fff;
    t->on = powered(g, i) != 0;
    if (!i) {
        t->shadow = REG(0x64) & 2047;
        t->sweep = (REG(0x60) >> 4) & 7;
    }
}

static void sequencer(GbaBus *g)
{
    unsigned step = g->audio.sequencer++ & 7;
    if (!(step & 1))
        for (unsigned i = 0; i < 4; ++i) {
            GbaTone *t = &g->audio.tone[i];
            if ((REG(rate_register[i]) & 0x4000) && t->length && !--t->length) t->on = 0;
        }
    if ((step & 3) == 2) {
        GbaTone *t = &g->audio.tone[0];
        unsigned sweep = REG(0x60), shift = sweep & 7;
        if (((sweep >> 4) & 7) && t->on && !--t->sweep) {
            t->sweep = (sweep >> 4) & 7;
            unsigned change = t->shadow >> shift;
            unsigned rate = sweep & 8 ? t->shadow - change : t->shadow + change;
            if (rate > 2047) {
                t->on = 0;
            } else if (shift) {
                t->shadow = (uint16_t)rate;
                REG(0x64) = (uint16_t)((REG(0x64) & ~2047u) | rate);
                t->period = tone_period(g, 0);
            }
        }
    }
    if (step == 7)
        for (unsigned i = 0; i < 4; ++i) {
            if (i == 2) continue;
            GbaTone *t = &g->audio.tone[i];
            unsigned level = REG(level_register[i]);
            if (!((level >> 8) & 7) || !t->envelope || --t->envelope) continue;
            t->envelope = (level >> 8) & 7;
            if (level & 0x800) t->volume += t->volume < 15;
            else t->volume -= t->volume > 0;
        }
}

/* Level of a channel after one more output sample, between -15 and 15. */
static int tone(GbaBus *g, unsigned i)
{
    static const uint8_t duty[4] = {0x01, 0x03, 0x0f, 0xfc};
    GbaTone *t = &g->audio.tone[i];
    if (!t->on) return 0;
    t->phase += GBA_AUDIO_CYCLES;
    if (i < 2) {
        while (t->phase >= t->period) {
            t->phase -= t->period;
            ++t->step;
        }
        unsigned wave = duty[(REG(level_register[i]) >> 6) & 3];
        return (wave >> (t->step & 7)) & 1 ? t->volume : -(int)t->volume;
    }
    if (i == 2) {
        unsigned control = REG(0x70);
        while (t->phase >= t->period) {
            t->phase -= t->period;
            ++t->step;
        }
        unsigned bank = ((control >> 6) & 1) ^ ((control & 32) ? (t->step >> 5) & 1 : 0);
        unsigned pair = g->audio.wave[bank][(t->step >> 1) & 15];
        int digit = 2 * (int)(t->step & 1 ? pair & 15 : pair >> 4) - 15;
        unsigned volume = REG(0x72);
        if (volume & 0x8000) return (digit * 3) / 4;
        switch ((volume >> 13) & 3) {
        case 0: return 0;
        case 1: return digit;
        case 2: return digit / 2;
        default: return digit / 4;
        }
    }
    while (t->phase >= t->period) {
        t->phase -= t->period;
        unsigned bit = (t->lfsr ^ (t->lfsr >> 1)) & 1;
        t->lfsr = (uint16_t)(t->lfsr >> 1 | bit << (REG(0x7c) & 8 ? 6 : 14));
    }
    return t->lfsr & 1 ? -(int)t->volume : t->volume;
}

static void render(GbaBus *g)
{
    GbaAudio *s = &g->audio;
    int side[2] = {0, 0};
    if (REG(0x84) & 0x80) {
        unsigned mix = REG(0x82), route = REG(0x80), quarter = mix & 3;
        if (!(++s->ticks & 63)) sequencer(g);
        for (unsigned i = 0; i < 4; ++i) {
            int level = tone(g, i);
            /* Bits 8-11 send a channel to the right, 12-15 to the left. */
            if (route & (0x1000u << i)) side[0] += level;
            if (route & (0x100u << i)) side[1] += level;
        }
        for (unsigned c = 0; c < 2; ++c) {
            side[c] *= (int)((route >> (c ? 0 : 4)) & 7) + 1;
            side[c] = quarter > 1 ? side[c] : side[c] / (quarter ? 2 : 4);
        }
        for (unsigned f = 0; f < 2; ++f) {
            int level = s->sample[f] * (mix & (4u << f) ? 4 : 2);
            if (mix & (0x200u << (4 * f))) side[0] += level;
            if (mix & (0x100u << (4 * f))) side[1] += level;
        }
    }
    int bias = REG(0x88) & 0x3fe;
    if (s->count >= GBA_AUDIO_FRAMES) return;
    for (unsigned c = 0; c < 2; ++c) {
        int level = side[c] + bias;
        level = level < 0 ? 0 : level > 1023 ? 1023 : level;
        s->out[s->count][c] = (int16_t)((level - 512) * 64);
    }
    ++s->count;
}

void gba_audio_sync(GbaBus *g)
{
    while ((int32_t)(g->now - g->audio.at) >= 0) {
        render(g);
        g->audio.at += GBA_AUDIO_CYCLES;
    }
}

int gba_audio_overflow(GbaBus *g, unsigned timer)
{
    unsigned mix = REG(0x82), refill = 0;
    if (!(REG(0x84) & 0x80)) return 0;
    for (unsigned f = 0; f < 2; ++f) {
        if (((mix >> (10 + 4 * f)) & 1) != timer) continue;
        if (g->audio.fifo_count[f]) {
            gba_audio_sync(g);
            g->audio.sample[f] = g->audio.fifo[f][g->audio.fifo_read[f]++ & 31];
            --g->audio.fifo_count[f];
        }
        if (g->audio.fifo_count[f] <= 16) refill |= 1u << f;
    }
    return (int)refill;
}

void gba_audio_write(GbaBus *g, unsigned a, unsigned lanes)
{
    GbaAudio *s = &g->audio;
    unsigned value = REG(a);
    if (a >= 0xa0) {
        unsigned f = a >= 0xa4;
        for (unsigned i = 0; i < 2; ++i)
            if ((lanes >> (8 * i) & 255) && s->fifo_count[f] < 32)
                s->fifo[f][(s->fifo_read[f] + s->fifo_count[f]++) & 31] = (int8_t)(value >> (8 * i));
        return;
    }
    if (a >= 0x90) {
        uint8_t *bank = s->wave[(REG(0x70) >> 6 & 1) ^ 1];
        for (unsigned i = 0; i < 2; ++i)
            if (lanes >> (8 * i) & 255) bank[a - 0x90 + i] = (uint8_t)(value >> (8 * i));
        return;
    }
    if (a == 0x82) {
        for (unsigned f = 0; f < 2; ++f)
            if (value & lanes & (0x800u << (4 * f))) s->fifo_count[f] = 0;
        REG(a) &= 0x770f;
        return;
    }
    if (a == 0x84) {
        REG(a) &= 0x80;
        if (!(value & 0x80)) {
            for (unsigned i = 0x60; i < 0x82; i += 2) REG(i) = 0;
            memset(s->tone, 0, sizeof s->tone);
        }
        return;
    }
    if (!(REG(0x84) & 0x80)) {
        if (a < 0x82) REG(a) = 0;
        return;
    }
    for (unsigned i = 0; i < 4; ++i) {
        GbaTone *t = &s->tone[i];
        if (a == level_register[i] && (lanes & 255))
            t->length = i == 2 ? 256 - (value & 255) : 64 - (value & 63);
        if ((a == level_register[i] || (i == 2 && a == 0x70)) && !powered(g, i)) t->on = 0;
        if (a == rate_register[i]) {
            t->period = tone_period(g, i);
            if (value & lanes & 0x8000) trigger(g, i);
            REG(a) &= 0x7fff;
        }
    }
}

unsigned gba_audio_read(GbaBus *g, unsigned a)
{
    static const uint16_t readable[] = { /* from $60 to $8A */
        0x007f, 0xffc0, 0x4000, 0, 0xffc0, 0, 0x4000, 0, 0x00e0, 0xe000, 0x4000, 0,
        0xff00, 0, 0x40ff, 0, 0xff77, 0x770f, 0x0080, 0, 0xc3fe, 0};
    if (a >= 0x90) {
        const uint8_t *bank = g->audio.wave[(REG(0x70) >> 6 & 1) ^ 1];
        return gba_load(bank + a - 0x90, 2);
    }
    unsigned value = REG(a) & readable[(a - 0x60) / 2];
    if (a == 0x84) {
        gba_audio_sync(g);
        for (unsigned i = 0; i < 4; ++i) value |= (unsigned)(g->audio.tone[i].on != 0) << i;
    }
    return value;
}
