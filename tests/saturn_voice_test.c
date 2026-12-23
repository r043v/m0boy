/* The SCSP voices rendered by blocks against the same voices one sample at a time: random registers, modulation chains
 * and loops, keys released and pressed again, sounds that end inside a block. */
#include "saturn.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t seed = 0x1234567u;
static uint32_t rnd(void) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; }

#ifdef VOICE_REFERENCE   /* another implementation, one sample a call */
void VOICE_REFERENCE(void *saturn);
#endif

static void voice_registers(uint8_t *r, unsigned round)
{
    for (unsigned k = 0; k < 0x18u; k++) r[k] = (uint8_t)rnd();
    r[0] &= 0x0eu; r[4] = rnd() & 1u; r[6] = rnd() & 1u;                     /* short loops, sounds that end */
    if (rnd() & 3u) { r[0] &= 0x0eu; r[1] &= 0x7fu; }                          /* mostly the sound RAM */
    if (rnd() & 1u) r[1] &= 0x9fu;                                             /* no loop */
    if (rnd() & 1u) { r[6] = (uint8_t)rnd(); r[16] = (uint8_t)(0x40u | (r[16] & 0x3fu)); r[1] &= 0x7fu; r[12] &= 0xfeu; }   /* long sounds, played slowly */
    if (rnd() & 1u) r[12] &= 0xfeu;
    if (round % 3u == 0) r[14] &= 0x0fu;                                       /* without modulation */
    else if (rnd() & 1u) r[14] = (uint8_t)(0x50u | (r[14] & 0xfu));
    if (rnd() & 1u) r[0x13] &= 0x18u;                                          /* no LFO */
    if (rnd() & 1u) r[13] &= 0x1fu;
}

int main(void)
{
    Saturn *a = calloc(1, sizeof *a), *b = calloc(1, sizeof *b);
    int16_t block[32][SATURN_SOUND_BLOCK], one[32][SATURN_SOUND_BLOCK];
    unsigned long samples = 0, heard = 0;
    if (!a || !b) return 1;
    for (unsigned i = 0; i < sizeof a->state.sound; i++) a->state.sound[i] = (uint8_t)rnd();
    memcpy(b->state.sound, a->state.sound, sizeof b->state.sound);
    for (unsigned round = 0; round < 3000u; round++) {
        for (unsigned n = 0; n < 32u; n++) {
            if (round && rnd() & 3u) continue;
            voice_registers(a->state.scsp + n * 0x20u, round);
            memcpy(b->state.scsp + n * 0x20u, a->state.scsp + n * 0x20u, 0x20u);
            if (rnd() & 1u) { saturn_scsp_sound_key_off(a, n); saturn_scsp_sound_key_off(b, n); }
            if (rnd() & 3u) { saturn_scsp_sound_key_on(a, n); saturn_scsp_sound_key_on(b, n); }
        }
        for (unsigned turn = 0; turn < 6u; turn++) {
            const unsigned count = 1u + rnd() % SATURN_SOUND_BLOCK;
            const uint32_t playing = saturn_scsp_sound_render(a, block, count);
            uint32_t ever = 0;
            for (unsigned k = 0; k < count; k++) {
                int16_t sample[32][SATURN_SOUND_BLOCK];
#ifdef VOICE_REFERENCE
                VOICE_REFERENCE(b);
                for (unsigned n = 0; n < 32u; n++) one[n][k] = b->state.scsp_snd.slot[n].sample;
                (void)sample; ever = playing;
#else
                const uint32_t now = saturn_scsp_sound_render(b, sample, 1);
                ever |= now;
                for (unsigned n = 0; n < 32u; n++) one[n][k] = now >> n & 1u ? sample[n][0] : 0;
#endif
            }
            samples += count;
            for (unsigned n = 0; n < 32u; n++) {
                if (!((playing | ever) >> n & 1u)) continue;
                for (unsigned k = 0; k < count; k++) heard += one[n][k] != 0;
                if (playing >> n & 1u && !memcmp(block[n], one[n], count * sizeof block[n][0])) continue;
                printf("round %u voice %u: samples differ\n", round, n);
                return 1;
            }
            if (memcmp(&a->state.scsp_snd, &b->state.scsp_snd, sizeof a->state.scsp_snd) || memcmp(&a->state.snd, &b->state.snd, sizeof a->state.snd) ||
                memcmp(a->state.scsp, b->state.scsp, sizeof a->state.scsp)) {
                printf("round %u: the states differ\n", round);
                return 1;
            }
        }
    }
    printf("%lu samples, %lu voice samples heard\n", samples, heard);
    return heard < samples;   /* silence would prove nothing */
}
