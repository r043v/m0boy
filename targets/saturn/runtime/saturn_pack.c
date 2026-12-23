#include "saturn_pack.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zstd.h>
#ifdef SATURN_OPUS
#if __has_include(<opus.h>)
#include <opus.h>
#else
#include <opus/opus.h>
#endif
#endif
#ifndef _WIN32
#include <sys/mman.h>
#include <sys/types.h>
#define seek64 fseeko
#define tell64 ftello
#else
#define seek64 _fseeki64
#define tell64 _ftelli64
#endif

/* ---- sectors ---- */

static uint32_t edc_table[256];
static uint8_t ecc_f[256], ecc_b[256];

static void sector_tables(void)
{
    if (edc_table[1]) return;
    for (unsigned i = 0; i < 256; i++) {
        const unsigned j = i << 1 ^ (i & 0x80u ? 0x11du : 0u);
        ecc_f[i] = (uint8_t)j;
        ecc_b[i ^ (j & 255u)] = (uint8_t)i;
    }
    for (unsigned i = 256; i--;) {   /* entry 1 last: it says the tables are ready */
        uint32_t edc = i;
        for (unsigned k = 0; k < 8; k++) edc = edc >> 1 ^ (edc & 1u ? 0xd8018001u : 0u);
        edc_table[i] = edc;
    }
}

static void edc(uint8_t *raw, unsigned from, unsigned to)
{
    uint32_t v = 0;
    for (unsigned i = from; i < to; i++) v = v >> 8 ^ edc_table[(v ^ raw[i]) & 255u];
    for (unsigned i = 0; i < 4; i++) raw[to + i] = (uint8_t)(v >> 8 * i);
}

static void ecc_block(uint8_t *raw, unsigned majors, unsigned minors, unsigned major_step, unsigned minor_step, uint8_t *to)
{
    const uint8_t *from = raw + 12;
    const unsigned size = majors * minors;
    for (unsigned major = 0; major < majors; major++) {
        unsigned at = (major >> 1) * major_step + (major & 1u);
        uint8_t a = 0, b = 0;
        for (unsigned minor = 0; minor < minors; minor++) {
            const uint8_t v = from[at];
            at += minor_step;
            if (at >= size) at -= size;
            a = ecc_f[a ^ v];
            b ^= v;
        }
        a = ecc_b[ecc_f[a] ^ b];
        to[major] = a;
        to[major + majors] = a ^ b;
    }
}

static void ecc(uint8_t *raw)
{
    ecc_block(raw, 86, 24, 2, 86, raw + 2076);
    ecc_block(raw, 52, 43, 86, 88, raw + 2248);
}

unsigned saturn_sector_size(unsigned mode)
{
    static const uint16_t size[SATURN_SECTOR_MODES] = { SATURN_RAW, 2048, 4 + 2048, 4 + 2324, 4 + 2324 };
    return mode < SATURN_SECTOR_MODES ? size[mode] : 0;
}

void saturn_sector_rebuild(unsigned mode, const uint8_t *in, uint32_t fad, uint8_t *raw, int full)
{
    if (mode == SATURN_SECTOR_RAW) { memcpy(raw, in, SATURN_RAW); return; }
    sector_tables();
    const unsigned at[3] = { fad / 4500u, fad / 75u % 60u, fad % 75u };
    raw[0] = raw[11] = 0;
    memset(raw + 1, 0xff, 10);
    for (unsigned i = 0; i < 3; i++) raw[12 + i] = (uint8_t)(at[i] / 10u << 4 | at[i] % 10u);
    raw[15] = mode == SATURN_SECTOR_MODE1 ? 1 : 2;
    if (mode == SATURN_SECTOR_MODE1) {
        memcpy(raw + 16, in, 2048);
        if (!full) return;
        edc(raw, 0, 2064);
        memset(raw + 2068, 0, 8);
        ecc(raw);
        return;
    }
    memcpy(raw + 16, in, 4);
    memcpy(raw + 20, in, 4);
    memcpy(raw + 24, in + 4, mode == SATURN_SECTOR_FORM1 ? 2048 : 2324);
    if (mode == SATURN_SECTOR_FORM2_NO_EDC) memset(raw + 2348, 0, 4);
    if (!full) return;
    if (mode == SATURN_SECTOR_FORM2) edc(raw, 16, 2348);
    if (mode == SATURN_SECTOR_FORM1) {   /* its error correction does not cover the address */
        uint8_t header[4];
        edc(raw, 16, 2072);
        memcpy(header, raw + 12, 4);
        memset(raw + 12, 0, 4);
        ecc(raw);
        memcpy(raw + 12, header, 4);
    }
}

SaturnSectorMode saturn_sector_reduce(const uint8_t *raw, uint32_t fad, uint8_t *out)
{
    uint8_t again[SATURN_RAW];
    unsigned mode = SATURN_SECTOR_RAW;
    if (raw[15] == 1) mode = SATURN_SECTOR_MODE1;
    if (raw[15] == 2) mode = !(raw[18] & 0x20) ? SATURN_SECTOR_FORM1 : raw[2348] | raw[2349] | raw[2350] | raw[2351]
                             ? SATURN_SECTOR_FORM2 : SATURN_SECTOR_FORM2_NO_EDC;
    if (mode == SATURN_SECTOR_MODE1) memcpy(out, raw + 16, 2048);
    else if (mode) { memcpy(out, raw + 16, 4); memcpy(out + 4, raw + 24, saturn_sector_size(mode) - 4); }
    if (mode) {
        saturn_sector_rebuild(mode, out, fad, again, 1);
        if (!memcmp(raw, again, SATURN_RAW)) return (SaturnSectorMode)mode;
    }
    memcpy(out, raw, SATURN_RAW);
    return SATURN_SECTOR_RAW;
}

/* ---- the file ---- */

struct SaturnPack {
    FILE *file;
    uint64_t base, size;
    unsigned count;
    int exact;
    struct PackTrack {
        SaturnPackTrack t;
        uint64_t *at;       /* the chunk table */
        uint8_t *raw;       /* sectors * 2352, filled by chunk (data and PCM tracks) */
        uint8_t *ready;
    } track[99];
    ZSTD_DCtx *zstd;
    uint8_t *in, *plain;
    size_t in_size;
#ifdef SATURN_OPUS
    OpusDecoder *opus;
    unsigned opus_track, opus_next;      /* the track being played (+1, 0 none), the packet the decoder expects */
    unsigned pcm_packet;                 /* the packet in `pcm`, +1 */
    int16_t pcm[SATURN_OPUS_FRAME * 2];
#endif
};

enum { CHUNK_PLAIN = SATURN_PACK_CHUNK * (1 + SATURN_RAW), OPUS_PACKET = 4000 };

static int read_part(struct SaturnPack *p, uint64_t at, void *out, size_t size)
{
    return at <= p->size && size <= p->size - at && !seek64(p->file, (long long)(p->base + at), SEEK_SET) &&
           fread(out, 1, size, p->file) == size;
}

static size_t read_chunk(struct SaturnPack *p, const struct PackTrack *t, unsigned chunk)
{
    const uint64_t size = t->at[chunk + 1] - t->at[chunk];
    return size <= p->in_size && read_part(p, t->at[chunk], p->in, (size_t)size) ? (size_t)size : 0;
}

/* A damaged chunk stays zero, and says so. */
static void fill(struct SaturnPack *p, struct PackTrack *t, unsigned chunk)
{
    const unsigned first = chunk * SATURN_PACK_CHUNK, left = t->t.sectors - first;
    const unsigned n = left < SATURN_PACK_CHUNK ? left : SATURN_PACK_CHUNK;
    const size_t in = read_chunk(p, t, chunk);
    const size_t size = in ? ZSTD_decompressDCtx(p->zstd, p->plain, CHUNK_PLAIN, p->in, in) : 0;
    uint8_t *raw = t->raw + (size_t)first * SATURN_RAW;
    int good = size && !ZSTD_isError(size);
    t->ready[chunk] = 1;
    if (good && t->t.kind == SATURN_PACK_PCM) {   /* bytes by significance: left low, left high, right low, right high */
        const size_t samples = (size_t)n * SATURN_CDDA_SAMPLES;
        uint8_t last[4] = {0};
        good = size == samples * 4;
        for (size_t i = 0; good && i < samples; i++)
            for (unsigned c = 0; c < 4; c += 2) {   /* each sample as the difference from the one before */
                const unsigned v = (last[c] | last[c + 1] << 8) + (p->plain[c * samples + i] | p->plain[(c + 1) * samples + i] << 8);
                raw[i * 4 + c] = last[c] = (uint8_t)v;
                raw[i * 4 + c + 1] = last[c + 1] = (uint8_t)(v >> 8);
            }
    } else if (good) {   /* the modes of the sectors, then the sectors */
        size_t at = n;
        for (unsigned i = 0; good && i < n; i++) {
            const unsigned bytes = saturn_sector_size(p->plain[i]);
            good = bytes && at + bytes <= size;
            if (good) saturn_sector_rebuild(p->plain[i], p->plain + at, t->t.fad + first + i, raw + (size_t)i * SATURN_RAW, p->exact);
            at += bytes;
        }
    }
    if (!good) fprintf(stderr, "disc pack: sectors %u to %u of the track at %u are damaged\n", first, first + n - 1, t->t.fad);
}

void saturn_pack_need(struct SaturnPack *p, const uint8_t *at, size_t size)
{
    for (unsigned i = 0; i < p->count; i++) {
        struct PackTrack *t = &p->track[i];
        if (!t->raw || (uintptr_t)at - (uintptr_t)t->raw >= (size_t)t->t.sectors * SATURN_RAW) continue;
        const size_t chunk = (size_t)SATURN_PACK_CHUNK * SATURN_RAW, from = (size_t)(at - t->raw);
        for (size_t c = from / chunk; size && c <= (from + size - 1) / chunk && c < t->t.chunks; c++)
            if (!t->ready[c]) fill(p, t, (unsigned)c);
        return;
    }
}

/* Where the pack starts: at 0, or before the footer of the file it was appended to. */
static int locate(struct SaturnPack *p)
{
    SaturnPackHeader h;
    SaturnPackFooter foot;
    if (seek64(p->file, 0, SEEK_END)) return 0;
    const long long length = (long long)tell64(p->file);
    if (length < (long long)sizeof h) return 0;
    p->base = 0;
    p->size = (uint64_t)length;
    if (read_part(p, 0, &h, sizeof h) && !memcmp(h.magic, "SATPACK1", 8)) return h.size <= p->size;
    if (!read_part(p, p->size - sizeof foot, &foot, sizeof foot) || memcmp(foot.magic, "SATPKEND", 8) ||
        foot.size < sizeof h || foot.size > p->size - sizeof foot) return 0;
    p->base = p->size - sizeof foot - foot.size;
    p->size = foot.size;
    return 1;
}

int saturn_pack_probe(const char *path)
{
    struct SaturnPack p = { .file = fopen(path, "rb") };
    const int found = p.file && locate(&p);
    if (p.file) fclose(p.file);
    return found;
}

void saturn_pack_exact(struct SaturnPack *p)
{
    p->exact = 1;
    for (unsigned i = 0; i < p->count; i++) if (p->track[i].ready) memset(p->track[i].ready, 0, p->track[i].t.chunks);
}
void saturn_pack_track(const struct SaturnPack *p, unsigned track, SaturnPackTrack *out) { *out = p->track[track].t; }

struct SaturnPack *saturn_pack_open(const char *path, SaturnToc *toc, const uint8_t **disc, size_t *disc_size,
                                    char *error, size_t error_size)
{
    struct SaturnPack *p = calloc(1, sizeof *p);
    SaturnPackHeader h;
    if (error_size) *error = 0;
    if (!p) return NULL;
    p->file = fopen(path, "rb");
    if (!p->file || !locate(p)) { saturn_pack_close(p); return NULL; }
    if (!read_part(p, 0, &h, sizeof h) || memcmp(h.magic, "SATPACK1", 8) || h.size != p->size || !h.count || h.count > 99) goto fail;
    p->zstd = ZSTD_createDCtx();
    p->in_size = ZSTD_COMPRESSBOUND(CHUNK_PLAIN);
    p->in = malloc(p->in_size);
    p->plain = malloc(CHUNK_PLAIN);
    if (!p->zstd || !p->in || !p->plain) goto fail;
    memset(toc, 0, sizeof *toc);
    for (; p->count < h.count; p->count++) {
        const unsigned i = p->count;
        struct PackTrack *t = &p->track[i];
        if (!read_part(p, sizeof h + i * sizeof t->t, &t->t, sizeof t->t)) goto fail;
        const int data = (t->t.track >> 24 & 0x40u) != 0;
        if (data != (t->t.kind == SATURN_PACK_DATA) || t->t.kind > SATURN_PACK_OPUS || (data ? i > 1 : !i) || !t->t.sectors ||
            t->t.sectors > 0xffffffu || (t->t.track & 0xffffffu) < t->t.fad || (t->t.track & 0xffffffu) - t->t.fad >= t->t.sectors ||
            t->t.chunks > 10000000u || t->t.table > p->size ||
            (t->t.kind != SATURN_PACK_OPUS && t->t.chunks != (t->t.sectors + SATURN_PACK_CHUNK - 1) / SATURN_PACK_CHUNK)) goto fail;
        t->at = malloc((t->t.chunks + (size_t)1) * sizeof *t->at);
        if (!t->at || !read_part(p, t->t.table, t->at, (t->t.chunks + (size_t)1) * sizeof *t->at)) goto fail;
        for (unsigned c = 0; c < t->t.chunks; c++) if (t->at[c + 1] < t->at[c] || t->at[c + 1] > p->size) goto fail;
        if (t->t.kind != SATURN_PACK_OPUS) {   /* the pages of a large calloc only exist once written */
            t->raw = calloc(t->t.sectors, SATURN_RAW);
            t->ready = calloc(t->t.chunks, 1);
            if (!t->raw || !t->ready) goto fail;
        }
        toc->track[i] = t->t.track;
    }
#ifdef SATURN_OPUS
    int status;
    p->opus = opus_decoder_create(48000, 2, &status);
    if (!p->opus) goto fail;
#else
    for (unsigned i = 0; i < p->count; i++)
        if (p->track[i].t.kind == SATURN_PACK_OPUS) { fprintf(stderr, "%s: Opus tracks, and this player was built without Opus: they stay silent\n", path); break; }
#endif
    toc->count = p->count;
    toc->lead_out = h.lead_out;
    if (p->count > 1 && p->track[1].t.kind == SATURN_PACK_DATA) {
        toc->mode2_bin = p->track[1].raw;
        toc->mode2_size = (size_t)p->track[1].t.sectors * SATURN_RAW;
        toc->mode2_index = (toc->track[1] & 0xffffffu) - p->track[1].t.fad;
    }
    toc->pack = p;
    *disc = p->track[0].raw;
    *disc_size = (size_t)p->track[0].t.sectors * SATURN_RAW;
    return p;
fail:
    if (error_size) snprintf(error, error_size, "%s: damaged disc pack", path);
    p->count = 99;   /* the track that failed may hold memory */
    saturn_pack_close(p);
    return NULL;
}

void saturn_pack_close(struct SaturnPack *p)
{
    if (!p) return;
    for (unsigned i = 0; i < p->count; i++) { free(p->track[i].at); free(p->track[i].raw); free(p->track[i].ready); }
    ZSTD_freeDCtx(p->zstd);
#ifdef SATURN_OPUS
    if (p->opus) opus_decoder_destroy(p->opus);
#endif
    free(p->in);
    free(p->plain);
    if (p->file) fclose(p->file);
    free(p);
}

/* ---- audio ---- */

#ifdef SATURN_OPUS
static int opus_packet(struct SaturnPack *p, unsigned track, unsigned packet)
{
    const struct PackTrack *t = &p->track[track];
    if (p->opus_track == track + 1 && p->pcm_packet == packet + 1) return 1;
    unsigned from = packet;
    if (p->opus_track != track + 1 || p->opus_next != packet) {
        from = packet > SATURN_OPUS_PREROLL ? packet - SATURN_OPUS_PREROLL : 0;
        opus_decoder_ctl(p->opus, OPUS_RESET_STATE);
    }
    p->opus_track = track + 1;
    for (; from <= packet; from++) {
        const size_t size = from < t->t.chunks ? read_chunk(p, t, from) : 0;
        if (!size || size > OPUS_PACKET ||
            opus_decode(p->opus, p->in, (opus_int32)size, p->pcm, SATURN_OPUS_FRAME, 0) != SATURN_OPUS_FRAME) {
            p->opus_track = p->pcm_packet = 0;
            return 0;
        }
    }
    p->opus_next = packet + 1;
    p->pcm_packet = packet + 1;
    return 1;
}

static int opus_sector(struct SaturnPack *p, unsigned track, uint32_t sector, int16_t *out)
{
    uint64_t at = (uint64_t)sector * SATURN_CDDA_SAMPLES + p->track[track].t.skip;
    for (unsigned done = 0; done < SATURN_CDDA_SAMPLES;) {
        const unsigned in = (unsigned)(at % SATURN_OPUS_FRAME), room = SATURN_OPUS_FRAME - in;
        const unsigned n = SATURN_CDDA_SAMPLES - done < room ? SATURN_CDDA_SAMPLES - done : room;
        if (!opus_packet(p, track, (unsigned)(at / SATURN_OPUS_FRAME))) return 0;
        memcpy(out + done * 2, p->pcm + in * 2, n * 4u);
        done += n;
        at += n;
    }
    return 1;
}
#endif

int saturn_cdda_sector(const SaturnToc *toc, uint32_t fad, int16_t *out)
{
    memset(out, 0, SATURN_CDDA_SAMPLES * 4);
    if (!toc || !toc->count) return 0;
    unsigned i = 0;
    while (i + 1 < toc->count && fad >= (toc->track[i + 1] & 0xffffffu)) i++;
    /* the pause before the next track sits at the start of that track's file */
    const uint8_t *raw = NULL;
    for (unsigned k = i; k < toc->count && k <= i + 1; k++) {
        if (toc->track[k] >> 24 & 0x40u) continue;
        if (toc->pack) {
            struct PackTrack *t = &toc->pack->track[k];
            if (fad - t->t.fad >= t->t.sectors) continue;
#ifdef SATURN_OPUS
            if (t->t.kind == SATURN_PACK_OPUS) return opus_sector(toc->pack, k, fad - t->t.fad, out);
#endif
            if (!t->raw) return 0;
            raw = t->raw + (size_t)(fad - t->t.fad) * SATURN_RAW;
            saturn_pack_need(toc->pack, raw, SATURN_RAW);
        } else if (toc->audio[k].raw && fad - toc->audio[k].fad < toc->audio[k].sectors)
            raw = toc->audio[k].raw + (size_t)(fad - toc->audio[k].fad) * SATURN_RAW;
        if (raw) break;
    }
    if (!raw) return 0;
    for (unsigned k = 0; k < SATURN_CDDA_SAMPLES * 2; k++) out[k] = (int16_t)(raw[k * 2] | raw[k * 2 + 1] << 8);
    return 1;
}
