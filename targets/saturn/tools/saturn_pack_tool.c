/* saturn_pack: a disc in one compressed file, or a player with its disc inside (docs: targets/saturn/LIVRAISON.fr.md). */
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifndef _WIN32
#include <unistd.h>
#endif
#include <zstd.h>
#include "saturn_image.h"
#include "saturn_pack.h"
#ifdef SATURN_OPUS
#if __has_include(<opus.h>)
#include <opus.h>
#else
#include <opus/opus.h>
#endif
#endif

typedef struct {
    SaturnPackTrack t;
    const uint8_t *raw;
    uint8_t **part;       /* the compressed chunks */
    uint32_t *part_size;
} Track;
static Track tracks[99];
static unsigned count;
static int level = 19, bitrate = 128000;

/* The jobs: one chunk of a zstd track, or one whole Opus track (an encoder goes from packet to packet). */
typedef struct { unsigned track, chunk; } Job;
static Job *jobs;
static unsigned job_count;
static atomic_uint next_job;
static atomic_int failed;

static int keep(Track *t, unsigned chunk, const void *bytes, size_t size)
{
    t->part[chunk] = malloc(size);
    if (!t->part[chunk]) return 0;
    memcpy(t->part[chunk], bytes, size);
    t->part_size[chunk] = (uint32_t)size;
    return 1;
}

static size_t plain_chunk(const Track *t, unsigned chunk, uint8_t *out)
{
    const unsigned first = chunk * SATURN_PACK_CHUNK, left = t->t.sectors - first, n = left < SATURN_PACK_CHUNK ? left : SATURN_PACK_CHUNK;
    const uint8_t *raw = t->raw + (size_t)first * SATURN_RAW;
    if (t->t.kind == SATURN_PACK_PCM) {
        const size_t samples = (size_t)n * SATURN_CDDA_SAMPLES;
        unsigned last[2] = {0, 0};
        for (size_t i = 0; i < samples; i++)
            for (unsigned c = 0; c < 2; c++) {
                const unsigned v = raw[i * 4 + c * 2] | raw[i * 4 + c * 2 + 1] << 8, d = v - last[c];
                out[c * 2 * samples + i] = (uint8_t)d;
                out[(c * 2 + 1) * samples + i] = (uint8_t)(d >> 8);
                last[c] = v;
            }
        return samples * 4;
    }
    size_t at = n;
    for (unsigned i = 0; i < n; i++) {
        out[i] = (uint8_t)saturn_sector_reduce(raw + (size_t)i * SATURN_RAW, t->t.fad + first + i, out + at);
        at += saturn_sector_size(out[i]);
    }
    return at;
}

#ifdef SATURN_OPUS
static int encode_opus(Track *t)
{
    int status;
    OpusEncoder *e = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &status);
    if (!e) return 0;
    opus_encoder_ctl(e, OPUS_SET_BITRATE(bitrate));
    opus_encoder_ctl(e, OPUS_SET_COMPLEXITY(10));
    int good = 1;
    const uint64_t samples = (uint64_t)t->t.sectors * SATURN_CDDA_SAMPLES;
    for (unsigned k = 0; good && k < t->t.chunks; k++) {
        int16_t pcm[SATURN_OPUS_FRAME * 2] = {0};
        uint8_t packet[4000];
        for (unsigned i = 0; i < SATURN_OPUS_FRAME; i++) {
            const uint64_t at = (uint64_t)k * SATURN_OPUS_FRAME + i;
            if (at >= samples) break;
            for (unsigned c = 0; c < 2; c++) pcm[i * 2 + c] = (int16_t)(t->raw[at * 4 + c * 2] | t->raw[at * 4 + c * 2 + 1] << 8);
        }
        const int size = opus_encode(e, pcm, SATURN_OPUS_FRAME, packet, sizeof packet);
        good = size > 0 && keep(t, k, packet, (size_t)size);
    }
    opus_encoder_destroy(e);
    return good;
}
#endif

static void *work(void *unused)
{
    enum { PLAIN = SATURN_PACK_CHUNK * (1 + SATURN_RAW) };
    const size_t bound = ZSTD_compressBound(PLAIN);
    uint8_t *plain = malloc(PLAIN), *out = malloc(bound);
    ZSTD_CCtx *zstd = ZSTD_createCCtx();
    (void)unused;
    if (!plain || !out || !zstd) failed = 1;
    while (!failed) {
        const unsigned j = atomic_fetch_add(&next_job, 1);
        if (j >= job_count) break;
        Track *t = &tracks[jobs[j].track];
#ifdef SATURN_OPUS
        if (t->t.kind == SATURN_PACK_OPUS) { if (!encode_opus(t)) failed = 1; continue; }
#endif
        const size_t size = ZSTD_compressCCtx(zstd, out, bound, plain, plain_chunk(t, jobs[j].chunk, plain), level);
        if (ZSTD_isError(size) || !keep(t, jobs[j].chunk, out, size)) failed = 1;
    }
    ZSTD_freeCCtx(zstd);
    free(plain);
    free(out);
    return NULL;
}

/* The backing file of each track, whatever the disc came from. */
static int split(const SaturnImage *image, int audio_kind, uint32_t *lead_out)
{
    const SaturnToc *toc = &image->toc;
    const int plain_iso = image->sector_size == 2048;   /* a CUE over an ISO: its sectors get their header and codes back */
    if ((image->sector_size != SATURN_RAW && !plain_iso) || !toc->count) { fprintf(stderr, "saturn_pack: a CUE, a CHD or a pack is needed\n"); return 0; }
    count = toc->count;
    *lead_out = toc->lead_out;
    const int shared = toc->audio[0].sectors != 0;   /* one BIN for every track */
    for (unsigned i = 0; i < count; i++) {
        Track *t = &tracks[i];
        const uint32_t index1 = toc->track[i] & 0xffffffu;
        t->t.track = toc->track[i];
        t->t.kind = toc->track[i] >> 24 & 0x40u ? SATURN_PACK_DATA : (uint32_t)audio_kind;
        if (t->t.kind == SATURN_PACK_DATA && i > 1) { fprintf(stderr, "saturn_pack: data track %u: only tracks 1 and 2 hold data\n", i + 1); return 0; }
        if (shared || t->t.kind != SATURN_PACK_DATA) {
            t->t.fad = toc->audio[i].fad;
            t->t.sectors = toc->audio[i].sectors;
            t->raw = shared ? image->disc + (size_t)(toc->audio[i].fad - toc->audio[0].fad) * SATURN_RAW : toc->audio[i].raw;
            if (shared) t->raw = toc->audio[i].raw ? toc->audio[i].raw : t->raw;
        } else if (!i) {
            t->t.fad = index1;
            t->t.sectors = (uint32_t)(image->disc_size / image->sector_size);
            t->raw = image->disc;
            if (plain_iso) {
                uint8_t *raw = malloc((size_t)t->t.sectors * SATURN_RAW);
                for (uint32_t k = 0; raw && k < t->t.sectors; k++)
                    saturn_sector_rebuild(SATURN_SECTOR_MODE1, image->disc + (size_t)k * 2048, index1 + k, raw + (size_t)k * SATURN_RAW, 1);
                t->raw = raw;   /* kept until the end of the run */
            }
        } else {
            t->t.fad = index1 - toc->mode2_index;
            t->t.sectors = (uint32_t)(toc->mode2_size / SATURN_RAW);
            t->raw = toc->mode2_bin;
        }
        if (!t->raw || !t->t.sectors) { fprintf(stderr, "saturn_pack: track %u cannot be read\n", i + 1); return 0; }
        t->t.chunks = (t->t.sectors + SATURN_PACK_CHUNK - 1) / SATURN_PACK_CHUNK;
#ifdef SATURN_OPUS
        if (t->t.kind == SATURN_PACK_OPUS) {
            int status, ahead = 0;
            OpusEncoder *e = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &status);
            if (!e || opus_encoder_ctl(e, OPUS_GET_LOOKAHEAD(&ahead))) return 0;
            opus_encoder_destroy(e);
            t->t.skip = (uint32_t)ahead;
            t->t.chunks = (uint32_t)(((uint64_t)t->t.sectors * SATURN_CDDA_SAMPLES + t->t.skip + SATURN_OPUS_FRAME - 1) / SATURN_OPUS_FRAME);
        }
#endif
        t->part = calloc(t->t.chunks, sizeof *t->part);
        t->part_size = calloc(t->t.chunks, sizeof *t->part_size);
        if (!t->part || !t->part_size) return 0;
    }
    return 1;
}

static int compress_all(void)
{
    unsigned total = 0, threads = 4;
    for (unsigned i = 0; i < count; i++) total += tracks[i].t.kind == SATURN_PACK_OPUS ? 1 : tracks[i].t.chunks;
    jobs = malloc(total * sizeof *jobs);
    if (!jobs) return 0;
    for (unsigned i = 0; i < count; i++)   /* the long jobs first */
        if (tracks[i].t.kind == SATURN_PACK_OPUS) jobs[job_count++] = (Job){ i, 0 };
    for (unsigned i = 0; i < count; i++)
        for (unsigned c = 0; tracks[i].t.kind != SATURN_PACK_OPUS && c < tracks[i].t.chunks; c++) jobs[job_count++] = (Job){ i, c };
#ifdef _SC_NPROCESSORS_ONLN
    const long cores = sysconf(_SC_NPROCESSORS_ONLN);
    if (cores > 1) threads = cores < 64 ? (unsigned)cores : 64;
#endif
    pthread_t thread[64];
    unsigned started = 0;
    while (started < threads && !pthread_create(&thread[started], NULL, work, NULL)) started++;
    if (!started) work(NULL);
    while (started) pthread_join(thread[--started], NULL);
    return !failed;
}

static int copy_player(const char *player, FILE *out)
{
    FILE *in = fopen(player, "rb");
    SaturnPackFooter foot;
    if (!in) { perror(player); return 0; }
    fseek(in, 0, SEEK_END);
    long long left = ftell(in);
    if (left > (long long)sizeof foot && !fseek(in, (long)(left - (long long)sizeof foot), SEEK_SET) && fread(&foot, sizeof foot, 1, in) == 1 &&
        !memcmp(foot.magic, "SATPKEND", 8) && foot.size < (uint64_t)left) left -= (long long)(sizeof foot + foot.size);   /* the disc it had */
    rewind(in);
    static char buffer[1 << 16];
    while (left > 0) {
        const size_t n = left < (long long)sizeof buffer ? (size_t)left : sizeof buffer;
        if (fread(buffer, 1, n, in) != n || fwrite(buffer, 1, n, out) != n) break;
        left -= (long long)n;
    }
    fclose(in);
    return !left;
}

static int write_pack(const char *path, const char *player, uint32_t lead_out)
{
    FILE *out = fopen(path, "wb");
    if (!out) { perror(path); return 0; }
    int good = !player || copy_player(player, out);
    SaturnPackHeader h = { .magic = "SATPACK1", .count = count, .lead_out = lead_out };
    uint64_t at = sizeof h + count * sizeof(SaturnPackTrack);
    for (unsigned i = 0; i < count; i++) { tracks[i].t.table = at; at += (tracks[i].t.chunks + (uint64_t)1) * 8; }
    const uint64_t data = at;
    for (unsigned i = 0; i < count; i++) for (unsigned c = 0; c < tracks[i].t.chunks; c++) at += tracks[i].part_size[c];
    h.size = at;
    good = good && fwrite(&h, sizeof h, 1, out) == 1;
    for (unsigned i = 0; i < count; i++) good = good && fwrite(&tracks[i].t, sizeof tracks[i].t, 1, out) == 1;
    at = data;
    for (unsigned i = 0; i < count; i++)
        for (unsigned c = 0; c <= tracks[i].t.chunks; c++) {
            good = good && fwrite(&at, sizeof at, 1, out) == 1;
            if (c < tracks[i].t.chunks) at += tracks[i].part_size[c];
        }
    for (unsigned i = 0; i < count; i++) {
        uint64_t size = 0;
        for (unsigned c = 0; c < tracks[i].t.chunks; c++) {
            good = good && fwrite(tracks[i].part[c], 1, tracks[i].part_size[c], out) == tracks[i].part_size[c];
            size += tracks[i].part_size[c];
        }
        static const char *const kind[] = { "data, zstd", "audio, zstd", "audio, Opus" };
        printf("track %2u  %-11s  %9llu -> %9llu bytes\n", i + 1, kind[tracks[i].t.kind],
               (unsigned long long)tracks[i].t.sectors * SATURN_RAW, (unsigned long long)size);
    }
    if (player) {
        const SaturnPackFooter foot = { h.size, "SATPKEND" };
        good = good && fwrite(&foot, sizeof foot, 1, out) == 1;
    }
    if (fclose(out)) good = 0;
    if (!good) { fprintf(stderr, "saturn_pack: cannot write %s\n", path); return 0; }
#ifndef _WIN32
    if (player) chmod(path, 0755);
#endif
    printf("%s: %llu bytes\n", path, (unsigned long long)h.size);
    return 1;
}

/* The pack in `path`, alone or at the end of a player, as it stands. */
static uint8_t *read_pack(const char *path, size_t *size)
{
    FILE *in = fopen(path, "rb");
    SaturnPackHeader h;
    SaturnPackFooter foot;
    uint8_t *pack = NULL;
    if (!in) { perror(path); return NULL; }
    long at = 0;
    int found = fread(&h, sizeof h, 1, in) == 1 && !memcmp(h.magic, "SATPACK1", 8);
    if (!found && !fseek(in, -(long)sizeof foot, SEEK_END) && (at = ftell(in)) > 0 && fread(&foot, sizeof foot, 1, in) == 1 &&
        !memcmp(foot.magic, "SATPKEND", 8) && foot.size < (uint64_t)at) {
        at -= (long)foot.size;
        found = !fseek(in, at, SEEK_SET) && fread(&h, sizeof h, 1, in) == 1 && !memcmp(h.magic, "SATPACK1", 8) && h.size == foot.size;
    }
    if (found && h.size == (size_t)h.size && (pack = malloc((size_t)h.size)) &&
        (fseek(in, at, SEEK_SET) || fread(pack, 1, (size_t)h.size, in) != h.size)) { free(pack); pack = NULL; }
    fclose(in);
    if (pack) *size = (size_t)h.size;
    else fprintf(stderr, "%s: the pack cannot be read\n", path);
    return pack;
}

/* A pack that is already made: into a player, or out of one.  Nothing is compressed again. */
static int move_pack(const char *from, const char *to, const char *player)
{
    size_t size = 0, again = 0;
    uint8_t *pack = read_pack(from, &size), *copy = NULL;
    FILE *out = pack ? fopen(to, "wb") : NULL;
    if (pack && !out) perror(to);
    int good = out && (!player || copy_player(player, out)) && fwrite(pack, 1, size, out) == size;
    if (good && player) {
        const SaturnPackFooter foot = { size, "SATPKEND" };
        good = fwrite(&foot, sizeof foot, 1, out) == 1;
    }
    if (out && fclose(out)) good = 0;
    good = good && (copy = read_pack(to, &again)) && again == size && !memcmp(pack, copy, size);
    free(pack);
    free(copy);
    if (!good) { fprintf(stderr, "saturn_pack: cannot write %s\n", to); return 0; }
#ifndef _WIN32
    if (player) chmod(to, 0755);
#endif
    printf("%s: the pack of %s, %llu bytes, verified\n", to, from, (unsigned long long)size);
    return 1;
}

/* Every sector of a pack against the disc it came from; Opus tracks are only decoded, and their error printed. */
static int verify(const char *path)
{
    SaturnImage image;
    char error[256];
    if (!saturn_image_open(&image, path, 0, 0, error, sizeof error)) { fprintf(stderr, "%s\n", error); return 0; }
    saturn_pack_exact(image.toc.pack);
    unsigned bad = 0;
    for (unsigned i = 0; i < count; i++) {
        const Track *t = &tracks[i];
        double noise = 0, signal = 0;
        for (uint32_t k = 0; k < t->t.sectors; k++) {
            const uint8_t *raw = t->raw + (size_t)k * SATURN_RAW;
            if (t->t.kind == SATURN_PACK_DATA) {
                const uint8_t *got = (i ? image.toc.mode2_bin : image.disc) + (size_t)k * SATURN_RAW;
                saturn_disc_need(&image.toc, got, SATURN_RAW);
                if (memcmp(got, raw, SATURN_RAW)) bad++;
                continue;
            }
            int16_t pcm[SATURN_CDDA_SAMPLES * 2];
            if (!saturn_cdda_sector(&image.toc, t->t.fad + k, pcm)) { bad++; continue; }
            for (unsigned n = 0; n < SATURN_CDDA_SAMPLES * 2; n++) {
                const double want = (int16_t)(raw[n * 2] | raw[n * 2 + 1] << 8), off = pcm[n] - want;
                noise += off * off;
                signal += want * want;
                if (off && t->t.kind == SATURN_PACK_PCM) { bad++; break; }
            }
        }
        if (t->t.kind == SATURN_PACK_OPUS) printf("track %2u  error at %.1f %% of the signal's energy\n", i + 1, signal ? 100 * noise / signal : 0.0);
    }
    saturn_image_close(&image);
    printf("verified: %u wrong sectors\n", bad);
    return !bad;
}

static void msf(FILE *out, const char *what, uint32_t sectors)
{
    fprintf(out, "    %s %02u:%02u:%02u\n", what, sectors / 4500, sectors / 75 % 60, sectors % 75);
}

/* Back to a CUE and one BIN per track. */
static int unpack(const char *path, const char *dir)
{
    SaturnImage image;
    char error[256], name[4096];
    if (!saturn_image_open(&image, path, 0, 0, error, sizeof error)) { fprintf(stderr, "%s\n", error); return 0; }
    if (!image.toc.pack) { fprintf(stderr, "%s: not a pack\n", path); return 0; }
    saturn_pack_exact(image.toc.pack);
    const SaturnToc *toc = &image.toc;
    snprintf(name, sizeof name, "%s/disc.cue", dir);
    FILE *cue = fopen(name, "w");
    if (!cue) { perror(name); return 0; }
    uint32_t end = 150;
    int good = 1;
    for (unsigned i = 0; good && i < toc->count; i++) {
        SaturnPackTrack t;
        const uint8_t *raw = i == 0 ? image.disc : i == 1 ? toc->mode2_bin : NULL;
        saturn_pack_track(toc->pack, i, &t);
        snprintf(name, sizeof name, "%s/track%02u.bin", dir, i + 1);
        FILE *bin = fopen(name, "wb");
        if (!bin) { perror(name); good = 0; break; }
        for (uint32_t k = 0; good && k < t.sectors; k++) {
            int16_t pcm[SATURN_CDDA_SAMPLES * 2];
            uint8_t bytes[SATURN_RAW];
            const uint8_t *from = bytes;
            if (t.kind == SATURN_PACK_DATA) saturn_disc_need(toc, from = raw + (size_t)k * SATURN_RAW, SATURN_RAW);
            else {
                good = saturn_cdda_sector(toc, t.fad + k, pcm);
                for (unsigned n = 0; n < SATURN_CDDA_SAMPLES * 2; n++) { bytes[n * 2] = (uint8_t)pcm[n]; bytes[n * 2 + 1] = (uint8_t)((uint16_t)pcm[n] >> 8); }
            }
            good = good && fwrite(from, 1, SATURN_RAW, bin) == SATURN_RAW;
        }
        if (fclose(bin)) good = 0;
        const uint32_t index = (t.track & 0xffffffu) - t.fad;
        fprintf(cue, "FILE \"track%02u.bin\" BINARY\n  TRACK %02u %s\n", i + 1, i + 1,
                t.kind != SATURN_PACK_DATA ? "AUDIO" : i ? "MODE2/2352" : "MODE1/2352");
        if (t.fad > end) msf(cue, "PREGAP", t.fad - end);
        if (index) msf(cue, "INDEX 00", 0);
        msf(cue, "INDEX 01", index);
        end = t.fad + t.sectors;
    }
    if (fclose(cue)) good = 0;
    saturn_image_close(&image);
    if (!good) fprintf(stderr, "saturn_pack: cannot unpack %s\n", path);
    return good;
}

int main(int argc, char **argv)
{
    const char *player = NULL;
    int encoding = 0;
#ifdef SATURN_OPUS
    int audio = SATURN_PACK_OPUS;
#else
    int audio = SATURN_PACK_PCM;
#endif
    if (argc == 4 && !strcmp(argv[1], "--unpack")) return !unpack(argv[2], argv[3]);
    if (argc < 3 || argc % 2 == 0) goto usage;
    for (int i = 3; i < argc; i += 2) {
        if (!strcmp(argv[i], "--exe")) { player = argv[i + 1]; continue; }
        encoding = 1;
        if (!strcmp(argv[i], "--level")) level = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "--bitrate")) bitrate = atoi(argv[i + 1]) * 1000;
        else if (!strcmp(argv[i], "--audio") && !strcmp(argv[i + 1], "pcm")) audio = SATURN_PACK_PCM;
#ifdef SATURN_OPUS
        else if (!strcmp(argv[i], "--audio") && !strcmp(argv[i + 1], "opus")) audio = SATURN_PACK_OPUS;
#else
        else if (!strcmp(argv[i], "--audio") && !strcmp(argv[i + 1], "opus")) { fprintf(stderr, "saturn_pack: built without Opus\n"); return 2; }
#endif
        else goto usage;
    }
    if (level < 1 || level > 22 || bitrate < 16000 || bitrate > 510000) goto usage;
    SaturnImage image;
    char error[256];
    uint32_t lead_out;
    if (!saturn_image_open(&image, argv[1], 0, 0, error, sizeof error)) { fprintf(stderr, "%s\n", error); return 2; }
    if (image.toc.pack) {
        saturn_image_close(&image);
        if (encoding) { fprintf(stderr, "%s: already a pack, --audio, --bitrate and --level need the original disc\n", argv[1]); return 2; }
        return !move_pack(argv[1], argv[2], player);
    }
    return !(split(&image, audio, &lead_out) && compress_all() && write_pack(argv[2], player, lead_out) && verify(argv[2]));
usage:
    fprintf(stderr, "usage: saturn_pack DISC.cue|.chd OUT.satpack [--audio opus|pcm] [--bitrate KBIT] [--level 1-22]\n"
                    "       saturn_pack DISC.cue|.chd OUT --exe PLAYER [...]   the player with its disc inside\n"
                    "       saturn_pack PACK OUT [--exe PLAYER]                a finished pack, into a player or out of one\n"
                    "       saturn_pack --unpack PACK DIRECTORY                back to a CUE and its BIN files\n");
    return 2;
}
