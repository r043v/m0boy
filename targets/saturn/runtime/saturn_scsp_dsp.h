#ifndef M0_SATURN_SCSP_DSP_H
#define M0_SATURN_SCSP_DSP_H

#include <stdint.h>

/* The SCSP's 128-step, 64-bit microprogram DSP and its internal ring buffers.
   The program, coefficients and address registers live in the SCSP register
   window ($800..$BFF, $700..$77F, $780..$7BF); the transient work state is
   kept here so it survives across samples. */
typedef struct {
    struct {
        uint32_t addr;
        uint8_t countdown;
        uint8_t nofl;
        uint8_t valid;
    } reads[4];
    int32_t temp[128];      /* 24-bit signed temporary ring */
    int32_t mems[32];       /* 24-bit signed memory data stack */
    int32_t mixs[16];       /* signed 20-bit slot mix accumulators */
    int16_t efreg[16];      /* effect outputs (16-bit) */
    int16_t exts[2];        /* external/CD inputs (16-bit) */
    int32_t y_reg;          /* 24-bit signed */
    int32_t frc_reg;        /* 13-bit signed */
    int32_t adrs_reg;       /* 12-bit signed address offset */
    int32_t sft_reg;        /* 26-bit signed accumulator */
    int32_t read_value;     /* last converted external memory word */
    uint32_t write_addr;
    uint32_t write_value;
    uint8_t write_pending;
    int32_t mdec_ct;        /* decrements once per sample */
} SaturnScspDsp;

void saturn_scsp_dsp_reset(SaturnScspDsp *d);
/* Add the output of one SCSP slot to MIXS[sel] at the IMXL attenuation, over `count` samples. */
void saturn_scsp_dsp_add_mix(int32_t (*mixs)[16], unsigned sel, const int16_t *sample, unsigned mxl, unsigned count);
/* `count` samples at once, the program being constant: MIXS come from mixs[k], EXTS from exts[k]; efreg[k] gets the outputs. */
void saturn_scsp_dsp_block(void *saturn, int32_t (*mixs)[16], int16_t (*exts)[2], int16_t (*efreg)[16], unsigned count);
/* Run one 44.1 kHz sample: 128 program steps, ring accesses and MIXS reset. */
void saturn_scsp_dsp_step(void *saturn);

#endif
