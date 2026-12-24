#include "saturn_files.h"
#include "saturn_pack.h"
#include <stdlib.h>
#include <string.h>

enum { SECTOR = 2048, MAX_FILES = 65536, MAX_DEPTH = 8 };

static uint32_t le32(const uint8_t *p) { return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0]; }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static const uint8_t *sector_at(const SaturnImage *image, uint32_t lba)
{
    uint64_t at = (uint64_t)lba * image->sector_size + image->sector_header;
    if (!image->disc || !image->sector_size) return NULL;
    const uint32_t second = image->toc.track[1] & 0xffffffu, fad = lba + 150u;
    if (image->toc.mode2_bin && fad >= second) {   /* a MODE2 track: eight more bytes of header */
        at = ((uint64_t)image->toc.mode2_index + fad - second) * 2352u + 24u;
        if (at + SECTOR > image->toc.mode2_size) return NULL;
        saturn_disc_need(&image->toc, image->toc.mode2_bin + at, SECTOR);
        return image->toc.mode2_bin + at;
    }
    if (at + SECTOR > image->disc_size) return NULL;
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

int saturn_file_is_cdda(const SaturnImage *image, const SaturnFile *file)
{
    const uint32_t fad = file->lba + 150u;
    uint32_t in = 0;
    for (unsigned t = 0; t < 99; t++) {
        const uint32_t track = image->toc.track[t];
        if (track == 0xffffffffu || !(track & 0xffffffu) || (track & 0xffffffu) > fad) break;
        in = track;
    }
    return in && !(in >> 24 & 0x40u);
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

/* The area map of the Sega sound driver, and what it places after it: eight bytes a zone (kind and bank, address in the
 * sound RAM, to be loaded or not, size), 0xff at the end.  The kinds are tones, sequences, effect programs, their RAM. */
static int is_sound(const uint8_t *data, size_t size)
{
    unsigned zones = 0, tones = 0;
    uint32_t end = 0;
    size_t at = 0;
    for (; at + 8 <= size && data[at] != 0xff; at += 8, zones++) {
        const uint32_t from = be32(data + at) & 0xffffffu, length = be32(data + at + 4) & 0xffffffu;
        if (zones == 256 || data[at] >> 4 > 3 || data[at + 4] & 0x7f || !length || from & 1u || from < end || from + length > 0x80000u) return 0;
        end = from + length;
        tones += data[at] >> 4 == 0;
    }
    return zones >= 2 && tones && at + 2 <= size && data[at] == 0xff;
}

static int is_palette(const uint8_t *data, size_t size)
{
    if (size < 32 || size > 16384 || size % 32) return 0;
    for (size_t k = 0; k < size; k += 2) if (!(data[k] & 0x80)) return 0;
    return memcmp(data, data + 2, size - 2) != 0;
}

/* Functions that save and restore PR and return: three given words, which other data hardly ever repeats. */
static int is_sh2(const uint8_t *data, size_t size)
{
    unsigned save = 0, restore = 0, back = 0;
    for (size_t k = 0; k + 2 <= size; k += 2) {
        const unsigned op = data[k] << 8 | data[k + 1];
        save += op == 0x4f22u;
        restore += op == 0x4f26u;
        back += op == 0x000bu;
        if (save >= 8 && restore >= 8 && back >= 8) return 1;
    }
    return 0;
}

static int place_of(uint32_t address, uint32_t size, SaturnPlace *place)
{
    static const struct { uint32_t from, to; SaturnPlace place; } map[] = {
        { 0x00200000u, 0x00300000u, SATURN_PLACE_WORK },  { 0x05a00000u, 0x05a80000u, SATURN_PLACE_SOUND },
        { 0x05c00000u, 0x05c80000u, SATURN_PLACE_VDP1 },  { 0x05e00000u, 0x05e80000u, SATURN_PLACE_VDP2 },
        { 0x05f00000u, 0x05f01000u, SATURN_PLACE_COLOR }, { 0x06000000u, 0x06100000u, SATURN_PLACE_WORK },
    };
    if (address >> 29 > 1) return 0;   /* cached or not */
    address &= 0x1fffffffu;
    for (unsigned k = 0; k < sizeof map / sizeof *map; k++)
        if (address >= map[k].from && address < map[k].to && size <= map[k].to - address) { *place = map[k].place; return 1; }
    return 0;
}

unsigned saturn_loads(const uint8_t head[2048], size_t size, SaturnLoad loads[SATURN_LOADS_MAX])
{
    unsigned n = 0;
    size_t at = SECTOR;
    if (size <= SECTOR) return 0;
    for (; n < SATURN_LOADS_MAX; n++) {
        const uint8_t *e = head + 16 * n;
        SaturnLoad *l = &loads[n];
        *l = (SaturnLoad){ .address = be32(e), .offset = (uint32_t)at, .size = be32(e + 4), .packing = be32(e + 8) >> 16 };
        if (!l->address) break;
        if (l->packing == 1) l->packing = 0;   /* another way to copy them, the bytes are the same */
        if (!l->size || l->packing > 15 || be32(e + 8) & 0xffffu || be32(e + 12) || !place_of(l->address, l->size, &l->place)) return 0;
        at += ((size_t)l->size + SECTOR - 1) / SECTOR * SECTOR;
        if (at > size) return 0;
    }
    return at == size ? n : 0;   /* the sizes give that of the file: no doubt left */
}

const char *saturn_place_name(SaturnPlace place)
{
    static const char *const names[SATURN_PLACES] = { "work", "sound", "vdp1", "vdp2", "color" };
    return (unsigned)place < SATURN_PLACES ? names[place] : "?";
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
        /* some files give a wrong size of their own: the size of the second header, then one plane, settles it */
        if (!memcmp(data, "BM", 2) && le32(data + 10) < size &&
            (le32(data + 2) <= size + 64 || (size >= 30 && le32(data + 14) == 40 && data[26] == 1 && !data[27]))) return SATURN_FILE_BMP;
        if (!memcmp(data, "GIF87a", 6) || !memcmp(data, "GIF89a", 6)) return SATURN_FILE_GIF;
        if (!memcmp(data, "\xff\xd8\xff", 3)) return SATURN_FILE_JPEG;
        const size_t adx = (size_t)(data[2] << 8 | data[3]) + 4;
        if (data[0] == 0x80 && data[1] == 0 && adx <= size && adx >= 6 && !memcmp(data + adx - 6, "(c)CRI", 6)) return SATURN_FILE_ADX;
    }
    SaturnLoad loads[SATURN_LOADS_MAX];
    if (size > SECTOR && saturn_loads(data, size, loads)) return SATURN_FILE_LOADS;
    if (is_text(data, size)) return SATURN_FILE_TEXT;
    if (is_m68k(data, size)) return SATURN_FILE_M68K;
    if (size == SATURN_EFFECT_SIZE && !saturn_effect_find(data, size, 0)) return SATURN_FILE_EFFECT;
    if (is_tone(data, size)) return SATURN_FILE_TONE;
    if (is_sound(data, size)) return SATURN_FILE_SOUND;
    if (is_palette(data, size)) return SATURN_FILE_PALETTE;
    if (is_sh2(data, size)) return SATURN_FILE_SH2;
    if (saturn_prs(data, size, NULL, 0)) return SATURN_FILE_PRS;
    return SATURN_FILE_UNKNOWN;
}

const char *saturn_file_kind_name(SaturnFileKind kind)
{
    static const char *const names[SATURN_FILE_KINDS] = {
        "unknown", "empty", "program", "prs", "cinepak", "mpeg", "aiff", "wave", "adx", "bmp", "text", "m68k", "tone", "effect",
        "gif", "jpeg", "palette", "cdda", "sh2", "loads", "part", "sound"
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
