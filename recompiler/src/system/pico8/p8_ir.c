#include "p8_ir.h"
#include <stdlib.h>
#include <string.h>

/* Lowering of the syntax tree. SSA construction follows Braun et al., "Simple
 * and Efficient Construction of Static Single Assignment Form" (CC 2013).
 *
 * Evaluation order reproduces the dialect: some operands name a variable that
 * is only read when the instruction using it runs, after the operands that
 * follow. A deferred operand records such a cell. */

enum { FLUSH = 50 }; /* positional items stored together by a constructor */

typedef struct {
    uint32_t *item;
    uint32_t count, capacity;
} Vector;

typedef struct {
    Vector preds, incomplete; /* incomplete: pairs of variable and phi */
    uint32_t phis, first, last, function;
    uint32_t *vars;           /* variable to value, open addressing pairs */
    uint32_t vars_size, vars_used;
    uint8_t sealed, closed;   /* closed: ends with a terminator */
} Block;

typedef struct {
    uint32_t value;
    uint8_t deferred;         /* value is a cell to load when consumed */
    uint8_t upvalue;          /* value is an upvalue number + 1, else 0 */
} Operand;

typedef struct Labels {
    const struct Labels *outer;
    uint32_t list, first_block; /* labels of a Lua block and their IR blocks */
} Labels;

typedef struct {
    const P8Tree *tree;
    const P8Scopes *scopes;
    P8Ir *ir;
    uint32_t ins_capacity;
    Block *block;
    uint32_t block_capacity;
    Vector extra, label_blocks;
    uint32_t *cell;           /* by symbol: its cell value */
    uint32_t *function_of;    /* by node: function index */
    uint32_t *replaced;       /* by value: what a trivial phi became */
    const Labels *labels;
    uint32_t current, function, breaks, synthetic, origin;
    int failed;
} Lower;

#define NODE(i) (l->tree->node[i])
#define INS(i) (l->ir->ins[i])

static void push(Lower *l, Vector *v, uint32_t item)
{
    if (v->count == v->capacity) {
        const uint32_t capacity = v->capacity ? v->capacity * 2 : 8;
        uint32_t *grown = realloc(v->item, capacity * sizeof *grown);
        if (!grown) {
            l->failed = 1;
            return;
        }
        v->item = grown;
        v->capacity = capacity;
    }
    v->item[v->count++] = item;
}

static uint32_t new_block(Lower *l)
{
    if (l->ir->blocks == l->block_capacity) {
        const uint32_t capacity = l->block_capacity * 2;
        Block *grown = realloc(l->block, capacity * sizeof *grown);
        if (!grown) {
            l->failed = 1;
            return 0;
        }
        l->block = grown;
        l->block_capacity = capacity;
    }
    Block *b = &l->block[l->ir->blocks];
    memset(b, 0, sizeof *b);
    b->function = l->function;
    return l->ir->blocks++;
}

/* Instruction 0 absorbs what follows an allocation failure. */
static uint32_t new_ins(Lower *l, int op, uint32_t block)
{
    if (l->ir->instructions == l->ins_capacity) {
        const uint32_t capacity = l->ins_capacity * 2;
        P8Ins *ins = realloc(l->ir->ins, capacity * sizeof *ins);
        uint32_t *replaced = ins ? realloc(l->replaced, capacity * sizeof *replaced) : NULL;
        if (ins) l->ir->ins = ins;
        if (!replaced) {
            l->failed = 1;
            return 0;
        }
        l->replaced = replaced;
        l->ins_capacity = capacity;
    }
    const uint32_t n = l->ir->instructions++;
    memset(&INS(n), 0, sizeof INS(n));
    l->replaced[n] = 0;
    INS(n).op = (uint8_t)op;
    INS(n).block = block;
    INS(n).origin = l->origin;
    return n;
}

static uint32_t emit(Lower *l, int op, uint32_t a, uint32_t b, uint32_t c)
{
    Block *block = &l->block[l->current];
    const uint32_t n = new_ins(l, op, l->current);
    if (!n) return 0;
    INS(n).a = a;
    INS(n).b = b;
    INS(n).c = c;
    block = &l->block[l->current];
    if (block->last) INS(block->last).next = n;
    else block->first = n;
    block->last = n;
    return n;
}

static void arguments(Lower *l, uint32_t n, const Vector *list, int open)
{
    if (!n) return;
    INS(n).args = l->extra.count;
    INS(n).nargs = list->count;
    if (open) INS(n).flags |= P8I_OPEN;
    for (uint32_t i = 0; i < list->count; ++i) push(l, &l->extra, list->item[i]);
}

static uint32_t constant(Lower *l, uint32_t value) { return emit(l, P8I_NUMBER, value, 0, 0); }
static uint32_t nil(Lower *l) { return emit(l, P8I_NIL, 0, 0, 0); }

/* ---- control flow ---- */

static void edge(Lower *l, uint32_t from, uint32_t to) { push(l, &l->block[to].preds, from); }

static void jump(Lower *l, uint32_t to)
{
    if (l->block[l->current].closed) return;
    emit(l, P8I_JUMP, to, 0, 0);
    edge(l, l->current, to);
    l->block[l->current].closed = 1;
}

static void branch(Lower *l, uint32_t value, uint32_t yes, uint32_t no)
{
    emit(l, P8I_BRANCH, value, yes, no);
    edge(l, l->current, yes);
    edge(l, l->current, no);
    l->block[l->current].closed = 1;
}

/* ---- SSA variables: symbols, then temporaries of "and" and "or" ---- */

static uint32_t read_variable(Lower *l, uint32_t variable, uint32_t block);

static void write_variable(Lower *l, uint32_t variable, uint32_t block, uint32_t value)
{
    Block *b = &l->block[block];
    if (2 * (b->vars_used + 1) > b->vars_size) {
        const uint32_t size = b->vars_size ? b->vars_size * 2 : 8;
        uint32_t *vars = calloc(2u * size, sizeof *vars);
        if (!vars) {
            l->failed = 1;
            return;
        }
        for (uint32_t i = 0; i < b->vars_size; ++i) {
            if (!b->vars[2 * i]) continue;
            uint32_t at = b->vars[2 * i] & (size - 1);
            while (vars[2 * at]) at = (at + 1) & (size - 1);
            vars[2 * at] = b->vars[2 * i];
            vars[2 * at + 1] = b->vars[2 * i + 1];
        }
        free(b->vars);
        b->vars = vars;
        b->vars_size = size;
    }
    uint32_t at = (variable + 1) & (b->vars_size - 1);
    while (b->vars[2 * at] && b->vars[2 * at] != variable + 1) at = (at + 1) & (b->vars_size - 1);
    if (!b->vars[2 * at]) ++b->vars_used;
    b->vars[2 * at] = variable + 1;
    b->vars[2 * at + 1] = value;
}

static uint32_t new_phi(Lower *l, uint32_t block)
{
    const uint32_t phi = new_ins(l, P8I_PHI, block);
    if (phi) {
        INS(phi).next = l->block[block].phis;
        l->block[block].phis = phi;
    }
    return phi;
}

static void phi_operands(Lower *l, uint32_t variable, uint32_t phi)
{
    const uint32_t block = INS(phi).block;
    Vector values = { 0 };
    for (uint32_t i = 0; i < l->block[block].preds.count; ++i)
        push(l, &values, read_variable(l, variable, l->block[block].preds.item[i]));
    arguments(l, phi, &values, 0);
    free(values.item);
}

static uint32_t read_variable(Lower *l, uint32_t variable, uint32_t block)
{
    if (l->failed) return 0;
    /* follow chains of single predecessors without recursion */
    uint32_t at = block, value = 0;
    for (;;) {
        const Block *b = &l->block[at];
        if (b->vars_size) {
            uint32_t slot = (variable + 1) & (b->vars_size - 1);
            while (b->vars[2 * slot] && b->vars[2 * slot] != variable + 1)
                slot = (slot + 1) & (b->vars_size - 1);
            if (b->vars[2 * slot]) {
                value = b->vars[2 * slot + 1];
                break;
            }
        }
        if (b->sealed && b->preds.count == 1) {
            at = b->preds.item[0];
            continue;
        }
        if (!b->sealed) {
            value = new_phi(l, at);
            push(l, &l->block[at].incomplete, variable);
            push(l, &l->block[at].incomplete, value);
        } else if (!b->preds.count) {
            /* unreachable code */
            value = new_ins(l, P8I_NIL, at);
            if (value) {
                INS(value).next = l->block[at].first;
                l->block[at].first = value;
                if (!l->block[at].last) l->block[at].last = value;
            }
        } else {
            value = new_phi(l, at);
            write_variable(l, variable, at, value);
            phi_operands(l, variable, value);
        }
        write_variable(l, variable, at, value);
        break;
    }
    if (at != block) write_variable(l, variable, block, value);
    return value;
}

static void seal(Lower *l, uint32_t block)
{
    if (l->block[block].sealed) return;
    for (uint32_t i = 0; i < l->block[block].incomplete.count && !l->failed; i += 2)
        phi_operands(l, l->block[block].incomplete.item[i],
                     l->block[block].incomplete.item[i + 1]);
    l->block[block].sealed = 1;
}

/* Continue in a block whose predecessors are all known. */
static void start(Lower *l, uint32_t block)
{
    seal(l, block);
    l->current = block;
}

/* Code after "return", "break" or "goto". */
static void dead(Lower *l) { start(l, new_block(l)); }

/* ---- variables of the program ---- */

static int captured(const Lower *l, uint32_t symbol)
{
    return l->scopes->symbol[symbol].flags & P8V_CAPTURED;
}

static void declare(Lower *l, uint32_t name, uint32_t value)
{
    const uint32_t symbol = l->scopes->ref[name].index;
    if (captured(l, symbol)) l->cell[symbol] = emit(l, P8I_CELL, value, 0, 0);
    else write_variable(l, symbol, l->current, value);
}

static uint32_t load(Lower *l, Operand o)
{
    if (o.upvalue) {
        const uint32_t cell = emit(l, P8I_UPCELL, o.upvalue - 1u, 0, 0);
        return emit(l, P8I_LOAD, cell, 0, 0);
    }
    return o.deferred ? emit(l, P8I_LOAD, o.value, 0, 0) : o.value;
}

static Operand ready(uint32_t value) { return (Operand){ value, 0, 0 }; }

/* The variable a reference designates, read when the operand is consumed. */
static Operand variable(Lower *l, const P8Ref *ref)
{
    if (ref->kind == P8R_UPVALUE) return (Operand){ 0, 0, (uint8_t)(ref->index + 1) };
    if (captured(l, ref->index)) return (Operand){ l->cell[ref->index], 1, 0 };
    return ready(read_variable(l, ref->index, l->current));
}

static uint32_t text(Lower *l, uint32_t node) { return emit(l, P8I_STRING, node, 0, 0); }

static void store_variable(Lower *l, const P8Ref *ref, uint32_t value)
{
    if (ref->kind == P8R_UPVALUE) {
        const uint32_t cell = emit(l, P8I_UPCELL, ref->index, 0, 0);
        emit(l, P8I_SAVE, cell, value, 0);
    } else if (captured(l, ref->index)) {
        emit(l, P8I_SAVE, l->cell[ref->index], value, 0);
    } else {
        write_variable(l, ref->index, l->current, value);
    }
}

/* ---- expressions ---- */

static uint32_t value(Lower *l, uint32_t n);
static uint32_t tuple(Lower *l, uint32_t n);
static int multiple(const Lower *l, uint32_t n)
{
    const int kind = NODE(n).kind;
    return kind == P8N_CALL || kind == P8N_METHOD || kind == P8N_VARARG;
}

/* An expression list; returns whether it ends with an expanded tuple. */
static int list(Lower *l, uint32_t n, Vector *out)
{
    for (; n && !l->failed; n = NODE(n).next) {
        if (!NODE(n).next && multiple(l, n)) {
            push(l, out, tuple(l, n));
            return 1;
        }
        push(l, out, value(l, n));
    }
    return 0;
}

static const P8Ref *ref_of(const Lower *l, uint32_t n) { return &l->scopes->ref[n]; }

static uint32_t unparenthesized(const Lower *l, uint32_t n)
{
    while (NODE(n).kind == P8N_PAREN) n = NODE(n).a;
    return n;
}

/* The object of an index: a local or an upvalue is read at the access. */
static Operand object(Lower *l, uint32_t n)
{
    const uint32_t bare = unparenthesized(l, n);
    if (NODE(bare).kind == P8N_NAME && !ref_of(l, bare)->global)
        return variable(l, ref_of(l, bare));
    return ready(value(l, n));
}

/* The key of an index or the left operand of an operator: only a local is
 * read late. */
static Operand operand(Lower *l, uint32_t n)
{
    const uint32_t bare = unparenthesized(l, n);
    if (NODE(bare).kind == P8N_NAME && !ref_of(l, bare)->global &&
        ref_of(l, bare)->kind == P8R_LOCAL)
        return variable(l, ref_of(l, bare));
    return ready(value(l, n));
}

typedef struct {
    Operand object, key;
    uint32_t name; /* a variable target when key is unused */
} Place;

/* Table and key of an assignable expression, not yet consumed. */
static Place place(Lower *l, uint32_t n)
{
    Place p = { ready(0), ready(0), 0 };
    if (NODE(n).kind == P8N_NAME) {
        const P8Ref *ref = ref_of(l, n);
        if (!ref->global) {
            p.name = n;
            return p;
        }
        P8Ref env = *ref;
        env.global = 0;
        p.object = variable(l, &env);
        p.key = ready(text(l, n));
    } else {
        p.object = object(l, NODE(n).a);
        p.key = operand(l, NODE(n).b);
    }
    return p;
}

static uint32_t read_place(Lower *l, const Place *p)
{
    const uint32_t table = load(l, p->object);
    const uint32_t key = load(l, p->key);
    return emit(l, P8I_INDEX, table, key, 0);
}

static void write_place(Lower *l, const Place *p, uint32_t value)
{
    if (p->name) {
        store_variable(l, ref_of(l, p->name), value);
    } else {
        const uint32_t table = load(l, p->object);
        const uint32_t key = load(l, p->key);
        emit(l, P8I_STORE, table, key, value);
    }
}

static uint32_t short_circuit(Lower *l, uint32_t n)
{
    const uint32_t temporary = l->synthetic++;
    const uint32_t left = value(l, NODE(n).a);
    const uint32_t more = new_block(l), join = new_block(l);
    write_variable(l, temporary, l->current, left);
    if (NODE(n).op == P8T_AND) branch(l, left, more, join);
    else branch(l, left, join, more);
    start(l, more);
    const uint32_t right = value(l, NODE(n).b);
    write_variable(l, temporary, l->current, right);
    jump(l, join);
    start(l, join);
    return read_variable(l, temporary, join);
}

static uint32_t constructor(Lower *l, uint32_t n)
{
    const uint32_t table = emit(l, P8I_NEWTABLE, 0, 0, 0);
    Vector items = { 0 };
    uint32_t first = 1;
    for (uint32_t f = NODE(n).a; f && !l->failed; f = NODE(f).next) {
        const uint32_t key = NODE(f).a, item = NODE(f).b;
        if (key) {
            const Operand k = operand(l, key);
            const uint32_t v = value(l, item);
            emit(l, P8I_STORE, table, load(l, k), v);
            continue;
        }
        const int open = !NODE(f).next && multiple(l, item);
        push(l, &items, open ? tuple(l, item) : value(l, item));
        if (open || items.count == FLUSH) {
            arguments(l, emit(l, P8I_SETLIST, table, first, 0), &items, open);
            first += items.count;
            items.count = 0;
        }
    }
    if (items.count) arguments(l, emit(l, P8I_SETLIST, table, first, 0), &items, 0);
    free(items.item);
    return table;
}

static uint32_t closure(Lower *l, uint32_t n)
{
    const uint32_t index = l->function_of[n];
    const P8Function *f = &l->scopes->function[index];
    Vector cells = { 0 };
    for (uint32_t i = 0; i < f->upvalues; ++i) {
        const P8Upvalue *up = &l->scopes->upvalue[f->first_upvalue + i];
        push(l, &cells, up->from_local ? l->cell[up->from]
                                       : emit(l, P8I_UPCELL, up->from, 0, 0));
    }
    const uint32_t made = emit(l, P8I_CLOSURE, index, 0, 0);
    arguments(l, made, &cells, 0);
    free(cells.item);
    return made;
}

static uint32_t call(Lower *l, uint32_t n)
{
    Vector args = { 0 };
    uint32_t callee;
    if (NODE(n).kind == P8N_METHOD) {
        const uint32_t self = value(l, NODE(n).a);
        callee = emit(l, P8I_INDEX, self, text(l, n), 0);
        push(l, &args, self);
    } else {
        callee = value(l, NODE(n).a);
    }
    int open = 0;
    if (NODE(n).b) {
        /* a string or a table may stand alone as the argument */
        open = list(l, NODE(n).b, &args);
    }
    l->origin = n;
    const uint32_t made = emit(l, P8I_CALL, callee, 0, 0);
    arguments(l, made, &args, open);
    free(args.item);
    return made;
}

/* The results of a call or of "...". */
static uint32_t tuple(Lower *l, uint32_t n)
{
    const uint32_t outer = l->origin;
    l->origin = n;
    const uint32_t result = NODE(n).kind == P8N_VARARG ? emit(l, P8I_VARARG, 0, 0, 0) : call(l, n);
    l->origin = outer;
    return result;
}

static uint32_t value(Lower *l, uint32_t n)
{
    const P8Node *node = &NODE(n);
    const uint32_t outer = l->origin;
    uint32_t result = 0;
    if (l->failed) return 0;
    l->origin = n;
    switch (node->kind) {
    case P8N_NIL: result = nil(l); break;
    case P8N_TRUE: result = emit(l, P8I_TRUE, 0, 0, 0); break;
    case P8N_FALSE: result = emit(l, P8I_FALSE, 0, 0, 0); break;
    case P8N_NUMBER: result = constant(l, node->value); break;
    case P8N_STRING: result = text(l, n); break;
    case P8N_PAREN: result = value(l, node->a); break;
    case P8N_NAME:
        if (ref_of(l, n)->global) {
            const Place p = place(l, n);
            result = read_place(l, &p);
        } else {
            result = load(l, variable(l, ref_of(l, n)));
        }
        break;
    case P8N_INDEX: {
        const Place p = place(l, n);
        result = read_place(l, &p);
        break;
    }
    case P8N_VARARG: case P8N_CALL: case P8N_METHOD:
        result = emit(l, P8I_PICK, tuple(l, n), 0, 0);
        break;
    case P8N_UNARY: {
        const uint32_t a = value(l, node->a);
        result = emit(l, P8I_UNARY, a, 0, 0);
        if (result) INS(result).sub = node->op;
        break;
    }
    case P8N_BINARY: {
        if (node->op == P8T_AND || node->op == P8T_OR) {
            result = short_circuit(l, n);
            break;
        }
        const Operand left = node->op == P8T_CONCAT ? ready(value(l, node->a))
                                                    : operand(l, node->a);
        const uint32_t right = value(l, node->b);
        result = emit(l, P8I_BINARY, load(l, left), right, 0);
        if (result) INS(result).sub = node->op;
        break;
    }
    case P8N_TABLE: result = constructor(l, n); break;
    case P8N_FUNCTION: result = closure(l, n); break;
    default: l->failed = 1; break;
    }
    l->origin = outer;
    return result;
}

/* ---- statements ---- */

static void statement(Lower *l, uint32_t n);

/* Blocks for the labels of a Lua block, then its statements. */
static void statements(Lower *l, uint32_t first)
{
    Labels scope = { l->labels, first, l->label_blocks.count };
    for (uint32_t s = first; s; s = NODE(s).next)
        if (NODE(s).kind == P8N_LABEL) push(l, &l->label_blocks, new_block(l));
    l->labels = &scope;
    for (uint32_t s = first; s && !l->failed; s = NODE(s).next) statement(l, s);
    l->labels = scope.outer;
}

static uint32_t label_block(Lower *l, uint32_t name)
{
    for (const Labels *scope = l->labels; scope; scope = scope->outer) {
        uint32_t at = scope->first_block;
        for (uint32_t s = scope->list; s; s = NODE(s).next) {
            if (NODE(s).kind != P8N_LABEL) continue;
            if (NODE(s).size == NODE(name).size &&
                !memcmp(l->tree->pool + NODE(s).value, l->tree->pool + NODE(name).value,
                        NODE(s).size))
                return l->label_blocks.item[at];
            ++at;
        }
    }
    l->failed = 1;
    return 0;
}

static void lua_block(Lower *l, uint32_t n) { statements(l, NODE(n).a); }

/* The values of a list assigned to count names, extra ones evaluated. */
static void spread(Lower *l, uint32_t expressions, uint32_t count, Vector *out)
{
    for (uint32_t n = expressions; n && !l->failed; n = NODE(n).next) {
        if (!NODE(n).next && multiple(l, n) && out->count < count) {
            const uint32_t results = tuple(l, n);
            for (uint32_t i = 0; out->count < count; ++i)
                push(l, out, emit(l, P8I_PICK, results, i, 0));
        } else {
            push(l, out, value(l, n));
        }
    }
    while (out->count < count && !l->failed) push(l, out, nil(l));
}

static uint32_t length(const Lower *l, uint32_t n)
{
    uint32_t count = 0;
    for (; n; n = NODE(n).next) ++count;
    return count;
}

static int same_variable(const Lower *l, uint32_t x, uint32_t y)
{
    const P8Ref *a = ref_of(l, x), *b = ref_of(l, y);
    return a->kind == b->kind && a->index == b->index;
}

static void assignment(Lower *l, uint32_t n)
{
    const uint32_t targets = NODE(n).a, count = length(l, targets);
    Place *places = calloc(count, sizeof *places);
    Vector values = { 0 };
    uint32_t i = 0;
    if (!places) {
        l->failed = 1;
        return;
    }
    for (uint32_t t = targets; t && !l->failed; t = NODE(t).next) places[i++] = place(l, t);
    /* A table or key named by a variable that a later target assigns is read
     * now, before the expressions. */
    i = 0;
    for (uint32_t t = targets; t && !l->failed; t = NODE(t).next, ++i) {
        if (NODE(t).kind != P8N_INDEX) continue;
        const uint32_t table = unparenthesized(l, NODE(t).a);
        const uint32_t key = unparenthesized(l, NODE(t).b);
        int table_clash = 0, key_clash = 0;
        for (uint32_t u = NODE(t).next; u; u = NODE(u).next) {
            if (NODE(u).kind != P8N_NAME || ref_of(l, u)->global) continue;
            if (NODE(table).kind == P8N_NAME && !ref_of(l, table)->global &&
                same_variable(l, table, u))
                table_clash = 1;
            if (NODE(key).kind == P8N_NAME && !ref_of(l, key)->global &&
                ref_of(l, u)->kind == P8R_LOCAL && same_variable(l, key, u))
                key_clash = 1;
        }
        if (table_clash) places[i].object = ready(load(l, places[i].object));
        if (key_clash) places[i].key = ready(load(l, places[i].key));
    }
    spread(l, NODE(n).b, count, &values);
    /* stores go from the last target to the first */
    for (i = count; i-- && !l->failed;) write_place(l, &places[i], values.item[i]);
    free(values.item);
    free(places);
}

static void compound(Lower *l, uint32_t n)
{
    const uint32_t target = NODE(n).a;
    const int concat = NODE(n).op == P8T_CONCAT;
    const Place p = place(l, target);
    Operand left;
    if (p.name) {
        const P8Ref *ref = ref_of(l, p.name);
        if (!concat && ref->kind == P8R_LOCAL) left = variable(l, ref);
        else left = ready(load(l, variable(l, ref)));
    } else {
        left = ready(read_place(l, &p));
    }
    const uint32_t right = value(l, NODE(n).b);
    const uint32_t result = emit(l, P8I_BINARY, load(l, left), right, 0);
    if (result) INS(result).sub = NODE(n).op;
    write_place(l, &p, result);
}

static void loop_end(Lower *l, uint32_t outer_breaks, uint32_t exit)
{
    l->breaks = outer_breaks;
    start(l, exit);
}

static void statement(Lower *l, uint32_t n)
{
    const P8Node *node = &NODE(n);
    const uint32_t outer = l->origin;
    l->origin = n;
    switch (node->kind) {
    case P8N_LOCAL: {
        Vector values = { 0 };
        const uint32_t count = length(l, node->a);
        spread(l, node->b, count, &values);
        uint32_t i = 0;
        for (uint32_t name = node->a; name && !l->failed; name = NODE(name).next)
            declare(l, name, values.item[i++]);
        free(values.item);
        break;
    }
    case P8N_LOCAL_FUNCTION: {
        const uint32_t symbol = ref_of(l, node->a)->index;
        if (captured(l, symbol)) {
            /* the function may capture itself */
            declare(l, node->a, nil(l));
            const uint32_t made = closure(l, node->b);
            emit(l, P8I_SAVE, l->cell[symbol], made, 0);
        } else {
            declare(l, node->a, closure(l, node->b));
        }
        break;
    }
    case P8N_ASSIGN: assignment(l, n); break;
    case P8N_COMPOUND: compound(l, n); break;
    case P8N_CALL: case P8N_METHOD: tuple(l, n); break;
    case P8N_DO: lua_block(l, node->a); break;
    case P8N_IF: {
        const uint32_t join = new_block(l);
        const uint32_t condition = value(l, node->a);
        const uint32_t yes = new_block(l), no = new_block(l);
        branch(l, condition, yes, no);
        start(l, yes);
        lua_block(l, node->b);
        jump(l, join);
        start(l, no);
        if (node->c) lua_block(l, node->c);
        jump(l, join);
        start(l, join);
        break;
    }
    case P8N_WHILE: {
        const uint32_t head = new_block(l), body = new_block(l), exit = new_block(l);
        const uint32_t breaks = l->breaks;
        jump(l, head);
        l->current = head;
        const uint32_t condition = value(l, node->a);
        branch(l, condition, body, exit);
        start(l, body);
        l->breaks = exit;
        lua_block(l, node->b);
        jump(l, head);
        seal(l, head);
        loop_end(l, breaks, exit);
        break;
    }
    case P8N_REPEAT: {
        const uint32_t head = new_block(l), exit = new_block(l);
        const uint32_t breaks = l->breaks;
        jump(l, head);
        l->current = head;
        l->breaks = exit;
        /* the condition belongs to the scope of the body */
        Labels scope = { l->labels, NODE(node->a).a, l->label_blocks.count };
        for (uint32_t s = scope.list; s; s = NODE(s).next)
            if (NODE(s).kind == P8N_LABEL) push(l, &l->label_blocks, new_block(l));
        l->labels = &scope;
        for (uint32_t s = scope.list; s && !l->failed; s = NODE(s).next) statement(l, s);
        const uint32_t condition = value(l, node->b);
        l->labels = scope.outer;
        branch(l, condition, exit, head);
        seal(l, head);
        loop_end(l, breaks, exit);
        break;
    }
    case P8N_NUMERIC_FOR: {
        /* all three are evaluated before any is converted */
        const uint32_t raw_from = value(l, node->b);
        const uint32_t raw_limit = value(l, node->c);
        const uint32_t raw_step = node->e ? value(l, node->e) : constant(l, 0x10000);
        const uint32_t from = emit(l, P8I_FORNUM, raw_from, 0, 0);
        const uint32_t limit = emit(l, P8I_FORNUM, raw_limit, 0, 0);
        const uint32_t step = emit(l, P8I_FORNUM, raw_step, 0, 0);
        const uint32_t index = l->synthetic++;
        const uint32_t body = new_block(l), latch = new_block(l);
        const uint32_t again = new_block(l), exit = new_block(l);
        const uint32_t breaks = l->breaks;
        write_variable(l, index, l->current, from);
        branch(l, emit(l, P8I_FORTEST, from, limit, step), body, exit);
        /* the body is entered again from "again": sealed after it */
        l->current = body;
        const uint32_t current = read_variable(l, index, body);
        l->breaks = exit;
        declare(l, node->a, current);
        lua_block(l, node->d);
        jump(l, latch);
        start(l, latch);
        branch(l, emit(l, P8I_FORMORE, current, limit, step), again, exit);
        start(l, again);
        write_variable(l, index, again, emit(l, P8I_FORNEXT, current, step, 0));
        jump(l, body);
        seal(l, body);
        loop_end(l, breaks, exit);
        break;
    }
    case P8N_GENERIC_FOR: {
        Vector state = { 0 };
        spread(l, node->b, 3, &state);
        if (l->failed) {
            free(state.item);
            break;
        }
        const uint32_t iterator = state.item[0], context = state.item[1];
        const uint32_t control = l->synthetic++;
        const uint32_t head = new_block(l), body = new_block(l), exit = new_block(l);
        const uint32_t breaks = l->breaks;
        write_variable(l, control, l->current, state.item[2]);
        jump(l, head);
        l->current = head;
        Vector args = { 0 };
        push(l, &args, context);
        push(l, &args, read_variable(l, control, head));
        const uint32_t results = emit(l, P8I_CALL, iterator, 0, 0);
        arguments(l, results, &args, 0);
        const uint32_t key = emit(l, P8I_PICK, results, 0, 0);
        const uint32_t end = emit(l, P8I_BINARY, key, nil(l), 0);
        if (end) INS(end).sub = P8T_EQ;
        branch(l, end, exit, body);
        start(l, body);
        l->breaks = exit;
        write_variable(l, control, body, key);
        uint32_t i = 0;
        for (uint32_t name = node->a; name && !l->failed; name = NODE(name).next, ++i)
            declare(l, name, i ? emit(l, P8I_PICK, results, i, 0) : key);
        lua_block(l, node->d);
        jump(l, head);
        seal(l, head);
        loop_end(l, breaks, exit);
        free(args.item);
        free(state.item);
        break;
    }
    case P8N_RETURN: {
        Vector values = { 0 };
        const int open = list(l, node->a, &values);
        const uint32_t made = emit(l, P8I_RETURN, 0, 0, 0);
        arguments(l, made, &values, open);
        if (open && values.count == 1 && !l->failed && INS(values.item[0]).op == P8I_CALL)
            INS(values.item[0]).flags |= P8I_TAIL;
        l->block[l->current].closed = 1;
        free(values.item);
        dead(l);
        break;
    }
    case P8N_BREAK:
        jump(l, l->breaks);
        dead(l);
        break;
    case P8N_GOTO:
        jump(l, label_block(l, n));
        dead(l);
        break;
    case P8N_LABEL: {
        const uint32_t block = label_block(l, n);
        jump(l, block);
        /* later gotos may still reach it: sealed at the end of the function */
        l->current = block;
        break;
    }
    default:
        l->failed = 1;
        break;
    }
    l->origin = outer;
}

static void function_body(Lower *l, uint32_t index)
{
    const P8Function *f = &l->scopes->function[index];
    const P8Node *node = &NODE(f->node);
    const uint32_t first = l->ir->blocks;
    l->function = index;
    l->origin = f->node;
    l->labels = NULL;
    l->breaks = 0;
    l->label_blocks.count = 0;
    start(l, new_block(l));

    uint32_t params = 0;
    for (uint32_t p = node->a; p && !l->failed; p = NODE(p).next)
        declare(l, p, emit(l, P8I_PARAM, params++, 0, 0));
    statements(l, NODE(node->b).a);
    if (!l->failed) {
        emit(l, P8I_RETURN, 0, 0, 0);
        l->block[l->current].closed = 1;
        for (uint32_t b = first; b < l->ir->blocks; ++b) seal(l, b);
    }

    P8IrFunction *out = &l->ir->function[index];
    out->first_block = first;
    out->blocks = l->ir->blocks - first;
    out->params = params;
    out->upvalues = f->upvalues;
    out->vararg = (node->flags & P8F_VARARG) != 0;
}

/* ---- passes over the finished graph ---- */

int p8_ir_effects(const P8Ins *ins)
{
    static const uint8_t effects[P8I_COUNT] = {
#define P8_IR_EFFECTS(id, e) e,
        P8_IR_OPS(P8_IR_EFFECTS)
#undef P8_IR_EFFECTS
    };
    if (ins->op == P8I_UNARY && ins->sub == P8T_NOT) return 0;
    return effects[ins->op];
}

/* Which of a, b, c name values, as bits 0 to 2. */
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

static uint32_t resolve(const Lower *l, uint32_t value)
{
    while (l->replaced[value]) value = l->replaced[value];
    return value;
}

static void successors(const P8Ins *last, uint32_t out[2])
{
    out[0] = out[1] = UINT32_MAX;
    if (last->op == P8I_JUMP) {
        out[0] = last->a;
    } else if (last->op == P8I_BRANCH) {
        out[0] = last->b;
        out[1] = last->c;
    }
}

/* Empty the blocks no path reaches, and drop their edges. */
static void prune(Lower *l, uint8_t *reached)
{
    P8Ir *ir = l->ir;
    uint32_t *stack = malloc(ir->blocks * sizeof *stack);
    if (!stack) {
        l->failed = 1;
        return;
    }
    for (uint32_t f = 0; f < ir->functions; ++f) {
        uint32_t depth = 0;
        stack[depth++] = ir->function[f].first_block;
        reached[stack[0]] = 1;
        while (depth) {
            uint32_t next[2];
            successors(&ir->ins[l->block[stack[--depth]].last], next);
            for (int i = 0; i < 2; ++i) {
                if (next[i] == UINT32_MAX || reached[next[i]]) continue;
                reached[next[i]] = 1;
                stack[depth++] = next[i];
            }
        }
    }
    free(stack);
    for (uint32_t b = 0; b < ir->blocks; ++b) {
        Block *block = &l->block[b];
        uint32_t kept = 0;
        if (!reached[b]) {
            block->first = block->last = block->phis = block->preds.count = 0;
            continue;
        }
        for (uint32_t i = 0; i < block->preds.count; ++i) {
            if (!reached[block->preds.item[i]]) continue;
            for (uint32_t p = block->phis; p; p = ir->ins[p].next)
                l->extra.item[ir->ins[p].args + kept] = l->extra.item[ir->ins[p].args + i];
            block->preds.item[kept++] = block->preds.item[i];
        }
        block->preds.count = kept;
        for (uint32_t p = block->phis; p; p = ir->ins[p].next) ir->ins[p].nargs = kept;
    }
}

/* A phi of one value besides itself is that value. */
static void trivial_phis(Lower *l)
{
    P8Ir *ir = l->ir;
    for (int changed = 1; changed;) {
        changed = 0;
        for (uint32_t b = 0; b < ir->blocks; ++b) {
            for (uint32_t p = l->block[b].phis; p; p = ir->ins[p].next) {
                if (l->replaced[p]) continue;
                uint32_t same = 0;
                uint32_t i = 0;
                for (; i < ir->ins[p].nargs; ++i) {
                    const uint32_t value = resolve(l, l->extra.item[ir->ins[p].args + i]);
                    if (value == p || value == same) continue;
                    if (same) break;
                    same = value;
                }
                if (i == ir->ins[p].nargs && same) {
                    l->replaced[p] = same;
                    changed = 1;
                }
            }
        }
    }
    for (uint32_t n = 1; n < ir->instructions; ++n) {
        P8Ins *ins = &ir->ins[n];
        const unsigned named = operands(ins->op);
        if (named & 1) ins->a = resolve(l, ins->a);
        if (named & 2) ins->b = resolve(l, ins->b);
        if (named & 4) ins->c = resolve(l, ins->c);
        for (uint32_t i = 0; i < ins->nargs; ++i)
            l->extra.item[ins->args + i] = resolve(l, l->extra.item[ins->args + i]);
    }
}

/* Unlink the phis that were replaced or that no instruction needs. */
static void dead_phis(Lower *l)
{
    P8Ir *ir = l->ir;
    uint8_t *used = calloc(ir->instructions, 1);
    Vector work = { 0 };
    if (!used) {
        l->failed = 1;
        return;
    }
#define USE(v) do { const uint32_t v_ = (v); if (!used[v_]) { used[v_] = 1; \
        if (ir->ins[v_].op == P8I_PHI) push(l, &work, v_); } } while (0)
    for (uint32_t b = 0; b < ir->blocks; ++b) {
        for (uint32_t n = l->block[b].first; n; n = ir->ins[n].next) {
            const P8Ins *ins = &ir->ins[n];
            const unsigned named = operands(ins->op);
            if (named & 1) USE(ins->a);
            if (named & 2) USE(ins->b);
            if (named & 4) USE(ins->c);
            for (uint32_t i = 0; i < ins->nargs; ++i) USE(l->extra.item[ins->args + i]);
        }
    }
    while (work.count && !l->failed) {
        const uint32_t p = work.item[--work.count];
        for (uint32_t i = 0; i < ir->ins[p].nargs; ++i) USE(l->extra.item[ir->ins[p].args + i]);
    }
#undef USE
    for (uint32_t b = 0; b < ir->blocks; ++b) {
        uint32_t *link = &l->block[b].phis;
        while (*link) {
            if (used[*link] && !l->replaced[*link]) link = &ir->ins[*link].next;
            else *link = ir->ins[*link].next;
        }
    }
    free(work.item);
    free(used);
}

#define SET(bits, i) ((bits)[(i) >> 6] |= (uint64_t)1 << ((i) & 63))
#define CLEAR(bits, i) ((bits)[(i) >> 6] &= ~((uint64_t)1 << ((i) & 63)))
#define HAS(bits, i) ((bits)[(i) >> 6] >> ((i) & 63) & 1)

static void uses(const Lower *l, const P8Ins *ins, const uint32_t *number, uint64_t *live)
{
    const unsigned named = operands(ins->op);
    if (named & 1) SET(live, number[ins->a]);
    if (named & 2) SET(live, number[ins->b]);
    if (named & 4) SET(live, number[ins->c]);
    for (uint32_t i = 0; i < ins->nargs; ++i) SET(live, number[l->extra.item[ins->args + i]]);
}

/* What is live after each call or allocation of one function. */
static void liveness(Lower *l, const P8IrFunction *f, uint32_t *number)
{
    P8Ir *ir = l->ir;
    Vector values = { 0 }, code = { 0 };
    for (uint32_t b = f->first_block; b < f->first_block + f->blocks; ++b) {
        for (uint32_t p = l->block[b].phis; p; p = ir->ins[p].next) {
            number[p] = values.count;
            push(l, &values, p);
        }
        for (uint32_t n = l->block[b].first; n; n = ir->ins[n].next) {
            number[n] = values.count;
            push(l, &values, n);
        }
    }
    const size_t words = values.count / 64 + 1;
    uint64_t *in = calloc(words * f->blocks, sizeof *in);
    uint64_t *live = malloc(words * sizeof *live);
    if (!in || !live) l->failed = 1;

    for (int changed = 1, final = 0; !l->failed && (changed || final < 1);) {
        if (!changed) final = 1; /* one more pass records the sets */
        changed = 0;
        for (uint32_t at = f->blocks; at--;) {
            const uint32_t b = f->first_block + at;
            const Block *block = &l->block[b];
            if (!block->last) continue;
            uint32_t next[2];
            memset(live, 0, words * sizeof *live);
            successors(&ir->ins[block->last], next);
            for (int i = 0; i < 2; ++i) {
                if (next[i] == UINT32_MAX) continue;
                const Block *to = &l->block[next[i]];
                for (size_t w = 0; w < words; ++w)
                    live[w] |= in[words * (next[i] - f->first_block) + w];
                for (uint32_t p = to->phis; p; p = ir->ins[p].next) CLEAR(live, number[p]);
                for (uint32_t k = 0; k < to->preds.count; ++k) {
                    if (to->preds.item[k] != b) continue;
                    for (uint32_t p = to->phis; p; p = ir->ins[p].next)
                        SET(live, number[l->extra.item[ir->ins[p].args + k]]);
                }
            }
            code.count = 0;
            for (uint32_t n = block->first; n; n = ir->ins[n].next) push(l, &code, n);
            for (uint32_t i = code.count; i--;) {
                P8Ins *ins = &ir->ins[code.item[i]];
                CLEAR(live, number[code.item[i]]);
                if (final && (p8_ir_effects(ins) & (P8E_CALL | P8E_ALLOC))) {
                    ins->live = l->extra.count;
                    for (uint32_t v = 0; v < values.count; ++v)
                        if (HAS(live, v)) push(l, &l->extra, values.item[v]);
                    ins->nlive = l->extra.count - ins->live;
                }
                uses(l, ins, number, live);
            }
            /* a phi's own value is defined on entry */
            for (uint32_t p = block->phis; p; p = ir->ins[p].next) CLEAR(live, number[p]);
            if (memcmp(live, in + words * at, words * sizeof *live)) {
                memcpy(in + words * at, live, words * sizeof *live);
                changed = 1;
            }
        }
        if (final) break;
    }
    free(live);
    free(in);
    free(values.item);
    free(code.item);
}

static void finish(Lower *l)
{
    P8Ir *ir = l->ir;
    uint8_t *reached = calloc(ir->blocks, 1);
    uint32_t *number = calloc(ir->instructions, sizeof *number);
    if (!reached || !number) l->failed = 1;
    if (!l->failed) prune(l, reached);
    if (!l->failed) trivial_phis(l);
    if (!l->failed) dead_phis(l);
    for (uint32_t f = 0; f < ir->functions && !l->failed; ++f)
        liveness(l, &ir->function[f], number);
    free(reached);
    free(number);
    ir->block = calloc(ir->blocks, sizeof *ir->block);
    if (!ir->block) {
        l->failed = 1;
        return;
    }
    for (uint32_t b = 0; b < ir->blocks; ++b) {
        const Block *from = &l->block[b];
        P8Block *to = &ir->block[b];
        to->function = from->function;
        to->phis = from->phis;
        to->first = from->first;
        to->last = from->last;
        to->preds = l->extra.count;
        to->npreds = from->preds.count;
        for (uint32_t i = 0; i < from->preds.count; ++i) push(l, &l->extra, from->preds.item[i]);
    }
}

int p8_lower(const P8Tree *tree, const P8Scopes *scopes, P8Ir *out)
{
    Lower lower = { 0 }, *l = &lower;
    memset(out, 0, sizeof *out);
    l->tree = tree;
    l->scopes = scopes;
    l->ir = out;
    l->ins_capacity = l->block_capacity = 256;
    out->ins = calloc(l->ins_capacity, sizeof *out->ins);
    out->functions = scopes->functions;
    out->function = calloc(scopes->functions, sizeof *out->function);
    out->instructions = 1;
    l->block = malloc(l->block_capacity * sizeof *l->block);
    l->replaced = calloc(l->ins_capacity, sizeof *l->replaced);
    l->cell = calloc(scopes->symbols, sizeof *l->cell);
    l->function_of = calloc(tree->count, sizeof *l->function_of);
    l->synthetic = scopes->symbols;
    if (!out->ins || !out->function || !l->block || !l->replaced || !l->cell || !l->function_of) {
        l->failed = 1;
    } else {
        for (uint32_t i = 0; i < scopes->functions; ++i)
            l->function_of[scopes->function[i].node] = i;
        for (uint32_t i = 0; i < scopes->functions && !l->failed; ++i) function_body(l, i);
        if (!l->failed) finish(l);
    }
    for (uint32_t b = 0; l->block && b < out->blocks; ++b) {
        free(l->block[b].preds.item);
        free(l->block[b].incomplete.item);
        free(l->block[b].vars);
    }
    free(l->block);
    free(l->replaced);
    free(l->cell);
    free(l->function_of);
    free(l->label_blocks.item);
    if (l->failed) {
        free(l->extra.item);
        p8_ir_free(out);
        return 1;
    }
    out->extra = l->extra.item;
    out->extras = l->extra.count;
    return 0;
}

void p8_ir_free(P8Ir *ir)
{
    free(ir->ins);
    free(ir->block);
    free(ir->function);
    free(ir->extra);
    memset(ir, 0, sizeof *ir);
}
