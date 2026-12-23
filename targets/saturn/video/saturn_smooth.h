#ifndef SATURN_SMOOTH_H
#define SATURN_SMOOTH_H
/* The picture halfway between two frames of a game (SATURN_SMOOTH): the shapes of the new frame, moved back half of the way
 * they came since the frame before.  No GPU here: lists in, corners out (tests/saturn_smooth_test.c).
 *
 * A shape is found again by its texture, colour, commands and size, then by its place: the nearest to where the shape of
 * before was going.  Corners at the same place move together, so the faces of a model stay joined, those seen for the
 * first time included.  What is not found stays where the new frame has it. */
#include "../runtime/saturn_vdp.h"
#include <stdlib.h>
#include <string.h>

enum { SMOOTH_SHAPES = 4096, SMOOTH_SLOTS = 8192, SMOOTH_FAR = 64 };   /* FAR: dots a corner may move, on average */

typedef struct { int16_t x, y; } SmoothPoint;
typedef struct {
    uint32_t key;
    uint8_t corners;
    SmoothPoint at[4], move[4];                     /* its corners, and what they moved since the frame before */
} SmoothShape;
typedef struct {
    unsigned count;
    int next[SMOOTH_SHAPES], first[SMOOTH_SLOTS];   /* by key */
    uint8_t taken[SMOOTH_SHAPES];
    SmoothShape shapes[SMOOTH_SHAPES];
} SmoothFrame;
typedef struct {
    SmoothFrame frames[2];
    unsigned current;
    int buffer;                                     /* the frame buffer the current frame is drawn in, -1: none yet */
    uint64_t seen, found;
    struct { uint32_t place, stamp; int x, y, count; } corners[SMOOTH_SLOTS * 2];
    uint32_t stamp;
} Smooth;

static inline uint32_t smooth_hash(uint32_t a) { a ^= a >> 16; a *= 0x9e3779b1u; return a ^ a >> 15; }

static inline void smooth_clear(SmoothFrame *f)
{
    f->count = 0;
    memset(f->first, 0xff, sizeof f->first);
}

static inline void smooth_open(Smooth *m)
{
    memset(m, 0, sizeof *m);
    m->buffer = -1;
    smooth_clear(&m->frames[0]);
    smooth_clear(&m->frames[1]);
}

/* The list now goes to `buffer`: when it is the other one, a frame begins. */
static inline void smooth_begin(Smooth *m, unsigned buffer)
{
    if (m->buffer == (int)buffer) return;
    m->buffer = (int)buffer;
    m->current ^= 1;
    smooth_clear(&m->frames[m->current]);
    memset(m->frames[m->current ^ 1].taken, 0, SMOOTH_SHAPES);
}

static inline unsigned smooth_corner(Smooth *m, SmoothPoint p)
{
    const uint32_t place = (uint16_t)p.x | (uint32_t)(uint16_t)p.y << 16;
    unsigned at = smooth_hash(place) % (SMOOTH_SLOTS * 2);
    while (m->corners[at].stamp == m->stamp && m->corners[at].place != place) at = (at + 1) % (SMOOTH_SLOTS * 2);
    if (m->corners[at].stamp != m->stamp) {
        m->corners[at].stamp = m->stamp; m->corners[at].place = place;
        m->corners[at].x = m->corners[at].y = m->corners[at].count = 0;
    }
    return at;
}

static inline int smooth_half(int sum, int count)    /* half of the mean, to the nearest, ties towards zero */
{
    const int d = 2 * count, n = abs(sum), half = (2 * n + d - 1) / (2 * d);
    return sum < 0 ? -half : half;
}

/* `count` more shapes of the current frame (at most BATCH_SHAPES of the device), in place: their corners and their bounds
 * become those of the picture between. */
static inline void smooth_shapes(Smooth *m, uint32_t (*list)[SATURN_VDP1_SHAPE_WORDS], unsigned count)
{
    SmoothFrame *now = &m->frames[m->current], *before = &m->frames[m->current ^ 1];
    if (!++m->stamp) { memset(m->corners, 0, sizeof m->corners); m->stamp = 1; }
    for (unsigned i = 0; i < count; i++) {
        const uint32_t *w = list[i];
        SmoothShape s = { .corners = w[5] >> 16 == SATURN_VDP1_LINE ? 2 : 4 };
        s.key = smooth_hash(w[4] ^ smooth_hash(w[5] ^ smooth_hash(w[6] ^ smooth_hash(w[7]))));
        for (unsigned c = 0; c < s.corners; c++) s.at[c] = (SmoothPoint){ (int16_t)w[c], (int16_t)(w[c] >> 16) };
        int best = -1, distance = SMOOTH_FAR * s.corners;
        for (int o = before->first[s.key % SMOOTH_SLOTS]; o >= 0; o = before->next[o]) {
            const SmoothShape *b = &before->shapes[o];
            if (b->key != s.key || before->taken[o]) continue;
            int d = 0;
            for (unsigned c = 0; c < s.corners; c++)
                d += abs(s.at[c].x - b->at[c].x - b->move[c].x) + abs(s.at[c].y - b->at[c].y - b->move[c].y);
            if (d < distance) { distance = d; best = o; }
        }
        m->seen++;
        if (best >= 0) {
            m->found++;
            before->taken[best] = 1;
            for (unsigned c = 0; c < s.corners; c++) {
                s.move[c].x = (int16_t)(s.at[c].x - before->shapes[best].at[c].x);
                s.move[c].y = (int16_t)(s.at[c].y - before->shapes[best].at[c].y);
                const unsigned k = smooth_corner(m, s.at[c]);
                m->corners[k].x += s.move[c].x; m->corners[k].y += s.move[c].y; m->corners[k].count++;
            }
        }
        if (now->count < SMOOTH_SHAPES) {
            now->next[now->count] = now->first[s.key % SMOOTH_SLOTS];
            now->first[s.key % SMOOTH_SLOTS] = (int)now->count;
            now->shapes[now->count++] = s;
        }
    }
    for (unsigned i = 0; i < count; i++) {
        uint32_t *w = list[i];
        const unsigned corners = w[5] >> 16 == SATURN_VDP1_LINE ? 2 : 4;
        int x0 = 32767, y0 = 32767, x1 = -32768, y1 = -32768;
        for (unsigned c = 0; c < corners; c++) {
            SmoothPoint p = { (int16_t)w[c], (int16_t)(w[c] >> 16) };
            const unsigned k = smooth_corner(m, p);
            if (m->corners[k].count) {
                p.x = (int16_t)(p.x - smooth_half(m->corners[k].x, m->corners[k].count));
                p.y = (int16_t)(p.y - smooth_half(m->corners[k].y, m->corners[k].count));
            }
            w[c] = (uint16_t)p.x | (uint32_t)(uint16_t)p.y << 16;
            if (p.x < x0) x0 = p.x;
            if (p.x > x1) x1 = p.x;
            if (p.y < y0) y0 = p.y;
            if (p.y > y1) y1 = p.y;
        }
        w[13] = (uint16_t)x0 | (uint32_t)(uint16_t)y0 << 16;
        w[14] = (uint16_t)x1 | (uint32_t)(uint16_t)y1 << 16;
    }
}

/* The VDP2 moves on its own time: a game may write its scrolls a frame after the VDP1 swaps.  So each of them is followed
 * alone: a value that stayed two frames or more is left through the half of the way, one that moves every frame is not touched. */
enum { SMOOTH_SCROLLS = 8, SMOOTH_TABLE = 0x100 };  /* TABLE: rotation parameters A and B */
typedef struct {
    int valid;
    uint8_t now[256][0x120], mixed[256][0x120], held[256][SMOOTH_SCROLLS];
    uint32_t table_at;
    uint8_t table[SMOOTH_TABLE], table_mixed[SMOOTH_TABLE], table_held[2];
} SmoothScreen;

static inline uint32_t smooth_get32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static inline void smooth_put32(uint8_t *p, uint32_t x) { p[0] = (uint8_t)(x >> 24); p[1] = (uint8_t)(x >> 16); p[2] = (uint8_t)(x >> 8); p[3] = (uint8_t)x; }

static inline int smooth_holds(uint8_t *held, int same)   /* 1: it moves now, and stayed long enough before */
{
    const int moves = !same && *held >= 2;
    *held = same ? (uint8_t)(*held < 2 ? *held + 1 : 2) : 1;
    return moves;
}

/* The registers of the 256 lines of a new frame; `follows`: the one after the last given. */
static inline void smooth_lines(SmoothScreen *m, uint8_t (*lines)[0x120], int follows)
{
    static const struct { uint8_t at, fraction; } scrolls[SMOOTH_SCROLLS] = {
        { 0x70, 1 }, { 0x74, 1 }, { 0x80, 1 }, { 0x84, 1 }, { 0x90, 0 }, { 0x92, 0 }, { 0x94, 0 }, { 0x96, 0 } };
    if (!m->valid || !follows) { memset(m->held, 0, sizeof m->held); memset(m->table_held, 0, sizeof m->table_held); }
    memcpy(m->mixed, lines, sizeof m->mixed);
    for (unsigned y = 0; y < 256; y++)
        for (unsigned i = 0; i < SMOOTH_SCROLLS; i++) {
            const unsigned at = scrolls[i].at;
            const uint8_t *before = m->now[y] + at, *now = lines[y] + at;
            if (!smooth_holds(&m->held[y][i], !memcmp(before, now, scrolls[i].fraction ? 3 : 2))) continue;
            uint32_t a = (uint32_t)(before[0] << 8 | before[1]) << 8, b = (uint32_t)(now[0] << 8 | now[1]) << 8;   /* 11 bits, 8 of fraction */
            if (scrolls[i].fraction) { a |= before[2]; b |= now[2]; }
            const int32_t move = (int32_t)((b - a) << 13) >> 13;                  /* around the 2048 dots of the field */
            if (abs(move) > SMOOTH_FAR << 8) continue;
            const uint32_t to = (b - (uint32_t)(move / 2)) & (scrolls[i].fraction ? 0x7ffffu : 0x7ff00u);
            uint8_t *out = m->mixed[y] + at;
            out[0] = (uint8_t)(to >> 16); out[1] = (uint8_t)(to >> 8);
            if (scrolls[i].fraction) out[2] = (uint8_t)to;
        }
    memcpy(m->now, lines, sizeof m->now);
    m->valid = 1;
}

/* The rotation parameters of the same frame, at `at` in the VDP2 memory: starts, steps, matrix, centres and moves.  A set
 * that jumps does so whole. */
static inline void smooth_rotation(SmoothScreen *m, const uint8_t *table, uint32_t at)
{
    static const struct { uint8_t at, bits, reach; } fields[] = {   /* 32-bit fields: `bits` from the top are not used, REACH in units */
        { 0x00, 3, 64 }, { 0x04, 3, 64 }, { 0x08, 3, 64 }, { 0x0c, 13, 1 }, { 0x10, 13, 1 }, { 0x14, 13, 1 }, { 0x18, 13, 1 },
        { 0x1c, 12, 1 }, { 0x20, 12, 1 }, { 0x24, 12, 1 }, { 0x28, 12, 1 }, { 0x2c, 12, 1 }, { 0x30, 12, 1 },
        { 0x44, 2, 64 }, { 0x48, 2, 64 }, { 0x4c, 8, 1 }, { 0x50, 8, 1 } };
    memcpy(m->table_mixed, table, SMOOTH_TABLE);
    if (m->table_at != at) memset(m->table_held, 0, sizeof m->table_held);
    for (unsigned set = 0; set < 2; set++) {
        const uint8_t *before = m->table + set * 0x80, *now = table + set * 0x80;
        uint8_t *out = m->table_mixed + set * 0x80;
        if (!smooth_holds(&m->table_held[set], !memcmp(before, now, 0x54))) continue;
        for (unsigned i = 0; i < sizeof fields / sizeof *fields; i++) {
            const uint32_t a = smooth_get32(before + fields[i].at), b = smooth_get32(now + fields[i].at);
            const int32_t move = (int32_t)((b - a) << fields[i].bits) >> fields[i].bits;
            if (abs(move) > (int32_t)fields[i].reach << 16) { memcpy(out, now, 0x80); break; }
            smooth_put32(out + fields[i].at, b - (uint32_t)(move / 2));
        }
    }
    memcpy(m->table, table, SMOOTH_TABLE);
    m->table_at = at;
}
#endif
