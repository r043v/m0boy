/* PICO-8 runtime for recompiled cartridges: the values, tables, closures and
 * garbage-collected heap the generated C code (p8_gen.c) runs on, in plain C
 * for the Cortex-M0+ and the host harness.
 *
 * The generated code is the cartridge's Lua written out as C by p8n: one
 * function per Lua function, registers in an explicit value stack, numbers in
 * 16.16 fixed point. */
#ifndef P8RT_H
#define P8RT_H

#include <stddef.h>
#include <stdint.h>
#include "fix32.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { K_FREE = 0, K_STR, K_TAB, K_CLO, K_UPV, K_VALS, K_NODES, K_CHARS };

#ifdef P8_PROFILE_SITES
typedef struct { unsigned long long count, bytes; } P8AllocationStats;
typedef struct {
    unsigned long long lookups, collisions;
    unsigned long long gc_periodic, gc_pressure, gc_stress;
    unsigned long long direct_lua, indirect_lua, direct_native, indirect_native;
    P8AllocationStats allocations[K_CHARS]; /* indexed by kind - K_STR */
} P8SiteStats;
extern P8SiteStats p8_total, p8_outside, *p8_current_site;
#define P8_COUNT_SITE(field) do { ++p8_total.field; ++p8_current_site->field; } while (0)
#else
#define P8_COUNT_SITE(field) ((void)0)
#endif

enum { P8_NIL = 0, P8_BOOL, P8_NUM, P8_STR, P8_TAB, P8_FUN, P8_CFN, P8_THREAD };
/* Private to snapshot arrays. Never exposed to Lua or packed into hash nodes. */
#define P8_SAVED_UPVAL (P8_THREAD + 1)

struct Clo;
struct Str;
struct Tab;
typedef struct Val Val;
/* args at base[0..nargs-1]; results go to base[0..], the count is returned */
typedef int (*P8Fn)(Val *base, int nargs, struct Clo *cl);

typedef union VU {
    fix32_t n;
    int b;
    const struct Str *s;
    struct Tab *t;
    const struct Clo *c;
    P8Fn f;
    struct UpV *uv; /* the link of the open list, in an open upvalue */
} VU;

struct Val {
    VU u;
    uint32_t t;
};

typedef struct Str {
    const char *s;
    uint32_t hash;
    uint32_t len;
} Str;

/* An upvalue: the stack slot while open, its own copy of the value afterwards.
 * While it is open the copy is unused and the link of the open list (highest
 * slot first) lives there. */
typedef struct UpV {
    Val *v;
    Val closed;
} UpV;
#define UPV_NEXT(x) ((x)->closed.u.uv)

/* The number of upvalues of a heap closure is in its block header; a static
 * closure has none. */
typedef struct Clo {
    P8Fn fn;
    UpV *up[1];
} Clo;

/* 12 bytes on the console, like every object the program holds a pointer to.
 * The capacity of arr is the size of its block. */
typedef struct Node Node;
typedef struct Tab {
    Val *arr;
    Node *node;
    uint16_t asize, hcap; /* elements in use; number of nodes (0: none) */
} Tab;

/* hcap also says whether the table is a record (see p8rt.c) */
#define P8_SHAPED 0x8000u
#define HCAP(t) ((unsigned)((t)->hcap & (P8_SHAPED - 1u)))
#define SHAPED(t) ((t)->hcap & P8_SHAPED)
typedef struct { const struct Str *const *keys; uint8_t n; } P8Shape;
extern const P8Shape p8_shapes[];
void p8_newrec_p(struct Val *d, unsigned shape, unsigned narr, unsigned nhash);
struct Tab *p8_tab_rec(unsigned shape, unsigned narr, unsigned nhash);

/* Methods the compiler keeps in ROM: functions that differ from one table to
 * the next only by that table.  A table names its set under p8_methods_key;
 * reading a method gives a function value that holds the table and the method,
 * with no allocation: P8_FUN whose pointer is odd. */
typedef struct { P8Fn fn; const Str *name; } P8Method;
typedef struct { uint16_t first, count; } P8MethodSet;
extern const P8Method p8_methods[];
extern const P8MethodSet p8_method_sets[];
void p8_tab_methods(struct Tab *t, int set);
#define P8_IS_METHOD(c) ((uintptr_t)(c) & 1u)

#define V_NIL ((Val){{0}, P8_NIL})
#define V_BOOL(x) ((Val){{.b = (x) ? 1 : 0}, P8_BOOL})
#define V_NUM(x) ((Val){{.n = (x)}, P8_NUM})
#define V_STR(p) ((Val){{.s = (p)}, P8_STR})
#define V_THREAD(p) ((Val){{.t = (p)}, P8_THREAD})
typedef struct { int pc, top; } P8Resume;
extern P8Resume resume[];
#define V_TAB(p) ((Val){{.t = (p)}, P8_TAB})
#define V_FUN(p) ((Val){{.c = (p)}, P8_FUN})
#define V_CFN(p) ((Val){{.f = (p)}, P8_CFN})

#define P8_TRUTHY(v) ((v).t > P8_BOOL || ((v).t == P8_BOOL && (v).u.b))

/* ---- configuration (override with -D, or a p8_config.h next to this file) ---- */
#if defined(__has_include)
#if __has_include("p8_config.h")
#include "p8_config.h"
#endif
#if __has_include("p8_gen_config.h")
#include "p8_gen_config.h"
#endif
#endif
#ifndef P8_HEAP_BYTES
#define P8_HEAP_BYTES 12288
#endif
#ifndef P8_STACK_VALS
#define P8_STACK_VALS 72
#endif

/* ---- hash nodes ---- */
/* Lua 5.2's chained scatter table, no load factor.  A node holds the two
 * payloads, the types of key and value and the link to the next node of its
 * chain.  A console with a small heap (32-bit) packs them into 10 bytes: the
 * link is then the next node's index + 1 in 10 bits, so a table holds at most
 * 1023 hash keys (10 KiB). */
#ifndef P8_COMPACT_NODES
#if P8_HEAP_BYTES <= 20480 && UINTPTR_MAX == 0xffffffffu
#define P8_COMPACT_NODES 1
#else
#define P8_COMPACT_NODES 0
#endif
#endif
#if P8_COMPACT_NODES
#define P8_MAX_NODES 1023u
struct Node {
    uint16_t key[2], val[2];
    uint16_t meta; /* value type: bits 0-2, key type: bits 3-5, next + 1: bits 6-15 */
};
#else
#define P8_MAX_NODES 32767u
struct Node {
    VU key, val;
    uint32_t meta; /* value type: bits 0-2, key type: bits 3-5, next: bits 16-31 (signed) */
};
#endif

/* ---- state ---- */
extern Val p8_stack[P8_STACK_VALS];
extern Val *p8_top;      /* end of the running frame: the garbage collector scans below it */
extern UpV *p8_open_upvals;
#ifdef P8_STACK_STATS /* host harness: deepest frame reached */
extern Val *p8_stack_high;
#define P8_TRACK_STACK(top) do { if ((top) > p8_stack_high) p8_stack_high = (top); } while (0)
#else
#define P8_TRACK_STACK(top) do { } while (0)
#endif
extern uint32_t p8_gc_count;

/* The generated code's own roots (its globals): called by the collector. */
void p8_gen_mark_roots(void (*mark)(const Val *v));
void p8_gen_reset_globals(void); /* as before the main chunk ran */
void p8_lib_restart(void);
void p8_gen_callbacks(void); /* a cartridge with a globals table: read _init, _update, _draw again */
/* Every global the cartridge can change (save states). */
void p8_gen_state_globals(void (*visit)(Val *v));
/* Save states: each part of the runtime streams its state (the heap holds
 * absolute pointers: a state only loads into the firmware that wrote it). */
typedef void (*p8_state_fn)(void *data, uint32_t bytes, void *ctx);
void p8_rt_state_io(p8_state_fn io, void *ctx);
void p8_gfx_state_io(p8_state_fn io, void *ctx);   /* drawing state, screen, input */
void p8_lib_state_io(p8_state_fn io, void *ctx);   /* random numbers */
void p8_audio_state_io(p8_state_fn io, void *ctx); /* channels and music */

/* Fatal error: shows the message and stops the cartridge; never returns. */
void p8_error(const char *msg, const char *what) __attribute__((noreturn));

/* ---- heap ---- */
void p8_heap_init(void);
void p8_gc(void);
/* compacts the heap if it got holey; only when no C code holds a pointer into it */
void p8_gc_between_frames(void);
size_t p8_heap_free_bytes(void);
size_t p8_heap_total_bytes(void);

/* ---- strings, tables, closures ---- */
const Str *p8_str_new(const char *s, size_t len);
/* the text of a heap string moves when the collector runs: copy from it with this */
const Str *p8_str_sub(const Str *src, size_t offset, size_t len);
uint32_t p8_str_hash(const char *s, size_t len);
Tab *p8_tab_new(unsigned narr, unsigned nhash);
#define P8_HAS_METATABLE 1
Tab *p8_tab_meta(const Tab *t);
void p8_tab_set_meta(Tab *t, Tab *meta);
Val p8_get(Val t, Val k);
Val p8_get_str(Val t, const Str *k);
void p8_set(Val t, Val k, Val v);
Val p8_tab_geti(const Tab *t, int32_t i);
void p8_tab_seti(Tab *t, int32_t i, Val v);
int32_t p8_tab_len(const Tab *t);
/* next key after k (nil: first); returns 0 at the end */
int p8_tab_next(const Tab *t, Val k, Val *key, Val *val);
Clo *p8_clo_new(P8Fn fn, uint32_t nup);
UpV *p8_upval_find(Val *slot);
void p8_upval_close(Val *level);
void p8_upval_close_one(Val *slot); /* the variable of one slot only */

/* ---- operations the generated code calls ---- */
int p8_call(Val *fn, int nargs);
/* After a built-in called by name, with its arguments at fn + 1: its n results
 * move down to fn, where a call leaves them. */
int p8_results(Val *fn, int n);
Val p8_arith(int op, Val a, Val b);
int p8_eq(Val a, Val b);
int p8_lt(Val a, Val b);
int p8_le(Val a, Val b);
Val p8_len(Val v);
Val p8_concat(const Val *first, int count);
Val p8_unm(Val v);
const char *p8_typename(Val v);
fix32_t p8_tonumber_slow(Val v, int *ok);

#define P8_OP_ADD 0
#define P8_OP_SUB 1
#define P8_OP_MUL 2
#define P8_OP_DIV 3
#define P8_OP_MOD 4
#define P8_OP_POW 5
#define P8_OP_IDIV 6
#define P8_OP_BAND 7
#define P8_OP_BOR 8
#define P8_OP_BXOR 9
#define P8_OP_SHL 10
#define P8_OP_SHR 11
#define P8_OP_LSHR 12
#define P8_OP_ROTL 13
#define P8_OP_ROTR 14

/* What the generated code calls: pointers to values and to constants, never
 * values passed or returned by value (the compiler gives each of those a stack
 * slot of its own in the large generated functions, and the stack is small). */
extern const Val p8_k_nil, p8_k_true, p8_k_false;
int p8_fail_access(const char *message);
/* returned by the access functions when a metamethod suspended */
extern const char p8_suspended[];
const char *p8_meta_resume_p(Val *d, int nargs);
/* Generated reads, and the writes of a cartridge that resumes, return NULL on
 * success or a static error message. */
const char *p8_get_p(Val *d, const Val *t, const Val *k);
/* `slot` is where every record that has the field k keeps it (255: none). */
const char *p8_gets_p(Val *d, const Val *t, const Str *k, unsigned slot);
/* a field a record holds is read in line: no call, no search */
__attribute__((always_inline)) static inline int p8_fld(Val *d, const Val *t, const Str *k, unsigned slot) {
    if (t->t == P8_TAB && SHAPED(t->u.t)) {
        const uint8_t *const rec = (const uint8_t *)(const void *)t->u.t->node; /* a record's prefix */
        const P8Shape *const s = &p8_shapes[rec[0]];
        const unsigned n = s->n;
        if (slot < n && s->keys[slot] == k) {
            const unsigned type = rec[2 + slot];
            if (type != P8_NIL) { /* the values follow the types, aligned */
                d->u = ((const VU *)(const void *)(rec + ((2u + n + sizeof(VU) - 1u) & ~(sizeof(VU) - 1u))))[slot];
                d->t = type;
                return 1;
            }
        }
    }
    return 0;
}
__attribute__((always_inline)) static inline const char *p8_gets_i(Val *d, const Val *t, const Str *k, unsigned slot) {
    if (!p8_fld(d, t, k, slot)) return p8_gets_p(d, t, k, slot);
    P8_COUNT_SITE(lookups);
    return 0;
}
void p8_setf_p(const Val *t, const Str *k, const Val *v, unsigned slot);
const char *p8_trysetf_p(const Val *t, const Str *k, const Val *v, unsigned slot);
void p8_set_p(const Val *t, const Val *k, const Val *v);
/* In a loop `loop` (the FORPREP registers): walks past the elements of t whose
 * field k differs from want, never past the last iteration. */
void p8_scan_p(const Val *t, Val *loop, const Str *k, unsigned slot, const Val *want, int skip_nil);
const char *p8_tryset_p(const Val *t, const Val *k, const Val *v);
void p8_arith_p(int op, Val *d, const Val *a, const Val *b);
void p8_unm_p(Val *d, const Val *v);
void p8_peek_p(Val *d, const Val *address, int size);
void p8_len_p(Val *d, const Val *v);
void p8_concat_p(Val *d, const Val *first, int count);
void p8_newtab_p(Val *d, unsigned narr, unsigned nhash);
int p8_eq_p(const Val *a, const Val *b);
/* a == b when finding out runs no code: 1, 0, or -1 (tables with a metatable) */
__attribute__((always_inline)) static inline int p8_pure_eq(const Val *a, const Val *b) {
    if (a->t != b->t) return 0;
    switch (a->t) {
    case P8_NIL: return 1;
    case P8_NUM: return a->u.n == b->u.n;
    case P8_BOOL: return a->u.b == b->u.b;
    case P8_STR: return p8_eq_p(a, b) == 1;
    case P8_TAB: return a->u.t == b->u.t ? 1 : p8_tab_meta(a->u.t) || p8_tab_meta(b->u.t) ? -1 : 0;
    default: return p8_eq_p(a, b) == 1;
    }
}
/* the iterations of the FORPREP registers `loop` that can be walked without
 * running their body: from *i up to, never including, *last */
static inline int p8_loop_span(const Val *loop, int *i, int *last) {
    if (loop[2].u.n != fix32_from_int(1) || (loop[0].u.n & 0xffff)) return 0;
    *i = loop[0].u.n >> 16;
    *last = loop[1].u.n >> 16;
    return *i >= 1;
}
int p8_lt_p(const Val *a, const Val *b);
int p8_le_p(const Val *a, const Val *b);
#define P8_ARITH_INLINE(name, op, fn) \
    static inline void name(Val *d, const Val *a, const Val *b) { \
        if (a->t == P8_NUM && b->t == P8_NUM) { const fix32_t r = fn(a->u.n, b->u.n); d->u.n = r; d->t = P8_NUM; } \
        else p8_arith_p(op, d, a, b); \
    }
P8_ARITH_INLINE(p8_add_p, P8_OP_ADD, fix32_add)
P8_ARITH_INLINE(p8_sub_p, P8_OP_SUB, fix32_sub)
P8_ARITH_INLINE(p8_mul_p, P8_OP_MUL, fix32_mul)
P8_ARITH_INLINE(p8_div_p, P8_OP_DIV, fix32_div)
P8_ARITH_INLINE(p8_mod_p, P8_OP_MOD, fix32_mod)
static inline int p8_eqi_p(const Val *a, const Val *b) {
    if (a->t != b->t) return 0;
    if (a->u.n == b->u.n) return 1;
    if (a->t == P8_NUM || a->t == P8_BOOL) return 0;
    return p8_eq_p(a, b); /* strings by content, tables through __eq */
}
static inline int p8_lti_p(const Val *a, const Val *b) { return (a->t == P8_NUM && b->t == P8_NUM) ? a->u.n < b->u.n : p8_lt_p(a, b); }
static inline int p8_lei_p(const Val *a, const Val *b) { return (a->t == P8_NUM && b->t == P8_NUM) ? a->u.n <= b->u.n : p8_le_p(a, b); }
/* numeric for: the three control values must be numbers */
void p8_forprep(Val *ra);

/* ---- helpers for natives ---- */
#define P8_ARG(i) ((i) < nargs ? base[i] : V_NIL)
fix32_t p8_arg_num_slow(const Val *base, int nargs, int i, fix32_t def);
static inline fix32_t p8_arg_num(const Val *base, int nargs, int i, fix32_t def) {
    return (i < nargs && base[i].t == P8_NUM) ? base[i].u.n : p8_arg_num_slow(base, nargs, i, def);
}
static inline int p8_arg_int(const Val *base, int nargs, int i, int def) { return fix32_to_int(p8_arg_num(base, nargs, i, fix32_from_int(def))); }

/* number to text, as tostr() prints it */
int p8_fix_to_str(char *out, fix32_t n);

/* cartdata storage: weak no-ops keep it in RAM */
#define P8_CARTDATA_BYTES 256
int p8_cartdata_load(const char *id, uint8_t *bytes); /* 1: data was stored */
void p8_cartdata_save(const char *id, const uint8_t *bytes);

#ifdef __cplusplus
}
#endif

#endif
