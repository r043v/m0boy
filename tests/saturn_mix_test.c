#include "saturn_hle_internal.h"
#include <stdio.h>

static Saturn s;
static SaturnHle h;
#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "failed: %s\n", #expr); return 1; } } while (0)

int main(void)
{
    s.hle = &h;
    h.active = h.booted = s.state.snd.on = 1;
    saturn_hle_sound_mix(&s);
    CHECK(h.mix_next_note == UINT64_MAX);
    s.state.sound[0x780] = 1;
    saturn_hle_sound_mix(&s);
    CHECK(h.mix_next_note == 400000);
    s.state.cycles = 10;
    s.state.sound[0x78e] = 1;
    saturn_hle_sound_mix(&s);
    CHECK(h.mix_next_note == 400000 && h.synth_note_at[7] == 400010);
    s.state.cycles = 399999;
    saturn_hle_sound_mix(&s);
    CHECK(h.synth_step[0] == 0);
    s.state.cycles++;
    saturn_hle_sound_mix(&s);
    CHECK(h.synth_step[0] == 1 && h.mix_next_note == 400010);
    // A changed pan forces a refresh, including modulation flags.
    h.tone_plfo_present[7] = 1;
    s.state.sound[0xb14f]++;
    saturn_hle_sound_mix(&s);
    CHECK(h.mix_next_note == 0);
    s.state.sound[0x78e] = 0;
    saturn_hle_sound_mix(&s);
    CHECK(h.mix_next_note == 800000);
    return 0;
}
