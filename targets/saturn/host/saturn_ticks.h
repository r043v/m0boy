/* The game's own time.  A game keeps the scene it is in and the time spent there in work RAM.  Two builds of different
 * speeds go through the same (scene, time) pairs on different frames, and their loads do not last the same: a pad
 * movie that follows the pairs stays with the game.
 *
 *   SATURN_TICK_ADDR=hex   the 16-bit time (NiGHTS: 060ffc0e)
 *   SATURN_TICK_SCENE=hex  the scene byte, in the same 256-byte page (NiGHTS: 060ffc00)
 *   SATURN_TICK_STATE=hex  optional: a byte of that page that tells steps the time does not, such as the end of a load
 *                          that stops it (NiGHTS: 060ffc38); a preference: a pair is also found without it
 *   SATURN_TICK_TURN=hex   optional: a byte of that page that changes on each turn of the main loop (NiGHTS: 060ffc6d).
 *                          A game that looks at the pad once per turn of two frames sees a press only on the frame that
 *                          begins one: the pads then follow the turns as well
 *                          Out of these turns (loads, menus, films) no rule tells which frame reads the pad: each press is
 *                          tried on the next few frames, in copies of the process that run ahead, and stays where the
 *                          page of the time then looks most like the reference (SATURN_TICK_VERBOSE=1 shows it)
 *                          A scene may also end sooner here: when the reference moves the stick on the last frames of one, a
 *                          copy looks ahead for its end, and its positions are counted back from there; likewise for a
 *                          press around the end of a load, a pair of many frames
 *   SATURN_TICK_LOG=file   one TickRecord per frame, after it ran
 *   SATURN_TICK_PADS=file  the TickRecords of the run the movie is synchronous with: its pads are given by game time.
 *                          "tick" is then the index of the pair in that run */
#ifndef SATURN_TICKS_H
#define SATURN_TICKS_H
#include "saturn.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

enum { TICK_PAGES = 512, TICK_NEAR = 256, TICK_AHEAD = 512,
       TICK_TRIES = 24, TICK_TRIAL = 60, TICK_EARLY = 2, TICK_STALE = 16,
       TICK_LAST = 8, TICK_LOOK = 16,     /* the last frames of a scene; how far to look for its end */
       TICK_LONG = 32 };                  /* frames of a pair that is a load */
/* a press: places tried, frames of a trial, frames it may come early, late */   /* work RAM by 4 KB; bytes around the time; pairs searched */
typedef struct {
    uint32_t frame, tick, sub;    /* the frame that ran, the pairs seen after it, frames since the last one began */
    uint8_t pad[8];               /* the pad record the frame was given */
    uint8_t near[TICK_NEAR];      /* the 256-byte page of the time */
    uint32_t page[TICK_PAGES];    /* hashes */
} TickRecord;

typedef struct { uint32_t first; uint16_t time; uint8_t scene, state; } TickPair;   /* first: the frame after the one that showed it */
typedef struct { uint32_t first, frames; uint16_t lo, hi; uint8_t scene; } TickTurn;   /* the times it showed */
typedef struct { uint32_t first, frames; uint8_t bits[2]; } TickPress;                /* buttons that went down together */
typedef struct {
    uint32_t addr, scene, turn, state, tick, sub, strays;     /* strays: pairs the reference does not have ahead */
    TickPair now;                 /* its time as the reference counts it */
    uint16_t shift;               /* what to add for that: a load that lasts less here leaves the time behind until it restarts */
    FILE *log;
    TickPair *pair;               /* the reference's */
    uint32_t pairs, frames, given;   /* given: the frame of the reference whose pad came last */
    uint8_t (*pads)[8];           /* by frame of the reference */
    TickTurn *turns;              /* the reference's, when the game has a turn counter */
    uint32_t turn_count, at_turn, age;   /* the turn this run is in, frames since it began */
    int turning;                  /* at_turn is known */
    uint8_t counter;
    uint8_t (*near)[TICK_NEAR];   /* the page of the time, by frame of the reference */
    TickPress *press;
    uint32_t presses, press_next; /* the first one not given yet */
    TickPress held;               /* the one placed by trials: the frame of this run it begins on */
    uint32_t held_until;          /* the reference shows it up to here: not to be given twice */
    uint32_t frame;               /* of this run */
    int trial;
    uint32_t look, leave, leave_at;   /* next frame to look ahead on; the frame that ends the scene, here (0: not known) and there */
    uint32_t wait, over, over_tick;   /* the same for a load, the pair over_tick: next look, the frame that ends it (0: not known) */
} Ticks;

static inline const uint8_t *ticks_ram(const Saturn *s, uint32_t addr)
{
    return s->state.wram + ((addr >> 26 & 1u) << 20 | (addr & 0xfffffu));
}

static inline TickPair ticks_read(const Ticks *t, const uint8_t *page)
{
    const uint8_t *time = page + (t->addr & 0xffu);
    return (TickPair){ .time = (uint16_t)(time[0] << 8 | time[1]), .scene = page[t->scene & 0xffu],
                       .state = t->state ? page[t->state & 0xffu] : 0 };
}

static inline int ticks_open(Ticks *t, const Saturn *s)
{
    memset(t, 0, sizeof *t);
    const char *addr = getenv("SATURN_TICK_ADDR"), *scene = getenv("SATURN_TICK_SCENE");
    const char *log = getenv("SATURN_TICK_LOG"), *pads = getenv("SATURN_TICK_PADS");
    if (!addr || !scene) return !log && !pads;
    t->addr = (uint32_t)strtoul(addr, NULL, 16) & ~1u;
    t->scene = (uint32_t)strtoul(scene, NULL, 16);
    if ((t->addr ^ t->scene) & ~0xffu) return 0;
    const char *turn = getenv("SATURN_TICK_TURN"), *state = getenv("SATURN_TICK_STATE");
    if (state && (((t->state = (uint32_t)strtoul(state, NULL, 16)) ^ t->addr) & ~0xffu)) return 0;
    if (turn && (((t->turn = (uint32_t)strtoul(turn, NULL, 16)) ^ t->addr) & ~0xffu)) return 0;
    t->now = ticks_read(t, ticks_ram(s, t->addr & ~0xffu));
    if (log && !(t->log = fopen(log, "wb"))) return 0;
    if (!pads) return 1;
    FILE *f = fopen(pads, "rb");
    if (!f) return 0;
    TickRecord r;
    uint32_t cap = 0, pair_cap = 0, turn_cap = 0;
    TickPair last = t->now;
    while (fread(&r, sizeof r, 1, f) == 1) {
        if (t->frames == cap && !(t->pads = realloc(t->pads, (cap = cap ? 2 * cap : 4096) * sizeof *t->pads))) abort();
        if (t->pairs + 2 > pair_cap && !(t->pair = realloc(t->pair, (pair_cap = pair_cap ? 2 * pair_cap : 4096) * sizeof *t->pair))) abort();
        if (!t->pairs) t->pair[t->pairs++] = last;
        if (t->turn) {
            if (t->frames % 4096 == 0 && !(t->near = realloc(t->near, (t->frames + 4096u) * sizeof *t->near))) abort();
            memcpy(t->near[t->frames], r.near, TICK_NEAR);
        }
        memcpy(t->pads[t->frames++], r.pad, 8);
        const TickPair p = ticks_read(t, r.near);
        if (t->turn) {
            const uint8_t counter = r.near[t->turn & 0xffu];
            if (!t->turn_count || counter != t->counter || p.scene != t->turns[t->turn_count - 1].scene) {
                if (t->turn_count == turn_cap && !(t->turns = realloc(t->turns, (turn_cap = turn_cap ? 2 * turn_cap : 4096) * sizeof *t->turns))) abort();
                t->turns[t->turn_count++] = (TickTurn){ .first = t->frames - 1, .lo = p.time, .scene = p.scene };
                t->counter = counter;
            }
            TickTurn *u = &t->turns[t->turn_count - 1];
            u->hi = p.time;
            u->frames++;
        }
        if (p.time != last.time || p.scene != last.scene || p.state != last.state) {
            last = p;
            last.first = t->frames;
            t->pair[t->pairs++] = last;
        }
    }
    fclose(f);
    if (!t->pairs) return 0;
    t->pair[t->pairs].first = t->frames;
    if (t->turn) for (uint32_t i = 1; i < t->frames; i++) {
        const uint8_t *a = t->pads[i - 1], *b = t->pads[i];
        TickPress e = { .first = i, .frames = 1, .bits = { b[0] & (uint8_t)~a[0], b[1] & (uint8_t)~a[1] } };
        if (!e.bits[0] && !e.bits[1]) continue;
        while (i + e.frames < t->frames && (t->pads[i + e.frames][0] & e.bits[0]) == e.bits[0] && (t->pads[i + e.frames][1] & e.bits[1]) == e.bits[1]) e.frames++;
        if (t->presses % 1024 == 0 && !(t->press = realloc(t->press, (t->presses + 1024u) * sizeof *t->press))) abort();
        t->press[t->presses++] = e;
    }
    return 1;
}

/* The pad of the coming frame: the reference's, as many frames after the pair began.  A press of the few frames skipped
 * when this run is ahead is given late, not lost. */
static uint32_t ticks_place(Ticks *t, Saturn *s, const TickPress *e);
static void ticks_look(Ticks *t, Saturn *s);
static int ticks_near_end(Ticks *t, Saturn *s, const TickPress *e);

static inline int ticks_pad(Ticks *t, Saturn *s, uint8_t pad[8])
{
    if (!t->pads) return 1;
    const uint32_t first = t->pair[t->tick].first, end = t->pair[t->tick + 1].first;
    uint32_t at = first + t->sub;
    if (at >= end) {
        if (end >= t->frames) return 0;   /* past the reference */
        /* a turn of two frames here is two of one there: one frame into the next pair, when that one is a turn */
        const int turn = !t->turns && t->tick + 2 <= t->pairs && t->pair[t->tick + 2].first - end <= 2;
        at = turn ? end : end > first ? end - 1 : first;
    }
    /* turns of two frames: the coming frame begins the next one, or ends the one the last frame began */
    const int regular = t->turning && t->turns[t->at_turn].frames <= 2 && t->at_turn + 1 < t->turn_count;
    if (regular)
        at = t->age ? t->turns[t->at_turn + 1].first : t->turns[t->at_turn].first + t->turns[t->at_turn].frames - 1;
    if (t->turns && !t->trial && t->frame >= t->look) ticks_look(t, s);
    memcpy(pad, t->pads[at], 8);
    /* the axes only: the presses have their own places */
    if (t->leave && t->frame <= t->leave && t->leave_at - (t->leave - t->frame) > at) memcpy(pad + 2, t->pads[t->leave_at - (t->leave - t->frame)] + 2, 6);
    if (t->turns) {
        while (t->press_next < t->presses && t->press[t->press_next].first + TICK_STALE < at) t->press_next++;
        const TickPress *e = t->press + t->press_next;
        if (t->press_next < t->presses && t->frame >= t->held.first + t->held.frames && (regular ? e->first <= at : e->first <= at + TICK_EARLY || (!t->trial && ticks_near_end(t, s, e)))) {
            t->press_next++;
            if (!(regular && e->first == at) && !t->trial) {
                t->held = *e;
                t->held_until = e->first + e->frames;
                t->held.first = t->frame + ticks_place(t, s, e);
            }
        }
        if (at < t->held_until) for (unsigned k = 0; k < 2; k++) pad[k] &= (uint8_t)~t->held.bits[k];
        if (t->frame - t->held.first < t->held.frames) for (unsigned k = 0; k < 2; k++) pad[k] |= t->held.bits[k];
    }
    /* a press on the frames just skipped still counts: a load that ends sooner here jumps over its last ones */
    else if (at > t->given + 1)
        for (uint32_t i = at - t->given <= 5 ? t->given + 1 : at - 4; i < at; i++)
            for (unsigned k = 0; k < 2; k++) pad[k] |= t->pads[i][k] & (uint8_t)~t->pads[i - 1][k];
    t->given = at;
    return 1;
}

/* The turn of the reference this run is in, once its counter moved. */
static inline void ticks_turn(Ticks *t, TickPair p, uint8_t counter)
{
    t->age++;
    if (counter == t->counter && p.scene == t->now.scene) return;
    t->counter = counter;
    t->age = 0;
    t->turning = 0;
    for (uint32_t i = t->at_turn; i < t->turn_count && i < t->at_turn + TICK_AHEAD; i++) {
        const TickTurn *u = &t->turns[i];
        if (u->scene != p.scene || p.time > u->hi) continue;
        if (p.time < u->lo && !(i && u[-1].scene == p.scene && u[-1].hi < p.time)) continue;
        /* a time that ends a turn may begin the next one, and this one just began */
        while (i + 1 < t->turn_count && u[1].scene == p.scene && u[1].lo <= p.time && u[1].hi > u->hi) i++, u++;
        t->at_turn = i;
        t->turning = 1;
        return;
    }
}

static inline void ticks_after(Ticks *t, const Saturn *s, const uint8_t pad[8])
{
    if (!t->addr) return;
    t->frame++;
    const uint8_t *page = ticks_ram(s, t->addr & ~0xffu);
    TickPair p = ticks_read(t, page);
    t->sub++;
    if (t->pads && p.scene != t->now.scene) {
        t->shift = 0;
        const uint32_t from = t->tick, stop = t->pairs - from < TICK_AHEAD ? t->pairs : from + TICK_AHEAD;
        for (uint32_t i = from + 1; i < stop; i++)
            if (t->pair[i].scene == p.scene && t->pair[i - 1].scene != p.scene) { t->shift = (uint16_t)(t->pair[i].time - p.time); break; }
        if (t->shift && !t->trial) fprintf(stderr, "ticks: frame %" PRIu64 ": scene %02x begins at time %04x, %04x in the reference\n",
                                           (uint64_t)s->state.frame, p.scene, p.time, (uint16_t)(p.time + t->shift));
    }
    if (p.time < 2) t->shift = 0;
    p.time = (uint16_t)(p.time + t->shift);
    if (t->turns) ticks_turn(t, p, page[t->turn & 0xffu]);
    if (p.time != t->now.time || p.scene != t->now.scene || p.state != t->now.state) {
        t->now = p;
        if (!t->pads) { t->tick++; t->sub = 0; }
        else {
            /* the next pair of the reference that is this one, or that this one follows before the next (a turn of two
             * frames there, two of one here); time that only went on is near */
            const TickPair *q = t->pair + t->tick;
            const uint32_t ahead = q->scene == p.scene && p.time > q->time ? 16 : TICK_AHEAD;
            const uint32_t stop = t->pairs - t->tick < ahead ? t->pairs : t->tick + ahead;
            uint32_t i = t->tick;
            for (; i < stop; i++) if (t->pair[i].scene == p.scene && t->pair[i].time == p.time && t->pair[i].state == p.state) break;
            const int same = q->scene == p.scene && q->time == p.time;
            if (i == stop) for (i = t->tick; i < stop && !same; i++) {
                q = t->pair + i;
                if (q->scene != p.scene) continue;
                if (i > t->tick && q->time == p.time) break;
                if (i + 1 < t->pairs && q[1].scene == p.scene && q->time < p.time && p.time < q[1].time) break;
            }
            if (i < stop) { if (i != t->tick) { t->tick = i; t->sub = 0; } }
            else if (!t->strays++ && !t->trial) fprintf(stderr, "ticks: frame %" PRIu64 ": scene %02x time %04x is not ahead in the reference (at scene %02x time %04x)\n",
                                           (uint64_t)s->state.frame, p.scene, p.time, t->pair[t->tick].scene, t->pair[t->tick].time);
        }
    }
    if (!t->log) return;
    TickRecord r = { .frame = (uint32_t)s->state.frame, .tick = t->tick, .sub = t->sub };
    memcpy(r.pad, pad, 8);
    memcpy(r.near, page, TICK_NEAR);
    for (unsigned k = 0; k < TICK_PAGES; k++) {
        uint64_t h = 0, w;
        for (unsigned i = 0; i < 4096; i += 8) { memcpy(&w, s->state.wram + 4096u * k + i, 8); h = (h ^ w) * UINT64_C(0x9e3779b97f4a7c15); h ^= h >> 29; }
        r.page[k] = (uint32_t)(h ^ h >> 32);
    }
    fwrite(&r, sizeof r, 1, t->log);
}

/* One frame of the movie; 0: it stops here. */
static inline int ticks_frame(Ticks *t, Saturn *s, uint8_t record[8], uint32_t *steps)
{
    const uint64_t next = s->state.frame + 1;
    if (!ticks_pad(t, s, record)) return 0;
    // what deepeel's set_input writes for a 3D control pad: the mask on port 1, the four axes in the order the
    // INTBACK report carries them (X, Y, R, L)
    s->state.pad[0] = (uint16_t)(record[0] | record[1] << 8);
    s->state.pad[1] = 0;
    s->state.pad3d_enabled = 1;
    memcpy(s->state.pad3d_axes, record + 2, 4);
    *steps += saturn_run(s, UINT32_MAX, next);
    if (s->state.frame != next) return 0;
    ticks_after(t, s, record);
    return 1;
}

/* Whether the scene ends within the coming frames, when the reference moves the stick on the last ones of its own. */
static void ticks_look(Ticks *t, Saturn *s)
{
    t->look = t->frame + TICK_LOOK / 2;
    t->leave = 0;
    const uint32_t stop = t->pairs - t->tick < 2 * TICK_AHEAD ? t->pairs : t->tick + 2 * TICK_AHEAD;
    uint32_t i = t->tick, moves = 0;
    if (t->pair[i].scene != t->now.scene) return;
    while (i < stop && t->pair[i].scene == t->now.scene) i++;
    if (i == stop) return;
    const uint32_t end = t->pair[i].first - 1;   /* the frame that showed the next scene */
    for (uint32_t k = end > TICK_LAST ? end - TICK_LAST + 1 : 1; k <= end; k++) moves |= (uint32_t)memcmp(t->pads[k - 1] + 2, t->pads[k] + 2, 6);
    if (!moves) return;
    int ends[2];
    fflush(NULL);
    if (pipe(ends)) abort();
    const pid_t child = fork();
    if (child < 0) abort();
    if (!child) {
        uint32_t n = 0, steps = 0;
        t->trial = 1;
        t->log = NULL;
        const uint8_t scene = t->now.scene;
        for (uint32_t k = 0; k < TICK_LOOK && !n; k++) {
            uint8_t record[8] = {0};
            if (!ticks_frame(t, s, record, &steps)) break;
            if (t->now.scene != scene) n = t->now.scene == t->pair[i].scene ? k + 1 : TICK_LOOK + 1;
        }
        _exit(write(ends[1], &n, sizeof n) != sizeof n);
    }
    uint32_t n = 0;
    close(ends[1]);
    if (read(ends[0], &n, sizeof n) != sizeof n) n = 0;
    close(ends[0]);
    waitpid(child, NULL, 0);
    if (!n || n > TICK_LOOK) return;
    t->leave = t->frame + n - 1;
    t->leave_at = end;
    t->look = t->leave + 1;
    if (getenv("SATURN_TICK_VERBOSE")) fprintf(stderr, "ticks: scene %02x ends on frame %" PRIu32 ", %" PRIu32 " in the reference\n", t->now.scene, t->leave + 1, end + 1);
}

/* Whether a press the reference has around the end of the load this run is in is due: the load may end sooner here. */
static int ticks_near_end(Ticks *t, Saturn *s, const TickPress *e)
{
    const uint32_t tick = t->tick, end = t->pair[tick + 1].first;
    if (tick + 1 >= t->pairs || end - t->pair[tick].first < TICK_LONG || e->first + TICK_LAST < end || e->first > end + TICK_LAST) return 0;
    if (t->over_tick != tick) t->over = 0, t->over_tick = tick, t->wait = t->frame;
    if (!t->over && t->frame >= t->wait) {
        t->wait = t->frame + TICK_LOOK / 2;
        int ends[2];
        fflush(NULL);
        if (pipe(ends)) abort();
        const pid_t child = fork();
        if (child < 0) abort();
        if (!child) {
            uint32_t n = 0, steps = 0;
            t->trial = 1;
            t->log = NULL;
            for (uint32_t k = 0; k < TICK_LOOK && !n; k++) {
                uint8_t record[8] = {0};
                if (!ticks_frame(t, s, record, &steps)) break;
                if (t->tick != tick) n = k + 1;
            }
            _exit(write(ends[1], &n, sizeof n) != sizeof n);
        }
        uint32_t n = 0;
        close(ends[1]);
        if (read(ends[0], &n, sizeof n) != sizeof n) n = 0;
        close(ends[0]);
        waitpid(child, NULL, 0);
        if (n) t->over = t->frame + n;   /* the first frame after the one that shows the next pair, as `end` */
    }
    return t->over && t->frame + end + TICK_EARLY >= t->over + e->first;
}

/* How far this run is from the reference over the coming frames: bytes of the page of the time that differ. */
static uint32_t ticks_distance(Ticks *t, Saturn *s)
{
    uint32_t sum = 0, steps = 0;
    for (unsigned n = 0; n < TICK_TRIAL; n++) {
        uint8_t record[8] = {0};
        if (!ticks_frame(t, s, record, &steps)) return UINT32_MAX;
        const uint8_t *page = ticks_ram(s, t->addr & ~0xffu);
        const TickPair *p = t->pair + t->tick;
        uint32_t best = TICK_NEAR;
        for (uint32_t i = p->first ? p->first - 1 : 0; i < p[1].first && i < t->frames; i++) {
            uint32_t d = 0;
            for (unsigned k = 0; k < TICK_NEAR; k++) d += t->near[i][k] != page[k];
            if (d < best) best = d;
        }
        sum += best;
    }
    return sum;
}

/* The frame, from the coming one, on which a press leaves the game closest to the reference. */
static uint32_t ticks_place(Ticks *t, Saturn *s, const TickPress *e)
{
    int pipes[TICK_TRIES];
    pid_t child[TICK_TRIES];
    uint32_t score[TICK_TRIES], best = 0;
    fflush(NULL);
    for (uint32_t i = 0; i < TICK_TRIES; i++) {
        int ends[2];
        if (pipe(ends)) abort();
        if (!(child[i] = fork())) {
            t->trial = 1;
            t->log = NULL;
            t->held.first = t->frame + i;
            const uint32_t d = ticks_distance(t, s);
            _exit(write(ends[1], &d, sizeof d) != sizeof d);
        }
        if (child[i] < 0) abort();
        close(ends[1]);
        pipes[i] = ends[0];
    }
    for (uint32_t i = 0; i < TICK_TRIES; i++) {
        if (read(pipes[i], &score[i], sizeof score[i]) != sizeof score[i]) score[i] = UINT32_MAX;
        close(pipes[i]);
        waitpid(child[i], NULL, 0);
        if (score[i] < score[best]) best = i;
    }
    if (getenv("SATURN_TICK_VERBOSE")) {
        fprintf(stderr, "ticks: press %02x%02x of frame %" PRIu32 ": frame %" PRIu32 "+%" PRIu32 " (", e->bits[0], e->bits[1], e->first + 1, t->frame + 1, best);
        for (uint32_t i = 0; i < TICK_TRIES; i++) fprintf(stderr, "%s%" PRIu32, i ? " " : "", score[i]);
        fprintf(stderr, ")\n");
    }
    return best;
}

static inline void ticks_close(Ticks *t)
{
    if (t->log) fclose(t->log);
    if (t->pads) fprintf(stderr, "ticks: pair %" PRIu32 " of %" PRIu32 " in the reference, %" PRIu32 " strays\n", t->tick, t->pairs - 1, t->strays);
}
#endif
