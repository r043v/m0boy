#include "saturn.h"
#include "saturn_scsp_dsp.h"
#include <string.h>

static int32_t sext_n(uint32_t v, unsigned bits)
{
    const uint32_t m = 1u << (bits - 1u);
    v &= (1u << bits) - 1u;
    return (int32_t)((v ^ m) - m);
}

static int32_t clip24(int64_t v)
{
    if (v > 0x7fffff) return 0x7fffff;
    if (v < -0x800000) return -0x800000;
    return (int32_t)v;
}

static int32_t clip26(int64_t v)
{
    if (v > 0x1ffffff) return 0x1ffffff;
    if (v < -0x2000000) return -0x2000000;
    return (int32_t)v;
}

static int32_t dsp_float_unpack(uint16_t w)
{
    const unsigned sign = (w >> 15) & 1u;
    unsigned exp = (w >> 11) & 0xfu;
    const unsigned mant = w & 0x7ffu;
    uint32_t u = mant << 11;
    if (exp > 11u) {
        exp = 11u;
        u |= sign << 22;
    } else {
        u |= (sign ^ 1u) << 22;
    }
    u |= sign << 23;
    int32_t v = (int32_t)(u << 8) >> 8;
    v >>= exp;
    return v;
}

static uint16_t dsp_float_pack(int32_t v24)
{
    const uint32_t sign = ((uint32_t)v24 >> 23) & 1u;
    const uint32_t u = (uint32_t)v24 & 0xffffffu;
    const uint32_t temp = (u ^ (u << 1)) & 0xffffffu;
    const unsigned zeros = temp ? (unsigned)__builtin_clz(temp) - 8u : 24u, exp = zeros < 12u ? zeros : 12u;
    uint32_t val;
    if (exp < 12u)
        val = (u << exp) & 0x3fffffu;
    else
        val = (u << 11) & 0xffffffu;
    const uint32_t mant = (val >> 11) & 0x7ffu;
    return (uint16_t)(sign << 15 | exp << 11 | mant);
}

void saturn_scsp_dsp_reset(SaturnScspDsp *d)
{
    if (d) memset(d, 0, sizeof *d);
}

void saturn_scsp_dsp_add_mix(SaturnScspDsp *d, unsigned sel, int32_t sample, unsigned mxl)
{
    if (!d || sel >= 16u || !mxl) return;
    if (mxl > 7u) mxl = 7u;
    /* MIXS is a signed 20-bit stack.  The slot sample is 16-bit PCM and the
       IMXL table is 2^(mxl-7); MIXS holds the sample in the upper 16 bits of
       the 20-bit stack, matching the DSP's MIXS<<4 conversion to 24 bits. */
    int32_t scaled = (sample * (1 << mxl)) / 128;
    scaled <<= 4;
    int32_t sum = d->mixs[sel] + scaled;
    if (sum > 0x7ffff) sum = 0x7ffff;
    if (sum < -0x80000) sum = -0x80000;
    d->mixs[sel] = sum;
}

static uint16_t dsp_ram_word(const uint8_t *ram, uint32_t addr) { return (uint16_t)(ram[addr] << 8 | ram[addr + 1u]); }

/* The program decoded once and kept until its 1 KiB changes: a pure function of the register bytes, so it is no
   part of the machine state.
   Every step writes SFT, and only the next one can read it: the product is made where it is read, and a step that
   does nothing else is dropped.  A read of the sound RAM ends one step after the one that asks for it. */
enum { DSP_IWT = 1u << 0, DSP_LAND = 1u << 1, DSP_IN = 1u << 2, DSP_SFT = 1u << 3, DSP_SHIFTED = 1u << 4, DSP_YRL = 1u << 5,
       DSP_FRCL = 1u << 6, DSP_TWT = 1u << 7, DSP_EWT = 1u << 8, DSP_ADRL = 1u << 9, DSP_MRD = 1u << 10, DSP_MWT = 1u << 11,
       DSP_XSEL = 1u << 12, DSP_BSEL = 1u << 13, DSP_NEGB = 1u << 14, DSP_ZERO = 1u << 15 };
typedef struct {
    uint16_t flags;
    uint16_t coef, masa;          /* register offsets */
    uint8_t tra, twa, ysel, ira, iwa, ewa, shift, table, nofl, adreb, nxadr;
} DspOp;
typedef struct { uint8_t bytes[0x400]; DspOp op[128]; unsigned count; } DspProgram;   /* count 0: no program */

static const DspProgram *dsp_program(const Saturn *s)
{
    static _Thread_local DspProgram c;   /* zero bytes decode to no program: valid from the start */
    const uint8_t *code = s->state.scsp + 0x800;
    if (!memcmp(c.bytes, code, sizeof c.bytes)) return &c;
    memcpy(c.bytes, code, sizeof c.bytes);
    DspOp all[128];
    unsigned present = 0;
    for (unsigned step = 0; step < 128u; step++) {
        const uint8_t *b = code + step * 8u;
        const unsigned w0 = (unsigned)b[0] << 8 | b[1], w1 = (unsigned)b[2] << 8 | b[3];
        const unsigned w2 = (unsigned)b[4] << 8 | b[5], w3 = (unsigned)b[6] << 8 | b[7];
        present |= w0 | w1 | w2 | w3;
        DspOp *o = &all[step];
        *o = (DspOp){
            .tra = (w0 >> 8) & 0x7fu, .twa = w0 & 0x7fu, .ysel = (w1 >> 13) & 3u, .ira = (w1 >> 6) & 0x3fu, .iwa = w1 & 0x1fu,
            .table = (w2 >> 15) & 1u, .ewa = (w2 >> 8) & 0xfu, .shift = (w2 >> 4) & 3u,
            .nofl = (w3 >> 15) & 1u, .adreb = (w3 >> 1) & 1u, .nxadr = w3 & 1u,
            .coef = (uint16_t)(0x700u + ((w3 >> 9) & 0x3fu) * 2u), .masa = (uint16_t)(0x780u + ((w3 >> 2) & 0x1fu) * 2u),
        };
        o->flags = (uint16_t)((w1 & 0x20u ? DSP_IWT : 0) | (w2 & 8u ? DSP_YRL : 0) | (w2 & 0x40u ? DSP_FRCL : 0) |
                              (w0 & 0x80u ? DSP_TWT : 0) | (w2 & 0x1000u ? DSP_EWT : 0) | (w2 & 0x80u ? DSP_ADRL : 0) |
                              (w2 & 0x2000u ? DSP_MRD : 0) | (w2 & 0x4000u ? DSP_MWT : 0) | (w1 & 0x8000u ? DSP_XSEL : 0) |
                              (w2 & 1u ? DSP_BSEL : 0) | (w2 & 4u ? DSP_NEGB : 0) | (w2 & 2u ? DSP_ZERO : 0));
        if ((o->flags & (DSP_FRCL | DSP_TWT | DSP_EWT | DSP_MWT)) || ((o->flags & DSP_ADRL) && o->shift == 3u)) o->flags |= DSP_SHIFTED;
        if (!step || (all[step - 1u].flags & DSP_MRD)) o->flags |= DSP_LAND;   /* the first: the read of the last sample */
    }
    c.count = 0;
    if (!present) return &c;
    for (unsigned step = 0; step < 128u; step++) {
        DspOp *o = &all[step];
        const DspOp *next = step < 127u ? &all[step + 1u] : NULL;   /* the last SFT is state */
        if (!next || (next->flags & DSP_SHIFTED) || (next->flags & (DSP_BSEL | DSP_ZERO)) == DSP_BSEL) o->flags |= DSP_SFT;
        if ((o->flags & DSP_YRL) || ((o->flags & DSP_ADRL) && o->shift != 3u) || ((o->flags & DSP_SFT) && (o->flags & DSP_XSEL))) o->flags |= DSP_IN;
        if (o->flags & ~(DSP_XSEL | DSP_BSEL | DSP_NEGB | DSP_ZERO)) c.op[c.count++] = *o;
    }
    return &c;
}

/* The state holds sign-extended values, no pending write, and at most the read of step 127, which ends in step 0. */
static void dsp_run_sample(Saturn *s, SaturnScspDsp *d, const DspProgram *program)
{
    uint8_t *regs = s->state.scsp, *ram = s->state.sound;
    const unsigned rb = ((unsigned)regs[0x402] << 8) | regs[0x403];
    const uint32_t ring_mask = (0x2000u << ((rb >> 7) & 3u)) - 1u, base = (rb & 0x7fu) << 12;
    const uint32_t count = (uint32_t)d->mdec_ct;
    int32_t in[64] = {0};         /* the inputs: MEMS, MIXS, EXTS, nothing */
    memcpy(in, d->mems, sizeof d->mems);
    for (unsigned i = 0; i < 16u; i++) in[0x20u + i] = d->mixs[i] * 16;
    for (unsigned i = 0; i < 2u; i++) in[0x30u + i] = d->exts[i] * 256;
    int32_t sft = d->sft_reg, frc = d->frc_reg, y_reg = d->y_reg, adrs = d->adrs_reg, read_value = d->read_value;
    int slot = -1;                /* the read under way */
    for (int i = 0; i < 4; i++) if (d->reads[i].valid) slot = i;

    for (const DspOp *o = program->op, *end = o + program->count; o < end; o++) {
        const unsigned f = o->flags;
        if (f & DSP_IWT) in[o->iwa] = read_value;
        const int32_t inputs = in[o->ira];
        int32_t shifted = 0;
        if (f & DSP_SHIFTED) {
            shifted = o->shift == 1u || o->shift == 2u ? sft * 2 : sft;
            shifted = o->shift < 2u ? clip24(shifted) : sext_n((uint32_t)shifted, 24u);
        }
        if (f & DSP_SFT) {
            const int32_t temp = d->temp[(o->tra + count) & 0x7fu];
            int32_t b = 0;
            if (!(f & DSP_ZERO)) {
                b = f & DSP_BSEL ? sft : temp;
                if (f & DSP_NEGB) b = -b;
            }
            const int32_t y = o->ysel == 0u ? frc : o->ysel == 1u ? sext_n(dsp_ram_word(regs, o->coef), 13u) :
                              o->ysel == 2u ? y_reg >> 11 : (int32_t)(((uint32_t)y_reg >> 4) & 0x0fffu);
            sft = clip26((((int64_t)(f & DSP_XSEL ? inputs : temp) * y) >> 12) + b);
        }
        if (f & DSP_YRL) y_reg = inputs;
        if (f & DSP_FRCL) frc = o->shift == 3u ? shifted & 0x0fff : shifted >> 11;
        if (f & DSP_TWT) d->temp[(o->twa + count) & 0x7fu] = shifted;
        if (f & DSP_EWT) d->efreg[o->ewa] = (int16_t)(shifted >> 8);
        if (f & DSP_ADRL) adrs = o->shift == 3u ? shifted >> 12 : inputs >> 16;
        uint32_t at = 0;
        if (f & (DSP_MRD | DSP_MWT)) {
            uint32_t word = dsp_ram_word(regs, o->masa) + (uint32_t)o->nxadr;
            if (o->adreb) word += (uint32_t)adrs;
            word = o->table ? word & 0xffffu : (word + count) & ring_mask;
            at = ((word + base) << 1) & 0x7ffffu;
        }
        const int landing = slot;
        if (f & DSP_MRD) {
            slot = landing == 0;
            d->reads[slot].addr = at;
            d->reads[slot].nofl = o->nofl;
            d->reads[slot].countdown = d->reads[slot].valid = 1;
        }
        if ((f & DSP_LAND) && landing >= 0) {
            const uint16_t w = dsp_ram_word(ram, d->reads[landing].addr);
            read_value = d->reads[landing].nofl ? (int32_t)(int16_t)w * 256 : dsp_float_unpack(w);
            d->reads[landing].countdown = d->reads[landing].valid = 0;
            if (!(f & DSP_MRD)) slot = -1;
        }
        if (f & DSP_MWT) {
            const uint16_t w = o->nofl ? (uint16_t)((uint32_t)shifted >> 8) : dsp_float_pack(shifted);
            d->write_addr = at;
            d->write_value = w;
            ram[at] = (uint8_t)(w >> 8);
            ram[at + 1u] = (uint8_t)w;
        }
    }
    memcpy(d->mems, in, sizeof d->mems);
    d->sft_reg = sft; d->frc_reg = frc; d->y_reg = y_reg; d->adrs_reg = adrs; d->read_value = read_value;
    d->mdec_ct--;
    memset(d->mixs, 0, sizeof d->mixs);
    for (unsigned k = 0; k < 16u; k++) {
        regs[0xec0u + k * 2u] = (uint8_t)((uint16_t)d->efreg[k] >> 8);
        regs[0xec1u + k * 2u] = (uint8_t)d->efreg[k];
    }
    for (unsigned k = 0; k < 2u; k++) {
        regs[0xee0u + k * 2u] = (uint8_t)((uint16_t)d->exts[k] >> 8);
        regs[0xee1u + k * 2u] = (uint8_t)d->exts[k];
    }
}

void saturn_scsp_dsp_step(void *saturn)
{
    Saturn *s = saturn;
    if (!s) return;
    SaturnScspDsp *d = &s->state.scsp_dsp;
    d->exts[0] = 0;
    d->exts[1] = 0;
    const DspProgram *program = dsp_program(s);
    if (program->count)
        dsp_run_sample(s, d, program);
    else {
        d->mdec_ct--;
        memset(d->mixs, 0, sizeof d->mixs);
    }
}
