/* PICO-8 sound: four channels of sfx and the music sequencer, mixed into 8-bit
 * samples.  Written from the public PICO-8 manual and wiki (the sfx and music
 * memory formats, waveforms and effects) and from black-box comparisons of
 * stat(); no emulator source was used.  Integer only; no division per sample.
 *
 * The clock of the sound is the 22050 Hz sample: a note lasts speed * 183 of
 * them.  Effects and the sequencer are updated in blocks of a few samples.
 * The filters of an sfx and waveform instruments are not produced. */
#include "p8main.h"
#include "p8_audio.h"
#include <string.h>

#define MUSIC_BASE 0x3100u
#define SFX_BASE 0x3200u
#define SFX_BYTES 68u
#define TICK 183u        /* samples of 22050 Hz per unit of speed */
#define BLOCK 64u        /* longest run of samples between two updates */
#define AMPLITUDE 4      /* peak of one channel at volume 1 */
#define ONE 65536u

typedef struct {
    int16_t sfx;          /* -1: silent */
    uint8_t note, end;    /* current note; the sfx stops before `end` */
    uint8_t released;     /* the loop is no longer taken */
    uint8_t by_music;
    uint8_t prev_key, prev_volume; /* where a slide starts from */
    uint32_t elapsed;     /* in the note, 16.16 samples of 22050 Hz */
    uint32_t age;         /* samples of 22050 Hz since the sfx started */
    uint32_t phase, phase2;
    int32_t noise;
    /* custom instrument */
    int8_t inst;          /* -1: none */
    uint8_t inst_note, inst_key;
    uint32_t inst_elapsed;
} Channel;

static Channel channels[4];

static struct {
    int16_t pattern;      /* -1: no music */
    uint16_t count;       /* patterns played since music() */
    uint32_t ticks;       /* in the pattern */
    uint32_t elapsed;     /* in the tick, 16.16 samples */
    uint32_t length;      /* ticks of the pattern */
    int32_t volume;       /* 16.16 */
    int32_t fade;         /* added to the volume per sample */
    uint8_t mask;         /* channels kept for the music */
} music;

static uint32_t sample_rate = 22050, sample_step = ONE, noise_seed = 1;

typedef struct { uint8_t key, wave, volume, effect, custom; } Note;

static unsigned byte(unsigned address) { return p8_rom_u8(&p8_cart[address]); }

static unsigned header(int sfx, unsigned i) { return byte(SFX_BASE + (unsigned)sfx * SFX_BYTES + 64u + i); }
static unsigned speed_of(int sfx) { const unsigned s = header(sfx, 1); return s ? s : 1; }

static Note note_of(int sfx, unsigned i)
{
    const unsigned a = SFX_BASE + (unsigned)sfx * SFX_BYTES + 2u * (i & 31u);
    const unsigned w = byte(a) | byte(a + 1) << 8;
    return (Note){(uint8_t)(w & 63), (uint8_t)(w >> 6 & 7), (uint8_t)(w >> 9 & 7), (uint8_t)(w >> 12 & 7),
                  (uint8_t)(w >> 15)};
}

/* the loop of an sfx; a start without an end is the number of notes played */
static int loops(int sfx) { return header(sfx, 3) > header(sfx, 2); }

static unsigned notes_of(int sfx)
{
    const unsigned from = header(sfx, 2), to = header(sfx, 3);
    return !to && from && from < 32 ? from : 32;
}

static void stop(Channel *c)
{
    c->sfx = -1;
    c->inst = -1;
    c->by_music = 0;
}

static void start(Channel *c, int sfx, unsigned from, unsigned end, int by_music)
{
    const uint32_t phase = c->phase;
    memset(c, 0, sizeof *c);
    c->phase = phase;
    c->sfx = (int16_t)sfx;
    c->note = (uint8_t)(from & 31);
    c->end = (uint8_t)(end < 1 || end > 32 ? 32 : end);
    c->by_music = (uint8_t)by_music;
    c->inst = -1;
    c->prev_key = 24;
}

static void advance_note(Channel *c)
{
    const Note old = note_of(c->sfx, c->note);
    c->prev_key = old.key;
    c->prev_volume = old.volume;
    unsigned next = c->note + 1u;
    if (!c->released && loops(c->sfx) && next == header(c->sfx, 3)) next = header(c->sfx, 2);
    else if (next >= c->end || next >= 32u || (!loops(c->sfx) && next >= notes_of(c->sfx))) {
        stop(c);
        return;
    }
    c->note = (uint8_t)next;
}

/* ---- music ---- */

static unsigned pattern_byte(int pattern, unsigned channel) { return byte(MUSIC_BASE + 4u * (unsigned)pattern + channel); }

/* the first channel that does not loop gives the length of the pattern */
static uint32_t pattern_length(int pattern)
{
    uint32_t looping = 0;
    for (unsigned i = 0; i < 4; i++) {
        const unsigned v = pattern_byte(pattern, i);
        if (v & 64) continue;
        const int sfx = (int)(v & 63);
        if (!loops(sfx)) return notes_of(sfx) * speed_of(sfx);
        if (!looping) looping = 32u * speed_of(sfx);
    }
    return looping;
}

static void music_stop(void)
{
    music.pattern = -1;
    for (int i = 0; i < 4; i++)
        if (channels[i].by_music) stop(&channels[i]);
}

static void music_pattern(int pattern)
{
    for (int i = 0; i < 4; i++)
        if (channels[i].by_music) stop(&channels[i]);
    music.length = pattern >= 0 && pattern < 64 ? pattern_length(pattern) : 0;
    if (!music.length) {
        music.pattern = -1;
        return;
    }
    music.pattern = (int16_t)pattern;
    music.ticks = 0;
    for (unsigned i = 0; i < 4; i++) {
        const unsigned v = pattern_byte(pattern, i);
        if (!(v & 64)) start(&channels[i], (int)(v & 63), 0, 32, 1);
    }
}

static void music_next(void)
{
    int p = music.pattern;
    if (pattern_byte(p, 2) & 128) {
        music_stop();
        return;
    }
    if (pattern_byte(p, 1) & 128) {
        while (p > 0 && !(pattern_byte(p, 0) & 128)) p--;
    } else p++;
    music.count++;
    music_pattern(p);
}

void p8_audio_music(int pattern, int fade_ms, int mask)
{
    /* samples of 22050 Hz over which the volume goes from end to end */
    const int32_t span = fade_ms > 0 ? (int32_t)((int64_t)fade_ms * 22050 / 1000) : 0;
    const int32_t change = span ? (int32_t)((ONE + (uint32_t)span - 1) / (uint32_t)span) : 0;
    if (pattern < 0) {
        if (change && music.pattern >= 0) music.fade = -change;
        else music_stop();
        return;
    }
    music_stop();
    music.mask = (uint8_t)(mask & 15);
    music.count = 0;
    music.elapsed = 0;
    music.volume = change ? 0 : (int32_t)ONE;
    music.fade = change;
    music_pattern(pattern);
}

/* ---- sfx ---- */

void p8_audio_sfx(int n, int channel, int from, int end)
{
    if (channel == -2) {
        for (int i = 0; i < 4; i++)
            if (channels[i].sfx == n) stop(&channels[i]);
        return;
    }
    if (channel > 3 || channel < -2) return;
    if (n == -1 || n == -2) {
        for (int i = 0; i < 4; i++) {
            if (channel >= 0 && i != channel) continue;
            if (n == -2) channels[i].released = 1;
            else stop(&channels[i]);
        }
        return;
    }
    if (n < 0 || n > 63) return;
    if (channel < 0) {
        const unsigned kept = music.pattern >= 0 ? music.mask : 0;
        for (int i = 0; i < 4 && channel < 0; i++)
            if (channels[i].sfx < 0 && !(kept >> i & 1)) channel = i;
        /* none idle: one that is not playing the music */
        for (int i = 0; i < 4 && channel < 0; i++)
            if (!channels[i].by_music && !(kept >> i & 1)) channel = i;
        if (channel < 0) return;
    }
    start(&channels[channel], n, from < 0 ? 0 : (unsigned)from, end < 0 ? 32 : (unsigned)end, 0);
}

int p8_audio_stat(int index)
{
    if (index >= 46 && index <= 56) index -= 30;
    if (index >= 16 && index <= 19) return channels[index - 16].sfx;
    if (index >= 20 && index <= 23) return channels[index - 20].sfx < 0 ? -1 : channels[index - 20].note;
    if (index == 24) return music.pattern;
    if (index == 25) return music.pattern < 0 ? 0 : music.count;
    if (index == 26) return music.pattern < 0 ? 0 : (int)music.ticks;
    if (index == 57) return music.pattern >= 0;
    return 0;
}

/* ---- synthesis ---- */

/* the twelve notes of the lowest octave, in 16.16 Hz; key 33 is 440 Hz */
static const uint32_t octave[12] = {
    4286441, 4541330, 4811374, 5097476, 5400589, 5721715,
    6061946, 6422340, 6804231, 7208832, 7637490, 8091643,
};

static uint32_t frequency(int key)
{
    if (key < 0) key = 0;
    if (key > 95) key = 95;
    unsigned o = 0;
    while (key >= 12) key -= 12, o++;
    return octave[key] << o;
}

/* a triangle of period 65536 between -32768 and 32767 */
static int32_t triangle(uint32_t p)
{
    p &= 65535u;
    return p < 32768u ? (int32_t)(2u * p) - 32768 : 98303 - (int32_t)(2u * p);
}

/* x / 3 rounded towards zero, for |x| <= 98304, without a division */
static inline int32_t third(int32_t x)
{
    uint32_t m = (uint32_t)(x < 0 ? -x : x), q = 0;
    if (m >= 49152u) m -= 49152u, q = 16384u;
    q += (m * 43691u) >> 17;
    return x < 0 ? -(int32_t)q : (int32_t)q;
}

/* Adds `n` samples of a waveform to the mix.  Always inlined with a constant
 * `wave`, so that each waveform has its own loop. */
static inline __attribute__((always_inline)) void mix_run(Channel *c, unsigned wave, int32_t *mix, unsigned n,
                                                          uint32_t increment, int32_t gain)
{
    const uint32_t increment2 = increment - increment / 110u;
    uint32_t phase = c->phase, phase2 = c->phase2, seed = noise_seed;
    int32_t noise = c->noise;
    uint32_t smooth = increment >> 13; /* noise: smoother for the lower notes */
    if (smooth > 4096u) smooth = 4096u;
    for (unsigned s = 0; s < n; s++) {
        const uint32_t p = phase >> 16;
        int32_t v;
        switch (wave) {
        case 0: v = triangle(p); break;
        case 1: /* tilted saw: up for seven eighths, then down */
            v = p < 57344u ? (int32_t)((p * 74898u) >> 16) - 32768 : 32767 - (int32_t)((p - 57344u) * 8u);
            break;
        case 2: v = (int32_t)p - 32768; break; /* saw */
        case 3: v = p < 32768u ? 32767 : -32768; break;
        case 4: v = p < 20480u ? 32767 : -32768; break; /* pulse */
        case 5: /* organ: two triangles a period, the second one smaller */
            v = p < 32768u ? triangle(2u * p) : triangle(2u * p) / 2;
            break;
        case 6: { /* noise */
            seed = seed * 1664525u + 1013904223u;
            const int32_t target = (int32_t)(seed >> 16) - 32768;
            noise += (target - noise) * (int32_t)smooth >> 12;
            v = noise / 2;
            break;
        }
        default: /* phaser: two triangles slightly apart */
            v = third(triangle(p) * 2 + triangle(phase2 >> 16));
            break;
        }
        mix[s] += (v * gain) >> 15;
        phase += increment;
        phase2 += increment2;
    }
    c->phase = phase;
    c->phase2 = phase2;
    c->noise = noise;
    noise_seed = seed;
}

static void mix_channel(Channel *c, unsigned wave, int32_t *mix, unsigned n, uint32_t increment, int32_t gain)
{
    switch (wave) {
    case 0: mix_run(c, 0, mix, n, increment, gain); break;
    case 1: mix_run(c, 1, mix, n, increment, gain); break;
    case 2: mix_run(c, 2, mix, n, increment, gain); break;
    case 3: mix_run(c, 3, mix, n, increment, gain); break;
    case 4: mix_run(c, 4, mix, n, increment, gain); break;
    case 5: mix_run(c, 5, mix, n, increment, gain); break;
    case 6: mix_run(c, 6, mix, n, increment, gain); break;
    default: mix_run(c, 7, mix, n, increment, gain); break;
    }
}

/* Phase added per output sample: (hertz << 16) / rate, in 32-bit divisions
 * when the rate allows (the Cortex-M0+ has no divider). */
static uint32_t phase_step(uint32_t f)
{
    if (sample_rate > 65535u) return (uint32_t)(((uint64_t)f << 16) / sample_rate);
    return (f / sample_rate << 16) + (f % sample_rate << 16) / sample_rate;
}

/* What a note gives over the next `samples` samples of the driver. */
static void sound(Channel *c, uint8_t *mix_wave, uint32_t *frequency_out, int32_t *volume_out)
{
    const Note note = note_of(c->sfx, c->note);
    const uint32_t speed = speed_of(c->sfx), length = speed * TICK;
    /* position in the note, 0..65535 */
    const uint32_t part = c->elapsed / length;
    uint32_t f = frequency(note.key);
    int32_t volume = note.volume << 8;
    unsigned wave = note.wave;

    switch (note.effect) {
    case 1: /* slide from the previous note */
        f = (uint32_t)((int64_t)frequency(c->prev_key)
                       + (((int64_t)f - frequency(c->prev_key)) * part >> 16));
        volume = (c->prev_volume << 8) + (int32_t)(((int64_t)(note.volume - c->prev_volume) * part) >> 8);
        break;
    case 2: { /* vibrato: 7.5 Hz, a quarter of a semitone up */
        /* age * 22291 / 1000, 65536 per period */
        const uint32_t beat = c->age / 1000u * 22291u + c->age % 1000u * 22291u / 1000u;
        f += (uint32_t)(((uint64_t)f * (uint32_t)(triangle(beat) + 32768)) * 954u >> 32);
        break;
    }
    case 3: f = (uint32_t)((uint64_t)f * (65535u - part) >> 16); break;
    case 4: volume = (int32_t)((int64_t)volume * part >> 16); break;
    case 5: volume = (int32_t)((int64_t)volume * (65535u - part) >> 16); break;
    case 6:
    case 7: { /* arpeggio over the group of four notes */
        uint32_t period = note.effect == 6 ? 4 : 8;
        if (speed <= 8) period /= 2;
        const unsigned i = (c->note & ~3u) + (c->age / (period * TICK) & 3u);
        f = frequency(note_of(c->sfx, i).key);
        break;
    }
    default: break;
    }

    if (note.custom) { /* the note plays one of the sfx 0..7, around key 24 */
        const int inst = (int)note.wave;
        if (c->inst != inst || c->inst_key != note.key) {
            c->inst = (int8_t)inst;
            c->inst_key = note.key;
            c->inst_note = 0;
            c->inst_elapsed = 0;
        }
        const Note part_note = note_of(inst, c->inst_note);
        int key = (int)part_note.key - 24;
        f = key >= 0 ? (uint32_t)((uint64_t)f * frequency(key) / octave[0])
                     : (uint32_t)((uint64_t)f * octave[0] / frequency(-key));
        volume = volume * part_note.volume / 5;
        wave = part_note.wave;
    } else c->inst = -1;

    *mix_wave = (uint8_t)wave;
    *frequency_out = f;
    *volume_out = volume;
}

static void advance(Channel *c, uint32_t time)
{
    const uint32_t length = speed_of(c->sfx) * TICK << 16;
    c->age += time >> 16;
    c->elapsed += time;
    if (c->inst >= 0) {
        const uint32_t part = speed_of(c->inst) * TICK << 16;
        c->inst_elapsed += time;
        while (c->inst_elapsed >= part) {
            c->inst_elapsed -= part;
            unsigned next = c->inst_note + 1u;
            if (loops(c->inst) && next == header(c->inst, 3)) next = header(c->inst, 2);
            c->inst_note = (uint8_t)(next < 32 ? next : 31);
        }
    }
    while (c->sfx >= 0 && c->elapsed >= length) {
        c->elapsed -= length;
        advance_note(c);
    }
}

static void advance_music(uint32_t time, uint32_t samples)
{
    if (music.pattern < 0) return;
    if (music.fade) {
        music.volume += music.fade * (int32_t)samples;
        if (music.volume >= (int32_t)ONE) music.volume = ONE, music.fade = 0;
        if (music.volume <= 0) {
            music_stop();
            return;
        }
    }
    music.elapsed += time;
    while (music.elapsed >= TICK << 16) {
        music.elapsed -= TICK << 16;
        if (++music.ticks >= music.length) {
            music_next();
            if (music.pattern < 0) return;
        }
    }
}

void p8_audio_render(uint8_t *buffer, unsigned n)
{
    while (n) {
        const unsigned block = n < BLOCK ? n : BLOCK;
        int32_t mix[BLOCK];
        memset(mix, 0, block * sizeof *mix);
        const uint32_t time = sample_step * block;
        for (int i = 0; i < 4; i++) {
            Channel *const c = &channels[i];
            if (c->sfx < 0) continue;
            uint8_t wave;
            uint32_t f;
            int32_t volume;
            sound(c, &wave, &f, &volume);
            if (c->by_music) volume = (int32_t)((int64_t)volume * music.volume >> 16);
            const uint32_t increment = phase_step(f);
            const int32_t gain = volume * AMPLITUDE; /* 8.8 */
            mix_channel(c, wave, mix, block, increment, gain);
            advance(c, time);
        }
        /* the sequencer after the channels, so that a new pattern starts whole */
        advance_music(time, block);
        for (unsigned s = 0; s < block; s++) {
            int32_t v = 128 + (mix[s] >> 8);
            buffer[s] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
        }
        buffer += block;
        n -= block;
    }
}

void p8_audio_set_rate(unsigned rate)
{
    sample_rate = rate ? rate : 22050;
    sample_step = (uint32_t)((22050ull << 16) / sample_rate);
}

void p8_audio_init(unsigned rate)
{
    p8_audio_set_rate(rate);
    memset(channels, 0, sizeof channels);
    for (int i = 0; i < 4; i++) stop(&channels[i]);
    memset(&music, 0, sizeof music);
    music.pattern = -1;
    noise_seed = 1;
}

void p8_audio_state_io(p8_state_fn io, void *ctx)
{
    io(channels, sizeof channels, ctx);
    io(&music, sizeof music, ctx);
    io(&noise_seed, sizeof noise_seed, ctx);
}
