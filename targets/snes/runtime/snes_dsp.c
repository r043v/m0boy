/* The S-DSP: the blargg SPC_DSP state machine (snes_spc 0.9.0, as used
 * by the compatibility profile), ported clock for clock.  Eight BRR voices
 * with the ADSR/GAIN envelopes, the pitch counters, the gaussian
 * interpolation, the noise generator, the echo FIR/feedback/ring buffer and
 * the main/echo output mixing.  One call to snes_dsp_sample() runs the 32
 * DSP clocks of a 32 kHz sample. */
#include "snes.h"

#include <string.h>
#include <stddef.h>

#define DSP_RAM (machine.smp.ram)
#define REG(n) (d->regs[(n)])
#define VREG(v, r) (d->regs[(v) * 0x10 + (r)])
#define VREG_PTR(v, r) (&d->regs[(v) * 0x10 + (r)])

enum { env_release, env_attack, env_decay, env_sustain };
enum { brr_buf_size = 12, brr_block_size = 9, echo_hist_size = 8 };

static const int16_t gauss_table[512] = {

     0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,    0,
     1,    1,    1,    1,    1,    1,    1,    1,    1,    1,    1,    2,    2,    2,    2,    2,
     2,    2,    3,    3,    3,    3,    3,    4,    4,    4,    4,    4,    5,    5,    5,    5,
     6,    6,    6,    6,    7,    7,    7,    8,    8,    8,    9,    9,    9,   10,   10,   10,
    11,   11,   11,   12,   12,   13,   13,   14,   14,   15,   15,   15,   16,   16,   17,   17,
    18,   19,   19,   20,   20,   21,   21,   22,   23,   23,   24,   24,   25,   26,   27,   27,
    28,   29,   29,   30,   31,   32,   32,   33,   34,   35,   36,   36,   37,   38,   39,   40,
    41,   42,   43,   44,   45,   46,   47,   48,   49,   50,   51,   52,   53,   54,   55,   56,
    58,   59,   60,   61,   62,   64,   65,   66,   67,   69,   70,   71,   73,   74,   76,   77,
    78,   80,   81,   83,   84,   86,   87,   89,   90,   92,   94,   95,   97,   99,  100,  102,
   104,  106,  107,  109,  111,  113,  115,  117,  118,  120,  122,  124,  126,  128,  130,  132,
   134,  137,  139,  141,  143,  145,  147,  150,  152,  154,  156,  159,  161,  163,  166,  168,
   171,  173,  175,  178,  180,  183,  186,  188,  191,  193,  196,  199,  201,  204,  207,  210,
   212,  215,  218,  221,  224,  227,  230,  233,  236,  239,  242,  245,  248,  251,  254,  257,
   260,  263,  267,  270,  273,  276,  280,  283,  286,  290,  293,  297,  300,  304,  307,  311,
   314,  318,  321,  325,  328,  332,  336,  339,  343,  347,  351,  354,  358,  362,  366,  370,
   374,  378,  381,  385,  389,  393,  397,  401,  405,  410,  414,  418,  422,  426,  430,  434,
   439,  443,  447,  451,  456,  460,  464,  469,  473,  477,  482,  486,  491,  495,  499,  504,
   508,  513,  517,  522,  527,  531,  536,  540,  545,  550,  554,  559,  563,  568,  573,  577,
   582,  587,  592,  596,  601,  606,  611,  615,  620,  625,  630,  635,  640,  644,  649,  654,
   659,  664,  669,  674,  678,  683,  688,  693,  698,  703,  708,  713,  718,  723,  728,  732,
   737,  742,  747,  752,  757,  762,  767,  772,  777,  782,  787,  792,  797,  802,  806,  811,
   816,  821,  826,  831,  836,  841,  846,  851,  855,  860,  865,  870,  875,  880,  884,  889,
   894,  899,  904,  908,  913,  918,  923,  927,  932,  937,  941,  946,  951,  955,  960,  965,
   969,  974,  978,  983,  988,  992,  997, 1001, 1005, 1010, 1014, 1019, 1023, 1027, 1032, 1036,
  1040, 1045, 1049, 1053, 1057, 1061, 1066, 1070, 1074, 1078, 1082, 1086, 1090, 1094, 1098, 1102,
  1106, 1109, 1113, 1117, 1121, 1125, 1128, 1132, 1136, 1139, 1143, 1146, 1150, 1153, 1157, 1160,
  1164, 1167, 1170, 1174, 1177, 1180, 1183, 1186, 1190, 1193, 1196, 1199, 1202, 1205, 1207, 1210,
  1213, 1216, 1219, 1221, 1224, 1227, 1229, 1232, 1234, 1237, 1239, 1241, 1244, 1246, 1248, 1251,
  1253, 1255, 1257, 1259, 1261, 1263, 1265, 1267, 1269, 1270, 1272, 1274, 1275, 1277, 1279, 1280,
  1282, 1283, 1284, 1286, 1287, 1288, 1290, 1291, 1292, 1293, 1294, 1295, 1296, 1297, 1297, 1298,
  1299, 1300, 1300, 1301, 1302, 1302, 1303, 1303, 1303, 1304, 1304, 1304, 1304, 1304, 1305, 1305,
};

static inline int clamp16(int io) {
    if ((int16_t)io != io) io = (io >> 31) ^ 0x7FFF;
    return io;
}

static int get_le16sa(const uint8_t *p) {
    return (int16_t)(unsigned)(p[0] | p[1] << 8);
}

static void set_le16(uint8_t *p, int v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

/* universal counters (counter_rates / counter_offsets of SPC_DSP.cpp) */
#define SIMPLE_COUNTER_RANGE (2048 * 5 * 3)
static const unsigned counter_rates[32] = {
    SIMPLE_COUNTER_RANGE + 1, /* never fires */
    2048, 1536,
    1280, 1024, 768,
    640, 512, 384,
    320, 256, 192,
    160, 128, 96,
    80, 64, 48,
    40, 32, 24,
    20, 16, 12,
    10, 8, 6,
    5, 4, 3,
    2,
    1
};
static const unsigned counter_offsets[32] = {
    1, 0, 1040,
    536, 0, 1040,
    536, 0, 1040,
    536, 0, 1040,
    536, 0, 1040,
    536, 0, 1040,
    536, 0, 1040,
    536, 0, 1040,
    536, 0, 1040,
    536, 0, 1040,
    0,
    0
};
static inline void init_counter(snes_dsp_t *d) { d->counter = 0; }
static inline void run_counters(snes_dsp_t *d) {
    if (--d->counter < 0) d->counter = SIMPLE_COUNTER_RANGE - 1;
}
static inline unsigned read_counter(snes_dsp_t *d, int rate) {
    return ((unsigned)d->counter + counter_offsets[rate]) % counter_rates[rate];
}


/* ---- reset/load ---- */

void snes_dsp_reset(void) {
    snes_dsp_t *d = &machine.dsp;
    const size_t keep = offsetof(snes_dsp_t, ring);
    memset(d, 0, keep);
    d->regs[0x6C] = 0xE0; /* initial_regs: only FLG is non-zero */
    for (unsigned i = 0; i < 8; i++) {
        d->voice[i].brr_offset = 1;
        d->voice[i].vbit = 1 << i;
    }
    d->new_kon = d->regs[0x4C];
    d->t_dir = d->regs[0x5D];
    d->t_esa = d->regs[0x6D];
    /* soft_reset_common */
    d->noise = 0x4000;
    d->echo_hist_pos = 0;
    d->every_other_sample = 1;
    d->echo_offset = 0;
    d->phase = 0;
    init_counter(d);
}

void snes_dsp_soft_reset(void) {
    snes_dsp_t *d = &machine.dsp;
    d->regs[0x6C] = 0xE0;
    d->noise = 0x4000;
    d->echo_hist_pos = 0;
    d->every_other_sample = 1;
    d->echo_offset = 0;
    d->phase = 0;
    init_counter(d);
}

void snes_dsp_write(uint8_t at, uint8_t v) {
    snes_dsp_t *d = &machine.dsp;
    at &= 0x7F;
    d->regs[at] = v;
    switch (at & 0x0F) {
    case 0x08: /* ENVX */
        d->envx_buf = v;
        break;
    case 0x09: /* OUTX */
        d->outx_buf = v;
        break;
    case 0x0C:
        if (at == 0x4C) d->new_kon = v; /* KON */
        if (at == 0x7C) { /* ENDX: always cleared */
            d->endx_buf = 0;
            d->regs[0x7C] = 0;
        }
        break;
    }
}

uint8_t snes_dsp_read(uint8_t at) {
    snes_dsp_t *d = &machine.dsp;
    return d->regs[at & 0x7F];
}

/* ---- voice helpers ---- */

static int interpolate(snes_dsp_t *d, const snes_dsp_voice_t *v) {
    const int offset = (v->interp_pos >> 4) & 0xFF;
    const int16_t *fwd = gauss_table + 255 - offset;
    const int16_t *rev = gauss_table + offset;
    const int *in = &v->buf[(v->interp_pos >> 12) + v->buf_pos];
    int out = (fwd[0] * in[0]) >> 11;
    out += (fwd[256] * in[1]) >> 11;
    out += (rev[256] * in[2]) >> 11;
    out = (int16_t)out;
    out += (rev[0] * in[3]) >> 11;
    out = clamp16(out);
    out &= ~1;
    return out;
}

static void run_envelope(snes_dsp_t *d, int vi) {
    snes_dsp_voice_t *v = &d->voice[vi];
    int env = v->env;
    if (v->env_mode == env_release) {
        if ((env -= 0x8) < 0) env = 0;
        v->env = env;
    } else {
        int rate;
        int env_data = VREG(vi, 0x06); /* adsr1 */
        if (d->t_adsr0 & 0x80) { /* ADSR */
            if (v->env_mode >= env_decay) {
                env--;
                env -= env >> 8;
                rate = env_data & 0x1F;
                if (v->env_mode == env_decay)
                    rate = ((d->t_adsr0 >> 3) & 0x0E) + 0x10;
            } else { /* attack */
                rate = (d->t_adsr0 & 0x0F) * 2 + 1;
                env += rate < 31 ? 0x20 : 0x400;
            }
        } else { /* GAIN */
            int mode;
            env_data = VREG(vi, 0x07);
            mode = env_data >> 5;
            if (mode < 4) {
                env = env_data * 0x10;
                rate = 31;
            } else {
                rate = env_data & 0x1F;
                if (mode == 4) {
                    env -= 0x20;
                } else if (mode < 6) {
                    env--;
                    env -= env >> 8;
                } else {
                    env += 0x20;
                    if (mode > 6 && (unsigned)v->hidden_env >= 0x600)
                        env += 0x8 - 0x20;
                }
            }
        }
        /* sustain level */
        if ((env >> 8) == (env_data >> 5) && v->env_mode == env_decay)
            v->env_mode = env_sustain;
        v->hidden_env = env;
        if ((unsigned)env > 0x7FF) {
            env = (env < 0 ? 0 : 0x7FF);
            if (v->env_mode == env_attack)
                v->env_mode = env_decay;
        }
        if (!read_counter(d, rate))
            v->env = env;
    }
}

static void decode_brr(snes_dsp_t *d, int vi) {
    snes_dsp_voice_t *v = &d->voice[vi];
    int nybbles = d->t_brr_byte * 0x100 + DSP_RAM[(v->brr_addr + v->brr_offset + 1) & 0xFFFF];
    const int header = d->t_brr_header;
    int *pos = &v->buf[v->buf_pos];
    int *end;
    if ((v->buf_pos += 4) >= brr_buf_size) v->buf_pos = 0;
    for (end = pos + 4; pos < end; pos++, nybbles <<= 4) {
        int s = (int16_t)nybbles >> 12;
        const int shift = header >> 4;
        s = (s << shift) >> 1;
        if (shift >= 0xD)
            s = (s >> 25) << 11;
        {
            const int filter = header & 0x0C;
            const int p1 = pos[brr_buf_size - 1];
            const int p2 = pos[brr_buf_size - 2] >> 1;
            if (filter >= 8) {
                s += p1;
                s -= p2;
                if (filter == 8) {
                    s += p2 >> 4;
                    s += (p1 * -3) >> 6;
                } else {
                    s += (p1 * -13) >> 7;
                    s += (p2 * 3) >> 4;
                }
            } else if (filter) {
                s += p1 >> 1;
                s += (-p1) >> 5;
            }
        }
        s = clamp16(s);
        s = (int16_t)(s * 2);
        pos[brr_buf_size] = pos[0] = s;
    }
}

static void voice_output(snes_dsp_t *d, int vi, int ch) {
    const snes_dsp_voice_t *v = &d->voice[vi];
    int amp = (d->t_output * (int8_t)VREG(vi, 0x00 + ch)) >> 7;
    d->t_main_out[ch] += amp;
    d->t_main_out[ch] = clamp16(d->t_main_out[ch]);
    if (d->t_eon & v->vbit) {
        d->t_echo_out[ch] += amp;
        d->t_echo_out[ch] = clamp16(d->t_echo_out[ch]);
    }
}

static void voice_V1(snes_dsp_t *d, int vi) {
    snes_dsp_voice_t *v = &d->voice[vi];
    d->t_dir_addr = d->t_dir * 0x100 + d->t_srcn * 4;
    d->t_srcn = VREG(vi, 0x04);
    (void)v;
}
static void voice_V2(snes_dsp_t *d, int vi) {
    snes_dsp_voice_t *v = &d->voice[vi];
    const uint8_t *entry = &DSP_RAM[(unsigned)d->t_dir_addr & 0xFFFF];
    if (!v->kon_delay) entry += 2;
    d->t_brr_next_addr = entry[0] | entry[1] << 8;
    d->t_adsr0 = VREG(vi, 0x05);
    d->t_pitch = VREG(vi, 0x02);
}
static void voice_V3a(snes_dsp_t *d, int vi) {
    d->t_pitch += (VREG(vi, 0x03) & 0x3F) << 8;
}
static void voice_V3b(snes_dsp_t *d, int vi) {
    snes_dsp_voice_t *v = &d->voice[vi];
    d->t_brr_byte = DSP_RAM[(v->brr_addr + v->brr_offset) & 0xFFFF];
    d->t_brr_header = DSP_RAM[v->brr_addr & 0xFFFF];
}
static void voice_V3c(snes_dsp_t *d, int vi) {
    snes_dsp_voice_t *v = &d->voice[vi];
    if (d->t_pmon & v->vbit)
        d->t_pitch += ((d->t_output >> 5) * d->t_pitch) >> 10;
    if (v->kon_delay) {
        if (v->kon_delay == 5) {
            v->brr_addr = d->t_brr_next_addr;
            v->brr_offset = 1;
            v->buf_pos = 0;
            d->t_brr_header = 0;
            d->kon_check = 1;
        }
        v->env = 0;
        v->hidden_env = 0;
        v->interp_pos = 0;
        if (--v->kon_delay & 3)
            v->interp_pos = 0x4000;
        d->t_pitch = 0;
    }
    {
        int output = interpolate(d, v);
        if (d->t_non & v->vbit)
            output = (int16_t)(d->noise * 2);
        d->t_output = ((output * v->env) >> 11) & ~1;
        v->t_envx_out = (uint8_t)(v->env >> 4);
    }
    if ((REG(0x6C) & 0x80) || (d->t_brr_header & 3) == 1) {
        v->env_mode = env_release;
        v->env = 0;
    }
    if (d->every_other_sample) {
        if (d->t_koff & v->vbit)
            v->env_mode = env_release;
        if (d->kon & v->vbit) {
            v->kon_delay = 5;
            v->env_mode = env_attack;
        }
    }
    if (!v->kon_delay)
        run_envelope(d, vi);
}
static void voice_V4(snes_dsp_t *d, int vi) {
    snes_dsp_voice_t *v = &d->voice[vi];
    d->t_looped = 0;
    if (v->interp_pos >= 0x4000) {
        decode_brr(d, vi);
        if ((v->brr_offset += 2) >= brr_block_size) {
            v->brr_addr = (v->brr_addr + brr_block_size) & 0xFFFF;
            if (d->t_brr_header & 1) {
                v->brr_addr = d->t_brr_next_addr & 0xFFFF;
                d->t_looped = v->vbit;
            }
            v->brr_offset = 1;
        }
    }
    v->interp_pos = (v->interp_pos & 0x3FFF) + d->t_pitch;
    if (v->interp_pos > 0x7FFF) v->interp_pos = 0x7FFF;
    voice_output(d, vi, 0);
}
static void voice_V5(snes_dsp_t *d, int vi) {
    snes_dsp_voice_t *v = &d->voice[vi];
    voice_output(d, vi, 1);
    int endx_buf = REG(0x7C) | d->t_looped;
    if (v->kon_delay == 5)
        endx_buf &= ~v->vbit;
    d->endx_buf = (uint8_t)endx_buf;
}
static void voice_V6(snes_dsp_t *d, int vi) {
    (void)vi;
    d->outx_buf = (uint8_t)(d->t_output >> 8);
}
static void voice_V7(snes_dsp_t *d, int vi) {
    snes_dsp_voice_t *v = &d->voice[vi];
    REG(0x7C) = d->endx_buf;
    d->envx_buf = v->t_envx_out;
}
static void voice_V8(snes_dsp_t *d, int vi) { VREG(vi, 0x09) = d->outx_buf; }
static void voice_V9(snes_dsp_t *d, int vi) { VREG(vi, 0x08) = d->envx_buf; }

static void voice_V3(snes_dsp_t *d, int vi) {
    voice_V3a(d, vi);
    voice_V3b(d, vi);
    voice_V3c(d, vi);
}
static void voice_V7_V4_V1(snes_dsp_t *d, int vi) {
    voice_V7(d, vi);
    voice_V1(d, vi + 3);
    voice_V4(d, vi + 1);
}
static void voice_V8_V5_V2(snes_dsp_t *d, int vi) {
    voice_V8(d, vi);
    voice_V5(d, vi + 1);
    voice_V2(d, vi + 2);
}
static void voice_V9_V6_V3(snes_dsp_t *d, int vi) {
    voice_V9(d, vi);
    voice_V6(d, vi + 1);
    voice_V3(d, vi + 2);
}

/* ---- echo / misc ---- */

static void misc_27(snes_dsp_t *d) { d->t_pmon = REG(0x2D) & 0xFE; }
static void misc_28(snes_dsp_t *d) {
    d->t_non = REG(0x3D);
    d->t_eon = REG(0x4D);
    d->t_dir = REG(0x5D);
}
static void misc_29(snes_dsp_t *d) {
    if ((d->every_other_sample ^= 1) != 0)
        d->new_kon &= (uint8_t)~d->kon;
}
static void misc_30(snes_dsp_t *d) {
    if (d->every_other_sample) {
        d->kon = d->new_kon;
        d->t_koff = REG(0x5C) | d->mute_mask;
    }
    run_counters(d);
    if (!read_counter(d, REG(0x6C) & 0x1F)) {
        int feedback = (d->noise << 13) ^ (d->noise << 14);
        d->noise = (feedback & 0x4000) ^ (d->noise >> 1);
    }
}

static void echo_read(snes_dsp_t *d, int ch) {
    const uint16_t at = (uint16_t)(d->t_echo_ptr + ch * 2);
    int s = get_le16sa(&DSP_RAM[at]);
    d->echo_hist[d->echo_hist_pos][ch] = s >> 1;
    d->echo_hist[d->echo_hist_pos + 8][ch] = s >> 1;
}
#define CALC_FIR(d, i, ch) ((d->echo_hist[d->echo_hist_pos + (i) + 1][ch] * (int8_t)REG(0x0F + (i) * 0x10)) >> 6)
static void echo_22(snes_dsp_t *d) {
    if (++d->echo_hist_pos >= echo_hist_size) d->echo_hist_pos = 0;
    d->t_echo_ptr = (d->t_esa * 0x100 + d->echo_offset) & 0xFFFF;
    echo_read(d, 0);
    d->t_echo_in[0] = CALC_FIR(d, 0, 0);
    d->t_echo_in[1] = CALC_FIR(d, 0, 1);
}
static void echo_23(snes_dsp_t *d) {
    d->t_echo_in[0] += CALC_FIR(d, 1, 0) + CALC_FIR(d, 2, 0);
    d->t_echo_in[1] += CALC_FIR(d, 1, 1) + CALC_FIR(d, 2, 1);
    echo_read(d, 1);
}
static void echo_24(snes_dsp_t *d) {
    d->t_echo_in[0] += CALC_FIR(d, 3, 0) + CALC_FIR(d, 4, 0) + CALC_FIR(d, 5, 0);
    d->t_echo_in[1] += CALC_FIR(d, 3, 1) + CALC_FIR(d, 4, 1) + CALC_FIR(d, 5, 1);
}
static void echo_25(snes_dsp_t *d) {
    int l = d->t_echo_in[0] + CALC_FIR(d, 6, 0);
    int r = d->t_echo_in[1] + CALC_FIR(d, 6, 1);
    l = (int16_t)l;
    r = (int16_t)r;
    l += (int16_t)CALC_FIR(d, 7, 0);
    r += (int16_t)CALC_FIR(d, 7, 1);
    l = clamp16(l);
    r = clamp16(r);
    d->t_echo_in[0] = l & ~1;
    d->t_echo_in[1] = r & ~1;
}
static int echo_output(snes_dsp_t *d, int ch) {
    int out = (int16_t)((d->t_main_out[ch] * (int8_t)REG(0x0C + ch * 0x10)) >> 7) +
              (int16_t)((d->t_echo_in[ch] * (int8_t)REG(0x2C + ch * 0x10)) >> 7);
    return clamp16(out);
}
static void echo_26(snes_dsp_t *d) {
    d->t_main_out[0] = echo_output(d, 0);
    int l = d->t_echo_out[0] + (int16_t)((d->t_echo_in[0] * (int8_t)REG(0x0D)) >> 7);
    int r = d->t_echo_out[1] + (int16_t)((d->t_echo_in[1] * (int8_t)REG(0x0D)) >> 7);
    l = clamp16(l);
    r = clamp16(r);
    d->t_echo_out[0] = l & ~1;
    d->t_echo_out[1] = r & ~1;
}
static void echo_27(snes_dsp_t *d) {
    int l = d->t_main_out[0];
    int r = echo_output(d, 1);
    d->t_main_out[0] = 0;
    d->t_main_out[1] = 0;
    if (REG(0x6C) & 0x40) {
        l = 0;
        r = 0;
    }
    d->ring[d->ring_w] = (int16_t)l;
    d->ring[(d->ring_w + 1) & 8191] = (int16_t)r;
    d->ring_w = (uint16_t)((d->ring_w + 2) & 8191);
}
static void echo_28(snes_dsp_t *d) { d->t_echo_enabled = REG(0x6C); }
static void echo_write(snes_dsp_t *d, int ch) {
    if (!(d->t_echo_enabled & 0x20)) {
        const uint16_t at = (uint16_t)(d->t_echo_ptr + ch * 2);
        set_le16(&DSP_RAM[at], d->t_echo_out[ch]);
    }
    d->t_echo_out[ch] = 0;
}
static void echo_29(snes_dsp_t *d) {
    d->t_esa = REG(0x6D);
    if (!d->echo_offset)
        d->echo_length = (REG(0x7D) & 0x0F) * 0x800;
    d->echo_offset += 4;
    if (d->echo_offset >= d->echo_length)
        d->echo_offset = 0;
    echo_write(d, 0);
    d->t_echo_enabled = REG(0x6C);
}
static void echo_30(snes_dsp_t *d) { echo_write(d, 1); }

/* ---- the 32 clock phases of one 32 kHz output sample ---- */

static void dsp_phase_run(snes_dsp_t *d, int phase) {
#define V(clock, v) voice_##clock(d, (v))
    switch (phase) {
    case 0:  V(V5, 0); V(V2, 1); break;
    case 1:  V(V6, 0); V(V3, 1); break;
    case 2:  V(V7_V4_V1, 0); break;
    case 3:  V(V8_V5_V2, 0); break;
    case 4:  V(V9_V6_V3, 0); break;
    case 5:  V(V7_V4_V1, 1); break;
    case 6:  V(V8_V5_V2, 1); break;
    case 7:  V(V9_V6_V3, 1); break;
    case 8:  V(V7_V4_V1, 2); break;
    case 9:  V(V8_V5_V2, 2); break;
    case 10: V(V9_V6_V3, 2); break;
    case 11: V(V7_V4_V1, 3); break;
    case 12: V(V8_V5_V2, 3); break;
    case 13: V(V9_V6_V3, 3); break;
    case 14: V(V7_V4_V1, 4); break;
    case 15: V(V8_V5_V2, 4); break;
    case 16: V(V9_V6_V3, 4); break;
    case 17: V(V1, 0); V(V7, 5); V(V4, 6); break;
    case 18: V(V8_V5_V2, 5); break;
    case 19: V(V9_V6_V3, 5); break;
    case 20: V(V1, 1); V(V7, 6); V(V4, 7); break;
    case 21: V(V8, 6); V(V5, 7); V(V2, 0); break;
    case 22: V(V3a, 0); V(V9, 6); V(V6, 7); echo_22(d); break;
    case 23: V(V7, 7); echo_23(d); break;
    case 24: V(V8, 7); echo_24(d); break;
    case 25: V(V3b, 0); V(V9, 7); echo_25(d); break;
    case 26: echo_26(d); break;
    case 27: misc_27(d); echo_27(d); break;
    case 28: misc_28(d); echo_28(d); break;
    case 29: misc_29(d); echo_29(d); break;
    case 30: misc_30(d); V(V3c, 0); echo_30(d); break;
    case 31: V(V4, 0); V(V1, 2); break;
    }
#undef V
}

/* Advance the DSP by one 1.024 MHz clock (one phase). */
void snes_dsp_clock(void) {
    snes_dsp_t *d = &machine.dsp;
    const int phase = d->phase;
    d->phase = (phase + 1) & 31;
    dsp_phase_run(d, phase);
}

/* The SMP interpreter replays an instruction when a port access yields to
 * the S-CPU.  Keep the DSP state before each instruction so the replay
 * starts from the same point; echo bytes already written to A-RAM are
 * deterministic and rewritten identically on replay. */
static struct {
    uint8_t bytes[offsetof(snes_dsp_t, ring)];
    uint16_t ring_w;
} dsp_sample_save;

void snes_dsp_snapshot(void) {
    snes_dsp_t *d = &machine.dsp;
    memcpy(dsp_sample_save.bytes, d, sizeof dsp_sample_save.bytes);
    dsp_sample_save.ring_w = d->ring_w;
}
void snes_dsp_restore(void) {
    snes_dsp_t *d = &machine.dsp;
    memcpy(d, dsp_sample_save.bytes, sizeof dsp_sample_save.bytes);
    d->ring_w = dsp_sample_save.ring_w;
}

/* one 32 kHz output sample: 32 DSP clocks */
void snes_dsp_sample(void) {
    for (int i = 0; i < 32; i++) snes_dsp_clock();
}
