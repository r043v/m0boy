#include "saturn.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The reference: every step of the program run whole, with its reads counted down. */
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

static int32_t wrap24(int64_t v)
{
    return sext_n((uint32_t)v, 24u);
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
    uint32_t temp = (u ^ (u << 1)) & 0xffffffu;
    unsigned exp = 0;
    while (exp < 12u && !(temp & 0x800000u)) {
        temp <<= 1;
        exp++;
    }
    uint32_t val;
    if (exp < 12u)
        val = (u << exp) & 0x3fffffu;
    else
        val = (u << 11) & 0xffffffu;
    const uint32_t mant = (val >> 11) & 0x7ffu;
    return (uint16_t)(sign << 15 | exp << 11 | mant);
}

static uint16_t scsp_word(const Saturn *s, uint32_t at)
{
    return (uint16_t)((uint16_t)s->state.scsp[at & 0xfffu] << 8 |
                      s->state.scsp[(at + 1u) & 0xfffu]);
}

static void dsp_mem_read(Saturn *s, uint32_t addr, unsigned nofl, int32_t *out)
{
    uint8_t *ram = s->state.sound;
    const uint16_t w = (uint16_t)((uint16_t)ram[addr & 0x7ffffu] << 8 |
                                  ram[(addr + 1u) & 0x7ffffu]);
    if (nofl)
        *out = (int32_t)(int16_t)w << 8;
    else
        *out = (int32_t)dsp_float_unpack(w);
}

static void dsp_mem_write(Saturn *s, uint32_t addr, uint16_t w)
{
    uint8_t *ram = s->state.sound;
    ram[addr & 0x7ffffu] = (uint8_t)(w >> 8);
    ram[(addr + 1u) & 0x7ffffu] = (uint8_t)w;
}

/* The program decoded once and kept until its 1 KiB changes: a pure function of the register bytes, so it is no
   part of the machine state. */
typedef struct {
    uint8_t tra, twt, twa, xsel, ysel, ira, iwt, iwa, table, mwt, mrd, ewt, ewa, adrl, frcl, shift, yrl, negb, zero, bsel, nofl, adreb, nxadr;
    uint8_t empty;                /* zero instructions from here on, this one included */
    uint16_t coef, masa;          /* register offsets */
} DspOp;
typedef struct { uint8_t bytes[0x400]; DspOp op[128]; int present; } DspProgram;

static const DspProgram *dsp_program(const Saturn *s)
{
    static _Thread_local DspProgram c;   /* zero bytes decode to no program: valid from the start */
    const uint8_t *code = s->state.scsp + 0x800;
    if (!memcmp(c.bytes, code, sizeof c.bytes)) return &c;
    memcpy(c.bytes, code, sizeof c.bytes);
    c.present = 0;
    for (unsigned step = 128u; step--;) {
        const uint8_t *b = code + step * 8u;
        const unsigned w0 = (unsigned)b[0] << 8 | b[1], w1 = (unsigned)b[2] << 8 | b[3];
        const unsigned w2 = (unsigned)b[4] << 8 | b[5], w3 = (unsigned)b[6] << 8 | b[7];
        DspOp *o = &c.op[step];
        *o = (DspOp){
            .tra = (w0 >> 8) & 0x7fu, .twt = (w0 >> 7) & 1u, .twa = w0 & 0x7fu,
            .xsel = (w1 >> 15) & 1u, .ysel = (w1 >> 13) & 3u, .ira = (w1 >> 6) & 0x3fu, .iwt = (w1 >> 5) & 1u, .iwa = w1 & 0x1fu,
            .table = (w2 >> 15) & 1u, .mwt = (w2 >> 14) & 1u, .mrd = (w2 >> 13) & 1u, .ewt = (w2 >> 12) & 1u,
            .ewa = (w2 >> 8) & 0xfu, .adrl = (w2 >> 7) & 1u, .frcl = (w2 >> 6) & 1u, .shift = (w2 >> 4) & 3u,
            .yrl = (w2 >> 3) & 1u, .negb = (w2 >> 2) & 1u, .zero = (w2 >> 1) & 1u, .bsel = w2 & 1u,
            .nofl = (w3 >> 15) & 1u, .adreb = (w3 >> 1) & 1u, .nxadr = w3 & 1u,
            .coef = (uint16_t)(0x700u + ((w3 >> 9) & 0x3fu) * 2u), .masa = (uint16_t)(0x780u + ((w3 >> 2) & 0x1fu) * 2u),
        };
        if (w0 | w1 | w2 | w3) c.present = 1;
        else o->empty = (uint8_t)(1u + (step < 127u ? c.op[step + 1u].empty : 0u));
    }
    return &c;
}

static void dsp_run_sample(Saturn *s, SaturnScspDsp *d, const DspProgram *program)
{
    uint8_t *regs = s->state.scsp;
    const unsigned rb = ((unsigned)regs[0x402] << 8) | regs[0x403];
    const unsigned rbp = rb & 0x7fu;
    const unsigned rbl = (rb >> 7) & 3u;
    const uint32_t ring_words = 0x2000u << rbl;
    const uint32_t ring_mask = ring_words - 1u;

    unsigned live = 0;            /* the reads still in flight, one bit per entry */
    for (unsigned i = 0; i < 4u; i++) live |= (d->reads[i].valid ? 1u : 0u) << i;

    for (unsigned step = 0; step < 128u; step++) {
        const DspOp *o = &program->op[step];
        // A zero instruction overwrites SFT from TEMP and FRC alone.
        // Repeating it is idempotent once all queued transfers have drained.
        if (o->empty && !d->write_pending && !live) {
            const int32_t x = sext_n((uint32_t)d->temp[(unsigned)d->mdec_ct & 127u], 24u);
            const int32_t y = sext_n((uint32_t)d->frc_reg, 13u);
            d->sft_reg = clip26((((int64_t)x * y) >> 12) + x);
            step += o->empty - 1u;
            continue;
        }
        const unsigned tra = o->tra, twt = o->twt, twa = o->twa, xsel = o->xsel, ysel = o->ysel, ira = o->ira, iwt = o->iwt, iwa = o->iwa;
        const unsigned table = o->table, mwt = o->mwt, mrd = o->mrd, ewt = o->ewt, ewa = o->ewa, adrl = o->adrl, frcl = o->frcl;
        const unsigned shift = o->shift, yrl = o->yrl, negb = o->negb, zero = o->zero, bsel = o->bsel;
        const unsigned nofl = o->nofl, adreb = o->adreb, nxadr = o->nxadr;

        /* External input selection (MIXS 20-bit, EXTS 16-bit). */
        int32_t inputs;
        if (ira <= 0x1fu)
            inputs = sext_n((uint32_t)d->mems[ira], 24u);
        else if (ira <= 0x2fu)
            inputs = sext_n((uint32_t)d->mixs[ira - 0x20u], 20u) << 4;
        else if (ira <= 0x31u)
            inputs = (int32_t)d->exts[ira - 0x30u] << 8;
        else
            inputs = 0;

        if (iwt) {
            d->mems[iwa] = sext_n((uint32_t)d->read_value, 24u);
            if (ira == iwa) inputs = d->read_value;
        }
        inputs = sext_n((uint32_t)inputs, 24u);

        const unsigned temp_ra = (tra + (unsigned)d->mdec_ct) & 0x7fu;
        const unsigned temp_wa = (twa + (unsigned)d->mdec_ct) & 0x7fu;

        int32_t b = 0;
        if (!zero) {
            b = bsel ? d->sft_reg : sext_n((uint32_t)d->temp[temp_ra], 24u);
            if (negb) b = -b;
        }
        const int32_t x = xsel ? inputs : sext_n((uint32_t)d->temp[temp_ra], 24u);
        int32_t y;
        if (ysel == 0u) {
            y = sext_n((uint32_t)d->frc_reg, 13u);
        } else if (ysel == 1u) {
            const uint16_t cw = scsp_word(s, o->coef);
            y = sext_n(cw, 13u);
        } else if (ysel == 2u) {
            y = sext_n((uint32_t)d->y_reg >> 11, 13u);
        } else {
            y = (int32_t)(((uint32_t)d->y_reg >> 4) & 0x0fffu);
        }
        if (yrl) d->y_reg = sext_n((uint32_t)inputs, 24u);

        const unsigned doubles = (shift == 1u || shift == 2u);
        int64_t shv = (int64_t)d->sft_reg << (doubles ? 1 : 0);
        if (shift < 2u)
            shv = clip24(shv);
        else
            shv = wrap24(shv);
        const int32_t shifted = (int32_t)shv;

        const int64_t product = ((int64_t)x * (int64_t)y) >> 12;
        d->sft_reg = clip26(product + b);

        if (frcl) {
            if (shift == 3u)
                d->frc_reg = shifted & 0x0fff;
            else
                d->frc_reg = sext_n((uint32_t)shifted >> 11, 13u);
        }
        if (twt) d->temp[temp_wa] = sext_n((uint32_t)shifted, 24u);
        if (ewt) d->efreg[ewa & 15u] = (int16_t)(shifted >> 8);
        if (adrl) {
            if (shift == 3u)
                d->adrs_reg = sext_n((uint32_t)shifted >> 12, 12u);
            else
                d->adrs_reg = sext_n((uint32_t)inputs >> 16, 8u);
        }

        uint32_t byte_addr = 0;
        if (mrd || mwt) {
            int32_t word = (int32_t)scsp_word(s, o->masa);
            if (nxadr) word++;
            if (adreb) word += sext_n((uint32_t)d->adrs_reg, 12u);
            if (!table) {
                word += d->mdec_ct;
                word &= (int32_t)ring_mask;
            } else {
                word &= 0xffff;
            }
            const uint32_t full = (uint32_t)word + (rbp << 12);
            byte_addr = (full << 1) & 0x7ffffu;
        }
        if (mrd) {
            int slot = -1;
            for (unsigned i = 0; i < 4u; i++) {
                if (!d->reads[i].valid) { slot = (int)i; break; }
            }
            if (slot < 0) {
                /* Reuse the oldest entry (all have the same short latency). */
                slot = 0;
                for (unsigned i = 1; i < 4u; i++)
                    if (d->reads[i].countdown > d->reads[slot].countdown) slot = (int)i;
            }
            d->reads[slot].valid = 1;
            live |= 1u << slot;
            d->reads[slot].addr = byte_addr;
            d->reads[slot].nofl = (uint8_t)nofl;
            d->reads[slot].countdown = 2;
        }
        if (mwt) {
            int32_t sv = shifted;
            uint16_t w;
            if (nofl) w = (uint16_t)((uint32_t)sv >> 8);
            else w = dsp_float_pack(sv);
            d->write_pending = 1;
            d->write_addr = byte_addr;
            d->write_value = w;
        }

        for (unsigned i = 0; live >> i; i++) {
            if (!(live >> i & 1u)) continue;
            if (d->reads[i].countdown > 0) d->reads[i].countdown--;
            if (d->reads[i].countdown == 0) {
                dsp_mem_read(s, d->reads[i].addr, d->reads[i].nofl, &d->read_value);
                d->reads[i].valid = 0;
                live &= ~(1u << i);
            }
        }
        if (d->write_pending) {
            dsp_mem_write(s, d->write_addr, (uint16_t)d->write_value);
            d->write_pending = 0;
        }
    }
    d->mdec_ct--;
    memset(d->mixs, 0, sizeof d->mixs);
    for (unsigned k = 0; k < 16u; k++) {
        s->state.scsp[0xec0u + k * 2u] = (uint8_t)((uint16_t)d->efreg[k] >> 8);
        s->state.scsp[0xec1u + k * 2u] = (uint8_t)d->efreg[k];
    }
    s->state.scsp[0xee0] = (uint8_t)((uint16_t)d->exts[0] >> 8);
    s->state.scsp[0xee1] = (uint8_t)d->exts[0];
    s->state.scsp[0xee2] = (uint8_t)((uint16_t)d->exts[1] >> 8);
    s->state.scsp[0xee3] = (uint8_t)d->exts[1];
}

static void reference_step(Saturn *s)
{
    SaturnScspDsp *d = &s->state.scsp_dsp;
    d->exts[0] = d->exts[1] = 0;
    const DspProgram *program = dsp_program(s);
    if (program->present) dsp_run_sample(s, d, program);
    else {
        d->mdec_ct--;
        memset(d->mixs, 0, sizeof d->mixs);
    }
}

static uint32_t seed = 1;
static uint32_t rnd(void) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed >> 3; }

int main(int argc, char **argv)
{
    Saturn *fast = calloc(1, sizeof *fast), *reference = calloc(1, sizeof *reference);
    if (!fast || !reference) return 1;
    const unsigned programs = argc > 1 ? (unsigned)atoi(argv[1]) : 300u;
    for (size_t i = 0; i < sizeof fast->state.sound; i++) fast->state.sound[i] = (uint8_t)rnd();
    memcpy(reference->state.sound, fast->state.sound, sizeof fast->state.sound);
    for (unsigned p = 0; p < programs; p++) {
        uint8_t *regs = fast->state.scsp;
        const unsigned density = rnd() % 5u;        /* 0: no program at all */
        for (unsigned i = 0x700; i < 0x800; i++) regs[i] = (uint8_t)rnd();
        for (unsigned step = 0; step < 128u; step++) {
            const int used = rnd() % 4u < density;
            for (unsigned k = 0; k < 8u; k++) regs[0x800u + step * 8u + k] = used ? (uint8_t)(rnd() & rnd() % 256u) : 0;
        }
        regs[0x402] = (uint8_t)(rnd() & 1u); regs[0x403] = (uint8_t)rnd();
        memcpy(reference->state.scsp, regs, sizeof fast->state.scsp);
        for (unsigned n = 0; n < 40u; n++) {
            for (unsigned k = 0; k < 16u; k++) {
                const int16_t v = (int16_t)rnd();
                const unsigned level = rnd() % 8u;
                saturn_scsp_dsp_add_mix(&fast->state.scsp_dsp.mixs, k, &v, level, 1);
                saturn_scsp_dsp_add_mix(&reference->state.scsp_dsp.mixs, k, &v, level, 1);
            }
            saturn_scsp_dsp_step(fast);
            reference_step(reference);
            if (memcmp(&fast->state.scsp_dsp, &reference->state.scsp_dsp, sizeof fast->state.scsp_dsp) ||
                memcmp(regs, reference->state.scsp, sizeof fast->state.scsp)) {
                fprintf(stderr, "DSP mismatch: program %u, sample %u\n", p, n);
                return 1;
            }
        }
        if (memcmp(fast->state.sound, reference->state.sound, sizeof fast->state.sound)) {
            fprintf(stderr, "DSP memory mismatch: program %u\n", p);
            return 1;
        }
    }
    free(fast); free(reference);
    return 0;
}
