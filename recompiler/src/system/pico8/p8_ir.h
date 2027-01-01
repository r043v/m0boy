#ifndef M0_P8_IR_H
#define M0_P8_IR_H
#include <stdio.h>
#include "p8_scope.h"

/* Intermediate representation of a PICO-8 program: per function, basic blocks
 * of instructions that each define at most one value (the instruction index).
 * Variables no closure captures are in SSA form; captured ones are cells. */

/* name, effects.
 * Numeric loop: the first turn only needs the index within the limit, a later
 * one also needs index + step not to overflow. With a zero step the loop goes
 * on while the start is not below the limit. */
#define P8_IR_OPS(X) \
    X(NONE, 0) \
    X(NIL, 0) X(TRUE, 0) X(FALSE, 0) \
    X(NUMBER, 0)    /* a: 16.16 bits */ \
    X(STRING, 0)    /* a: node holding the text */ \
    X(PARAM, 0)     /* a: index */ \
    X(VARARG, P8E_ALLOC) /* tuple of the extra arguments */ \
    X(PHI, 0)       /* args: one value per predecessor of the block */ \
    X(UNARY, P8E_CALL | P8E_ERROR | P8E_ALLOC) /* sub: token; a */ \
    X(BINARY, P8E_CALL | P8E_ERROR | P8E_ALLOC) /* sub: token; a, b */ \
    X(NEWTABLE, P8E_ALLOC) \
    X(INDEX, P8E_READ | P8E_CALL | P8E_ERROR) /* a[b] */ \
    X(STORE, P8E_WRITE | P8E_CALL | P8E_ERROR | P8E_ALLOC) /* a[b] = c */ \
    X(SETLIST, P8E_WRITE | P8E_ALLOC) /* a: table, b: first key; args */ \
    X(CALL, P8E_READ | P8E_WRITE | P8E_CALL | P8E_ERROR | P8E_ALLOC) \
                    /* a: callee; args; the value is the tuple of results */ \
    X(PICK, 0)      /* value b (from 0) of tuple a, nil beyond its end */ \
    X(CELL, P8E_ALLOC) /* new cell holding a */ \
    X(UPCELL, 0)    /* cell of upvalue a */ \
    X(LOAD, P8E_READ) /* content of cell a */ \
    X(SAVE, P8E_WRITE) /* cell a receives b */ \
    X(CLOSURE, P8E_ALLOC) /* a: function; args: its upvalue cells */ \
    X(FORNUM, P8E_ERROR) /* a as the number a loop starts, ends or steps by */ \
    X(FORTEST, 0)   /* whether index a is within limit b, step c */ \
    X(FORMORE, 0)   /* whether a plus step c exists and is within limit b */ \
    X(FORNEXT, 0)   /* a plus step b */ \
    X(JUMP, 0)      /* a: block */ \
    X(BRANCH, 0)    /* a: value, b: block if true, c: block otherwise */ \
    X(RETURN, 0)    /* args */

typedef enum {
#define P8_IR_ENUM(id, effects) P8I_##id,
    P8_IR_OPS(P8_IR_ENUM)
#undef P8_IR_ENUM
    P8I_COUNT
} P8Op;

/* What an instruction may do besides defining its value. P8E_CALL: runs other
 * code (function or metamethod), so it is a possible suspension point. */
enum { P8E_READ = 1, P8E_WRITE = 2, P8E_ALLOC = 4, P8E_ERROR = 8, P8E_CALL = 16 };

enum {
    P8I_OPEN = 1, /* the last argument is a tuple, expanded */
    P8I_TAIL = 2  /* call whose results are returned as they are */
};

typedef struct {
    uint8_t op, sub, flags;
    uint32_t block;
    uint32_t origin;        /* syntax node: source position and site id */
    uint32_t a, b, c;
    uint32_t args, nargs;   /* slice of "extra" */
    /* P8E_CALL and P8E_ALLOC: the values needed afterwards, in "extra". With
     * the operands they are the roots of a collection and, for P8E_CALL, what
     * a resumption must restore. */
    uint32_t live, nlive;
    uint32_t next;          /* next instruction of the block */
} P8Ins;

typedef struct {
    uint32_t function;
    uint32_t phis, first, last;
    uint32_t preds, npreds; /* slice of "extra" */
} P8Block;

typedef struct {
    uint32_t first_block, blocks; /* the first one is the entry */
    uint32_t params, upvalues;
    uint8_t vararg;
} P8IrFunction;

typedef struct {
    P8Ins *ins;             /* ins[0] is unused */
    P8Block *block;
    P8IrFunction *function; /* numbered as in the scopes */
    uint32_t *extra;
    uint32_t instructions, blocks, functions, extras;
} P8Ir;

/* Zero on success, nonzero when out of memory; nothing is then left allocated. */
int p8_lower(const P8Tree *tree, const P8Scopes *scopes, P8Ir *out);
void p8_ir_free(P8Ir *ir);
/* The effects of one instruction: those of its operation, less what its
 * operator cannot do. */
int p8_ir_effects(const P8Ins *ins);
/* Text form, for debugging and for the tests. */
void p8_ir_print(const P8Tree *tree, const P8Ir *ir, FILE *out);

#endif
