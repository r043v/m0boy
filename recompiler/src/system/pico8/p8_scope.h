#ifndef M0_P8_SCOPE_H
#define M0_P8_SCOPE_H
#include "p8_parse.h"

/* Binds every name of a syntax tree: local variable, upvalue or field of the
 * "_ENV" in scope. */

enum {
    P8V_CAPTURED = 1, /* used by a nested function: lives in a shared cell */
    P8V_ASSIGNED = 2, /* assigned after its declaration */
    P8V_IN_LOOP = 4   /* declared in a loop of its function: new at each turn */
};

typedef struct {
    uint32_t node;     /* declaring NAME node, 0 for the implicit "_ENV" */
    uint32_t function; /* index of the declaring function */
    uint8_t flags;
} P8Symbol;

typedef struct {
    uint32_t symbol;   /* variable captured */
    uint32_t from;     /* index in the parent: local symbol or upvalue */
    uint8_t from_local;
} P8Upvalue;

typedef struct {
    uint32_t node;     /* FUNCTION node */
    uint32_t parent;   /* function index; the main chunk is 0 */
    uint32_t first_upvalue, upvalues;
} P8Function;

enum { P8R_NONE, P8R_LOCAL, P8R_UPVALUE };

typedef struct {
    uint8_t kind, global;
    /* symbol (P8R_LOCAL) or upvalue number of the function (P8R_UPVALUE); for a
     * global, that of the "_ENV" to index with the name */
    uint32_t index;
} P8Ref;

typedef struct {
    P8Ref *ref;            /* by node; set for NAME uses and declarations */
    P8Symbol *symbol;
    P8Function *function;  /* in source order of their opening */
    P8Upvalue *upvalue;    /* grouped by function */
    uint32_t symbols, functions, upvalues;
} P8Scopes;

/* Zero on success, nonzero when out of memory; nothing is then left allocated. */
int p8_resolve(const P8Tree *tree, P8Scopes *out);
void p8_scopes_free(P8Scopes *scopes);

#endif
