#include "saturn.h"
#include "saturn_scsp_sound.h"
#include <string.h>

static int clamp_i(int v, int lo, int hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

/* Public TL attenuation table (ST-077 Table 4.18), Q16 multipliers for
   TL bits 0..7. */
static int tl_apply(int sample, unsigned tl)
{
    static const uint32_t mul[8] = {
        62758u, 60080u, 55093u, 46341u, 32768u, 16384u, 4096u, 256u
    };
    uint32_t g = 65536u;
    for (unsigned i = 0; i < 8u; i++)
        if (tl & (1u << i)) g = (g * mul[i]) >> 16;
    return (int)(((int64_t)sample * g) >> 16);
}

/* 10-bit EG attenuation to linear gain: 64 steps per 6 dB (HLE scale). */
static int eg_apply(int sample, unsigned atten)
{
    if (atten >= 1023u) return 0;
    const unsigned sh = atten >> 6;
    if (sh >= 16u) return 0;
    const uint32_t hi = 65536u >> sh;
    const uint32_t lo = 65536u >> (sh + 1u);
    const uint32_t g = hi - (hi - lo) * (atten & 63u) / 64u;
    return (int)(((int64_t)sample * g) >> 16);
}

/* 64-entry rate scale with fractional Q12 attenuation steps.  Rate 0 is
   stopped, the rate 31 setting (6-bit index 62) moves 128/1024 per sample,
   and every four rate indices halve the speed; the fractional factors keep
   intermediate rates monotonic.  KRS/octave/FNS add to the 6-bit index
   (KRS=15 disables scaling, otherwise base + 2*rate). */
static uint32_t eg_step_q12(unsigned rate)
{
    if (rate == 0u) return 0u;
    if (rate > 62u) rate = 62u;
    const unsigned e = 62u - rate;
    const unsigned sh = e >> 2;
    const unsigned frac = e & 3u;
    static const unsigned factor[4] = { 16u, 13u, 11u, 10u };
    const uint64_t v = ((uint64_t)128u * 4096u * factor[frac]) >> (sh + 4u);
    return (uint32_t)(v ? v : 1u);
}

static unsigned eg_rate_index(unsigned base, unsigned krs, int oct, unsigned fns)
{
    int r = (int)(base * 2u);
    if (krs != 15u) r += oct + 2 * (int)krs + (int)((fns >> 9) & 1u);
    return (unsigned)clamp_i(r, 0, 63);
}

/* Public ST-077 Table 4.21 LFO frequencies in 0.01 Hz units (0.17..172.3). */
static const uint16_t lfo_freq_centihz[32] = {
    17, 19, 23, 27, 34, 39, 45, 55, 68, 78, 92, 110, 139, 160, 187, 227,
    287, 331, 392, 479, 615, 718, 860, 1080, 1440, 1720, 2150, 2870, 4310,
    5740, 8610, 17230
};

/* Sensitivity tables from ST-077 Tables 4.24: ALFOS displacement in EG
   attenuation steps (64 steps / 6 dB) and PLFOS as a Q16 pitch delta ratio
   corresponding to 7..494 cents. */
static const uint16_t alfo_steps[8] = { 0, 4, 9, 16, 32, 64, 128, 256 };
static const uint16_t plfo_q16[8] = {
    0, 265, 513, 1029, 2117, 4378, 9240, 21650
};

static uint32_t lfo_phase_inc(unsigned lfof)
{
    const uint64_t hz100 = lfo_freq_centihz[lfof & 31u];
    return (uint32_t)((hz100 * 4294967296ull) / 4410000ull);
}

/* ALFO output is an 8-bit attenuation (00H = 0 dB, FFH = deepest). */
static uint8_t lfo_am_wave(unsigned wave, uint32_t phase, uint16_t noise)
{
    const uint8_t t = (uint8_t)(phase >> 24);
    switch (wave & 3u) {
    case 0: return t;                                  /* saw descending in dB */
    case 1: return t < 128u ? 0u : 255u;               /* square */
    case 2: return (uint8_t)(t < 128u ? t * 2u : (255u - t) * 2u); /* triangle */
    default: return (uint8_t)noise;                    /* noise */
    }
}

/* PLFO output is a signed 8-bit pitch value (-128..+127). */
static int8_t lfo_pm_wave(unsigned wave, uint32_t phase, uint16_t noise)
{
    const uint8_t t = (uint8_t)(phase >> 24);
    switch (wave & 3u) {
    case 0: return (int8_t)(t ^ 0x80u);                /* saw rising */
    case 1: return t < 128u ? (int8_t)127 : (int8_t)-128; /* square */
    case 2: return (int8_t)(t < 128u ? (int)((t << 1) - 128) : (int)(127 - ((t - 128) << 1)));
    default: return (int8_t)noise;                     /* noise */
    }
}

static void slot_trigger_on(Saturn *s, unsigned n)
{
    SaturnScspSlot *st = &s->state.scsp_snd.slot[n];
    const uint8_t *sl = s->state.scsp + n * 0x20u;
    const unsigned ar = sl[9] & 0x1fu;
    const unsigned eghold = (sl[9] >> 5) & 1u;
    st->active = 1;
    st->key_down = 1;
    st->eg_state = SCSP_EG_ATTACK;
    st->reverse = 0;
    st->eg_frac = 0;
    if (eghold) {
        st->eg_atten = 0;
        st->eg_hold = (uint16_t)((ar + 1u) * 128u);
    } else {
        st->eg_atten = 0x3ffu;
        st->eg_hold = 0;
    }
    st->noise = (uint16_t)(0xace1u ^ (n * 0x9e37u));
    st->lfo_phase = 0;
    st->lfo_noise = (uint16_t)(0x5a5au ^ (n * 0x9e37u));
    st->lfo_am = 0;
    st->lfo_pm = 0;
    st->sample = 0;
    st->hist_last = 0;
    st->hist_prev = 0;
    s->state.snd.slot_pos[n] = 0;
    s->state.snd.slot_on |= 1u << n;
}

static void slot_stop(Saturn *s, unsigned n)
{
    SaturnScspSlot *st = &s->state.scsp_snd.slot[n];
    st->active = 0;
    st->key_down = 0;
    st->eg_state = SCSP_EG_STOP;
    st->sample = 0;
    st->hist_last = 0;
    st->hist_prev = 0;
    st->lfo_am = 0;
    st->lfo_pm = 0;
    s->state.snd.slot_on &= ~(1u << n);
}

void saturn_scsp_sound_key_on(void *saturn, unsigned n)
{
    Saturn *s = saturn;
    if (!s || n >= 32u) return;
    SaturnScspSlot *st = &s->state.scsp_snd.slot[n];
    if (st->key_down) return;
    slot_trigger_on(s, n);
}

void saturn_scsp_sound_key_off(void *saturn, unsigned n)
{
    Saturn *s = saturn;
    if (!s || n >= 32u) return;
    SaturnScspSlot *st = &s->state.scsp_snd.slot[n];
    if (!st->key_down) return;
    st->key_down = 0;
    if (st->eg_state != SCSP_EG_STOP)
        st->eg_state = SCSP_EG_RELEASE;
}

static int16_t sous_read(unsigned code, unsigned current,
                         const int16_t *last, const int16_t *prev)
{
    const unsigned target = (current + (code & 0x1fu)) & 31u;
    const int latest = (code >= 0x1cu && code <= 0x3bu);
    return latest ? last[target] : prev[target];
}

static int pcm_at(Saturn *s, unsigned sa, unsigned lsa, unsigned lea,
                  unsigned lpctl, unsigned pcm8, unsigned sbctl, int64_t idx)
{
    if (idx < 0) idx = 0;
    if (lea > lsa && lpctl) {
        const uint32_t span = lea - lsa;
        if (idx >= (int64_t)lsa) idx = (int64_t)lsa + (uint32_t)(idx - (int64_t)lsa) % span;
    } else if (lea && idx >= (int64_t)lea) {
        idx = lea - 1u;
    }
    const uint32_t addr = (sa + (uint32_t)idx * (pcm8 ? 1u : 2u)) & 0x7ffffu;
    int value;
    if (pcm8) {
        uint8_t v = s->state.sound[addr];
        if (sbctl & 1u) v ^= 0x7fu;
        if (sbctl & 2u) v ^= 0x80u;
        value = (int)(int8_t)v * 256;
    } else {
        uint16_t v = (uint16_t)((uint16_t)s->state.sound[addr] << 8 |
                                s->state.sound[(addr + 1u) & 0x7ffffu]);
        if (sbctl & 1u) v ^= 0x7fffu;
        if (sbctl & 2u) v ^= 0x8000u;
        value = (int)(int16_t)v;
    }
    return value;
}

static int source_pcm(Saturn *s, unsigned n, const uint8_t *sl, unsigned sa,
                      unsigned lsa, unsigned lea, unsigned lpctl, unsigned pcm8,
                      unsigned sbctl, unsigned mdl, unsigned mdxsl, unsigned mdysl,
                      const int16_t *old_last, const int16_t *old_prev,
                      uint32_t phase, unsigned *out_idx)
{
    int64_t read_phase = (int64_t)phase;
    if (mdl >= 5u) {
        const int xd = sous_read(mdxsl, n, old_last, old_prev);
        const int yd = sous_read(mdysl, n, old_last, old_prev);
        const int zd = (xd + yd) / 2;
        const uint32_t shift = 32u << (mdl - 5u);
        /* ZD*shift/32768 samples, converted to the 1/1024 phase units
           with the fractional part kept for linear interpolation. */
        read_phase += ((int64_t)zd * (int64_t)shift) >> 5;
    }
    if (read_phase < 0) read_phase = 0;
    const int64_t idx = read_phase >> 10;
    const unsigned frac = (unsigned)(read_phase & 0x3ff);
    const int a = pcm_at(s, sa, lsa, lea, lpctl, pcm8, sbctl, idx);
    const int b = pcm_at(s, sa, lsa, lea, lpctl, pcm8, sbctl, idx + 1);
    if (out_idx) *out_idx = (unsigned)idx;
    return (int)(((int64_t)a * (1024 - (int64_t)frac) + (int64_t)b * frac) >> 10);
}

void saturn_scsp_sound_sample(void *saturn)
{
    Saturn *s = saturn;
    if (!s) return;
    int16_t old_last[32], old_prev[32];
    for (unsigned n = 0; n < 32u; n++) {
        old_last[n] = s->state.scsp_snd.slot[n].hist_last;
        old_prev[n] = s->state.scsp_snd.slot[n].hist_prev;
    }

    for (unsigned n = 0; n < 32u; n++) {
        SaturnScspSlot *st = &s->state.scsp_snd.slot[n];
        const int requested = (s->state.snd.slot_on >> n) & 1u;
        if (requested && !st->active) {
            /* HLE synthesis writes slot_on directly; start the slot lazily. */
            slot_trigger_on(s, n);
        } else if (!requested && st->active) {
            slot_stop(s, n);
        }
        if (!st->active) {
            st->sample = 0;
            st->hist_last = 0;
            st->hist_prev = 0;
            continue;
        }

        const uint8_t *sl = s->state.scsp + n * 0x20u;
        const uint32_t w0 = (uint32_t)sl[0] << 8 | sl[1];
        const uint32_t w8 = (uint32_t)sl[8] << 8 | sl[9];
        const uint32_t w10 = (uint32_t)sl[10] << 8 | sl[11];
        const uint32_t w14 = (uint32_t)sl[14] << 8 | sl[15];
        const unsigned sbctl = (w0 >> 9) & 3u;
        const unsigned ssctl = (w0 >> 7) & 3u;
        const unsigned lpctl = (w0 >> 5) & 3u;
        const unsigned pcm8 = (w0 >> 4) & 1u;
        const unsigned sa = ((w0 & 0xfu) << 16) | ((uint32_t)sl[2] << 8) | sl[3];
        const unsigned lsa = ((unsigned)sl[4] << 8) | sl[5];
        const unsigned lea = ((unsigned)sl[6] << 8) | sl[7];
        const unsigned d2r = (w8 >> 11) & 0x1fu;
        const unsigned d1r = (w8 >> 6) & 0x1fu;
        const unsigned eghold = (w8 >> 5) & 1u;
        const unsigned ar = w8 & 0x1fu;
        const unsigned krs = (w10 >> 10) & 0xfu;
        const unsigned dl = (w10 >> 5) & 0x1fu;
        const unsigned rr = w10 & 0x1fu;
        const unsigned sdir = sl[12] & 1u;
        const unsigned tl = sl[13];
        const unsigned mdl = (w14 >> 12) & 0xfu;
        const unsigned mdxsl = (w14 >> 6) & 0x3fu;
        const unsigned mdysl = w14 & 0x3fu;
        const uint32_t w12 = (uint32_t)sl[0x12] << 8 | sl[0x13];
        const unsigned lfore = (w12 >> 15) & 1u;
        const unsigned lfof = (w12 >> 10) & 0x1fu;
        const unsigned plfows = (w12 >> 8) & 3u;
        const unsigned plfos = (w12 >> 5) & 7u;
        const unsigned alfows = (w12 >> 3) & 3u;
        const unsigned alfos = w12 & 7u;
        int oct = (int)((sl[0x10] >> 3) & 0xfu);
        if (oct >= 8) oct -= 16;
        const unsigned fns = ((unsigned)(sl[0x10] & 3u) << 8) | sl[0x11];

        /* Slot LFO: optional LFORE reset, phase accumulator and waveforms. */
        if (lfore) {
            st->lfo_phase = 0;
        } else {
            st->lfo_phase += lfo_phase_inc(lfof);
        }
        {
            uint16_t l = st->lfo_noise;
            l = (uint16_t)((l >> 1) ^ ((l & 1u) ? 0xb400u : 0u));
            if (!l) l = (uint16_t)(0x5a5au ^ (n * 0x9e37u));
            st->lfo_noise = l;
        }
        st->lfo_am = lfo_am_wave(alfows, st->lfo_phase, st->lfo_noise);
        st->lfo_pm = lfo_pm_wave(plfows, st->lfo_phase, st->lfo_noise);

        /* Envelope generator update: attack -> decay1 -> decay2 -> release. */
        uint32_t eg_total = ((uint32_t)st->eg_atten << 12) | st->eg_frac;
        if (st->eg_state == SCSP_EG_ATTACK) {
            if (eghold) {
                if (st->eg_hold) st->eg_hold--;
                else st->eg_state = SCSP_EG_DECAY1;
                eg_total = 0;
            } else {
                const uint32_t step = eg_step_q12(eg_rate_index(ar, krs, oct, fns));
                if (step) {
                    eg_total = eg_total > step ? eg_total - step : 0;
                    if (eg_total == 0) {
                        if (eghold) st->eg_hold = (uint16_t)((ar + 1u) * 128u);
                        else st->eg_state = SCSP_EG_DECAY1;
                    }
                }
            }
        } else if (st->eg_state == SCSP_EG_DECAY1) {
            const uint32_t step = eg_step_q12(eg_rate_index(d1r, krs, oct, fns));
            const uint32_t target = (uint32_t)(dl << 5) << 12;
            if (step) {
                eg_total += step;
                if (eg_total > target) eg_total = target;
            }
            if (eg_total >= target) st->eg_state = SCSP_EG_DECAY2;
        } else if (st->eg_state == SCSP_EG_DECAY2) {
            if (d2r) {
                const uint32_t step = eg_step_q12(eg_rate_index(d2r, krs, oct, fns));
                eg_total += step;
                if (eg_total > (0x3ffu << 12)) eg_total = 0x3ffu << 12;
            }
        } else if (st->eg_state == SCSP_EG_RELEASE) {
            const uint32_t step = eg_step_q12(eg_rate_index(rr, krs, oct, fns));
            eg_total += step;
            if (eg_total >= (0x3ffu << 12)) {
                st->eg_atten = 0x3ffu;
                st->eg_frac = 0;
                slot_stop(s, n);
                continue;
            }
        }
        st->eg_atten = (uint16_t)(eg_total >> 12);
        st->eg_frac = (uint16_t)(eg_total & 0xfffu);

        int value = 0;
        if ((ssctl == 0u || sdir) && ssctl == 0u) {
            unsigned idx = 0;
            value = source_pcm(s, n, sl, sa, lsa, lea, lpctl, pcm8, sbctl,
                               mdl, mdxsl, mdysl, old_last, old_prev,
                               s->state.snd.slot_pos[n], &idx);
        } else if (ssctl == 1u) {
            uint16_t l = st->noise;
            l = (uint16_t)((l >> 1) ^ ((l & 1u) ? 0xb400u : 0u));
            if (!l) l = (uint16_t)(0xace1u ^ n);
            st->noise = l;
            value = (int)(int16_t)l;
        } else {
            value = 0;          /* SSCTL 2 = internal zero, 3 reserved */
        }

        if (!sdir) {
            value = tl_apply(value, tl);
            unsigned atten = st->eg_atten;
            if (alfos) {
                const unsigned add = ((unsigned)st->lfo_am * alfo_steps[alfos]) >> 8;
                atten += add;
                if (atten > 0x3ffu) atten = 0x3ffu;
            }
            value = eg_apply(value, atten);
        }
        if (value > 32767) value = 32767;
        if (value < -32768) value = -32768;
        st->sample = (int16_t)value;
        st->hist_prev = st->hist_last;
        st->hist_last = st->sample;

        /* Phase generator advance and loop control. */
        const uint32_t base = 1024u + fns;
        uint32_t inc = oct >= 0 ? base << oct : base >> -oct;
        if (plfos) {
            const int64_t delta = ((int64_t)inc * (int64_t)st->lfo_pm * plfo_q16[plfos]) >> 23;
            const int64_t mod = (int64_t)inc + delta;
            inc = mod > 0 ? (uint32_t)mod : 1u;
        }
        uint32_t pos = s->state.snd.slot_pos[n];
        if (lpctl >= 2u && st->reverse) {
            pos = pos > inc ? pos - inc : 0;
            if (lea > lsa && pos <= (lsa << 10)) {
                if (lpctl == 2u) {
                    pos = lea << 10;
                } else {
                    st->reverse = 0;
                    pos = lsa << 10;
                }
            }
        } else {
            pos += inc;
            if (lea && (pos >> 10) >= lea) {
                if (lpctl == 0u) {
                    slot_stop(s, n);
                    continue;
                }
                if (lpctl >= 2u) {
                    st->reverse = 1;
                    const uint32_t over = pos - (lea << 10);
                    pos = (lea << 10) > over ? (lea << 10) - over : lsa << 10;
                    if (pos < (lsa << 10)) pos = lsa << 10;
                } else {
                    const uint32_t span = (lea > lsa ? lea - lsa : 1u) << 10;
                    pos = (lsa << 10) + ((pos - (lea << 10)) % span);
                }
            }
        }
        s->state.snd.slot_pos[n] = pos;
    }
}
