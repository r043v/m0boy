#include "saturn_files.h"
#include "saturn_pack.h"
#include <stdlib.h>
#include <string.h>

enum { SECTOR = 2048, MAX_FILES = 65536, MAX_DEPTH = 8 };

static uint32_t le32(const uint8_t *p) { return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0]; }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static const uint8_t *sector_at(const SaturnImage *image, uint32_t lba)
{
    const uint64_t at = (uint64_t)lba * image->sector_size + image->sector_header;
    if (!image->disc || !image->sector_size || at + SECTOR > image->disc_size) return NULL;
    saturn_disc_need(&image->toc, image->disc + at, SECTOR);
    return image->disc + at;
}

typedef struct { SaturnFile *files; unsigned count, room; } List;

static int add(List *l, const char *path, uint32_t lba, uint32_t size)
{
    if (l->count == l->room) {
        const unsigned room = l->room ? l->room * 2 : 64;
        SaturnFile *grown = room <= MAX_FILES ? realloc(l->files, room * sizeof *grown) : NULL;
        if (!grown) return 0;
        l->files = grown;
        l->room = room;
    }
    SaturnFile *f = &l->files[l->count++];
    memset(f, 0, sizeof *f);
    memcpy(f->path, path, strlen(path) + 1);   /* as long as `path` in walk */
    f->lba = lba;
    f->size = size;
    return 1;
}

static void walk(const SaturnImage *image, List *l, uint32_t lba, uint32_t size, const char *prefix, unsigned depth)
{
    for (uint32_t pos = 0; pos < size && pos < 256 * SECTOR; pos += SECTOR) {
        const uint8_t *sector = sector_at(image, lba + pos / SECTOR);
        if (!sector) return;
        for (unsigned at = 0; at < SECTOR - 33u && sector[at]; at += sector[at]) {
            const uint8_t *r = sector + at;
            const unsigned length = r[32];
            if (r[0] < 34 || r[0] > SECTOR - at || length > r[0] - 33u) return;
            if (length == 1 && r[33] < 2) continue;   /* the directory itself, its parent */
            char path[sizeof ((SaturnFile *)0)->path];
            size_t n = strlen(prefix);
            memcpy(path, prefix, n);
            for (unsigned k = 0; k < length && r[33 + k] != ';' && n < sizeof path - 2; k++) path[n++] = (char)r[33 + k];
            path[n] = 0;
            if (r[25] & 2) {
                path[n] = '/';
                path[n + 1] = 0;
                if (depth < MAX_DEPTH) walk(image, l, le32(r + 2), le32(r + 10), path, depth + 1);
            } else if (!add(l, path, le32(r + 2), le32(r + 10))) return;
        }
    }
}

unsigned saturn_files(const SaturnImage *image, SaturnFile **files)
{
    List l = { 0 };
    const uint8_t *volume = sector_at(image, 16);
    *files = NULL;
    if (!volume || memcmp(volume, "\x01" "CD001" "\x01", 7)) return 0;
    walk(image, &l, le32(volume + 158), le32(volume + 166), "", 0);
    *files = l.files;
    return l.count;
}

int saturn_file_read(const SaturnImage *image, const SaturnFile *file, uint32_t offset, void *out, uint32_t size)
{
    uint8_t *to = out;
    if (offset > file->size || size > file->size - offset) return 0;
    while (size) {
        const uint8_t *sector = sector_at(image, file->lba + offset / SECTOR);
        const uint32_t at = offset % SECTOR, n = size < SECTOR - at ? size : SECTOR - at;
        if (!sector) return 0;
        memcpy(to, sector + at, n);
        to += n;
        offset += n;
        size -= n;
    }
    return 1;
}

static int is_text(const uint8_t *data, size_t size)
{
    const size_t n = size < 4096 ? size : 4096;
    for (size_t k = 0; k < n; k++) if (data[k] < 9 || (data[k] > 13 && data[k] < 32 && data[k] != 26 && data[k] != 27)) return 0;
    return 1;
}

/* The stack in sound RAM, the reset and the exceptions at even addresses after the vectors. */
static int is_m68k(const uint8_t *data, size_t size)
{
    if (size < 0x200 || be32(data) > 0x80000u || be32(data) & 1u || be32(data) < 0x400u) return 0;
    for (unsigned v = 1; v < 12; v++) if (be32(data + 4 * v) & 1u || be32(data + 4 * v) < 0x100u || be32(data + 4 * v) >= 0x80000u) return 0;
    return 1;
}

/* Four offsets (mixes, voices, PEGs, PLFOs) in rising order, the first right after the list of the voices. */
static int is_tone(const uint8_t *data, size_t size)
{
    if (size < 64) return 0;
    const unsigned mix = data[0] << 8 | data[1], vl = data[2] << 8 | data[3], peg = data[4] << 8 | data[5], plfo = data[6] << 8 | data[7];
    const unsigned first = data[8] << 8 | data[9];
    if (mix < 10 || mix & 1 || vl <= mix || peg <= vl || plfo <= peg || first < plfo || plfo > size) return 0;
    return (vl - mix) % 18 == 0 && (peg - vl) % 10 == 0;
}

static int is_effect(const uint8_t *data)
{
    unsigned n = 0, used = 0;
    if (data[0x20] != 1 || data[0x21]) return 0;
    while (n < 32 && data[n]) n++;
    if (n < 5 || n == 32 || memcmp(data + n - 4, ".EXB", 4)) return 0;
    for (; n < 32; n++) if (data[n]) return 0;
    /* the bits a step does not have are clear */
    for (const uint8_t *step = data + SATURN_EFFECT_PROGRAM; step < data + SATURN_EFFECT_SIZE; step += 8) {
        if (step[0] & 0x80 || step[2] & 0x10 || step[6] & 1 || step[7] & 0x80) return 0;
        for (unsigned k = 0; k < 8; k++) used |= step[k];
    }
    return used != 0;
}

size_t saturn_effect_find(const uint8_t *data, size_t size, size_t from)
{
    for (size_t at = from; at + SATURN_EFFECT_SIZE <= size; at++)
        if (data[at + 0x20] == 1 && is_effect(data + at)) return at;
    return size;
}

SaturnFileKind saturn_file_kind(const uint8_t *data, size_t size)
{
    if (!size) return SATURN_FILE_EMPTY;
    if (size >= 16) {
        if (!memcmp(data, "FILM", 4)) return SATURN_FILE_CINEPAK;
        if (!memcmp(data, "\0\0\1\xba", 4)) return SATURN_FILE_MPEG;
        if (!memcmp(data, "FORM", 4) && !memcmp(data + 8, "AIF", 3)) return SATURN_FILE_AIFF;
        if (!memcmp(data, "RIFF", 4) && !memcmp(data + 8, "WAVE", 4)) return SATURN_FILE_WAVE;
        if (!memcmp(data, "BM", 2) && le32(data + 2) <= size + 64 && le32(data + 10) < size) return SATURN_FILE_BMP;
        const size_t adx = (size_t)(data[2] << 8 | data[3]) + 4;
        if (data[0] == 0x80 && data[1] == 0 && adx <= size && adx >= 6 && !memcmp(data + adx - 6, "(c)CRI", 6)) return SATURN_FILE_ADX;
    }
    if (is_text(data, size)) return SATURN_FILE_TEXT;
    if (is_m68k(data, size)) return SATURN_FILE_M68K;
    if (size == SATURN_EFFECT_SIZE && !saturn_effect_find(data, size, 0)) return SATURN_FILE_EFFECT;
    if (is_tone(data, size)) return SATURN_FILE_TONE;
    if (saturn_prs(data, size, NULL, 0)) return SATURN_FILE_PRS;
    return SATURN_FILE_UNKNOWN;
}

const char *saturn_file_kind_name(SaturnFileKind kind)
{
    static const char *const names[SATURN_FILE_KINDS] = {
        "unknown", "empty", "program", "prs", "cinepak", "mpeg", "aiff", "wave", "adx", "bmp", "text", "m68k", "tone", "effect"
    };
    return (unsigned)kind < SATURN_FILE_KINDS ? names[kind] : names[0];
}

/* Bits from the lowest of each control byte: 1 a literal; 01 a long copy (13 bits back, 3 of length or one more
 * byte), 0 back ends the stream; 00 and two bits a short copy (one byte back). */
size_t saturn_prs(const uint8_t *in, size_t size, uint8_t *out, size_t capacity)
{
    size_t at = 0, done = 0;
    unsigned control = 0, left = 0;
    const size_t limit = out ? capacity : (size_t)16 << 20;
#define BIT(to) do { if (!left) { if (at >= size) return 0; control = in[at++]; left = 8; } (to) = control & 1u; control >>= 1; left--; } while (0)
    for (;;) {
        unsigned bit, length, back;
        BIT(bit);
        if (bit) {
            if (at >= size || done >= limit) return 0;
            if (out) out[done] = in[at];
            at++;
            done++;
            continue;
        }
        BIT(bit);
        if (bit) {
            if (at + 2 > size) return 0;
            const unsigned pair = in[at] | (unsigned)in[at + 1] << 8;
            at += 2;
            if (!pair) return size - at < 4 ? done : 0;   /* padding at most */
            back = 0x2000u - (pair >> 3);
            length = pair & 7u;
            if (length) length += 2;
            else {
                if (at >= size) return 0;
                length = in[at++] + 1u;
            }
        } else {
            unsigned high, low;
            BIT(high);
            BIT(low);
            length = (high << 1 | low) + 2u;
            if (at >= size) return 0;
            back = 0x100u - in[at++];
        }
        if (back > done || length > limit - done) return 0;
        if (out) for (unsigned k = 0; k < length; k++) out[done + k] = out[done + k - back];
        done += length;
    }
#undef BIT
}
