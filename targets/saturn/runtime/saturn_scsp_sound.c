#include "saturn.h"
#include "saturn_scsp_sound.h"
#include <string.h>

static int clamp_i(int v, int lo, int hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

/* TL to a Q16 gain: the products of the public attenuation table (ST-077 Table 4.18), whose Q16 factors for TL
   bits 0..7 are 62758, 60080, 55093, 46341, 32768, 16384, 4096 and 256, each product cut to 16 bits. */
static const uint32_t tl_gain[256] = {
    65536u, 62758u, 60080u, 57533u, 55093u, 52757u, 50506u, 48365u, 46341u, 44376u, 42483u, 40682u, 38956u, 37304u, 35713u, 34199u,
    32768u, 31379u, 30040u, 28766u, 27546u, 26378u, 25253u, 24182u, 23170u, 22188u, 21241u, 20341u, 19478u, 18652u, 17856u, 17099u,
    16384u, 15689u, 15020u, 14383u, 13773u, 13189u, 12626u, 12091u, 11585u, 11094u, 10620u, 10170u, 9739u, 9326u, 8928u, 8549u,
    8192u, 7844u, 7510u, 7191u, 6886u, 6594u, 6313u, 6045u, 5792u, 5547u, 5310u, 5085u, 4869u, 4663u, 4464u, 4274u,
    4096u, 3922u, 3755u, 3595u, 3443u, 3297u, 3156u, 3022u, 2896u, 2773u, 2655u, 2542u, 2434u, 2331u, 2232u, 2137u,
    2048u, 1961u, 1877u, 1797u, 1721u, 1648u, 1578u, 1511u, 1448u, 1386u, 1327u, 1271u, 1217u, 1165u, 1116u, 1068u,
    1024u, 980u, 938u, 898u, 860u, 824u, 789u, 755u, 724u, 693u, 663u, 635u, 608u, 582u, 558u, 534u,
    512u, 490u, 469u, 449u, 430u, 412u, 394u, 377u, 362u, 346u, 331u, 317u, 304u, 291u, 279u, 267u,
    256u, 245u, 234u, 224u, 215u, 206u, 197u, 188u, 181u, 173u, 165u, 158u, 152u, 145u, 139u, 133u,
    128u, 122u, 117u, 112u, 107u, 103u, 98u, 94u, 90u, 86u, 82u, 79u, 76u, 72u, 69u, 66u,
    64u, 61u, 58u, 56u, 53u, 51u, 49u, 47u, 45u, 43u, 41u, 39u, 38u, 36u, 34u, 33u,
    32u, 30u, 29u, 28u, 26u, 25u, 24u, 23u, 22u, 21u, 20u, 19u, 19u, 18u, 17u, 16u,
    16u, 15u, 14u, 14u, 13u, 12u, 12u, 11u, 11u, 10u, 10u, 9u, 9u, 9u, 8u, 8u,
    8u, 7u, 7u, 7u, 6u, 6u, 6u, 5u, 5u, 5u, 5u, 4u, 4u, 4u, 4u, 4u,
    4u, 3u, 3u, 3u, 3u, 3u, 3u, 2u, 2u, 2u, 2u, 2u, 2u, 2u, 2u, 2u,
    2u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u,
};

/* 10-bit EG attenuation to a Q16 gain: 64 steps per 6 dB (HLE scale), silence at the last step. */
#define EG_GAIN(a) ((a) >= 1023u ? 0u : \
    (65536u >> ((a) >> 6)) - ((65536u >> ((a) >> 6)) - (65536u >> (((a) >> 6) + 1u))) * ((a) & 63u) / 64u)
#define EG_GAIN4(a) EG_GAIN(a), EG_GAIN((a) + 1u), EG_GAIN((a) + 2u), EG_GAIN((a) + 3u)
#define EG_GAIN16(a) EG_GAIN4(a), EG_GAIN4((a) + 4u), EG_GAIN4((a) + 8u), EG_GAIN4((a) + 12u)
#define EG_GAIN64(a) EG_GAIN16(a), EG_GAIN16((a) + 16u), EG_GAIN16((a) + 32u), EG_GAIN16((a) + 48u)
#define EG_GAIN256(a) EG_GAIN64(a), EG_GAIN64((a) + 64u), EG_GAIN64((a) + 128u), EG_GAIN64((a) + 192u)
static const uint32_t eg_gain[1024] = { EG_GAIN256(0u), EG_GAIN256(256u), EG_GAIN256(512u), EG_GAIN256(768u) };

/* A 16-bit sample by a Q16 gain of at most one: 32 bits hold the product. */
static inline int gain_apply(int sample, uint32_t gain)
{
    return (sample * (int)gain) >> 16;
}

/* Transition times over the whole 96 dB, in ms, by effective rate: Sega's table for the AICA, whose envelope generator
   is the SCSP's ("AEG transition time").  Rates 0 and 1 never move; an attack at 62 or 63 is immediate. */
#define EG_RATES(X) \
    X(8100.0,118200.0) X(6900.0,101300.0) X(6000.0,88600.0) X(4800.0,70900.0) X(4000.0,59100.0) X(3400.0,50700.0) \
    X(3000.0,44300.0) X(2400.0,35500.0) X(2000.0,29600.0) X(1700.0,25300.0) X(1500.0,22200.0) X(1200.0,17700.0) \
    X(1000.0,14800.0) X(860.0,12700.0) X(760.0,11100.0) X(600.0,8900.0) X(500.0,7400.0) X(430.0,6300.0) \
    X(380.0,5500.0) X(300.0,4400.0) X(250.0,3700.0) X(220.0,3200.0) X(190.0,2800.0) X(150.0,2200.0) X(130.0,1800.0) \
    X(110.0,1600.0) X(95.0,1400.0) X(76.0,1100.0) X(63.0,920.0) X(55.0,790.0) X(47.0,690.0) X(38.0,550.0) \
    X(31.0,460.0) X(27.0,390.0) X(24.0,340.0) X(19.0,270.0) X(15.0,230.0) X(13.0,200.0) X(12.0,170.0) X(9.4,140.0) \
    X(7.9,110.0) X(6.8,98.0) X(6.0,85.0) X(4.7,68.0) X(3.8,57.0) X(3.4,49.0) X(3.0,43.0) X(2.4,34.0) X(2.0,28.0) \
    X(1.8,25.0) X(1.6,22.0) X(1.3,18.0) X(1.1,14.0) X(0.93,12.0) X(0.85,11.0) X(0.65,8.5) X(0.53,7.1) X(0.44,6.1) \
    X(0.40,5.4) X(0.35,4.3)
/* decay: attenuation units added per sample, Q16 */
#define EG_FALL(attack, decay) (uint32_t)(1023.0 * 65536.0 / ((decay) * 44.1)),
static const uint32_t eg_fall[64] = { 0, 0, EG_RATES(EG_FALL)
    (uint32_t)(1023.0 * 65536.0 / (3.6 * 44.1)), (uint32_t)(1023.0 * 65536.0 / (3.1 * 44.1)) };
/* attack: the part of the remaining attenuation removed per sample, Q32; ln(1023) time constants reach one unit */
#define EG_RISE(attack, decay) (uint32_t)(6.9305 * 4294967296.0 / ((attack) * 44.1)),
static const uint32_t eg_rise[64] = { 0, 0, EG_RATES(EG_RISE) 0xffffffffu, 0xffffffffu };
#define EG_MAX (0x3ffu << 16)

/* KRS and the octave scale the rate; KRS 15 turns the scaling off. */
static unsigned eg_rate_index(unsigned base, unsigned krs, int oct, unsigned fns)
{
    int r = (int)(base * 2u);
    if (!base) return 0;
    if (krs != 15u) r += clamp_i(oct + (int)krs, 0, 15) * 2 + (int)((fns >> 9) & 1u);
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
    st->active = 1;
    st->key_down = 1;
    st->eg_state = SCSP_EG_ATTACK;
    st->reverse = 0;
    st->eg_frac = 0;
    st->eg_atten = 0x3ffu;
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
    /* released under EGHOLD: from the level it was held at */
    if (st->eg_state == SCSP_EG_ATTACK && s->state.scsp[n * 0x20u + 9u] & 0x20u) st->eg_atten = st->eg_frac = 0;
    if (st->eg_state != SCSP_EG_STOP)
        st->eg_state = SCSP_EG_RELEASE;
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

/* The registers of a slot decoded, kept until they change: a pure function of their bytes, so no part of the machine
   state. */
typedef struct {
    uint8_t bytes[20], valid;
    uint8_t sbctl, ssctl, lpctl, pcm8, eghold, lpslnk, sdir, mdl, mdxsl, mdysl, lfore, plfows, plfos, alfows, alfos;
    unsigned sa, lsa, lea;
    uint32_t flip, tl_gain;                         /* flip: SBCTL over two big-endian samples */
    uint32_t lfo_inc, inc, dl;                      /* dl: the level that ends decay 1, Q16 */
    uint32_t attack, decay1, decay2, release;       /* eg_rise[] / eg_fall[] */
} SlotRegs;

static void slot_decode(SlotRegs *r, const uint8_t *sl)
{
    memcpy(r->bytes, sl, sizeof r->bytes);
    r->valid = 1;
    const uint32_t w0 = (uint32_t)sl[0] << 8 | sl[1], w8 = (uint32_t)sl[8] << 8 | sl[9], w10 = (uint32_t)sl[10] << 8 | sl[11];
    const uint32_t w14 = (uint32_t)sl[14] << 8 | sl[15], w12 = (uint32_t)sl[0x12] << 8 | sl[0x13];
    const unsigned krs = (w10 >> 10) & 0xfu, fns = ((unsigned)(sl[0x10] & 3u) << 8) | sl[0x11];
    int oct = (int)((sl[0x10] >> 3) & 0xfu);
    if (oct >= 8) oct -= 16;
    r->sbctl = (w0 >> 9) & 3u; r->ssctl = (w0 >> 7) & 3u; r->lpctl = (w0 >> 5) & 3u; r->pcm8 = (w0 >> 4) & 1u;
    r->flip = r->pcm8 ? (r->sbctl & 1u ? 0x7f7fu : 0u) ^ (r->sbctl & 2u ? 0x8080u : 0u)
                      : (r->sbctl & 1u ? 0x7fff7fffu : 0u) ^ (r->sbctl & 2u ? 0x80008000u : 0u);
    r->sa = ((w0 & 0xfu) << 16) | ((uint32_t)sl[2] << 8) | sl[3];
    r->lsa = ((unsigned)sl[4] << 8) | sl[5];
    r->lea = ((unsigned)sl[6] << 8) | sl[7];
    r->eghold = (w8 >> 5) & 1u;
    r->attack = eg_rise[eg_rate_index(w8 & 0x1fu, krs, oct, fns)];
    r->decay1 = eg_fall[eg_rate_index((w8 >> 6) & 0x1fu, krs, oct, fns)];
    r->decay2 = eg_fall[eg_rate_index((w8 >> 11) & 0x1fu, krs, oct, fns)];
    r->release = eg_fall[eg_rate_index(w10 & 0x1fu, krs, oct, fns)];
    r->dl = (uint32_t)(((w10 >> 5) & 0x1fu) << 5) << 16;
    r->lpslnk = (w10 >> 14) & 1u;
    r->sdir = sl[12] & 1u; r->tl_gain = tl_gain[sl[13]];
    r->mdl = (w14 >> 12) & 0xfu; r->mdxsl = (w14 >> 6) & 0x3fu; r->mdysl = w14 & 0x3fu;
    r->lfore = (w12 >> 15) & 1u; r->lfo_inc = lfo_phase_inc((w12 >> 10) & 0x1fu);
    r->plfows = (w12 >> 8) & 3u; r->plfos = (w12 >> 5) & 7u; r->alfows = (w12 >> 3) & 3u; r->alfos = w12 & 7u;
    r->inc = oct >= 0 ? (1024u + fns) << oct : (1024u + fns) >> -oct;
}

/* Two samples at a read phase, linearly interpolated. */
static inline __attribute__((always_inline)) int source_pcm(Saturn *s, const SlotRegs *r, int64_t read_phase)
{
    if (read_phase < 0) read_phase = 0;
    const int64_t idx = read_phase >> 10;
    const unsigned frac = (unsigned)(read_phase & 0x3ff);
    int a, b;
    /* both samples before the end or the loop: no bound applies */
    if (!r->lea || idx + 1 < (int64_t)r->lea) {
        const uint8_t *const ram = s->state.sound;
        const uint32_t at = r->sa + (uint32_t)idx * (r->pcm8 ? 1u : 2u);
        if (r->pcm8) {
            const uint32_t w = ((uint32_t)ram[at & 0x7ffffu] << 8 | ram[(at + 1u) & 0x7ffffu]) ^ r->flip;
            a = (int16_t)(w & 0xff00u);
            b = (int16_t)(w << 8);
        } else {
            const uint8_t *const p = ram + (at & 0x7ffffu);
            const uint32_t w = ((at & 0x7ffffu) <= 0x7fffcu
                ? (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]
                : (uint32_t)p[0] << 24 | (uint32_t)ram[(at + 1u) & 0x7ffffu] << 16 |
                  (uint32_t)ram[(at + 2u) & 0x7ffffu] << 8 | ram[(at + 3u) & 0x7ffffu]) ^ r->flip;
            a = (int16_t)(w >> 16);
            b = (int16_t)w;
        }
    } else {
        a = pcm_at(s, r->sa, r->lsa, r->lea, r->lpctl, r->pcm8, r->sbctl, idx);
        b = pcm_at(s, r->sa, r->lsa, r->lea, r->lpctl, r->pcm8, r->sbctl, idx + 1);
    }
    return (a * (int)(1024u - frac) + b * (int)frac) >> 10;
}

/* What the voices play in a block.  last/prev[n][k] are the two outputs of voice n that a modulated voice reads at sample k;
   sample k itself lands in last[n][k + 1]. */
typedef struct { int16_t last[32][SATURN_SOUND_BLOCK + 1], prev[32][SATURN_SOUND_BLOCK + 1]; } SlotBlock;

/* The voices a voice listens to (MDL 5 and up), itself left out. */
static uint32_t slot_sources(const SlotRegs *r, unsigned n)
{
    if (r->mdl < 5u || r->ssctl) return 0;
    return (1u << ((n + r->mdxsl) & 31u) | 1u << ((n + r->mdysl) & 31u)) & ~(1u << n);
}

static inline const int16_t *sous_row(const SlotBlock *b, unsigned code, unsigned n)
{
    const unsigned target = (n + code) & 31u;
    return code >= 0x1cu && code <= 0x3bu ? b->last[target] : b->prev[target];
}

/* Samples from..to-1 of one voice.  `fm` and `lfo` are constants at each call: the plain voice carries neither. */
static inline __attribute__((always_inline)) void slot_run(Saturn *s, unsigned n, const SlotRegs *r, SlotBlock *b, unsigned from, unsigned to,
                                                          const int fm, const int lfo)
{
    SaturnScspSlot *const st = &s->state.scsp_snd.slot[n];
    int16_t *const out = b->last[n], *const before = b->prev[n];
    const int16_t *const xd = sous_row(b, r->mdxsl, n), *const yd = sous_row(b, r->mdysl, n);
    const int shift = fm ? 32 << (r->mdl - 5u) : 0;
    const unsigned lpctl = r->lpctl, lsa = r->lsa, lea = r->lea, sdir = r->sdir;
    uint32_t eg_total = ((uint32_t)st->eg_atten << 16) | st->eg_frac, pos = s->state.snd.slot_pos[n], lfo_phase = st->lfo_phase;
    uint16_t lfo_noise = st->lfo_noise;
    unsigned eg_state = st->eg_state;
    int16_t last = st->hist_last;
    int over = 0;
    unsigned k = from;

    for (; k < to; k++) {
        /* Slot LFO: optional LFORE reset, phase accumulator and waveforms, read only by a voice that uses them. */
        lfo_phase = r->lfore ? 0 : lfo_phase + r->lfo_inc;
        lfo_noise = (uint16_t)((lfo_noise >> 1) ^ (-(lfo_noise & 1u) & 0xb400u));
        if (!lfo_noise) lfo_noise = (uint16_t)(0x5a5au ^ (n * 0x9e37u));
        if (lfo && r->alfos) st->lfo_am = lfo_am_wave(r->alfows, lfo_phase, lfo_noise);
        if (lfo && r->plfos) st->lfo_pm = lfo_pm_wave(r->plfows, lfo_phase, lfo_noise);

        /* Envelope generator update: attack -> decay1 -> decay2 -> release. */
        if (eg_state == SCSP_EG_DECAY2) {
            eg_total += r->decay2;
            if (eg_total > EG_MAX) eg_total = EG_MAX;
        } else if (eg_state == SCSP_EG_RELEASE) {
            eg_total += r->release;
            if (eg_total >= EG_MAX) { eg_total = EG_MAX; over = 1; break; }
        } else if (eg_state == SCSP_EG_ATTACK) {
            if (r->attack == 0xffffffffu) eg_total = 0;
            else if (r->attack) eg_total -= (uint32_t)(((uint64_t)eg_total * r->attack) >> 32);
            if (eg_total < 65536u) eg_total = 0;
            /* LPSLNK: decay 1 waits for the loop start, and only for it */
            if (r->lpslnk ? (pos >> 10) >= lsa : !eg_total) eg_state = SCSP_EG_DECAY1;
        } else if (eg_state == SCSP_EG_DECAY1) {
            const int late = eg_total > r->dl;   /* a linked loop start came late: the level is past DL and only fades */
            eg_total += r->decay1;
            if (late) { if (eg_total > EG_MAX) eg_total = EG_MAX; }
            else if (eg_total >= r->dl) { eg_total = r->dl; eg_state = SCSP_EG_DECAY2; }
        }

        /* a voice whose envelope has faded out: whatever it reads is multiplied by zero (LFO only attenuates more) */
        const int held = r->eghold && eg_state == SCSP_EG_ATTACK;
        int value = 0;                                    /* SSCTL 2 = internal zero, 3 reserved */
        if (r->ssctl == 0u && (sdir || held || (eg_total >> 16) < 1023u)) {
            /* ZD*shift/32768 samples, converted to the 1/1024 phase units
               with the fractional part kept for linear interpolation. */
            value = source_pcm(s, r, fm ? (int64_t)pos + (((int64_t)((xd[k] + yd[k]) / 2) * shift) >> 5) : (int64_t)pos);
        } else if (r->ssctl == 1u) {
            uint16_t l = st->noise;
            l = (uint16_t)((l >> 1) ^ ((l & 1u) ? 0xb400u : 0u));
            if (!l) l = (uint16_t)(0xace1u ^ n);
            st->noise = l;
            value = (int)(int16_t)l;
        }
        if (!sdir) {
            value = gain_apply(value, r->tl_gain);
            unsigned atten = held ? 0u : eg_total >> 16;   /* EGHOLD: the attack lasts as long, at full level */
            if (lfo && r->alfos) {
                atten += ((unsigned)st->lfo_am * alfo_steps[r->alfos]) >> 8;
                if (atten > 0x3ffu) atten = 0x3ffu;
            }
            value = gain_apply(value, eg_gain[atten]);
        }
        before[k + 1u] = last;
        out[k + 1u] = last = (int16_t)value;

        /* Phase generator advance and loop control. */
        uint32_t inc = r->inc;
        if (lfo && r->plfos) {
            const int64_t delta = ((int64_t)inc * (int64_t)st->lfo_pm * plfo_q16[r->plfos]) >> 23;
            const int64_t mod = (int64_t)inc + delta;
            inc = mod > 0 ? (uint32_t)mod : 1u;
        }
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
                    /* The sound is over: its key is spent.  Left set, the KYONEX of any other slot would play it again
                       (NiGHTS: 544 such replays in 9000 frames), while a driver that wants it again writes it again.
                       Inferred from that, the manual does not say it. */
                    s->state.scsp[n * 0x20u] &= (uint8_t)~0x08u;
                    pos -= inc;   /* the monitor keeps the last address played */
                    over = 1;
                    break;
                }
                if (lpctl >= 2u) {
                    st->reverse = 1;
                    const uint32_t past = pos - (lea << 10);
                    pos = (lea << 10) > past ? (lea << 10) - past : lsa << 10;
                    if (pos < (lsa << 10)) pos = lsa << 10;
                } else {
                    const uint32_t span = (lea > lsa ? lea - lsa : 1u) << 10;
                    pos = (lsa << 10) + ((pos - (lea << 10)) % span);
                }
            }
        }
    }
    st->eg_atten = (uint16_t)(eg_total >> 16);
    st->eg_frac = (uint16_t)eg_total;
    st->eg_state = (uint8_t)eg_state;
    st->lfo_phase = lfo_phase;
    st->lfo_noise = lfo_noise;
    s->state.snd.slot_pos[n] = pos;
    if (over) {
        slot_stop(s, n);
        for (; k < to; k++) out[k + 1u] = before[k + 1u] = 0;
        return;
    }
    st->sample = st->hist_last = last;
    st->hist_prev = before[to];
}

/* The noise of the LFO eight samples later, by the byte that leaves the register. */
#define NOISE8(i) (uint16_t)(((i) >> 0 & 1) * 0x0168u ^ ((i) >> 1 & 1) * 0x02d0u ^ ((i) >> 2 & 1) * 0x05a0u ^ ((i) >> 3 & 1) * 0x0b40u ^ ((i) >> 4 & 1) * 0x1680u ^ ((i) >> 5 & 1) * 0x2d00u ^ ((i) >> 6 & 1) * 0x5a00u ^ ((i) >> 7 & 1) * 0xb400u)
#define NOISE8_4(i) NOISE8(i), NOISE8((i) + 1), NOISE8((i) + 2), NOISE8((i) + 3)
#define NOISE8_16(i) NOISE8_4(i), NOISE8_4((i) + 4), NOISE8_4((i) + 8), NOISE8_4((i) + 12)
#define NOISE8_64(i) NOISE8_16(i), NOISE8_16((i) + 16), NOISE8_16((i) + 32), NOISE8_16((i) + 48)
static const uint16_t noise8[256] = { NOISE8_64(0), NOISE8_64(64), NOISE8_64(128), NOISE8_64(192) };

/* The same for a block without event: no loop, no end, no change of envelope stage.  The envelope is then a straight line,
   and so is the position of a plain voice.  0 when the block holds one, with nothing changed but the block being written:
   slot_run does it. */
static inline __attribute__((always_inline)) int slot_steady(Saturn *s, unsigned n, const SlotRegs *r, SlotBlock *b, unsigned from,
                                                            unsigned to, const int fm, const int lfo)
{
    SaturnScspSlot *const st = &s->state.scsp_snd.slot[n];
    const unsigned count = to - from, wide = r->pcm8 ? 0 : 1u;
    const uint32_t eg = ((uint32_t)st->eg_atten << 16) | st->eg_frac;
    const int silent = eg == EG_MAX && st->eg_state == SCSP_EG_DECAY2;
    uint32_t fall;
    if (count < 2u || r->ssctl || r->sdir || !st->lfo_noise || (r->lpctl >= 2u && st->reverse)) return 0;
    if (st->eg_state == SCSP_EG_DECAY2) fall = silent ? 0 : r->decay2;
    else if (st->eg_state == SCSP_EG_RELEASE) fall = r->release;
    else if (st->eg_state == SCSP_EG_DECAY1) fall = r->decay1;
    else return 0;
    const uint64_t eg_end = eg + (uint64_t)fall * count;
    if (!silent && eg_end >= (st->eg_state == SCSP_EG_DECAY1 && eg <= r->dl ? r->dl : EG_MAX)) return 0;
    /* the first index whose pair of samples meets the end, the loop or the end of the sound RAM */
    uint32_t limit = (0x80000u - 2u - r->sa % 0x80000u) >> wide;
    if (limit) limit--;
    if (r->lea && r->lea - 1u < limit) limit = r->lea - 1u;
    uint64_t pos = s->state.snd.slot_pos[n];
    if (!fm && !lfo && (pos + (uint64_t)r->inc * count) >> 10 >= limit) return 0;

    int16_t *const out = b->last[n], *const before = b->prev[n];
    const int16_t *const xd = sous_row(b, r->mdxsl, n), *const yd = sous_row(b, r->mdysl, n);
    const int shift = fm ? 32 << (r->mdl - 5u) : 0, noisy = lfo && ((r->alfos && r->alfows == 3u) || (r->plfos && r->plfows == 3u));
    const uint8_t *const ram = s->state.sound + r->sa % 0x80000u;
    uint32_t level = eg, phase = st->lfo_phase;
    uint16_t noise = st->lfo_noise;
    uint8_t am = st->lfo_am;
    int8_t pm = st->lfo_pm;
    for (unsigned k = from; k < to; k++) {
        uint32_t at = (uint32_t)pos, inc = r->inc;
        if (lfo) {
            phase = r->lfore ? 0 : phase + r->lfo_inc;
            if (noisy) noise = (uint16_t)((noise >> 1) ^ (-(noise & 1u) & 0xb400u));
            if (r->alfos) am = lfo_am_wave(r->alfows, phase, noise);
            if (r->plfos) {
                pm = lfo_pm_wave(r->plfows, phase, noise);
                const int64_t mod = (int64_t)inc + (((int64_t)inc * (int64_t)pm * plfo_q16[r->plfos]) >> 23);
                inc = mod > 0 ? (uint32_t)mod : 1u;
            }
        }
        if (fm) {
            const int64_t moved = (int64_t)pos + (((int64_t)((xd[k] + yd[k]) / 2) * shift) >> 5);
            if (moved >> 10 >= (int64_t)limit) return 0;
            at = moved < 0 ? 0 : (uint32_t)moved;
        }
        if ((fm || lfo) && pos >> 10 >= limit) return 0;
        pos += inc;
        level += fall;
        int x = 0, y;
        if (!silent) {
            const uint8_t *const p = ram + ((at >> 10) << wide);
            if (wide) {
                const uint32_t w = ((uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]) ^ r->flip;
                x = (int16_t)(w >> 16);
                y = (int16_t)w;
            } else {
                const uint32_t w = ((uint32_t)p[0] << 8 | p[1]) ^ r->flip;
                x = (int16_t)(w & 0xff00u);
                y = (int16_t)(w << 8);
            }
            x += ((y - x) * (int)(at & 0x3ffu)) >> 10;
            unsigned atten = level >> 16;
            if (lfo && r->alfos) {
                atten += ((unsigned)am * alfo_steps[r->alfos]) >> 8;
                if (atten > 0x3ffu) atten = 0x3ffu;
            }
            x = gain_apply(gain_apply(x, r->tl_gain), eg_gain[atten]);
        }
        if (fm) before[k + 1u] = out[k];   /* a voice may listen to itself */
        out[k + 1u] = (int16_t)x;
    }
    if ((fm || lfo) && pos >> 10 >= limit) return 0;
    if (!fm) memcpy(before + from + 1u, out + from, count * sizeof *out);
    if (!noisy) {
        unsigned k = count;
        for (; k >= 8u; k -= 8u) noise = (uint16_t)(noise >> 8 ^ noise8[noise & 255u]);
        for (; k; k--) noise = (uint16_t)((noise >> 1) ^ (-(noise & 1u) & 0xb400u));
    }
    st->lfo_noise = noise;
    st->lfo_phase = r->lfore ? 0 : st->lfo_phase + r->lfo_inc * count;
    st->lfo_am = am;
    st->lfo_pm = pm;
    st->eg_atten = (uint16_t)(eg_end >> 16);
    st->eg_frac = (uint16_t)eg_end;
    s->state.snd.slot_pos[n] = (uint32_t)pos;
    st->sample = st->hist_last = out[to];
    st->hist_prev = before[to];
    return 1;
}

static void slot_render(Saturn *s, unsigned n, const SlotRegs *r, SlotBlock *b, unsigned from, unsigned to)
{
    if (!s->state.scsp_snd.slot[n].active) {   /* stopped earlier in a block cut by sample */
        for (unsigned k = from; k < to; k++) b->last[n][k + 1u] = b->prev[n][k + 1u] = 0;
        return;
    }
    if (r->mdl >= 5u) {
        if (!(r->alfos | r->plfos ? slot_steady(s, n, r, b, from, to, 1, 1) : slot_steady(s, n, r, b, from, to, 1, 0)))
            slot_run(s, n, r, b, from, to, 1, 1);
    } else if (r->alfos | r->plfos) {
        if (!slot_steady(s, n, r, b, from, to, 0, 1)) slot_run(s, n, r, b, from, to, 0, 1);
    } else if (!slot_steady(s, n, r, b, from, to, 0, 0)) slot_run(s, n, r, b, from, to, 0, 0);
}

uint32_t saturn_scsp_sound_render(void *saturn, int16_t out[32][SATURN_SOUND_BLOCK], unsigned count)
{
    static _Thread_local SlotRegs decoded[32];
    static _Thread_local SlotBlock b;
    Saturn *s = saturn;
    uint32_t playing = 0, heard = 0;
    for (unsigned n = 0; n < 32u; n++) {
        SaturnScspSlot *const st = &s->state.scsp_snd.slot[n];
        const int requested = s->state.snd.slot_on >> n & 1u;
        b.last[n][0] = st->hist_last;
        b.prev[n][0] = st->hist_prev;
        if (requested && !st->active) slot_trigger_on(s, n);   /* the HLE synthesis writes slot_on directly */
        else if (!requested && st->active) slot_stop(s, n);
        if (st->active) {
            const uint8_t *const sl = s->state.scsp + n * 0x20u;
            if (!decoded[n].valid || memcmp(decoded[n].bytes, sl, sizeof decoded[n].bytes)) slot_decode(&decoded[n], sl);
            playing |= 1u << n;
            heard |= slot_sources(&decoded[n], n);
        } else
            st->sample = st->hist_last = st->hist_prev = 0;
    }
    for (uint32_t idle = heard & ~playing; idle; idle &= idle - 1u) {
        const unsigned n = (unsigned)__builtin_ctz(idle);
        memset(b.last[n] + 1, 0, count * sizeof b.last[n][0]);
        memset(b.prev[n] + 1, 0, count * sizeof b.prev[n][0]);
    }
    /* a voice goes after those it listens to; voices that listen to each other go sample by sample */
    for (uint32_t left = playing; left;) {
        uint32_t ready = 0;
        for (uint32_t m = left; m; m &= m - 1u) {
            const unsigned n = (unsigned)__builtin_ctz(m);
            if (slot_sources(&decoded[n], n) & left) continue;
            slot_render(s, n, &decoded[n], &b, 0, count);
            left &= ~(1u << n);
            ready = 1;
        }
        if (ready) continue;
        for (unsigned k = 0; k < count; k++)
            for (uint32_t m = left; m; m &= m - 1u) {
                const unsigned n = (unsigned)__builtin_ctz(m);
                slot_render(s, n, &decoded[n], &b, k, k + 1u);
            }
        left = 0;
    }
    for (uint32_t m = playing; m; m &= m - 1u) {
        const unsigned n = (unsigned)__builtin_ctz(m);
        memcpy(out[n], b.last[n] + 1, count * sizeof out[n][0]);
    }
    return playing;
}
