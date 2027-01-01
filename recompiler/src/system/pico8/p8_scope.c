#include "p8_scope.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
    P8Upvalue *item;
    uint32_t count, capacity;
} Upvalues;

typedef struct Frame {
    struct Frame *outer;
    uint32_t function;
    size_t floor;       /* first active variable of this function */
    Upvalues upvalues;
    int loops;
} Frame;

typedef struct {
    const P8Tree *tree;
    P8Scopes *out;
    uint32_t *active;   /* symbols in scope, innermost last */
    size_t actives, capacity;
    uint32_t function_capacity, symbol_capacity;
    Upvalues *kept;     /* by function, once closed */
    int failed;
} Resolver;

static void *room(Resolver *r, void *array, size_t *capacity, size_t used, size_t item)
{
    if (used < *capacity) return array;
    const size_t grown = *capacity ? *capacity * 2 : 64;
    void *bigger = realloc(array, grown * item);
    if (!bigger) {
        r->failed = 1;
        return array;
    }
    *capacity = grown;
    return bigger;
}

static int named(const Resolver *r, uint32_t symbol, const char *name, uint32_t size)
{
    const uint32_t at = r->out->symbol[symbol].node;
    if (!at) return size == 4 && !memcmp(name, "_ENV", 4);
    const P8Node *n = &r->tree->node[at];
    return n->size == size && !memcmp(r->tree->pool + n->value, name, size);
}

static uint32_t new_symbol(Resolver *r, uint32_t node, uint32_t function, int loops)
{
    size_t capacity = r->symbol_capacity;
    r->out->symbol = room(r, r->out->symbol, &capacity, r->out->symbols, sizeof *r->out->symbol);
    r->symbol_capacity = (uint32_t)capacity;
    if (r->failed) return 0;
    P8Symbol *s = &r->out->symbol[r->out->symbols];
    s->node = node;
    s->function = function;
    s->flags = loops ? P8V_IN_LOOP : 0;
    return r->out->symbols++;
}

static void declare(Resolver *r, Frame *f, uint32_t node)
{
    const uint32_t symbol = new_symbol(r, node, f->function, f->loops);
    r->active = room(r, r->active, &r->capacity, r->actives, sizeof *r->active);
    if (r->failed) return;
    r->active[r->actives++] = symbol;
    r->out->ref[node].kind = P8R_LOCAL;
    r->out->ref[node].index = symbol;
}

/* Finds a variable from function f, adding the upvalues that lead to it.
 * limit bounds the active variables f sees. */
static int lookup(Resolver *r, Frame *f, size_t limit, const char *name, uint32_t size,
                  P8Ref *ref)
{
    for (size_t i = limit; i > f->floor; --i) {
        if (named(r, r->active[i - 1], name, size)) {
            ref->kind = P8R_LOCAL;
            ref->index = r->active[i - 1];
            return 1;
        }
    }
    for (uint32_t i = 0; i < f->upvalues.count; ++i) {
        if (named(r, f->upvalues.item[i].symbol, name, size)) {
            ref->kind = P8R_UPVALUE;
            ref->index = i;
            return 1;
        }
    }
    P8Ref above;
    if (!f->outer || !lookup(r, f->outer, f->floor, name, size, &above)) return 0;
    P8Upvalue up;
    up.from = above.index;
    up.from_local = above.kind == P8R_LOCAL;
    up.symbol = up.from_local ? above.index : f->outer->upvalues.item[above.index].symbol;
    r->out->symbol[up.symbol].flags |= P8V_CAPTURED;
    size_t capacity = f->upvalues.capacity;
    f->upvalues.item = room(r, f->upvalues.item, &capacity, f->upvalues.count, sizeof up);
    f->upvalues.capacity = (uint32_t)capacity;
    if (r->failed) return 0;
    f->upvalues.item[f->upvalues.count] = up;
    ref->kind = P8R_UPVALUE;
    ref->index = f->upvalues.count++;
    return 1;
}

static void use(Resolver *r, Frame *f, uint32_t node, int assigned)
{
    const P8Node *n = &r->tree->node[node];
    P8Ref *ref = &r->out->ref[node];
    if (lookup(r, f, r->actives, r->tree->pool + n->value, n->size, ref)) {
        if (assigned && !r->failed) {
            const uint32_t symbol = ref->kind == P8R_LOCAL
                ? ref->index : f->upvalues.item[ref->index].symbol;
            r->out->symbol[symbol].flags |= P8V_ASSIGNED;
        }
    } else if (!r->failed && lookup(r, f, r->actives, "_ENV", 4, ref)) {
        ref->global = 1;
    }
}

static void walk(Resolver *r, Frame *f, uint32_t n);

static void walk_list(Resolver *r, Frame *f, uint32_t n)
{
    for (; n && !r->failed; n = r->tree->node[n].next) walk(r, f, n);
}

/* A block walked in its own scope. */
static void scoped(Resolver *r, Frame *f, uint32_t block)
{
    const size_t outer = r->actives;
    walk_list(r, f, r->tree->node[block].a);
    r->actives = outer;
}

static void function(Resolver *r, Frame *outer, uint32_t node)
{
    size_t capacity = r->function_capacity;
    const size_t before = capacity;
    r->out->function = room(r, r->out->function, &capacity, r->out->functions,
                            sizeof *r->out->function);
    if (!r->failed && capacity != before) {
        Upvalues *kept = realloc(r->kept, capacity * sizeof *kept);
        if (kept) r->kept = kept;
        else r->failed = 1;
    }
    r->function_capacity = (uint32_t)capacity;
    if (r->failed) return;

    const uint32_t index = r->out->functions++;
    Frame f = { outer, index, r->actives, { 0 }, 0 };
    r->out->function[index].node = node;
    r->out->function[index].parent = outer ? outer->function : 0;
    memset(&r->kept[index], 0, sizeof *r->kept);

    if (!outer) {
        /* the main chunk receives "_ENV" from its loader */
        const uint32_t env = new_symbol(r, 0, 0, 0);
        f.upvalues.item = malloc(sizeof *f.upvalues.item);
        if (r->failed || !f.upvalues.item) {
            r->failed = 1;
            free(f.upvalues.item);
            return;
        }
        f.upvalues.count = f.upvalues.capacity = 1;
        f.upvalues.item[0] = (P8Upvalue){ env, 0, 1 };
    }
    const P8Node *fn = &r->tree->node[node];
    for (uint32_t p = fn->a; p && !r->failed; p = r->tree->node[p].next) declare(r, &f, p);
    scoped(r, &f, fn->b);
    r->actives = f.floor;
    r->kept[index] = f.upvalues;
}

static void walk(Resolver *r, Frame *f, uint32_t n)
{
    const P8Node *node = &r->tree->node[n];
    const P8Node *all = r->tree->node;
    switch (node->kind) {
    case P8N_NAME:
        use(r, f, n, 0);
        break;
    case P8N_FUNCTION:
        function(r, f, n);
        break;
    case P8N_BLOCK:
        scoped(r, f, n);
        break;
    case P8N_LOCAL:
        walk_list(r, f, node->b);
        for (uint32_t name = node->a; name && !r->failed; name = all[name].next)
            declare(r, f, name);
        break;
    case P8N_LOCAL_FUNCTION:
        declare(r, f, node->a);
        function(r, f, node->b);
        break;
    case P8N_ASSIGN:
        for (uint32_t t = node->a; t && !r->failed; t = all[t].next) {
            if (all[t].kind == P8N_NAME) use(r, f, t, 1);
            else walk(r, f, t);
        }
        walk_list(r, f, node->b);
        break;
    case P8N_COMPOUND:
        if (all[node->a].kind == P8N_NAME) use(r, f, node->a, 1);
        else walk(r, f, node->a);
        walk(r, f, node->b);
        break;
    case P8N_WHILE:
        walk(r, f, node->a);
        ++f->loops;
        scoped(r, f, node->b);
        --f->loops;
        break;
    case P8N_REPEAT: {
        /* the condition sees the locals of the body */
        const size_t outer = r->actives;
        ++f->loops;
        walk_list(r, f, all[node->a].a);
        walk(r, f, node->b);
        --f->loops;
        r->actives = outer;
        break;
    }
    case P8N_NUMERIC_FOR:
    case P8N_GENERIC_FOR: {
        const size_t outer = r->actives;
        walk_list(r, f, node->b);
        if (node->kind == P8N_NUMERIC_FOR) {
            walk(r, f, node->c);
            if (node->e) walk(r, f, node->e);
        }
        ++f->loops;
        for (uint32_t name = node->a; name && !r->failed; name = all[name].next)
            declare(r, f, name);
        scoped(r, f, node->d);
        --f->loops;
        r->actives = outer;
        break;
    }
    default:
        /* the remaining nodes evaluate their children in this order */
        walk_list(r, f, node->a);
        walk_list(r, f, node->b);
        walk_list(r, f, node->c);
        break;
    }
}

int p8_resolve(const P8Tree *tree, P8Scopes *out)
{
    Resolver r = { 0 };
    memset(out, 0, sizeof *out);
    r.tree = tree;
    r.out = out;
    out->ref = calloc(tree->count, sizeof *out->ref);
    if (!out->ref) return 1;
    function(&r, NULL, tree->root);

    /* Gather the upvalues, grouped by function. */
    if (!r.failed) {
        for (uint32_t i = 0; i < out->functions; ++i) out->upvalues += r.kept[i].count;
        out->upvalue = malloc((out->upvalues ? out->upvalues : 1) * sizeof *out->upvalue);
        if (!out->upvalue) r.failed = 1;
    }
    uint32_t at = 0;
    for (uint32_t i = 0; i < out->functions; ++i) {
        if (!r.failed) {
            out->function[i].first_upvalue = at;
            out->function[i].upvalues = r.kept[i].count;
            if (r.kept[i].count)
                memcpy(out->upvalue + at, r.kept[i].item, r.kept[i].count * sizeof *out->upvalue);
            at += r.kept[i].count;
        }
        free(r.kept[i].item);
    }
    free(r.kept);
    free(r.active);
    if (!r.failed) return 0;
    p8_scopes_free(out);
    return 1;
}

void p8_scopes_free(P8Scopes *scopes)
{
    free(scopes->ref);
    free(scopes->symbol);
    free(scopes->function);
    free(scopes->upvalue);
    memset(scopes, 0, sizeof *scopes);
}
