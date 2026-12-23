#include "saturn_hle_internal.h"
#include "saturn_devices.h"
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
    /* a game starts its own driver: the synthesis stops, whatever the bytes of its mailboxes become */
    s.state.sound[6] = 0x20;
    saturn_snd_command(&s, 1);
    CHECK(h.game_sound && !h.synth_mask && !(s.state.snd.slot_on & 0xffu));
    s.state.sound[0x782] = 1;
    s.state.sound[0xb151] = 8;
    saturn_hle_sound_mix(&s);
    int left = 100, right = 100;
    CHECK(!s.state.snd.slot_on && !saturn_hle_sound_dsp(&s, &left, &right) && left == 100);
    /* the program installed by the HLE takes its voices back */
    CHECK(saturn_hle_sound_boot_state(&s, &h) && !h.game_sound);
    return 0;
}
