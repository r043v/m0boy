#include "saturn.h"
#include "saturn_scsp_dsp_ops.h"
#include <string.h>

#if defined(SATURN_PORT) && !defined(SATURN_PORT_TEST)
#define SATURN_DSP_COMPILED 1   /* the build holds port_dsp.c */
#endif

void saturn_scsp_dsp_reset(SaturnScspDsp *d)
{
    if (d) memset(d, 0, sizeof *d);
}

void saturn_scsp_dsp_add_mix(int32_t (*mixs)[16], unsigned sel, const int16_t *sample, unsigned mxl, unsigned count)
{
    if (sel >= 16u || !mxl) return;
    if (mxl > 7u) mxl = 7u;
    /* MIXS is a signed 20-bit stack.  The slot sample is 16-bit PCM and the
       IMXL table is 2^(mxl-7); MIXS holds the sample in the upper 16 bits of
       the 20-bit stack, matching the DSP's MIXS<<4 conversion to 24 bits. */
    for (unsigned k = 0; k < count; k++) {
        int32_t sum = mixs[k][sel] + (sample[k] * (1 << mxl)) / 128 * 16;
        if (sum > 0x7ffff) sum = 0x7ffff;
        if (sum < -0x80000) sum = -0x80000;
        mixs[k][sel] = sum;
    }
}

/* The program decoded once and kept until its 1 KiB changes: a pure function of the register bytes, so it is no
   part of the machine state. */
typedef struct {
    uint8_t bytes[0x400];
    DspOp op[128];
    unsigned count;                                  /* 0: no program */
#ifdef SATURN_DSP_COMPILED
    void (*run)(Saturn *s, SaturnScspDsp *d);        /* the compiled form, when the build holds this program */
    unsigned age;                                    /* samples it was interpreted for */
#endif
} DspProgram;

static DspProgram *dsp_program(const Saturn *s)
{
    static _Thread_local DspProgram c;   /* zero bytes decode to no program: valid from the start */
    const uint8_t *code = s->state.scsp + 0x800;
    if (!memcmp(c.bytes, code, sizeof c.bytes)) return &c;
    memcpy(c.bytes, code, sizeof c.bytes);
    c.count = saturn_dsp_decode(code, c.op);
#ifdef SATURN_DSP_COMPILED
    c.run = NULL;
    c.age = 0;
    if (!s->interp_only)
        for (unsigned i = 0; i < saturn_dsp_code_count; i++)
            if (!memcmp(saturn_dsp_code[i].code, code, sizeof c.bytes)) c.run = saturn_dsp_code[i].run;
#endif
    return &c;
}

static void dsp_run_sample(Saturn *s, SaturnScspDsp *d, const DspProgram *program)
{
    DspRun r;
    dsp_begin(s, d, &r);
    for (unsigned i = 0; i < program->count; i++) dsp_step(d, &r, program->op[i]);
    dsp_end(d, &r);
}

static void dsp_sample(Saturn *s, SaturnScspDsp *d, DspProgram *program)
{
#ifdef SATURN_DSP_COMPILED
    if (program->run) { program->run(s, d); return; }
    /* a driver writes its program word by word while samples go by: only one that stays is worth compiling */
    if (program->count && ++program->age == 4410u) saturn_port_dsp_missed(program->bytes);
#endif
    if (program->count)
        dsp_run_sample(s, d, program);
    else {
        d->mdec_ct--;
        memset(d->mixs, 0, sizeof d->mixs);
    }
}

void saturn_scsp_dsp_step(void *saturn)
{
    Saturn *s = saturn;
    if (s) dsp_sample(s, &s->state.scsp_dsp, dsp_program(s));
}

void saturn_scsp_dsp_block(void *saturn, int32_t (*mixs)[16], int16_t (*exts)[2], int16_t (*efreg)[16], unsigned count)
{
    Saturn *s = saturn;
    SaturnScspDsp *d = &s->state.scsp_dsp;
    DspProgram *const program = dsp_program(s);
    for (unsigned k = 0; k < count; k++) {
        memcpy(d->mixs, mixs[k], sizeof d->mixs);
        memcpy(d->exts, exts[k], sizeof d->exts);
        dsp_sample(s, d, program);
        memcpy(efreg[k], d->efreg, sizeof d->efreg);
    }
}
