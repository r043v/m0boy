/* See saturn_uses.h.  A sampled memory is cut in blocks of 32 bytes, kept as hashes; a hash that rolls over a file finds
 * them at any offset. */
#include "saturn.h"
#include "saturn_uses.h"
#include <stdlib.h>
#include <string.h>

enum { BLOCK = 32, PAGE = 4096, WHOLE_MAX = 32 << 20 };
#define FACTOR 0x9e3779b97f4a7c15ull

struct SaturnUses {
    uint64_t *key;          /* 0: free */
    uint8_t *places;        /* 1 << SaturnPlace */
    size_t room, used;      /* room: a power of two */
    uint8_t *last[SATURN_PLACES];
    size_t size[SATURN_PLACES];
};

static uint64_t hash_block(const uint8_t *p)
{
    uint64_t h = 0;
    for (unsigned k = 0; k < BLOCK; k++) h = h * FACTOR + p[k] + 1;
    return h ? h : 1;
}

/* A block that repeats every 4 bytes or less, or with fewer than 4 values: found anywhere, proves nothing. */
static int is_plain(const uint8_t *p)
{
    if (!memcmp(p, p + 4, BLOCK - 4)) return 1;
    uint8_t seen[3];
    unsigned n = 0;
    for (unsigned k = 0; k < BLOCK; k++) {
        unsigned i = 0;
        while (i < n && seen[i] != p[k]) i++;
        if (i < n) continue;
        if (n == 3) return 0;
        seen[n++] = p[k];
    }
    return 1;
}

static size_t slot(const SaturnUses *u, uint64_t h)
{
    size_t i = (size_t)((h ^ h >> 29) * 0xbf58476d1ce4e5b9ull >> 20) & (u->room - 1);
    while (u->key[i] && u->key[i] != h) i = (i + 1) & (u->room - 1);
    return i;
}

static int grow(SaturnUses *u)
{
    SaturnUses to = { .room = u->room ? u->room * 2 : 1u << 16 };
    to.key = calloc(to.room, sizeof *to.key);
    to.places = calloc(to.room, 1);
    if (!to.key || !to.places) { free(to.key); free(to.places); return 0; }
    for (size_t i = 0; i < u->room; i++) {
        if (!u->key[i]) continue;
        const size_t k = slot(&to, u->key[i]);
        to.key[k] = u->key[i]; to.places[k] = u->places[i];
    }
    free(u->key); free(u->places);
    u->key = to.key; u->places = to.places; u->room = to.room;
    return 1;
}

SaturnUses *saturn_uses_new(void)
{
    SaturnUses *u = calloc(1, sizeof *u);
    if (u && !grow(u)) { free(u); return NULL; }
    return u;
}

void saturn_uses_free(SaturnUses *u)
{
    if (!u) return;
    for (unsigned p = 0; p < SATURN_PLACES; p++) free(u->last[p]);
    free(u->key); free(u->places); free(u);
}

int saturn_uses_look(SaturnUses *u, SaturnPlace place, const uint8_t *memory, size_t size)
{
    const int first = u->size[place] != size;
    if (first) {
        free(u->last[place]);
        u->size[place] = 0;
        if (!(u->last[place] = malloc(size))) return 0;
        u->size[place] = size;
    }
    for (size_t page = 0; page < size; page += PAGE) {
        const size_t n = size - page < PAGE ? size - page : PAGE;
        uint8_t *last = u->last[place] + page;
        const uint8_t *now = memory + page;
        if (!first && !memcmp(last, now, n)) continue;
        for (size_t b = 0; b + BLOCK <= n; b += BLOCK) {
            if ((!first && !memcmp(last + b, now + b, BLOCK)) || is_plain(now + b)) continue;
            if (u->used >= u->room / 2 && !grow(u)) return 0;
            const uint64_t h = hash_block(now + b);
            const size_t i = slot(u, h);
            u->used += !u->key[i];
            u->key[i] = h;
            u->places[i] |= (uint8_t)(1u << place);
        }
        memcpy(last, now, n);
    }
    return 1;
}

int saturn_uses_sample(SaturnUses *u, Saturn *s)
{
    saturn_flush(s);
    saturn_sound_settle(s);
    saturn_vdp1_wait(s, 0); saturn_vdp1_wait(s, 1);
    const SaturnState *t = &s->state;
    return saturn_uses_look(u, SATURN_PLACE_WORK, t->wram, sizeof t->wram) &&
           saturn_uses_look(u, SATURN_PLACE_SOUND, t->sound, sizeof t->sound) &&
           saturn_uses_look(u, SATURN_PLACE_VDP1, t->vdp1, sizeof t->vdp1) &&
           saturn_uses_look(u, SATURN_PLACE_VDP2, t->vdp2, sizeof t->vdp2) &&
           saturn_uses_look(u, SATURN_PLACE_COLOR, t->cram, sizeof t->cram);
}

int saturn_uses_find(const SaturnUses *u, const uint8_t *data, size_t size, uint32_t found[SATURN_PLACES], uint32_t *video, uint32_t *plain)
{
    memset(found, 0, SATURN_PLACES * sizeof *found);
    *video = *plain = 0;
    if (size < BLOCK) { *plain = (uint32_t)size; return 1; }
    uint8_t *mark = calloc(size, 1);
    if (!mark) return 0;
    uint64_t out = 1, h = 0, ones = 0;   /* out: FACTOR to the BLOCK; h: the hash without the + 1 of each byte, ones: theirs */
    for (unsigned k = 0; k < BLOCK; k++) { out *= FACTOR; ones = ones * FACTOR + 1; }
    for (size_t k = 0; k < size; k++) {
        h = h * FACTOR + data[k] - (k >= BLOCK ? out * data[k - BLOCK] : 0);
        if (k + 1 < BLOCK) continue;
        const size_t at = k + 1 - BLOCK;
        const uint64_t key = h + ones ? h + ones : 1;
        const size_t i = slot(u, key);
        const uint8_t set = is_plain(data + at) ? 0x80 : u->key[i] ? u->places[i] : 0;
        if (set) for (unsigned b = 0; b < BLOCK; b++) mark[at + b] |= set;
    }
    for (size_t k = 0; k < size; k++) {
        *plain += mark[k] == 0x80;
        *video += (mark[k] & (1u << SATURN_PLACE_VDP1 | 1u << SATURN_PLACE_VDP2)) != 0;
        for (unsigned p = 0; p < SATURN_PLACES; p++) found[p] += mark[k] >> p & 1u;
    }
    free(mark);
    return 1;
}

int saturn_uses_report(const SaturnUses *u, const SaturnImage *image, FILE *out)
{
    SaturnFile *files = NULL;
    const unsigned count = saturn_files(image, &files);
    int ok = 1;
    fprintf(out, "# saturn file uses v1: path\tunpacked\tplain");
    for (unsigned p = 0; p < SATURN_PLACES; p++) fprintf(out, "\t%s", saturn_place_name((SaturnPlace)p));
    fprintf(out, "\tvideo\n");
    for (unsigned i = 0; i < count && ok; i++) {
        const SaturnFile *f = &files[i];
        if (!f->size || f->size > WHOLE_MAX || saturn_file_is_cdda(image, f)) continue;
        uint8_t *data = malloc(f->size);
        size_t size = f->size;
        if (!data) { ok = 0; break; }
        if (!saturn_file_read(image, f, 0, data, f->size)) { free(data); continue; }
        const size_t n = saturn_file_kind(data, size) == SATURN_FILE_PRS ? saturn_prs(data, size, NULL, 0) : 0;
        if (n) {
            uint8_t *whole = malloc(n);
            ok = whole && saturn_prs(data, size, whole, n) == n;
            free(data);
            data = whole; size = n;
        }
        uint32_t found[SATURN_PLACES], video, plain;
        ok = ok && saturn_uses_find(u, data, size, found, &video, &plain);
        free(data);
        if (!ok) break;
        fprintf(out, "%s\t%zu\t%u", f->path, size, plain);
        for (unsigned p = 0; p < SATURN_PLACES; p++) fprintf(out, "\t%u", found[p]);
        fprintf(out, "\t%u\n", video);
    }
    free(files);
    return ok && !ferror(out);
}
