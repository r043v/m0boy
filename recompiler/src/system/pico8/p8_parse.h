#ifndef M0_P8_PARSE_H
#define M0_P8_PARSE_H
#include "p8_lex.h"

/* Syntax tree of the PICO-8 Lua dialect (Lua 5.2 grammar plus the PICO-8
 * short forms and operators). Nodes live in one array; links are indices and
 * 0 means none, so a node index is a stable site identifier. */

typedef enum {
    P8N_NONE,
    /* expressions */
    P8N_NIL, P8N_TRUE, P8N_FALSE, P8N_NUMBER, P8N_STRING, P8N_VARARG,
    P8N_NAME,     /* text */
    P8N_PAREN,    /* a: expression, truncated to one value */
    P8N_UNARY,    /* op: token kind; a: operand */
    P8N_BINARY,   /* op: token kind; a, b: operands */
    P8N_INDEX,    /* a: object; b: key */
    P8N_CALL,     /* a: function; b: argument list */
    P8N_METHOD,   /* a: object; b: argument list; text: method name */
    P8N_TABLE,    /* a: field list */
    P8N_FIELD,    /* a: key, 0 for a positional item; b: value */
    P8N_FUNCTION, /* a: parameter list (NAME); b: block; P8F_VARARG */
    /* statements */
    P8N_BLOCK,    /* a: statement list */
    P8N_LOCAL,    /* a: name list; b: expression list */
    P8N_LOCAL_FUNCTION, /* a: NAME; b: FUNCTION, which sees the name */
    P8N_ASSIGN,   /* a: target list; b: expression list */
    P8N_COMPOUND, /* op: operator without "="; a: target, evaluated once; b */
    P8N_DO,       /* a: block */
    P8N_WHILE,    /* a: condition; b: block */
    P8N_REPEAT,   /* a: block; b: condition, which sees the locals of a */
    P8N_IF,       /* a: condition; b: block; c: else block or 0 */
    P8N_NUMERIC_FOR, /* a: NAME; b: start; c: limit; d: block; e: step or 0 */
    P8N_GENERIC_FOR, /* a: name list; b: expression list; d: block */
    P8N_RETURN,   /* a: expression list */
    P8N_BREAK,
    P8N_GOTO,     /* text: label */
    P8N_LABEL     /* text */
} P8NodeKind;

enum {
    P8F_VARARG = 1, /* function accepting "..." */
    P8F_METHOD = 2, /* function declared with ":", first parameter "self" */
    P8F_SHORT = 4,  /* "if" or "while" written without "then" or "do" */
    P8F_PRINT = 8   /* call written "?" */
};

typedef struct {
    uint8_t kind, flags, op;
    uint32_t line, col;
    uint32_t a, b, c, d, e;
    uint32_t next;          /* following node of the same list */
    uint32_t value;         /* number: 16.16 bits; name, string: offset */
    uint32_t size;          /* name, string: length */
} P8Node;

typedef struct {
    P8Node *node;           /* node[0] is unused */
    uint32_t count, root;   /* root: the FUNCTION of the main chunk */
    char *pool;             /* names and strings, each followed by NUL */
} P8Tree;

/* Zero on success. On failure nothing is left allocated and err is filled. */
int p8_parse(const char *source, size_t length, P8Tree *out, P8Error *err);
void p8_tree_free(P8Tree *tree);

#endif
