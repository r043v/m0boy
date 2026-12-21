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

static int dsp_program_present(const Saturn *s)
{
    for (unsigned i = 0x800u; i < 0xc00u; i++)
        if (s->state.scsp[i]) return 1;
    return 0;
}

static inline int dsp_empty_step(const uint8_t *p)
{
    uint64_t word;
    memcpy(&word, p, sizeof word);
    return word == 0;
}

static void dsp_run_sample(Saturn *s, SaturnScspDsp *d)
{
    uint8_t *regs = s->state.scsp;
    const unsigned rb = ((unsigned)regs[0x402] << 8) | regs[0x403];
    const unsigned rbp = rb & 0x7fu;
    const unsigned rbl = (rb >> 7) & 3u;
    const uint32_t ring_words = 0x2000u << rbl;
    const uint32_t ring_mask = ring_words - 1u;

    for (unsigned step = 0; step < 128u; step++) {
        const uint32_t base = 0x800u + step * 8u;
        // A zero instruction overwrites SFT from TEMP and FRC alone.
        // Repeating it is idempotent once all queued transfers have drained.
        if (dsp_empty_step(regs + base) && !d->write_pending &&
            !(d->reads[0].valid | d->reads[1].valid | d->reads[2].valid | d->reads[3].valid)) {
            const int32_t x = sext_n((uint32_t)d->temp[(unsigned)d->mdec_ct & 127u], 24u);
            const int32_t y = sext_n((uint32_t)d->frc_reg, 13u);
            d->sft_reg = clip26((((int64_t)x * y) >> 12) + x);
            while (step + 1u < 128u && dsp_empty_step(regs + 0x800u + (step + 1u) * 8u))
                step++;
            continue;
        }
        const uint32_t w0 = scsp_word(s, base);
        const uint32_t w1 = scsp_word(s, base + 2u);
        const uint32_t w2 = scsp_word(s, base + 4u);
        const uint32_t w3 = scsp_word(s, base + 6u);

        const unsigned tra = (w0 >> 8) & 0x7fu;
        const unsigned twt = (w0 >> 7) & 1u;
        const unsigned twa = w0 & 0x7fu;
        const unsigned xsel = (w1 >> 15) & 1u;
        const unsigned ysel = (w1 >> 13) & 3u;
        const unsigned ira = (w1 >> 6) & 0x3fu;
        const unsigned iwt = (w1 >> 5) & 1u;
        const unsigned iwa = w1 & 0x1fu;
        const unsigned table = (w2 >> 15) & 1u;
        const unsigned mwt = (w2 >> 14) & 1u;
        const unsigned mrd = (w2 >> 13) & 1u;
        const unsigned ewt = (w2 >> 12) & 1u;
        const unsigned ewa = (w2 >> 8) & 0xfu;
        const unsigned adrl = (w2 >> 7) & 1u;
        const unsigned frcl = (w2 >> 6) & 1u;
        const unsigned shift = (w2 >> 4) & 3u;
        const unsigned yrl = (w2 >> 3) & 1u;
        const unsigned negb = (w2 >> 2) & 1u;
        const unsigned zero = (w2 >> 1) & 1u;
        const unsigned bsel = w2 & 1u;
        const unsigned nofl = (w3 >> 15) & 1u;
        const unsigned coef_sel = (w3 >> 9) & 0x3fu;
        const unsigned masa = (w3 >> 2) & 0x1fu;
        const unsigned adreb = (w3 >> 1) & 1u;
        const unsigned nxadr = w3 & 1u;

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
            const uint16_t cw = scsp_word(s, 0x700u + coef_sel * 2u);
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
            int32_t word = (int32_t)scsp_word(s, 0x780u + masa * 2u);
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

        for (unsigned i = 0; i < 4u; i++) {
            if (!d->reads[i].valid) continue;
            if (d->reads[i].countdown > 0) d->reads[i].countdown--;
            if (d->reads[i].countdown == 0) {
                dsp_mem_read(s, d->reads[i].addr, d->reads[i].nofl, &d->read_value);
                d->reads[i].valid = 0;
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

void saturn_scsp_dsp_step(void *saturn)
{
    Saturn *s = saturn;
    if (!s) return;
    SaturnScspDsp *d = &s->state.scsp_dsp;
    d->exts[0] = 0;
    d->exts[1] = 0;
    if (dsp_program_present(s))
        dsp_run_sample(s, d);
    else {
        d->mdec_ct--;
        memset(d->mixs, 0, sizeof d->mixs);
    }
}
