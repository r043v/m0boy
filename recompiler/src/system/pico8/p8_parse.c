#include "p8_parse.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Recursion limit on nested constructs, against stack exhaustion. */
enum { MAX_DEPTH = 200 };
/* Synthetic token kind: a line end that closes a short form. */
enum { NEWLINE = P8T_COUNT };

typedef struct Function {
    int vararg, loops;
} Function;

typedef struct {
    const P8Token *token;
    size_t at;
    P8Tree *tree;
    uint32_t capacity, print_name, self_name;
    P8Error *err;
    Function *function;
    int line_mode; /* inside a short form or the arguments of "?" */
    int depth, failed;
} Parser;

static uint32_t expression(Parser *p);
static uint32_t statement_list(Parser *p);

static const P8Token *token(const Parser *p) { return &p->token[p->at]; }

static int kind(const Parser *p)
{
    const P8Token *t = token(p);
    if (p->line_mode && (t->flags & P8T_LINE_BEFORE)) return NEWLINE;
    return t->kind;
}

static void fail_at(Parser *p, uint32_t line, uint32_t col, const char *message)
{
    if (p->failed) return;
    p->failed = 1;
    p->err->line = line;
    p->err->col = col;
    snprintf(p->err->message, sizeof p->err->message, "%s", message);
}

static void fail(Parser *p, const char *message)
{
    const P8Token *t = token(p);
    char text[96];
    if (kind(p) == NEWLINE) snprintf(text, sizeof text, "%s before end of line", message);
    else if (t->kind == P8T_EOF) snprintf(text, sizeof text, "%s at end of file", message);
    else snprintf(text, sizeof text, "%s near \"%s\"", message, p8_kind_name(t->kind));
    fail_at(p, t->line, t->col, text);
}

/* After a failure the parser sees the end of the file and unwinds. */
static void advance(Parser *p)
{
    if (token(p)->kind != P8T_EOF) ++p->at;
}

static int accept(Parser *p, int k)
{
    if (p->failed || kind(p) != k) return 0;
    advance(p);
    return 1;
}

static void expect(Parser *p, int k)
{
    if (!accept(p, k)) {
        char text[64];
        snprintf(text, sizeof text, "\"%s\" expected", p8_kind_name(k));
        fail(p, text);
    }
}

/* Node 0 absorbs the writes made after an allocation failure. */
static uint32_t node(Parser *p, int type, uint32_t line, uint32_t col)
{
    P8Tree *t = p->tree;
    if (t->count == p->capacity) {
        const uint32_t capacity = p->capacity * 2;
        P8Node *grown = capacity < 1u << 24
            ? realloc(t->node, capacity * sizeof *grown) : NULL;
        if (!grown) {
            fail_at(p, line, col, "source too large");
            return 0;
        }
        t->node = grown;
        p->capacity = capacity;
    }
    P8Node *n = &t->node[t->count];
    memset(n, 0, sizeof *n);
    n->kind = (uint8_t)type;
    n->line = line;
    n->col = col;
    return t->count++;
}

static uint32_t here(Parser *p, int type)
{
    return node(p, type, token(p)->line, token(p)->col);
}

#define N(i) (p->tree->node[i])

typedef struct { uint32_t head, tail; } List;

static void append(Parser *p, List *list, uint32_t item)
{
    if (!item) return;
    if (list->tail) N(list->tail).next = item;
    else list->head = item;
    list->tail = item;
}

static uint32_t named(Parser *p, int type, uint32_t offset, uint32_t size,
                      uint32_t line, uint32_t col)
{
    const uint32_t n = node(p, type, line, col);
    N(n).value = offset;
    N(n).size = size;
    return n;
}

/* A name token turned into a node of the given type. */
static uint32_t name(Parser *p, int type)
{
    const P8Token *t = token(p);
    if (kind(p) != P8T_NAME) {
        fail(p, "name expected");
        return 0;
    }
    const uint32_t n = named(p, type, t->value, t->size, t->line, t->col);
    advance(p);
    return n;
}

static int enter(Parser *p)
{
    if (++p->depth <= MAX_DEPTH) return 1;
    fail(p, "too many nested constructs");
    return 0;
}

static int block_follow(Parser *p)
{
    const int k = kind(p);
    return p->failed || k == P8T_EOF || k == NEWLINE || k == P8T_END ||
           k == P8T_ELSE || k == P8T_ELSEIF || k == P8T_UNTIL;
}

static uint32_t block(Parser *p)
{
    const uint32_t n = here(p, P8N_BLOCK);
    const uint32_t list = statement_list(p);
    N(n).a = list;
    return n;
}

static uint32_t expression_list(Parser *p)
{
    List list = { 0, 0 };
    do append(p, &list, expression(p));
    while (accept(p, P8T_COMMA));
    return list.head;
}

static uint32_t table(Parser *p)
{
    const uint32_t n = here(p, P8N_TABLE);
    List list = { 0, 0 };
    expect(p, P8T_LBRACE);
    while (!p->failed && kind(p) != P8T_RBRACE) {
        const uint32_t field = here(p, P8N_FIELD);
        uint32_t key = 0, value;
        if (accept(p, P8T_LBRACKET)) {
            key = expression(p);
            expect(p, P8T_RBRACKET);
            expect(p, P8T_ASSIGN);
        } else if (kind(p) == P8T_NAME && p->token[p->at + 1].kind == P8T_ASSIGN) {
            key = name(p, P8N_STRING);
            expect(p, P8T_ASSIGN);
        }
        value = expression(p);
        N(field).a = key;
        N(field).b = value;
        append(p, &list, field);
        if (!accept(p, P8T_COMMA) && !accept(p, P8T_SEMI)) break;
    }
    expect(p, P8T_RBRACE);
    N(n).a = list.head;
    return n;
}

/* Parameters and body, after "function" and the name. */
static uint32_t function_body(Parser *p, int method, uint32_t line, uint32_t col)
{
    const uint32_t n = node(p, P8N_FUNCTION, line, col);
    Function function = { 0, 0 }, *outer = p->function;
    List params = { 0, 0 };
    p->function = &function;
    if (method) {
        append(p, &params, named(p, P8N_NAME, p->self_name, 4, line, col));
        N(n).flags |= P8F_METHOD;
    }
    expect(p, P8T_LPAREN);
    if (!p->failed && kind(p) != P8T_RPAREN) {
        do {
            if (accept(p, P8T_DOTS)) {
                function.vararg = 1;
                N(n).flags |= P8F_VARARG;
                break;
            }
            append(p, &params, name(p, P8N_NAME));
        } while (accept(p, P8T_COMMA));
    }
    expect(p, P8T_RPAREN);
    {
        const uint32_t body = block(p);
        N(n).a = params.head;
        N(n).b = body;
    }
    expect(p, P8T_END);
    p->function = outer;
    return n;
}

static uint32_t primary(Parser *p)
{
    const P8Token *t = token(p);
    if (kind(p) == P8T_NAME) return name(p, P8N_NAME);
    if (kind(p) == P8T_LPAREN) {
        const uint32_t n = here(p, P8N_PAREN);
        advance(p);
        const uint32_t inner = expression(p);
        N(n).a = inner;
        if (!p->failed && !accept(p, P8T_RPAREN)) fail_at(p, t->line, t->col, "unclosed \"(\"");
        return n;
    }
    fail(p, "unexpected symbol");
    return 0;
}

static uint32_t call_arguments(Parser *p)
{
    if (kind(p) == P8T_STRING) {
        const P8Token *t = token(p);
        const uint32_t n = named(p, P8N_STRING, t->value, t->size, t->line, t->col);
        advance(p);
        return n;
    }
    if (kind(p) == P8T_LBRACE) return table(p);
    uint32_t list = 0;
    expect(p, P8T_LPAREN);
    if (!p->failed && kind(p) != P8T_RPAREN) list = expression_list(p);
    expect(p, P8T_RPAREN);
    return list;
}

/* A primary followed by fields, indexes and calls. */
static uint32_t suffixed(Parser *p)
{
    uint32_t e = primary(p);
    for (int links = 0; !p->failed; ++links) {
        const P8Token *t = token(p);
        uint32_t n;
        switch (kind(p)) {
        case P8T_DOT: {
            n = here(p, P8N_INDEX);
            advance(p);
            const uint32_t key = name(p, P8N_STRING);
            N(n).b = key;
            break;
        }
        case P8T_LBRACKET: {
            n = here(p, P8N_INDEX);
            advance(p);
            const uint32_t key = expression(p);
            expect(p, P8T_RBRACKET);
            N(n).b = key;
            break;
        }
        case P8T_COLON: {
            advance(p);
            n = name(p, P8N_METHOD);
            const uint32_t args = call_arguments(p);
            N(n).b = args;
            break;
        }
        case P8T_LPAREN: case P8T_STRING: case P8T_LBRACE: {
            n = node(p, P8N_CALL, t->line, t->col);
            const uint32_t args = call_arguments(p);
            N(n).b = args;
            break;
        }
        default:
            return e;
        }
        /* later passes recurse on these chains */
        if (links > 4 * MAX_DEPTH) fail(p, "expression chain too long");
        N(n).a = e;
        e = n;
    }
    return e;
}

static uint32_t simple(Parser *p)
{
    const P8Token *t = token(p);
    uint32_t n;
    switch (kind(p)) {
    case P8T_NUMBER:
        n = here(p, P8N_NUMBER);
        N(n).value = t->value;
        break;
    case P8T_STRING:
        n = named(p, P8N_STRING, t->value, t->size, t->line, t->col);
        break;
    case P8T_NIL: n = here(p, P8N_NIL); break;
    case P8T_TRUE: n = here(p, P8N_TRUE); break;
    case P8T_FALSE: n = here(p, P8N_FALSE); break;
    case P8T_DOTS:
        if (!p->function->vararg) fail(p, "\"...\" outside a vararg function");
        n = here(p, P8N_VARARG);
        break;
    case P8T_LBRACE:
        return table(p);
    case P8T_FUNCTION:
        advance(p);
        return function_body(p, 0, t->line, t->col);
    default:
        return suffixed(p);
    }
    advance(p);
    return n;
}

/* Left and right binding powers; 0 for a token that is not a binary operator. */
static int binding(int k, int *right)
{
    int left;
    switch (k) {
    case P8T_OR: left = 1; break;
    case P8T_AND: left = 2; break;
    case P8T_EQ: case P8T_NE: case P8T_LT: case P8T_LE: case P8T_GT: case P8T_GE:
        left = 3; break;
    case P8T_BOR: left = 4; break;
    case P8T_XOR: left = 5; break;
    case P8T_BAND: left = 6; break;
    case P8T_SHL: case P8T_SHR: case P8T_LSHR: case P8T_ROTL: case P8T_ROTR:
        left = 7; break;
    case P8T_CONCAT: *right = 7; return 8;  /* right associative */
    case P8T_ADD: case P8T_SUB: left = 9; break;
    case P8T_MUL: case P8T_DIV: case P8T_IDIV: case P8T_MOD: left = 10; break;
    case P8T_POW: *right = 11; return 12;   /* right associative */
    default: return 0;
    }
    *right = left;
    return left;
}
enum { UNARY_POWER = 11 };

static int unary(int k)
{
    return k == P8T_NOT || k == P8T_SUB || k == P8T_LEN || k == P8T_BNOT ||
           k == P8T_MOD || k == P8T_PEEK || k == P8T_PEEK4;
}

/* Operators binding tighter than limit. */
static uint32_t subexpression(Parser *p, int limit)
{
    uint32_t e;
    int right = 0, power, links = 0;
    if (!enter(p)) return 0;
    if (unary(kind(p))) {
        e = here(p, P8N_UNARY);
        N(e).op = (uint8_t)kind(p);
        advance(p);
        const uint32_t operand = subexpression(p, UNARY_POWER);
        N(e).a = operand;
    } else {
        e = simple(p);
    }
    while (!p->failed && (power = binding(kind(p), &right)) > limit) {
        const uint32_t n = here(p, P8N_BINARY);
        N(n).op = (uint8_t)kind(p);
        advance(p);
        const uint32_t operand = subexpression(p, right);
        N(n).a = e;
        N(n).b = operand;
        e = n;
        if (++links > 4 * MAX_DEPTH) fail(p, "expression chain too long");
    }
    --p->depth;
    return e;
}

static uint32_t expression(Parser *p) { return subexpression(p, 0); }

/* Whether every token from first to the current one is on the line of the
 * token before first. */
static int same_line(const Parser *p, size_t first)
{
    for (size_t i = first; i <= p->at; ++i)
        if (p->token[i].flags & P8T_LINE_BEFORE) return 0;
    return 1;
}

/* A short form takes a parenthesized condition, possibly indexed, with the
 * body starting on the line of the keyword. */
static int short_form(const Parser *p, uint32_t condition, size_t first)
{
    const int type = N(condition).kind;
    return (type == P8N_PAREN || type == P8N_INDEX) &&
           p->token[first].kind == P8T_LPAREN &&
           token(p)->kind != P8T_EOF && same_line(p, first);
}

/* The parentheses of a short form belong to its syntax. */
static uint32_t bare(const Parser *p, uint32_t condition)
{
    return N(condition).kind == P8N_PAREN ? N(condition).a : condition;
}

static uint32_t short_block(Parser *p)
{
    ++p->line_mode;
    const uint32_t n = block(p);
    --p->line_mode;
    return n;
}

static uint32_t if_statement(Parser *p)
{
    const uint32_t n = here(p, P8N_IF);
    advance(p);
    const size_t first = p->at;
    uint32_t condition = expression(p);
    N(n).a = condition;
    if (p->failed) return n;
    if (kind(p) != P8T_THEN && kind(p) != P8T_DO && short_form(p, condition, first)) {
        N(n).flags |= P8F_SHORT;
        N(n).a = bare(p, condition);
        const uint32_t body = short_block(p);
        N(n).b = body;
        ++p->line_mode;
        if (accept(p, P8T_ELSE)) {
            const uint32_t other = block(p);
            N(n).c = other;
        }
        --p->line_mode;
        return n;
    }
    uint32_t last = n;
    for (int links = 0; !p->failed; ++links) {
        if (!accept(p, P8T_DO)) expect(p, P8T_THEN);
        const uint32_t body = block(p);
        N(last).b = body;
        if (kind(p) != P8T_ELSEIF) break;
        const uint32_t nested = here(p, P8N_IF);
        advance(p);
        condition = expression(p);
        N(nested).a = condition;
        const uint32_t wrap = node(p, P8N_BLOCK, N(nested).line, N(nested).col);
        N(wrap).a = nested;
        N(last).c = wrap;
        last = nested;
        if (links > 4 * MAX_DEPTH) fail(p, "too many \"elseif\"");
    }
    if (accept(p, P8T_ELSE)) {
        const uint32_t other = block(p);
        N(last).c = other;
    }
    expect(p, P8T_END);
    return n;
}

static uint32_t loop_block(Parser *p, int is_short)
{
    ++p->function->loops;
    const uint32_t body = is_short ? short_block(p) : block(p);
    --p->function->loops;
    return body;
}

static uint32_t while_statement(Parser *p)
{
    const uint32_t n = here(p, P8N_WHILE);
    advance(p);
    const size_t first = p->at;
    const uint32_t condition = expression(p);
    N(n).a = condition;
    if (p->failed) return n;
    if (kind(p) != P8T_DO && short_form(p, condition, first)) {
        N(n).flags |= P8F_SHORT;
        N(n).a = bare(p, condition);
        const uint32_t body = loop_block(p, 1);
        N(n).b = body;
        return n;
    }
    expect(p, P8T_DO);
    const uint32_t body = loop_block(p, 0);
    N(n).b = body;
    expect(p, P8T_END);
    return n;
}

static uint32_t for_statement(Parser *p)
{
    const uint32_t line = token(p)->line, col = token(p)->col;
    advance(p);
    const uint32_t first = name(p, P8N_NAME);
    uint32_t n;
    if (accept(p, P8T_ASSIGN)) {
        n = node(p, P8N_NUMERIC_FOR, line, col);
        const uint32_t start = expression(p);
        expect(p, P8T_COMMA);
        const uint32_t limit = expression(p);
        const uint32_t step = accept(p, P8T_COMMA) ? expression(p) : 0;
        N(n).a = first;
        N(n).b = start;
        N(n).c = limit;
        N(n).e = step;
    } else {
        n = node(p, P8N_GENERIC_FOR, line, col);
        List names = { 0, 0 };
        append(p, &names, first);
        while (accept(p, P8T_COMMA)) append(p, &names, name(p, P8N_NAME));
        expect(p, P8T_IN);
        const uint32_t values = expression_list(p);
        N(n).a = names.head;
        N(n).b = values;
    }
    expect(p, P8T_DO);
    const uint32_t body = loop_block(p, 0);
    N(n).d = body;
    expect(p, P8T_END);
    return n;
}

static uint32_t function_statement(Parser *p)
{
    const uint32_t n = here(p, P8N_ASSIGN);
    const uint32_t line = token(p)->line, col = token(p)->col;
    int method = 0;
    advance(p);
    uint32_t target = name(p, P8N_NAME);
    while (!p->failed && (kind(p) == P8T_DOT || kind(p) == P8T_COLON)) {
        const uint32_t index = here(p, P8N_INDEX);
        method = kind(p) == P8T_COLON;
        advance(p);
        const uint32_t key = name(p, P8N_STRING);
        N(index).a = target;
        N(index).b = key;
        target = index;
        if (method) break;
    }
    const uint32_t body = function_body(p, method, line, col);
    N(n).a = target;
    N(n).b = body;
    return n;
}

static uint32_t local_statement(Parser *p)
{
    const uint32_t line = token(p)->line, col = token(p)->col;
    advance(p);
    if (kind(p) == P8T_FUNCTION) {
        const uint32_t n = node(p, P8N_LOCAL_FUNCTION, line, col);
        advance(p);
        const uint32_t target = name(p, P8N_NAME);
        const uint32_t body = function_body(p, 0, line, col);
        N(n).a = target;
        N(n).b = body;
        return n;
    }
    const uint32_t n = node(p, P8N_LOCAL, line, col);
    List names = { 0, 0 };
    do append(p, &names, name(p, P8N_NAME));
    while (accept(p, P8T_COMMA));
    const uint32_t values = accept(p, P8T_ASSIGN) ? expression_list(p) : 0;
    N(n).a = names.head;
    N(n).b = values;
    return n;
}

/* "?a,b" is print(a,b) and ends its line. */
static uint32_t print_statement(Parser *p)
{
    const uint32_t line = token(p)->line, col = token(p)->col;
    advance(p);
    const uint32_t n = node(p, P8N_CALL, line, col);
    const uint32_t function = named(p, P8N_NAME, p->print_name, 5, line, col);
    uint32_t args = 0;
    ++p->line_mode;
    if (!p->failed && kind(p) != NEWLINE && kind(p) != P8T_EOF) args = expression_list(p);
    if (!p->failed && kind(p) != NEWLINE && kind(p) != P8T_EOF)
        fail(p, "end of line expected");
    --p->line_mode;
    N(n).a = function;
    N(n).b = args;
    N(n).flags = P8F_PRINT;
    return n;
}

static int compound_operator(int k)
{
    switch (k) {
    case P8T_ADD_SET: return P8T_ADD;
    case P8T_SUB_SET: return P8T_SUB;
    case P8T_MUL_SET: return P8T_MUL;
    case P8T_DIV_SET: return P8T_DIV;
    case P8T_IDIV_SET: return P8T_IDIV;
    case P8T_MOD_SET: return P8T_MOD;
    case P8T_POW_SET: return P8T_POW;
    case P8T_CONCAT_SET: return P8T_CONCAT;
    case P8T_OR_SET: return P8T_BOR;
    case P8T_AND_SET: return P8T_BAND;
    case P8T_XOR_SET: return P8T_XOR;
    case P8T_SHL_SET: return P8T_SHL;
    case P8T_SHR_SET: return P8T_SHR;
    case P8T_LSHR_SET: return P8T_LSHR;
    case P8T_ROTL_SET: return P8T_ROTL;
    case P8T_ROTR_SET: return P8T_ROTR;
    default: return 0;
    }
}

static void check_target(Parser *p, uint32_t e)
{
    if (!p->failed && N(e).kind != P8N_NAME && N(e).kind != P8N_INDEX)
        fail_at(p, N(e).line, N(e).col, "cannot assign to this expression");
}

static uint32_t expression_statement(Parser *p)
{
    const uint32_t line = token(p)->line, col = token(p)->col;
    const uint32_t first = suffixed(p);
    if (p->failed) return first;
    const int op = compound_operator(kind(p));
    if (op) {
        const uint32_t n = node(p, P8N_COMPOUND, line, col);
        check_target(p, first);
        advance(p);
        const uint32_t value = expression(p);
        N(n).op = (uint8_t)op;
        N(n).a = first;
        N(n).b = value;
        return n;
    }
    if (kind(p) != P8T_ASSIGN && kind(p) != P8T_COMMA) {
        if (N(first).kind != P8N_CALL && N(first).kind != P8N_METHOD)
            fail(p, "syntax error");
        return first;
    }
    const uint32_t n = node(p, P8N_ASSIGN, line, col);
    List targets = { 0, 0 };
    append(p, &targets, first);
    check_target(p, first);
    while (accept(p, P8T_COMMA)) {
        const uint32_t target = suffixed(p);
        check_target(p, target);
        append(p, &targets, target);
    }
    expect(p, P8T_ASSIGN);
    const uint32_t values = expression_list(p);
    N(n).a = targets.head;
    N(n).b = values;
    return n;
}

static uint32_t statement(Parser *p)
{
    const P8Token *t = token(p);
    uint32_t n;
    switch (kind(p)) {
    case P8T_IF: return if_statement(p);
    case P8T_WHILE: return while_statement(p);
    case P8T_FOR: return for_statement(p);
    case P8T_FUNCTION: return function_statement(p);
    case P8T_LOCAL: return local_statement(p);
    case P8T_PRINT: return print_statement(p);
    case P8T_DO: {
        n = here(p, P8N_DO);
        advance(p);
        const uint32_t body = block(p);
        N(n).a = body;
        expect(p, P8T_END);
        return n;
    }
    case P8T_REPEAT: {
        n = here(p, P8N_REPEAT);
        advance(p);
        const uint32_t body = loop_block(p, 0);
        expect(p, P8T_UNTIL);
        const uint32_t condition = expression(p);
        N(n).a = body;
        N(n).b = condition;
        return n;
    }
    case P8T_BREAK:
        if (!p->function->loops) fail(p, "\"break\" outside a loop");
        n = here(p, P8N_BREAK);
        advance(p);
        return n;
    case P8T_GOTO:
        advance(p);
        n = name(p, P8N_GOTO);
        N(n).line = t->line;
        N(n).col = t->col;
        return n;
    case P8T_LABEL: {
        advance(p);
        n = name(p, P8N_LABEL);
        expect(p, P8T_LABEL);
        return n;
    }
    default:
        return expression_statement(p);
    }
}

static uint32_t statement_list(Parser *p)
{
    List list = { 0, 0 };
    if (!enter(p)) return 0;
    while (!block_follow(p)) {
        if (accept(p, P8T_SEMI)) continue;
        if (kind(p) == P8T_RETURN) {
            const uint32_t n = here(p, P8N_RETURN);
            advance(p);
            if (!block_follow(p) && kind(p) != P8T_SEMI) {
                const uint32_t values = expression_list(p);
                N(n).a = values;
            }
            accept(p, P8T_SEMI);
            append(p, &list, n);
            if (!block_follow(p)) fail(p, "\"return\" must end its block");
            break;
        }
        append(p, &list, statement(p));
    }
    --p->depth;
    return list.head;
}

/* Labels and gotos: a goto sees the labels of its block and of the enclosing
 * blocks of the same function, and may not enter the scope of a local. */
typedef struct Labels {
    const struct Labels *outer;
    uint32_t list;
    uint32_t current; /* statement of this block that is being walked */
} Labels;

static int same_name(const Parser *p, uint32_t x, uint32_t y)
{
    return N(x).size == N(y).size &&
           !memcmp(p->tree->pool + N(x).value, p->tree->pool + N(y).value, N(x).size);
}

static void jumps_goto(Parser *p, uint32_t jump, const Labels *labels)
{
    for (const Labels *l = labels; l; l = l->outer) {
        int forward = 0, local = 0;
        for (uint32_t s = l->list; s; s = N(s).next) {
            if (N(s).kind == P8N_LABEL && same_name(p, s, jump)) {
                /* labels closing a block are outside the scope of its locals */
                uint32_t rest = s;
                while (rest && N(rest).kind == P8N_LABEL) rest = N(rest).next;
                if (local && rest)
                    fail_at(p, N(jump).line, N(jump).col,
                            "\"goto\" enters the scope of a local");
                return;
            }
            if (forward && (N(s).kind == P8N_LOCAL || N(s).kind == P8N_LOCAL_FUNCTION))
                local = 1;
            if (s == l->current) forward = 1;
        }
    }
    fail_at(p, N(jump).line, N(jump).col, "no visible label for \"goto\"");
}

static void jumps(Parser *p, uint32_t n, const Labels *labels);

static void jumps_list(Parser *p, uint32_t n, const Labels *labels)
{
    for (; n && !p->failed; n = N(n).next) jumps(p, n, labels);
}

static void jumps(Parser *p, uint32_t n, const Labels *labels)
{
    const P8Node *at = &N(n);
    if (at->kind == P8N_GOTO) {
        jumps_goto(p, n, labels);
    } else if (at->kind == P8N_BLOCK) {
        Labels inner = { labels, at->a, 0 };
        for (uint32_t s = at->a; s && !p->failed; s = N(s).next) {
            if (N(s).kind == P8N_LABEL)
                for (uint32_t t = N(s).next; t; t = N(t).next)
                    if (N(t).kind == P8N_LABEL && same_name(p, s, t))
                        fail_at(p, N(t).line, N(t).col, "label already defined");
            inner.current = s;
            jumps(p, s, &inner);
        }
    } else if (at->kind == P8N_FUNCTION) {
        jumps(p, at->b, NULL);
    } else {
        jumps_list(p, at->a, labels);
        jumps_list(p, at->b, labels);
        jumps_list(p, at->c, labels);
        jumps_list(p, at->d, labels);
        jumps_list(p, at->e, labels);
    }
}

int p8_parse(const char *source, size_t length, P8Tree *out, P8Error *err)
{
    P8Tokens tokens;
    memset(out, 0, sizeof *out);
    if (p8_lex(source, length, &tokens, err)) return 1;

    /* The tree keeps the decoded names, plus the two it makes up. */
    size_t used = 0;
    for (size_t i = 0; i < tokens.count; ++i) {
        const P8Token *t = &tokens.token[i];
        if ((t->kind == P8T_NAME || t->kind == P8T_STRING) &&
            used < (size_t)t->value + t->size + 1)
            used = (size_t)t->value + t->size + 1;
    }
    Parser parser = { 0 }, *p = &parser;
    Function chunk = { 1, 0 };
    p->token = tokens.token;
    p->tree = out;
    p->err = err;
    p->function = &chunk;
    p->capacity = 256;
    out->node = malloc(p->capacity * sizeof *out->node);
    out->pool = malloc(used + sizeof "print\0self");
    if (!out->node || !out->pool) {
        fail_at(p, 1, 1, "out of memory");
    } else {
        if (used) memcpy(out->pool, tokens.pool, used);
        memcpy(out->pool + used, "print\0self", sizeof "print\0self");
        p->print_name = (uint32_t)used;
        p->self_name = (uint32_t)used + 6;
        memset(out->node, 0, sizeof *out->node);
        out->count = 1;

        const uint32_t root = node(p, P8N_FUNCTION, 1, 1);
        const uint32_t body = block(p);
        N(root).flags = P8F_VARARG;
        N(root).b = body;
        out->root = root;
        if (!p->failed && kind(p) != P8T_EOF) fail(p, "unexpected symbol");
        if (!p->failed) jumps(p, root, NULL);
    }
    p8_tokens_free(&tokens);
    if (!p->failed) return 0;
    p8_tree_free(out);
    return 1;
}

void p8_tree_free(P8Tree *tree)
{
    free(tree->node);
    free(tree->pool);
    memset(tree, 0, sizeof *tree);
}
