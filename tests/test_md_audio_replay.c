/* The audio journal (--ym-log) replays to the machine's samples byte for
 * byte: random schedules of YM2612 and PSG writes and Z80 reset-line
 * toggles, driven through the machine's sound access points at controlled
 * master-clock times, captured through the same log callbacks the harness
 * installs, then parsed and rendered by the replayer (md_audio_replay.h)
 * with no machine.  NTSC and PAL passes: the audio hash and the whole PCM
 * must be identical. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "md_full.h"
#include "md_audio_replay.h"

static uint8_t rom[512];
const uint8_t *md_rom = rom;
uint32_t md_rom_size = sizeof rom;

static int failures;
static void check(const char *what, long got, long want, int line) {
    if (got == want) return;
    printf("FAIL line %d: %s: got %ld, want %ld\n", line, what, got, want);
    failures++;
}

static uint32_t rng_state;
static uint32_t rnd(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    return rng_state;
}

static void ym_log(void *user, uint64_t sample, unsigned bank, uint8_t reg, uint8_t value) {
    md_audio_journal_ym((FILE *)user, sample, bank, reg, value);
}
static void snd_log(void *user, uint64_t sample, unsigned kind, uint8_t value) {
    if (kind == MD_SND_LOG_PSG) md_audio_journal_psg((FILE *)user, sample, value);
    else md_audio_journal_reset((FILE *)user, sample);
}

enum { EV_YM, EV_PSG, EV_START, EV_STOP };
typedef struct { uint64_t at; uint8_t kind, bank, reg, value; } Ev;

/* The YM registers the schedule walks: LFO/timers/key/DAC then the
 * operator, frequency and panning spaces of both parts. */
static const uint8_t ym_regs[] = {
    0x22, 0x24, 0x25, 0x26, 0x27, 0x28, 0x2a, 0x2b,
    0x30, 0x38, 0x40, 0x48, 0x50, 0x58, 0x60, 0x68, 0x70, 0x78, 0x80, 0x88, 0x90, 0x98,
    0xa0, 0xa4, 0xa8, 0xac, 0xb0, 0xb4,
};

static void push(Ev **v, size_t *n, size_t *cap, uint64_t at, int kind, unsigned bank, unsigned reg, unsigned value) {
    if (*n == *cap) {
        *cap = *cap ? *cap * 2u : 1024u;
        *v = (Ev *)realloc(*v, *cap * sizeof **v);
    }
    (*v)[(*n)++] = (Ev){at, (uint8_t)kind, (uint8_t)bank, (uint8_t)reg, (uint8_t)value};
}

typedef struct { int16_t *s; size_t frames, cap; } Pcm;
static void pcm_push(Pcm *p, const int16_t *stereo, size_t frames) {
    if (p->frames + frames > p->cap) {
        p->cap = p->cap ? p->cap * 2u : 65536u;
        while (p->frames + frames > p->cap) p->cap *= 2u;
        p->s = (int16_t *)realloc(p->s, p->cap * 2u * sizeof *p->s);
    }
    memcpy(p->s + p->frames * 2u, stereo, frames * 2u * sizeof *stereo);
    p->frames += frames;
}
static void replay_sink(void *user, const int16_t *stereo, size_t frames) { pcm_push((Pcm *)user, stereo, frames); }

static void one_run(int pal, uint32_t seed) {
    rng_state = seed;
    MdFull *m = (MdFull *)calloc(1, sizeof *m);
    m->mul_fixed = (uint8_t)(pal ? MD_PAL : 0);
    md_full_audio_reset(m);

    char path[] = "/tmp/md_audio_replay_test_XXXXXX";
    const int fd = mkstemp(path);
    FILE *log = fdopen(fd, "w");
    md_audio_journal_header(log, pal);
    m->ym_log = ym_log;
    m->snd_log = snd_log;
    m->ym_log_user = log;
    m->snd_log_user = log;

    /* the schedule: monotonic master-clock times, mostly chip writes,
     * sometimes a Z80 reset-line toggle (a stop only after a start) */
    Ev *ev = NULL;
    size_t n = 0, cap = 0;
    unsigned reset = 0;
    uint64_t t = 500000u + rnd() % 100000u;
    for (unsigned k = 0; k < 4000; ++k) {
        t += 1000u + rnd() % 40000u;
        const uint32_t pick = rnd() % 100u;
        if (pick < 45) push(&ev, &n, &cap, t, EV_PSG, 0, 0, rnd() % 256u);
        else if (pick < 95) push(&ev, &n, &cap, t, EV_YM, rnd() & 1u, ym_regs[rnd() % sizeof ym_regs], rnd() % 256u);
        else if (reset) { push(&ev, &n, &cap, t, EV_STOP, 0, 0, 0); reset = 0; }
        else { push(&ev, &n, &cap, t, EV_START, 0, 0, 0); reset = 1; }
    }

    /* drive the machine: each event at its own master-clock instant, the
     * emitted frames drained as they appear */
    Pcm machine = {0};
    const uint32_t fm = md_frame_lines(m) * 3420u;
    for (size_t k = 0; k < n; ++k) {
        const uint64_t t7 = ev[k].at - ev[k].at % 7u;
        m->frames = (uint32_t)(t7 / fm);
        m->frame_cycles = (uint32_t)((t7 % fm) / 7u);
        switch (ev[k].kind) {
        case EV_YM:
            md_full_sound_write(m, 0x4000u + 2u * ev[k].bank, ev[k].reg);
            md_full_sound_write(m, 0x4001u + 2u * ev[k].bank, ev[k].value);
            break;
        case EV_PSG:
            md_full_sound_write(m, 0x7f11u, ev[k].value);
            break;
        case EV_START: md_full_sound_control(m, 1, 1); break;
        case EV_STOP: md_full_sound_control(m, 1, 0); break;
        }
        int16_t tmp[2 * 4096];
        unsigned got;
        while ((got = md_full_audio_read(m, tmp, 4096))) pcm_push(&machine, tmp, got);
    }
    /* the frame boundary the machine always ends a run on */
    m->frames = (uint32_t)(t / fm) + 1u;
    m->frame_cycles = 0;
    md_full_sound_frame(m);
    {
        int16_t tmp[2 * 4096];
        unsigned got;
        while ((got = md_full_audio_read(m, tmp, 4096))) pcm_push(&machine, tmp, got);
    }
    md_audio_journal_trailer(log, m->audio.time / MD_FM_SPAN);
    fclose(log);

    /* replay: parse the journal, render without a machine */
    MdAudioJournal j;
    char err[256];
    if (md_audio_journal_parse(&j, path, err, sizeof err)) {
        printf("FAIL pal=%d seed=%u: %s\n", pal, seed, err);
        ++failures;
        free(ev);
        free(machine.s);
        free(m);
        remove(path);
        return;
    }
    Pcm replay = {0};
    const uint32_t hash = md_audio_journal_render(&j, replay_sink, &replay);
    free(ev);
    remove(path);
    check("pal/seed hash", (long)hash, (long)m->audio.hash, __LINE__);
    check("pal/seed frames", (long)replay.frames, (long)machine.frames, __LINE__);
    if (replay.frames == machine.frames && machine.frames &&
        memcmp(replay.s, machine.s, machine.frames * 2u * sizeof *machine.s))
        { printf("FAIL pal=%d seed=%u: PCM differs\n", pal, seed); ++failures; }
    printf("pal=%d seed=%u: %zu events, %llu samples, %zu frames, hash %08x\n",
        pal, seed, j.events, (unsigned long long)j.samples, replay.frames, hash);
    free(machine.s);
    free(replay.s);
    free(j.event);
    free(m);
}

int main(void) {
    one_run(0, 1);
    one_run(0, 2);
    one_run(1, 3);
    if (failures) printf("%d failure(s)\n", failures);
    else printf("md audio replay: machine and journal identical\n");
    return failures != 0;
}
