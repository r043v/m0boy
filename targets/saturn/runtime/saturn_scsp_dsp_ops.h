#ifndef M0_SATURN_SCSP_DSP_OPS_H
#define M0_SATURN_SCSP_DSP_OPS_H
/* One step of an SCSP DSP program, decoded and executed.  The runtime runs the decoded steps in a loop; the compiled
 * programs (port_dsp.c, written by recompiler/src/saturn_dsp.h) are the same function with each step a constant, so
 * only what that step does is left.  The decoder is also built into the recompiler (C++). */
#include <stdint.h>
#include <string.h>

/* Every step writes SFT, and only the next one can read it: the product is made where it is read, and a step that
   does nothing else is dropped.  A read of the sound RAM ends one step after the one that asks for it. */
enum { DSP_IWT = 1u << 0, DSP_LAND = 1u << 1, DSP_IN = 1u << 2, DSP_SFT = 1u << 3, DSP_SHIFTED = 1u << 4, DSP_YRL = 1u << 5,
       DSP_FRCL = 1u << 6, DSP_TWT = 1u << 7, DSP_EWT = 1u << 8, DSP_ADRL = 1u << 9, DSP_MRD = 1u << 10, DSP_MWT = 1u << 11,
       DSP_XSEL = 1u << 12, DSP_BSEL = 1u << 13, DSP_NEGB = 1u << 14, DSP_ZERO = 1u << 15 };
typedef struct {
    uint16_t flags;
    uint16_t coef, masa;          /* register offsets */
    uint8_t tra, twa, ysel, ira, iwa, ewa, shift, table, nofl, adreb, nxadr;
} DspOp;

/* Decodes the 1 KiB of MPRO into `op`; returns the steps kept, 0 when there is no program. */
static inline unsigned saturn_dsp_decode(const uint8_t *code, DspOp op[128])
{
    DspOp all[128];
    unsigned present = 0;
    for (unsigned step = 0; step < 128u; step++) {
        const uint8_t *b = code + step * 8u;
        const unsigned w0 = (unsigned)b[0] << 8 | b[1], w1 = (unsigned)b[2] << 8 | b[3];
        const unsigned w2 = (unsigned)b[4] << 8 | b[5], w3 = (unsigned)b[6] << 8 | b[7];
        present |= w0 | w1 | w2 | w3;
        DspOp *o = &all[step];
        memset(o, 0, sizeof *o);
        o->tra = (w0 >> 8) & 0x7fu; o->twa = w0 & 0x7fu;
        o->ysel = (w1 >> 13) & 3u; o->ira = (w1 >> 6) & 0x3fu; o->iwa = w1 & 0x1fu;
        o->table = (w2 >> 15) & 1u; o->ewa = (w2 >> 8) & 0xfu; o->shift = (w2 >> 4) & 3u;
        o->nofl = (w3 >> 15) & 1u; o->adreb = (w3 >> 1) & 1u; o->nxadr = w3 & 1u;
        o->coef = (uint16_t)(0x700u + ((w3 >> 9) & 0x3fu) * 2u); o->masa = (uint16_t)(0x780u + ((w3 >> 2) & 0x1fu) * 2u);
        o->flags = (uint16_t)((w1 & 0x20u ? DSP_IWT : 0) | (w2 & 8u ? DSP_YRL : 0) | (w2 & 0x40u ? DSP_FRCL : 0) |
                              (w0 & 0x80u ? DSP_TWT : 0) | (w2 & 0x1000u ? DSP_EWT : 0) | (w2 & 0x80u ? DSP_ADRL : 0) |
                              (w2 & 0x2000u ? DSP_MRD : 0) | (w2 & 0x4000u ? DSP_MWT : 0) | (w1 & 0x8000u ? DSP_XSEL : 0) |
                              (w2 & 1u ? DSP_BSEL : 0) | (w2 & 4u ? DSP_NEGB : 0) | (w2 & 2u ? DSP_ZERO : 0));
        if ((o->flags & (DSP_FRCL | DSP_TWT | DSP_EWT | DSP_MWT)) || ((o->flags & DSP_ADRL) && o->shift == 3u)) o->flags |= DSP_SHIFTED;
        if (!step || (all[step - 1u].flags & DSP_MRD)) o->flags |= DSP_LAND;   /* the first: the read of the last sample */
    }
    unsigned count = 0;
    if (!present) return 0;
    for (unsigned step = 0; step < 128u; step++) {
        DspOp *o = &all[step];
        const DspOp *next = step < 127u ? &all[step + 1u] : NULL;   /* the last SFT is state */
        if (!next || (next->flags & DSP_SHIFTED) || (next->flags & (DSP_BSEL | DSP_ZERO)) == DSP_BSEL) o->flags |= DSP_SFT;
        if ((o->flags & DSP_YRL) || ((o->flags & DSP_ADRL) && o->shift != 3u) || ((o->flags & DSP_SFT) && (o->flags & DSP_XSEL))) o->flags |= DSP_IN;
        if (o->flags & ~(DSP_XSEL | DSP_BSEL | DSP_NEGB | DSP_ZERO)) op[count++] = *o;
    }
    return count;
}

#ifndef __cplusplus
#include "saturn.h"

static inline int32_t sext_n(uint32_t v, unsigned bits)
{
    const uint32_t m = 1u << (bits - 1u);
    v &= (1u << bits) - 1u;
    return (int32_t)((v ^ m) - m);
}

static inline int32_t clip24(int64_t v)
{
    if (v > 0x7fffff) return 0x7fffff;
    if (v < -0x800000) return -0x800000;
    return (int32_t)v;
}

static inline int32_t clip26(int64_t v)
{
    if (v > 0x1ffffff) return 0x1ffffff;
    if (v < -0x2000000) return -0x2000000;
    return (int32_t)v;
}

static inline int32_t dsp_float_unpack(uint16_t w)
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

static inline uint16_t dsp_float_pack(int32_t v24)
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

static inline uint16_t dsp_ram_word(const uint8_t *ram, uint32_t addr) { return (uint16_t)(ram[addr] << 8 | ram[addr + 1u]); }

/* The state holds sign-extended values, no pending write, and at most the read of step 127, which ends in step 0. */
typedef struct {
    uint8_t *regs, *ram;
    uint32_t ring_mask, base, count;
    int32_t in[64];               /* the inputs: MEMS, MIXS, EXTS, nothing */
    int32_t sft, frc, y_reg, adrs, read_value;
    int slot;                     /* the read under way */
} DspRun;

static inline __attribute__((always_inline)) void dsp_begin(Saturn *s, SaturnScspDsp *d, DspRun *r)
{
    uint8_t *regs = s->state.scsp;
    const unsigned rb = ((unsigned)regs[0x402] << 8) | regs[0x403];
    r->regs = regs;
    r->ram = s->state.sound;
    r->ring_mask = (0x2000u << ((rb >> 7) & 3u)) - 1u;
    r->base = (rb & 0x7fu) << 12;
    r->count = (uint32_t)d->mdec_ct;
    memcpy(r->in, d->mems, sizeof d->mems);
    memset(r->in + 0x20, 0, sizeof r->in - sizeof d->mems);
    for (unsigned i = 0; i < 16u; i++) r->in[0x20u + i] = d->mixs[i] * 16;
    for (unsigned i = 0; i < 2u; i++) r->in[0x30u + i] = d->exts[i] * 256;
    r->sft = d->sft_reg; r->frc = d->frc_reg; r->y_reg = d->y_reg; r->adrs = d->adrs_reg; r->read_value = d->read_value;
    r->slot = -1;
    for (int i = 0; i < 4; i++) if (d->reads[i].valid) r->slot = i;
}

static inline __attribute__((always_inline)) void dsp_step(SaturnScspDsp *d, DspRun *r, const DspOp o)
{
    const unsigned f = o.flags;
    if (f & DSP_IWT) r->in[o.iwa] = r->read_value;
    const int32_t inputs = r->in[o.ira];
    int32_t shifted = 0;
    if (f & DSP_SHIFTED) {
        shifted = o.shift == 1u || o.shift == 2u ? r->sft * 2 : r->sft;
        shifted = o.shift < 2u ? clip24(shifted) : sext_n((uint32_t)shifted, 24u);
    }
    if (f & DSP_SFT) {
        const int32_t temp = d->temp[(o.tra + r->count) & 0x7fu];
        int32_t b = 0;
        if (!(f & DSP_ZERO)) {
            b = f & DSP_BSEL ? r->sft : temp;
            if (f & DSP_NEGB) b = -b;
        }
        const int32_t y = o.ysel == 0u ? r->frc : o.ysel == 1u ? sext_n(dsp_ram_word(r->regs, o.coef), 13u) :
                          o.ysel == 2u ? r->y_reg >> 11 : (int32_t)(((uint32_t)r->y_reg >> 4) & 0x0fffu);
        r->sft = clip26((((int64_t)(f & DSP_XSEL ? inputs : temp) * y) >> 12) + b);
    }
    if (f & DSP_YRL) r->y_reg = inputs;
    if (f & DSP_FRCL) r->frc = o.shift == 3u ? shifted & 0x0fff : shifted >> 11;
    if (f & DSP_TWT) d->temp[(o.twa + r->count) & 0x7fu] = shifted;
    if (f & DSP_EWT) d->efreg[o.ewa] = (int16_t)(shifted >> 8);
    if (f & DSP_ADRL) r->adrs = o.shift == 3u ? shifted >> 12 : inputs >> 16;
    uint32_t at = 0;
    if (f & (DSP_MRD | DSP_MWT)) {
        uint32_t word = dsp_ram_word(r->regs, o.masa) + (uint32_t)o.nxadr;
        if (o.adreb) word += (uint32_t)r->adrs;
        word = o.table ? word & 0xffffu : (word + r->count) & r->ring_mask;
        at = ((word + r->base) << 1) & 0x7ffffu;
    }
    const int landing = r->slot;
    if (f & DSP_MRD) {
        r->slot = landing == 0;
        d->reads[r->slot].addr = at;
        d->reads[r->slot].nofl = o.nofl;
        d->reads[r->slot].countdown = d->reads[r->slot].valid = 1;
    }
    if ((f & DSP_LAND) && landing >= 0) {
        const uint16_t w = dsp_ram_word(r->ram, d->reads[landing].addr);
        r->read_value = d->reads[landing].nofl ? (int32_t)(int16_t)w * 256 : dsp_float_unpack(w);
        d->reads[landing].countdown = d->reads[landing].valid = 0;
    }
    if ((f & DSP_LAND) && !(f & DSP_MRD)) r->slot = -1;
    if (f & DSP_MWT) {
        const uint16_t w = o.nofl ? (uint16_t)((uint32_t)shifted >> 8) : dsp_float_pack(shifted);
        d->write_addr = at;
        d->write_value = w;
        r->ram[at] = (uint8_t)(w >> 8);
        r->ram[at + 1u] = (uint8_t)w;
    }
}

static inline __attribute__((always_inline)) void dsp_end(SaturnScspDsp *d, DspRun *r)
{
    memcpy(d->mems, r->in, sizeof d->mems);
    d->sft_reg = r->sft; d->frc_reg = r->frc; d->y_reg = r->y_reg; d->adrs_reg = r->adrs; d->read_value = r->read_value;
    d->mdec_ct--;
    memset(d->mixs, 0, sizeof d->mixs);
    for (unsigned k = 0; k < 16u; k++) {
        r->regs[0xec0u + k * 2u] = (uint8_t)((uint16_t)d->efreg[k] >> 8);
        r->regs[0xec1u + k * 2u] = (uint8_t)d->efreg[k];
    }
    for (unsigned k = 0; k < 2u; k++) {
        r->regs[0xee0u + k * 2u] = (uint8_t)((uint16_t)d->exts[k] >> 8);
        r->regs[0xee1u + k * 2u] = (uint8_t)d->exts[k];
    }
}

/* The compiled programs of the build. */
typedef struct { const uint8_t *code; void (*run)(Saturn *s, SaturnScspDsp *d); } SaturnDspCode;
extern const SaturnDspCode saturn_dsp_code[];
extern const unsigned saturn_dsp_code_count;
#endif
#endif
