#ifndef M0BOY_MD_AUDIO_REPLAY_H
#define M0BOY_MD_AUDIO_REPLAY_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "md_audio_core.h"
#include "md_chip.h"

/* Replays a --ym-log journal (md_full_pc.c) without the machine: the
 * YM2612, the PSG and the pipe of md_audio_core.h, every event applied at
 * the FM sample the machine had reached when it logged it — a write dated k
 * precedes sample k, so samples 0..k-1 are done and the event changes k and
 * after.  The journal is self-sufficient: the header carries PAL or NTSC,
 * the `samples` trailer the number of FM samples the machine produced (the
 * resampled output's length follows from it).
 *
 *   # md audio log pal=0    header, always first
 *   100 0 2a 80             YM2612 write (sample bank register value)
 *   100 p 3f                PSG write
 *   150 r                   YM2612 reset (the Z80 reset line)
 *   samples 53267           trailer, always last */

enum { MD_JOURNAL_YM, MD_JOURNAL_PSG, MD_JOURNAL_RESET };

typedef struct {
    uint64_t sample;   /* the FM sample the event precedes */
    uint8_t kind, bank, reg, value;
} MdAudioJournalEvent;

typedef struct {
    MdAudioJournalEvent *event;
    size_t events, cap;
    int pal;                /* -1 when the journal has no header */
    uint64_t samples;       /* 0 when the journal has no trailer */
} MdAudioJournal;

/* Reads the journal file.  Returns 0, or -1 with the reason in err. */
static int md_audio_journal_parse(MdAudioJournal *j, const char *path, char *err, size_t errcap) {
    memset(j, 0, sizeof *j);
    j->pal = -1;
    FILE *f = fopen(path, "r");
    if (!f) { snprintf(err, errcap, "cannot open %s", path); return -1; }
    char line[256];
    uint64_t line_no = 0, last_sample = 0;
    int have_sample = 0;
    while (fgets(line, sizeof line, f)) {
        ++line_no;
        unsigned pal, bank, reg, value;
        uint64_t sample;
        if (line[0] == '#') {
            if (sscanf(line, "# md audio log pal=%u", &pal) == 1) j->pal = (int)pal;
            continue;
        }
        if (sscanf(line, "samples %llu", (unsigned long long *)&sample) == 1) { j->samples = sample; continue; }
        if (sscanf(line, "%llu %u %x %x", (unsigned long long *)&sample, &bank, &reg, &value) == 4) {
            if (j->events == j->cap) {
                j->cap = j->cap ? j->cap * 2u : 4096u;
                MdAudioJournalEvent *r = (MdAudioJournalEvent *)realloc(j->event, j->cap * sizeof *j->event);
                if (!r) { fclose(f); snprintf(err, errcap, "line %llu: out of memory", (unsigned long long)line_no); return -1; }
                j->event = r;
            }
            MdAudioJournalEvent *e = &j->event[j->events++];
            *e = (MdAudioJournalEvent){sample, MD_JOURNAL_YM, (uint8_t)bank, (uint8_t)reg, (uint8_t)value};
        } else if (sscanf(line, "%llu p %x", (unsigned long long *)&sample, &value) == 2) {
            if (j->events == j->cap) {
                j->cap = j->cap ? j->cap * 2u : 4096u;
                MdAudioJournalEvent *r = (MdAudioJournalEvent *)realloc(j->event, j->cap * sizeof *j->event);
                if (!r) { fclose(f); snprintf(err, errcap, "line %llu: out of memory", (unsigned long long)line_no); return -1; }
                j->event = r;
            }
            MdAudioJournalEvent *e = &j->event[j->events++];
            *e = (MdAudioJournalEvent){sample, MD_JOURNAL_PSG, 0, 0, (uint8_t)value};
        } else if (sscanf(line, "%llu r", (unsigned long long *)&sample) == 1) {
            if (j->events == j->cap) {
                j->cap = j->cap ? j->cap * 2u : 4096u;
                MdAudioJournalEvent *r = (MdAudioJournalEvent *)realloc(j->event, j->cap * sizeof *j->event);
                if (!r) { fclose(f); snprintf(err, errcap, "line %llu: out of memory", (unsigned long long)line_no); return -1; }
                j->event = r;
            }
            MdAudioJournalEvent *e = &j->event[j->events++];
            *e = (MdAudioJournalEvent){sample, MD_JOURNAL_RESET, 0, 0, 0};
        } else if (strspn(line, " \t\r\n") == strlen(line)) {
            continue;   /* a blank line */
        } else {
            fclose(f);
            snprintf(err, errcap, "line %llu: unrecognized", (unsigned long long)line_no);
            return -1;
        }
        /* the machine's dates never go back (its clock is monotonic) */
        if (have_sample && sample < last_sample) {
            fclose(f);
            snprintf(err, errcap, "line %llu: sample %llu precedes %llu", (unsigned long long)line_no,
                (unsigned long long)sample, (unsigned long long)last_sample);
            return -1;
        }
        last_sample = sample;
        have_sample = 1;
    }
    const int bad = ferror(f);
    fclose(f);
    if (bad) { snprintf(err, errcap, "read error"); return -1; }
    if (j->pal < 0) { snprintf(err, errcap, "no header: not written by --ym-log"); return -1; }
    if (!j->samples) { snprintf(err, errcap, "no samples trailer: not written by --ym-log"); return -1; }
    return 0;
}

typedef void (*MdAudioSink)(void *user, const int16_t *stereo, size_t frames);

/* Renders the whole journal: chips reset as at power-on, then samples 0 to
 * samples-1 with the events dated k applied before sample k — the YM writes
 * through the chip (md_chip.h), the same dated-write queue the machine
 * feeds.  Every frame goes to sink as soon as it leaves the pipe's ring.
 * Returns the same audio hash the machine accumulates. */
static uint32_t md_audio_journal_render(const MdAudioJournal *j, MdAudioSink sink, void *user) {
    MdAudioPipe pipe;
    md_audio_pipe_reset(&pipe, j->pal);
    MdChip chip;
    md_chip_reset(&chip);
    MdPsg psg;
    md_psg_reset(&psg);
    size_t e = 0;
    for (uint64_t k = 0; k < j->samples; ++k) {
        while (e < j->events && j->event[e].sample == k) {
            const MdAudioJournalEvent *ev = &j->event[e++];
            if (ev->kind == MD_JOURNAL_YM) md_chip_write(&chip, k, ev->bank, ev->reg, ev->value);
            else if (ev->kind == MD_JOURNAL_PSG) md_psg_write(&psg, ev->value);
            else md_chip_ym_reset(&chip, k);   /* the Z80 reset line: the machine's path */
        }
        int fm[2];
        md_chip_render(&chip, 1, fm);
        md_audio_pipe_sample_fm(&pipe, fm[0], fm[1], &psg, md_audio_hz(j->pal));
        if (pipe.frames && sink) {
            sink(user, pipe.out, pipe.frames);
            pipe.frames = 0;
        }
    }
    return pipe.hash;
}

#endif
