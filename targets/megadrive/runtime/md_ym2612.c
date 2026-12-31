/* YM2612 (OPN2), one sample per 144 clocks.  Phase, envelope, SSG-EG and
 * LFO follow the chip as the Nuked-OPN2 analysis and ymfm describe it;
 * tests/md_ym_compare.cpp plays a game's writes through this and ymfm and
 * checks that the two outputs agree.
 *
 * The sample loop works on values prepared by md_ym_write (envelope rates,
 * levels, detune, multiplier) and leaves silent operators alone: an
 * operator with no key and past the silence threshold keeps only its
 * envelope, up to the 0x3ff floor, until a key-on brings it back.  Both are
 * invisible to the output, which the ymfm comparison pins down. */
#include "md_ym2612.h"
#include <string.h>

enum { EG_ATTACK, EG_DECAY, EG_SUSTAIN, EG_RELEASE, EG_QUIET = 0x380, EG_FLOOR = 0x3ff };

/* -log2(sin((2i+1)*pi/1024))*256 over a half period, the second quarter
 * mirrored, rounded as lround does; fixed constants so no floating point joins
 * the firmware. */
static const uint16_t half_logsin[512] = {
2137,1731,1543,1419,1326,1252,1190,1137,1091,1050,1013,979,949,920,894,869,
846,825,804,785,767,749,732,717,701,687,672,659,646,633,621,609,
598,587,576,566,556,546,536,527,518,509,501,492,484,476,468,461,
453,446,439,432,425,418,411,405,399,392,386,380,375,369,363,358,
352,347,341,336,331,326,321,316,311,307,302,297,293,289,284,280,
276,271,267,263,259,255,251,248,244,240,236,233,229,226,222,219,
215,212,209,205,202,199,196,193,190,187,184,181,178,175,172,169,
167,164,161,159,156,153,151,148,146,143,141,138,136,134,131,129,
127,125,122,120,118,116,114,112,110,108,106,104,102,100,98,96,
94,92,91,89,87,85,83,82,80,78,77,75,74,72,70,69,
67,66,64,63,62,60,59,57,56,55,53,52,51,49,48,47,
46,45,43,42,41,40,39,38,37,36,35,34,33,32,31,30,
29,28,27,26,25,24,23,23,22,21,20,20,19,18,17,17,
16,15,15,14,13,13,12,12,11,10,10,9,9,8,8,7,
7,7,6,6,5,5,5,4,4,4,3,3,3,2,2,2,
2,1,1,1,1,1,1,1,0,0,0,0,0,0,0,0,
0,0,0,0,0,0,0,0,1,1,1,1,1,1,1,2,
2,2,2,3,3,3,4,4,4,5,5,5,6,6,7,7,
7,8,8,9,9,10,10,11,12,12,13,13,14,15,15,16,
17,17,18,19,20,20,21,22,23,23,24,25,26,27,28,29,
30,31,32,33,34,35,36,37,38,39,40,41,42,43,45,46,
47,48,49,51,52,53,55,56,57,59,60,62,63,64,66,67,
69,70,72,74,75,77,78,80,82,83,85,87,89,91,92,94,
96,98,100,102,104,106,108,110,112,114,116,118,120,122,125,127,
129,131,134,136,138,141,143,146,148,151,153,156,159,161,164,167,
169,172,175,178,181,184,187,190,193,196,199,202,205,209,212,215,
219,222,226,229,233,236,240,244,248,251,255,259,263,267,271,276,
280,284,289,293,297,302,307,311,316,321,326,331,336,341,347,352,
358,363,369,375,380,386,392,399,405,411,418,425,432,439,446,453,
461,468,476,484,492,501,509,518,527,536,546,556,566,576,587,598,
609,621,633,646,659,672,687,701,717,732,749,767,785,804,825,846,
869,894,920,949,979,1013,1050,1091,1137,1190,1252,1326,1419,1543,1731,2137,
};
/* ((2^((255-i)/256)-1)*1024 rounded, | 0x400) << 2: below 2^13, so a shift of
 * 13 or more gives 0 by itself. */
static const uint16_t power[256] = {
8168,8148,8124,8104,8080,8060,8040,8016,7996,7972,7952,7932,7908,7888,7864,7844,
7824,7804,7780,7760,7740,7720,7696,7676,7656,7636,7616,7592,7572,7552,7532,7512,
7492,7472,7452,7432,7412,7392,7372,7352,7332,7312,7292,7272,7252,7232,7212,7192,
7176,7156,7136,7116,7096,7076,7060,7040,7020,7000,6984,6964,6944,6928,6908,6888,
6868,6852,6832,6816,6796,6776,6760,6740,6724,6704,6688,6668,6652,6632,6616,6596,
6580,6560,6544,6524,6508,6492,6472,6456,6436,6420,6404,6384,6368,6352,6336,6316,
6300,6284,6264,6248,6232,6216,6200,6180,6164,6148,6132,6116,6100,6080,6064,6048,
6032,6016,6000,5984,5968,5952,5936,5920,5904,5888,5872,5856,5840,5824,5808,5792,
5776,5760,5744,5732,5716,5700,5684,5668,5652,5636,5624,5608,5592,5576,5564,5548,
5532,5516,5504,5488,5472,5456,5444,5428,5412,5400,5384,5368,5356,5340,5328,5312,
5296,5284,5268,5256,5240,5228,5212,5200,5184,5168,5156,5144,5128,5116,5100,5088,
5072,5060,5044,5032,5020,5004,4992,4976,4964,4952,4936,4924,4912,4896,4884,4872,
4856,4844,4832,4820,4804,4792,4780,4768,4752,4740,4728,4716,4704,4688,4676,4664,
4652,4640,4628,4616,4600,4588,4576,4564,4552,4540,4528,4516,4504,4492,4480,4468,
4456,4444,4432,4420,4408,4396,4384,4372,4360,4348,4336,4324,4312,4300,4288,4276,
4264,4256,4244,4232,4220,4208,4196,4184,4176,4164,4152,4140,4128,4120,4108,4096,
};

/* On hosted builds the shift of `power` is applied once for every level an
 * operator can reach (log sine + attenuation), so the sample loop does one
 * load.  Small targets keep the 256-entry table. */
#if __STDC_HOSTED__ && (defined(__x86_64__) || defined(__aarch64__))
#define YM_LEVELS (2137 + (0x3ff << 2) + 1)
static uint16_t expo[YM_LEVELS];
static __attribute__((constructor)) void ym_expo_init(void) {
    for (unsigned i = 0; i < YM_LEVELS; ++i) expo[i] = (uint16_t)(power[i & 255u] >> (i >> 8));
}
#define YM_EXP(level) ((int)expo[level])
#else
#define YM_EXP(level) ((int)(power[(level) & 255u] >> ((level) >> 8)))
#endif

/* Detune per key code, DT 1..3 (DT 0 is none; bit 2 negates). */
static const uint8_t detune[32][3] = {
    {0,1,2}, {0,1,2}, {0,1,2}, {0,1,2}, {1,2,2}, {1,2,3}, {1,2,3}, {1,2,3},
    {1,2,4}, {1,3,4}, {1,3,4}, {1,3,5}, {2,4,5}, {2,4,6}, {2,4,6}, {2,5,7},
    {2,5,8}, {3,6,8}, {3,6,9}, {3,7,10}, {4,8,11}, {4,8,12}, {4,9,13}, {5,10,14},
    {5,11,16}, {6,12,17}, {6,13,19}, {7,14,20}, {8,16,22}, {8,16,22}, {8,16,22}, {8,16,22},
};
/* Envelope increments: eight 4-bit steps per rate, step 0 in the low nibble. */
static const uint32_t eg_increment[64] = {
    0x00000000, 0x00000000, 0x10101010, 0x10101010, 0x10101010, 0x10101010, 0x11101110, 0x11101110,
    0x10101010, 0x10111010, 0x11101110, 0x11111110, 0x10101010, 0x10111010, 0x11101110, 0x11111110,
    0x10101010, 0x10111010, 0x11101110, 0x11111110, 0x10101010, 0x10111010, 0x11101110, 0x11111110,
    0x10101010, 0x10111010, 0x11101110, 0x11111110, 0x10101010, 0x10111010, 0x11101110, 0x11111110,
    0x10101010, 0x10111010, 0x11101110, 0x11111110, 0x10101010, 0x10111010, 0x11101110, 0x11111110,
    0x10101010, 0x10111010, 0x11101110, 0x11111110, 0x10101010, 0x10111010, 0x11101110, 0x11111110,
    0x11111111, 0x21112111, 0x21212121, 0x22212221, 0x22222222, 0x42224222, 0x42424242, 0x44424442,
    0x44444444, 0x84448444, 0x84848484, 0x88848884, 0x88888888, 0x88888888, 0x88888888, 0x88888888,
};
/* LFO PM: two right shifts of F-number bits 4..10 per PMS and |PM| step. */
static const uint8_t pm_shifts[8][8] = {
    {0x77,0x77,0x77,0x77,0x77,0x77,0x77,0x77}, {0x77,0x77,0x77,0x77,0x72,0x72,0x72,0x72},
    {0x77,0x77,0x77,0x72,0x72,0x72,0x17,0x17}, {0x77,0x77,0x72,0x72,0x17,0x17,0x12,0x12},
    {0x77,0x77,0x72,0x17,0x17,0x17,0x12,0x07}, {0x77,0x77,0x17,0x12,0x07,0x07,0x02,0x01},
    {0x77,0x77,0x17,0x12,0x07,0x07,0x02,0x01}, {0x77,0x77,0x17,0x12,0x07,0x07,0x02,0x01},
};
static const uint8_t lfo_period[8] = {109, 78, 72, 68, 63, 45, 9, 6};
static const uint8_t op_offset[4] = {0, 8, 4, 12};
/* Operator of each lane inside a 16-byte register block (S1, S3, S2, S4);
 * lane 3 is not a register. */
static const int8_t op_of_lane[16] = {0,0,0,-1, 2,2,2,-1, 1,1,1,-1, 3,3,3,-1};
/* Channel 3's special mode gives S1..S3 their own F-numbers (A9: S1, AA: S2,
 * A8: S3); S4 keeps the channel's. */
static const int8_t special_fnum_of_op[4] = {1, 2, 0, -1};

static unsigned reg_of(const MdYm2612 *y, unsigned base, unsigned ch, unsigned op) {
    return y->reg[ch / 3u][base + op_offset[op] + ch % 3u];
}

static void ym_prepare_op(MdYm2612 *y, unsigned ch, unsigned op);

void md_ym_reset(MdYm2612 *y) {
    memset(y, 0, sizeof *y);
    for (unsigned b = 0; b < 2; ++b)
        for (unsigned i = 0; i < 3; ++i) y->reg[b][0xb4 + i] = 0xc0;
    y->reg[0][0x2a] = 0x80;   /* the DAC starts centred */
    for (unsigned c = 0; c < 6; ++c)
        for (unsigned o = 0; o < 4; ++o) { y->op[c][o].att = 1023; y->op[c][o].state = EG_RELEASE; }
    for (unsigned c = 0; c < 6; ++c)
        for (unsigned o = 0; o < 4; ++o) ym_prepare_op(y, c, o);
}

/* Block and F-number of an operator: channel 3's S1..S3 have their own in
 * the special mode. */
static unsigned block_fnum(const MdYm2612 *y, unsigned ch, unsigned op) {
    if (ch == 2 && (y->reg[0][0x27] & 0xc0u) && special_fnum_of_op[op] >= 0)
        return (unsigned)y->special_block[special_fnum_of_op[op]] << 11 | y->special_fnum[special_fnum_of_op[op]];
    return (unsigned)y->block[ch] << 11 | y->fnum[ch];
}
static unsigned keycode(unsigned bf) {
    return (bf >> 10) << 1 | ((0xfe80u >> ((bf >> 7) & 15u)) & 1u);
}
static unsigned eg_rate(const MdYm2612 *y, unsigned ch, unsigned op, unsigned state) {
    unsigned r;
    switch (state) {
    case EG_ATTACK: r = (reg_of(y, 0x50, ch, op) & 31u) * 2u; break;
    case EG_DECAY: r = (reg_of(y, 0x60, ch, op) & 31u) * 2u; break;
    case EG_SUSTAIN: r = (reg_of(y, 0x70, ch, op) & 31u) * 2u; break;
    default: r = (reg_of(y, 0x80, ch, op) & 15u) * 4u + 2u; break;
    }
    if (!r) return 0;
    r += keycode(block_fnum(y, ch, op)) >> ((reg_of(y, 0x50, ch, op) >> 6) ^ 3u);
    return r > 63u ? 63u : r;
}
static unsigned sustain_level(const MdYm2612 *y, unsigned ch, unsigned op) {
    unsigned sl = reg_of(y, 0x80, ch, op) >> 4;
    return (sl | ((sl + 1u) & 0x10u)) << 5;
}

/* Everything the sample loop reads per operator, derived from the registers
 * and from the block/F-num they scale with.  Any write that reaches an
 * operator register or changes a block/F-num comes through here. */
static void ym_prepare_op(MdYm2612 *y, unsigned ch, unsigned op) {
    MdFmOperator *o = &y->op[ch][op];
    o->tl8 = (uint16_t)((reg_of(y, 0x40, ch, op) & 127u) << 3);
    o->am_on = (uint8_t)(reg_of(y, 0x60, ch, op) >> 7 & 1u);
    o->ssg = reg_of(y, 0x90, ch, op);
    o->sl = (uint16_t)sustain_level(y, ch, op);
    o->rate[EG_ATTACK] = (uint8_t)eg_rate(y, ch, op, EG_ATTACK);
    o->rate[EG_DECAY] = (uint8_t)eg_rate(y, ch, op, EG_DECAY);
    o->rate[EG_SUSTAIN] = (uint8_t)eg_rate(y, ch, op, EG_SUSTAIN);
    o->rate[EG_RELEASE] = (uint8_t)eg_rate(y, ch, op, EG_RELEASE);
    const unsigned dtmul = reg_of(y, 0x30, ch, op), dt = (dtmul >> 4) & 7u;
    o->dt_idx = (uint8_t)(dt & 3u);
    o->dt_neg = (uint8_t)(dt & 4u);
    o->mul2 = (uint16_t)((dtmul & 15u) ? (dtmul & 15u) * 2u : 1u);
    o->det_d = o->dt_idx ? detune[keycode(block_fnum(y, ch, op))][o->dt_idx - 1u] : 0;
}
static void ym_prepare_channel(MdYm2612 *y, unsigned ch) {
    for (unsigned op = 0; op < 4; ++op) ym_prepare_op(y, ch, op);
}

static void start_attack(MdFmOperator *o, int restart) {
    if (o->state == EG_ATTACK) return;
    o->state = EG_ATTACK;
    if (!restart) {
        o->ssg_invert = (o->ssg & 8u) && (o->ssg & 4u);
        o->phase = 0;
    }
    if (o->rate[EG_ATTACK] >= 62u) o->att = 0;
}

static void ym_key(MdYm2612 *y, unsigned ch, unsigned op, unsigned on) {
    MdFmOperator *o = &y->op[ch][op];
    if (on == o->key) return;
    o->key = (uint8_t)on;
    if (on) start_attack(o, 0);
    else if (o->state != EG_RELEASE) {
        o->state = EG_RELEASE;
        /* An inverted SSG-EG output becomes the level the release starts from. */
        if (o->ssg_invert) { o->att = (uint16_t)((0x200u - o->att) & 0x3ffu); o->ssg_invert = 0; }
    }
}
static __attribute__((noinline)) void ym_keys_changed(MdYm2612 *y, unsigned ch, unsigned bits) {
    for (unsigned op = 0; op < 4; ++op) ym_key(y, ch, op, (bits >> op) & 1u);
}
static inline __attribute__((always_inline)) void ym_keys(MdYm2612 *y, unsigned ch, unsigned csm) {
    const unsigned bits = (y->reg_key[ch] | (ch == 2u ? csm : 0u)) & 15u;
    const MdFmOperator *const o = y->op[ch];
    /* Keys change on a few samples only: compare the four at once. */
    if ((unsigned)(o[0].key | o[1].key << 1 | o[2].key << 2 | o[3].key << 3) != bits)
        ym_keys_changed(y, ch, bits);
}

/* The register effects of a write alone: the file, the fnum latches and
 * channel 2's prepare.  No timer-stream side effects — the 0x27 reload
 * edges and the status flag clears belong to the write's own sample, which
 * the chip's timer stream applies (md_chip.h); a flush that re-fires them
 * would rewrite counters the stream already stepped on. */
void md_ym_write_regs(MdYm2612 *y, unsigned bank, uint8_t reg, uint8_t v) {
    if (bank && reg < 0x30u) return;
    y->reg[bank][reg] = v;
    if (reg == 0x28u) {
        const unsigned ch = (v & 3u) + ((v & 4u) ? 3u : 0u);
        if ((v & 3u) != 3u) y->reg_key[ch] = v >> 4;   /* sampled at the next sample */
    } else if (reg >= 0xa0u && reg <= 0xa2u) {
        const unsigned ch = bank * 3u + (reg & 3u);
        y->fnum[ch] = (uint16_t)((y->fnum_latch & 7u) << 8 | v);
        y->block[ch] = (y->fnum_latch >> 3) & 7u;
        ym_prepare_channel(y, ch);
    } else if (reg >= 0xa4u && reg <= 0xa6u) y->fnum_latch = v & 0x3fu;
    else if (!bank && reg >= 0xa8u && reg <= 0xaau) {
        y->special_fnum[reg - 0xa8u] = (uint16_t)((y->special_latch & 7u) << 8 | v);
        y->special_block[reg - 0xa8u] = (y->special_latch >> 3) & 7u;
        ym_prepare_channel(y, 2);
    } else if (!bank && reg >= 0xacu && reg <= 0xaeu) y->special_latch = v & 0x3fu;
    else if (reg == 0x27u) ym_prepare_channel(y, 2);   /* special mode on or off */
    else if (reg >= 0x30u) {
        const int op = op_of_lane[reg & 15u];
        if (op >= 0) ym_prepare_op(y, bank * 3u + (reg & 3u), (unsigned)op);
    }
}

void md_ym_write(MdYm2612 *y, unsigned bank, uint8_t reg, uint8_t v) {
    if (bank && reg < 0x30u) return;
    if (reg == 0x27u) {
        const uint8_t old = y->reg[0][0x27];
        if ((v & 1u) && !(old & 1u)) y->timer_a = (uint16_t)(y->reg[0][0x24] << 2 | (y->reg[0][0x25] & 3u));
        if ((v & 2u) && !(old & 2u)) { y->timer_b = y->reg[0][0x26]; y->timer_b_sub = 0; }
        y->status &= (uint8_t)~((v >> 4) & 3u);
    }
    md_ym_write_regs(y, bank, reg, v);
}

/* SSG-EG, once the attenuation has crossed 0x200: repeat, alternate, hold. */
static inline __attribute__((always_inline)) void ssg_step(MdFmOperator *o) {
    const unsigned ssg = o->ssg;
    if (!(ssg & 8u)) { o->ssg_invert = 0; return; }
    if (!(o->att & 0x200u)) return;
    if (ssg & 1u) {
        o->ssg_invert = ((ssg >> 2) ^ (ssg >> 1)) & 1u;
        if (o->state != EG_ATTACK) o->att = o->ssg_invert ? 0x200 : 0x3ff;
    } else {
        o->ssg_invert ^= (ssg >> 1) & 1u;
        if (o->state == EG_DECAY || o->state == EG_SUSTAIN) start_attack(o, 1);
        if (!(ssg & 2u)) o->phase = 0;
    }
    if (o->state == EG_RELEASE) o->att = 0x3ff;
}

static inline __attribute__((always_inline)) void envelope_step(MdFmOperator *o, uint32_t counter) {
    if (o->state == EG_ATTACK && o->att == 0) o->state = EG_DECAY;
    if (o->state == EG_DECAY && o->att >= o->sl) o->state = EG_SUSTAIN;
    const unsigned rate = o->rate[o->state], shift = rate >> 2;
    counter <<= shift;
    if (counter & 0x7ffu) return;
    const unsigned inc = (eg_increment[rate] >> (4u * ((counter >> (shift <= 11u ? 11u : shift)) & 7u))) & 15u;
    if (o->state == EG_ATTACK) {
        if (rate < 62u) o->att = (uint16_t)(o->att + ((~(int)o->att * (int)inc) >> 4));
        return;
    }
    unsigned att = o->att;
    if (!(o->ssg & 8u)) att += inc;
    else if (att < 0x200u) att += 4u * inc;
    o->att = (uint16_t)(att >= 0x400u ? 0x3ffu : att);
}

/* LFO-adjusted, block-scaled phase step of one block/F-num, before detune:
 * every operator sharing the F-num shares this. */
static unsigned phase_base(const MdYm2612 *y, unsigned ch, unsigned bf, int lfo_pm) {
    unsigned fnum = (bf & 0x7ffu) << 1;
    const unsigned pms = y->reg[ch / 3u][0xb4 + ch % 3u] & 7u;
    if (pms && (y->reg[0][0x22] & 8u)) {
        const unsigned bits = (bf >> 4) & 0x7fu, shifts = pm_shifts[pms][(lfo_pm < 0 ? -lfo_pm : lfo_pm) & 7];
        int adjust = (int)((bits >> (shifts & 15u)) + (bits >> (shifts >> 4)));
        if (pms > 5u) adjust <<= pms - 5u;
        adjust >>= 2;
        fnum = (unsigned)((int)fnum + (lfo_pm < 0 ? -adjust : adjust)) & 0xfffu;
    }
    return (fnum << (bf >> 11)) >> 2;
}
static void phase_advance(MdFmOperator *o, unsigned base) {
    unsigned step = base;
    if (o->dt_idx) step = o->dt_neg ? step - o->det_d : step + o->det_d;
    o->phase += ((step & 0x1ffffu) * o->mul2) >> 1;
}

static inline __attribute__((always_inline)) int op_volume(const MdFmOperator *o, int mod, unsigned am) {
    if (o->att > EG_QUIET) return 0;
    unsigned level = o->ssg_invert ? (0x200u - o->att) & 0x3ffu : o->att;
    level += (am & (0u - o->am_on)) + o->tl8;
    if (level > 0x3ffu) level = 0x3ffu;
    const unsigned p = (o->phase >> 10) + (unsigned)mod;
    level = half_logsin[p & 511u] + (level << 2);
    const int out = YM_EXP(level), sign = -(int)(p >> 9 & 1u);
    return (out ^ sign) - sign;
}

/* Silent and unable to come back without a key-on (SSG-EG excluded, it
 * recycles the envelope on its own). */
static int op_silent(const MdFmOperator *o) {
    return !o->key && o->att > EG_QUIET && !(o->ssg & 8u);
}

/* Every operator silent with its envelope at the floor: nothing of the
 * channel moves until a key-on, and it outputs zero. */
static int channel_idle(const MdFmOperator *o) {
    unsigned busy = 0;
    for (unsigned op = 0; op < 4; ++op)
        busy |= o[op].key | (o[op].ssg & 8u) | (o[op].att ^ (unsigned)EG_FLOOR);
    return !busy;
}

static void ym_timers(MdYm2612 *y) {
    const uint8_t control = y->reg[0][0x27];
    if ((control & 1u) && ++y->timer_a >= 1024u) {
        y->timer_a = (uint16_t)(y->reg[0][0x24] << 2 | (y->reg[0][0x25] & 3u));
        if (control & 4u) y->status |= 1u;
        /* CSM: each overflow keys channel 3 on for one sample. */
        if ((control & 0xc0u) == 0x80u) y->csm_key = 15;
    }
    if ((control & 2u) && ++y->timer_b_sub >= 16u) {
        y->timer_b_sub = 0;
        if (++y->timer_b >= 256u) {
            y->timer_b = y->reg[0][0x26];
            if (control & 8u) y->status |= 2u;
        }
    }
}

/* The timers of n samples in one jump: the same counters, flags and CSM
 * overflows stepping them per sample would give, without the loop.  Both
 * counters sit below their overflow (the reloads keep them there), so the
 * first overflow, the period and a remainder give the final state. */
void md_ym_timers_jump(MdYm2612 *y, uint64_t n, uint64_t at, const uint8_t tim[4],
                       uint64_t *csm_first, uint64_t *csm_period) {
    *csm_first = 0;
    *csm_period = 0;
    if (!n) return;
    const uint8_t control = tim[3];
    if (control & 1u) {
        const uint64_t reload = (uint64_t)(tim[0] << 2 | (tim[1] & 3u));
        const uint64_t first = 1024u - y->timer_a;   /* samples to the first overflow */
        if (n < first) y->timer_a = (uint16_t)(y->timer_a + n);
        else {
            const uint64_t period = 1024u - reload, rem = (n - first) % period;
            y->timer_a = (uint16_t)(reload + rem);
            if (control & 4u) y->status |= 1u;
            /* CSM keys channel 3 on the sample after each overflow. */
            if ((control & 0xc0u) == 0x80u) { *csm_first = at + first; *csm_period = period; }
        }
    }
    if (control & 2u) {
        const uint64_t reload = tim[2];
        const uint64_t first = 4096u - (uint64_t)y->timer_b * 16u - y->timer_b_sub;
        if (n < first) {
            const uint64_t total = y->timer_b_sub + n;
            y->timer_b = (uint16_t)(y->timer_b + total / 16u);
            y->timer_b_sub = (uint8_t)(total % 16u);
        } else {
            const uint64_t period = (256u - reload) * 16u, rem = (n - first) % period;
            y->timer_b = (uint16_t)(reload + rem / 16u);
            y->timer_b_sub = (uint8_t)(rem % 16u);
            if (control & 8u) y->status |= 2u;
        }
    }
}

static int clip_mix(int v, int opnb)
{
    if (opnb) return v;
    return v > 256 ? 256 : v < -257 ? -257 : v;
}

/* The sample's synthesis, the keys and the timers already applied: the
 * envelope counter, the LFO and the six channels.  Inlined into each entry
 * point, where the mask and the mix are constants. */
static inline __attribute__((always_inline))
void ym_body(MdYm2612 *y, int *left, int *right, unsigned mask, int opnb, int mute) {
    /* The envelope runs on every third sample; its counter counts those. */
    if ((++y->env_counter & 3u) == 3u) ++y->env_counter;
    const int envelope = (y->env_counter & 3u) == 0u;
    const uint32_t env_count = y->env_counter >> 2;
    /* LFO: 7-bit AM triangle and 5-bit signed PM from one counter. */
    unsigned lfo_am = 0x3f;   /* disabled: position 0, whose AM is 0x3f */
    int lfo_pm = 0;
    if (y->reg[0][0x22] & 8u) {
        const unsigned sub = y->lfo_counter++ & 0xffu;
        if (sub >= lfo_period[y->reg[0][0x22] & 7u]) y->lfo_counter += 0x101u - sub;
        lfo_am = (y->lfo_counter >> 8) & 0x3fu;
        if (!((y->lfo_counter >> 14) & 1u)) lfo_am ^= 0x3fu;
        lfo_pm = (int)((y->lfo_counter >> 10) & 7u);
        if ((y->lfo_counter >> 13) & 1u) lfo_pm ^= 7;
        if ((y->lfo_counter >> 14) & 1u) lfo_pm = -lfo_pm;
    } else y->lfo_counter = 0;
    if (!mute) *left = *right = 0;
    for (unsigned ch = 0; ch < 6; ++ch) {
        if (!(mask & (1u << ch))) continue;
        MdFmOperator *s1 = &y->op[ch][0];
        s1->prev = s1->out;           /* S1's last two outputs feed it back */
        s1->out = s1->next;
        if (channel_idle(s1) && !(ch == 5 && (y->reg[0][0x2b] & 0x80u))) {
            s1->next = 0;
            if (!opnb && !mute) { *left += 4 * 32; *right += 4 * 32; }   /* the ladder effect */
            continue;
        }
        const unsigned bank = ch / 3u, lane = ch % 3u;
        const uint8_t b0 = y->reg[bank][0xb0 + lane], b4 = y->reg[bank][0xb4 + lane];
        /* One phase base per block/F-num: the channel's, plus channel 3's
         * special-mode S1..S3. */
        const int sp3 = ch == 2 && (y->reg[0][0x27] & 0xc0u);
        unsigned base = phase_base(y, ch, (unsigned)y->block[ch] << 11 | y->fnum[ch], lfo_pm);
        const unsigned am = (lfo_am << 1) >> ((1u << (((b4 >> 4) & 3u) ^ 3u)) - 1u);
        int dead = 1;
        for (unsigned op = 0; op < 4; ++op)
            if (!op_silent(&y->op[ch][op])) { dead = 0; break; }
        for (unsigned op = 0; op < 4; ++op) {
            MdFmOperator *o = &y->op[ch][op];
            if (op_silent(o)) {
                /* Only the envelope keeps running, up to its 0x3ff floor. */
                if (envelope && o->att < EG_FLOOR) envelope_step(o, env_count);
                continue;
            }
            ssg_step(o);
            if (envelope) envelope_step(o, env_count);
            unsigned b = base;
            if (sp3 && special_fnum_of_op[op] >= 0)
                b = phase_base(y, ch, (unsigned)y->special_block[special_fnum_of_op[op]] << 11
                                     | y->special_fnum[special_fnum_of_op[op]], lfo_pm);
            phase_advance(o, b);
        }
        int out;
        if (ch == 5 && (y->reg[0][0x2b] & 0x80u)) {
            /* The DAC replaces channel 6, which is not computed meanwhile:
             * S1's feedback keeps its last value. */
            out = ((int)y->reg[0][0x2a] - 128) * 2;
        } else if (dead) {
            s1->next = 0;   /* every op_volume below would return 0 */
            out = 0;
        } else {
            const unsigned fb = (b0 >> 3) & 7u;
            const int a = op_volume(s1, fb ? (s1->out + s1->prev) >> (10u - fb) : 0, am);
            s1->next = (int16_t)a;
            /* S1's feedback is the only state an operator output reaches:
             * with nobody listening the rest of the algorithm is skipped. */
            if (mute) continue;
            MdFmOperator *const s2 = &y->op[ch][1], *const s3 = &y->op[ch][2], *const s4 = &y->op[ch][3];
            int b, c, d;
            const unsigned shift = opnb ? 1 : 5;
            switch (b0 & 7u) {
            case 0: b = op_volume(s2, a >> 1, am); c = op_volume(s3, b >> 1, am);
                    out = clip_mix(op_volume(s4, c >> 1, am) >> shift, opnb); break;
            case 1: b = op_volume(s2, 0, am); c = op_volume(s3, (a + b) >> 1, am);
                    out = clip_mix(op_volume(s4, c >> 1, am) >> shift, opnb); break;
            case 2: b = op_volume(s2, 0, am); c = op_volume(s3, b >> 1, am);
                    out = clip_mix(op_volume(s4, (a + c) >> 1, am) >> shift, opnb); break;
            case 3: b = op_volume(s2, a >> 1, am); c = op_volume(s3, 0, am);
                    out = clip_mix(op_volume(s4, (b + c) >> 1, am) >> shift, opnb); break;
            case 4: b = op_volume(s2, a >> 1, am); c = op_volume(s3, 0, am);
                    out = clip_mix((op_volume(s4, c >> 1, am) >> shift) + (b >> shift), opnb); break;
            case 5: b = op_volume(s2, a >> 1, am); c = op_volume(s3, a >> 1, am);
                    d = op_volume(s4, a >> 1, am) >> shift;
                    out = clip_mix(clip_mix(d + (b >> shift), opnb) + (c >> shift), opnb); break;
            case 6: b = op_volume(s2, a >> 1, am); c = op_volume(s3, 0, am);
                    d = op_volume(s4, 0, am) >> shift;
                    out = clip_mix(clip_mix(d + (b >> shift), opnb) + (c >> shift), opnb); break;
            default: b = op_volume(s2, 0, am); c = op_volume(s3, 0, am);
                     d = op_volume(s4, 0, am) >> shift;
                     out = clip_mix(clip_mix(clip_mix(d + (a >> shift), opnb) +
                                    (b >> shift), opnb) + (c >> shift), opnb); break;
            }
        }
        if (mute) continue;
        /* 9-bit DAC of the discrete YM2612 and its discontinuity around
         * zero (the "ladder effect"): a muted side still outputs it. */
        if (opnb) {
            if (b4 & 0x80u) *left += out;
            if (b4 & 0x40u) *right += out;
        } else {
            const int ladder = out < 0 ? out - 3 : out + 4;
            *left += ((b4 & 0x80u) ? ladder : 4) * 32;
            *right += ((b4 & 0x40u) ? ladder : 4) * 32;
        }
    }
}

void md_ym_sample(MdYm2612 *y, int *left, int *right)
{
    /* Key state is sampled once per sample: an off and on between two
     * samples changes nothing.  The CSM key the timers set on the previous
     * sample applies here, then the timers step for the next one. */
    for (unsigned ch = 0; ch < 6; ++ch) ym_keys(y, ch, y->csm_key);
    y->csm_key = 0;
    ym_timers(y);
    ym_body(y, left, right, 0x3f, 0, 0);
}

void md_ym_sample_opnb(MdYm2612 *y, int *left, int *right)
{
    for (unsigned ch = 0; ch < 6; ++ch) ym_keys(y, ch, 0);
    ym_body(y, left, right, 0x36, 1, 0);
}

void md_ym_clock_opnb(MdYm2612 *y)
{
    for (unsigned ch = 0; ch < 6; ++ch) ym_keys(y, ch, 0);
    ym_body(y, NULL, NULL, 0x36, 1, 1);
}


/* ---- The block renderer --------------------------------------------------
 * The same samples, n of them between two register events, restructured:
 * channel by channel over the whole block, the registers in locals, one
 * loop per algorithm.  Each channel replays the per-sample order the
 * reference keeps — key sampling, envelope counter, the S1 feedback
 * shuffle, SSG-EG, envelope, phase — and the channels add up in the same
 * order, so the output is md_ym_sample's to the byte.  The channels share
 * no mutable state (the LFO and the envelope counter are replayed from
 * their own counters), which is what lets the nesting flip. */

/* One operator's per-sample state: a silent operator keeps only its
 * envelope running to the floor, the others take SSG-EG, envelope and
 * phase — the channel's F-num, or their own special-mode one.  The block's
 * F-num and the LFO-PM table are fixed between two register events, and
 * phase_base is pure in (F-num, PM), so the block memoizes it per PM value
 * (the per-sample reference stays the plain calls). */
static inline unsigned ym_memo_base(unsigned *memo, uint8_t *has, MdYm2612 *y,
                                    unsigned ch, unsigned bf, int lfo_pm) {
    const unsigned k = (unsigned)(lfo_pm + 7);
    if (!has[k]) {
        has[k] = 1;
        memo[k] = phase_base(y, ch, bf, lfo_pm);
    }
    return memo[k];
}
static inline __attribute__((always_inline))
void ym_op_step(MdYm2612 *y, unsigned ch, unsigned op, int envelope, uint32_t env_count,
                int lfo_pm, int sp3, unsigned bf,
                unsigned *memo, uint8_t *has, unsigned (*smemo)[15], uint8_t (*shas)[15]) {
    MdFmOperator *const o = &y->op[ch][op];
    if (op_silent(o)) {
        if (envelope && o->att < EG_FLOOR) envelope_step(o, env_count);
        return;
    }
    ssg_step(o);
    if (envelope) envelope_step(o, env_count);
    unsigned b;
    if (sp3 && special_fnum_of_op[op] >= 0)
        b = ym_memo_base(smemo[op], shas[op], y, ch,
                         (unsigned)y->special_block[special_fnum_of_op[op]] << 11
                             | y->special_fnum[special_fnum_of_op[op]], lfo_pm);
    else
        b = ym_memo_base(memo, has, y, ch, bf, lfo_pm);
    phase_advance(o, b);
}

/* alg 0..7: the algorithm; dac: the DAC replaces the output (the operator
 * states still run, the feedback register keeps rotating).  One loop per
 * algorithm — the caller dispatches on the block's registers, so `alg`
 * folds to a constant. */
static inline __attribute__((always_inline))
void ym_channel_run(MdYm2612 *y, unsigned ch, unsigned n, int *out,
                    const unsigned *am_tab, const int *pm_tab, const uint8_t *csm,
                    uint32_t ec0, int opnb, int mute, int dac, int alg) {
    MdFmOperator *const s1 = &y->op[ch][0];
    const unsigned bank = ch / 3u, lane = ch % 3u;
    const uint8_t b0 = y->reg[bank][0xb0 + lane], b4 = y->reg[bank][0xb4 + lane];
    const int sp3 = ch == 2 && (y->reg[0][0x27] & 0xc0u);
    const unsigned bf = (unsigned)y->block[ch] << 11 | y->fnum[ch];
    const unsigned fb = (b0 >> 3) & 7u, am_shift = (1u << (((b4 >> 4) & 3u) ^ 3u)) - 1u;
    const unsigned shift = opnb ? 1u : 5u;
    /* The DAC's output is one value for the block; the ladder around it too. */
    const int dac_out = ((int)y->reg[0][0x2a] - 128) * 2;
    /* phase_base memoized per LFO-PM value (see ym_op_step): the block's
     * F-num is fixed, the PM takes at most fifteen values, the special-mode
     * operators carry one memo each. */
    unsigned memo[15], smemo[4][15];
    uint8_t has[15] = {0}, shas[4][15] = {{0}};
    uint32_t ec = ec0;
    for (unsigned i = 0; i < n; ++i) {
        ym_keys(y, ch, csm ? csm[i] : 0u);
        ++ec;
        if ((ec & 3u) == 3u) ++ec;
        const int envelope = (ec & 3u) == 0u;
        const uint32_t env_count = ec >> 2;
        s1->prev = s1->out; s1->out = s1->next;
        int outv;
        if (dac) {
            for (unsigned op = 0; op < 4; ++op)
                ym_op_step(y, ch, op, envelope, env_count, pm_tab[i], sp3, bf, memo, has, smemo, shas);
            outv = dac_out;
        } else {
            const unsigned am = (am_tab[i] << 1) >> am_shift;
            int dead = 1;
            for (unsigned op = 0; op < 4; ++op)
                if (!op_silent(&y->op[ch][op])) { dead = 0; break; }
            for (unsigned op = 0; op < 4; ++op)
                ym_op_step(y, ch, op, envelope, env_count, pm_tab[i], sp3, bf, memo, has, smemo, shas);
            if (dead) {
                s1->next = 0;   /* every op_volume below would return 0 */
                outv = 0;
            } else {
                MdFmOperator *const s2 = &y->op[ch][1], *const s3 = &y->op[ch][2], *const s4 = &y->op[ch][3];
                const int a = op_volume(s1, fb ? (s1->out + s1->prev) >> (10u - fb) : 0, am);
                s1->next = (int16_t)a;
                int b, c, d;
                switch (alg) {
                case 0: b = op_volume(s2, a >> 1, am); c = op_volume(s3, b >> 1, am);
                        outv = clip_mix(op_volume(s4, c >> 1, am) >> shift, opnb); break;
                case 1: b = op_volume(s2, 0, am); c = op_volume(s3, (a + b) >> 1, am);
                        outv = clip_mix(op_volume(s4, c >> 1, am) >> shift, opnb); break;
                case 2: b = op_volume(s2, 0, am); c = op_volume(s3, b >> 1, am);
                        outv = clip_mix(op_volume(s4, (a + c) >> 1, am) >> shift, opnb); break;
                case 3: b = op_volume(s2, a >> 1, am); c = op_volume(s3, 0, am);
                        outv = clip_mix(op_volume(s4, (b + c) >> 1, am) >> shift, opnb); break;
                case 4: b = op_volume(s2, a >> 1, am); c = op_volume(s3, 0, am);
                        outv = clip_mix((op_volume(s4, c >> 1, am) >> shift) + (b >> shift), opnb); break;
                case 5: b = op_volume(s2, a >> 1, am); c = op_volume(s3, a >> 1, am);
                        d = op_volume(s4, a >> 1, am) >> shift;
                        outv = clip_mix(clip_mix(d + (b >> shift), opnb) + (c >> shift), opnb); break;
                case 6: b = op_volume(s2, a >> 1, am); c = op_volume(s3, 0, am);
                        d = op_volume(s4, 0, am) >> shift;
                        outv = clip_mix(clip_mix(d + (b >> shift), opnb) + (c >> shift), opnb); break;
                default: b = op_volume(s2, 0, am); c = op_volume(s3, 0, am);
                         d = op_volume(s4, 0, am) >> shift;
                         outv = clip_mix(clip_mix(clip_mix(d + (a >> shift), opnb) +
                                        (b >> shift), opnb) + (c >> shift), opnb); break;
                }
            }
        }
        if (mute) continue;
        /* 9-bit DAC of the discrete YM2612 and its discontinuity around
         * zero (the "ladder effect"): a muted side still outputs it. */
        if (opnb) {
            if (b4 & 0x80u) out[2 * i] += outv;
            if (b4 & 0x40u) out[2 * i + 1] += outv;
        } else {
            const int ladder = outv < 0 ? outv - 3 : outv + 4;
            out[2 * i] += ((b4 & 0x80u) ? ladder : 4) * 32;
            out[2 * i + 1] += ((b4 & 0x40u) ? ladder : 4) * 32;
        }
    }
}

void md_ym_block(MdYm2612 *y, unsigned n, int *out, unsigned mask, int opnb,
                 int mute, const uint8_t *csm) {
    if (!mute)
        for (unsigned i = 0; i < n; ++i) { out[2 * i] = 0; out[2 * i + 1] = 0; }
    unsigned done = 0;
    while (done < n) {
        const unsigned m = n - done > 256u ? 256u : n - done;
        int *const col = out + 2 * done;
        const uint8_t *const cs = csm ? csm + done : NULL;
        /* The LFO, once for the segment: both tables, then the counter. */
        unsigned am_tab[256];
        int pm_tab[256];
        {
            unsigned c = y->lfo_counter;
            const uint8_t lfo = y->reg[0][0x22];
            for (unsigned i = 0; i < m; ++i) {
                unsigned lfo_am = 0x3f;   /* disabled: position 0, whose AM is 0x3f */
                int lfo_pm = 0;
                if (lfo & 8u) {
                    const unsigned sub = c++ & 0xffu;
                    if (sub >= lfo_period[lfo & 7u]) c += 0x101u - sub;
                    lfo_am = (c >> 8) & 0x3fu;
                    if (!((c >> 14) & 1u)) lfo_am ^= 0x3fu;
                    lfo_pm = (int)((c >> 10) & 7u);
                    if ((c >> 13) & 1u) lfo_pm ^= 7;
                    if ((c >> 14) & 1u) lfo_pm = -lfo_pm;
                } else c = 0;
                am_tab[i] = lfo_am;
                pm_tab[i] = lfo_pm;
            }
            y->lfo_counter = c;
        }
        /* The envelope counter steps once per sample; every channel's loop
         * replays the same sequence from the block's value. */
        const uint32_t ec0 = y->env_counter;
        for (unsigned ch = 0; ch < 6; ++ch) {
            if (!(mask & (1u << ch))) continue;
            MdFmOperator *const s1 = &y->op[ch][0];
            const unsigned bank = ch / 3u, lane = ch % 3u;
            const int dac = ch == 5 && (y->reg[0][0x2b] & 0x80u);
            /* Idle and keyless for the whole block (no key can rise inside
             * it): only the feedback shuffle runs, the ladder constant. */
            int idle = channel_idle(s1) && !y->reg_key[ch] && !dac;
            for (unsigned i = 0; i < m && idle; ++i)
                if (ch == 2 && cs && cs[i]) idle = 0;
            if (idle) {
                for (unsigned i = 0; i < m; ++i) {
                    s1->prev = s1->out; s1->out = s1->next; s1->next = 0;
                    if (!opnb && !mute) { col[2 * i] += 4 * 32; col[2 * i + 1] += 4 * 32; }
                }
                continue;
            }
            const unsigned alg = y->reg[bank][0xb0 + lane] & 7u;
            if (dac) ym_channel_run(y, ch, m, col, am_tab, pm_tab, cs, ec0, opnb, mute, 1, 0);
            else switch (alg) {
            case 0: ym_channel_run(y, ch, m, col, am_tab, pm_tab, cs, ec0, opnb, mute, 0, 0); break;
            case 1: ym_channel_run(y, ch, m, col, am_tab, pm_tab, cs, ec0, opnb, mute, 0, 1); break;
            case 2: ym_channel_run(y, ch, m, col, am_tab, pm_tab, cs, ec0, opnb, mute, 0, 2); break;
            case 3: ym_channel_run(y, ch, m, col, am_tab, pm_tab, cs, ec0, opnb, mute, 0, 3); break;
            case 4: ym_channel_run(y, ch, m, col, am_tab, pm_tab, cs, ec0, opnb, mute, 0, 4); break;
            case 5: ym_channel_run(y, ch, m, col, am_tab, pm_tab, cs, ec0, opnb, mute, 0, 5); break;
            case 6: ym_channel_run(y, ch, m, col, am_tab, pm_tab, cs, ec0, opnb, mute, 0, 6); break;
            default: ym_channel_run(y, ch, m, col, am_tab, pm_tab, cs, ec0, opnb, mute, 0, 7); break;
            }
        }
        {   /* the envelope counter's own advance over the segment */
            uint32_t c = ec0;
            for (unsigned i = 0; i < m; ++i) { ++c; if ((c & 3u) == 3u) ++c; }
            y->env_counter = c;
        }
        done += m;
    }
}
