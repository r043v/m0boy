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
 *                          A scene may also end sooner or later here: when the pad of the reference changes on the last
 *                          frames of one, a copy looks ahead for its end, and these frames are counted back from there;
 *                          likewise for a press around the end of a load, a pair of many frames
 *                          How long a scene sets up before its first turn may differ by a frame, and that turn is then
 *                          played before or after the game has read the pad: the last byte of a pad record holds both
 *                          SH-2s for so many times TICK_STALL cycles, tried like a press on the first frames of a scene.
 *                          A movie made of the pads of the log keeps it
 *                          The scene may also begin on the other frame of a turn here: when its end is known ahead, the
 *                          waits are tried in pairs, on the frame that ends it and on the next one
 *                          With SATURN_TICK_PLACE the waits and a stick given a few frames late are tried together, on the
 *                          places alone: a scene entered as in the reference is then an exact copy of it
 *                          The stick is read once per turn too, and the game smooths its last readings: when it moves on
 *                          the first frames of a scene, it is tried a few frames early and late
 *   SATURN_TICK_PLACE=hex,hex...  optional: 32-bit 16.16 numbers of that page.  The first two are where the player is
 *                          (NiGHTS: 060ffcc4,060ffcc8), the others anything that goes along, such as the camera
 *                          (060ffca0,060ffca4,060ffca8).  The trials then prefer the copy that stays near the
 *                          reference's, and a player that strays from its place is steered back: small changes of the
 *                          stick are tried for a few frames at a time
 *   SATURN_TICK_RESUME=file, SATURN_TICK_UNTIL=n  the first n frames take the pads of this earlier log as they are: no trials
 *   SATURN_TICK_LOG=file   one TickRecord per frame, after it ran
 *   SATURN_TICK_PADS=file  the TickRecords of the run the movie is synchronous with: its pads are given by game time.
 *                          "tick" is then the index of the pair in that run */
#ifndef SATURN_TICKS_H
#define SATURN_TICKS_H
#include "saturn.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#else
/* No fork: a movie is replayed as it is, adapting one to this build (SATURN_TICK_PADS) is refused by ticks_open(). */
#include <io.h>
#include <process.h>
#include <sys/types.h>
#undef near   /* windows.h */
#undef far
static inline int pipe(int ends[2]) { ends[0] = ends[1] = -1; return -1; }
static inline pid_t fork(void) { return -1; }
static inline pid_t waitpid(pid_t child, int *status, int options) { (void)child; (void)status; (void)options; return -1; }
#endif

enum { TICK_PAGES = 512, TICK_NEAR = 256, TICK_AHEAD = 512,   /* work RAM by 4 KB; bytes around the time; pairs searched */
       TICK_TRIES = 25, TICK_TRIAL = 60, TICK_EARLY = 2, TICK_LEAD = 4, TICK_STALE = 16,   /* a press: places tried, frames of a trial, frames it may come early (in turns: the second), late */
       TICK_LAST = 32, TICK_LOOK = 48,    /* the last frames of a scene; how far to look for its end */
       TICK_NEAR_END = 8, TICK_NEAR_LOOK = 16,   /* the same for a load */
       TICK_LONG = 32,                    /* frames of a pair that is a load */
       TICK_WAITS = 8,                    /* waits tried on each of the first frames of a scene, 1/6 frame apart */
       TICK_WINDOW = 6,                   /* frames around the turn where the places are looked for */
       TICK_LATE = 4,                     /* the same tried together with the waits: frames late */
       TICK_LAGS = 9, TICK_LAG_FRAMES = 16,   /* the stick: shifts tried, frames of the scene they apply to */
       TICK_STEERS = 17, TICK_STEER_FRAMES = 12, TICK_STEER_REST = 192,   /* changes of the stick tried, frames they last, longest pause */
       TICK_FAR = 256, TICK_OFF = 8,      /* places, in quarters of a pixel: the most that counts, what is steered */
       TICK_PLACES = 8, TICK_SETUP = 16,  /* places at most; frames a scene takes to put things in place */
       TICK_DRIFT = 64,                   /* how far the time may be from the count of turns */
       TICK_STALL = 20000 };              /* cycles, about 1/24 of a frame */
typedef struct {
    uint32_t frame, tick, sub;    /* the frame that ran, the pairs seen after it, frames since the last one began */
    uint8_t pad[8];               /* the pad record the frame was given */
    uint8_t near[TICK_NEAR];      /* the 256-byte page of the time */
    uint32_t page[TICK_PAGES];    /* hashes */
} TickRecord;

typedef struct { uint32_t first, time; uint8_t scene, state; } TickPair;   /* first: the frame after the one that showed it */
typedef struct { uint32_t first, frames, lo, hi; uint8_t scene; } TickTurn;   /* the times it showed */
typedef struct { uint32_t first, frames; uint8_t bits[2]; } TickPress;                /* buttons that went down together */
typedef struct {
    uint8_t place[TICK_PLACES];   /* offsets in the page */
    unsigned places;              /* 0: none */
    int steer[2];                 /* added to the stick up to steer_until */
    uint32_t steer_until, steer_next, steer_rest;
    uint32_t addr, scene, turn, state, tick, sub, strays;     /* strays: pairs the reference does not have ahead */
    TickPair now;                 /* its time as the reference counts it */
    uint32_t raw, epoch;          /* the time as the game keeps it, what its 16 bits have lost */
    uint32_t shift;               /* what to add for that: a load that lasts less here leaves the time behind until it restarts */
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
    uint32_t held_from, held_until;          /* the reference shows it on these: not to be given twice */
    uint32_t frame;               /* of this run */
    int trial;                    /* a copy of the process: 1 tries a press, 2 looks for the end of the scene */
    uint32_t look, looked;        /* next and last frame to look ahead on */
    uint32_t stall, stall_at, stall_next;   /* a wait, the frame that has it, the wait of the frame after */
    uint32_t scored, ruled;       /* what the last trials gave: the best, the one of the rule */
    int settled;                  /* the scene to come was tried from the frame before it */
    uint32_t began;               /* the frame that showed the scene */
    int entered;                  /* the last frame began a scene */
    int lag;                      /* the stick of the reference is given so many frames late (or early), up to lag_until */
    uint32_t lag_until;
    uint32_t late, late_until;    /* the stick given so many frames of this run late, up to late_until */
    uint8_t stick[8][4];          /* what it was on the last frames */
    FILE *resume;                 /* a log of this run up to `until` */
    uint32_t until;
    uint32_t leave, leave_at;     /* the frame that ends the scene, here (0: not within TICK_LOOK of `looked`) and there (0: nothing to count back) */
    uint32_t wait, over, over_tick;   /* the same for a load, the pair over_tick: next look, the frame that ends it (0: not known) */
} Ticks;

static inline const uint8_t *ticks_ram(const Saturn *s, uint32_t addr)
{
    return s->state.wram + ((addr >> 26 & 1u) << 20 | (addr & 0xfffffu));
}

static inline TickPair ticks_read(const Ticks *t, const uint8_t *page)
{
    const uint8_t *time = page + (t->addr & 0xffu);
    return (TickPair){ .time = (uint32_t)(time[0] << 8 | time[1]), .scene = page[t->scene & 0xffu],
                       .state = t->state ? page[t->state & 0xffu] : 0 };
}

/* A time that runs past 16 bits goes on; one that starts again does not. */
static inline TickPair ticks_unwrap(Ticks *t, TickPair p)
{
    if (p.time < t->raw) t->epoch = t->raw >= 0xff00u && p.time < 0x100u ? t->epoch + 0x10000u : 0;
    t->raw = p.time;
    p.time += t->epoch;
    return p;
}

static inline int ticks_open(Ticks *t, const Saturn *s)
{
    memset(t, 0, sizeof *t);
    const char *addr = getenv("SATURN_TICK_ADDR"), *scene = getenv("SATURN_TICK_SCENE");
    const char *log = getenv("SATURN_TICK_LOG"), *pads = getenv("SATURN_TICK_PADS");
#ifdef _WIN32
    if (pads) return 0;
#endif
    if (!addr || !scene) return !log && !pads;
    t->addr = (uint32_t)strtoul(addr, NULL, 16) & ~1u;
    t->scene = (uint32_t)strtoul(scene, NULL, 16);
    if ((t->addr ^ t->scene) & ~0xffu) return 0;
    const char *turn = getenv("SATURN_TICK_TURN"), *state = getenv("SATURN_TICK_STATE");
    if (state && (((t->state = (uint32_t)strtoul(state, NULL, 16)) ^ t->addr) & ~0xffu)) return 0;
    if (turn && (((t->turn = (uint32_t)strtoul(turn, NULL, 16)) ^ t->addr) & ~0xffu)) return 0;
    const char *place = getenv("SATURN_TICK_PLACE");
    while (place && *place) {
        char *end;
        const uint32_t at = (uint32_t)strtoul(place, &end, 16);
        if (end == place || (at ^ t->addr) & ~0xffu || (at & 0xffu) > TICK_NEAR - 4 || t->places == TICK_PLACES) return 0;
        t->place[t->places++] = (uint8_t)at;
        place = *end == ',' ? end + 1 : end;
    }
    if (t->places == 1) return 0;
    t->now = ticks_read(t, ticks_ram(s, t->addr & ~0xffu));
    if (log && !(t->log = fopen(log, "wb"))) return 0;
    if (!pads) return 1;
    const char *resume = getenv("SATURN_TICK_RESUME"), *until = getenv("SATURN_TICK_UNTIL");
    if (resume && until) {
        t->until = (uint32_t)strtoul(until, NULL, 10);
        if (!(t->resume = fopen(resume, "rb"))) return 0;
    }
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
        const TickPair p = ticks_unwrap(t, ticks_read(t, r.near));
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
    t->raw = t->epoch = 0;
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
static uint32_t ticks_place(Ticks *t, Saturn *s, const TickPress *e, int exact, uint32_t due);
static void ticks_enter(Ticks *t, Saturn *s, uint32_t at);
static void ticks_stick(Ticks *t, Saturn *s, uint32_t at);
static void ticks_look(Ticks *t, Saturn *s);
static void ticks_steer(Ticks *t, Saturn *s);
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
    if (t->turns && !t->trial && t->entered) { if (!t->settled) ticks_enter(t, s, at); t->settled = 0; }
    t->entered = 0;
    if (t->turns && !t->trial && t->frame >= t->look) ticks_look(t, s);
    /* the last turn before the scene shows may read the stick already: tried from there too */
    if (t->leave && !t->trial && t->frame == t->leave) { ticks_enter(t, s, t->leave_at); t->settled = t->places != 0; }
    int counted = 0;   /* from the end of the scene: exact, a press need not come early */
    if (t->leave_at) {
        const uint32_t last = t->leave ? t->leave : t->looked + TICK_LOOK;   /* the scene lasts at least until then */
        const uint32_t left = last > t->frame ? last - t->frame : 0;
        const uint32_t back = t->leave_at > left ? t->leave_at - left : 0;
        /* turns that agree to a frame or two are in step already */
        if ((t->leave ? t->frame <= last : back < at) && !(regular && back <= at + 2 && at <= back + 2)) at = back, counted = t->leave != 0;
    }
    memcpy(pad, t->pads[at], 8);
    if (t->frame < t->lag_until) {
        const int64_t from = (int64_t)at - t->lag;
        memcpy(pad + 2, t->pads[from < 0 ? 0 : from >= t->frames ? t->frames - 1 : from] + 2, 4);
    }
    memcpy(t->stick[t->frame % 8], pad + 2, 4);
    if (t->frame < t->late_until && t->late <= t->frame) memcpy(pad + 2, t->stick[(t->frame - t->late) % 8], 4);
    if (t->places && regular && !t->trial && t->frame >= t->steer_next) ticks_steer(t, s);
    if (t->frame < t->steer_until) for (unsigned k = 0; k < 2; k++) {
        const int v = pad[2 + k] + t->steer[k];
        pad[2 + k] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
    }
    if (t->turns) {
        /* a long press ends with the reference's: the frames since it began may not last the same */
        if (t->frame > t->held.first && (regular && t->held.frames > TICK_STALE ? at >= t->held_until : t->frame - t->held.first >= t->held.frames)) t->held.frames = 0;
        while (t->press_next < t->presses && t->press[t->press_next].first + TICK_STALE < at) t->press_next++;
        const TickPress *e = t->press + t->press_next;
        const uint32_t lead = t->places ? TICK_LEAD : 0;   /* the game may take it a turn sooner there */
        if (t->press_next < t->presses && !t->held.frames && (regular ? e->first <= at + lead : e->first <= at + (counted ? 0 : TICK_EARLY) || (!t->trial && ticks_near_end(t, s, e)))) {
            t->press_next++;
            const int exact = regular && e->first >= at;
            if (!(exact && t->trial) && t->trial != 1) {
                t->held = *e;
                t->held_from = e->first;
                t->held_until = e->first + e->frames;
                t->held.first = t->frame + (t->trial ? 0 : ticks_place(t, s, e, exact, exact ? e->first - at : 0));   /* the copy that looks for the end gives it too: it may be the cause */
            }
        }
        if (at >= t->held_from && at < t->held_until) for (unsigned k = 0; k < 2; k++) pad[k] &= (uint8_t)~t->held.bits[k];
        if (t->held.frames && t->frame >= t->held.first) for (unsigned k = 0; k < 2; k++) pad[k] |= t->held.bits[k];
    }
    /* a press on the frames just skipped still counts: a load that ends sooner here jumps over its last ones */
    else if (at > t->given + 1)
        for (uint32_t i = at - t->given <= 5 ? t->given + 1 : at - 4; i < at; i++)
            for (unsigned k = 0; k < 2; k++) pad[k] |= t->pads[i][k] & (uint8_t)~t->pads[i - 1][k];
    t->given = at;
    return 1;
}

/* Between two pages, the first `n` places, each up to TICK_FAR, in pixels / 2^(16 - shift). */
static uint32_t ticks_apart(const Ticks *t, const uint8_t *a, const uint8_t *b, unsigned n, unsigned shift)
{
    const uint32_t far = (uint32_t)TICK_FAR << (14u - shift);
    uint32_t sum = 0;
    for (unsigned i = 0; i < n && i < t->places; i++) {
        const unsigned k = t->place[i];
        const int64_t x = (int32_t)((uint32_t)a[k] << 24 | (uint32_t)a[k + 1] << 16 | (uint32_t)a[k + 2] << 8 | a[k + 3]);
        const int64_t y = (int32_t)((uint32_t)b[k] << 24 | (uint32_t)b[k + 1] << 16 | (uint32_t)b[k + 2] << 8 | b[k + 3]);
        const int64_t d = (x < y ? y - x : x - y) >> shift;
        sum += d < far ? (uint32_t)d : far;
    }
    return sum;
}

static uint32_t ticks_turn_apart(const Ticks *t, uint32_t turn, const uint8_t *page)
{
    uint32_t best = UINT32_MAX;
    for (uint32_t i = t->turns[turn].first, end = i + t->turns[turn].frames; i < end; i++) {
        const uint32_t d = ticks_apart(t, t->near[i], page, 2, 14);
        if (d < best) best = d;
    }
    return best;
}

/* The turn of the reference this run is in, once its counter moved.  The game moves by one step per turn, and its time by
 * the frames that went by: a slow turn, there or here, puts the times apart and not the steps.  So the turns are counted;
 * the time tells the first ones of a scene, and wins when the player is nearer to the place it leads to. */
static inline void ticks_turn(Ticks *t, TickPair p, const uint8_t *page)
{
    const uint8_t counter = page[t->turn & 0xffu];
    t->age++;
    if (counter == t->counter && p.scene == t->now.scene) return;
    const uint32_t next = t->turning && p.scene == t->now.scene && t->frame - t->began > TICK_TRIAL ? t->at_turn + 1 : t->turn_count;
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
        break;
    }
    if (!t->places || next >= t->turn_count || t->turns[next].scene != p.scene) return;
    const int drift = (int32_t)(p.time - t->turns[next].lo);
    if (drift > TICK_DRIFT || drift < -TICK_DRIFT) return;
    if (t->turning && ticks_turn_apart(t, t->at_turn, page) + TICK_OFF < ticks_turn_apart(t, next, page)) return;
    t->at_turn = next;
    t->turning = 1;
}

static inline void ticks_after(Ticks *t, const Saturn *s, const uint8_t pad[8])
{
    if (!t->addr) return;
    t->frame++;
    const uint8_t *page = ticks_ram(s, t->addr & ~0xffu);
    TickPair p = ticks_unwrap(t, ticks_read(t, page));
    t->sub++;
    if (t->pads && p.scene != t->now.scene) {
        t->shift = 0;
        t->leave = t->leave_at = 0;
        t->look = t->frame;
        t->entered = 1;
        t->began = t->frame;
        const uint32_t from = t->tick, stop = t->pairs - from < TICK_AHEAD ? t->pairs : from + TICK_AHEAD;
        for (uint32_t i = from + 1; i < stop; i++)
            if (t->pair[i].scene == p.scene && t->pair[i - 1].scene != p.scene) { t->shift = t->pair[i].time - p.time; break; }
        if (t->shift && !t->trial) fprintf(stderr, "ticks: frame %" PRIu64 ": scene %02x begins at time %04x, %04x in the reference\n",
                                           (uint64_t)s->state.frame, p.scene, p.time, p.time + t->shift);
    }
    if (p.time < 2) t->shift = 0;
    p.time += t->shift;
    if (t->turns) ticks_turn(t, p, page);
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

static inline void ticks_stall(Saturn *s, const uint8_t record[8]) { s->bus_halt += record[7] * (uint32_t)TICK_STALL; }

/* One frame of the movie; 0: it stops here. */
static inline int ticks_frame(Ticks *t, Saturn *s, uint8_t record[8], uint32_t *steps)
{
    const uint64_t next = s->state.frame + 1;
    if (t->frame < t->until) {
        TickRecord r;
        if (fread(&r, sizeof r, 1, t->resume) != 1) return 0;
        memcpy(record, r.pad, 8);
        t->entered = 0;
        t->look = t->frame + 1;
    } else if (!ticks_pad(t, s, record)) return 0;
    // what deepeel's set_input writes for a 3D control pad: the mask on port 1, the four axes in the order the
    // INTBACK report carries them (X, Y, R, L)
    if (t->stall && t->frame >= t->stall_at) { record[7] = (uint8_t)t->stall; t->stall = t->stall_next; t->stall_next = 0; }
    ticks_stall(s, record);
    s->state.pad[0] = (uint16_t)(record[0] | record[1] << 8);
    s->state.pad[1] = 0;
    s->state.pad3d_enabled = 1;
    memcpy(s->state.pad3d_axes, record + 2, 4);
    *steps += saturn_run(s, UINT32_MAX, next);
    if (s->state.frame != next) return 0;
    ticks_after(t, s, record);
    return 1;
}

/* Whether the scene ends within the coming frames, when the pad of the reference changes on the last ones of its own. */
static void ticks_look(Ticks *t, Saturn *s)
{
    t->look = t->frame + TICK_LOOK / 2;
    t->looked = t->frame;
    t->leave = t->leave_at = 0;
    const uint32_t stop = t->pairs - t->tick < 2 * TICK_AHEAD ? t->pairs : t->tick + 2 * TICK_AHEAD;
    uint32_t i = t->tick, moves = 0;
    if (t->pair[i].scene != t->now.scene) return;
    while (i < stop && t->pair[i].scene == t->now.scene) i++;
    if (i == stop) return;
    const uint32_t end = t->pair[i].first - 1;   /* the frame that showed the next scene */
    for (uint32_t k = end > TICK_LAST ? end - TICK_LAST + 1 : 1; k <= end; k++) moves |= (uint32_t)memcmp(t->pads[k - 1], t->pads[k], 8);
    if (!moves) return;
    int ends[2];
    fflush(NULL);
    if (pipe(ends)) abort();
    const pid_t child = fork();
    if (child < 0) abort();
    if (!child) {
        uint32_t n = 0, steps = 0;
        t->trial = 2;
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
    if (n > TICK_LOOK) return;   /* another scene than there */
    t->leave_at = end;
    if (!n) return;
    t->leave = t->frame + n - 1;
    t->look = t->leave + 1;
    if (getenv("SATURN_TICK_VERBOSE")) fprintf(stderr, "ticks: scene %02x ends on frame %" PRIu32 ", %" PRIu32 " in the reference\n", t->now.scene, t->leave + 1, end + 1);
}

/* Whether a press the reference has around the end of the load this run is in is due: the load may end sooner here. */
static int ticks_near_end(Ticks *t, Saturn *s, const TickPress *e)
{
    const uint32_t tick = t->tick, end = t->pair[tick + 1].first;
    if (tick + 1 >= t->pairs || end - t->pair[tick].first < TICK_LONG || e->first + TICK_NEAR_END < end || e->first > end + TICK_NEAR_END) return 0;
    if (t->over_tick != tick) t->over = 0, t->over_tick = tick, t->wait = t->frame;
    if (!t->over && t->frame >= t->wait) {
        t->wait = t->frame + TICK_NEAR_LOOK / 2;
        int ends[2];
        fflush(NULL);
        if (pipe(ends)) abort();
        const pid_t child = fork();
        if (child < 0) abort();
        if (!child) {
            uint32_t n = 0, steps = 0;
            t->trial = 1;
            t->log = NULL;
            for (uint32_t k = 0; k < TICK_NEAR_LOOK && !n; k++) {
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

/* From the page to the frame of the reference's turn, or pair, most like it. */
typedef enum { TICK_PLAYER, TICK_ALL, TICK_FINE } TickMeasure;   /* where the player is; the bytes that differ and the places; the places, finely */
static uint32_t ticks_unlike(const Ticks *t, const uint8_t *page, TickMeasure m)
{
    const TickPair *p = t->pair + t->tick;
    const TickTurn *u = t->places && t->turning && t->frame - t->began > TICK_TRIAL ? t->turns + t->at_turn : NULL;
    uint32_t first = u ? u->first : p->first ? p->first - 1 : 0, end = u ? u->first + u->frames : p[1].first, best = UINT32_MAX;
    /* the time may be a turn or two off here, and a copy that is exact must show */
    if (m == TICK_FINE) first = first > TICK_WINDOW ? first - TICK_WINDOW : 0, end += TICK_WINDOW;
    for (uint32_t i = first; i < end && i < t->frames; i++) {
        uint32_t d = ticks_apart(t, t->near[i], page, m == TICK_PLAYER ? 2 : TICK_PLACES, m == TICK_FINE ? 8 : 14);
        if (m == TICK_ALL) for (unsigned k = 0; k < TICK_NEAR; k++) d += t->near[i][k] != page[k];
        if (d < best) best = d;
    }
    return best;
}

/* How far this run is from the reference over the coming frames.  A wait shows in the speed the player enters with, a tenth
 * of a pixel per turn, that the other bytes of the page would drown: only the places count then, once the scene is set up. */
static uint32_t ticks_distance(Ticks *t, Saturn *s, TickMeasure m)
{
    uint32_t sum = 0, steps = 0;
    for (unsigned n = 0; n < TICK_TRIAL; n++) {
        uint8_t record[8] = {0};
        if (!ticks_frame(t, s, record, &steps)) return UINT32_MAX;
        const uint32_t d = ticks_unlike(t, ticks_ram(s, t->addr & ~0xffu), m);
        if (d != UINT32_MAX && (m == TICK_ALL || n >= TICK_SETUP)) sum += d;
    }
    return sum;
}

static void ticks_wait(Ticks *t, uint32_t i)
{
    t->stall_next = 0;
    t->stall_at = t->frame;
    if (t->leave && t->frame == t->leave) {   /* the scene begins on the coming frame: waits there and on the next one */
        t->stall = 8 * (i / 5);
        t->stall_next = 8 * (i % 5);
        if (!t->stall) t->stall = t->stall_next, t->stall_next = 0, t->stall_at++;
        return;
    }
    t->stall = i ? 4 * ((i - 1) % TICK_WAITS + 1) : 0;
    t->stall_at += i ? (i - 1) / TICK_WAITS : 0;
}

static void ticks_shift(Ticks *t, uint32_t i) { t->lag = i & 1u ? (int)(i + 1u) / 2 : -(int)(i / 2u); }   /* 0, 1, -1, 2, -2... */

/* What the copies try: a press `i` frames after the coming one, the wait `i` (0: none), the stick shifted, the stick changed. */
typedef enum { TICK_PRESS, TICK_WAIT, TICK_STICK, TICK_STEER } TickKind;

static void ticks_turn_stick(Ticks *t, uint32_t i)   /* 0: as it is; then eight ways, a little and more */
{
    static const int8_t way[8][2] = { {1, 0}, {-1, 0}, {0, 1}, {0, -1}, {1, 1}, {-1, -1}, {1, -1}, {-1, 1} };
    const int by = i > 8 ? 72 : 24;
    for (unsigned k = 0; k < 2; k++) t->steer[k] = i ? by * way[(i - 1) % 8][k] : 0;
}

/* The best of the copies.  keep: not for a small gain, the one numbered `rule` is. */
static uint32_t ticks_best(Ticks *t, Saturn *s, TickKind kind, const TickPress *e, int keep, uint32_t rule)
{
    const uint32_t tries = kind == TICK_STICK ? TICK_LAGS : kind == TICK_STEER ? TICK_STEERS : TICK_TRIES;
    int pipes[TICK_TRIES];
    pid_t child[TICK_TRIES];
    uint32_t score[TICK_TRIES], best = rule;
    fflush(NULL);
    for (uint32_t i = 0; i < tries; i++) {
        int ends[2];
        if (pipe(ends)) abort();
        if (!(child[i] = fork())) {
            t->trial = 1;
            t->log = NULL;
            if (kind == TICK_PRESS) t->held.first = t->frame + i;
            else if (kind == TICK_WAIT) ticks_wait(t, i);
            else if (kind == TICK_STICK) ticks_shift(t, i);
            else ticks_turn_stick(t, i);
            const uint32_t d = ticks_distance(t, s, kind == TICK_WAIT && t->places ? TICK_FINE : TICK_ALL);
            _exit(write(ends[1], &d, sizeof d) != sizeof d);
        }
        if (child[i] < 0) abort();
        close(ends[1]);
        pipes[i] = ends[0];
    }
    for (uint32_t i = 0; i < tries; i++) {
        if (read(pipes[i], &score[i], sizeof score[i]) != sizeof score[i]) score[i] = UINT32_MAX;
        close(pipes[i]);
        waitpid(child[i], NULL, 0);
        if (score[i] < score[best]) best = i;
    }
    t->scored = score[best], t->ruled = score[rule];
    if (keep && score[best] > score[rule] - score[rule] / (kind == TICK_PRESS ? 8 : kind == TICK_WAIT && !t->places ? 8 : 32)) best = rule;
    if (getenv("SATURN_TICK_VERBOSE")) {
        if (kind == TICK_PRESS) fprintf(stderr, "ticks: press %02x%02x of frame %" PRIu32 ": frame %" PRIu32 "+%" PRIu32 " (", e->bits[0], e->bits[1], e->first + 1, t->frame + 1, best);
        else fprintf(stderr, "ticks: %s before frame %" PRIu32 ": number %" PRIu32 " (", kind == TICK_WAIT ? "wait" : kind == TICK_STICK ? "stick" : "steer", t->frame + 1, best);
        for (uint32_t i = 0; i < tries; i++) fprintf(stderr, "%s%" PRIu32, i ? " " : "", score[i]);
        fprintf(stderr, ")\n");
    }
    return best;
}

/* The frame, from the coming one, on which a press leaves the game closest to the reference.  exact: the turns say the
 * frame `due`, but a menu may take the press a few frames later here, and a turn that reads the pad late a turn sooner. */
static uint32_t ticks_place(Ticks *t, Saturn *s, const TickPress *e, int exact, uint32_t due) { return ticks_best(t, s, TICK_PRESS, e, exact, due); }

/* The wait that makes the first turn of the scene read the pad as in the reference. */
static void ticks_settle(Ticks *t, Saturn *s) { ticks_wait(t, ticks_best(t, s, TICK_WAIT, NULL, 1, 0)); }

/* The stick on the first frames of the scene, `at` in the reference. */
static void ticks_stick(Ticks *t, Saturn *s, uint32_t at)
{
    const uint32_t from = at > TICK_LAGS ? at - TICK_LAGS : 0, to = at + TICK_LAG_FRAMES < t->frames ? at + TICK_LAG_FRAMES : t->frames - 1;
    int moves = 0;
    for (uint32_t i = from; i < to; i++) moves |= memcmp(t->pads[i] + 2, t->pads[i + 1] + 2, 4);
    if (!moves) return;
    t->lag_until = t->frame + TICK_LAG_FRAMES;
    ticks_shift(t, ticks_best(t, s, TICK_STICK, NULL, 1, 0));
}

/* The first frames of a scene, `at` in the reference.  With places the wait and the stick are tried together: the turn that
 * sets the scene up must last as many frames as there, and still read the stick of before; either alone looks no better. */
static void ticks_enter(Ticks *t, Saturn *s, uint32_t at)
{
    const uint32_t from = at > TICK_LATE ? at - TICK_LATE : 0, to = at + TICK_LAG_FRAMES < t->frames ? at + TICK_LAG_FRAMES : t->frames - 1;
    uint32_t least = UINT32_MAX, plain = 0, wait = 0;
    int moves = 0;
    uint32_t late = 0;
    t->lag_until = t->late_until = 0;
    if (t->places) for (uint32_t i = from; i < to; i++) moves |= memcmp(t->pads[i] + 2, t->pads[i + 1] + 2, 4);
    if (!moves) { ticks_settle(t, s); ticks_stick(t, s, at); return; }
    t->late_until = t->frame + TICK_LAG_FRAMES;
    for (uint32_t k = 0; k <= TICK_LATE; k++) {
        t->late = k;
        const uint32_t best = ticks_best(t, s, TICK_WAIT, NULL, 0, 0);
        if (!k) plain = t->ruled;
        if (t->scored < least) least = t->scored, wait = best, late = k;
    }
    if (least > plain - plain / 32) wait = 0, late = 0;
    if (getenv("SATURN_TICK_VERBOSE")) fprintf(stderr, "ticks: scene entered on frame %" PRIu32 ": wait %" PRIu32 ", stick %" PRIu32 " late: %" PRIu32 " for %" PRIu32 "\n", t->frame + 1, wait, late, least, plain);
    t->late = late;
    ticks_wait(t, wait);
}

/* Back to the place of the reference.  Where the stick does nothing the pauses grow. */
static void ticks_steer(Ticks *t, Saturn *s)
{
    t->steer_next = t->frame + 1;
    if (ticks_unlike(t, ticks_ram(s, t->addr & ~0xffu), TICK_PLAYER) < TICK_OFF) return;
    t->steer_until = t->frame + TICK_STEER_FRAMES;
    const uint32_t best = ticks_best(t, s, TICK_STEER, NULL, 1, 0);
    ticks_turn_stick(t, best);
    t->steer_rest = best ? TICK_STEER_FRAMES : t->steer_rest < TICK_STEER_REST / 2 ? 2 * t->steer_rest + TICK_STEER_FRAMES : TICK_STEER_REST;
    t->steer_next = t->frame + t->steer_rest;
}

static inline void ticks_close(Ticks *t)
{
    if (t->log) fclose(t->log);
    if (t->pads) fprintf(stderr, "ticks: pair %" PRIu32 " of %" PRIu32 " in the reference, %" PRIu32 " strays\n", t->tick, t->pairs - 1, t->strays);
}
#endif
