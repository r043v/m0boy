/* Lexer of the PICO-8 Lua dialect, written from the PICO-8 manual, the Lua 5.2
 * reference manual and the observed behaviour of cartridge conversion. */
#include "p8_lex.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const struct { const char *text; uint8_t kind; } keywords[] = {
#define P8_ENTRY(id, text) { text, P8T_##id },
    P8_KEYWORDS(P8_ENTRY)
}, operators[] = {
    P8_OPERATORS(P8_ENTRY)
#undef P8_ENTRY
};

typedef struct {
    const unsigned char *src;
    size_t len, at, line_start;
    uint32_t line;
    P8Tokens out;
    size_t token_room, pool_used, pool_room;
    P8Error *err;
} Lexer;

static int peek(const Lexer *l, size_t ahead)
{
    return l->at + ahead < l->len ? l->src[l->at + ahead] : -1;
}

static int is_digit(int c) { return c >= '0' && c <= '9'; }

static int hex_value(int c)
{
    if (is_digit(c)) return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* P8SCII symbols 16-31 and glyphs from 127 up are letters of a name. */
static int starts_name(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' ||
           (c >= 16 && c <= 31) || (c >= 127 && c <= 255);
}

static int is_blank(int c) { return c == ' ' || c == '\t' || c == '\v' || c == '\f'; }
static int is_break(int c) { return c == '\n' || c == '\r'; }

static int fail(Lexer *l, size_t at, const char *message)
{
    if (l->err) {
        l->err->line = l->line;
        l->err->col = (uint32_t)(at >= l->line_start ? at - l->line_start + 1 : 1);
        snprintf(l->err->message, sizeof l->err->message, "%s", message);
    }
    return 1;
}

/* "\n", "\r", "\r\n" and "\n\r" each end one line. */
static void line_break(Lexer *l)
{
    const int first = peek(l, 0);
    ++l->at;
    if (is_break(peek(l, 0)) && peek(l, 0) != first) ++l->at;
    ++l->line;
    l->line_start = l->at;
}

/* Level of the long bracket opening at the cursor: "[==[" gives 2. -1 if the
 * cursor is not on one. */
static int long_level(const Lexer *l, int *equals)
{
    size_t n = 1;
    if (peek(l, 0) != '[') return -1;
    while (peek(l, n) == '=') ++n;
    *equals = (int)n - 1;
    return peek(l, n) == '[' ? (int)n - 1 : -1;
}

static int put(Lexer *l, int byte)
{
    if (l->pool_used == l->pool_room) {
        const size_t room = l->pool_room ? l->pool_room * 2 : 4096;
        char *pool = realloc(l->out.pool, room);
        if (!pool) return fail(l, l->at, "out of memory");
        l->out.pool = pool;
        l->pool_room = room;
    }
    l->out.pool[l->pool_used++] = (char)byte;
    return 0;
}

/* Body of a long string or comment, the cursor on its opening bracket. */
static int long_body(Lexer *l, int level, int keep)
{
    l->at += (size_t)level + 2;
    if (is_break(peek(l, 0))) line_break(l); /* a leading line end is dropped */
    for (;;) {
        const int c = peek(l, 0);
        if (c < 0) return fail(l, l->at, keep ? "unfinished long string" : "unfinished long comment");
        if (c == ']') {
            int n = 0;
            while (n < level && peek(l, (size_t)n + 1) == '=') ++n;
            if (n == level && peek(l, (size_t)n + 1) == ']') {
                l->at += (size_t)level + 2;
                return 0;
            }
        }
        if (is_break(c)) {
            line_break(l);
            if (keep && put(l, '\n')) return 1;
        } else {
            ++l->at;
            if (keep && put(l, c)) return 1;
        }
    }
}

static int escape(Lexer *l)
{
    const size_t start = l->at++;
    const int c = peek(l, 0);
    static const char plain[] = "abfnrtv\\\"'*#-|+^";
    static const char value[] = "\a\b\f\n\r\t\v\\\"'\1\2\3\4\5\6";
    if (c < 0) return fail(l, start, "unfinished string");
    if (is_break(c)) {
        line_break(l);
        return put(l, '\n');
    }
    if (c == 'z') {
        ++l->at;
        while (is_blank(peek(l, 0)) || is_break(peek(l, 0)))
            if (is_break(peek(l, 0))) line_break(l);
            else ++l->at;
        return 0;
    }
    if (c == 'x') {
        const int high = hex_value(peek(l, 1)), low = high < 0 ? -1 : hex_value(peek(l, 2));
        if (low < 0) return fail(l, start, "hexadecimal digit expected");
        l->at += 3;
        return put(l, high * 16 + low);
    }
    if (is_digit(c)) {
        int code = 0;
        for (int n = 0; n < 3 && is_digit(peek(l, 0)); ++n, ++l->at)
            code = code * 10 + peek(l, 0) - '0';
        if (code > 255) return fail(l, start, "decimal escape too large");
        return put(l, code);
    }
    const char *at = c ? strchr(plain, c) : NULL;
    if (!at) return fail(l, start, "invalid escape sequence");
    ++l->at;
    return put(l, value[at - plain]);
}

static int quoted(Lexer *l)
{
    const size_t start = l->at;
    const int quote = l->src[l->at++];
    for (;;) {
        const int c = peek(l, 0);
        if (c < 0 || is_break(c)) return fail(l, start, "unfinished string");
        if (c == quote) {
            ++l->at;
            return 0;
        }
        if (c == '\\') {
            if (escape(l)) return 1;
        } else {
            ++l->at;
            if (put(l, c)) return 1;
        }
    }
}

/* Decimal literals go through a double before truncation to 16.16; the
 * integer part wraps modulo 65536 and values beyond 2^47 give zero. */
static uint32_t decimal_value(const char *text)
{
    const double scaled = strtod(text, NULL) * 65536.0;
    return scaled < 9223372036854775808.0 ? (uint32_t)(int64_t)scaled : 0;
}

/* Hexadecimal and binary literals are exact: wrap above, truncate below. */
static uint32_t based_value(const unsigned char *s, size_t n, unsigned bits)
{
    uint32_t whole = 0, fraction = 0;
    unsigned taken = 0;
    int after = 0;
    for (size_t i = 0; i < n; ++i) {
        if (s[i] == '.') {
            after = 1;
        } else if (!after) {
            whole = (whole << bits) | (uint32_t)hex_value(s[i]);
        } else if (taken < 16) {
            fraction = (fraction << bits) | (uint32_t)hex_value(s[i]);
            taken += bits;
        }
    }
    return (whole << 16) | (fraction << (16 - taken) & 0xffffu);
}

static int number(Lexer *l, uint32_t *value)
{
    const size_t start = l->at;
    unsigned bits = 0;
    const int mark = peek(l, 1);
    if (peek(l, 0) == '0' && (mark == 'x' || mark == 'X')) bits = 4;
    if (peek(l, 0) == '0' && (mark == 'b' || mark == 'B')) bits = 1;
    if (bits) l->at += 2;
    const size_t body = l->at;
    unsigned dots = 0, digits = 0, wrong = 0;
    for (;;) {
        const int c = peek(l, 0);
        if (c == '.') ++dots;
        else if (bits == 4 ? hex_value(c) >= 0 : is_digit(c)) {
            ++digits;
            if (bits == 1 && c > '1') wrong = 1;
        } else break;
        ++l->at;
    }
    if (!digits || dots > 1 || wrong) return fail(l, start, "malformed number");
    if (bits) {
        *value = based_value(l->src + body, l->at - body, bits);
        return 0;
    }
    char small[64], *text = small;
    const size_t n = l->at - start;
    if (n >= sizeof small && !(text = malloc(n + 1))) return fail(l, start, "out of memory");
    memcpy(text, l->src + start, n);
    text[n] = 0;
    *value = decimal_value(text);
    if (text != small) free(text);
    return 0;
}

static P8Token *add_token(Lexer *l)
{
    if (l->out.count == l->token_room) {
        const size_t room = l->token_room ? l->token_room * 2 : 1024;
        P8Token *token = realloc(l->out.token, room * sizeof *token);
        if (!token) return NULL;
        l->out.token = token;
        l->token_room = room;
    }
    P8Token *t = &l->out.token[l->out.count++];
    memset(t, 0, sizeof *t);
    return t;
}

/* Blanks, line ends and comments before a token. */
static int skip(Lexer *l, uint8_t *flags)
{
    for (;;) {
        const int c = peek(l, 0);
        const uint32_t line = l->line;
        const size_t start = l->at;
        int comment = 0;
        if (is_blank(c)) {
            ++l->at;
        } else if (is_break(c)) {
            line_break(l);
        } else if ((c == '-' && peek(l, 1) == '-') || (c == '/' && peek(l, 1) == '/')) {
            int equals;
            l->at += 2;
            const int level = c == '-' ? long_level(l, &equals) : -1;
            if (level >= 0) {
                if (long_body(l, level, 0)) return 1;
                comment = 1; /* line ends inside it do not count */
            } else {
                while (peek(l, 0) >= 0 && !is_break(peek(l, 0))) ++l->at;
            }
        } else {
            return 0;
        }
        if (l->at != start) *flags |= P8T_SPACE_BEFORE;
        if (l->line != line && !comment) *flags |= P8T_LINE_BEFORE;
    }
}

static int next(Lexer *l)
{
    uint8_t flags = 0;
    if (skip(l, &flags)) return 1;
    P8Token *t = add_token(l);
    if (!t) return fail(l, l->at, "out of memory");
    t->flags = flags;
    t->line = l->line;
    t->col = (uint32_t)(l->at - l->line_start + 1);
    t->start = (uint32_t)l->at;
    const int c = peek(l, 0);
    const size_t pooled = l->pool_used;
    int equals;
    if (c < 0) {
        t->kind = P8T_EOF;
    } else if (starts_name(c)) {
        while (starts_name(peek(l, 0)) || is_digit(peek(l, 0)))
            if (put(l, l->src[l->at++])) return 1;
        t->kind = P8T_NAME;
        const size_t n = l->pool_used - pooled;
        for (size_t i = 0; i < sizeof keywords / sizeof *keywords; ++i)
            if (strlen(keywords[i].text) == n && !memcmp(keywords[i].text, l->out.pool + pooled, n))
                t->kind = keywords[i].kind;
    } else if (is_digit(c) || (c == '.' && is_digit(peek(l, 1)))) {
        t->kind = P8T_NUMBER;
        if (number(l, &t->value)) return 1;
    } else if (c == '"' || c == '\'') {
        t->kind = P8T_STRING;
        if (quoted(l)) return 1;
    } else if (c == '[' && long_level(l, &equals) >= 0) {
        t->kind = P8T_STRING;
        if (long_body(l, equals, 1)) return 1;
    } else {
        if (c == '[' && peek(l, 1) == '=') return fail(l, l->at, "invalid long string delimiter");
        for (size_t i = 0; i < sizeof operators / sizeof *operators && !t->kind; ++i) {
            const size_t n = strlen(operators[i].text);
            if (n <= l->len - l->at && !memcmp(operators[i].text, l->src + l->at, n)) {
                t->kind = operators[i].kind;
                l->at += n;
            }
        }
        if (!t->kind) return fail(l, l->at, "unexpected character");
    }
    t->length = (uint32_t)l->at - t->start;
    if (t->kind == P8T_NAME || t->kind == P8T_STRING) {
        t->value = (uint32_t)pooled;
        t->size = (uint32_t)(l->pool_used - pooled);
        if (put(l, 0)) return 1;
    } else if (t->kind != P8T_NUMBER) {
        l->pool_used = pooled; /* a keyword keeps no text */
    }
    return 0;
}

int p8_lex(const char *source, size_t length, P8Tokens *out, P8Error *err)
{
    Lexer l = { .src = (const unsigned char *)source, .len = length, .line = 1, .err = err };
    memset(out, 0, sizeof *out);
    if (length > UINT32_MAX / 2) return fail(&l, 0, "source too large");
    do {
        if (next(&l)) {
            p8_tokens_free(&l.out);
            return 1;
        }
    } while (l.out.token[l.out.count - 1].kind != P8T_EOF);
    *out = l.out;
    return 0;
}

void p8_tokens_free(P8Tokens *tokens)
{
    free(tokens->token);
    free(tokens->pool);
    memset(tokens, 0, sizeof *tokens);
}

const char *p8_kind_name(int kind)
{
    static const char *const first[] = { "<eof>", "<name>", "<number>", "<string>" };
    if (kind >= 0 && kind < 4) return first[kind];
    for (size_t i = 0; i < sizeof keywords / sizeof *keywords; ++i)
        if (keywords[i].kind == kind) return keywords[i].text;
    for (size_t i = 0; i < sizeof operators / sizeof *operators; ++i)
        if (operators[i].kind == kind) return operators[i].text;
    return "<?>";
}
