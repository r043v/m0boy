#ifndef M0_P8_LEX_H
#define M0_P8_LEX_H
#include <stddef.h>
#include <stdint.h>

/* Lexer of the PICO-8 Lua dialect, on a P8SCII source (one byte per glyph). */

#define P8_KEYWORDS(K) \
    K(AND, "and") K(BREAK, "break") K(DO, "do") K(ELSE, "else") K(ELSEIF, "elseif") \
    K(END, "end") K(FALSE, "false") K(FOR, "for") K(FUNCTION, "function") K(GOTO, "goto") \
    K(IF, "if") K(IN, "in") K(LOCAL, "local") K(NIL, "nil") K(NOT, "not") K(OR, "or") \
    K(REPEAT, "repeat") K(RETURN, "return") K(THEN, "then") K(TRUE, "true") \
    K(UNTIL, "until") K(WHILE, "while")

/* Longest spellings first: the scanner takes the first that matches. */
#define P8_OPERATORS(O) \
    O(LSHR_SET, ">>>=") O(ROTL_SET, "<<>=") O(ROTR_SET, ">><=") O(DOTS, "...") \
    O(CONCAT_SET, "..=") O(XOR_SET, "^^=") O(SHL_SET, "<<=") O(SHR_SET, ">>=") \
    O(LSHR, ">>>") O(ROTL, "<<>") O(ROTR, ">><") O(CONCAT, "..") O(XOR, "^^") \
    O(SHL, "<<") O(SHR, ">>") O(EQ, "==") O(NE, "~=") O(NE, "!=") O(LE, "<=") \
    O(GE, ">=") O(LABEL, "::") O(ADD_SET, "+=") O(SUB_SET, "-=") O(MUL_SET, "*=") \
    O(DIV_SET, "/=") O(IDIV_SET, "\\=") O(MOD_SET, "%=") O(POW_SET, "^=") \
    O(OR_SET, "|=") O(AND_SET, "&=") O(ADD, "+") O(SUB, "-") O(MUL, "*") \
    O(DIV, "/") O(IDIV, "\\") O(MOD, "%") O(POW, "^") O(LEN, "#") O(BAND, "&") \
    O(BOR, "|") O(BNOT, "~") O(LT, "<") O(GT, ">") O(ASSIGN, "=") O(LPAREN, "(") \
    O(RPAREN, ")") O(LBRACE, "{") O(RBRACE, "}") O(LBRACKET, "[") O(RBRACKET, "]") \
    O(SEMI, ";") O(COLON, ":") O(COMMA, ",") O(DOT, ".") O(PRINT, "?") \
    O(PEEK, "@") O(PEEK4, "$")

typedef enum {
    P8T_EOF, P8T_NAME, P8T_NUMBER, P8T_STRING,
#define P8_KIND(id, text) P8T_##id,
    P8_KEYWORDS(P8_KIND)
#undef P8_KIND
    P8T_FIRST_OPERATOR,
    /* one kind per operator; "~=" and "!=" share P8T_NE */
    P8T_LSHR_SET = P8T_FIRST_OPERATOR, P8T_ROTL_SET, P8T_ROTR_SET, P8T_DOTS,
    P8T_CONCAT_SET, P8T_XOR_SET, P8T_SHL_SET, P8T_SHR_SET, P8T_LSHR, P8T_ROTL,
    P8T_ROTR, P8T_CONCAT, P8T_XOR, P8T_SHL, P8T_SHR, P8T_EQ, P8T_NE, P8T_LE,
    P8T_GE, P8T_LABEL, P8T_ADD_SET, P8T_SUB_SET, P8T_MUL_SET, P8T_DIV_SET,
    P8T_IDIV_SET, P8T_MOD_SET, P8T_POW_SET, P8T_OR_SET, P8T_AND_SET, P8T_ADD,
    P8T_SUB, P8T_MUL, P8T_DIV, P8T_IDIV, P8T_MOD, P8T_POW, P8T_LEN, P8T_BAND,
    P8T_BOR, P8T_BNOT, P8T_LT, P8T_GT, P8T_ASSIGN, P8T_LPAREN, P8T_RPAREN,
    P8T_LBRACE, P8T_RBRACE, P8T_LBRACKET, P8T_RBRACKET, P8T_SEMI, P8T_COLON,
    P8T_COMMA, P8T_DOT, P8T_PRINT, P8T_PEEK, P8T_PEEK4,
    P8T_COUNT
} P8Kind;

/* What separates a token from the previous one: the short "if", "while" and
 * "?" forms depend on line ends. Line ends inside a long comment do not set
 * P8T_LINE_BEFORE, as in the dialect. */
enum { P8T_SPACE_BEFORE = 1, P8T_LINE_BEFORE = 2 };

typedef struct {
    uint8_t kind, flags;
    uint32_t line, col;     /* of the first byte, from 1 */
    uint32_t start, length; /* span in the source */
    uint32_t value;         /* number: 16.16 bits; name, string: offset in pool */
    uint32_t size;          /* name, string: decoded length */
} P8Token;

typedef struct {
    P8Token *token;         /* ends with P8T_EOF */
    size_t count;
    char *pool;             /* decoded names and strings, each followed by NUL */
} P8Tokens;

typedef struct {
    uint32_t line, col;
    char message[96];
} P8Error;

/* Zero on success. On failure nothing is left allocated and err is filled. */
int p8_lex(const char *source, size_t length, P8Tokens *out, P8Error *err);
void p8_tokens_free(P8Tokens *tokens);
/* Spelling of a keyword or operator, description of the other kinds. */
const char *p8_kind_name(int kind);

#endif
