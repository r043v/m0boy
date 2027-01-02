/* PICO-8 runtime core: heap and collector, strings, tables, closures,
 * generic operations.  See p8rt.h. */
#include "p8rt.h"
#include <stddef.h>
#include <string.h>
#ifdef P8_HEAP_DEBUG
#include <stdio.h>
#endif

Val p8_stack[P8_STACK_VALS];
Val *p8_top = p8_stack;
UpV *p8_open_upvals;
#ifdef P8_STACK_STATS
Val *p8_stack_high = p8_stack;
#endif
uint32_t p8_gc_count;
#define STACK_END (p8_stack + P8_STACK_VALS)

/* ------------------------------------------------------------------ heap */
/* One array of units (a pointer's size), two regions that grow towards each
 * other:
 *   - the buffers (table arrays, hash nodes, the text of strings) from the
 *     bottom, by bumping a pointer; each is owned by exactly one object, so
 *     the collector slides
 *     them down over the dead ones after every collection and fragmentation
 *     cannot happen;
 *   - everything the program holds pointers to (tables, closures, upvalues,
 *     strings) from the top, first fit in the holes the collector leaves: all
 *     of them are one size (IMM_BYTES), so the holes are reused as they are.
 * Every block starts with a header (one unit) giving its size, so the
 * sweeper can walk the regions. */
#define F_MARK 1u
#define F_SCAN 2u

/* units: bits 0-13, kind: 14-16, flags: 17-18, owner (buffers: the unit of the
 * owning table's payload): 19-31 */
typedef struct Hdr { uintptr_t w; } Hdr;
#define UNIT (sizeof(uintptr_t))
#define HEAP_UNITS (P8_HEAP_BYTES / UNIT)
/* 64-bit hosts have room for PICO-8's 2 MiB; 32-bit targets keep the narrow fields */
#if UINTPTR_MAX > 0xffffffffu
#define H_UNITS_BITS 24
#define H_OWNER_BITS 24
#else
#define H_UNITS_BITS 14
#define H_OWNER_BITS 13
#endif
#define H_UNITS_MAX ((1u << H_UNITS_BITS) - 1)
#define H_OWNER_MAX ((1u << H_OWNER_BITS) - 1)
#define H_UNITS(h) ((uint32_t)((h)->w & H_UNITS_MAX))
#define H_KIND(h) ((unsigned)(((h)->w >> H_UNITS_BITS) & 7u))
#define H_FLAGS(h) ((unsigned)(((h)->w >> (H_UNITS_BITS + 3)) & 3u))
#define H_OWNER(h) ((uint32_t)(((h)->w >> (H_UNITS_BITS + 5)) & H_OWNER_MAX))
#define H_SET(h, units, kind, flags, owner) \
    ((h)->w = (uintptr_t)(units) | ((uintptr_t)(kind) << H_UNITS_BITS) | \
              ((uintptr_t)(flags) << (H_UNITS_BITS + 3)) | ((uintptr_t)(owner) << (H_UNITS_BITS + 5)))
#define H_ADD_FLAG(h, f) ((h)->w |= (uintptr_t)(f) << (H_UNITS_BITS + 3))

#define MAXOF(a, b) ((a) > (b) ? (a) : (b))
#define CLO_BYTES(nup) (offsetof(Clo, up) + (nup) * sizeof(UpV *))
#define IMM_BYTES MAXOF(MAXOF(sizeof(Tab), sizeof(Str)), MAXOF(sizeof(UpV), CLO_BYTES(2)))

_Static_assert(HEAP_UNITS <= (UINTPTR_MAX > 0xffffffffu ? 0xffffffu : 0x1fffu), "heap too large for the block headers");
static uintptr_t heap[HEAP_UNITS] __attribute__((aligned(8)));
static uint32_t buf_hi, imm_lo; /* buffers: [0, buf_hi); the rest: [imm_lo, HEAP_UNITS) */
/* the free blocks of the second region, highest first (the first word of each
 * holds the unit of the next; 0 ends the list) */
/* the holes of that region, by size: crumbs no object fits, holes of exactly
 * one object, larger ones. A request never walks holes too small for it (a walk
 * still tests the size: the buffers may leave a smaller rest in place) */
#define IMM_UNITS ((uint32_t)((IMM_BYTES + UNIT - 1) / UNIT) + 1)
#define HOLE_LISTS 3
static uint32_t holes[HOLE_LISTS];
static inline unsigned hole_class(uint32_t units) { return units < IMM_UNITS ? 0 : units == IMM_UNITS ? 1 : 2; }

static inline Hdr *hdr_at(uint32_t unit) { return (Hdr *)&heap[unit]; }
static inline Hdr *hdr_of(const void *payload) { return (Hdr *)payload - 1; }
static inline int in_heap(const void *p) { return (const uintptr_t *)p > heap && (const uintptr_t *)p < heap + HEAP_UNITS; }
static inline uint32_t unit_of(const void *payload) { return (uint32_t)((const uintptr_t *)payload - heap); }
/* a bound method: the table's unit, the method, and the odd bit */
static inline struct Clo *method_value(const void *tab, unsigned method) {
    return (struct Clo *)(((uintptr_t)unit_of(tab) << 16) | ((uintptr_t)method << 1) | 1u);
}
static inline void *method_tab(const void *value) { return &heap[(uintptr_t)value >> 16]; }
static inline unsigned method_index(const void *value) { return (unsigned)((uintptr_t)value & 0xffffu) >> 1; }
#define FREE_NEXT(h) (*(uint32_t *)((h) + 1))

void p8_heap_init(void) {
    memset(heap, 0, sizeof heap);
    buf_hi = 0;
    imm_lo = HEAP_UNITS;
    memset(holes, 0, sizeof holes);
    p8_top = p8_stack;
    p8_open_upvals = 0;
    p8_gc_count = 0;
}

static void out_of_memory(uint32_t need) {
#ifdef P8_HEAP_DEBUG
    fprintf(stderr, "out of memory: need %u units, gap %u units, buffers %u, others %u\n", need, imm_lo - buf_hi, buf_hi, HEAP_UNITS - imm_lo);
    {
        size_t st[8][2];
        extern void p8_heap_stats(size_t out[8][2]);
        p8_heap_stats(st);
        const char *kinds[] = { "free+gap", "str", "tab", "clo", "upv", "vals", "nodes", "chars" };
        for (int k = 0; k < 8; k++) fprintf(stderr, "  %-8s blocks %4zu bytes %6zu\n", kinds[k], st[k][0], st[k][1]);
        fprintf(stderr, "  region: ");
        for (uint32_t i = imm_lo; i < HEAP_UNITS; i += H_UNITS(hdr_at(i))) {
            const char *kn = ".STCUVNc";
            fprintf(stderr, "%c%u ", kn[H_KIND(hdr_at(i))], H_UNITS(hdr_at(i)));
        }
        fprintf(stderr, "\n");
    }
#else
    (void)need;
#endif
    p8_error("out of memory", "");
}

static inline int is_buffer(unsigned kind) { return kind == K_VALS || kind == K_NODES || kind == K_CHARS; }

/* a buffer goes to the end of the bottom region, or else to the smallest hole
 * of the other one that holds it (the next collection slides it down) */
static void *alloc_buf_try(const void *owner, uint32_t need, int kind) {
    Hdr *h = 0;
    if (buf_hi + need <= imm_lo) {
        h = hdr_at(buf_hi);
        buf_hi += need;
    } else {
        /* smallest hole that fits, lowest address among equals. A list may hold
         * the small rest of a split buffer hole, so none of them ends the search */
        uint32_t best_at = 0, best_units = 0xffffffffu, *link = 0;
        for (unsigned list = hole_class(need); list < HOLE_LISTS; list++)
            for (uint32_t *at = &holes[list]; *at; at = &FREE_NEXT(hdr_at(*at))) {
                const uint32_t units = H_UNITS(hdr_at(*at));
                if (units >= need && (units < best_units || (units == best_units && *at < best_at))) {
                    best_at = *at; best_units = units; link = at;
                }
            }
        if (!link) return 0;
        h = hdr_at(best_at);
        /* the hole leaves the list; what is left of it goes back on, in its place */
        if (best_units >= need + 2) {
            Hdr *rest = hdr_at(best_at + need);
            H_SET(rest, best_units - need, K_FREE, 0, 0);
            FREE_NEXT(rest) = FREE_NEXT(h);
            *link = best_at + need;
        } else {
            need = best_units;
            *link = FREE_NEXT(h);
        }
    }
    H_SET(h, need, kind, 0, unit_of(owner));
    void *payload = h + 1;
    memset(payload, 0, (size_t)(need - 1) * UNIT);
    return payload;
}

#ifdef P8_PROFILE_SITES
static void record_allocation(int kind, size_t bytes) {
    P8AllocationStats *total = &p8_total.allocations[kind - K_STR];
    P8AllocationStats *site = &p8_current_site->allocations[kind - K_STR];
    ++total->count;
    total->bytes += bytes;
    ++site->count;
    site->bytes += bytes;
}
#else
#define record_allocation(kind, bytes) ((void)0)
#endif

static void *alloc_buf(const void *owner, size_t bytes, int kind) {
#ifdef P8_GC_STRESS
    P8_COUNT_SITE(gc_stress);
    p8_gc();
#endif
    const uint32_t need = (uint32_t)((bytes + UNIT - 1) / UNIT) + 1;
    void *p = alloc_buf_try(owner, need, kind);
    if (!p) {
        P8_COUNT_SITE(gc_pressure);
        p8_gc();
        p = alloc_buf_try(owner, need, kind);
        if (!p) out_of_memory(need);
    }
    record_allocation(kind, bytes);
    return p;
}

/* the first block of the free list that holds `need` units; the object takes
 * the high end of it, the rest stays on the list */
static void *alloc_imm_try(uint32_t need) {
    for (unsigned list = hole_class(need); list < HOLE_LISTS; list++)
        for (uint32_t *link = &holes[list]; *link; link = &FREE_NEXT(hdr_at(*link))) {
            const uint32_t i = *link;
            Hdr *h = hdr_at(i);
            const uint32_t units = H_UNITS(h);
            if (units < need) continue;
            if (units >= need + 2) { /* from its end */
                const uint32_t left = units - need;
                H_SET(h, left, K_FREE, 0, 0);
                if (hole_class(left) != list) { /* to the list of its new size */
                    *link = FREE_NEXT(h);
                    FREE_NEXT(h) = holes[hole_class(left)];
                    holes[hole_class(left)] = i;
                }
                h = hdr_at(i + left);
                H_SET(h, need, K_FREE, 0, 0);
            } else *link = FREE_NEXT(h); /* all of it: off the list */
            return h;
        }
    if (imm_lo >= buf_hi + need) { /* grow downwards into the gap */
        imm_lo -= need;
        Hdr *h = hdr_at(imm_lo);
        H_SET(h, need, K_FREE, 0, 0);
        return h;
    }
    return 0;
}

static void *alloc_imm(size_t bytes, int kind) {
#ifdef P8_GC_STRESS
    P8_COUNT_SITE(gc_stress);
    p8_gc();
#endif
    const size_t padded = bytes < IMM_BYTES ? IMM_BYTES : bytes;
    const uint32_t need = (uint32_t)((padded + UNIT - 1) / UNIT) + 1;
    Hdr *h = alloc_imm_try(need);
    if (!h) {
        P8_COUNT_SITE(gc_pressure);
        p8_gc();
        h = alloc_imm_try(need);
        if (!h) out_of_memory(need);
    }
    H_SET(h, H_UNITS(h), kind, 0, 0);
    void *payload = h + 1;
    memset(payload, 0, (size_t)(H_UNITS(h) - 1) * UNIT);
    record_allocation(kind, bytes);
    return payload;
}

size_t p8_heap_free_bytes(void) {
    size_t n = (size_t)(imm_lo - buf_hi) * UNIT;
    for (uint32_t i = imm_lo; i < HEAP_UNITS; i += H_UNITS(hdr_at(i)))
        if (H_KIND(hdr_at(i)) == K_FREE) n += (size_t)H_UNITS(hdr_at(i)) * UNIT;
    return n;
}

size_t p8_heap_total_bytes(void) { return P8_HEAP_BYTES; }

typedef struct { uint8_t shape, methods, type[]; } Rec;
static inline unsigned rec_offset(unsigned n) { return (unsigned)((2u + n + sizeof(VU) - 1u) & ~(sizeof(VU) - 1u)); }
static inline unsigned rec_units(unsigned n) { return (unsigned)((rec_offset(n) + n * sizeof(VU) + UNIT - 1u) / UNIT); }
static inline unsigned rec_prefix(const Rec *r) { return rec_units(p8_shapes[r->shape].n); }
/* the first node of a table */
static inline Node *nodes_of(const Tab *t) {
    return SHAPED(t) ? (Node *)((uintptr_t *)(void *)t->node + rec_prefix((const Rec *)(const void *)t->node)) : t->node;
}
static inline unsigned node_vt(const Node *n) { return n->meta & 7u; }
static inline unsigned node_kt(const Node *n) { return (n->meta >> 3) & 7u; }
#if P8_COMPACT_NODES
static inline VU node_load(const uint16_t *half) {
    VU u;
    u.n = (fix32_t)(half[0] | (uint32_t)half[1] << 16);
    return u;
}
static inline void node_store(uint16_t *half, VU u) {
    half[0] = (uint16_t)(uint32_t)u.n;
    half[1] = (uint16_t)((uint32_t)u.n >> 16);
}
static inline VU node_ku(const Node *n) { return node_load(n->key); }
static inline VU node_vu(const Node *n) { return node_load(n->val); }
static inline void node_set_val(Node *n, Val v) { node_store(n->val, v.u); n->meta = (uint16_t)((n->meta & ~7u) | v.t); }
static inline void node_set_key(Node *n, Val k) { node_store(n->key, k.u); n->meta = (uint16_t)((n->meta & ~(7u << 3)) | (k.t << 3)); }
static inline Node *node_next(const Tab *t, const Node *n) {
    const unsigned at = n->meta >> 6;
    return at ? &nodes_of(t)[at - 1] : 0;
}
static inline void node_set_next(const Tab *t, Node *n, const Node *to) {
    n->meta = (uint16_t)((n->meta & 0x3fu) | (to ? (unsigned)(to - nodes_of(t) + 1) << 6 : 0u));
}
#else
static inline VU node_ku(const Node *n) { return n->key; }
static inline VU node_vu(const Node *n) { return n->val; }
static inline void node_set_val(Node *n, Val v) { n->val = v.u; n->meta = (n->meta & ~7u) | v.t; }
static inline void node_set_key(Node *n, Val k) { n->key = k.u; n->meta = (n->meta & ~(7u << 3)) | (k.t << 3); }
static inline Node *node_next(const Tab *t, const Node *n) {
    const int off = (int16_t)(n->meta >> 16);
    (void)t;
    return off ? (Node *)n + off : 0;
}
static inline void node_set_next(const Tab *t, Node *n, const Node *to) {
    (void)t;
    n->meta = (n->meta & 0xffffu) | ((uint32_t)(uint16_t)(to ? to - n : 0) << 16);
}
#endif
/* A record keeps the values of the keys the compiler predicted for it (the
 * shape, in ROM) in front of its nodes, in the same buffer: [shape][method
 * set][types][padding][values][nodes].  Everything but the two first bytes
 * follows from the number of keys of the shape.  SHAPED marks such a table in
 * hcap; its node field points at this prefix. */
static inline int str_eq(const Str *a, const Str *b);
static inline Rec *rec_of(const Tab *t) { return (Rec *)(void *)t->node; }
static inline VU *rec_values(const Rec *r, unsigned n) { return (VU *)(void *)((char *)r + rec_offset(n)); }
static inline int rec_slot(const Tab *t, const Str *k) {
    const P8Shape *const s = &p8_shapes[rec_of(t)->shape];
    for (int i = 0; i < s->n; i++)
        if (s->keys[i] == k) return i;
    for (int i = 0; i < s->n; i++)
        if (s->keys[i] && str_eq(s->keys[i], k)) return i;
    return -1;
}
static inline Val rec_get(const Tab *t, int i) {
    const Rec *const r = rec_of(t);
    Val v; v.u = rec_values(r, p8_shapes[r->shape].n)[i]; v.t = r->type[i];
    return v;
}
static inline void rec_set(Tab *t, int i, Val v) {
    Rec *const r = rec_of(t);
    rec_values(r, p8_shapes[r->shape].n)[i] = v.u; r->type[i] = (uint8_t)v.t;
}

static inline Val node_key(const Node *n) { Val v; v.u = node_ku(n); v.t = node_kt(n); return v; }
static inline Val node_val(const Node *n) { Val v; v.u = node_vu(n); v.t = node_vt(n); return v; }

/* node slots in use and allocated, for tuning */
void p8_node_usage(size_t *used, size_t *total) {
    *used = *total = 0;
    for (uint32_t i = 0; i < HEAP_UNITS; i += H_UNITS(hdr_at(i))) {
        if (i == buf_hi) { i = imm_lo; if (i >= HEAP_UNITS) break; }
        Hdr *h = hdr_at(i);
        if (H_KIND(h) == K_NODES) {
            const Tab *const owner = (const Tab *)&heap[H_OWNER(h)];
            const unsigned skip = SHAPED(owner) ? rec_prefix((const Rec *)(h + 1)) : 0;
            const Node *nd = (const Node *)((const uintptr_t *)(h + 1) + skip);
            const size_t n = (size_t)(H_UNITS(h) - 1 - skip) * UNIT / sizeof(Node);
            *total += n;
            for (size_t k = 0; k < n; k++) *used += node_vt(&nd[k]) != P8_NIL;
        }
        if (H_UNITS(h) == 0) break;
    }
}

/* bytes and blocks per kind, for tuning: [kind][0] = blocks, [kind][1] = bytes */
void p8_heap_stats(size_t out[8][2]) {
    memset(out, 0, 8 * 2 * sizeof(size_t));
    for (uint32_t i = 0; i < buf_hi; i += H_UNITS(hdr_at(i))) {
        out[H_KIND(hdr_at(i))][0]++;
        out[H_KIND(hdr_at(i))][1] += (size_t)H_UNITS(hdr_at(i)) * UNIT;
    }
    for (uint32_t i = imm_lo; i < HEAP_UNITS; i += H_UNITS(hdr_at(i))) {
        out[H_KIND(hdr_at(i))][0]++;
        out[H_KIND(hdr_at(i))][1] += (size_t)H_UNITS(hdr_at(i)) * UNIT;
    }
    out[0][0]++;
    out[0][1] += (size_t)(imm_lo - buf_hi) * UNIT; /* the gap */
}

/* ------------------------------------------------------------- collector */
#define GRAY_MAX 32
static Hdr *gray[GRAY_MAX];
static unsigned gray_n;
static int gray_overflow;

static void mark_block(const void *payload) {
    if (!payload || !in_heap(payload)) return;
    Hdr *h = hdr_of(payload);
    if (H_FLAGS(h) & F_MARK) return;
    H_ADD_FLAG(h, F_MARK);
    if (H_KIND(h) == K_STR) { /* its text is a leaf buffer */
        const Str *str = payload;
        if (str->s && in_heap(str->s)) H_ADD_FLAG(hdr_of(str->s), F_MARK);
        return;
    }
    if (H_KIND(h) == K_CHARS) return;
    if (gray_n < GRAY_MAX) gray[gray_n++] = h;
    else gray_overflow = 1;
}

static void mark_vu(unsigned type, VU u) {
    switch (type) {
    case P8_STR: mark_block(u.s); break;
    case P8_THREAD: case P8_TAB: mark_block(u.t); break;
    case P8_FUN: mark_block(P8_IS_METHOD(u.c) ? method_tab(u.c) : u.c); break;
    case P8_SAVED_UPVAL: mark_block(u.uv); break;
    default: break;
    }
}
static void mark_val(const Val *v) { mark_vu(v->t, v->u); }

/* Tables never move. Reuse the header owner field for the metatable's
 * payload unit, just as buffers use it for their owning table. */
Tab *p8_tab_meta(const Tab *t) {
    uint32_t unit = H_OWNER(hdr_of(t));
    return unit ? (Tab *)&heap[unit] : NULL;
}

void p8_tab_set_meta(Tab *t, Tab *meta) {
    Hdr *h = hdr_of(t);
    uint32_t unit = meta ? unit_of(meta) : 0;
    if (unit > H_OWNER_MAX) p8_error("metatable outside heap index range", "");
    H_SET(h, H_UNITS(h), K_TAB, H_FLAGS(h), unit);
}

static void scan_block(Hdr *h) {
    H_ADD_FLAG(h, F_SCAN);
    void *payload = h + 1;
    switch (H_KIND(h)) {
    case K_TAB: {
        Tab *t = payload;
        mark_block(t->arr);
        mark_block(t->node);
        mark_block(p8_tab_meta(t));
        break;
    }
    case K_CLO: {
        Clo *c = payload;
        for (uint32_t i = 0, n = H_OWNER(h); i < n; i++) mark_block(c->up[i]);
        break;
    }
    case K_UPV: mark_val(&((UpV *)payload)->closed); break;
    case K_VALS: {
        Val *v = payload;
        for (size_t i = 0, n = (size_t)(H_UNITS(h) - 1) * UNIT / sizeof(Val); i < n; i++) mark_val(&v[i]);
        break;
    }
    case K_NODES: {
        const Tab *const owner = (const Tab *)&heap[H_OWNER(h)];
        unsigned skip = 0;
        if (SHAPED(owner)) {
            const Rec *const r = payload;
            const unsigned n = p8_shapes[r->shape].n;
            for (unsigned i = 0; i < n; i++) mark_vu(r->type[i], rec_values(r, n)[i]);
            skip = rec_units(n);
        }
        Node *nd = (Node *)((uintptr_t *)payload + skip);
        for (size_t i = 0, n = (size_t)(H_UNITS(h) - 1 - skip) * UNIT / sizeof(Node); i < n; i++) {
            mark_vu(node_kt(&nd[i]), node_ku(&nd[i]));
            mark_vu(node_vt(&nd[i]), node_vu(&nd[i]));
        }
        break;
    }
    }
}

static void gray_rescan(uint32_t from, uint32_t to) {
    for (uint32_t i = from; i < to; i += H_UNITS(hdr_at(i))) {
        Hdr *h = hdr_at(i);
        if (H_KIND(h) != K_FREE && H_KIND(h) != K_STR && H_KIND(h) != K_CHARS && (H_FLAGS(h) & F_MARK) && !(H_FLAGS(h) & F_SCAN)) {
            if (gray_n < GRAY_MAX) gray[gray_n++] = h;
            else gray_overflow = 1;
        }
    }
}

static void drain(void) {
    for (;;) {
        while (gray_n) scan_block(gray[--gray_n]);
        if (!gray_overflow) break;
        gray_overflow = 0; /* the stack was full: find what was reached but not scanned */
        gray_rescan(0, buf_hi);
        gray_rescan(imm_lo, HEAP_UNITS);
    }
}

static void mark_root(const Val *v) {
    mark_val(v);
    drain();
}

/* a buffer has just been copied to its new place: its owner points to it, and
 * its flags are cleared for the next collection */
static void relocate(Hdr *moved) {
    void *owner = &heap[H_OWNER(moved)];
    if (H_KIND(moved) == K_VALS) ((Tab *)owner)->arr = (Val *)(moved + 1);
    else if (H_KIND(moved) == K_NODES)
        ((Tab *)owner)->node = (Node *)(moved + 1);
    else ((Str *)owner)->s = (const char *)(moved + 1);
    H_SET(moved, H_UNITS(moved), H_KIND(moved), 0, H_OWNER(moved));
}

static int want_compact;

void p8_gc(void) {
    p8_gc_count++;
    gray_n = 0;
    gray_overflow = 0;
    for (const Val *v = p8_stack; v < p8_top; v++) mark_val(v);
    drain();
    /* What is above the top is dead, and may refer to what this collection
     * frees: a later, higher top must not find it there. */
    for (Val *v = p8_top; v < STACK_END; v++) *v = p8_k_nil;
    p8_gen_mark_roots(mark_root);
    drain();
    /* open upvalues nobody references any more leave the list */
    UpV **link = &p8_open_upvals;
    while (*link) {
        if (!in_heap(*link) || (H_FLAGS(hdr_of(*link)) & F_MARK)) link = &UPV_NEXT(*link);
        else *link = UPV_NEXT(*link);
    }
    /* the buffers of the bottom region: live ones slide down, their owners
     * learn the new place */
    uint32_t dest = 0;
    for (uint32_t i = 0; i < buf_hi;) {
        Hdr *h = hdr_at(i);
        const uint32_t units = H_UNITS(h);
        if (H_FLAGS(h) & F_MARK) {
            if (dest != i) memmove(hdr_at(dest), h, (size_t)units * UNIT);
            relocate(hdr_at(dest));
            dest += units;
        }
        i += units;
    }
    /* the other region: sweep, merging neighbouring free blocks; the buffers
     * that were put in its holes join the others at the end of the bottom
     * one when there is room; then the lowest free blocks go back to the gap */
    Hdr *prev_free = 0;
    for (uint32_t i = imm_lo; i < HEAP_UNITS;) {
        Hdr *h = hdr_at(i);
        const uint32_t units = H_UNITS(h);
        int live = H_KIND(h) != K_FREE && (H_FLAGS(h) & F_MARK);
        if (live && is_buffer(H_KIND(h)) && dest + units <= imm_lo) {
            memcpy(hdr_at(dest), h, (size_t)units * UNIT);
            relocate(hdr_at(dest));
            dest += units;
            live = 0;
        }
        if (live) {
            H_SET(h, units, H_KIND(h), 0, H_OWNER(h));
            prev_free = 0;
        } else {
            H_SET(h, units, K_FREE, 0, 0);
            if (prev_free) H_SET(prev_free, H_UNITS(prev_free) + units, K_FREE, 0, 0);
            else prev_free = h;
        }
        i += units;
    }
    while (imm_lo < HEAP_UNITS && H_KIND(hdr_at(imm_lo)) == K_FREE) imm_lo += H_UNITS(hdr_at(imm_lo));
    buf_hi = dest;
    memset(holes, 0, sizeof holes); /* lowest first, so that the highest ends up at the head */
    uint32_t in_holes = 0;
    for (uint32_t i = imm_lo; i < HEAP_UNITS; i += H_UNITS(hdr_at(i)))
        if (H_KIND(hdr_at(i)) == K_FREE) {
            in_holes += H_UNITS(hdr_at(i));
            uint32_t *head = &holes[hole_class(H_UNITS(hdr_at(i)))];
            FREE_NEXT(hdr_at(i)) = *head;
            *head = i;
        }
    want_compact = in_holes > HEAP_UNITS / 32;
}

/* ------------------------------------------------- compacting the objects */
/* Holes left between objects are one object wide: no table array or node block
 * fits in them.  Between two frames no C code holds a pointer into the heap, so
 * the objects can move up into the holes and the gap gets the room back.  Only
 * one-size objects move; tables and functions used as keys are hashed by their
 * address and stay. */
#define F_PIN F_SCAN   /* after a collection: an object that must stay */
#define F_MOVED F_MARK /* on a free block: its owner field is the new header unit */

static void pin_keys(void) {
    for (uint32_t i = 0; i < HEAP_UNITS; i += H_UNITS(hdr_at(i))) {
        if (i == buf_hi) { i = imm_lo; if (i >= HEAP_UNITS) break; }
        Hdr *h = hdr_at(i);
        if (H_KIND(h) != K_NODES) continue;
        const unsigned skip = SHAPED((const Tab *)&heap[H_OWNER(h)]) ? rec_prefix((const Rec *)(h + 1)) : 0;
        const Node *nd = (const Node *)((const uintptr_t *)(h + 1) + skip);
        for (size_t k = 0, n = (size_t)(H_UNITS(h) - 1 - skip) * UNIT / sizeof(Node); k < n; k++) {
            const unsigned t = node_kt(&nd[k]);
            if (t == P8_FUN && P8_IS_METHOD(node_ku(&nd[k]).c)) H_ADD_FLAG(hdr_of(method_tab(node_ku(&nd[k]).c)), F_PIN);
            else if ((t == P8_TAB || t == P8_FUN || t == P8_THREAD) && in_heap(node_ku(&nd[k]).t))
                H_ADD_FLAG(hdr_of(node_ku(&nd[k]).t), F_PIN);
        }
    }
}

/* where a payload is now */
static void *forwarded(const void *payload) {
    if (!payload || !in_heap(payload)) return (void *)payload;
    const Hdr *h = hdr_of(payload);
    if (H_KIND(h) != K_FREE || !(H_FLAGS(h) & F_MOVED)) return (void *)payload;
    return hdr_at(H_OWNER(h)) + 1;
}

/* writes only what moved: a root may be a constant in flash */
static void forward_vu(unsigned type, VU *u) {
    const void *from, *to;
    switch (type) {
    case P8_STR: from = u->s; break;
    case P8_THREAD: case P8_TAB: from = u->t; break;
    case P8_FUN: from = u->c; break;
    case P8_SAVED_UPVAL: from = u->uv; break;
    default: return;
    }
    if (type == P8_FUN && P8_IS_METHOD(from)) {
        void *const tab = method_tab(from), *const now = forwarded(tab);
        if (now != tab) u->c = method_value(now, method_index(from));
        return;
    }
    to = forwarded(from);
    if (to == from) return;
    if (type == P8_STR) u->s = to;
    else if (type == P8_FUN) u->c = (void *)to;
    else if (type == P8_SAVED_UPVAL) u->uv = (void *)to;
    else u->t = (void *)to;
}
static void forward_root(const Val *v) { forward_vu(v->t, &((Val *)v)->u); }

static void forward_block(Hdr *h) {
    void *payload = h + 1;
    switch (H_KIND(h)) {
    case K_TAB: {
        const uint32_t meta = H_OWNER(h);
        if (meta) p8_tab_set_meta(payload, forwarded(&heap[meta]));
        break;
    }
    case K_CLO: {
        Clo *c = payload;
        for (uint32_t i = 0, n = H_OWNER(h); i < n; i++) c->up[i] = forwarded(c->up[i]);
        break;
    }
    case K_UPV: forward_vu(((UpV *)payload)->closed.t, &((UpV *)payload)->closed.u); break;
    case K_VALS: case K_NODES: case K_CHARS:
        H_SET(h, H_UNITS(h), H_KIND(h), H_FLAGS(h), unit_of(forwarded(&heap[H_OWNER(h)])));
        if (H_KIND(h) == K_VALS) {
            Val *v = payload;
            for (size_t i = 0, n = (size_t)(H_UNITS(h) - 1) * UNIT / sizeof(Val); i < n; i++) forward_vu(v[i].t, &v[i].u);
        } else if (H_KIND(h) == K_NODES) {
            unsigned skip = 0;
            if (SHAPED((const Tab *)&heap[H_OWNER(h)])) {
                Rec *const r = payload;
                const unsigned n = p8_shapes[r->shape].n;
                for (unsigned i = 0; i < n; i++) forward_vu(r->type[i], &rec_values(r, n)[i]);
                skip = rec_units(n);
            }
            Node *nd = (Node *)((uintptr_t *)payload + skip);
            for (size_t i = 0, n = (size_t)(H_UNITS(h) - 1 - skip) * UNIT / sizeof(Node); i < n; i++) {
                Val k = node_key(&nd[i]), v = node_val(&nd[i]);
                forward_vu(k.t, &k.u);
                forward_vu(v.t, &v.u);
                node_set_key(&nd[i], k);
                node_set_val(&nd[i], v);
            }
        }
        break;
    }
}

/* the highest free room for one object above `above`, or 0 */
static uint32_t take_hole(uint32_t above) {
    for (;;) {
        uint32_t a = holes[1], b = holes[2];
        if ((a > b ? a : b) <= above) return 0;
        if (a > b) { holes[1] = FREE_NEXT(hdr_at(a)); return a; }
        Hdr *h = hdr_at(b);
        const uint32_t units = H_UNITS(h), next = FREE_NEXT(h);
        const uint32_t left = units - IMM_UNITS;
        /* a free block holds its header and a link: never leave one unit */
        if (units < IMM_UNITS || left == 1) { holes[2] = next; continue; }
        if (left >= IMM_UNITS) H_SET(h, left, K_FREE, 0, 0); /* stays listed, shorter */
        else {
            holes[2] = next;
            if (left) H_SET(h, left, K_FREE, 0, 0);
        }
        return b + left;
    }
}

static void compact_objects(void) {
    p8_gc();
    pin_keys();
    unsigned moved = 0;
    for (uint32_t i = imm_lo; i < HEAP_UNITS; i += H_UNITS(hdr_at(i))) {
        Hdr *h = hdr_at(i);
        const unsigned kind = H_KIND(h);
        if (kind == K_FREE || is_buffer(kind) || H_FLAGS(h) || H_UNITS(h) != IMM_UNITS) continue;
        const uint32_t to = take_hole(i);
        if (!to) continue;
        memcpy(hdr_at(to), h, (size_t)IMM_UNITS * UNIT);
        H_SET(hdr_at(to), IMM_UNITS, kind, F_PIN, H_OWNER(h)); /* not to move again */
        if (kind == K_UPV) {
            UpV *old = (UpV *)(h + 1), *now = (UpV *)(hdr_at(to) + 1);
            if (old->v == &old->closed) now->v = &now->closed;
        }
        H_SET(h, IMM_UNITS, K_FREE, F_MOVED, to);
        moved++;
    }
    if (moved) {
        for (Val *v = p8_stack; v < p8_top; v++) forward_root(v);
        p8_gen_mark_roots(forward_root);
        for (uint32_t i = 0; i < HEAP_UNITS; i += H_UNITS(hdr_at(i))) {
            if (i == buf_hi) { i = imm_lo; if (i >= HEAP_UNITS) break; }
            if (H_KIND(hdr_at(i)) != K_FREE) forward_block(hdr_at(i));
        }
    }
    for (uint32_t i = imm_lo; i < HEAP_UNITS; i += H_UNITS(hdr_at(i))) {
        Hdr *h = hdr_at(i);
        H_SET(h, H_UNITS(h), H_KIND(h), 0, H_KIND(h) == K_FREE ? 0 : H_OWNER(h));
    }
    p8_gc(); /* merges the freed blocks and returns the lowest to the gap */
    want_compact = 0;
}

void p8_gc_between_frames(void) {
#ifdef P8_GC_STRESS
    want_compact = 1;
#endif
    if (want_compact && p8_top == p8_stack && !p8_open_upvals) {
#ifdef P8_PROFILE_SITES
        /* no instruction asked for the two collections of a compaction */
        P8SiteStats *const site = p8_current_site;
        p8_current_site = &p8_outside;
#ifdef P8_GC_STRESS
        P8_COUNT_SITE(gc_stress); P8_COUNT_SITE(gc_stress);
#else
        P8_COUNT_SITE(gc_pressure); P8_COUNT_SITE(gc_pressure);
#endif
        p8_current_site = site;
#endif
        compact_objects();
    }
}

/* Allocation can collect: the object being built is made reachable first. */
#define ROOTED(root, expr) ({ Val *save_ = p8_top; if (p8_top < STACK_END) *p8_top++ = (root); __typeof__(expr) r_ = (expr); p8_top = save_; r_; })

/* --------------------------------------------------------------- strings */
uint32_t p8_str_hash(const char *s, size_t len) {
    uint32_t h = 2166136261u;
    while (len--) h = (h ^ (uint8_t)*s++) * 16777619u;
    return h;
}

/* A string is a small object and its text, a buffer of its own.  Nothing may
 * keep a pointer into a string's text across an allocation (the collector
 * moves it): copying from another string is p8_str_sub. */
static Str *str_alloc(size_t len) {
    Str *str = alloc_imm(sizeof(Str), K_STR);
    char *data = ROOTED(V_STR(str), alloc_buf(str, len + 1, K_CHARS));
    str->s = data;
    str->len = (uint32_t)len;
    return str;
}

const Str *p8_str_new(const char *s, size_t len) {
    Str *str = str_alloc(len);
    memcpy((char *)str->s, s, len);
    str->hash = p8_str_hash(s, len);
    return str;
}

const Str *p8_str_sub(const Str *src, size_t offset, size_t len) {
    Str *str = str_alloc(len);
    memcpy((char *)str->s, src->s + offset, len);
    str->hash = p8_str_hash(str->s, len);
    return str;
}

static inline int str_eq(const Str *a, const Str *b) {
    if (a == b) return 1;
    const uint32_t n = a->len;
    if (n != b->len || a->hash != b->hash) return 0;
    const char *x = a->s, *y = b->s;
    if (n <= 8) { /* keys and short values: a call to memcmp costs more than the bytes */
        for (uint32_t i = 0; i < n; i++) if (x[i] != y[i]) return 0;
        return 1;
    }
    return memcmp(x, y, n) == 0;
}

/* ---------------------------------------------------------------- tables */
Tab *p8_tab_new(unsigned narr, unsigned nhash) {
    Tab *t = alloc_imm(sizeof(Tab), K_TAB);
    if (nhash > P8_MAX_NODES) nhash = P8_MAX_NODES;
    if (narr) t->arr = ROOTED(V_TAB(t), alloc_buf(t, (size_t)narr * sizeof(Val), K_VALS));
    if (nhash) {
        t->node = ROOTED(V_TAB(t), alloc_buf(t, (size_t)nhash * sizeof(Node), K_NODES));
        t->hcap = (uint16_t)nhash;
    }
    return t;
}

/* a table of a shape: its predicted keys start absent */
Tab *p8_tab_rec(unsigned shape, unsigned narr, unsigned nhash) {
    Tab *t = alloc_imm(sizeof(Tab), K_TAB);
    if (nhash > P8_MAX_NODES) nhash = P8_MAX_NODES;
    if (narr) t->arr = ROOTED(V_TAB(t), alloc_buf(t, (size_t)narr * sizeof(Val), K_VALS));
    const unsigned units = rec_units(p8_shapes[shape].n);
    Rec *const r = ROOTED(V_TAB(t), alloc_buf(t, (size_t)units * UNIT + (size_t)nhash * sizeof(Node), K_NODES));
    r->shape = (uint8_t)shape;
    t->node = (Node *)(void *)r;
    t->hcap = (uint16_t)(nhash | P8_SHAPED);
    return t;
}

static uint32_t key_hash(Val k) {
    switch (k.t) {
    case P8_NUM: return (uint32_t)k.u.n * 2654435761u >> 8;
    case P8_STR: return k.u.s->hash;
    case P8_BOOL: return (uint32_t)k.u.b + 1u;
    default: return (uint32_t)((uintptr_t)k.u.t >> 2) * 2654435761u >> 8;
    }
}

static int key_eq(Val a, Val b) {
    if (a.t != b.t) return 0;
    switch (a.t) {
    case P8_NUM: return a.u.n == b.u.n;
    case P8_STR: return str_eq(a.u.s, b.u.s);
    case P8_BOOL: return a.u.b == b.u.b;
    default: return a.u.t == b.u.t;
    }
}

/* any node count, not only powers of two (so a table built with n fields has n
 * nodes): a 16-bit hash scaled to the count, a multiplication and a shift */
static inline uint32_t node_index(uint32_t hash, uint32_t count) { return (((hash ^ (hash >> 16)) & 0xffffu) * count) >> 16; }
static inline Node *main_position(const Tab *t, Val k) { return &nodes_of(t)[node_index(key_hash(k), HCAP(t))]; }

#ifdef P8_PROFILE_SITES
P8SiteStats p8_total, p8_outside;
P8SiteStats *p8_current_site = &p8_outside;
#endif

static Node *hash_find(const Tab *t, Val k) {
    P8_COUNT_SITE(lookups);
    if (!HCAP(t)) return 0;
    Node *n = main_position(t, k);
    for (;;) {
        if (node_kt(n) == k.t && key_eq(node_key(n), k)) return n;
        Node *next = node_next(t, n);
        if (!next) return 0;
        P8_COUNT_SITE(collisions);
        n = next;
    }
}

static inline int int_key(Val k, int32_t *i) {
    if (k.t != P8_NUM || (k.u.n & 0xffff)) return 0;
    *i = k.u.n >> 16;
    return 1;
}

Val p8_tab_geti(const Tab *t, int32_t i) {
    if (i >= 1 && (uint32_t)i <= t->asize) return t->arr[i - 1];
    Node *n = hash_find(t, V_NUM(fix32_from_int(i)));
    return n ? node_val(n) : V_NIL;
}

/* the highest node that never held a key */
static Node *free_position(Tab *t) {
    for (unsigned i = HCAP(t); i > 0;)
        if (node_kt(&nodes_of(t)[--i]) == P8_NIL) return &nodes_of(t)[i];
    return 0;
}

/* Lua 5.2's luaH_newkey on a table that has a free node (or is empty of
 * keys): the key is not in the table. */
static int newkey(Tab *t, Val k, Val v) {
    if (!HCAP(t)) return 0;
    Node *mp = main_position(t, k);
    if (node_vt(mp) != P8_NIL) { /* the main position is taken */
        Node *f = free_position(t);
        if (!f) return 0;
        Node *other = main_position(t, node_key(mp));
        if (other != mp) { /* the colliding node is out of its main position: move it to the free node */
            while (node_next(t, other) != mp) other = node_next(t, other);
            const Node *after = node_next(t, mp);
            node_set_next(t, other, f);
            *f = *mp;
            node_set_next(t, f, after);
            node_set_next(t, mp, 0);
            node_set_val(mp, V_NIL);
        } else { /* the new node goes to the free position */
            node_set_next(t, f, node_next(t, mp));
            node_set_next(t, mp, f);
            mp = f;
        }
    }
    node_set_key(mp, k);
    node_set_val(mp, v);
    return 1;
}

static void hash_rehash(Tab *t, Val root_t, Val k, Val v) {
    unsigned live = 0;
    for (unsigned i = 0; i < HCAP(t); i++) live += node_vt(&nodes_of(t)[i]) != P8_NIL;
    /* some room for the keys a table keeps adding: an eighth on a small heap, where
     * the spare nodes of a game's objects cost more than another rehash */
    uint32_t cap = live + 1 + (P8_COMPACT_NODES ? live / 8 : live / 2);
    if (cap > P8_MAX_NODES) {
        if (live >= P8_MAX_NODES) p8_error("out of memory", "(table keys)");
        cap = P8_MAX_NODES;
    }
    const unsigned prefix = SHAPED(t) ? rec_prefix(rec_of(t)) : 0;
    uintptr_t *const block = ROOTED(root_t, alloc_buf(t, (size_t)prefix * UNIT + (size_t)cap * sizeof(Node), K_NODES));
    if (prefix) memcpy(block, rec_of(t), (size_t)prefix * UNIT); /* after the allocation: it may have moved */
    Node *old = nodes_of(t);
    const unsigned old_cap = HCAP(t);
    t->node = (Node *)block;
    t->hcap = (uint16_t)(cap | (t->hcap & P8_SHAPED));
    for (unsigned i = 0; i < old_cap; i++)
        if (node_vt(&old[i]) != P8_NIL) newkey(t, node_key(&old[i]), node_val(&old[i]));
    newkey(t, k, v);
}

static void hash_set(Tab *t, Val root_t, Val k, Val v) {
    if (SHAPED(t) && k.t == P8_STR) {
        const int slot = rec_slot(t, k.u.s);
        if (slot >= 0) { rec_set(t, slot, v); return; }
    }
    Node *n = hash_find(t, k);
    if (n) { node_set_val(n, v); return; }
    if (v.t == P8_NIL) return;
    if (!newkey(t, k, v)) hash_rehash(t, root_t, k, v);
}

static inline unsigned arr_capacity(const Tab *t) {
    return t->arr ? (unsigned)((H_UNITS(hdr_of(t->arr)) - 1) * UNIT / sizeof(Val)) : 0;
}

static void arr_append(Tab *t, Val root_t, Val v) {
    const unsigned acap = arr_capacity(t);
    if (t->asize == acap) {
        const unsigned cap = acap ? acap * 2u : 4u;
        Val *fresh = ROOTED(root_t, alloc_buf(t, (size_t)cap * sizeof(Val), K_VALS));
        if (t->asize) memcpy(fresh, t->arr, (size_t)t->asize * sizeof(Val));
        t->arr = fresh;
    }
    t->arr[t->asize++] = v;
}

static void set_int(Tab *t, Val root_t, int32_t i, Val v) {
    if (i >= 1 && (uint32_t)i <= t->asize) {
        t->arr[i - 1] = v;
        if (v.t == P8_NIL && (uint32_t)i == t->asize)
            while (t->asize && t->arr[t->asize - 1].t == P8_NIL) t->asize--;
    } else if (i >= 1 && (uint32_t)i == (uint32_t)t->asize + 1u) {
        if (v.t == P8_NIL) { hash_set(t, root_t, V_NUM(fix32_from_int(i)), v); return; }
        arr_append(t, root_t, v);
        if (HCAP(t)) { /* the next keys may be waiting in the hash part */
            for (;;) {
                Node *n = hash_find(t, V_NUM(fix32_from_int((int32_t)t->asize + 1)));
                if (!n || node_vt(n) == P8_NIL) break;
                Val moved = node_val(n);
                node_set_val(n, V_NIL);
                arr_append(t, root_t, moved);
            }
        }
    } else {
        hash_set(t, root_t, V_NUM(fix32_from_int(i)), v);
    }
}

void p8_tab_seti(Tab *t, int32_t i, Val v) { set_int(t, V_TAB(t), i, v); }
int32_t p8_tab_len(const Tab *t) { return t->asize; }

static Val field_str(const Tab *t, const Str *k) {
    P8_COUNT_SITE(lookups);
    if (SHAPED(t)) {
        const int slot = rec_slot(t, k);
        if (slot >= 0) return rec_get(t, slot);
    }
    if (!HCAP(t)) return V_NIL;
    const Node *n = &nodes_of(t)[node_index(k->hash, HCAP(t))];
    for (;;) {
        if (node_kt(n) == P8_STR && str_eq(node_ku(n).s, k)) return node_val(n);
        n = node_next(t, n);
        if (!n) return V_NIL;
        P8_COUNT_SITE(collisions);
    }
}

static const P8MethodSet *method_set(const Tab *t) {
    return SHAPED(t) && rec_of(t)->methods ? &p8_method_sets[rec_of(t)->methods - 1] : 0;
}

static Val raw_get_str(const Tab *t, const Str *k) {
    const Val v = field_str(t, k);
    if (v.t != P8_NIL) return v;
    const P8MethodSet *const m = method_set(t);
    if (!m) return v;
    for (unsigned i = m->first; i < (unsigned)m->first + m->count; i++)
        if (str_eq(p8_methods[i].name, k)) return V_FUN(method_value(t, i));
    return v;
}

/* A function-valued metamethod: called above the running frame, where the
 * collector sees it and its arguments; the first result is kept.  Returns 0 when
 * it suspended (yield, flip, caught error): the function and its frames then stay
 * on the stack, and p8_meta_resume_p calls it again from the access site. */
const char p8_suspended[] = "attempt to yield across a metamethod";

static int meta_call(Val fn, const Val *args, int nargs, Val *result) {
    Val *const f = p8_top;
    if (f + 1 + nargs > STACK_END) p8_error("stack overflow", "");
    f[0] = fn;
    for (int i = 0; i < nargs; ++i) f[1 + i] = args[i];
    p8_top = f + 1 + nargs;
    const int n = p8_call(f, nargs);
    if (n < 0) return 0;
    *result = n ? f[0] : V_NIL;
    p8_top = f;
    return 1;
}

/* The suspended function sits at the end of the resumed frame. */
const char *p8_meta_resume_p(Val *d, int nargs) {
    Val *const f = p8_top;
    const int n = p8_call(f, nargs);
    if (n < 0) return p8_suspended;
    if (d) *d = n ? f[0] : V_NIL;
    p8_top = f;
    return NULL;
}

static void raw_set(Val tv, Val k, Val v);

static Val raw_get(const Tab *t, Val k) {
    int32_t i = 0;
    if (int_key(k, &i)) return p8_tab_geti(t, i);
    if (k.t == P8_STR) return raw_get_str(t, k.u.s);
    if (k.t == P8_NIL) return V_NIL;
    const Node *n = hash_find(t, k);
    return n ? node_val(n) : V_NIL;
}

/* Read a field of the metatable directly, never through its own fallback. */
static Val meta_field(const Tab *meta, const char *name) {
    const size_t len = strlen(name);
    const Str key = {name, p8_str_hash(name, len), (uint32_t)len};
    return raw_get_str(meta, &key);
}

static Val meta_of(Val v, const char *name) {
    const Tab *meta = v.t == P8_TAB ? p8_tab_meta(v.u.t) : NULL;
    return meta ? meta_field(meta, name) : V_NIL;
}

/* Operator metamethods cannot suspend: only accesses are resume points. */
static Val meta_result(Val fn, Val a, Val b) {
    const Val args[] = {a, b};
    Val result;
    if (!meta_call(fn, args, 2, &result)) p8_error(p8_suspended, "");
    return result;
}

/* the metamethod of the first operand, else of the second */
static int meta_op(const char *name, Val a, Val b, Val *out) {
    Val fn = meta_of(a, name);
    if (fn.t == P8_NIL) fn = meta_of(b, name);
    if (fn.t == P8_NIL) return 0;
    *out = meta_result(fn, a, b);
    return 1;
}

int n_rawget(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (nargs < 2 || base[0].t != P8_TAB) p8_error("bad argument to rawget", "");
    base[0] = raw_get(base[0].u.t, base[1]);
    return 1;
}

int n_rawset(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (nargs < 3 || base[0].t != P8_TAB) p8_error("bad argument to rawset", "");
    raw_set(base[0], base[1], base[2]);
    return 1;
}

int n_rawlen(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (!nargs || (base[0].t != P8_TAB && base[0].t != P8_STR)) p8_error("bad argument to rawlen", "");
    base[0] = V_NUM(fix32_from_int(base[0].t == P8_TAB ? p8_tab_len(base[0].u.t) : (int32_t)base[0].u.s->len));
    return 1;
}

int n_rawequal(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (nargs < 2) p8_error("bad argument to rawequal", "");
    base[0] = V_BOOL(p8_eq(base[0], base[1]));
    return 1;
}

/* Both walks stop like Lua's MAXTAGLOOP without consuming the C stack. */
static const char *table_get(Val *out, Val tv, Val k) {
    for (int depth = 0; depth < 100; ++depth) {
        /* PICO-8 0.2.5: str[i] is sub(str,i,i); i <= 0 counts from the end */
        if (tv.t == P8_STR && k.t == P8_NUM) {
            const Str *str = tv.u.s;
            const int32_t i = k.u.n >> 16;
            const uint32_t at = i > 0 ? (uint32_t)i - 1 : str->len + (uint32_t)i;
            *out = at < str->len ? V_STR(p8_str_sub(str, at, 1)) : V_NIL;
            return NULL;
        }
        if (tv.t != P8_TAB) p8_error("attempt to index a", p8_typename(tv));
        const Val value = raw_get(tv.u.t, k);
        if (value.t != P8_NIL) { *out = value; return NULL; }
        const Tab *meta = p8_tab_meta(tv.u.t);
        if (!meta) { *out = V_NIL; return NULL; }
        const Val next = meta_field(meta, "__index");
        if (next.t == P8_NIL) { *out = V_NIL; return NULL; }
        if (next.t == P8_FUN || next.t == P8_CFN) {
            const Val args[] = {tv, k};
            return meta_call(next, args, 2, out) ? NULL : p8_suspended;
        }
        tv = next;
    }
    return "loop in gettable";
}

Val p8_get(Val tv, Val k) {
    Val result;
    const char *error = table_get(&result, tv, k);
    if (error) p8_error(error, "");
    return result;
}
Val p8_get_str(Val tv, const Str *k) { return p8_get(tv, V_STR(k)); }

static void raw_set(Val tv, Val k, Val v) {
    Tab *t = tv.u.t;
    int32_t i;
    if (int_key(k, &i)) { set_int(t, tv, i, v); return; }
    if (k.t == P8_NIL) p8_error("table index is nil", "");
    hash_set(t, tv, k, v);
}

/* __newindex only sees keys the table does not hold.  A table without a
 * metatable takes the raw path at the cost of one header read. */
static const char *table_set(Val tv, Val k, Val v) {
    for (int depth = 0; depth < 100; ++depth) {
        if (tv.t != P8_TAB) p8_error("attempt to index a", p8_typename(tv));
        const Tab *meta = p8_tab_meta(tv.u.t);
        if (meta && raw_get(tv.u.t, k).t == P8_NIL) {
            const Val next = meta_field(meta, "__newindex");
            if (next.t == P8_FUN || next.t == P8_CFN) {
                const Val args[] = {tv, k, v};
                Val ignored;
                return meta_call(next, args, 3, &ignored) ? NULL : p8_suspended;
            }
            if (next.t != P8_NIL) { tv = next; continue; }
        }
        raw_set(tv, k, v);
        return NULL;
    }
    return "loop in settable";
}

void p8_set(Val tv, Val k, Val v) {
    const char *error = table_set(tv, k, v);
    if (error) p8_error(error, "");
}

int p8_tab_next(const Tab *t, Val k, Val *key, Val *val) {
    /* positions: the array, then the record's keys, the nodes, the methods */
    const unsigned fields = SHAPED(t) ? p8_shapes[rec_of(t)->shape].n : 0;
    const unsigned nodes = t->asize + fields, methods = nodes + HCAP(t);
    const P8MethodSet *const m = method_set(t);
    unsigned pos = 0;
    if (k.t != P8_NIL) {
        int32_t i;
        int slot;
        if (int_key(k, &i) && i >= 1 && (uint32_t)i <= t->asize) pos = (unsigned)i;
        else if (SHAPED(t) && k.t == P8_STR && (slot = rec_slot(t, k.u.s)) >= 0) pos = t->asize + (unsigned)slot + 1u;
        else {
            Node *n = hash_find(t, k);
            if (n) pos = nodes + (unsigned)(n - nodes_of(t)) + 1u;
            else {
                unsigned at = 0;
                while (m && k.t == P8_STR && at < m->count && !str_eq(p8_methods[m->first + at].name, k.u.s)) at++;
                if (!m || k.t != P8_STR || at == m->count) return 0;
                pos = methods + at + 1u;
            }
        }
    }
    for (; pos < t->asize; pos++)
        if (t->arr[pos].t != P8_NIL) { *key = V_NUM(fix32_from_int((int32_t)pos + 1)); *val = t->arr[pos]; return 1; }
    for (; pos < nodes; pos++) {
        const int slot = (int)(pos - t->asize);
        if (rec_get(t, slot).t != P8_NIL) { *key = V_STR(p8_shapes[rec_of(t)->shape].keys[slot]); *val = rec_get(t, slot); return 1; }
    }
    for (; pos < methods; pos++) {
        const Node *const n = &nodes_of(t)[pos - nodes];
        if (node_vt(n) != P8_NIL) { *key = node_key(n); *val = node_val(n); return 1; }
    }
    for (unsigned at = pos - methods; m && at < m->count; at++) {
        const Str *const name = p8_methods[m->first + at].name;
        if (field_str(t, name).t != P8_NIL) continue; /* overwritten by a computed key: already listed */
        *key = V_STR(name);
        *val = (Val)V_FUN(method_value(t, m->first + at));
        return 1;
    }
    return 0;
}

/* t is a record: the compiler makes every table that has methods one */
void p8_tab_methods(Tab *t, int set) { rec_of(t)->methods = (uint8_t)(set + 1); }

/* -------------------------------------------------------------- closures */
Clo *p8_clo_new(P8Fn fn, uint32_t nup) {
    Clo *c = alloc_imm(CLO_BYTES(nup), K_CLO);
    hdr_of(c)->w |= (uintptr_t)nup << (H_UNITS_BITS + 5); /* the header keeps the count */
    c->fn = fn;
    return c;
}

UpV *p8_upval_find(Val *slot) {
    UpV **link = &p8_open_upvals;
    while (*link && (*link)->v >= slot) {
        if ((*link)->v == slot) return *link;
        link = &UPV_NEXT(*link);
    }
    UpV *u = alloc_imm(sizeof(UpV), K_UPV); /* may collect, and drop dead entries of the list */
    link = &p8_open_upvals;
    while (*link && (*link)->v > slot) link = &UPV_NEXT(*link);
    u->v = slot;
    UPV_NEXT(u) = *link;
    *link = u;
    return u;
}

void p8_upval_close(Val *level) {
    while (p8_open_upvals && p8_open_upvals->v >= level) {
        UpV *u = p8_open_upvals;
        p8_open_upvals = UPV_NEXT(u);
        u->closed = *u->v;
        u->v = &u->closed;
    }
}

void p8_upval_close_one(Val *slot) {
    UpV **link = &p8_open_upvals;
    while (*link && (*link)->v > slot) link = &UPV_NEXT(*link);
    UpV *const u = *link;
    if (!u || u->v != slot) return;
    *link = UPV_NEXT(u);
    u->closed = *slot;
    u->v = &u->closed;
}

/* ------------------------------------------------------------ operations */
const char *p8_typename(Val v) {
    static const char *const names[] = { "nil value", "boolean value", "number value", "string value", "table value", "function value", "function value", "thread value" };
    return names[v.t];
}

int p8_results(Val *fn, int n) {
    for (int i = 0; i < n; i++) fn[i] = fn[i + 1];
    return n;
}

int p8_call(Val *fn, int nargs) {
    int n;
    switch (fn->t) {
    case P8_FUN:
        P8_COUNT_SITE(indirect_lua);
        if (P8_IS_METHOD(fn->u.c)) n = p8_methods[method_index(fn->u.c)].fn(fn + 1, nargs, (Clo *)method_tab(fn->u.c));
        else n = fn->u.c->fn(fn + 1, nargs, (Clo *)fn->u.c);
        break;
    case P8_CFN: P8_COUNT_SITE(indirect_native); n = fn->u.f(fn + 1, nargs, 0); break;
    default: {
        const Val handler = meta_of(*fn, "__call");
        if (handler.t != P8_FUN && handler.t != P8_CFN) p8_error("attempt to call a", p8_typename(*fn));
        if (fn + nargs + 2 > STACK_END) p8_error("stack overflow", "");
        memmove(fn + 1, fn, (size_t)(nargs + 1) * sizeof *fn);
        *fn = handler;
        Val *const top = p8_top;
        if (p8_top < fn + nargs + 2) p8_top = fn + nargs + 2;
        n = p8_call(fn, nargs + 1);
        if (n < 0) p8_error(p8_suspended, "");
        p8_top = top;
        return n;
    }
    }
    for (int i = 0; i < n; i++) fn[i] = fn[i + 1];
    return n;
}

static int hex_digit(int c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* decimal or 0x hexadecimal text to a number; 0 when it is not one */
static int str_to_fix(const char *s, size_t len, fix32_t *out) {
    size_t i = 0;
    while (i < len && (s[i] == ' ' || s[i] == '\t')) i++;
    int neg = 0;
    if (i < len && (s[i] == '-' || s[i] == '+')) neg = s[i++] == '-';
    if (i >= len) return 0;
    uint32_t ip = 0, frac = 0;
    unsigned digits = 0;
    if (i + 1 < len && s[i] == '0' && (s[i + 1] == 'x' || s[i + 1] == 'X')) {
        i += 2;
        for (; i < len && hex_digit(s[i]) >= 0; i++, digits++) ip = (ip << 4) | (uint32_t)hex_digit(s[i]);
        uint32_t scale = 0x1000;
        if (i < len && s[i] == '.') {
            for (i++; i < len && hex_digit(s[i]) >= 0; i++, digits++, scale >>= 4) frac |= (uint32_t)hex_digit(s[i]) * scale;
        }
        if (!digits) return 0;
        *out = (fix32_t)((ip << 16) | (frac & 0xffff));
    } else {
        for (; i < len && s[i] >= '0' && s[i] <= '9'; i++, digits++) ip = ip * 10 + (uint32_t)(s[i] - '0');
        if (i < len && s[i] == '.') {
            uint64_t num = 0, den = 1;
            for (i++; i < len && s[i] >= '0' && s[i] <= '9' && den < 1000000000ull; i++, digits++, den *= 10) num = num * 10 + (uint64_t)(s[i] - '0');
            while (i < len && s[i] >= '0' && s[i] <= '9') i++;
            frac = (uint32_t)((num << 16) / den);
        }
        if (!digits) return 0;
        *out = (fix32_t)((ip << 16) + frac);
    }
    while (i < len && (s[i] == ' ' || s[i] == '\t')) i++;
    if (i != len) return 0;
    if (neg) *out = fix32_neg(*out);
    return 1;
}

fix32_t p8_tonumber_slow(Val v, int *ok) {
    fix32_t n = 0;
    *ok = 0;
    if (v.t == P8_NUM) { *ok = 1; return v.u.n; }
    if (v.t == P8_STR && str_to_fix(v.u.s->s, v.u.s->len, &n)) *ok = 1;
    return n;
}

Val p8_arith(int op, Val a, Val b) {
    int ok_a, ok_b;
    fix32_t x = p8_tonumber_slow(a, &ok_a), y = p8_tonumber_slow(b, &ok_b);
    if (!ok_a || !ok_b) {
        static const char *const events[] = { [P8_OP_ADD] = "__add", [P8_OP_SUB] = "__sub", [P8_OP_MUL] = "__mul",
                                              [P8_OP_DIV] = "__div", [P8_OP_MOD] = "__mod", [P8_OP_POW] = "__pow" };
        Val result;
        if (op >= 0 && (unsigned)op < sizeof events / sizeof *events && events[op] && meta_op(events[op], a, b, &result))
            return result;
        p8_error("attempt to perform arithmetic on a", p8_typename(ok_a ? b : a));
    }
    switch (op) {
    case P8_OP_ADD: return V_NUM(fix32_add(x, y));
    case P8_OP_SUB: return V_NUM(fix32_sub(x, y));
    case P8_OP_MUL: return V_NUM(fix32_mul(x, y));
    case P8_OP_DIV: return V_NUM(fix32_div(x, y));
    case P8_OP_MOD: return V_NUM(fix32_mod(x, y));
#ifndef P8_NO_POW
    case P8_OP_POW: return V_NUM(fix32_pow(x, y));
#endif
    case P8_OP_IDIV: return V_NUM(fix32_idiv(x, y));
    case P8_OP_BAND: return V_NUM(fix32_band(x, y));
    case P8_OP_BOR: return V_NUM(fix32_bor(x, y));
    case P8_OP_BXOR: return V_NUM(fix32_bxor(x, y));
    case P8_OP_SHL: return V_NUM(fix32_shl(x, fix32_to_int(y)));
    case P8_OP_SHR: return V_NUM(fix32_shr(x, fix32_to_int(y)));
    case P8_OP_LSHR: return V_NUM(fix32_lshr(x, fix32_to_int(y)));
    case P8_OP_ROTL: return V_NUM(fix32_rotl(x, fix32_to_int(y)));
    case P8_OP_ROTR: return V_NUM(fix32_rotr(x, fix32_to_int(y)));
    }
    p8_error("unsupported operator", "");
}

Val p8_unm(Val v) {
    int ok;
    fix32_t x = p8_tonumber_slow(v, &ok);
    if (!ok) {
        Val result;
        if (meta_op("__unm", v, v, &result)) return result;
        p8_error("attempt to perform arithmetic on a", p8_typename(v));
    }
    return V_NUM(fix32_neg(x));
}

int p8_eq(Val a, Val b) { return key_eq(a, b); }

static int str_cmp(const Str *a, const Str *b) {
    const uint32_t n = a->len < b->len ? a->len : b->len;
    const int c = memcmp(a->s, b->s, n);
    return c ? c : (a->len < b->len ? -1 : a->len > b->len);
}

int p8_lt(Val a, Val b) {
    if (a.t == P8_NUM && b.t == P8_NUM) return a.u.n < b.u.n;
    if (a.t == P8_STR && b.t == P8_STR) return str_cmp(a.u.s, b.u.s) < 0;
    Val result;
    if (meta_op("__lt", a, b, &result)) return P8_TRUTHY(result);
    p8_error("attempt to compare", a.t == b.t ? p8_typename(a) : "two different types");
}

int p8_le(Val a, Val b) {
    if (a.t == P8_NUM && b.t == P8_NUM) return a.u.n <= b.u.n;
    if (a.t == P8_STR && b.t == P8_STR) return str_cmp(a.u.s, b.u.s) <= 0;
    Val result;
    if (meta_op("__le", a, b, &result)) return P8_TRUTHY(result);
    if (meta_op("__lt", b, a, &result)) return !P8_TRUTHY(result);
    p8_error("attempt to compare", a.t == b.t ? p8_typename(a) : "two different types");
}

Val p8_len(Val v) {
    if (v.t == P8_STR) return V_NUM(fix32_from_int((int32_t)v.u.s->len));
    if (v.t == P8_TAB) {
        const Val fn = meta_of(v, "__len");
        if (fn.t != P8_NIL) return meta_result(fn, v, v);
        return V_NUM(fix32_from_int(p8_tab_len(v.u.t)));
    }
    p8_error("attempt to get length of a", p8_typename(v));
}

int p8_fix_to_str(char *out, fix32_t n) {
    char *p = out;
    uint32_t mag = n < 0 ? (uint32_t)0 - (uint32_t)n : (uint32_t)n;
    if (n < 0) *p++ = '-';
    uint32_t ip = mag >> 16;
    const uint32_t scaled = (mag & 0xffff) * 10000u, r = scaled & 0xffff;
    uint32_t q = scaled >> 16;
    if (r > 0x8000 || (r == 0x8000 && (q & 1))) q++; /* printf rounds an exact tie to even */
    if (q == 10000) { q = 0; ip++; }
    char digits[12];
    int nd = 0;
    do { digits[nd++] = (char)('0' + ip % 10); ip /= 10; } while (ip);
    while (nd) *p++ = digits[--nd];
    if (q) {
        *p++ = '.';
        char frac[4] = { (char)('0' + q / 1000), (char)('0' + q / 100 % 10), (char)('0' + q / 10 % 10), (char)('0' + q % 10) };
        int len = 4;
        while (frac[len - 1] == '0') len--;
        for (int i = 0; i < len; i++) *p++ = frac[i];
    }
    *p = 0;
    return (int)(p - out);
}

static Val concat_raw(const Val *first, int count);

/* With a table among the operands, fold from the right like Lua, the pair
 * kept on the stack so that the collector sees it. */
Val p8_concat(const Val *first, int count) {
    int table = 0;
    for (int i = 0; i < count; i++) table |= first[i].t == P8_TAB;
    if (!table) return concat_raw(first, count);
    Val acc = first[count - 1];
    for (int i = count - 2; i >= 0; i--) {
        Val result;
        if (meta_op("__concat", first[i], acc, &result)) { acc = result; continue; }
        Val *const pair = p8_top;
        if (pair + 2 > STACK_END) p8_error("stack overflow", "");
        pair[0] = first[i]; pair[1] = acc;
        p8_top = pair + 2;
        acc = concat_raw(pair, 2);
        p8_top = pair;
    }
    return acc;
}

static Val concat_raw(const Val *first, int count) {
    char numbuf[12];
    size_t total = 0;
    for (int i = 0; i < count; i++) {
        if (first[i].t == P8_STR) total += first[i].u.s->len;
        else if (first[i].t == P8_NUM) total += (size_t)p8_fix_to_str(numbuf, first[i].u.n);
        else p8_error("attempt to concatenate a", p8_typename(first[i]));
    }
    Str *str = str_alloc(total);
    char *data = (char *)str->s, *p = data; /* the text exists now: no allocation from here */
    for (int i = 0; i < count; i++) {
        if (first[i].t == P8_STR) { memcpy(p, first[i].u.s->s, first[i].u.s->len); p += first[i].u.s->len; }
        else p += p8_fix_to_str(p, first[i].u.n);
    }
    *p = 0;
    str->hash = p8_str_hash(data, total);
    return V_STR(str);
}

fix32_t p8_arg_num_slow(const Val *base, int nargs, int i, fix32_t def) {
    if (i >= nargs) return def;
    int ok;
    fix32_t n = p8_tonumber_slow(base[i], &ok);
    return ok ? n : 0;
}


void p8_forprep(Val *ra) {
    int ok;
    for (int i = 0; i < 3; i++) {
        const fix32_t n = p8_tonumber_slow(ra[i], &ok);
        if (!ok) p8_error(i == 0 ? "'for' initial value must be a number" : i == 1 ? "'for' limit must be a number" : "'for' step must be a number", "");
        ra[i] = V_NUM(n);
    }
    ra[0] = V_NUM(fix32_sub(ra[0].u.n, ra[2].u.n));
}

/* ------------------------------------------- the generated code's interface */
const Val p8_k_nil = { { 0 }, P8_NIL };
const Val p8_k_true = { { .b = 1 }, P8_BOOL };
const Val p8_k_false = { { .b = 0 }, P8_BOOL };

const char *p8_get_p(Val *d, const Val *t, const Val *k) {
    if (t->t == P8_TAB && k->t == P8_NUM && !(k->u.n & 0xffff)) { /* an element of the array */
        const Tab *const tab = t->u.t;
        const unsigned i = (unsigned)(k->u.n >> 16) - 1u;
        if (i < tab->asize && tab->arr[i].t != P8_NIL) { *d = tab->arr[i]; return 0; }
    }
    return table_get(d, *t, *k);
}
void p8_scan_p(const Val *t, Val *loop, const Str *k, unsigned slot, const Val *want, int skip_nil) {
    if (t->t != P8_TAB || loop[2].u.n != fix32_from_int(1) || (loop[0].u.n & 0xffff)) return;
    const Tab *const tab = t->u.t;
    int i = loop[0].u.n >> 16;
    const int last = loop[1].u.n >> 16;
    const int end = last <= (int)tab->asize ? last : (int)tab->asize + 1;
    if (i < 1) return;
    /* objects of one kind come in runs: the last shape that holds the field,
     * and the last value turned down, need no second look */
    unsigned held = ~0u, values_n = 0;
    VU turned = { 0 };
    int any = 0;
    const unsigned wanted = want->t;
    const VU w = want->u;
    for (const Val *e = &tab->arr[i - 1]; i < end; i++, e++) {
        if (e->t == P8_NIL) {
            if (skip_nil) continue;
            break;
        }
        if (e->t != P8_TAB || !SHAPED(e->u.t)) break;
        const Rec *const r = rec_of(e->u.t);
        if (r->shape != held) {
            const P8Shape *const s = &p8_shapes[r->shape];
            if (slot >= s->n || s->keys[slot] != k) break;
            held = r->shape;
            values_n = s->n;
        }
        const unsigned type = r->type[slot];
        if (type == P8_NIL) break;
        if (type != wanted) continue;
        const VU v = rec_values(r, values_n)[slot];
        if (type == P8_NUM) { if (v.n == w.n) break; }
        else if (type == P8_BOOL) { if (v.b == w.b) break; }
        else if (any && v.t == turned.t) continue;
        else {
            if (type == P8_STR ? str_eq(v.s, w.s) : v.t == w.t || (type == P8_TAB && p8_tab_meta(v.t))) break;
            turned = v;
            any = 1;
        }
    }
    loop[0].u.n = loop[3].u.n = fix32_from_int(i);
}
const char *p8_gets_p(Val *d, const Val *t, const Str *k, unsigned slot) {
    /* k is a constant of the cartridge: a record holds it at `slot` or not at all */
    if (t->t == P8_TAB) {
        P8_COUNT_SITE(lookups);
        const Tab *const tab = t->u.t;
        const Rec *r = 0;
        if (SHAPED(tab)) {
            r = rec_of(tab);
            const P8Shape *const s = &p8_shapes[r->shape];
            if (slot < s->n && s->keys[slot] == k) {
                const unsigned type = r->type[slot];
                if (type != P8_NIL) { d->u = rec_values(r, s->n)[slot]; d->t = type; return 0; }
            }
        }
        if (HCAP(tab)) {
            const Node *n = &nodes_of(tab)[node_index(k->hash, HCAP(tab))];
            do {
                if (node_kt(n) == P8_STR && str_eq(node_ku(n).s, k)) {
                    if (node_vt(n) == P8_NIL) break;
                    *d = node_val(n);
                    return 0;
                }
                n = node_next(tab, n);
                if (n) P8_COUNT_SITE(collisions);
            } while (n);
        }
        /* a method kept in ROM: its name is the constant itself */
        if (r && r->methods) {
            const P8MethodSet *const m = &p8_method_sets[r->methods - 1];
            for (unsigned i = m->first; i < (unsigned)m->first + m->count; i++)
                if (p8_methods[i].name == k) { *d = V_FUN(method_value(tab, i)); return 0; }
        }
        if (!p8_tab_meta(tab)) { *d = V_NIL; return 0; }
    }
    return table_get(d, *t, V_STR(k));
}
/* A field the record already holds is written in place: __newindex only sees
 * absent keys. */
static int set_field(const Val *t, const Str *k, const Val *v, unsigned slot) {
    if (t->t != P8_TAB || !SHAPED(t->u.t)) return 0;
    Rec *const r = rec_of(t->u.t);
    const P8Shape *const s = &p8_shapes[r->shape];
    if (slot >= s->n || s->keys[slot] != k) return 0;
    uint8_t *const type = &r->type[slot];
    if (*type == P8_NIL) return 0;
    P8_COUNT_SITE(lookups);
    rec_values(r, s->n)[slot] = v->u;
    *type = (uint8_t)v->t;
    return 1;
}
void p8_setf_p(const Val *t, const Str *k, const Val *v, unsigned slot) {
    if (!set_field(t, k, v, slot)) p8_set(*t, V_STR(k), *v);
}
const char *p8_trysetf_p(const Val *t, const Str *k, const Val *v, unsigned slot) {
    return set_field(t, k, v, slot) ? 0 : table_set(*t, V_STR(k), *v);
}
void p8_set_p(const Val *t, const Val *k, const Val *v) { p8_set(*t, *k, *v); }
const char *p8_tryset_p(const Val *t, const Val *k, const Val *v) { return table_set(*t, *k, *v); }
void p8_arith_p(int op, Val *d, const Val *a, const Val *b) { *d = p8_arith(op, *a, *b); }
void p8_unm_p(Val *d, const Val *v) { *d = p8_unm(*v); }
void p8_len_p(Val *d, const Val *v) { *d = p8_len(*v); }
void p8_concat_p(Val *d, const Val *first, int count) { *d = p8_concat(first, count); }
void p8_newtab_p(Val *d, unsigned narr, unsigned nhash) { *d = V_TAB(p8_tab_new(narr, nhash)); }
void p8_newrec_p(Val *d, unsigned shape, unsigned narr, unsigned nhash) { *d = V_TAB(p8_tab_rec(shape, narr, nhash)); }
/* __eq only between two tables that share the same function */
int p8_eq_p(const Val *a, const Val *b) {
    if (a->t == P8_TAB && b->t == P8_TAB && a->u.t != b->u.t && !p8_tab_meta(a->u.t)) return 0;
    if (p8_eq(*a, *b)) return 1;
    if (a->t != P8_TAB || b->t != P8_TAB) return 0;
    const Val fn = meta_of(*a, "__eq");
    if (fn.t == P8_NIL || !p8_eq(fn, meta_of(*b, "__eq"))) return 0;
    const Val result = meta_result(fn, *a, *b);
    return P8_TRUTHY(result);
}
int p8_lt_p(const Val *a, const Val *b) { return p8_lt(*a, *b); }
int p8_le_p(const Val *a, const Val *b) { return p8_le(*a, *b); }

/* Between two frames: the heap and its indexes (no frame on the value
 * stack, the gray list empty). */
void p8_rt_state_io(p8_state_fn io, void *ctx) {
    io(heap, sizeof heap, ctx);
    io(&buf_hi, sizeof buf_hi, ctx);
    io(&imm_lo, sizeof imm_lo, ctx);
    io(holes, sizeof holes, ctx);
    io(&p8_gc_count, sizeof p8_gc_count, ctx);
    io(&p8_open_upvals, sizeof p8_open_upvals, ctx);
}
