/* C code of a lowered PICO-8 cartridge, on the p8rt runtime.
 *
 * One C function per Lua function. Every SSA value lives in a slot of the value
 * stack (slots are shared between values that are never live together), so
 * that a coroutine snapshot and the collector see all of them and a resumed
 * function only has to jump back to its resume point. The frame is
 *
 *   R[0, params)           parameters
 *   R[params, cells_end)   captured locals, one slot each (open upvalues)
 *   R[cells_end, area)     other values
 *   R[area, frame)         call area: callee, arguments, results
 */
#include "p8_emit.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NONE UINT32_MAX
#define NODE(n) (e->tree->node[n])
#define INS(n) (e->ir->ins[n])
#define ARG(ins, i) (e->ir->extra[(ins)->args + (i)])

static const char *const native_names[] = {
#define P8_NATIVE(name, fn) #name,
#include "p8_natives.def"
#undef P8_NATIVE
};
static const char *const native_fns[] = {
#define P8_NATIVE(name, fn) #fn,
#include "p8_natives.def"
#undef P8_NATIVE
};
static const struct { const char *name; uint32_t raw; } const_globals[] = {
#define P8_CONST(name, raw) { (const char[]){ name, 0 }, raw },
#include "p8_consts.def"
#undef P8_CONST
};
enum {
    N_NATIVES = sizeof native_names / sizeof *native_names,
    N_CONSTS = sizeof const_globals / sizeof *const_globals
};
static const char *const callback_names[4] = { "_init", "_update", "_update60", "_draw" };

typedef struct {
    const char *name;
    uint32_t size;
    int get, set, native, constant;
    uint32_t rom; /* the one store of a global kept in ROM, 0: in RAM */
} Global;

typedef struct {
    const char *text;
    uint32_t size;
} String;

typedef struct {
    int string;     /* else a number */
    uint32_t value; /* number bits or string number */
} Constant;

/* The constant keys stored into a table by the function that makes it. A wrong
 * guess only costs the slot: other keys go to the hash part of the table, and an
 * unset slot reads as nil. */
enum { SHAPE_KEYS = 32, SHAPES = 255, SHAPE_SLOTS = 64 };
typedef struct {
    uint32_t table; /* the NEWTABLE */
    uint32_t keys;
    uint32_t key[SHAPE_KEYS]; /* strings */
} Shape;

/* ROM methods: "obj.name = function ... end" on a table made here, by functions
 * that capture obj alone, under a name stored nowhere else. One object differs
 * from the next by obj only: the functions stay in ROM and the table records
 * which set it has, so there is no closure, no upvalue and no field. */
enum { METHODS = 512, METHOD_SETS = 63 };
typedef struct {
    uint32_t function, node; /* the body, and the STRING node of its name */
} Method;
typedef struct { uint32_t table, first, count; } MethodSet;

typedef struct {
    const P8Tree *tree;
    const P8Scopes *scopes;
    P8Ir *ir;
    FILE *out;
    uint32_t env; /* the symbol of the implicit "_ENV" */
    int env_table, resumable, cart_writable, uses_mem, uses_reload, uses_run, uses_pow;

    Global *global;
    String *string;
    Constant *constant;
    uint32_t globals, global_room, strings, string_room, constants, constant_room;

    Shape *shape;
    uint32_t shapes, shape_room;
    /* Each field name gets one slot, the same in every shape that holds it, so
     * that a read compares one key. By string; SHAPE_SLOTS and beyond: none. */
    uint8_t *key_slot;
    uint32_t key_slots;

    Method method[METHODS];
    MethodSet method_set[METHOD_SETS];
    uint32_t methods, method_sets;
    uint8_t *method_body;  /* by function */
    uint8_t *by_method;    /* CLOSURE and STORE that a method set replaces */
    uint8_t *set_at;       /* the first such CLOSURE: its set plus one */

    /* by instruction */
    uint32_t *shape_of;    /* NEWTABLE: its shape plus one */
    uint32_t *slot;        /* frame slot of a value, or NONE */
    uint32_t *offset;      /* CALL, VARARG: where in the call area an open tuple is */
    uint8_t *expanded;     /* VARARG: consumed as an open tuple */
    uint8_t *role;         /* FORNUM: initial, limit or step */
    uint8_t *used;         /* operand count of a value, saturating at 2 */
    uint8_t *in_branch;    /* a condition written in the "if" that reads it */
    uint8_t *in_place;     /* LOAD: its one reader names the cell itself */
    uint8_t *threaded;     /* JUMP that takes the branch of the block it enters */
    uint8_t *num;          /* proven to be a number */
    uint8_t *scalar;       /* a number held in a C variable, not in the frame */
    uint32_t *placed;      /* the call whose area holds this value from the start */
    uint32_t *place;       /* and its position there */

    /* the function being written */
    uint32_t function;
    uint32_t params, cells, area, frame, extra;
    uint32_t *point_of; /* by instruction: resume point */
    int failed;
} Emitter;

#define E(...) fprintf(e->out, __VA_ARGS__)

static void *grow(Emitter *e, void *array, uint32_t *room, uint32_t used, size_t item)
{
    if (used < *room) return array;
    const uint32_t bigger = *room ? *room * 2 : 64;
    void *grown = realloc(array, bigger * item);
    if (!grown) {
        e->failed = 1;
        return array;
    }
    *room = bigger;
    return grown;
}

/* ---- registries ---- */

static uint32_t string_id(Emitter *e, const char *text, uint32_t size)
{
    for (uint32_t i = 0; i < e->strings; ++i)
        if (e->string[i].size == size && !memcmp(e->string[i].text, text, size)) return i;
    e->string = grow(e, e->string, &e->string_room, e->strings, sizeof *e->string);
    if (e->failed) return 0;
    e->string[e->strings] = (String){ text, size };
    return e->strings++;
}

static uint32_t constant_id(Emitter *e, int string, uint32_t value)
{
    for (uint32_t i = 0; i < e->constants; ++i)
        if (e->constant[i].string == string && e->constant[i].value == value) return i;
    e->constant = grow(e, e->constant, &e->constant_room, e->constants, sizeof *e->constant);
    if (e->failed) return 0;
    e->constant[e->constants] = (Constant){ string, value };
    return e->constants++;
}

static Global *global_named(const Emitter *e, const char *name, uint32_t size)
{
    for (uint32_t i = 0; i < e->globals; ++i)
        if (e->global[i].size == size && !memcmp(e->global[i].name, name, size))
            return &e->global[i];
    return NULL;
}

static void declare_global(Emitter *e, uint32_t node, int get, int set)
{
    const char *name = e->tree->pool + NODE(node).value;
    const uint32_t size = NODE(node).size;
    Global *g = global_named(e, name, size);
    if (!g) {
        e->global = grow(e, e->global, &e->global_room, e->globals, sizeof *e->global);
        if (e->failed) return;
        g = &e->global[e->globals++];
        *g = (Global){ name, size, 0, 0, -1, -1 };
        for (int i = 0; i < N_NATIVES; ++i)
            if (strlen(native_names[i]) == size && !memcmp(native_names[i], name, size)) g->native = i;
        for (int i = 0; i < N_CONSTS; ++i)
            if (strlen(const_globals[i].name) == size && !memcmp(const_globals[i].name, name, size))
                g->constant = i;
    }
    g->get |= get;
    g->set |= set;
}

static int has_global_slot(const Global *g)
{
    return g->set || (g->native < 0 && g->constant < 0);
}

static uint32_t unparenthesized(const Emitter *e, uint32_t n)
{
    while (NODE(n).kind == P8N_PAREN) n = NODE(n).a;
    return n;
}

static int env_variable(const Emitter *e, uint32_t n)
{
    const P8Ref *ref = &e->scopes->ref[n];
    if (NODE(n).kind != P8N_NAME || ref->global || ref->kind != P8R_UPVALUE) return 0;
    const uint32_t f = e->function;
    return e->scopes->upvalue[e->scopes->function[f].first_upvalue + ref->index].symbol == e->env;
}

/* The node naming a global: a free name, or _ENV indexed by a constant. */
static uint32_t global_name(const Emitter *e, uint32_t n)
{
    const P8Node *node = &NODE(n);
    if (node->kind == P8N_NAME) return e->scopes->ref[n].global ? n : 0;
    if (node->kind != P8N_INDEX || NODE(node->b).kind != P8N_STRING) return 0;
    const uint32_t object = unparenthesized(e, node->a);
    const P8Ref *ref = &e->scopes->ref[object];
    if (NODE(object).kind != P8N_NAME || ref->global) return 0;
    const P8Node *text = &NODE(object);
    return text->size == 4 && !memcmp(e->tree->pool + text->value, "_ENV", 4) ? node->b : 0;
}

/* Globals come from the syntax tree, unreachable code included. */
static void find_globals(Emitter *e)
{
    uint8_t *written = calloc(e->tree->count, 1);
    if (!written) {
        e->failed = 1;
        return;
    }
    for (uint32_t n = 1; n < e->tree->count; ++n) {
        if (NODE(n).kind == P8N_ASSIGN)
            for (uint32_t t = NODE(n).a; t; t = NODE(t).next) written[t] = 1;
        if (NODE(n).kind == P8N_COMPOUND) written[NODE(n).a] = 2;
    }
    for (uint32_t n = 1; n < e->tree->count; ++n) {
        const uint32_t name = global_name(e, n);
        if (name) declare_global(e, name, written[n] != 1, written[n] != 0);
    }
    free(written);
}

/* ---- "_ENV" ---- */

static int env_upvalue(const Emitter *e, uint32_t function, uint32_t index)
{
    const P8Function *f = &e->scopes->function[function];
    return e->scopes->upvalue[f->first_upvalue + index].symbol == e->env;
}

/* A load of the implicit "_ENV". */
static int env_load(const Emitter *e, uint32_t function, uint32_t v)
{
    const P8Ins *ins = &e->ir->ins[v];
    if (ins->op != P8I_LOAD) return 0;
    const P8Ins *cell = &e->ir->ins[ins->a];
    return cell->op == P8I_UPCELL && env_upvalue(e, function, cell->a);
}

/* The object of a global access, when globals are C variables. */
static int global_access(const Emitter *e, const P8Ins *ins)
{
    return !e->env_table && (ins->op == P8I_INDEX || ins->op == P8I_STORE) &&
           env_load(e, e->function, ins->a) && INS(ins->b).op == P8I_STRING;
}

static unsigned operands(int op)
{
    switch (op) {
    case P8I_UNARY: case P8I_SETLIST: case P8I_CALL: case P8I_PICK: case P8I_CELL:
    case P8I_LOAD: case P8I_FORNUM: case P8I_BRANCH: return 1;
    case P8I_BINARY: case P8I_INDEX: case P8I_SAVE: case P8I_FORNEXT: return 3;
    case P8I_STORE: case P8I_FORTEST: case P8I_FORMORE: return 7;
    default: return 0;
    }
}

/* Globals live in a table when the cartridge handles "_ENV" itself. */
static int needs_env_table(Emitter *e)
{
    for (uint32_t s = 0; s < e->scopes->symbols; ++s) {
        const uint32_t n = e->scopes->symbol[s].node;
        if (n && NODE(n).size == 4 && !memcmp(e->tree->pool + NODE(n).value, "_ENV", 4)) return 1;
    }
    for (uint32_t f = 0; f < e->ir->functions; ++f) {
        const P8IrFunction *function = &e->ir->function[f];
        for (uint32_t b = function->first_block; b < function->first_block + function->blocks; ++b) {
            const P8Block *block = &e->ir->block[b];
            for (int phis = 0; phis < 2; ++phis) {
                for (uint32_t n = phis ? block->phis : block->first; n; n = INS(n).next) {
                    const P8Ins *ins = &INS(n);
                    const unsigned named = operands(ins->op);
                    const int access = ins->op == P8I_INDEX || ins->op == P8I_STORE;
                    if ((named & 1) && env_load(e, f, ins->a) &&
                        !(access && INS(ins->b).op == P8I_STRING))
                        return 1;
                    if ((named & 2) && env_load(e, f, ins->b)) return 1;
                    if ((named & 4) && env_load(e, f, ins->c)) return 1;
                    for (uint32_t i = 0; i < ins->nargs; ++i)
                        if (env_load(e, f, ARG(ins, i))) return 1;
                    if (ins->op == P8I_SAVE && INS(ins->a).op == P8I_UPCELL &&
                        env_upvalue(e, f, INS(ins->a).a))
                        return 1;
                }
            }
        }
    }
    return 0;
}

/* What a name the cartridge can reach asks of the runtime. */
static void note_name(Emitter *e, const char *name, uint32_t size)
{
    if (size == 3 && !memcmp(name, "run", 3)) e->uses_run = 1;
    if ((size == 4 && !memcmp(name, "flip", 4)) || (size == 8 && !memcmp(name, "coresume", 8)))
        e->resumable = 1;
    if (size == 4 && (!memcmp(name, "mset", 4) || !memcmp(name, "sset", 4) || !memcmp(name, "fset", 4)))
        e->cart_writable = 1;
    const int peek = size >= 4 && !memcmp(name, "peek", 4);
    const int reload = size == 6 && !memcmp(name, "reload", 6);
    if (peek || reload || (size >= 4 && !memcmp(name, "poke", 4)) ||
        (size >= 3 && !memcmp(name, "mem", 3))) {
        e->uses_mem = 1;
        if (!peek) e->cart_writable = 1;
        if (reload) e->uses_reload = 1;
    }
}

/* ---- one function: tuples, slots ---- */

static int live_block(const Emitter *e, uint32_t b) { return e->ir->block[b].last != 0; }

#define FOR_BLOCKS(b) \
    for (uint32_t b = e->ir->function[e->function].first_block; \
         b < e->ir->function[e->function].first_block + e->ir->function[e->function].blocks; ++b) \
        if (live_block(e, b))

/* Results of a call are read right after it: move each PICK there, in order. */
static void place_picks(Emitter *e)
{
    uint32_t *pick = NULL, room = 0, count = 0;
    FOR_BLOCKS(b) {
        P8Block *block = &e->ir->block[b];
        uint32_t *link = &block->first, last = 0;
        while (*link) {
            const uint32_t n = *link;
            if (INS(n).op != P8I_PICK) {
                last = n;
                link = &INS(n).next;
                continue;
            }
            pick = grow(e, pick, &room, count, sizeof *pick);
            if (e->failed) break;
            pick[count++] = n;
            *link = INS(n).next;
        }
        block->last = last;
    }
    /* last first, each right behind its producer: their order is kept */
    while (count-- && !e->failed) {
        const uint32_t n = pick[count], producer = INS(n).a, home = INS(producer).block;
        INS(n).block = home;
        INS(n).next = INS(producer).next;
        INS(producer).next = n;
        if (e->ir->block[home].last == producer) e->ir->block[home].last = n;
    }
    free(pick);
}

static int constant_number(const Emitter *e, uint32_t v, uint32_t *raw);

static int produces_slot(const Emitter *e, uint32_t v)
{
    uint32_t raw;
    if ((INS(v).op == P8I_UNARY || INS(v).op == P8I_BINARY) && constant_number(e, v, &raw)) return 0;
    switch (INS(v).op) {
    case P8I_LOAD: return e->env_table || !env_load(e, e->function, v);
    case P8I_PARAM: case P8I_PHI: case P8I_UNARY: case P8I_BINARY: case P8I_NEWTABLE:
    case P8I_INDEX: case P8I_PICK: case P8I_CLOSURE: case P8I_FORNUM: case P8I_FORTEST:
    case P8I_FORMORE: case P8I_FORNEXT: return 1;
    default: return 0;
    }
}

static uint32_t tuple_of(const Emitter *e, const P8Ins *ins)
{
    return (ins->flags & P8I_OPEN) && ins->nargs ? ARG(ins, ins->nargs - 1) : 0;
}

/* Place each expanded tuple where its consumer wants it, and size the area. */
static void plan_tuples(Emitter *e)
{
    uint32_t *code = NULL, room = 0;
    e->extra = 0;
    FOR_BLOCKS(b) {
        uint32_t count = 0;
        for (uint32_t n = e->ir->block[b].first; n; n = INS(n).next) {
            code = grow(e, code, &room, count, sizeof *code);
            if (e->failed) break;
            code[count++] = n;
        }
        while (count-- && !e->failed) {
            const uint32_t n = code[count];
            const P8Ins *ins = &INS(n);
            const uint32_t from = tuple_of(e, ins);
            const uint32_t fixed = ins->nargs - (from ? 1 : 0);
            uint32_t need = 0;
            if (from) e->expanded[from] = 1;
            switch (ins->op) {
            case P8I_CALL:
                if (from) e->offset[from] = e->offset[n] + 1 + fixed;
                need = e->offset[n] + 1 + fixed;
                break;
            case P8I_RETURN:
                if (from) e->offset[from] = fixed;
                need = fixed;
                break;
            case P8I_SETLIST:
                if (from) e->offset[from] = 0;
                break;
            case P8I_PICK:
                if (INS(ins->a).op == P8I_CALL) need = e->offset[ins->a] + ins->b + 1;
                break;
            case P8I_BINARY:
                if (ins->sub == P8T_CONCAT) need = 2;
                break;
            default: break;
            }
            if (need > e->extra) e->extra = need;
        }
    }
    free(code);
}

typedef struct {
    uint32_t values;  /* values to colour */
    size_t words;
    uint64_t *edges;  /* values * words */
    uint32_t *number; /* by instruction: position among the values, or NONE */
} Graph;

#define SET(bits, i) ((bits)[(i) >> 6] |= (uint64_t)1 << ((i) & 63))
#define CLEAR(bits, i) ((bits)[(i) >> 6] &= ~((uint64_t)1 << ((i) & 63)))
#define HAS(bits, i) ((bits)[(i) >> 6] >> ((i) & 63) & 1)

static void use_value(const Graph *g, uint32_t v, uint64_t *live)
{
    if (g->number[v] != NONE) SET(live, g->number[v]);
}

static void uses(const Emitter *e, const Graph *g, const P8Ins *ins, uint64_t *live)
{
    const unsigned named = operands(ins->op);
    if (named & 1) use_value(g, ins->a, live);
    if (named & 2) use_value(g, ins->b, live);
    if (named & 4) use_value(g, ins->c, live);
    for (uint32_t i = 0; i < ins->nargs; ++i) use_value(g, ARG(ins, i), live);
}

static void interfere(Graph *g, uint32_t value, const uint64_t *live)
{
    for (size_t w = 0; w < g->words; ++w) {
        for (uint64_t bits = live[w]; bits; bits &= bits - 1) {
            const uint32_t other = (uint32_t)(w * 64) + (uint32_t)__builtin_ctzll(bits);
            if (other == value) continue;
            SET(g->edges + g->words * value, other);
            SET(g->edges + g->words * other, value);
        }
    }
}

static void successors(const P8Ins *last, uint32_t out[2])
{
    out[0] = out[1] = NONE;
    if (last->op == P8I_JUMP) {
        out[0] = last->a;
    } else if (last->op == P8I_BRANCH) {
        out[0] = last->b;
        out[1] = last->c;
    }
}

static uint32_t pred_index(const Emitter *e, uint32_t block, uint32_t pred)
{
    const P8Block *b = &e->ir->block[block];
    for (uint32_t k = 0; k < b->npreds; ++k)
        if (e->ir->extra[b->preds + k] == pred) return k;
    return 0;
}

/* Liveness to a fixed point, then the edges of the interference graph. */
static void build_graph(Emitter *e, Graph *g)
{
    const P8IrFunction *f = &e->ir->function[e->function];
    uint64_t *in = calloc(g->words * f->blocks, sizeof *in);
    uint64_t *live = malloc(g->words * sizeof *live);
    uint32_t *code = NULL, room = 0;
    if (!in || !live) e->failed = 1;
    for (int changed = 1, final = 0; !e->failed;) {
        if (!changed) final = 1; /* one more pass records the edges */
        changed = 0;
        for (uint32_t at = f->blocks; at--;) {
            const uint32_t b = f->first_block + at;
            const P8Block *block = &e->ir->block[b];
            if (!block->last) continue;
            uint32_t next[2];
            memset(live, 0, g->words * sizeof *live);
            successors(&INS(block->last), next);
            for (int i = 0; i < 2; ++i) {
                if (next[i] == NONE) continue;
                const P8Block *to = &e->ir->block[next[i]];
                for (size_t w = 0; w < g->words; ++w)
                    live[w] |= in[g->words * (next[i] - f->first_block) + w];
                for (uint32_t p = to->phis; p; p = INS(p).next)
                    if (g->number[p] != NONE) CLEAR(live, g->number[p]);
                const uint32_t k = pred_index(e, next[i], b);
                for (uint32_t p = to->phis; p; p = INS(p).next) use_value(g, ARG(&INS(p), k), live);
            }
            uint32_t count = 0;
            for (uint32_t n = block->first; n; n = INS(n).next) {
                code = grow(e, code, &room, count, sizeof *code);
                if (e->failed) break;
                code[count++] = n;
            }
            while (count-- && !e->failed) {
                const P8Ins *ins = &INS(code[count]);
                const uint32_t v = g->number[code[count]];
                /* parameters are in their slots from the entry on */
                if (v != NONE && ins->op != P8I_PARAM) {
                    if (final) interfere(g, v, live);
                    CLEAR(live, v);
                }
                uses(e, g, ins, live);
            }
            if (final)
                for (uint32_t p = block->phis; p; p = INS(p).next) {
                    if (g->number[p] == NONE) continue;
                    interfere(g, g->number[p], live);
                    for (uint32_t q = INS(p).next; q; q = INS(q).next) {
                        if (g->number[q] == NONE) continue;
                        SET(g->edges + g->words * g->number[p], g->number[q]);
                        SET(g->edges + g->words * g->number[q], g->number[p]);
                    }
                }
            for (uint32_t p = block->phis; p; p = INS(p).next)
                if (g->number[p] != NONE) CLEAR(live, g->number[p]);
            if (memcmp(live, in + g->words * at, g->words * sizeof *live)) {
                memcpy(in + g->words * at, live, g->words * sizeof *live);
                changed = 1;
            }
        }
        if (final) break;
    }
    free(code);
    free(live);
    free(in);
}

/* Greedy colouring in definition order; a phi and its operands try to share.
 * Fills slot[] and returns the number of the first slot after the values. */
static uint32_t colour(Emitter *e, Graph *g, const uint32_t *value)
{
    uint32_t *colour = malloc((g->values + 1) * sizeof *colour);
    uint32_t *hint = calloc(g->values + 1, sizeof *hint); /* position + 1 */
    uint8_t *taken = malloc(g->values + e->params + 1);
    uint32_t highest = e->params;
    if (!colour || !hint || !taken) {
        e->failed = 1;
        free(colour);
        free(hint);
        free(taken);
        return 0;
    }
    for (uint32_t v = 0; v < g->values; ++v) {
        colour[v] = INS(value[v]).op == P8I_PARAM ? INS(value[v]).a : NONE;
        const P8Ins *ins = &INS(value[v]);
        if (ins->op != P8I_PHI) continue;
        for (uint32_t i = 0; i < ins->nargs; ++i) {
            const uint32_t from = g->number[ARG(ins, i)];
            if (from == NONE || from == v) continue;
            if (!hint[from]) hint[from] = v + 1;
            if (!hint[v]) hint[v] = from + 1;
        }
    }
    for (uint32_t v = 0; v < g->values; ++v) {
        if (colour[v] != NONE) continue;
        memset(taken, 0, g->values + e->params + 1);
        const uint64_t *row = g->edges + g->words * v;
        for (size_t w = 0; w < g->words; ++w) {
            for (uint64_t bits = row[w]; bits; bits &= bits - 1) {
                const uint32_t other = (uint32_t)(w * 64) + (uint32_t)__builtin_ctzll(bits);
                if (colour[other] != NONE) taken[colour[other]] = 1;
            }
        }
        uint32_t c = hint[v] ? colour[hint[v] - 1] : NONE;
        if (c == NONE || taken[c])
            for (c = 0; taken[c];) ++c;
        colour[v] = c;
        if (c + 1 > highest) highest = c + 1;
    }
    /* the cells sit between the parameters and the other values */
    for (uint32_t v = 0; v < g->values; ++v)
        e->slot[value[v]] = colour[v] < e->params ? colour[v] : colour[v] + e->cells;
    free(colour);
    free(hint);
    free(taken);
    return highest + e->cells;
}

static void assign_slots(Emitter *e)
{
    Graph g = { 0 };
    uint32_t *value = NULL, room = 0;
    e->params = e->ir->function[e->function].params;
    e->cells = 0;
    FOR_BLOCKS(b) {
        const P8Block *block = &e->ir->block[b];
        for (int phis = 1; phis >= 0; --phis) {
            for (uint32_t n = phis ? block->phis : block->first; n; n = INS(n).next) {
                if (INS(n).op == P8I_CELL) {
                    e->slot[n] = e->params + e->cells++;
                    continue;
                }
                if (!produces_slot(e, n) || e->placed[n]) continue;
                if (e->scalar[n]) {
                    e->slot[n] = NONE;
                    continue;
                }
                value = grow(e, value, &room, g.values, sizeof *value);
                if (e->failed) break;
                value[g.values++] = n;
            }
        }
    }
    g.words = (g.values + 63) / 64 + 1;
    g.number = malloc(e->ir->instructions * sizeof *g.number);
    g.edges = calloc(g.words * (g.values + 1), sizeof *g.edges);
    if (!g.number || !g.edges) e->failed = 1;
    e->area = e->params + e->cells;
    if (!e->failed) {
        memset(g.number, 0xff, e->ir->instructions * sizeof *g.number);
        for (uint32_t v = 0; v < g.values; ++v) g.number[value[v]] = v;
        build_graph(e, &g);
        if (!e->failed) e->area = colour(e, &g, value);
    }
    e->frame = e->area + e->extra;
    FOR_BLOCKS(b) {
        for (uint32_t n = e->ir->block[b].first; n; n = INS(n).next)
            if (e->placed[n]) e->slot[n] = e->area + e->offset[e->placed[n]] + e->place[n];
    }
    free(g.edges);
    free(g.number);
    free(value);
}

/* ---- C of the instructions ---- */

static uint32_t node_string(Emitter *e, uint32_t node)
{
    return string_id(e, e->tree->pool + NODE(node).value, NODE(node).size);
}

/* ---- record shapes ---- */

/* The NEWTABLE a stored-into object comes from, as far as it is plain. */
static uint32_t made_table(const Emitter *e, uint32_t v)
{
    if (INS(v).op == P8I_LOAD && INS(INS(v).a).op == P8I_CELL) v = INS(INS(v).a).a;
    return INS(v).op == P8I_NEWTABLE ? v : 0;
}

static void add_shape(Emitter *e, uint32_t table)
{
    if (e->shape_of[table]) return;
    e->shape = grow(e, e->shape, &e->shape_room, e->shapes, sizeof *e->shape);
    if (e->failed) return;
    e->shape[e->shapes] = (Shape){ .table = table };
    e->shape_of[table] = ++e->shapes;
}

static void add_key(Emitter *e, uint32_t table, uint32_t key)
{
    add_shape(e, table);
    if (e->failed) return;
    Shape *const shape = &e->shape[e->shape_of[table] - 1];
    for (uint32_t k = 0; k < shape->keys; ++k)
        if (shape->key[k] == key) return;
    if (shape->keys < SHAPE_KEYS) shape->key[shape->keys++] = key;
}

/* Names that share a shape get different slots, the most widely shared ones
 * first so that small records stay dense. */
static void place_keys(Emitter *e)
{
    e->key_slots = e->strings;
    e->key_slot = malloc((size_t)e->strings + 1);
    uint32_t *uses = calloc((size_t)e->strings + 1, sizeof *uses);
    if (!e->key_slot || !uses) {
        e->failed = 1;
        free(uses);
        return;
    }
    memset(e->key_slot, UINT8_MAX, (size_t)e->strings + 1);
    for (uint32_t s = 0; s < e->shapes; ++s)
        for (uint32_t k = 0; k < e->shape[s].keys; ++k) uses[e->shape[s].key[k]]++;
    for (;;) {
        uint32_t best = NONE;
        for (uint32_t i = 0; i < e->strings; ++i)
            if (uses[i] && (best == NONE || uses[i] > uses[best])) best = i;
        if (best == NONE) break;
        uses[best] = 0;
        uint64_t taken = 0;
        for (uint32_t s = 0; s < e->shapes; ++s) {
            const Shape *const shape = &e->shape[s];
            int here = 0;
            for (uint32_t k = 0; k < shape->keys; ++k) here |= shape->key[k] == best;
            if (!here) continue;
            for (uint32_t k = 0; k < shape->keys; ++k)
                if (e->key_slot[shape->key[k]] < SHAPE_SLOTS)
                    taken |= UINT64_C(1) << e->key_slot[shape->key[k]];
        }
        uint8_t slot = 0;
        while (slot < SHAPE_SLOTS && taken >> slot & 1) ++slot;
        if (slot < SHAPE_SLOTS) e->key_slot[best] = slot; /* else it stays in the hash part */
    }
    free(uses);
}

/* ---- ROM methods ---- */

static int same_text(const Emitter *e, uint32_t a, uint32_t b)
{
    return NODE(a).size == NODE(b).size &&
           !memcmp(e->tree->pool + NODE(a).value, e->tree->pool + NODE(b).value, NODE(a).size);
}

/* The instructions of the whole program that store into the field named by "node". */
static unsigned field_writes(Emitter *e, uint32_t node)
{
    unsigned writes = 0;
    const uint32_t function = e->function;
    for (uint32_t f = 0; f < e->ir->functions; ++f) {
        e->function = f;
        FOR_BLOCKS(b) {
            for (uint32_t n = e->ir->block[b].first; n; n = INS(n).next) {
                const P8Ins *ins = &INS(n);
                if (ins->op == P8I_STORE && INS(ins->b).op == P8I_STRING && !global_access(e, ins))
                    writes += same_text(e, INS(ins->b).a, node);
            }
        }
    }
    e->function = function;
    return writes;
}

/* Whether the STORE "n" defines a method on the table of the cell "cell". */
static int method_store(Emitter *e, uint32_t n, uint32_t cell)
{
    const P8Ins *ins = &INS(n);
    if (ins->op != P8I_STORE || INS(ins->b).op != P8I_STRING || INS(ins->c).op != P8I_CLOSURE ||
        INS(ins->a).op != P8I_LOAD || INS(ins->a).a != cell)
        return 0;
    const P8Ins *closure = &INS(ins->c);
    const uint32_t child = closure->a;
    const P8Function *f = &e->scopes->function[child];
    uint32_t self = NONE;
    for (uint32_t i = 0; i < closure->nargs; ++i) {
        if (env_upvalue(e, child, i)) continue;
        if (self != NONE || ARG(closure, i) != cell) return 0;
        self = i;
    }
    if (self == NONE || e->used[ins->c] != 1) return 0;
    if (e->scopes->symbol[e->scopes->upvalue[f->first_upvalue + self].symbol].flags & P8V_ASSIGNED) return 0;
    /* a nested function would capture the upvalue the method does not have */
    for (uint32_t g = 0; g < e->ir->functions; ++g) {
        const P8Function *inner = &e->scopes->function[g];
        if (!g || inner->parent != child) continue;
        for (uint32_t u = 0; u < inner->upvalues; ++u) {
            const P8Upvalue *up = &e->scopes->upvalue[inner->first_upvalue + u];
            if (!up->from_local && up->from == self) return 0;
        }
    }
    return field_writes(e, INS(ins->b).a) == 1;
}

/* The methods given to the table of one CELL, within its block: no call may see
 * the table between its creation and the last of them. */
static void find_method_set(Emitter *e, uint32_t cell)
{
    uint32_t store[32], count = 0;
    for (uint32_t n = INS(cell).next; n && count < 32 && e->methods + count < METHODS; n = INS(n).next) {
        const int op = INS(n).op;
        if (op == P8I_CALL || (count && op == P8I_INDEX)) break;
        if (method_store(e, n, cell)) store[count++] = n;
    }
    /* one method would cost as much as it saves */
    if (count < 2 || e->method_sets == METHOD_SETS) return;
    e->method_set[e->method_sets++] = (MethodSet){ INS(cell).a, e->methods, count };
    for (uint32_t m = 0; m < count; ++m) {
        const uint32_t closure = INS(store[m]).c;
        e->method[e->methods++] = (Method){ INS(closure).a, INS(INS(store[m]).b).a };
        e->method_body[INS(closure).a] = 1;
        e->by_method[closure] = e->by_method[store[m]] = 1;
        if (!m) e->set_at[closure] = (uint8_t)e->method_sets;
    }
}

static void find_methods(Emitter *e)
{
    if (e->env_table) return;
    /* operand uses of the closures: a method is only ever stored */
    for (uint32_t n = 1; n < e->ir->instructions; ++n) {
        const P8Ins *ins = &INS(n);
        const unsigned named = operands(ins->op);
        if ((named & 1) && e->used[ins->a] < 2) e->used[ins->a]++;
        if ((named & 2) && e->used[ins->b] < 2) e->used[ins->b]++;
        if ((named & 4) && e->used[ins->c] < 2) e->used[ins->c]++;
        for (uint32_t i = 0; i < ins->nargs; ++i)
            if (e->used[ARG(ins, i)] < 2) e->used[ARG(ins, i)]++;
    }
    for (uint32_t f = 0; f < e->ir->functions; ++f) {
        e->function = f;
        FOR_BLOCKS(b) {
            for (uint32_t n = e->ir->block[b].first; n; n = INS(n).next)
                if (INS(n).op == P8I_CELL && INS(INS(n).a).op == P8I_NEWTABLE) find_method_set(e, n);
        }
    }
    e->function = 0;
    memset(e->used, 0, e->ir->instructions);
}

static void emit_methods(Emitter *e)
{
    E("const P8Method p8_methods[] = {");
    for (uint32_t m = 0; m < e->methods; ++m)
        E(" { f%u, &S%u },", e->method[m].function, node_string(e, e->method[m].node));
    E("%s };\nconst P8MethodSet p8_method_sets[] = {", e->methods ? "" : " { 0, 0 }");
    for (uint32_t s = 0; s < e->method_sets; ++s)
        E(" { %u, %u },", e->method_set[s].first, e->method_set[s].count);
    E("%s };\n\n", e->method_sets ? "" : " { 0, 0 }");
}

/* Tables given at least two constant keys become records. */
static void find_shapes(Emitter *e)
{
    if (e->env_table) return;
    /* a table with methods needs a record: first, within the limit */
    for (uint32_t s = 0; s < e->method_sets; ++s) add_shape(e, e->method_set[s].table);
    for (uint32_t n = 1; n < e->ir->instructions; ++n) {
        const P8Ins *ins = &INS(n);
        if (ins->op != P8I_STORE || INS(ins->b).op != P8I_STRING || e->by_method[n]) continue;
        const uint32_t table = made_table(e, ins->a);
        if (table) add_key(e, table, node_string(e, INS(ins->b).a));
    }
    uint32_t kept = 0;
    for (uint32_t s = 0; s < e->shapes; ++s) {
        const uint32_t table = e->shape[s].table;
        /* one key costs about the same in a node */
        int has_methods = 0;
        for (uint32_t m = 0; m < e->method_sets; ++m) has_methods |= e->method_set[m].table == table;
        if ((e->shape[s].keys < 2 && !has_methods) || kept == SHAPES) {
            e->shape_of[table] = 0;
            continue;
        }
        e->shape[kept] = e->shape[s];
        e->shape_of[table] = ++kept;
    }
    e->shapes = kept;
    if (!e->failed) place_keys(e);
}

/* 255: a name no record holds */
static unsigned key_slot(const Emitter *e, uint32_t string)
{
    return string < e->key_slots && e->key_slot[string] < SHAPE_SLOTS ? e->key_slot[string] : 255;
}

static unsigned shape_width(const Emitter *e, const Shape *shape)
{
    unsigned width = 0;
    for (uint32_t k = 0; k < shape->keys; ++k) {
        const unsigned slot = key_slot(e, shape->key[k]);
        if (slot < SHAPE_SLOTS && slot >= width) width = slot + 1;
    }
    return width;
}

static void emit_shapes(Emitter *e)
{
    for (uint32_t s = 0; s < e->shapes; ++s) {
        const Shape *const shape = &e->shape[s];
        const unsigned width = shape_width(e, shape);
        E("static const Str *const H%u[] = {", s);
        for (unsigned slot = 0; slot < width; ++slot) {
            uint32_t k = 0;
            while (k < shape->keys && key_slot(e, shape->key[k]) != slot) ++k;
            if (k < shape->keys) E(" &S%u,", shape->key[k]);
            else E(" 0,");
        }
        E("%s };\n", width ? "" : " 0");
    }
    E("const P8Shape p8_shapes[] = {");
    for (uint32_t s = 0; s < e->shapes; ++s) E(" { H%u, %u },", s, shape_width(e, &e->shape[s]));
    E("%s };\n", e->shapes ? "" : " { 0, 0 }");
}

/* The C lvalue holding a value. */
static void cell(Emitter *e, uint32_t c);

/* The value of arithmetic on number literals, in fixed point. */
static int constant_number(const Emitter *e, uint32_t v, uint32_t *raw)
{
    const P8Ins *ins = &INS(v);
    uint32_t a, b;
    if (ins->op == P8I_NUMBER) {
        *raw = ins->a;
        return 1;
    }
    if (ins->op == P8I_UNARY && ins->sub == P8T_SUB && constant_number(e, ins->a, &a)) {
        *raw = 0u - a;
        return 1;
    }
    if (ins->op != P8I_BINARY || (ins->sub != P8T_ADD && ins->sub != P8T_SUB && ins->sub != P8T_MUL) ||
        !constant_number(e, ins->a, &a) || !constant_number(e, ins->b, &b))
        return 0;
    *raw = ins->sub == P8T_ADD ? a + b : ins->sub == P8T_SUB ? a - b
         : (uint32_t)(((int64_t)(int32_t)a * (int32_t)b) >> 16);
    return 1;
}

/* ---- numbers ---- */

static const char *const math_natives[] = {
    "abs", "flr", "ceil", "sgn", "max", "min", "mid", "sin", "cos", "atan2", "sqrt",
    "band", "bor", "bxor", "bnot",
};

/* The first result of a built-in that only ever returns one number. */
static int math_result(const Emitter *e, const P8Ins *pick)
{
    if (pick->b || INS(pick->a).op != P8I_CALL) return 0;
    const P8Ins *callee = &INS(INS(pick->a).a);
    if (callee->op != P8I_INDEX || INS(callee->b).op != P8I_STRING ||
        !env_load(e, e->ir->block[callee->block].function, callee->a))
        return 0;
    const uint32_t node = INS(callee->b).a;
    const Global *g = global_named(e, e->tree->pool + NODE(node).value, NODE(node).size);
    if (!g || g->native < 0 || g->set) return 0;
    for (size_t i = 0; i < sizeof math_natives / sizeof *math_natives; ++i)
        if (strlen(math_natives[i]) == g->size && !memcmp(math_natives[i], g->name, g->size)) return 1;
    return 0;
}

static int arithmetic(int token)
{
    switch (token) {
    case P8T_ADD: case P8T_SUB: case P8T_MUL: case P8T_DIV: case P8T_MOD: case P8T_IDIV:
    case P8T_POW: case P8T_BAND: case P8T_BOR: case P8T_XOR: case P8T_SHL: case P8T_SHR:
    case P8T_LSHR: case P8T_ROTL: case P8T_ROTR: return 1;
    default: return 0;
    }
}

/* Values that can only be numbers. Without metatables, which a cartridge that
 * never names setmetatable cannot have, an operator yields a number or stops
 * the program. A join is one when all it brings are: start from "yes" and
 * withdraw until nothing changes, so that loops keep theirs. */
static void find_numbers(Emitter *e)
{
    if (e->env_table) return;
    const int plain = !global_named(e, "setmetatable", 12);
    for (uint32_t n = 1; n < e->ir->instructions; ++n) {
        const P8Ins *ins = &INS(n);
        switch (ins->op) {
        case P8I_NUMBER: case P8I_FORNUM: case P8I_FORNEXT: case P8I_PHI: e->num[n] = 1; break;
        case P8I_UNARY: e->num[n] = plain && ins->sub != P8T_NOT; break;
        case P8I_BINARY: e->num[n] = plain && arithmetic(ins->sub); break;
        case P8I_PICK: e->num[n] = math_result(e, ins); break;
        default: break;
        }
    }
    for (int changed = 1; changed;) {
        changed = 0;
        for (uint32_t n = 1; n < e->ir->instructions; ++n) {
            const P8Ins *ins = &INS(n);
            if (ins->op != P8I_PHI || !e->num[n]) continue;
            for (uint32_t i = 0; i < ins->nargs; ++i)
                if (!e->num[ARG(ins, i)]) {
                    e->num[n] = 0;
                    changed = 1;
                    break;
                }
        }
    }
}

/* The C function of an operator on two raw numbers, if fix32.h has one. */
static const char *raw_operator(int token)
{
    switch (token) {
    case P8T_ADD: return "fix32_add";
    case P8T_SUB: return "fix32_sub";
    case P8T_MUL: return "fix32_mul";
    case P8T_DIV: return "fix32_div";
    case P8T_MOD: return "fix32_mod";
    case P8T_IDIV: return "fix32_idiv";
    case P8T_BAND: return "fix32_band";
    case P8T_BOR: return "fix32_bor";
    case P8T_XOR: return "fix32_bxor";
    default: return NULL;
    }
}

static void val(Emitter *e, uint32_t v);

/* The raw number of a value known to hold one. */
static void raw_number(Emitter *e, uint32_t v)
{
    uint32_t raw;
    if (constant_number(e, v, &raw)) E("(fix32_t)%dL", (int32_t)raw);
    else if (e->scalar[v]) E("n%u", v);
    else {
        val(e, v);
        E(".u.n");
    }
}

static void val(Emitter *e, uint32_t v)
{
    const P8Ins *ins = &INS(v);
    uint32_t raw;
    if (e->scalar[v]) {
        E("V_NUM(n%u)", v);
        return;
    }
    if ((ins->op == P8I_UNARY || ins->op == P8I_BINARY) && constant_number(e, v, &raw)) {
        E("K%u", constant_id(e, 0, raw));
        return;
    }
    switch (ins->op) {
    case P8I_NIL: E("p8_k_nil"); break;
    case P8I_TRUE: E("p8_k_true"); break;
    case P8I_FALSE: E("p8_k_false"); break;
    case P8I_NUMBER: E("K%u", constant_id(e, 0, ins->a)); break;
    case P8I_STRING: E("K%u", constant_id(e, 1, node_string(e, ins->a))); break;
    case P8I_LOAD:
        if (e->in_place[v]) {
            cell(e, ins->a);
            break;
        }
        /* fall through */
    default: E("R[%u]", e->slot[v]); break;
    }
}

static void ref(Emitter *e, uint32_t v)
{
    E("&");
    val(e, v);
}

static void set(Emitter *e, uint32_t to, uint32_t from)
{
    const int op = INS(from).op;
    /* already there: a value computed in the call area */
    uint32_t raw;
    if (e->slot[from] == to && !e->in_place[from] && !constant_number(e, from, &raw) && op != P8I_NIL && op != P8I_TRUE &&
        op != P8I_FALSE && op != P8I_NUMBER && op != P8I_STRING)
        return;
    E("    R[%u] = ", to);
    val(e, from);
    E(";\n");
}

static uint32_t upvalue_index(const Emitter *e, uint32_t function, uint32_t index)
{
    if (e->env_table) return index;
    uint32_t kept = 0;
    for (uint32_t i = 0; i < index; ++i) kept += !env_upvalue(e, function, i);
    return kept;
}

static uint32_t upvalue_count(const Emitter *e, uint32_t function)
{
    return upvalue_index(e, function, e->scopes->function[function].upvalues);
}

/* The C lvalue of the variable in a cell. */
static void cell(Emitter *e, uint32_t c)
{
    if (INS(c).op == P8I_UPCELL) E("*cl->up[%u]->v", upvalue_index(e, e->function, INS(c).a));
    else E("R[%u]", e->slot[c]);
}

static void suspend(Emitter *e, uint32_t point)
{
    E("{ resume[slot].pc = %u; resume[slot].top = top; return -1; }", point);
}

/* Lua's floating-byte rounding of a constructor size. */
static unsigned size_hint(unsigned count)
{
    unsigned shift = 0;
    while (count >= 16) {
        count = (count + 1) >> 1;
        ++shift;
    }
    return count << shift;
}

static void emit_newtable(Emitter *e, uint32_t n)
{
    unsigned positional = 0, keyed = 0;
    const uint32_t origin = INS(n).origin;
    for (uint32_t f = NODE(origin).a; f; f = NODE(f).next) {
        const int kind = NODE(NODE(f).b).kind;
        if (NODE(f).a) ++keyed;
        else if (NODE(f).next || (kind != P8N_CALL && kind != P8N_METHOD && kind != P8N_VARARG))
            ++positional;
    }
    const unsigned hash = size_hint(keyed);
    if (!e->shape_of[n]) {
        E("    p8_newtab_p(&R[%u], %u, %u);\n", e->slot[n], size_hint(positional), hash);
        return;
    }
    const uint32_t shape = e->shape_of[n] - 1;
    const unsigned width = shape_width(e, &e->shape[shape]);
    E("    p8_newrec_p(&R[%u], %u, %u, %u);\n", e->slot[n], shape, size_hint(positional),
      hash > width ? hash - width : 0);
}

static void emit_global(Emitter *e, uint32_t n)
{
    const P8Ins *ins = &INS(n);
    const uint32_t node = INS(ins->b).a;
    const Global *g = global_named(e, e->tree->pool + NODE(node).value, NODE(node).size);
    const unsigned id = (unsigned)(g - e->global);
    if (ins->op == P8I_STORE) {
        if (g->rom) return; /* the declaration holds the value */
        E("    G%u = ", id);
        val(e, ins->c);
        E(";\n");
    } else if (has_global_slot(g)) {
        E("    R[%u] = G%u;\n", e->slot[n], id);
    } else if (g->native >= 0) {
        E("    R[%u].u.f = %s; R[%u].t = P8_CFN;\n", e->slot[n], native_fns[g->native], e->slot[n]);
    } else {
        E("    R[%u] = (Val)V_NUM((fix32_t)0x%xu);\n", e->slot[n], const_globals[g->constant].raw);
    }
}

/* A table access: it may run a metamethod, which may suspend. */
static void emit_access(Emitter *e, uint32_t n)
{
    const P8Ins *ins = &INS(n);
    const int write = ins->op == P8I_STORE;
    const int literal = INS(ins->b).op == P8I_STRING;
    const uint32_t key = literal ? node_string(e, INS(ins->b).a) : 0;
    if (write && !e->resumable) {
        E(literal ? "    p8_setf_p(" : "    p8_set_p(");
        ref(e, ins->a);
        E(", ");
        if (literal) E("&S%u", key);
        else ref(e, ins->b);
        E(", ");
        ref(e, ins->c);
        if (literal) E(", %u);\n", key_slot(e, key));
        else E(");\n");
        return;
    }
    const uint32_t point = e->point_of[n];
    E("    { const char *err_;\n      ");
    if (e->resumable) {
        if (write) E("if (0) { m%u: err_ = p8_meta_resume_p(0, 3); } else ", point);
        else E("if (0) { m%u: err_ = p8_meta_resume_p(&R[%u], 2); } else ", point, e->slot[n]);
    }
    if (write) {
        E("err_ = %s(", literal ? "p8_trysetf_p" : "p8_tryset_p");
    } else {
        E("err_ = %s(&R[%u], ", literal ? "p8_gets_o" : "p8_get_p", e->slot[n]);
    }
    ref(e, ins->a);
    E(", ");
    if (literal) E("&S%u", key);
    else ref(e, ins->b);
    if (write) {
        E(", ");
        ref(e, ins->c);
    }
    if (literal) E(", %u);\n", key_slot(e, key));
    else E(");\n");
    E("      if (err_) { ");
    if (e->resumable) {
        E("if (err_ == p8_suspended) ");
        suspend(e, point);
        E(" ");
    }
    E("return p8_fail_access(err_); } }\n");
}

/* Arguments of an expanded tuple may reach beyond the frame. */
static void cover(Emitter *e, uint32_t end)
{
    E("    if (R + %u + top > p8_top) p8_top = R + %u + top;\n", end, end);
}

/* A call of a built-in the cartridge never redefines, on arguments of the
 * expected kind: the C operation in line, the plain call for anything else. */
static const struct { const char *name, *function; uint32_t args; } inline_natives[] = {
    { "count", NULL, 1 }, /* a table: its length */
    { "abs", "fix32_abs", 1 }, { "flr", "fix32_flr", 1 },
    { "max", "fix32_max", 2 }, { "min", "fix32_min", 2 },
};
enum { INLINE_NATIVES = sizeof inline_natives / sizeof *inline_natives };

static int inline_native(Emitter *e, const P8Ins *ins)
{
    const P8Ins *callee = &INS(ins->a);
    if (tuple_of(e, ins) || callee->op != P8I_INDEX || !global_access(e, callee)) return -1;
    const uint32_t node = INS(callee->b).a;
    const Global *g = global_named(e, e->tree->pool + NODE(node).value, NODE(node).size);
    if (g->native < 0 || g->set) return -1;
    for (int i = 0; i < INLINE_NATIVES; ++i)
        if (ins->nargs == inline_natives[i].args && strlen(inline_natives[i].name) == g->size &&
            !memcmp(inline_natives[i].name, g->name, g->size))
            return i;
    return -1;
}

/* The built-in a call always reaches, when it cannot suspend: it is then called
 * by name, without storing the function nor dispatching on it. */
static const char *direct_native(const Emitter *e, const P8Ins *ins)
{
    const P8Ins *callee = &INS(ins->a);
    if (callee->op != P8I_INDEX || INS(callee->b).op != P8I_STRING ||
        !env_load(e, e->ir->block[callee->block].function, callee->a))
        return NULL;
    const uint32_t node = INS(callee->b).a;
    const Global *g = global_named(e, e->tree->pool + NODE(node).value, NODE(node).size);
    if (!g || g->native < 0 || g->set) return NULL;
    static const char *const suspends[] = { "n_flip", "n_coresume", "n_yield", "n_error" };
    for (size_t i = 0; i < sizeof suspends / sizeof *suspends; ++i)
        if (!strcmp(native_fns[g->native], suspends[i])) return NULL;
    return native_fns[g->native];
}

/* ---------------------------------------------------------- globals in ROM */

/* Whether control goes from the entry of the main chunk to `to` (NONE: to a
 * return) without crossing the block `without`; marks the blocks on the way. */
static int main_reaches(const Emitter *e, uint32_t from, uint32_t without, uint32_t to, uint8_t *seen,
                        uint32_t *stack)
{
    uint32_t n = 0;
    stack[n++] = from;
    memset(seen, 0, e->ir->blocks);
    seen[from] = 1;
    while (n) {
        const uint32_t b = stack[--n];
        if (b == to) return 1;
        if (to == NONE && INS(e->ir->block[b].last).op == P8I_RETURN) return 1;
        uint32_t next[2];
        successors(&INS(e->ir->block[b].last), next);
        for (int k = 0; k < 2; ++k)
            if (next[k] != NONE && next[k] != without && !seen[next[k]]) {
                seen[next[k]] = 1;
                stack[n++] = next[k];
            }
    }
    return 0;
}

/* Whether an instruction the main chunk runs before a definition could read the
 * global: a call of anything but a built-in that calls nothing back, or a read
 * of the name itself. Without a call there is no metatable, so no metamethod. */
static int may_observe(const Emitter *e, uint32_t n, const Global *g)
{
    const P8Ins *ins = &INS(n);
    if (ins->op == P8I_CALL) {
        const char *direct = direct_native(e, ins);
        return !direct || !strcmp(direct, "n_setmetatable") || !strcmp(direct, "n_run");
    }
    if (ins->op != P8I_INDEX || !global_access(e, ins)) return 0;
    const uint32_t node = INS(ins->b).a;
    return global_named(e, e->tree->pool + NODE(node).value, NODE(node).size) == g;
}

/* A global written by a single store of the whole cartridge, of a function
 * without upvalues or of a literal, which the main chunk runs exactly once and
 * before anything can read it, never holds another value: it needs no RAM. */
static void find_rom_globals(Emitter *e)
{
    if (e->env_table || !e->globals) return;
    uint32_t *const store = calloc(e->globals, sizeof *store), *const stores = calloc(e->globals, sizeof *stores);
    uint32_t *const stack = malloc(e->ir->blocks * sizeof *stack);
    uint8_t *const seen = malloc(e->ir->blocks), *const before = malloc(e->ir->blocks);
    if (!store || !stores || !stack || !seen || !before) { e->failed = 1; goto done; }
    for (uint32_t f = 0; f < e->ir->functions; ++f) {
        e->function = f;
        FOR_BLOCKS(b) {
            for (uint32_t n = e->ir->block[b].first; n; n = INS(n).next) {
                const P8Ins *ins = &INS(n);
                if (ins->op != P8I_STORE || !global_access(e, ins)) continue;
                const uint32_t node = INS(ins->b).a;
                const uint32_t i = (uint32_t)(global_named(e, e->tree->pool + NODE(node).value, NODE(node).size) - e->global);
                ++stores[i];
                if (!f) store[i] = n;
            }
        }
    }
    e->function = 0;
    const uint32_t entry = e->ir->function[0].first_block;
    for (uint32_t i = 0; i < e->globals; ++i) {
        Global *const g = &e->global[i];
        const uint32_t n = store[i];
        if (stores[i] != 1 || !n || g->native >= 0 || g->constant >= 0) continue;
        const P8Ins *const value = &INS(INS(n).c);
        if (!((value->op == P8I_CLOSURE && !upvalue_count(e, value->a)) || value->op == P8I_NUMBER ||
              value->op == P8I_STRING || value->op == P8I_TRUE || value->op == P8I_FALSE)) continue;
        const uint32_t at = INS(n).block;
        /* on every way out, and not in a loop */
        if (at != entry && main_reaches(e, entry, at, NONE, seen, stack)) continue;
        uint32_t next[2];
        successors(&INS(e->ir->block[at].last), next);
        int again = 0;
        for (int k = 0; k < 2; ++k)
            if (next[k] != NONE) again |= next[k] == at || main_reaches(e, next[k], NONE, at, seen, stack);
        if (again) continue;
        memset(before, 0, e->ir->blocks);
        if (at != entry) main_reaches(e, entry, at, NONE, before, stack);
        int observed = 0;
        FOR_BLOCKS(b) {
            if (!before[b] && b != at) continue;
            for (uint32_t m = e->ir->block[b].first; m && m != n; m = INS(m).next) observed |= may_observe(e, m, g);
        }
        if (!observed) {
            g->rom = n;
            /* the strings are declared before the globals that name them */
            if (value->op == P8I_STRING) node_string(e, value->a);
        }
    }
done:
    e->function = 0;
    free(store);
    free(stores);
    free(stack);
    free(seen);
    free(before);
}

/* Opens the "if" of the inline form; the plain call goes in its "else". */
static void emit_inline_native(Emitter *e, int native, uint32_t at)
{
    const char *function = inline_natives[native].function;
    if (!function) {
        E("    if (R[%u].t == P8_TAB) { p8_len_p(&R[%u], &R[%u]);", at + 1, at, at + 1);
    } else if (inline_natives[native].args == 1) {
        E("    if (R[%u].t == P8_NUM) { R[%u].u.n = %s(R[%u].u.n); R[%u].t = P8_NUM;",
          at + 1, at, function, at + 1, at);
    } else {
        E("    if (R[%u].t == P8_NUM && R[%u].t == P8_NUM) { R[%u].u.n = %s(R[%u].u.n, R[%u].u.n); R[%u].t = P8_NUM;",
          at + 1, at + 2, at, function, at + 1, at + 2, at);
    }
    E(" top = 1; }\n    else\n");
}

static void emit_call(Emitter *e, uint32_t n)
{
    const P8Ins *ins = &INS(n);
    const uint32_t from = tuple_of(e, ins);
    const uint32_t fixed = ins->nargs - (from ? 1 : 0);
    const uint32_t at = e->area + e->offset[n];
    const char *direct = e->env_table ? NULL : direct_native(e, ins);
    if (!direct) set(e, at, ins->a);
    for (uint32_t i = 0; i < fixed; ++i) set(e, at + 1 + i, ARG(ins, i));
    if (from) {
        if (fixed) E("    top += %u;\n", fixed);
        cover(e, at + 1);
    }
    const int native = inline_native(e, ins);
    if (native >= 0) emit_inline_native(e, native, at);
    E("    {\n");
    /* a resumption enters the plain call, past the test of the inline form */
    if (e->resumable) E("r%u:;\n", e->point_of[n]);
    if (direct) E("      const int n_ = p8_results(&R[%u], %s(&R[%u], ", at, direct, at + 1);
    else E("      const int n_ = p8_call(&R[%u], ", at);
    if (from) E("top");
    else E("%u", fixed);
    if (direct) E(", 0));");
    else E(");");
    if (e->resumable && !direct) {
        E(" if (n_ < 0) ");
        suspend(e, e->point_of[n]);
    }
    E("\n      top = n_; }\n");
    if (from) E("    p8_top = R + %u;\n", e->frame);
}

static void emit_setlist(Emitter *e, uint32_t n)
{
    const P8Ins *ins = &INS(n);
    const uint32_t from = tuple_of(e, ins);
    const uint32_t fixed = ins->nargs - (from ? 1 : 0);
    if (from) cover(e, e->area);
    for (uint32_t i = 0; i < fixed; ++i) {
        E("    p8_tab_seti(");
        val(e, ins->a);
        E(".u.t, %u, ", ins->b + i);
        val(e, ARG(ins, i));
        E(");\n");
    }
    if (from) {
        E("    for (int i_ = 0; i_ < top; i_++) p8_tab_seti(");
        val(e, ins->a);
        E(".u.t, %u + i_, R[%u + i_]);\n    p8_top = R + %u;\n", ins->b + fixed, e->area, e->frame);
    }
}

/* The Val a helper writes the result of "n" into: its slot, or a temporary that
 * end_result() moves to the C variable. */
static void begin_result(Emitter *e, uint32_t n, char *to, size_t size)
{
    if (e->scalar[n]) {
        E("    { Val t_;\n");
        snprintf(to, size, "t_");
    } else {
        snprintf(to, size, "R[%u]", e->slot[n]);
    }
}

static void end_result(Emitter *e, uint32_t n)
{
    if (e->scalar[n]) E("      n%u = t_.u.n; }\n", n);
}

/* A number computed in C. */
static void begin_number(Emitter *e, uint32_t n)
{
    if (e->scalar[n]) E("    n%u = ", n);
    else E("    R[%u] = (Val)V_NUM(", e->slot[n]);
}

static void end_number(Emitter *e, uint32_t n)
{
    E(e->scalar[n] ? ";\n" : ");\n");
}

static void emit_unary(Emitter *e, uint32_t n)
{
    const P8Ins *ins = &INS(n);
    const uint32_t d = e->slot[n];
    char to[24];
    if (e->num[n] && e->num[ins->a] && (ins->sub == P8T_SUB || ins->sub == P8T_BNOT)) {
        begin_number(e, n);
        E(ins->sub == P8T_SUB ? "fix32_neg(" : "fix32_bnot(");
        raw_number(e, ins->a);
        E(")");
        end_number(e, n);
        return;
    }
    switch (ins->sub) {
    case P8T_NOT:
        E("    R[%u] = (Val)V_BOOL(!P8_TRUTHY(", d);
        val(e, ins->a);
        E("));\n");
        return;
    case P8T_SUB:
        begin_result(e, n, to, sizeof to);
        E("    p8_unm_p(&%s, ", to);
        break;
    case P8T_LEN:
        begin_result(e, n, to, sizeof to);
        E("    p8_len_p(&%s, ", to);
        break;
    case P8T_BNOT:
        begin_result(e, n, to, sizeof to);
        E("    p8_arith_p(P8_OP_BXOR, &%s, ", to);
        ref(e, ins->a);
        E(", &K%u);\n", constant_id(e, 0, 0xffffffffu));
        end_result(e, n);
        return;
    default:
        e->uses_mem = 1;
        begin_result(e, n, to, sizeof to);
        E("    p8_peek_p(&%s, ", to);
        ref(e, ins->a);
        E(", %d);\n", ins->sub == P8T_PEEK ? 1 : ins->sub == P8T_MOD ? 2 : 4);
        end_result(e, n);
        return;
    }
    ref(e, ins->a);
    E(");\n");
    end_result(e, n);
}

/* A comparison, loop test or "not": yields a truth value and nothing else. */
static int is_condition(const P8Ins *ins)
{
    if (ins->op == P8I_FORTEST || ins->op == P8I_FORMORE) return 1;
    if (ins->op == P8I_UNARY) return ins->sub == P8T_NOT;
    return ins->op == P8I_BINARY &&
           (ins->sub == P8T_EQ || ins->sub == P8T_NE || ins->sub == P8T_LT ||
            ins->sub == P8T_LE || ins->sub == P8T_GT || ins->sub == P8T_GE);
}

static void keep_boxed(Emitter *e, uint32_t v, int *changed)
{
    if (!e->scalar[v]) return;
    e->scalar[v] = 0;
    *changed = 1;
}

/* The numbers held in C variables: those every use of which takes the raw
 * number. One that goes back to a Val costs more than its slot (measured). A
 * number needs no root, but a coroutine snapshot would miss a C variable. */
static void find_scalars(Emitter *e)
{
    if (e->resumable) return;
    for (uint32_t n = 1; n < e->ir->instructions; ++n) {
        const int op = INS(n).op;
        uint32_t raw;
        e->scalar[n] = e->num[n] && (op == P8I_PHI || op == P8I_UNARY || op == P8I_BINARY ||
                                     op == P8I_FORNUM || op == P8I_FORNEXT) &&
                       !(op != P8I_PHI && constant_number(e, n, &raw));
    }
    for (int changed = 1; changed;) {
        changed = 0;
        for (uint32_t n = 1; n < e->ir->instructions; ++n) {
            const P8Ins *ins = &INS(n);
            switch (ins->op) {
            case P8I_PHI:
                for (uint32_t i = 0; i < ins->nargs && !e->scalar[n]; ++i) keep_boxed(e, ARG(ins, i), &changed);
                break;
            case P8I_UNARY:
                if (!(e->num[n] && e->num[ins->a] && (ins->sub == P8T_SUB || ins->sub == P8T_BNOT)))
                    keep_boxed(e, ins->a, &changed);
                break;
            case P8I_BINARY:
                if (e->num[ins->a] && e->num[ins->b] && (is_condition(ins) || raw_operator(ins->sub))) break;
                keep_boxed(e, ins->a, &changed);
                keep_boxed(e, ins->b, &changed);
                break;
            case P8I_BRANCH: case P8I_CELL: keep_boxed(e, ins->a, &changed); break;
            case P8I_SAVE: keep_boxed(e, ins->b, &changed); break;
            case P8I_STORE: keep_boxed(e, ins->c, &changed); /* fall through */
            case P8I_INDEX:
                keep_boxed(e, ins->a, &changed);
                keep_boxed(e, ins->b, &changed);
                break;
            case P8I_CALL: case P8I_SETLIST: keep_boxed(e, ins->a, &changed); /* fall through */
            case P8I_RETURN:
                for (uint32_t i = 0; i < ins->nargs; ++i) keep_boxed(e, ARG(ins, i), &changed);
                break;
            default: break;
            }
        }
    }
}

/* The C expression of a condition. */
static void condition(Emitter *e, uint32_t n)
{
    const P8Ins *ins = &INS(n);
    if (ins->op == P8I_FORTEST || ins->op == P8I_FORMORE) {
        E("%s(", ins->op == P8I_FORTEST ? "for_test" : "for_more");
        raw_number(e, ins->a);
        E(", ");
        raw_number(e, ins->b);
        E(", ");
        raw_number(e, ins->c);
        E(")");
        return;
    }
    if (ins->op == P8I_UNARY) {
        E("!P8_TRUTHY(");
        val(e, ins->a);
        E(")");
        return;
    }
    if (e->num[ins->a] && e->num[ins->b]) {
        raw_number(e, ins->a);
        E(" %s ", ins->sub == P8T_EQ ? "==" : ins->sub == P8T_NE ? "!=" : ins->sub == P8T_LT ? "<"
                  : ins->sub == P8T_LE ? "<=" : ins->sub == P8T_GT ? ">" : ">=");
        raw_number(e, ins->b);
        return;
    }
    const int swap = ins->sub == P8T_GT || ins->sub == P8T_GE;
    const char *helper = ins->sub == P8T_EQ || ins->sub == P8T_NE ? "p8_eqi_p"
                       : ins->sub == P8T_LT || ins->sub == P8T_GT ? "p8_lti_p" : "p8_lei_p";
    E("%s%s(", ins->sub == P8T_NE ? "!" : "", helper);
    ref(e, swap ? ins->b : ins->a);
    E(", ");
    ref(e, swap ? ins->a : ins->b);
    E(")");
}

/* A condition that only the next branch reads needs no boolean value. */
static void find_branch_conditions(Emitter *e)
{
    for (uint32_t n = 1; n < e->ir->instructions; ++n) {
        const P8Ins *ins = &INS(n);
        const unsigned named = operands(ins->op);
        const uint32_t value[3] = { ins->a, ins->b, ins->c };
        for (unsigned i = 0; i < 3; ++i)
            if ((named >> i & 1) && e->used[value[i]] < 3) ++e->used[value[i]];
        for (uint32_t i = 0; i < ins->nargs; ++i)
            if (e->used[ARG(ins, i)] < 3) ++e->used[ARG(ins, i)];
    }
    for (uint32_t n = 1; n < e->ir->instructions; ++n) {
        const uint32_t next = INS(n).next;
        if (next && INS(next).op == P8I_BRANCH && INS(next).a == n && e->used[n] == 1 &&
            is_condition(&INS(n)))
            e->in_branch[n] = 1;
    }
}

/* A block that only branches on the value its predecessors bring, as the join
 * of "and" and "or" does: each predecessor that knows it decides itself. */
static int is_join(const Emitter *e, uint32_t block)
{
    const P8Block *b = &e->ir->block[block];
    const uint32_t phi = b->phis;
    return phi && !INS(phi).next && b->first == b->last && INS(b->first).op == P8I_BRANCH &&
           INS(b->first).a == phi && e->used[phi] == 1;
}

/* The value `from` brings to the join `to`. */
static uint32_t brought(const Emitter *e, uint32_t from, uint32_t to)
{
    return ARG(&INS(e->ir->block[to].phis), pred_index(e, to, from));
}

static void find_threaded(Emitter *e)
{
    for (uint32_t b = 0; b < e->ir->blocks; ++b) {
        for (uint32_t n = e->ir->block[b].first; n; n = INS(n).next) {
            const uint32_t next = INS(n).next;
            if (!next || !is_condition(&INS(n))) continue;
            const P8Ins *last = &INS(next);
            if (last->op == P8I_JUMP && e->used[n] == 1 && is_join(e, last->a) &&
                brought(e, b, last->a) == n) {
                e->in_branch[n] = 1;
                e->threaded[next] = 1;
            } else if (last->op == P8I_BRANCH && last->a == n && e->used[n] == 2 && last->b != last->c &&
                       ((is_join(e, last->b) && brought(e, b, last->b) == n) ||
                        (is_join(e, last->c) && brought(e, b, last->c) == n))) {
                e->in_branch[n] = 1;
            }
        }
    }
}

static int reads(const Emitter *e, const P8Ins *ins, uint32_t v)
{
    const unsigned named = operands(ins->op);
    if (((named & 1) && ins->a == v) || ((named & 2) && ins->b == v) || ((named & 4) && ins->c == v))
        return 1;
    for (uint32_t i = 0; i < ins->nargs; ++i)
        if (ARG(ins, i) == v) return 1;
    return 0;
}

/* A variable read once, with nothing that could change it in between, needs no
 * copy in a slot of its own. */
static void find_loads_in_place(Emitter *e)
{
    for (uint32_t v = 1; v < e->ir->instructions; ++v) {
        if (INS(v).op != P8I_LOAD || e->used[v] != 1) continue;
        for (uint32_t n = INS(v).next; n; n = INS(n).next) {
            if (reads(e, &INS(n), v)) {
                e->in_place[v] = 1;
                break;
            }
            if (p8_ir_effects(&INS(n)) & (P8E_WRITE | P8E_CALL)) break;
        }
    }
}

static void emit_binary(Emitter *e, uint32_t n)
{
    const P8Ins *ins = &INS(n);
    const uint32_t d = e->slot[n];
    const char *helper = NULL, *op = NULL, *raw = raw_operator(ins->sub);
    char to[24];
    if (is_condition(ins)) {
        E("    R[%u] = (Val)V_BOOL(", d);
        condition(e, n);
        E(");\n");
        return;
    }
    switch (ins->sub) {
    case P8T_ADD: helper = "p8_add_p"; break;
    case P8T_SUB: helper = "p8_sub_p"; break;
    case P8T_MUL: helper = "p8_mul_p"; break;
    case P8T_DIV: helper = "p8_div_p"; break;
    case P8T_MOD: helper = "p8_mod_p"; break;
    case P8T_IDIV: op = "IDIV"; break;
    case P8T_POW: op = "POW"; e->uses_pow = 1; break;
    case P8T_BAND: op = "BAND"; break;
    case P8T_BOR: op = "BOR"; break;
    case P8T_XOR: op = "BXOR"; break;
    case P8T_SHL: op = "SHL"; break;
    case P8T_SHR: op = "SHR"; break;
    case P8T_LSHR: op = "LSHR"; break;
    case P8T_ROTL: op = "ROTL"; break;
    case P8T_ROTR: op = "ROTR"; break;
    case P8T_CONCAT:
        set(e, e->area, ins->a);
        set(e, e->area + 1, ins->b);
        E("    p8_concat_p(&R[%u], &R[%u], 2);\n", d, e->area);
        return;
    default:
        fprintf(stderr, "p8n: unsupported operator\n");
        e->failed = 1;
        return;
    }
    if (raw && e->num[ins->a] && e->num[ins->b]) {
        begin_number(e, n);
        E("%s(", raw);
        raw_number(e, ins->a);
        E(", ");
        raw_number(e, ins->b);
        E(")");
        end_number(e, n);
        return;
    }
    begin_result(e, n, to, sizeof to);
    if (helper) {
        E("    %s(&%s, ", helper, to);
    } else {
        E("    p8_arith_p(P8_OP_%s, &%s, ", op, to);
    }
    ref(e, ins->a);
    E(", ");
    ref(e, ins->b);
    E(");\n");
    end_result(e, n);
}

static void emit_closure(Emitter *e, uint32_t n)
{
    const P8Ins *ins = &INS(n);
    const uint32_t child = ins->a, d = e->slot[n];
    if (e->set_at[n]) {
        for (uint32_t i = 0; i < ins->nargs; ++i)
            if (e->env_table || !env_upvalue(e, child, i))
                E("    p8_tab_methods(R[%u].u.t, %u);\n", e->slot[ARG(ins, i)], e->set_at[n] - 1);
    }
    if (e->by_method[n]) return;
    if (!upvalue_count(e, child)) {
        E("    R[%u] = (Val)V_FUN(&C%u);\n", d, child);
        return;
    }
    E("    { Clo *c_ = p8_clo_new(f%u, %u); R[%u] = (Val)V_FUN(c_);\n", child, upvalue_count(e, child), d);
    for (uint32_t i = 0; i < ins->nargs; ++i) {
        const uint32_t c = ARG(ins, i);
        if (!e->env_table && env_upvalue(e, child, i)) continue;
        E("      c_->up[%u] = ", upvalue_index(e, child, i));
        if (INS(c).op == P8I_UPCELL) E("cl->up[%u];\n", upvalue_index(e, e->function, INS(c).a));
        else E("p8_upval_find(&R[%u]);\n", e->slot[c]);
    }
    E("    }\n");
}

static int same_place(const Emitter *e, uint32_t a, uint32_t b)
{
    return e->scalar[a] || e->scalar[b] ? a == b : e->slot[a] == e->slot[b];
}

/* The copies into the phis of "to" on the edge from "from". */
static void edge(Emitter *e, uint32_t from, uint32_t to)
{
    const P8Ins *last = &INS(e->ir->block[from].last);
    if (last->op == P8I_BRANCH && last->b != last->c && is_join(e, to) && brought(e, from, to) == last->a) {
        const P8Ins *branch = &INS(e->ir->block[to].first);
        edge(e, to, to == last->b ? branch->b : branch->c);
        return;
    }
    const uint32_t k = pred_index(e, to, from);
    unsigned copies = 0, i = 0;
#define MOVES(p) \
    for (uint32_t p = e->ir->block[to].phis; p; p = INS(p).next) \
        if (produces_slot(e, ARG(&INS(p), k)) ? !same_place(e, ARG(&INS(p), k), p) : 1)
    MOVES(p) ++copies;
    if (copies > 1) {
        E("    {\n");
        MOVES(p) {
            if (e->scalar[p]) {
                E("    const fix32_t p%u_ = ", i++);
                raw_number(e, ARG(&INS(p), k));
            } else {
                E("    const Val p%u_ = ", i++);
                val(e, ARG(&INS(p), k));
            }
            E(";\n");
        }
        i = 0;
        MOVES(p) {
            if (e->scalar[p]) E("    n%u = p%u_;\n", p, i++);
            else E("    R[%u] = p%u_;\n", e->slot[p], i++);
        }
        E("    }\n");
    } else {
        MOVES(p) {
            if (e->scalar[p]) {
                E("    n%u = ", p);
                raw_number(e, ARG(&INS(p), k));
                E(";\n");
            } else {
                set(e, e->slot[p], ARG(&INS(p), k));
            }
        }
    }
#undef MOVES
    E("    goto L%u;\n", to);
}

static void emit_return(Emitter *e, uint32_t n)
{
    const P8Ins *ins = &INS(n);
    const uint32_t from = tuple_of(e, ins);
    const uint32_t fixed = ins->nargs - (from ? 1 : 0);
    if (e->cells) E("    p8_upval_close(R);\n");
    if (!from && fixed <= 1) {
        if (fixed) {
            E("    base[0] = ");
            val(e, ARG(ins, 0));
            E(";\n");
        }
        E("    p8_top = old_top;\n    return %u;\n", fixed);
        return;
    }
    for (uint32_t i = 0; i < fixed; ++i) set(e, e->area + i, ARG(ins, i));
    E("    { const int n_ = %u%s;\n", fixed, from ? " + top" : "");
    E("      for (int i_ = 0; i_ < n_; i_++) base[i_] = R[%u + i_];\n", e->area);
    E("      p8_top = old_top; return n_; }\n");
}

static const char *const for_roles[] = { "initial value", "limit", "step" };

static void emit_ins(Emitter *e, uint32_t n)
{
    uint32_t raw;
    const P8Ins *ins = &INS(n);
    const uint32_t d = e->slot[n];
    if (ins->op == P8I_STORE && e->by_method[n]) return;
    if (global_access(e, ins)) {
        emit_global(e, n);
        return;
    }
    switch (ins->op) {
    case P8I_VARARG:
        if (!e->expanded[n]) break;
        E("    if (R + %u + nvar > p8_stack + P8_STACK_VALS) p8_error(\"stack overflow\", \"\");\n",
          e->area + e->offset[n]);
        E("    for (int i_ = 0; i_ < nvar; i_++) R[%u + i_] = base[%u + i_];\n    top = nvar;\n",
          e->area + e->offset[n], e->params);
        break;
    case P8I_UNARY:
        if (!e->in_branch[n] && !constant_number(e, n, &raw)) emit_unary(e, n);
        break;
    case P8I_BINARY:
        if (!e->in_branch[n] && !constant_number(e, n, &raw)) emit_binary(e, n);
        break;
    case P8I_NEWTABLE: emit_newtable(e, n); break;
    case P8I_INDEX: case P8I_STORE: emit_access(e, n); break;
    case P8I_SETLIST: emit_setlist(e, n); break;
    case P8I_CALL: emit_call(e, n); break;
    case P8I_PICK:
        if (INS(ins->a).op == P8I_VARARG)
            E("    R[%u] = %u < nvar ? base[%u] : p8_k_nil;\n", d, ins->b, e->params + ins->b);
        else if (e->placed[n])
            E("    if (top <= %u) R[%u] = p8_k_nil;\n", ins->b, d);
        else
            E("    R[%u] = %u < top ? R[%u] : p8_k_nil;\n", d, ins->b,
              e->area + e->offset[ins->a] + ins->b);
        break;
    case P8I_CELL:
        /* nothing is open yet on the way into the function */
        if (ins->block != e->ir->function[e->function].first_block || e->ir->block[ins->block].npreds)
            E("    p8_upval_close_one(&R[%u]);\n", d);
        set(e, d, ins->a);
        break;
    case P8I_LOAD:
        if (e->in_place[n] || !produces_slot(e, n)) break;
        E("    R[%u] = ", d);
        cell(e, ins->a);
        E(";\n");
        break;
    case P8I_SAVE:
        E("    ");
        cell(e, ins->a);
        E(" = ");
        val(e, ins->b);
        E(";\n");
        break;
    case P8I_CLOSURE: emit_closure(e, n); break;
    case P8I_FORNUM: {
        char to[24];
        if (e->num[ins->a]) {
            begin_number(e, n);
            raw_number(e, ins->a);
            end_number(e, n);
            break;
        }
        begin_result(e, n, to, sizeof to);
        E("    for_number(&%s, ", to);
        ref(e, ins->a);
        E(", \"'for' %s must be a number\");\n", for_roles[e->role[n]]);
        end_result(e, n);
        break;
    }
    case P8I_FORTEST: case P8I_FORMORE:
        if (e->in_branch[n]) break;
        E("    R[%u] = (Val)V_BOOL(", d);
        condition(e, n);
        E(");\n");
        break;
    case P8I_FORNEXT:
        begin_number(e, n);
        E("fix32_add(");
        raw_number(e, ins->a);
        E(", ");
        raw_number(e, ins->b);
        E(")");
        end_number(e, n);
        break;
    case P8I_JUMP:
        if (e->threaded[n]) {
            const P8Block *to = &e->ir->block[ins->a];
            const P8Ins *branch = &INS(to->first);
            E("    if (");
            condition(e, ARG(&INS(to->phis), pred_index(e, ins->a, ins->block)));
            E(") {\n");
            edge(e, ins->a, branch->b);
            E("    } else {\n");
            edge(e, ins->a, branch->c);
            E("    }\n");
        } else {
            edge(e, ins->block, ins->a);
        }
        break;
    case P8I_BRANCH:
        E("    if (");
        if (e->in_branch[ins->a]) {
            condition(e, ins->a);
        } else {
            E("P8_TRUTHY(");
            val(e, ins->a);
            E(")");
        }
        E(") {\n");
        edge(e, ins->block, ins->b);
        E("    } else {\n");
        edge(e, ins->block, ins->c);
        E("    }\n");
        break;
    case P8I_RETURN: emit_return(e, n); break;
    default: break; /* constants, parameters, upvalue cells */
    }
}

/* Whether an instruction writes the call area on its own account. */
static int uses_call_area(const P8Ins *ins)
{
    return ins->op == P8I_CALL || ins->op == P8I_VARARG || ins->op == P8I_SETLIST ||
           (ins->op == P8I_BINARY && ins->sub == P8T_CONCAT);
}

/* A value only a call reads is computed where the call wants it, when nothing
 * on the way needs the call area. Results of calls stay out: writing one could
 * overwrite another that is still to be picked. */
static void find_placed(Emitter *e, uint32_t call)
{
    const P8Ins *ins = &INS(call);
    if (tuple_of(e, ins)) return;
    for (uint32_t i = 0; i <= ins->nargs; ++i) {
        const uint32_t v = i ? ARG(ins, i - 1) : ins->a;
        const P8Ins *def = &INS(v);
        if (e->used[v] != 1 || e->in_place[v] || e->in_branch[v] || def->block != ins->block ||
            !(def->op == P8I_INDEX || def->op == P8I_UNARY || def->op == P8I_BINARY ||
              def->op == P8I_LOAD || def->op == P8I_NEWTABLE || def->op == P8I_CLOSURE) ||
            !produces_slot(e, v))
            continue;
        uint32_t n = def->next;
        while (n && n != call && !uses_call_area(&INS(n))) n = INS(n).next;
        if (n == call) {
            e->placed[v] = call;
            e->place[v] = i;
        }
    }
}

/* A result read before anything else touches the call area stays where the
 * call left it. */
static void find_kept(Emitter *e, uint32_t pick)
{
    const P8Ins *ins = &INS(pick);
    if (INS(ins->a).op != P8I_CALL || e->used[pick] != 1) return;
    for (uint32_t n = ins->next; n; n = INS(n).next) {
        /* a return lays its values out in the area one by one */
        if (uses_call_area(&INS(n)) || INS(n).op == P8I_RETURN || e->placed[n]) {
            /* a value computed straight into the area may still read it, unless
             * it lays its own operands out there first */
            if (e->placed[n] && !uses_call_area(&INS(n)) && reads(e, &INS(n), pick)) break;
            return;
        }
        if (reads(e, &INS(n), pick)) break;
        if (!INS(n).next) return;
    }
    if (!ins->next) return;
    e->placed[pick] = ins->a;
    e->place[pick] = ins->b;
}

static void emit_function(Emitter *e, uint32_t index)
{
    const P8IrFunction *f = &e->ir->function[index];
    e->function = index;
    place_picks(e);
    plan_tuples(e);
    FOR_BLOCKS(b) {
        for (uint32_t n = e->ir->block[b].first; n; n = INS(n).next)
            if (INS(n).op == P8I_CALL) find_placed(e, n);
    }
    FOR_BLOCKS(b) {
        for (uint32_t n = e->ir->block[b].first; n; n = INS(n).next)
            if (INS(n).op == P8I_PICK) find_kept(e, n);
    }
    assign_slots(e);
    if (e->failed) return;

    uint32_t points = 0;
    FOR_BLOCKS(b) {
        for (uint32_t n = e->ir->block[b].first; n; n = INS(n).next) {
            const P8Ins *ins = &INS(n);
            if (ins->op == P8I_CALL ||
                ((ins->op == P8I_INDEX || ins->op == P8I_STORE) && !global_access(e, ins) && !e->by_method[n]))
                e->point_of[n] = ++points;
            if (ins->op == P8I_FORTEST) {
                e->role[ins->a] = 0;
                e->role[ins->b] = 1;
                e->role[ins->c] = 2;
            }
        }
    }

    E("\nstatic int f%u(Val *base, int nargs, Clo *cl)\n{\n", index);
    if (e->method_body[index]) /* cl is the table itself: give the body its upvalue */
        E("    Val self_ = V_TAB((Tab *)cl);\n    UpV up_ = { &self_ };\n"
          "    struct { P8Fn fn; UpV *up[1]; } env_ = { 0, { &up_ } };\n    cl = (Clo *)&env_;\n");
    E("    Val *R = %s;\n", f->vararg ? "base + nargs" : "base");
    E("    Val *const old_top = p8_top;\n    int top = 0;\n    (void)cl; (void)top;\n");
    if (f->vararg)
        E("    const int nvar = nargs > %u ? nargs - %u : 0;\n    (void)nvar;\n", f->params, f->params);
    E("    if (R + %u > p8_stack + P8_STACK_VALS) p8_error(\"stack overflow\", \"\");\n", e->frame);
    FOR_BLOCKS(b) {
        for (int phis = 1; phis >= 0; --phis)
            for (uint32_t n = phis ? e->ir->block[b].phis : e->ir->block[b].first; n; n = INS(n).next)
                if (e->scalar[n]) E("    fix32_t n%u = 0;\n", n);
    }
    if (e->resumable) {
        E("    const int slot = base - p8_stack;\n    if (resume[slot].pc) {\n");
        E("        const int pc = resume[slot].pc;\n        resume[slot].pc = 0;\n");
        E("        top = resume[slot].top;\n        p8_top = R + %u;\n        switch (pc) {\n", e->frame);
        FOR_BLOCKS(b) {
            for (uint32_t n = e->ir->block[b].first; n; n = INS(n).next) {
                if (!e->point_of[n]) continue;
                E("        case %u: goto %c%u;\n", e->point_of[n],
                  INS(n).op == P8I_CALL ? 'r' : 'm', e->point_of[n]);
            }
        }
        E("        default: p8_error(\"invalid resume point\", \"\");\n        }\n    }\n");
    }
    if (f->vararg)
        E("    for (int i = 0; i < %u; i++) R[i] = i < %u && i < nargs ? base[i] : p8_k_nil;\n",
          e->frame, f->params);
    else
        E("    for (int i = nargs; i < %u; i++) R[i] = p8_k_nil;\n", e->frame);
    E("    p8_top = R + %u;\n    P8_TRACK_STACK(p8_top);\n", e->frame);
    FOR_BLOCKS(b) {
        E("L%u:;\n", b);
        for (uint32_t n = e->ir->block[b].first; n; n = INS(n).next) emit_ins(e, n);
    }
    E("}\n");
}

/* ---- files ---- */

static void c_string(FILE *f, const char *s, size_t length)
{
    fputc('"', f);
    for (size_t i = 0; i < length; ++i) {
        const unsigned char ch = (unsigned char)s[i];
        if (ch == '"' || ch == '\\') fprintf(f, "\\%c", ch);
        else if (ch >= 32 && ch < 127 && ch != '?') fputc(ch, f);
        else fprintf(f, "\\%03o", ch);
    }
    fputc('"', f);
}

static void emit_str(Emitter *e, const char *chars, const char *object, uint32_t id,
                     const char *s, size_t length)
{
    uint32_t hash = 2166136261u;
    /* p8_str_hash of the runtime */
    for (size_t i = 0, step = (length >> 5) ? length >> 5 : 1; i < length; i += step)
        hash = (hash ^ (uint8_t)s[i]) * 16777619u;
    E("static const char %s%u[] = ", chars, id);
    c_string(e->out, s, length);
    E(";\nstatic const Str %s%u = { %s%u, 0x%xu, %zu };\n", object, id, chars, id, hash, length);
}

static const char runtime_helpers[] =
    "/* On Cortex-M0+ flash is what runs out: a field read is one call, not a copy\n"
    " * of the lookup at each site. -DP8_INLINE_FIELDS keeps the copies. */\n"
    "#if defined(__ARM_ARCH_6M__) && !defined(P8_INLINE_FIELDS)\n"
    "__attribute__((noinline, unused)) static const char *p8_gets_o(Val *d, const Val *t, const Str *k, unsigned slot)\n"
    "{\n"
    "    return p8_gets_i(d, t, k, slot);\n"
    "}\n"
    "#else\n"
    "#define p8_gets_o p8_gets_i\n"
    "#endif\n\n"
    "__attribute__((unused)) static inline void for_number(Val *d, const Val *v, const char *message)\n"
    "{\n"
    "    if (v->t == P8_NUM) { *d = *v; return; }\n"
    "    int ok;\n"
    "    const fix32_t n = p8_tonumber_slow(*v, &ok);\n"
    "    if (!ok) p8_error(message, \"\");\n"
    "    d->u.n = n;\n"
    "    d->t = P8_NUM;\n"
    "}\n"
    "/* the first turn of a numeric loop, then a later one */\n"
    "__attribute__((unused)) static inline int for_test(fix32_t i, fix32_t limit, fix32_t step)\n"
    "{\n"
    "    return step > 0 ? i <= limit : limit <= i;\n"
    "}\n"
    "__attribute__((unused)) static inline int for_more(fix32_t i, fix32_t limit, fix32_t step)\n"
    "{\n"
    "    const fix32_t next = fix32_add(i, step);\n"
    "    const int wrapped = step > 0 ? next < i && i <= limit : i < next && limit <= i;\n"
    "    return !wrapped && for_test(next, limit, step);\n"
    "}\n";

static void emit_rom_global(Emitter *e, uint32_t i, const P8Ins *value)
{
    E("static const Val G%u = {{ ", i);
    if (value->op == P8I_CLOSURE) E(".c = &C%u }, P8_FUN};\n", value->a);
    else if (value->op == P8I_NUMBER) E(".n = (fix32_t)%dL }, P8_NUM};\n", (int32_t)value->a);
    else if (value->op == P8I_STRING) E(".s = &S%u }, P8_STR};\n", node_string(e, value->a));
    else E(".b = %d }, P8_BOOL};\n", value->op == P8I_TRUE);
}

static void emit_declarations(Emitter *e, const char *path)
{
    E("/* Generated by p8n from %s. */\n", path);
    E("#if defined(__GNUC__) && !defined(__clang__)\n"
      "#if defined(P8_GEN_SIZE)\n#pragma GCC optimize (\"Os\")\n#else\n#pragma GCC optimize (\"O2\")\n#endif\n#endif\n");
    E("#include \"p8rt.h\"\n#include <string.h>\n\n#define P8_GEN_FUNCTIONS %u\n", e->ir->functions);
    for (uint32_t f = 0; f < e->ir->functions; ++f)
        E("static int f%u(Val *base, int nargs, Clo *cl);\n", f);
    E("\n");
    for (uint32_t f = 0; f < e->ir->functions; ++f)
        if (!upvalue_count(e, f)) E("static const Clo C%u = { f%u, { 0 } };\n", f, f);
    E("\n#define P8_NATIVE(name, fn) extern int fn(Val *base, int nargs, Clo *cl);\n"
      "#include \"p8_natives.def\"\n#undef P8_NATIVE\n\n");
    for (uint32_t i = 0; i < e->strings; ++i)
        emit_str(e, "T", "S", i, e->string[i].text, e->string[i].size);
    for (uint32_t i = 0; i < e->constants; ++i) {
        if (e->constant[i].string)
            E("static const Val K%u = {{ .s = &S%u }, P8_STR};\n", i, e->constant[i].value);
        else
            E("static const Val K%u = {{ .n = (fix32_t)%dL }, P8_NUM};\n", i, (int32_t)e->constant[i].value);
    }
    E("\n");
    emit_shapes(e);
    emit_methods(e);
    for (uint32_t i = 0; i < e->globals; ++i) {
        const Global *g = &e->global[i];
        if (!has_global_slot(g)) continue;
        if (g->native >= 0) E("static Val G%u = {{ .f = %s }, P8_CFN};\n", i, native_fns[g->native]);
        else if (g->constant >= 0)
            E("static Val G%u = {{ .n = (fix32_t)0x%xu }, P8_NUM};\n", i, const_globals[g->constant].raw);
        else if (g->rom) emit_rom_global(e, i, &INS(INS(g->rom).c));
        else E("static Val G%u;\n", i);
    }
    if (e->env_table) E("static Val env_value, main_value;\n");
    E("\n%s", runtime_helpers);
}

/* Identities for the comparison harness: functions in lexical preorder, which
 * is their numbering, with the names of the variables they capture. */
static void emit_identities(Emitter *e)
{
    E("\n#ifdef P8_CAPTURE_IDENTITIES\nP8Binding p8_bindings[] = {\n");
    if (e->env_table) E("    { \"@env\", &env_value }, { \"@main\", &main_value },\n");
    for (uint32_t i = 0; i < e->globals; ++i) {
        if (!has_global_slot(&e->global[i])) continue;
        E("    { ");
        c_string(e->out, e->global[i].name, e->global[i].size);
        E(", (Val *)&G%u },\n", i);
    }
    E("    { 0, 0 }\n};\nconst P8Identity p8_identities[] = {\n");
    for (uint32_t f = 0; f < e->ir->functions; ++f) {
        const P8Function *function = &e->scopes->function[f];
        E("    { f%u, %u, (const char *const[]){ ", f, f);
        for (uint32_t u = 0; u < function->upvalues; ++u) {
            if (!e->env_table && env_upvalue(e, f, u)) continue;
            const uint32_t symbol = e->scopes->upvalue[function->first_upvalue + u].symbol;
            const uint32_t node = e->scopes->symbol[symbol].node;
            if (symbol == e->env) c_string(e->out, "_ENV", 4);
            else c_string(e->out, e->tree->pool + NODE(node).value, NODE(node).size);
            E(", ");
        }
        E("0 } },\n");
    }
    E("    { 0, 0, 0 }\n};\n#endif\n");
}

static void emit_roots(Emitter *e, const char *signature, const char *visit)
{
    E("\n%s\n{\n", signature);
    if (e->env_table) E("    %s(&env_value);\n    %s(&main_value);\n", visit, visit);
    for (uint32_t i = 0; i < e->globals; ++i)
        if (has_global_slot(&e->global[i]) && !e->global[i].rom) E("    %s(&G%u);\n", visit, i);
    E("}\n");
}

static void emit_state(Emitter *e)
{
    E("\nvoid p8_gen_reset_globals(void)\n{\n");
    for (uint32_t i = 0; i < e->globals; ++i) {
        const Global *g = &e->global[i];
        if (!has_global_slot(g) || g->rom) continue;
        if (g->native >= 0) E("    G%u = (Val)V_CFN(%s);\n", i, native_fns[g->native]);
        else if (g->constant >= 0)
            E("    G%u = (Val)V_NUM((fix32_t)0x%xu);\n", i, const_globals[g->constant].raw);
        else E("    G%u = p8_k_nil;\n", i);
    }
    E("}\n");
    emit_roots(e, "void p8_gen_mark_roots(void (*mark)(const Val *v))", "mark");
    emit_roots(e, "void p8_gen_state_globals(void (*visit)(Val *v))", "visit");
    E("\nP8Resume resume[%s];\n", e->resumable ? "P8_STACK_VALS + 1" : "1");
    E("void p8_gen_reset_resume(void)\n{\n");
    if (e->resumable) E("    memset(resume, 0, sizeof resume);\n");
    if (e->env_table) E("    env_value = main_value = p8_k_nil;\n");
    E("}\nvoid p8_gen_save_resume(p8_state_fn io, void *ctx)\n{\n");
    if (e->resumable)
        E("    io(resume, sizeof resume, ctx);\n    io(p8_stack, sizeof p8_stack, ctx);\n"
          "    io(&p8_top, sizeof p8_top, ctx);\n}\n");
    else
        E("    (void)io;\n    (void)ctx;\n}\n");
}

static void emit_environment(Emitter *e)
{
    const int named = N_NATIVES + N_CONSTS;
    for (int i = 0; i < named + 4; ++i) {
        const char *name = i < N_NATIVES ? native_names[i]
                         : i < named ? const_globals[i - N_NATIVES].name
                                     : callback_names[i - named];
        emit_str(e, "NT", "N", (uint32_t)i, name, strlen(name));
    }
    E("static Val callbacks[4];\n");
    for (int k = 0; k < 4; ++k) E("Val *const p8_cb%s = &callbacks[%d];\n", callback_names[k], k);
    E("\nvoid p8_gen_callbacks(void)\n{\n    if (env_value.t != P8_TAB) return;\n");
    for (int k = 0; k < 4; ++k)
        E("    callbacks[%d] = p8_get_str(env_value, &N%d);\n", k, named + k);
    E("}\n\n/* runs the main chunk: it defines the globals and the callbacks */\n"
      "void p8_gen_run_main(void)\n{\n    P8_COUNT_SITE(direct_lua);\n"
      "    if (main_value.t == P8_NIL) {\n");
    E("        p8_stack[0] = (Val)V_TAB(p8_tab_new(0, %d));\n        p8_top = p8_stack + 1;\n", named + 16);
    for (int i = 0; i < N_NATIVES; ++i)
        E("        p8_set(p8_stack[0], (Val)V_STR(&N%d), (Val)V_CFN(%s));\n", i, native_fns[i]);
    for (int i = 0; i < N_CONSTS; ++i)
        E("        p8_set(p8_stack[0], (Val)V_STR(&N%d), (Val)V_NUM((fix32_t)0x%xu));\n",
          N_NATIVES + i, const_globals[i].raw);
    E("        env_value = p8_stack[0];\n        Clo *c = p8_clo_new(f0, 1);\n"
      "        p8_stack[1] = (Val)V_FUN(c);\n        p8_top = p8_stack + 2;\n"
      "        c->up[0] = p8_upval_find(&p8_stack[0]);\n        p8_upval_close(&p8_stack[0]);\n"
      "        main_value = p8_stack[1];\n    }\n"
      "    p8_top = p8_stack;\n    f0(p8_stack, 0, (Clo *)main_value.u.c);\n}\n");
}

static void emit_entry(Emitter *e)
{
    if (e->env_table) {
        emit_environment(e);
        return;
    }
    E("\nvoid p8_gen_callbacks(void) {}\nstatic Val nil_cb;\n");
    for (int k = 0; k < 4; ++k) {
        const Global *g = global_named(e, callback_names[k], (uint32_t)strlen(callback_names[k]));
        if (g && has_global_slot(g))
            E("Val *const p8_cb%s = (Val *)&G%u;\n", callback_names[k], (unsigned)(g - e->global));
        else E("Val *const p8_cb%s = &nil_cb;\n", callback_names[k]);
    }
    E("\n/* runs the main chunk: it defines the globals and the callbacks */\n"
      "void p8_gen_run_main(void)\n{\n    P8_COUNT_SITE(direct_lua);\n    f0(p8_stack, 0, 0);\n}\n");
}

static FILE *create(const char *folder, const char *name)
{
    char path[1024];
    if (snprintf(path, sizeof path, "%s/%s", folder, name) >= (int)sizeof path) return NULL;
    FILE *file = fopen(path, "w");
    if (!file) perror(path);
    return file;
}

static int finish(FILE *file)
{
    const int bad = ferror(file);
    return fclose(file) || bad;
}

/* The window title: the first comment line, else the file name. */
static void emit_title(Emitter *e, const P8EmitInput *input)
{
    const char *title = input->title + strspn(input->title, " \t\r\n");
    size_t length = 0;
    if (!strncmp(title, "--", 2) && title[2] != '[') {
        title += 2 + strspn(title + 2, " \t-~");
        length = strcspn(title, "\r\n");
    }
    if (!length) {
        const char *slash = strrchr(input->path, '/');
        title = slash ? slash + 1 : input->path;
        length = strcspn(title, ".");
    }
    while (length && strchr(" \t-~", title[length - 1])) --length;
    E("const char m0_pc_title[] = \"");
    for (size_t i = 0; i < length && i < 63; ++i)
        if (title[i] >= ' ' && title[i] < 127 && title[i] != '"' && title[i] != '\\' && title[i] != '?')
            E("%c", title[i]);
    E("\";\n");
}

static void emit_bytes(Emitter *e, const uint8_t *image)
{
    for (int i = 0; i < 0x4300; ++i) E("%s%u,", i % 32 ? "" : "\n", image[i]);
    E("\n};\n");
}

static int write_data(Emitter *e, const P8EmitInput *input)
{
    if (!(e->out = create(input->folder, "p8_cart.c"))) return 1;
    E("/* Generated by p8n: sprites, map, flags, music and sound effects. */\n#include \"p8gfx.h\"\n\n");
    E(e->cart_writable ? "uint8_t p8_cart[P8_CART_BYTES] = {"
                       : "const uint8_t p8_cart[P8_CART_BYTES] P8_ROM = {");
    emit_bytes(e, input->image);
    if (e->uses_reload) {
        E("const uint8_t p8_cart_rom[P8_CART_BYTES] P8_ROM = {");
        emit_bytes(e, input->image);
    }
    emit_title(e, input);
    if (finish(e->out)) return 1;

    if (!(e->out = create(input->folder, "p8_gen_config.h"))) return 1;
    E("/* Generated by p8n. */\n#pragma once\n");
    if (e->cart_writable) E("#define P8_CART_WRITABLE 1 /* the cartridge data is in RAM */\n");
    if (e->uses_mem) E("#define P8_USES_MEM 1 /* peek, poke, memcpy: the PICO-8 memory map */\n");
    if (e->uses_reload) E("#define P8_CART_RELOAD 1 /* the data as built is kept */\n");
    if (!e->uses_pow) E("#define P8_NO_POW 1 /* no ^ operator: pow stays out */\n");
    return finish(e->out);
}

/* What the cartridge asks of the runtime, and the names it misspells. */
static unsigned scan_names(Emitter *e)
{
    unsigned warnings = 0;
    if (e->env_table) { /* any name can be reached: go by the strings held */
        for (uint32_t n = 1; n < e->ir->instructions; ++n)
            if (INS(n).op == P8I_STRING)
                note_name(e, e->tree->pool + NODE(INS(n).a).value, NODE(INS(n).a).size);
    }
    for (uint32_t i = 0; i < e->globals; ++i) {
        const Global *g = &e->global[i];
        const int flip = (g->size == 4 && !memcmp(g->name, "flip", 4)) ||
                         (g->size == 8 && !memcmp(g->name, "coresume", 8));
        if (g->get && flip) e->resumable = 1;
        if (!g->get || g->set) continue;
        note_name(e, g->name, g->size);
        if (g->native < 0 && g->constant < 0) {
            fprintf(stderr, "warning: global '%.*s' is read but never defined (calling it stops the cartridge)\n",
                    (int)g->size, g->name);
            ++warnings;
        }
    }
    if (e->uses_run && e->cart_writable) e->uses_reload = 1; /* run() takes the data as built again */
    return warnings;
}

int p8_emit(const P8Tree *tree, const P8Scopes *scopes, P8Ir *ir, const P8EmitInput *input)
{
    Emitter em = { .tree = tree, .scopes = scopes, .ir = ir }, *e = &em;
    char *body = NULL;
    size_t body_size = 0;
    int status = 1;

    /* the implicit "_ENV" is upvalue 0 of the main chunk */
    e->env = scopes->upvalue[scopes->function[0].first_upvalue].symbol;
    e->slot = calloc(ir->instructions, sizeof *e->slot);
    e->offset = calloc(ir->instructions, sizeof *e->offset);
    e->point_of = calloc(ir->instructions, sizeof *e->point_of);
    e->expanded = calloc(ir->instructions, 1);
    e->role = calloc(ir->instructions, 1);
    e->shape_of = calloc(ir->instructions, sizeof *e->shape_of);
    e->used = calloc(ir->instructions, 1);
    e->in_branch = calloc(ir->instructions, 1);
    e->in_place = calloc(ir->instructions, 1);
    e->threaded = calloc(ir->instructions, 1);
    e->num = calloc(ir->instructions, 1);
    e->scalar = calloc(ir->instructions, 1);
    e->by_method = calloc(ir->instructions, 1);
    e->set_at = calloc(ir->instructions, 1);
    e->method_body = calloc(ir->functions, 1);
    e->placed = calloc(ir->instructions, sizeof *e->placed);
    e->place = calloc(ir->instructions, sizeof *e->place);
    if (!e->num || !e->scalar || !e->threaded || !e->placed || !e->place || !e->in_place || !e->used || !e->in_branch || !e->shape_of || !e->slot || !e->offset || !e->point_of || !e->expanded || !e->role ||
        !e->by_method || !e->set_at || !e->method_body) goto done;

    e->env_table = needs_env_table(e);
    if (!e->env_table) find_globals(e);
    if (e->failed) goto done;
    const unsigned warnings = scan_names(e);
    find_methods(e);
    find_rom_globals(e);
    find_shapes(e);
    find_numbers(e);
    find_scalars(e);
    find_branch_conditions(e);
    find_threaded(e);
    find_loads_in_place(e);

    FILE *functions = open_memstream(&body, &body_size);
    if (!functions) goto done;
    e->out = functions;
    for (uint32_t f = 0; f < ir->functions && !e->failed; ++f) emit_function(e, f);
    if (finish(functions) || e->failed) goto done;

    if (!input->folder) {
        printf("functions %u, globals %u, strings %u, warnings %u\n", ir->functions,
               e->globals, e->strings, warnings);
        status = 0;
        goto done;
    }
    if (!(e->out = create(input->folder, "p8_gen.c"))) goto done;
    emit_declarations(e, input->path);
    fwrite(body, 1, body_size, e->out);
    emit_identities(e);
    emit_state(e);
    emit_entry(e);
    if (finish(e->out) || write_data(e, input)) goto done;
    status = 0;
done:
    if (status) fprintf(stderr, "p8n: cannot write the C of %s\n", input->path);
    free(body);
    free(e->used);
    free(e->in_branch);
    free(e->in_place);
    free(e->threaded);
    free(e->num);
    free(e->by_method);
    free(e->set_at);
    free(e->method_body);
    free(e->scalar);
    free(e->placed);
    free(e->place);
    free(e->shape_of);
    free(e->shape);
    free(e->key_slot);
    free(e->slot);
    free(e->offset);
    free(e->point_of);
    free(e->expanded);
    free(e->role);
    free(e->global);
    free(e->string);
    free(e->constant);
    return status;
}
