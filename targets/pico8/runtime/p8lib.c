/* The functions PICO-8 gives a cartridge.  Written from the public PICO-8
 * manual and wiki and from black-box comparisons of inputs and outputs; no
 * emulator source was used.  Numbers are 16.16 fixed point.
 *
 * A native reads its arguments from base[0..nargs-1], writes its results from
 * base[0] and returns their count.  The collector scans the stack below p8_top
 * and may move the text of strings when something is allocated. */
#include "p8main.h"
#include "p8_audio.h"
#include "trigtables.h"
#include <stdio.h>
#include <string.h>

#define NATIVE(name) int name(Val *base, int nargs, Clo *cl)
#define UNUSED (void)cl

static inline Val num(fix32_t n) { return V_NUM(n); }
static inline Val integer(int n) { return V_NUM(fix32_from_int(n)); }

static int one(Val *base, fix32_t n)
{
    base[0] = num(n);
    return 1;
}

static int text(Val *base, const char *s, size_t length)
{
    base[0] = V_STR(p8_str_new(s, length));
    return 1;
}

static fix32_t number(const Val *base, int nargs, int i) { return p8_arg_num(base, nargs, i, 0); }
static int whole(const Val *base, int nargs, int i, int def) { return p8_arg_int(base, nargs, i, def); }
static int truthy(const Val *base, int nargs, int i) { return i < nargs && P8_TRUTHY(base[i]); }

/* results have to fit the value stack */
static void room(const Val *base, int count, const char *message)
{
    if (count > p8_stack + P8_STACK_VALS - base) p8_error(message, "");
}

/* keeps base[0..count-1] alive while allocating */
static Val *protect(Val *base, int count)
{
    Val *const top = p8_top;
    if (base + count > p8_stack + P8_STACK_VALS) p8_error("stack overflow", "");
    if (base + count > p8_top) p8_top = base + count;
    return top;
}

/* ---- arithmetic ---- */

#define UNARY(name, expression) \
    NATIVE(name) { UNUSED; const fix32_t x = number(base, nargs, 0); return one(base, expression); }
#define BINARY(name, expression) \
    NATIVE(name) { UNUSED; const fix32_t x = number(base, nargs, 0), y = number(base, nargs, 1); return one(base, expression); }
#define SHIFT(name, operation) \
    NATIVE(name) { UNUSED; const fix32_t x = number(base, nargs, 0); return one(base, operation(x, whole(base, nargs, 1, 0))); }

UNARY(n_abs, fix32_abs(x))
UNARY(n_flr, fix32_flr(x))
UNARY(n_ceil, fix32_ceil(x))
UNARY(n_sgn, fix32_sgn(x))
UNARY(n_bnot, fix32_bnot(x))
BINARY(n_max, fix32_max(x, y))
BINARY(n_min, fix32_min(x, y))
BINARY(n_band, fix32_band(x, y))
BINARY(n_bor, fix32_bor(x, y))
BINARY(n_bxor, fix32_bxor(x, y))
SHIFT(n_shl, fix32_shl)
SHIFT(n_shr, fix32_shr)
SHIFT(n_lshr, fix32_lshr)
SHIFT(n_rotl, fix32_rotl)
SHIFT(n_rotr, fix32_rotr)

NATIVE(n_mid)
{
    UNUSED;
    return one(base, fix32_mid(number(base, nargs, 0), number(base, nargs, 1), number(base, nargs, 2)));
}

/* Angles are in turns; the sine is inverted, as the screen's y axis points down.
 * The table holds, for a quarter turn, what to add to four times the angle. */
static fix32_t sine(uint32_t angle)
{
    angle = (angle + 2u) & ~3u; /* the precision of the table */
    const unsigned quadrant = angle >> 14 & 3u;
    unsigned i = angle & 0x3fffu;
    if (quadrant & 1) i = 0x4000u - i;
    const int32_t value = (int32_t)(4u * i + p8_rom_u16(&sintable[i >> 2]));
    return quadrant < 2 ? -value : value;
}

UNARY(n_sin, sine((uint32_t)x))
UNARY(n_cos, sine((uint32_t)x - 0x4000u))

NATIVE(n_atan2)
{
    UNUSED;
    const fix32_t x = number(base, nargs, 0), y = number(base, nargs, 1);
    if (!x && !y) return one(base, 0x4000);
    const int64_t ax = x < 0 ? -(int64_t)x : x, ay = y < 0 ? -(int64_t)y : y;
    uint32_t angle = ay > ax ? 0x4000u - p8_rom_u16(&atantable[((ax << 16) / ay) >> 5])
                             : p8_rom_u16(&atantable[((ay << 16) / ax) >> 5]);
    if (x < 0) angle = 0x8000u - angle;
    if (y > 0) angle = (0u - angle) & 0xffffu;
    return one(base, (fix32_t)angle);
}

/* the root of x << 16, two bits of it at a time, in 32 bits: the remainder
 * stays under twice the root */
NATIVE(n_sqrt)
{
    UNUSED;
    const fix32_t x = number(base, nargs, 0);
    uint32_t bits = x > 0 ? (uint32_t)x : 0, rest = 0, root = 0;
    for (int i = 0; i < 24; i++) {
        rest = rest << 2 | bits >> 30;
        bits <<= 2;
        root <<= 1;
        if (rest > root * 2u) {
            rest -= root * 2u + 1u;
            root++;
        }
    }
    return one(base, (fix32_t)root);
}

/* ---- random numbers ---- */

static uint32_t rng_hi, rng_lo;

static uint32_t random32(void)
{
    rng_hi = (rng_hi << 16 | rng_hi >> 16) + rng_lo;
    rng_lo += rng_hi;
    return rng_hi;
}

void p8_seed_rng(uint32_t seed)
{
    seed &= 0x7fffffffu;
    rng_hi = seed ? seed ^ 0xbead29bau : 0x60009755u;
    rng_lo = seed ? seed : 0xdeadbeefu;
    for (int i = 0; i < 32; i++) random32();
}

NATIVE(n_srand)
{
    UNUSED;
    p8_seed_rng((uint32_t)number(base, nargs, 0));
    return 0;
}

NATIVE(n_rnd)
{
    UNUSED;
    if (nargs && base[0].t == P8_TAB) {
        const Tab *const t = base[0].u.t;
        const int32_t length = p8_tab_len(t);
        const uint32_t r = random32(); /* drawn even for an empty list */
        base[0] = length > 0 ? p8_tab_geti(t, 1 + (int32_t)(r % ((uint32_t)length << 16) >> 16)) : V_NIL;
        return 1;
    }
    const uint32_t limit = nargs ? (uint32_t)number(base, nargs, 0) : (uint32_t)FIX32_ONE;
    const uint32_t r = random32();
    return one(base, limit ? (fix32_t)(r % limit) : 0);
}

/* ---- tables ---- */

static Tab *table(const Val *base, int nargs, const char *message)
{
    if (!nargs || base[0].t != P8_TAB) p8_error(message, "");
    return base[0].u.t;
}

static int equal(Val a, Val b) { return p8_eq_p(&a, &b) == 1; }

NATIVE(n_add)
{
    UNUSED;
    if (!nargs || base[0].t != P8_TAB) return 0;
    Tab *const t = base[0].u.t;
    const Val v = P8_ARG(1);
    const int32_t length = p8_tab_len(t);
    int32_t at = length + 1;
    if (nargs > 2 && base[2].t != P8_NIL) {
        at = whole(base, nargs, 2, at);
        if (at < 1) at = 1;
        if (at > length + 1) at = length + 1;
    }
    Val *const top = protect(base, nargs);
    for (int32_t i = length; i >= at; i--) p8_tab_seti(t, i + 1, p8_tab_geti(t, i));
    p8_tab_seti(t, at, v);
    p8_top = top;
    base[0] = v;
    return 1;
}

static void remove_at(Tab *t, int32_t at, int32_t length)
{
    for (int32_t i = at; i < length; i++) p8_tab_seti(t, i, p8_tab_geti(t, i + 1));
    p8_tab_seti(t, length, V_NIL);
}

NATIVE(n_del)
{
    UNUSED;
    if (nargs < 2 || base[0].t != P8_TAB) return 0;
    Tab *const t = base[0].u.t;
    const Val v = base[1];
    const int32_t length = p8_tab_len(t);
    for (int32_t i = 1; i <= length; i++) {
        if (!equal(p8_tab_geti(t, i), v)) continue;
        Val *const top = protect(base, 2);
        remove_at(t, i, length);
        p8_top = top;
        base[0] = v;
        return 1;
    }
    return 0;
}

NATIVE(n_deli)
{
    UNUSED;
    if (!nargs || base[0].t != P8_TAB) return 0;
    Tab *const t = base[0].u.t;
    const int32_t length = p8_tab_len(t);
    const int32_t at = nargs > 1 && base[1].t != P8_NIL ? whole(base, nargs, 1, 0) : length;
    if (at < 1 || at > length) {
        base[0] = V_NIL;
        return 1;
    }
    /* the removed value stays reachable while the others move */
    Val *const top = protect(base, 2);
    base[1] = p8_tab_geti(t, at);
    remove_at(t, at, length);
    p8_top = top;
    base[0] = base[1];
    return 1;
}

NATIVE(n_count)
{
    UNUSED;
    if (!nargs || base[0].t != P8_TAB) {
        base[0] = V_NIL;
        return 1;
    }
    const Tab *const t = base[0].u.t;
    const Val v = P8_ARG(1);
    const int32_t length = p8_tab_len(t);
    int found = 0;
    for (int32_t i = 1; i <= length; i++) {
        const Val item = p8_tab_geti(t, i);
        found += v.t == P8_NIL ? item.t != P8_NIL : equal(item, v);
    }
    return one(base, fix32_from_int(found));
}

NATIVE(n_next)
{
    UNUSED;
    Val key, value;
    if (!nargs || base[0].t != P8_TAB || !p8_tab_next(base[0].u.t, P8_ARG(1), &key, &value)) {
        base[0] = V_NIL;
        return 1;
    }
    base[0] = key;
    base[1] = value;
    return 2;
}

static int inext(Val *base, int nargs, Clo *cl)
{
    UNUSED;
    if (nargs < 2 || base[0].t != P8_TAB) {
        base[0] = V_NIL;
        return 1;
    }
    const int32_t i = whole(base, nargs, 1, 0) + 1;
    const Val v = p8_tab_geti(base[0].u.t, i);
    base[0] = v.t == P8_NIL ? V_NIL : integer(i);
    base[1] = v;
    return v.t == P8_NIL ? 1 : 2;
}

NATIVE(n_pairs)
{
    UNUSED;
    const Val t = P8_ARG(0);
    base[0] = V_CFN(n_next);
    base[1] = t;
    base[2] = V_NIL;
    return 3;
}

NATIVE(n_ipairs)
{
    UNUSED;
    table(base, nargs, "bad argument to ipairs");
    const Val t = base[0];
    base[0] = V_CFN(inext);
    base[1] = t;
    base[2] = integer(0);
    return 3;
}

NATIVE(n_pack)
{
    UNUSED;
    Val *const top = protect(base, nargs + 2);
    Tab *const t = p8_tab_new((unsigned)nargs, 1);
    base[nargs] = V_TAB(t);
    for (int i = 0; i < nargs; i++) p8_tab_seti(t, i + 1, base[i]);
    base[nargs + 1] = V_STR(p8_str_new("n", 1));
    p8_set(base[nargs], base[nargs + 1], integer(nargs));
    p8_top = top;
    base[0] = V_TAB(t);
    return 1;
}

NATIVE(n_unpack)
{
    UNUSED;
    const Tab *const t = table(base, nargs, "bad argument to unpack");
    const int32_t first = nargs > 1 ? whole(base, nargs, 1, 0) : 1;
    const int32_t last = nargs > 2 ? whole(base, nargs, 2, 0) : p8_tab_len(t);
    if (last < first) return 0;
    const int count = last - first + 1;
    room(base, count, "too many values to unpack");
    for (int i = 0; i < count; i++) base[i] = p8_tab_geti(t, first + i);
    return count;
}

NATIVE(n_select)
{
    UNUSED;
    if (nargs && base[0].t == P8_STR && base[0].u.s->len && base[0].u.s->s[0] == '#')
        return one(base, fix32_from_int(nargs - 1));
    int n = whole(base, nargs, 0, 0);
    if (n < 0) {
        n += nargs;
    }
    if (n < 1 || n >= nargs) return 0;
    const int count = nargs - n;
    memmove(base, base + n, (size_t)count * sizeof *base);
    return count;
}

NATIVE(n_getmetatable)
{
    UNUSED;
    Tab *const meta = nargs && base[0].t == P8_TAB ? p8_tab_meta(base[0].u.t) : 0;
    if (!meta) {
        base[0] = V_NIL;
        return 1;
    }
    Val *const top = protect(base, 2);
    base[1] = V_STR(p8_str_new("__metatable", 11));
    const Val hidden = p8_get_str(V_TAB(meta), base[1].u.s);
    p8_top = top;
    base[0] = hidden.t == P8_NIL ? V_TAB(meta) : hidden;
    return 1;
}

NATIVE(n_setmetatable)
{
    UNUSED;
    Tab *const t = table(base, nargs, "bad argument to setmetatable");
    const Val meta = P8_ARG(1);
    if (meta.t != P8_TAB && meta.t != P8_NIL) p8_error("bad argument to setmetatable", "");
    p8_tab_set_meta(t, meta.t == P8_TAB ? meta.u.t : 0);
    return 1;
}

/* ---- values and strings ---- */

static const char *type_name(uint32_t type)
{
    static const char *const names[] = {"nil", "boolean", "number", "string", "table", "function", "function", "thread"};
    return type <= P8_THREAD ? names[type] : "nil";
}

NATIVE(n_type)
{
    UNUSED;
    if (!nargs) p8_error("bad argument to type", "");
    const char *const name = type_name(base[0].t);
    return text(base, name, strlen(name));
}

/* hexadecimal and decimal digits without printf, which brings the C
 * library's formatter and its allocator into the console firmware */
static char *put_hex(char *out, uint32_t v, int digits)
{
    while (digits--) *out++ = "0123456789abcdef"[v >> (digits * 4) & 15u];
    return out;
}

static char *put_int(char *out, int32_t v)
{
    char digits[10];
    uint32_t u = v < 0 ? 0u - (uint32_t)v : (uint32_t)v;
    int n = 0;
    if (v < 0) *out++ = '-';
    do { digits[n++] = (char)('0' + u % 10u); u /= 10u; } while (u);
    while (n) *out++ = digits[--n];
    return out;
}

/* the text of a value: into `out` (24 bytes) unless it is already a string */
static const char *shown(Val v, int flags, char *out, size_t *length)
{
    char *end = out;
    switch (v.t) {
    case P8_NUM: {
        const uint32_t raw = (uint32_t)v.u.n;
        if (flags & 1) {
            *end++ = '0';
            *end++ = 'x';
            if (flags & 2) end = put_hex(end, raw, 8);
            else {
                end = put_hex(end, raw >> 16, 4);
                *end++ = '.';
                end = put_hex(end, raw & 0xffffu, 4);
            }
        } else if (flags & 2) end = put_int(end, (int32_t)v.u.n);
        else end += p8_fix_to_str(out, v.u.n);
        break;
    }
    case P8_STR:
        *length = v.u.s->len;
        return v.u.s->s;
    case P8_BOOL: {
        const char *const s = v.u.b ? "true" : "false";
        *length = strlen(s);
        return s;
    }
    default: {
        const char *const s = v.t == P8_NIL ? "nil" : type_name(v.t);
        const size_t n = strlen(s);
        *end++ = '[';
        memcpy(end, s, n);
        end += n;
        *end++ = ']';
        break;
    }
    }
    *length = (size_t)(end - out);
    return out;
}

NATIVE(n_tostr)
{
    UNUSED;
    if (!nargs) return text(base, "", 0);
    if (base[0].t == P8_STR) return 1;
    const int flags = nargs > 1 && base[1].t == P8_BOOL ? base[1].u.b : whole(base, nargs, 1, 0);
    char out[24];
    size_t length;
    const char *const s = shown(base[0], flags, out, &length);
    return text(base, s, length);
}

static int hex_digit(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    c |= 32;
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

static int bare_hex(const Str *s, fix32_t *out)
{
    uint32_t value = 0;
    for (uint32_t i = 0; i < s->len; i++) {
        const int digit = hex_digit((unsigned char)s->s[i]);
        if (digit < 0) return 0;
        value = value << 4 | (uint32_t)digit;
    }
    *out = (fix32_t)(value << 16);
    return s->len > 0;
}

/* flags: 1 hexadecimal without prefix, 2 the 32 bits as one integer, 4 zero on
 * failure */
NATIVE(n_tonum)
{
    UNUSED;
    const int flags = whole(base, nargs, 1, 0);
    const Val v = P8_ARG(0);
    fix32_t n = 0;
    int ok = 0;
    if (v.t == P8_NUM) n = v.u.n, ok = 1;
    else if (v.t == P8_BOOL) n = v.u.b ? FIX32_ONE : 0, ok = 1;
    else if (v.t == P8_STR) {
        if (flags & 1) ok = bare_hex(v.u.s, &n);
        else n = p8_tonumber_slow(v, &ok);
    }
    if (ok && (flags & 2)) n >>= 16;
    if (ok) return one(base, n);
    return (flags & 4) ? one(base, 0) : 0;
}

NATIVE(n_chr)
{
    UNUSED;
    char out[256];
    const int count = nargs < (int)sizeof out ? nargs : (int)sizeof out;
    for (int i = 0; i < count; i++) out[i] = (char)whole(base, nargs, i, 0);
    return text(base, out, (size_t)count);
}

NATIVE(n_ord)
{
    UNUSED;
    if (!nargs || base[0].t != P8_STR) return 0;
    const Str *const s = base[0].u.s;
    const int first = whole(base, nargs, 1, 1), count = whole(base, nargs, 2, 1);
    if (first < 1 || count < 1 || (uint32_t)first > s->len) return 0;
    const int left = (int)(s->len - (uint32_t)first + 1u);
    const int n = count < left ? count : left;
    room(base, n, "too many values to ord");
    for (int i = 0; i < n; i++) base[i] = integer((unsigned char)s->s[first - 1 + i]);
    return n;
}

/* negative positions count from the end; true as the end keeps one character */
NATIVE(n_sub)
{
    UNUSED;
    if (!nargs || (base[0].t != P8_STR && base[0].t != P8_NUM)) p8_error("bad argument to sub", "");
    if (base[0].t == P8_NUM) {
        char out[24];
        const int length = p8_fix_to_str(out, base[0].u.n);
        text(base, out, (size_t)length);
    }
    const Str *const s = base[0].u.s;
    const int32_t length = (int32_t)s->len;
    int32_t first = whole(base, nargs, 1, 1), last = whole(base, nargs, 2, -1);
    if (nargs > 2 && base[2].t == P8_BOOL) last = base[2].u.b ? first : -1;
    if (first < 0) first = first + length + 1;
    if (last < 0) last = last + length + 1;
    if (first < 1) first = 1;
    if (last > length) last = length;
    Val *const top = protect(base, 1);
    base[0] = V_STR(first <= last ? p8_str_sub(s, (size_t)first - 1, (size_t)(last - first) + 1) : p8_str_new("", 0));
    p8_top = top;
    return 1;
}

/* split(text, separator or width, numbers) */
NATIVE(n_split)
{
    UNUSED;
    if (!nargs || (base[0].t != P8_STR && base[0].t != P8_NUM)) return 0;
    if (base[0].t == P8_NUM) {
        char out[24];
        const int length = p8_fix_to_str(out, base[0].u.n);
        text(base, out, (size_t)length);
    }
    int width = 0, separator = ',';
    if (nargs > 1 && base[1].t == P8_NUM) {
        width = whole(base, nargs, 1, 1);
        if (width < 1) width = 1;
    } else if (nargs > 1 && base[1].t == P8_STR) {
        if (base[1].u.s->len) separator = (unsigned char)base[1].u.s->s[0];
        else width = 1;
    }
    const int convert = nargs < 3 || P8_TRUTHY(base[2]);
    const Str *const s = base[0].u.s;
    const uint32_t length = s->len;
    Val *const top = protect(base, 3);
    Tab *const t = p8_tab_new(0, 0);
    base[1] = V_TAB(t);
    int32_t count = 0;
    for (uint32_t from = 0; !width || from < length;) {
        uint32_t end = from, next;
        if (width) {
            end = length - from > (uint32_t)width ? from + (uint32_t)width : length;
            next = end;
        } else {
            while (end < length && (unsigned char)s->s[end] != separator) end++;
            next = end + 1;
        }
        base[2] = V_STR(p8_str_sub(s, from, end - from));
        if (convert) {
            int ok = 0;
            const fix32_t n = p8_tonumber_slow(base[2], &ok);
            if (ok) base[2] = num(n);
        }
        p8_tab_seti(t, ++count, base[2]);
        if (!width && end >= length) break;
        from = next;
    }
    p8_top = top;
    base[0] = V_TAB(t);
    return 1;
}

/* ---- errors and host output ---- */

NATIVE(n_assert)
{
    UNUSED;
    if (truthy(base, nargs, 0)) return nargs;
    static char message[64];
    if (nargs > 1 && base[1].t != P8_NIL) {
        char out[24];
        size_t length;
        const char *const s = shown(base[1], 0, out, &length);
        if (length >= sizeof message) length = sizeof message - 1;
        memcpy(message, s, length);
        message[length] = 0;
        p8_error(message, "");
    }
    p8_error("assertion failed", "");
}

/* stop(message): end the program, showing the message when it is a string. */
NATIVE(n_stop)
{
    UNUSED;
    p8_error("stop", nargs && base[0].t == P8_STR ? base[0].u.s->s : "");
}

NATIVE(n_printh)
{
    UNUSED;
    char out[24];
    size_t length;
    const char *const s = shown(P8_ARG(0), 0, out, &length);
    fwrite(s, 1, length, stdout);
    putc('\n', stdout);
    return 0;
}

NATIVE(n_nop) { UNUSED; (void)base; (void)nargs; return 0; }
NATIVE(n_holdframe) { UNUSED; (void)base; (void)nargs; return 0; }
NATIVE(n_extcmd) { UNUSED; (void)base; (void)nargs; return 0; }

/* ---- drawing state ---- */

/* the end of the last line(), where line(x, y) starts from */
static struct { int16_t x, y, valid; } pen_end;

static void set_pen(const Val *base, int nargs, int i)
{
    if (i < nargs) p8g.pen = (uint8_t)whole(base, nargs, i, 0);
}

NATIVE(n_camera)
{
    UNUSED;
    const int x = whole(base, nargs, 0, 0), y = whole(base, nargs, 1, 0);
    base[0] = integer(p8g.cam_x);
    base[1] = integer(p8g.cam_y);
    p8g.cam_x = (int16_t)x;
    p8g.cam_y = (int16_t)y;
    return 2;
}

static int within(int v) { return v < 0 ? 0 : v > P8_W ? P8_W : v; }

NATIVE(n_clip)
{
    UNUSED;
    int x0 = 0, y0 = 0, x1 = P8_W, y1 = P8_H;
    if (nargs) {
        const int x = whole(base, nargs, 0, 0), y = whole(base, nargs, 1, 0);
        x0 = x < 0 ? 0 : x;
        y0 = y < 0 ? 0 : y;
        x1 = x + whole(base, nargs, 2, 0);
        y1 = y + whole(base, nargs, 3, 0);
        if (x1 > P8_W) x1 = P8_W;
        if (y1 > P8_H) y1 = P8_H;
        if (x1 < 0) x1 = 0;
        if (y1 < 0) y1 = 0;
        if (truthy(base, nargs, 4)) {
            if (x0 < p8g.clip_x0) x0 = p8g.clip_x0;
            if (y0 < p8g.clip_y0) y0 = p8g.clip_y0;
            if (x1 > p8g.clip_x1) x1 = p8g.clip_x1;
            if (y1 > p8g.clip_y1) y1 = p8g.clip_y1;
        }
    }
    base[0] = integer(p8g.clip_x0);
    base[1] = integer(p8g.clip_y0);
    base[2] = integer(p8g.clip_x1 - p8g.clip_x0);
    base[3] = integer(p8g.clip_y1 - p8g.clip_y0);
    p8g.clip_x0 = (int16_t)x0;
    p8g.clip_y0 = (int16_t)y0;
    p8g.clip_x1 = (int16_t)x1;
    p8g.clip_y1 = (int16_t)y1;
    return 4;
}

NATIVE(n_color)
{
    UNUSED;
    const int colour = nargs == 1 ? whole(base, nargs, 0, 6) : 6;
    base[0] = integer(p8g.pen);
    p8g.pen = (uint8_t)colour;
    return 1;
}

NATIVE(n_cursor)
{
    UNUSED;
    const int x = whole(base, nargs, 0, 0), y = whole(base, nargs, 1, 0);
    set_pen(base, nargs, 2);
    base[0] = integer(p8g.cur_x);
    base[1] = integer(p8g.cur_y);
    p8g.cur_x = p8g.margin = (int16_t)x;
    p8g.cur_y = (int16_t)y;
    return 2;
}

/* the integer bits are the 4x4 pattern; the first fraction bit leaves the
 * pattern's pixels alone */
NATIVE(n_fillp)
{
    UNUSED;
    const fix32_t p = number(base, nargs, 0);
    p8g.fillp = (uint16_t)((uint32_t)p >> 16);
    p8g.fillp_clear = (uint8_t)((uint32_t)p >> 15 & 1u);
    return 0;
}

static void reset_transparency(void)
{
    for (int c = 0; c < 16; c++) p8g.pal_draw[c] = (uint8_t)((p8g.pal_draw[c] & 15) | (c ? 0 : 0x10));
}

/* one entry of the draw (0) or screen (1) palette; returns its previous colour */
static int set_entry(int c, int colour, int palette)
{
    c &= 15;
    if (palette == 0) {
        const int old = p8g.pal_draw[c];
        p8g.pal_draw[c] = (uint8_t)((old & 0x10) | (colour & 15));
        return old & 15;
    }
    if (palette == 1) {
        const int old = p8g.pal_screen[c];
        p8g.pal_screen[c] = (uint8_t)colour;
        return old & 15;
    }
    return 0;
}

NATIVE(n_pal)
{
    UNUSED;
    /* pal() resets both palettes and the transparency, pal(0) or pal(nil) the
     * draw palette, pal(1) the screen palette */
    if (!nargs || (nargs == 1 && base[0].t != P8_TAB)) {
        const int which = nargs ? whole(base, nargs, 0, 0) : 0;
        const int draw = !nargs || which == 0, screen = !nargs || which == 1;
        for (int c = 0; c < 16; c++) {
            if (draw) p8g.pal_draw[c] = (uint8_t)c;
            if (screen) p8g.pal_screen[c] = (uint8_t)c;
        }
        if (draw) reset_transparency();
        p8_gfx_pal_changed();
        return 0;
    }
    if (base[0].t == P8_TAB) {
        const Tab *const t = base[0].u.t;
        const int palette = whole(base, nargs, 1, 0);
        for (int c = 0; c < 16; c++) {
            const Val v = p8_tab_geti(t, c);
            if (v.t != P8_NIL) set_entry(c, whole(&v, 1, 0, 0), palette);
        }
        p8_gfx_pal_changed();
        return 0;
    }
    const int old = set_entry(whole(base, nargs, 0, 0), whole(base, nargs, 1, 0), whole(base, nargs, 2, 0));
    p8_gfx_pal_changed();
    return one(base, fix32_from_int(old));
}

NATIVE(n_palt)
{
    UNUSED;
    if (!nargs) {
        reset_transparency();
        p8_gfx_pal_changed();
        return 0;
    }
    if (nargs == 1) {
        /* a bit per colour, colour 0 in the highest of the 16 */
        const unsigned bits = (unsigned)whole(base, nargs, 0, 0);
        for (int c = 0; c < 16; c++)
            p8g.pal_draw[c] = (uint8_t)((p8g.pal_draw[c] & 15) | (bits >> (15 - c) & 1 ? 0x10 : 0));
        p8_gfx_pal_changed();
        return 0;
    }
    const int c = whole(base, nargs, 0, 0) & 15;
    const int old = (p8g.pal_draw[c] & 0x10) != 0;
    p8g.pal_draw[c] = (uint8_t)((p8g.pal_draw[c] & 15) | (P8_TRUTHY(base[1]) ? 0x10 : 0));
    p8_gfx_pal_changed();
    base[0] = V_BOOL(old);
    return 1;
}

/* ---- drawing ---- */

#define A(i) whole(base, nargs, i, 0)

NATIVE(n_cls)
{
    UNUSED;
    p8_gfx_cls(nargs == 1 ? A(0) : 0);
    pen_end.valid = 0;
    return 0;
}

NATIVE(n_pget)
{
    UNUSED;
    return one(base, fix32_from_int(p8_gfx_pget(A(0), A(1))));
}

NATIVE(n_pset)
{
    UNUSED;
    set_pen(base, nargs, 2);
    p8_gfx_pset(A(0), A(1), p8g.pen);
    return 0;
}

NATIVE(n_line)
{
    UNUSED;
    if (nargs >= 4) {
        set_pen(base, nargs, 4);
        p8_gfx_line(A(0), A(1), A(2), A(3), p8g.pen);
        pen_end.x = (int16_t)A(2);
        pen_end.y = (int16_t)A(3);
        pen_end.valid = 1;
    } else if (nargs >= 2) {
        set_pen(base, nargs, 2);
        if (pen_end.valid) p8_gfx_line(pen_end.x, pen_end.y, A(0), A(1), p8g.pen);
        pen_end.x = (int16_t)A(0);
        pen_end.y = (int16_t)A(1);
        pen_end.valid = 1;
    } else {
        set_pen(base, nargs, 0);
        pen_end.valid = 0;
    }
    return 0;
}

static int rectangle(Val *base, int nargs, int fill)
{
    set_pen(base, nargs, 4);
    p8_gfx_rect(A(0), A(1), A(2), A(3), p8g.pen, fill);
    return 0;
}

NATIVE(n_rect) { UNUSED; return rectangle(base, nargs, 0); }
NATIVE(n_rectfill) { UNUSED; return rectangle(base, nargs, 1); }

static int circle(Val *base, int nargs, int fill)
{
    set_pen(base, nargs, 3);
    p8_gfx_circ(A(0), A(1), whole(base, nargs, 2, 4), p8g.pen, fill);
    return 0;
}

NATIVE(n_circ) { UNUSED; return circle(base, nargs, 0); }
NATIVE(n_circfill) { UNUSED; return circle(base, nargs, 1); }

static int ellipse(Val *base, int nargs, int fill)
{
    set_pen(base, nargs, 4);
    p8_gfx_oval(A(0), A(1), A(2), A(3), p8g.pen, fill);
    return 0;
}

NATIVE(n_oval) { UNUSED; return ellipse(base, nargs, 0); }
NATIVE(n_ovalfill) { UNUSED; return ellipse(base, nargs, 1); }

static int rounded(Val *base, int nargs, int fill)
{
    set_pen(base, nargs, 5);
    p8_gfx_rrect(A(0), A(1), A(2), A(3), A(4), p8g.pen, fill);
    return 0;
}

NATIVE(n_rrect) { UNUSED; return rounded(base, nargs, 0); }
NATIVE(n_rrectfill) { UNUSED; return rounded(base, nargs, 1); }

/* spr(n, x, y, width, height, flip x, flip y): sizes in sprites, fractions
 * allowed */
NATIVE(n_spr)
{
    UNUSED;
    /* a width given alone leaves no height */
    const fix32_t w = p8_arg_num(base, nargs, 3, FIX32_ONE);
    const fix32_t h = p8_arg_num(base, nargs, 4, nargs == 4 ? 0 : FIX32_ONE);
    p8_gfx_spr(A(0), A(1), A(2), w >> 13, h >> 13, truthy(base, nargs, 5), truthy(base, nargs, 6));
    return 0;
}

NATIVE(n_sspr)
{
    UNUSED;
    const int sw = A(2), sh = A(3);
    const int dw = whole(base, nargs, 6, sw), dh = whole(base, nargs, 7, sh);
    if (dw > 0 && dh > 0)
        p8_gfx_sspr(A(0), A(1), sw, sh, A(4), A(5), dw, dh, truthy(base, nargs, 8), truthy(base, nargs, 9));
    return 0;
}

NATIVE(n_map)
{
    UNUSED;
    p8_gfx_map(A(0), A(1), A(2), A(3), whole(base, nargs, 4, 128), whole(base, nargs, 5, 64), A(6));
    return 0;
}

/* tline(x0, y0, x1, y1, mx, my, mdx, mdy, layers); tline(bits) sets the
 * precision of the map position */
NATIVE(n_tline)
{
    UNUSED;
    if (nargs == 1) {
        p8g.tline_precision = (uint8_t)A(0);
        return 0;
    }
    if (nargs < 6) return 0; /* the map position is required */
    p8_gfx_tline(A(0), A(1), A(2), A(3), (uint32_t)number(base, nargs, 4), (uint32_t)number(base, nargs, 5),
                 (uint32_t)p8_arg_num(base, nargs, 6, FIX32_ONE / 8), (uint32_t)number(base, nargs, 7), A(8));
    return 0;
}

/* print(text), print(text, colour), print(text, x, y, colour) */
NATIVE(n_print)
{
    UNUSED;
    if (!nargs) return 0;
    int x = p8g.cur_x, y = p8g.cur_y, margin = p8g.margin;
    if (nargs >= 3) {
        x = margin = A(1);
        y = A(2);
        set_pen(base, nargs, 3);
    } else set_pen(base, nargs, 1);
    char out[24];
    size_t length;
    const char *const s = shown(base[0], 0, out, &length);
    int next_x = x, next_y = y;
    const int right = p8_gfx_print(s, (unsigned)length, x, y, p8g.pen, margin, &next_x, &next_y);
    p8g.margin = (int16_t)margin;
    p8g.cur_x = (int16_t)margin;
    p8g.cur_y = (int16_t)(next_y + 6);
    return one(base, fix32_from_int(right));
}

/* ---- sprite sheet, flags and map ---- */

NATIVE(n_sget)
{
    UNUSED;
    return one(base, fix32_from_int(p8_gfx_sget(A(0), A(1))));
}

NATIVE(n_sset)
{
    UNUSED;
    p8_gfx_sset(A(0), A(1), whole(base, nargs, 2, p8g.pen));
    return 0;
}

NATIVE(n_mget)
{
    UNUSED;
    return one(base, fix32_from_int(p8_gfx_mget(A(0), A(1))));
}

NATIVE(n_mset)
{
    UNUSED;
    p8_gfx_mset(A(0), A(1), A(2));
    return 0;
}

NATIVE(n_fget)
{
    UNUSED;
    const int flags = p8_gfx_fget(A(0));
    if (nargs != 2) return one(base, fix32_from_int(flags));
    const int bit = A(1);
    base[0] = V_BOOL(bit >= 0 && bit < 8 && (flags >> bit & 1));
    return 1;
}

NATIVE(n_fset)
{
    UNUSED;
    if (nargs >= 3) p8_gfx_fset(A(0), A(1) & 7, truthy(base, nargs, 2));
    else p8_gfx_fset(A(0), -1, A(1));
    return 0;
}

/* ---- buttons, time, sound ---- */

static int buttons(Val *base, int nargs, unsigned held)
{
    if (!nargs || base[0].t == P8_NIL) return one(base, fix32_from_int((int)held));
    const int i = A(0), player = A(1);
    base[0] = V_BOOL(!player && i >= 0 && i < 16 && (held >> i & 1u));
    return 1;
}

NATIVE(n_btn) { UNUSED; return buttons(base, nargs, p8_buttons); }
NATIVE(n_btnp) { UNUSED; return buttons(base, nargs, p8_btnp); }

static fix32_t seconds(void) { return (fix32_t)(uint32_t)(((uint64_t)p8_frames << 16) / p8_fps); }

NATIVE(n_time) { UNUSED; (void)nargs; return one(base, seconds()); }

NATIVE(n_sfx)
{
    UNUSED;
    const int offset = A(2), length = A(3);
    p8_audio_sfx(A(0), whole(base, nargs, 1, -1), offset, length > 0 ? offset + length : 32);
    return 0;
}

NATIVE(n_music)
{
    UNUSED;
    p8_audio_music(A(0), A(1), A(2));
    return 0;
}

NATIVE(n_stat)
{
    UNUSED;
    const int index = A(0);
    switch (index) {
    case 0: /* memory used, in KiB */
        return one(base, (fix32_t)(uint32_t)((uint64_t)(p8_heap_total_bytes() - p8_heap_free_bytes()) << 6));
    case 4: /* clipboard */
    case 6: /* parameter string */
        return text(base, "", 0);
    case 7:
    case 8:
        return one(base, fix32_from_int((int)p8_fps));
    case 9:
        return one(base, FIX32_ONE);
    case 57: /* music playing */
        base[0] = V_BOOL(p8_audio_stat(index));
        return 1;
    default:
        return one(base, (index >= 16 && index <= 26) || (index >= 46 && index <= 56)
                             ? fix32_from_int(p8_audio_stat(index)) : 0);
    }
}

/* ---- memory ---- */

/* Persistent data: 64 numbers, seen at 0x5e00. */
static struct { uint8_t open; char id[65]; uint8_t bytes[P8_CARTDATA_BYTES]; } cartdata;

__attribute__((weak)) int p8_cartdata_load(const char *id, uint8_t *bytes) { (void)id; (void)bytes; return 0; }
__attribute__((weak)) void p8_cartdata_save(const char *id, const uint8_t *bytes) { (void)id; (void)bytes; }

static void save_cartdata(void)
{
    if (cartdata.open) p8_cartdata_save(cartdata.id, cartdata.bytes);
}

static uint32_t load32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

NATIVE(n_cartdata)
{
    UNUSED;
    const Val v = P8_ARG(0);
    if (v.t != P8_STR) p8_error("cartdata needs a name", "");
    if (cartdata.open) {
        base[0] = V_BOOL(0); /* one name per run */
        return 1;
    }
    if (!v.u.s->len || v.u.s->len > 64) p8_error("bad cartdata name", "");
    memset(cartdata.id, 0, sizeof cartdata.id);
    memcpy(cartdata.id, v.u.s->s, v.u.s->len);
    memset(cartdata.bytes, 0, sizeof cartdata.bytes);
    cartdata.open = 1;
    base[0] = V_BOOL(p8_cartdata_load(cartdata.id, cartdata.bytes));
    return 1;
}

NATIVE(n_dget)
{
    UNUSED;
    const int i = A(0);
    return one(base, i >= 0 && i < 64 ? (fix32_t)load32(&cartdata.bytes[4 * i]) : 0);
}

NATIVE(n_dset)
{
    UNUSED;
    const int i = A(0);
    const uint32_t v = (uint32_t)number(base, nargs, 1);
    if (i < 0 || i >= 64) return 0;
    for (int b = 0; b < 4; b++) cartdata.bytes[4 * i + b] = (uint8_t)(v >> (8 * b));
    save_cartdata();
    return 0;
}

#ifdef P8_USES_MEM
/* The PICO-8 address space: the cartridge data, 0x4300 general use, 0x5e00
 * persistent data, 0x5f00 drawing state, 0x6000 the screen, 0x8000 free. */
static uint8_t mem_ram[0x6000 - P8_CART_BYTES];
static uint8_t mem_high[0x8000];

/* the drawing state seen at 0x5f00; -1: plain memory */
static int state_read(unsigned a)
{
    const unsigned r = a - 0x5f00u;
    if (r < 0x10) return p8g.pal_draw[r];
    if (r < 0x20) return p8g.pal_screen[r - 0x10];
    switch (r) {
    case 0x20: return p8g.clip_x0;
    case 0x21: return p8g.clip_y0;
    case 0x22: return p8g.clip_x1;
    case 0x23: return p8g.clip_y1;
    case 0x25: return p8g.pen;
    case 0x26: return p8g.cur_x & 255;
    case 0x27: return p8g.cur_y & 255;
    case 0x28: return p8g.cam_x & 255;
    case 0x29: return p8g.cam_x >> 8 & 255;
    case 0x2a: return p8g.cam_y & 255;
    case 0x2b: return p8g.cam_y >> 8 & 255;
    case 0x31: return p8g.fillp & 255;
    case 0x32: return p8g.fillp >> 8;
    case 0x33: return p8g.fillp_clear;
    case 0x38: case 0x39: case 0x3a: case 0x3b: return p8g.tline[r - 0x38];
    default: return -1;
    }
}

static int16_t with_byte(int16_t v, int high, unsigned byte)
{
    const unsigned u = (uint16_t)v;
    return (int16_t)(high ? (u & 0x00ffu) | byte << 8 : (u & 0xff00u) | byte);
}

static int state_write(unsigned a, unsigned v)
{
    const unsigned r = a - 0x5f00u;
    if (r < 0x10) {
        p8g.pal_draw[r] = (uint8_t)(v & 0x1f);
        p8_gfx_pal_changed();
        return 1;
    }
    if (r < 0x20) {
        p8g.pal_screen[r - 0x10] = (uint8_t)(v & 0x8f);
        return 1;
    }
    switch (r) {
    case 0x20: p8g.clip_x0 = (int16_t)within((int)v); return 1;
    case 0x21: p8g.clip_y0 = (int16_t)within((int)v); return 1;
    case 0x22: p8g.clip_x1 = (int16_t)within((int)v); return 1;
    case 0x23: p8g.clip_y1 = (int16_t)within((int)v); return 1;
    case 0x25: p8g.pen = (uint8_t)v; return 1;
    case 0x26: p8g.cur_x = (int16_t)v; return 1;
    case 0x27: p8g.cur_y = (int16_t)v; return 1;
    case 0x28: case 0x29: p8g.cam_x = with_byte(p8g.cam_x, r == 0x29, v); return 1;
    case 0x2a: case 0x2b: p8g.cam_y = with_byte(p8g.cam_y, r == 0x2b, v); return 1;
    case 0x31: case 0x32: p8g.fillp = (uint16_t)with_byte((int16_t)p8g.fillp, r == 0x32, v); return 1;
    case 0x33: p8g.fillp_clear = (uint8_t)(v & 1); return 1;
    case 0x38: case 0x39: case 0x3a: case 0x3b: p8g.tline[r - 0x38] = (uint8_t)v; return 1;
    default: return 0;
    }
}

static unsigned read8(unsigned a)
{
    a &= 0xffffu;
    if (a < P8_CART_BYTES) return p8_rom_u8(&p8_cart[a]);
    if (a >= 0x8000u) return mem_high[a - 0x8000u];
    if (a >= 0x6000u) return p8_screen[a - 0x6000u];
    if (a >= 0x5f00u) {
        const int v = state_read(a);
        if (v >= 0) return (unsigned)v;
    } else if (a >= 0x5e00u) return cartdata.bytes[a - 0x5e00u];
    return mem_ram[a - P8_CART_BYTES];
}

static void write8(unsigned a, unsigned v)
{
    a &= 0xffffu;
    v &= 255u;
    if (a < P8_CART_BYTES) {
#ifdef P8_CART_WRITABLE
        p8_cart[a] = (uint8_t)v;
#endif
        return;
    }
    if (a >= 0x8000u) mem_high[a - 0x8000u] = (uint8_t)v;
    else if (a >= 0x6000u) {
        P8_SCREEN_WRITE();
        p8_screen[a - 0x6000u] = (uint8_t)v;
    } else if (a >= 0x5f00u) {
        if (!state_write(a, v)) mem_ram[a - P8_CART_BYTES] = (uint8_t)v;
    } else if (a >= 0x5e00u) cartdata.bytes[a - 0x5e00u] = (uint8_t)v;
    else mem_ram[a - P8_CART_BYTES] = (uint8_t)v;
}

static int touches_cartdata(unsigned a, unsigned length)
{
    return length && a < 0x5f00u && a + length > 0x5e00u;
}

/* one value of `size` bytes, as peek, peek2 and peek4 give it */
static fix32_t read_value(unsigned a, int size)
{
    uint32_t v = 0;
    for (int i = 0; i < size; i++) v |= (uint32_t)read8(a + (unsigned)i) << (8 * i);
    return (fix32_t)(size == 4 ? v : v << 16);
}

static int peek(Val *base, int nargs, int size)
{
    const unsigned a = (unsigned)A(0);
    const int count = whole(base, nargs, 1, 1);
    if (count <= 0) return 0;
    room(base, count, "too many values to peek");
    for (int i = 0; i < count; i++) base[i] = num(read_value(a + (unsigned)(i * size), size));
    return count;
}

static int poke(Val *base, int nargs, int size)
{
    unsigned a = (unsigned)A(0);
    for (int i = 1; i < nargs; i++, a += (unsigned)size) {
        const uint32_t raw = (uint32_t)number(base, nargs, i);
        const uint32_t v = size == 4 ? raw : raw >> 16;
        for (int b = 0; b < size; b++) write8(a + (unsigned)b, v >> (8 * b));
        if (touches_cartdata(a & 0xffffu, (unsigned)size)) save_cartdata();
    }
    return 0;
}

NATIVE(n_peek) { UNUSED; return peek(base, nargs, 1); }
NATIVE(n_peek2) { UNUSED; return peek(base, nargs, 2); }
NATIVE(n_peek4) { UNUSED; return peek(base, nargs, 4); }
NATIVE(n_poke) { UNUSED; return poke(base, nargs, 1); }
NATIVE(n_poke2) { UNUSED; return poke(base, nargs, 2); }
NATIVE(n_poke4) { UNUSED; return poke(base, nargs, 4); }

/* The bytes of [a, a + length) when they are plain memory of one area, which
 * the screen, the RAM and the upper half are.  The draw state and the cartridge
 * data are not; nor is the cartridge, which may be in flash. */
static uint8_t *plain(unsigned a, unsigned length)
{
    if (a >= 0x8000u) return a + length <= 0x10000u ? &mem_high[a - 0x8000u] : NULL;
    if (a >= 0x6000u) return a + length <= 0x8000u ? &p8_screen[a - 0x6000u] : NULL;
    if (a >= P8_CART_BYTES && a + length <= 0x5e00u) return &mem_ram[a - P8_CART_BYTES];
    return NULL;
}

NATIVE(n_memcpy)
{
    UNUSED;
    const unsigned to = (unsigned)A(0) & 0xffffu, from = (unsigned)A(1) & 0xffffu;
    int length = A(2);
    if (length <= 0) return 0;
    if (length > 0x10000) length = 0x10000;
    uint8_t *const d = plain(to, (unsigned)length);
    if (d) {
        const uint8_t *const s = plain(from, (unsigned)length);
        const int cart = !s && from + (unsigned)length <= P8_CART_BYTES;
        if (s || cart) {
            if (to >= 0x6000u && to < 0x8000u) P8_SCREEN_WRITE();
            if (s) memmove(d, s, (size_t)length);
            else for (int i = 0; i < length; i++) d[i] = p8_rom_u8(&p8_cart[from + (unsigned)i]);
            return 0;
        }
    }
    if (to <= from) for (int i = 0; i < length; i++) write8(to + (unsigned)i, read8(from + (unsigned)i));
    else for (int i = length - 1; i >= 0; i--) write8(to + (unsigned)i, read8(from + (unsigned)i));
    if (touches_cartdata(to, (unsigned)length)) save_cartdata();
    return 0;
}

NATIVE(n_memset)
{
    UNUSED;
    const unsigned to = (unsigned)A(0) & 0xffffu, v = (unsigned)A(1);
    int length = A(2);
    if (length <= 0) return 0;
    if (length > 0x10000) length = 0x10000;
    uint8_t *const d = plain(to, (unsigned)length);
    if (d) {
        if (to >= 0x6000u && to < 0x8000u) P8_SCREEN_WRITE();
        memset(d, (int)(v & 255u), (size_t)length);
        return 0;
    }
    for (int i = 0; i < length; i++) write8(to + (unsigned)i, v);
    if (touches_cartdata(to, (unsigned)length)) save_cartdata();
    return 0;
}

/* the @, % and $ operators */
void p8_peek_p(Val *d, const Val *address, int size)
{
    *d = num(read_value((unsigned)whole(address, 1, 0, 0), size));
}
#else
static int no_memory(void) { p8_error("not built in", "peek"); }
NATIVE(n_peek) { UNUSED; (void)base; (void)nargs; return no_memory(); }
NATIVE(n_peek2) { UNUSED; (void)base; (void)nargs; return no_memory(); }
NATIVE(n_peek4) { UNUSED; (void)base; (void)nargs; return no_memory(); }
NATIVE(n_poke) { UNUSED; (void)base; (void)nargs; return no_memory(); }
NATIVE(n_poke2) { UNUSED; (void)base; (void)nargs; return no_memory(); }
NATIVE(n_poke4) { UNUSED; (void)base; (void)nargs; return no_memory(); }
NATIVE(n_memcpy) { UNUSED; (void)base; (void)nargs; return no_memory(); }
NATIVE(n_memset) { UNUSED; (void)base; (void)nargs; return no_memory(); }
void p8_peek_p(Val *d, const Val *address, int size) { (void)d; (void)address; (void)size; no_memory(); }
#endif

/* reload(destination, source, length): from the cartridge as built */
NATIVE(n_reload)
{
    UNUSED;
#ifdef P8_CART_RELOAD
    const unsigned to = (unsigned)A(0) & 0xffffu, from = (unsigned)A(1);
    int length = whole(base, nargs, 2, (int)P8_CART_BYTES);
    if (length > (int)P8_CART_BYTES) length = (int)P8_CART_BYTES;
    for (int i = 0; i < length; i++) {
        const unsigned a = from + (unsigned)i;
        if (a >= P8_CART_BYTES) break;
        const unsigned v = p8_rom_u8(&p8_cart_rom[a]);
#ifdef P8_USES_MEM
        write8(to + (unsigned)i, v);
#else
        if (to + (unsigned)i < P8_CART_BYTES) p8_cart[to + (unsigned)i] = (uint8_t)v;
#endif
    }
#else
    (void)base; (void)nargs;
#endif
    return 0;
}

/* ---- restart and save states ---- */

void p8_lib_restart(void)
{
    cartdata.open = 0;
    pen_end.valid = 0;
}

void p8_lib_state_io(p8_state_fn io, void *ctx)
{
    io(&rng_hi, sizeof rng_hi, ctx);
    io(&rng_lo, sizeof rng_lo, ctx);
    io(&cartdata, sizeof cartdata, ctx);
#ifdef P8_USES_MEM
    io(mem_ram, sizeof mem_ram, ctx);
    io(mem_high, sizeof mem_high, ctx);
#endif
    io(&pen_end, sizeof pen_end, ctx);
}
