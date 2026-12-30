/* Replays a Mega Drive audio journal (md_pc --ym-log) without the machine:
 * the YM2612, the PSG and the mixing pipe of md_audio_core.h, through the
 * parser of md_audio_replay.h.  Prints the audio hash the same run in the
 * machine reports, so a journal is proven to carry the whole sound:
 *
 *   md_audio_replay LOG [--wav FILE]
 *
 * Exit 1 on a parse or render error. */
#include "md_audio_replay.h"

static FILE *wav;
static uint32_t wav_frames;

static void wav_header(FILE *f, uint32_t frames) {
    const uint32_t bytes = frames * 4u;
    const uint8_t h[44] = {'R','I','F','F', (uint8_t)(bytes + 36u), (uint8_t)((bytes + 36u) >> 8),
        (uint8_t)((bytes + 36u) >> 16), (uint8_t)((bytes + 36u) >> 24), 'W','A','V','E',
        'f','m','t',' ', 16,0,0,0, 1,0, 2,0, 0x44,0xac,0,0, 0x10,0xb1,2,0,
        4,0, 16,0, 'd','a','t','a', (uint8_t)bytes, (uint8_t)(bytes >> 8),
        (uint8_t)(bytes >> 16), (uint8_t)(bytes >> 24)};
    fseek(f, 0, SEEK_SET);
    fwrite(h, 1, sizeof h, f);
}

static void sink(void *user, const int16_t *stereo, size_t frames) {
    (void)user;
    if (wav) { fwrite(stereo, 2 * sizeof *stereo, frames, wav); wav_frames += (uint32_t)frames; }
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: md_audio_replay LOG [--wav FILE]\n"); return 2; }
    const char *log = NULL, *wav_path = NULL;
    for (int i = 2; i < argc; ++i) {
        if (!strcmp(argv[i], "--wav") && i + 1 < argc) wav_path = argv[++i];
        else { fprintf(stderr, "unknown argument %s\n", argv[i]); return 2; }
    }
    MdAudioJournal j;
    char err[256];
    if (md_audio_journal_parse(&j, argv[1], err, sizeof err)) {
        fprintf(stderr, "%s: %s\n", argv[1], err);
        return 1;
    }
    /* events past the machine's last sample cannot exist: its clock stops there */
    for (size_t e = 0; e < j.events; ++e)
        if (j.event[e].sample > j.samples) {
            fprintf(stderr, "%s: event at sample %llu is past the trailer (%llu)\n", argv[1],
                (unsigned long long)j.event[e].sample, (unsigned long long)j.samples);
            return 1;
        }
    if (wav_path) {
        wav = fopen(wav_path, "wb+");
        if (!wav) { perror(wav_path); return 1; }
        wav_header(wav, 0);
    }
    const uint32_t hash = md_audio_journal_render(&j, sink, NULL);
    if (wav) { wav_header(wav, wav_frames); if (fclose(wav)) return 1; }
    printf("journal=%s events=%zu samples=%llu pal=%d wav_frames=%u audio_hash=%08x\n",
        argv[1], j.events, (unsigned long long)j.samples, j.pal, wav_frames, hash);
    free(j.event);
    return 0;
}
