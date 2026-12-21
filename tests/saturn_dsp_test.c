#include "saturn.h"
#include <stdio.h>
#include <string.h>

static Saturn fast, reference;

int main(void)
{
    // Bit 15 of word zero is ignored. Set it to force individual execution
    // of otherwise identical instructions in the reference program.
    fast.state.scsp[0x800] = 0x80;
    reference.state.scsp[0x800] = 0x80;
    for (unsigned i = 1; i < 128; i++) reference.state.scsp[0x800 + i * 8] = 0x80;
    for (unsigned i = 0; i < 128; i++) {
        SaturnScspDsp *d = &fast.state.scsp_dsp;
        d->frc_reg = i * 73;
        d->temp[(unsigned)d->mdec_ct & 127] = i * 127987;
        d->reads[i % 4].valid = 1;
        d->reads[i % 4].countdown = i;
        d->reads[i % 4].nofl = 1;
        d->write_pending = 1;
        d->write_value = i * 337;
        reference.state.scsp_dsp = *d;
        saturn_scsp_dsp_step(&fast);
        saturn_scsp_dsp_step(&reference);
        if (memcmp(d, &reference.state.scsp_dsp, sizeof *d) ||
            memcmp(fast.state.sound, reference.state.sound, 2)) {
            fprintf(stderr, "DSP mismatch at sample %u\n", i);
            return 1;
        }
    }
    return 0;
}
