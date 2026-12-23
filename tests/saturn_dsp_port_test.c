/* The compiled effect programs (port_dsp.c) against the interpreter: same registers, same sound RAM, sample by sample. */
#include "saturn.h"
#include "saturn_files.h"
#include "saturn_scsp_dsp_ops.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int effect_file(void)
{
    static uint8_t bank[0x2000];
    uint8_t *f = bank + 0x333;
    memcpy(f, "HALL.EXB", 8);
    f[0x20] = 1;
    memcpy(f + SATURN_EFFECT_PROGRAM, saturn_dsp_code[0].code, 0x400);
    if (saturn_effect_find(bank, sizeof bank, 0) != 0x333) return 0;
    if (saturn_effect_find(bank, sizeof bank, 0x334) != sizeof bank) return 0;
    if (saturn_effect_find(bank, 0x333 + SATURN_EFFECT_SIZE - 1, 0) != 0x333 + SATURN_EFFECT_SIZE - 1) return 0;
    if (saturn_file_kind(f, SATURN_EFFECT_SIZE) != SATURN_FILE_EFFECT) return 0;
    f[SATURN_EFFECT_PROGRAM] |= 0x80;   /* a bit no step has */
    return saturn_effect_find(bank, sizeof bank, 0) == sizeof bank;
}

int main(void)
{
    Saturn *a = calloc(1, sizeof *a), *b = calloc(1, sizeof *b);
    uint32_t x = 0x89abcdef;
#define NEXT (x ^= x << 13, x ^= x >> 17, x ^= x << 5)
    if (!a || !b || !saturn_dsp_code_count) return 1;
    if (!effect_file()) { puts("effect files are not recognised"); return 1; }
    for (unsigned p = 0; p < saturn_dsp_code_count; p++) {
        for (unsigned i = 0; i < sizeof a->state.scsp; i++) a->state.scsp[i] = (uint8_t)NEXT;
        for (unsigned i = 0; i < sizeof a->state.sound; i++) a->state.sound[i] = (uint8_t)NEXT;
        memcpy(a->state.scsp + 0x800, saturn_dsp_code[p].code, 0x400);
        saturn_scsp_dsp_reset(&a->state.scsp_dsp);
        memcpy(b->state.scsp, a->state.scsp, sizeof a->state.scsp);
        memcpy(b->state.sound, a->state.sound, sizeof a->state.sound);
        b->state.scsp_dsp = a->state.scsp_dsp;
        for (unsigned n = 0; n < 3000; n++) {
            for (unsigned k = 0; k < 16; k++) {
                const int16_t v = (int16_t)NEXT;
                saturn_scsp_dsp_add_mix(&a->state.scsp_dsp.mixs, k, &v, 7, 1);
                saturn_scsp_dsp_add_mix(&b->state.scsp_dsp.mixs, k, &v, 7, 1);
            }
            saturn_scsp_dsp_step(a);
            saturn_dsp_code[p].run(b, &b->state.scsp_dsp);
            if (memcmp(&a->state.scsp_dsp, &b->state.scsp_dsp, sizeof a->state.scsp_dsp) || memcmp(a->state.scsp, b->state.scsp, sizeof a->state.scsp)) {
                printf("program %u differs at sample %u\n", p, n);
                return 1;
            }
        }
        if (memcmp(a->state.sound, b->state.sound, sizeof a->state.sound)) { printf("program %u: sound RAM differs\n", p); return 1; }
    }
    printf("%u compiled effect programs: same as interpreted\n", saturn_dsp_code_count);
    free(a); free(b);
    return 0;
}
