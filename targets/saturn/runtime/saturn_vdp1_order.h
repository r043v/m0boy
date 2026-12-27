/* Face order memory: an optional enhancement, off unless SATURN_ORDER_HOLD=1.  Included by saturn_vdp.c.
 *
 * The VDP1 has no depth buffer: a game sorts its faces and two faces of almost equal depth may swap from one
 * picture to the next, which shows as flicker (on the console's emulators too).  When a list starts, each face is
 * matched to the previous picture's, and for every pair of overlapping faces the order is the one most of the
 * last pictures had: an alternation is cancelled, a lasting change gets through after three pictures.  Command
 * bodies move between the slots of one run of drawing commands; jumps, clipping and coordinates stay put.
 * The list in VRAM is rewritten in place, so this never belongs in a comparison with a reference. */
#ifndef SATURN_VDP1_ORDER_H
#define SATURN_VDP1_ORDER_H

enum { V1O_MAX = 4096, V1O_HISTORY = 4, V1O_REACH = 8 };

typedef struct {
    uint32_t key[2];
    int16_t x[4], y[4], x0, y0, x1, y1;
    uint32_t addr, segment;
    int32_t rank[V1O_HISTORY];   /* the game's order in the last pictures, newest first; -1 unknown */
    int32_t shown;               /* the place it was drawn at, -1 unknown */
} V1Face;

static struct {
    V1Face a[V1O_MAX], b[V1O_MAX], *now, *old;
    unsigned olds;
    uint64_t raw, out;                 /* hashes of the last list, as written by the game and as reordered */
    uint16_t perm[V1O_MAX];            /* perm[slot] = the game's face drawn there */
    unsigned long swapped;
} v1o;

static unsigned v1o_walk(const uint8_t *m, V1Face *f, uint64_t *hash)
{
    unsigned addr = 0, ret = ~0u, n = 0, segment = 0, open = 0;
    int lx = 0, ly = 0;
    uint64_t h = UINT64_C(1469598103934665603);
    for (unsigned step = 0; step < 2 * V1O_MAX; step++) {
        const unsigned ctrl = r16(m, addr);
        if (ctrl & 0x8000) break;
        if (!(ctrl & 0x4000)) {
            const unsigned type = ctrl & 15;
            if (type <= 7 && type != 3 && n < V1O_MAX) {
                V1Face *q = &f[n++];
                int p[8];
                for (int i = 0; i < 8; i++) p[i] = signed_field(r16(m, addr + 12 + i * 2), 0x1000);
                const unsigned size = r16(m, addr + 10);
                if (!open) { segment++; open = 1; }
                q->addr = addr; q->segment = segment; q->shown = -1;
                for (int k = 0; k < V1O_HISTORY; k++) q->rank[k] = -1;
                q->key[0] = type | (unsigned)r16(m, addr + 4) << 16;
                q->key[1] = (unsigned)r16(m, addr + 6) | (unsigned)r16(m, addr + 8) << 16;
                if (type == 0) {
                    const int w = (int)((size >> 8) & 0x3f) * 8, t = (int)(size & 0xff);
                    q->x[0] = q->x[3] = (int16_t)(p[0] + lx); q->x[1] = q->x[2] = (int16_t)(p[0] + lx + w);
                    q->y[0] = q->y[1] = (int16_t)(p[1] + ly); q->y[2] = q->y[3] = (int16_t)(p[1] + ly + t);
                } else if (type == 1) {
                    q->x[0] = q->x[3] = (int16_t)(p[0] + lx); q->x[1] = q->x[2] = (int16_t)(p[4] + lx);
                    q->y[0] = q->y[1] = (int16_t)(p[1] + ly); q->y[2] = q->y[3] = (int16_t)(p[5] + ly);
                } else
                    for (int i = 0; i < 4; i++) {
                        const int c = type >= 6 && i >= 2 ? i - 2 : i;   /* a line has two points (command 6 and 7) */
                        q->x[i] = (int16_t)(p[2 * c] + lx); q->y[i] = (int16_t)(p[2 * c + 1] + ly);
                    }
                q->x0 = q->x1 = q->x[0]; q->y0 = q->y1 = q->y[0];
                for (int i = 1; i < 4; i++) {
                    if (q->x[i] < q->x0) q->x0 = q->x[i];
                    if (q->x[i] > q->x1) q->x1 = q->x[i];
                    if (q->y[i] < q->y0) q->y0 = q->y[i];
                    if (q->y[i] > q->y1) q->y1 = q->y[i];
                }
                for (unsigned i = 0; i < 32; i++) h = (h ^ m[(addr + i) & VRAM_MASK]) * UINT64_C(1099511628211);
            } else {
                open = 0;
                if (type == 10) { lx = signed_field(r16(m, addr + 12), 0x1000); ly = signed_field(r16(m, addr + 14), 0x1000); }
            }
        }
        unsigned next = addr + 32;
        const unsigned jump = (ctrl >> 12) & 3;
        if (jump == 1) next = r16(m, addr + 2) * 8u;
        else if (jump == 2) { if (ret == ~0u) ret = addr + 32; next = r16(m, addr + 2) * 8u; }
        else if (jump == 3) { if (ret != ~0u) next = ret; ret = ~0u; }
        addr = next & VRAM_MASK;
    }
    *hash = h ^ n;
    return n;
}

/* Each face of this picture takes the history of the nearest face of the last one with the same look. */
static void v1o_match(V1Face *now, unsigned n, const V1Face *old, unsigned olds)
{
    static uint8_t taken[V1O_MAX];
    memset(taken, 0, olds);
    for (unsigned i = 0; i < n; i++) {
        V1Face *q = &now[i];
        int best = 4 * V1O_REACH + 1, at = -1;
        for (unsigned j = 0; j < olds; j++) {
            const V1Face *p = &old[j];
            if (taken[j] || p->key[0] != q->key[0] || p->key[1] != q->key[1]) continue;
            int d = 0;
            for (int c = 0; c < 4 && d < best; c++) d += abs(p->x[c] - q->x[c]) + abs(p->y[c] - q->y[c]);
            if (d < best) { best = d; at = (int)j; }
        }
        q->rank[0] = (int32_t)i;
        if (at < 0) continue;
        taken[at] = 1;
        q->shown = old[at].shown;
        for (int k = 1; k < V1O_HISTORY; k++) q->rank[k] = old[at].rank[k - 1];
    }
}

/* 1: the later face b goes before a. */
static int v1o_swap(const V1Face *a, const V1Face *b)
{
    int vote = 1;   /* this picture */
    for (int k = 1; k < V1O_HISTORY; k++)
        if (a->rank[k] >= 0 && b->rank[k] >= 0) vote += a->rank[k] < b->rank[k] ? 1 : -1;
    if (!vote && a->shown >= 0 && b->shown >= 0) vote = a->shown < b->shown ? 1 : -1;
    return vote < 0;
}

/* A topological sort of one run, the game's order deciding among the free faces (and breaking cycles). */
static void v1o_sort(const V1Face *f, unsigned first, unsigned n, uint16_t *perm)
{
    static uint64_t after[V1O_MAX][V1O_MAX / 64];
    static uint16_t waits[V1O_MAX];
    static uint8_t done[V1O_MAX];
    for (unsigned i = 0; i < n; i++) { memset(after[i], 0, (n + 63) / 64 * 8); waits[i] = 0; done[i] = 0; }
    for (unsigned i = 0; i < n; i++)
        for (unsigned j = i + 1; j < n; j++) {
            const V1Face *a = &f[first + i], *b = &f[first + j];
            if (a->x1 <= b->x0 || b->x1 <= a->x0 || a->y1 <= b->y0 || b->y1 <= a->y0) continue;
            const unsigned from = v1o_swap(a, b) ? j : i, to = from == i ? j : i;
            after[from][to / 64] |= UINT64_C(1) << to % 64;
            waits[to]++;
        }
    for (unsigned slot = 0, low = 0; slot < n; slot++) {
        while (done[low]) low++;
        unsigned pick = low;
        while (pick < n && (done[pick] || waits[pick])) pick++;
        if (pick == n) pick = low;
        done[pick] = 1;
        perm[first + slot] = (uint16_t)(first + pick);
        for (unsigned w = 0; w < (n + 63) / 64; w++)
            for (uint64_t bits = after[pick][w]; bits; bits &= bits - 1) {
                const unsigned to = w * 64 + (unsigned)__builtin_ctzll(bits);
                if (waits[to]) waits[to]--;
            }
    }
}

/* Moves the command bodies; the hash of the list as it now reads. */
static void v1o_apply(Saturn *s, const V1Face *f, unsigned n)
{
    static uint8_t body[V1O_MAX][32];
    uint8_t *m = s->state.vdp1;
    for (unsigned i = 0; i < n; i++) memcpy(body[i], m + f[i].addr, 32);
    for (unsigned slot = 0; slot < n; slot++) {
        const unsigned from = v1o.perm[slot], at = f[slot].addr;
        if (from == slot) continue;
        m[at] = (uint8_t)((m[at] & 0xf0) | (body[from][0] & 0x0f));
        m[at + 1] = body[from][1];
        memcpy(m + at + 4, body[from] + 4, 28);
        saturn_vdp1_stored(s, at, 32);
        v1o.swapped++;
    }
}

static void saturn_vdp1_order(Saturn *s)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("SATURN_ORDER_HOLD"); on = e && strcmp(e, "0") != 0; v1o.now = v1o.a; v1o.old = v1o.b; }
    if (!on) return;
    uint64_t raw;
    const unsigned n = v1o_walk(s->state.vdp1, v1o.now, &raw);
    if (!n) return;
    if (n == v1o.olds && raw == v1o.out) return;                            /* not rewritten since: already in order */
    if (n == v1o.olds && raw == v1o.raw) { v1o_apply(s, v1o.now, n); return; }   /* the same list sent again: one picture */
    v1o_match(v1o.now, n, v1o.old, v1o.olds);
    for (unsigned first = 0, i = 1; i <= n; i++)
        if (i == n || v1o.now[i].segment != v1o.now[first].segment) { v1o_sort(v1o.now, first, i - first, v1o.perm); first = i; }
    for (unsigned slot = 0; slot < n; slot++) v1o.now[v1o.perm[slot]].shown = (int32_t)slot;
    v1o_apply(s, v1o.now, n);
    uint64_t out;
    static V1Face scratch[V1O_MAX];
    v1o_walk(s->state.vdp1, scratch, &out);
    v1o.raw = raw; v1o.out = out; v1o.olds = n;
    V1Face *t = v1o.old; v1o.old = v1o.now; v1o.now = t;
}
#endif
