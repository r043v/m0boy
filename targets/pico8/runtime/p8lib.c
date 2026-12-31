/* The PICO-8 functions the cartridges call (see p8_natives.def).  Semantics
 * follow femto8's p8_lua.c and lpico8lib.c. */
#include "p8rt.h"
#include "p8gfx.h"
#include "p8_audio.h"
#include "trigtables.h"
#include <string.h>
#if !defined(__arm__) && !defined(__XTENSA__)
#include <stdio.h>
#endif

#define NUM(i, def) p8_arg_num(base, nargs, (i), (def))
#define INT(i, def) p8_arg_int(base, nargs, (i), (def))
#define RET_NUM(x) do { base[0] = V_NUM(x); return 1; } while (0)
#define RET_INT(x) RET_NUM(fix32_from_int(x))
#define RET_BOOL(x) do { base[0] = V_BOOL(x); return 1; } while (0)

/* ------------------------------------------------------------------ math */
int n_abs(Val *base, int nargs, Clo *cl) { (void)cl; RET_NUM(fix32_abs(NUM(0, 0))); }
int n_ceil(Val *base, int nargs, Clo *cl) { (void)cl; RET_NUM(fix32_ceil(NUM(0, 0))); }
int n_flr(Val *base, int nargs, Clo *cl) { (void)cl; RET_NUM(fix32_flr(NUM(0, 0))); }
int n_max(Val *base, int nargs, Clo *cl) { (void)cl; RET_NUM(fix32_max(NUM(0, 0), NUM(1, 0))); }
int n_min(Val *base, int nargs, Clo *cl) { (void)cl; RET_NUM(fix32_min(NUM(0, 0), NUM(1, 0))); }
int n_mid(Val *base, int nargs, Clo *cl) { (void)cl; RET_NUM(fix32_mid(NUM(0, 0), NUM(1, 0), NUM(2, 0))); }
int n_sgn(Val *base, int nargs, Clo *cl) { (void)cl; RET_NUM(fix32_sgn(NUM(0, 0))); }
int n_band(Val *base, int nargs, Clo *cl) { (void)cl; RET_NUM(fix32_band(NUM(0, 0), NUM(1, 0))); }
int n_bor(Val *base, int nargs, Clo *cl) { (void)cl; RET_NUM(fix32_bor(NUM(0, 0), NUM(1, 0))); }
int n_bxor(Val *base, int nargs, Clo *cl) { (void)cl; RET_NUM(fix32_bxor(NUM(0, 0), NUM(1, 0))); }
int n_bnot(Val *base, int nargs, Clo *cl) { (void)cl; RET_NUM(fix32_bnot(NUM(0, 0))); }
int n_shl(Val *base, int nargs, Clo *cl) { (void)cl; RET_NUM(fix32_shl(NUM(0, 0), fix32_to_int(NUM(1, 0)))); }
int n_shr(Val *base, int nargs, Clo *cl) { (void)cl; RET_NUM(fix32_shr(NUM(0, 0), fix32_to_int(NUM(1, 0)))); }
int n_lshr(Val *base, int nargs, Clo *cl) { (void)cl; RET_NUM(fix32_lshr(NUM(0, 0), fix32_to_int(NUM(1, 0)))); }
int n_rotl(Val *base, int nargs, Clo *cl) { (void)cl; RET_NUM(fix32_rotl(NUM(0, 0), fix32_to_int(NUM(1, 0)))); }
int n_rotr(Val *base, int nargs, Clo *cl) { (void)cl; RET_NUM(fix32_rotr(NUM(0, 0), fix32_to_int(NUM(1, 0)))); }

static fix32_t sin_helper(fix32_t x) {
    int32_t xbits = x;
    int32_t b = (xbits & 0x4000) ? fix32_bnot(x) : xbits;
    int32_t a = (b & 0x3fff) + 2;
    int32_t idx = a >> 2;
    if (idx > 4095) idx = 4095;
    fix32_t ret = (fix32_t)((idx << 4) + p8_rom_u16(&sintable[idx]));
    return (xbits & 0x8000) ? ret : fix32_neg(ret);
}
int n_sin(Val *base, int nargs, Clo *cl) { (void)cl; RET_NUM(sin_helper(NUM(0, 0))); }
int n_cos(Val *base, int nargs, Clo *cl) { (void)cl; RET_NUM(sin_helper(fix32_sub(NUM(0, 0), 0x4000))); }

int n_atan2(Val *base, int nargs, Clo *cl) {
    (void)cl;
    const int32_t xbits = NUM(0, 0), ybits = NUM(1, 0);
    int32_t bits = 0x4000;
    if (xbits != 0) {
        int64_t ax = xbits < 0 ? -(int64_t)xbits : xbits, ay = ybits < 0 ? -(int64_t)ybits : ybits;
        int64_t q = (ay << 16) / ax;
        if (q > 0x10000) bits -= p8_rom_u16(&atantable[((int64_t)1 << 32) / q >> 5]);
        else bits = p8_rom_u16(&atantable[q >> 5]);
    }
    if (xbits < 0) bits = 0x8000 - bits;
    if (ybits > 0) bits = -bits & 0xffff;
    if (xbits != 0 && ybits == (int32_t)0x80000000) bits = -bits & 0xffff;
    RET_NUM(bits);
}

int n_sqrt(Val *base, int nargs, Clo *cl) {
    (void)cl;
    int64_t root = 0, x = (int64_t)NUM(0, 0) << 16;
    if (x > 0) /* from the highest even bit of x: the higher ones only shift a zero root */
        for (int64_t a = (int64_t)1 << ((63 - __builtin_clzll((uint64_t)x)) & ~1); a; a >>= 2, root >>= 1)
            if (x >= a + root) { x -= a + root; root += a << 1; }
    RET_NUM((int32_t)root);
}

/* random numbers: femto8's p8_seed_rng_state and rnd */
static uint32_t rng_hi, rng_lo;
void p8_seed_rng(uint32_t seed) {
    if (seed == 0) { rng_hi = 0x60009755u; rng_lo = 0xdeadbeefu; }
    else { seed &= 0x7fffffffu; rng_hi = seed ^ 0xbead29bau; rng_lo = seed; }
    for (int i = 0; i < 32; i++) {
        rng_hi = (rng_hi << 16) | (rng_hi >> 16);
        rng_hi += rng_lo;
        rng_lo += rng_hi;
    }
}

int n_rnd(Val *base, int nargs, Clo *cl) {
    (void)cl;
    rng_hi = (rng_hi << 16) | (rng_hi >> 16);
    rng_hi += rng_lo;
    rng_lo += rng_hi;
    if (nargs >= 1 && base[0].t == P8_TAB) {
        const int32_t len = p8_tab_len(base[0].u.t);
        if (len > 0) { base[0] = p8_tab_geti(base[0].u.t, (int32_t)((rng_hi >> 16) % (uint32_t)len) + 1); return 1; }
        base[0] = V_NIL;
        return 1;
    }
    const uint32_t max_fixed = nargs >= 1 ? (uint32_t)NUM(0, 0) : 0x10000u;
    RET_NUM((fix32_t)(max_fixed == 0 ? 0 : rng_hi % max_fixed));
}

int n_srand(Val *base, int nargs, Clo *cl) {
    (void)cl;
    const uint32_t prev = rng_lo;
    p8_seed_rng((uint32_t)NUM(0, 0));
    RET_NUM((fix32_t)prev);
}

int n_time(Val *base, int nargs, Clo *cl) {
    (void)cl; (void)nargs;
    RET_NUM((fix32_t)(((uint64_t)p8_frames << 16) / p8_fps));
}

/* ----------------------------------------------------------- types, text */
int n_getmetatable(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (!nargs) p8_error("missing argument to getmetatable", "");
    Tab *meta = base[0].t == P8_TAB ? p8_tab_meta(base[0].u.t) : NULL;
    base[0] = meta ? V_TAB(meta) : V_NIL;
    return 1;
}

int n_setmetatable(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (nargs < 2 || base[0].t != P8_TAB || (base[1].t != P8_TAB && base[1].t != P8_NIL))
        p8_error("bad arguments to setmetatable", "");
    p8_tab_set_meta(base[0].u.t, base[1].t == P8_TAB ? base[1].u.t : NULL);
    return 1;
}

int n_type(Val *base, int nargs, Clo *cl) {
    (void)cl;
    static const char *const names[] = { "nil", "boolean", "number", "string", "table", "function", "function", "thread" };
    if (!nargs) p8_error("bad argument to type", "");
    const char *s = names[base[0].t];
    base[0] = V_STR(p8_str_new(s, strlen(s)));
    return 1;
}

static Val str_val(const char *s, size_t len) { return V_STR(p8_str_new(s, len)); }

/* tostr(number, flags): 1 the 16.16 bits in hex, 2 the bits as one integer, 3 both */
static int raw_to_str(char *buf, uint32_t bits, unsigned flags) {
    int n = 0;
    if (flags & 1) {
        buf[n++] = '0';
        buf[n++] = 'x';
        for (int i = 28; i >= 0; i -= 4) {
            if (i == 12 && !(flags & 2)) buf[n++] = '.';
            buf[n++] = "0123456789abcdef"[(bits >> i) & 15];
        }
        return n;
    }
    uint32_t u = bits >> 31 ? 0u - bits : bits;
    char digits[10];
    int count = 0;
    do { digits[count++] = (char)('0' + u % 10); u /= 10; } while (u);
    if (bits >> 31) buf[n++] = '-';
    while (count) buf[n++] = digits[--count];
    return n;
}

int n_tostr(Val *base, int nargs, Clo *cl) {
    (void)cl;
    char buf[24];
    if (!nargs) { base[0] = str_val("", 0); return 1; }
    if (nargs > 1 && base[0].t == P8_NUM) {
        const unsigned flags = base[1].t == P8_NUM ? (unsigned)fix32_to_int(base[1].u.n) & 3u : base[1].t == P8_BOOL && base[1].u.b;
        if (flags) {
            const int n = raw_to_str(buf, (uint32_t)base[0].u.n, flags);
            base[0] = str_val(buf, (size_t)n);
            return 1;
        }
    }
    switch (base[0].t) {
    case P8_NUM: { int n = p8_fix_to_str(buf, base[0].u.n); base[0] = str_val(buf, (size_t)n); return 1; }
    case P8_STR: return 1;
    case P8_BOOL: base[0] = base[0].u.b ? str_val("true", 4) : str_val("false", 5); return 1;
    case P8_NIL: base[0] = str_val("[nil]", 5); return 1;
    case P8_TAB: base[0] = str_val("[table]", 7); return 1;
    default: base[0] = str_val("[function]", 10); return 1;
    }
}

int n_tonum(Val *base, int nargs, Clo *cl) {
    (void)cl; (void)nargs;
    int ok;
    if (base[0].t == P8_BOOL) RET_INT(base[0].u.b ? 1 : 0);
    const fix32_t n = p8_tonumber_slow(base[0], &ok);
    if (!ok) return 0;
    RET_NUM(n);
}

/* split(string, [separator or chunk size], [convert numbers]) */
int n_split(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (!nargs || base[0].t == P8_NIL) return 0;
    if (base[0].t != P8_STR && base[0].t != P8_NUM) p8_error("bad argument to split", "");
    if (base + 3 > p8_stack + P8_STACK_VALS) p8_error("stack overflow", "");
    uint32_t size = 0;
    char needle = ',';
    if (nargs > 1 && base[1].t == P8_NUM) {
        const int n = fix32_to_int(base[1].u.n);
        size = n > 0 ? (uint32_t)n : 1;
    } else if (nargs > 1 && base[1].t == P8_STR) needle = base[1].u.s->len ? base[1].u.s->s[0] : 0;
    const int convert = nargs < 3 || P8_TRUTHY(base[2]);
    if (base[0].t == P8_NUM) {
        char buf[16];
        const int len = p8_fix_to_str(buf, base[0].u.n);
        base[0] = str_val(buf, (size_t)len);
    }
    /* the string, the table and the field stay below the collector's top */
    Val *const top = p8_top;
    if (p8_top < base + 3) p8_top = base + 3;
    base[1] = base[2] = p8_k_false;
    base[1] = V_TAB(p8_tab_new(0, 0));
    const Str *const source = base[0].u.s;
    const uint32_t end = source->len + (!size && needle);
    int32_t count = 0;
    for (uint32_t at = 0; at < end;) {
        uint32_t next = at + (size ? size : 1);
        if (!size && needle) {
            const char *hit = at < source->len ? memchr(source->s + at, needle, source->len - at) : 0;
            next = hit ? (uint32_t)(hit - source->s) : source->len;
        }
        if (next > source->len) next = source->len;
        base[2] = V_STR(p8_str_sub(source, at, next - at));
        if (convert) {
            int ok;
            const fix32_t n = p8_tonumber_slow(base[2], &ok);
            if (ok) base[2] = V_NUM(n);
        }
        p8_tab_seti(base[1].u.t, ++count, base[2]);
        at = next + (!size && needle);
    }
    base[0] = base[1];
    p8_top = top;
    return 1;
}

int n_chr(Val *base, int nargs, Clo *cl) {
    (void)cl;
    char buf[32];
    if (nargs > (int)sizeof buf) nargs = sizeof buf;
    for (int i = 0; i < nargs; i++) buf[i] = (char)(uint8_t)fix32_to_int(NUM(i, 0));
    base[0] = str_val(buf, (size_t)nargs);
    return 1;
}

int n_ord(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (nargs < 1 || base[0].t != P8_STR) return 0;
    const int n = nargs >= 2 ? fix32_to_int(NUM(1, 0)) - 1 : 0;
    if (n < 0 || (uint32_t)n >= base[0].u.s->len) return 0;
    RET_INT((uint8_t)base[0].u.s->s[n]);
}

int n_sub(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (nargs < 1 || (base[0].t != P8_STR && base[0].t != P8_NUM)) p8_error("bad argument to sub", "");
    Val v = base[0];
    char buf[16];
    const char *str;
    int str_len;
    if (v.t == P8_NUM) { str_len = p8_fix_to_str(buf, v.u.n); str = buf; }
    else { str = v.u.s->s; str_len = (int)v.u.s->len; }
    int start = INT(1, 0), end = INT(2, -1);
    const Str *source = v.t == P8_STR ? v.u.s : 0;
    if (start < 1) start = 1;
    if (start > str_len + 1) start = str_len + 1;
    int len;
    if (end == -1) len = str_len - start + 1;
    else {
        if (end < 0) end = str_len + end + 1;
        if (end < 1) end = 1;
        if (end > str_len) end = str_len;
        len = end - start + 1;
    }
    if (len < 0) len = 0;
    base[0] = source ? V_STR(p8_str_sub(source, (size_t)(start - 1), (size_t)len)) : str_val(str + start - 1, (size_t)len);
    return 1;
}

int n_assert(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (nargs < 1 || !P8_TRUTHY(base[0])) {
        static char text[48];
        const char *msg = "assertion failed";
        if (nargs >= 2 && base[1].t == P8_STR) {
            const unsigned n = base[1].u.s->len < sizeof text - 1 ? base[1].u.s->len : (unsigned)sizeof text - 1;
            memcpy(text, base[1].u.s->s, n);
            text[n] = 0;
            msg = text;
        }
        p8_error(msg, "");
    }
    return nargs;
}

int n_select(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (nargs >= 1 && base[0].t == P8_STR) RET_INT(nargs - 1); /* select("#", ...) */
    int n = INT(0, 1);
    if (n < 0) n = nargs + n; /* from the end */
    if (n < 1 || n >= nargs) return 0;
    for (int i = n; i < nargs; i++) base[i - n] = base[i];
    return nargs - n;
}

int n_unpack(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (nargs < 1 || base[0].t != P8_TAB) p8_error("bad argument to unpack", "");
    const Tab *t = base[0].u.t;
    const int first = INT(1, 1), last = INT(2, p8_tab_len(t));
    if (last < first) return 0;
    if (last - first + 1 > 16) p8_error("too many values to unpack", "");
    for (int i = first; i <= last; i++) base[i - first] = p8_tab_geti(t, i);
    return last - first + 1;
}

/* pack(...): the arguments in a new table, their count in n */
int n_pack(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (base + nargs + 2 > p8_stack + P8_STACK_VALS) p8_error("stack overflow", "");
    /* the arguments, the table and the key stay below the collector's top */
    Val *const top = p8_top;
    if (p8_top < base + nargs + 2) p8_top = base + nargs + 2;
    base[nargs] = base[nargs + 1] = p8_k_false;
    base[nargs] = V_TAB(p8_tab_new(0, 0));
    for (int i = 0; i < nargs; i++) p8_tab_seti(base[nargs].u.t, i + 1, base[i]);
    base[nargs + 1] = str_val("n", 1);
    p8_set(base[nargs], base[nargs + 1], V_NUM(fix32_from_int(nargs)));
    base[0] = base[nargs];
    p8_top = top;
    return 1;
}

static int n_inext(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (nargs < 2 || base[0].t != P8_TAB || base[1].t != P8_NUM) p8_error("bad argument to ipairs", "");
    const int i = fix32_to_int(base[1].u.n) + 1;
    const Val v = p8_tab_geti(base[0].u.t, i);
    if (v.t == P8_NIL) { base[0] = V_NIL; return 1; }
    base[0] = V_NUM(fix32_from_int(i));
    base[1] = v;
    return 2;
}

int n_ipairs(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (nargs < 1 || base[0].t != P8_TAB) p8_error("bad argument to ipairs", "");
    const Val t = base[0];
    base[0] = V_CFN(n_inext);
    base[1] = t;
    base[2] = V_NUM(0);
    return 3;
}

/* stop([message]): the cartridge ends here */
int n_stop(Val *base, int nargs, Clo *cl) {
    (void)cl;
    static char message[64];
    message[0] = 0;
    if (nargs && base[0].t == P8_STR) {
        const size_t n = base[0].u.s->len < sizeof message - 1 ? base[0].u.s->len : sizeof message - 1;
        memcpy(message, base[0].u.s->s, n);
        message[n] = 0;
    }
    p8_error("stop", message);
    return 0;
}

/* requests to PICO-8's own shell (recording, screenshots, frame hold): nothing to do here */
int n_holdframe(Val *base, int nargs, Clo *cl) { (void)base; (void)nargs; (void)cl; return 0; }
int n_extcmd(Val *base, int nargs, Clo *cl) { (void)base; (void)nargs; (void)cl; return 0; }

int n_next(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (nargs < 1 || base[0].t != P8_TAB) p8_error("bad argument to next", "");
    Val k, v;
    if (!p8_tab_next(base[0].u.t, nargs >= 2 ? base[1] : V_NIL, &k, &v)) { base[0] = V_NIL; return 1; }
    base[0] = k;
    base[1] = v;
    return 2;
}

int n_pairs(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (nargs < 1) p8_error("bad argument to pairs", "");
    Val t = base[0];
    base[0] = V_CFN(n_next);
    base[1] = t;
    base[2] = V_NIL;
    return 3;
}

/* -------------------------------------------------------------- graphics */
int p8_gfx_pget(int x, int y);
void p8_gfx_pset(int x, int y, int col);
void p8_gfx_rectfill(int x0, int y0, int x1, int y1, int col);
void p8_gfx_rect(int x0, int y0, int x1, int y1, int col);
void p8_gfx_line(int x0, int y0, int x1, int y1, int col);
void p8_gfx_circ(int x, int y, int r, int col);
void p8_gfx_circfill(int x, int y, int r, int col);
void p8_gfx_sprites(int n, int x, int y, int w, int h, int flip_x, int flip_y);
void p8_gfx_sspr(int sx, int sy, int sw, int sh, int dx, int dy, int dw, int dh, int flip_x, int flip_y);
void p8_gfx_map(int celx, int cely, int sx, int sy, int celw, int celh, int layer);
int p8_gfx_mget(int celx, int cely);

/* count(t [, v]): #t, or how many of t[1..#t] equal v; nil without a table */
int n_count(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (nargs < 1 || base[0].t != P8_TAB) { base[0] = V_NIL; return 1; }
    Val len;
    p8_len_p(&len, &base[0]);
    if (nargs < 2 || base[1].t == P8_NIL) { base[0] = len; return 1; }
    const int n = len.t == P8_NUM ? fix32_to_int(len.u.n) : 0;
    int found = 0;
    for (int i = 1; i <= n; i++) {
        const Val key = V_NUM(fix32_from_int(i));
        Val value;
        const char *err = p8_get_p(&value, &base[0], &key);
        if (err) p8_error("attempt to index a", "value");
        found += p8_eq_p(&value, &base[1]) == 1;
    }
    RET_INT(found);
}

/* add, del and deli: the order of reads and writes is the one a Lua loop over
 * t would have, so metamethods and holes behave the same. */
static Val seq_get(const Val *t, int i) {
    if (!p8_tab_meta(t->u.t)) return p8_tab_geti(t->u.t, i);
    const Val key = V_NUM(fix32_from_int(i));
    Val value;
    const char *err = p8_get_p(&value, t, &key);
    if (err) p8_error("attempt to index a", "value");
    return value;
}

static void seq_set(const Val *t, int i, const Val *v) {
    if (!p8_tab_meta(t->u.t)) { p8_tab_seti(t->u.t, i, *v); return; }
    const Val key = V_NUM(fix32_from_int(i));
    p8_set_p(t, &key, v);
}

static int seq_len(const Val *t) {
    Val len;
    p8_len_p(&len, t);
    if (len.t != P8_NUM) p8_error("'for' limit must be a number", "");
    return fix32_to_int(len.u.n);
}

/* add(t, v [, i]) */
int n_add(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (nargs < 1 || base[0].t != P8_TAB) return 0;
    const Val v = nargs > 1 ? base[1] : V_NIL;
    if (nargs < 3 || base[2].t == P8_NIL) seq_set(base, seq_len(base) + 1, &v);
    else {
        if (base[2].t != P8_NUM) p8_error("'for' limit must be a number", "");
        const fix32_t at = base[2].u.n;
        for (int j = seq_len(base); fix32_from_int(j) >= at; j--) {
            const Val moved = seq_get(base, j);
            seq_set(base, j + 1, &moved);
        }
        const Val key = base[2];
        p8_set_p(base, &key, &v);
    }
    base[0] = v;
    return 1;
}

/* del(t, v): the first element equal to v goes, the ones after it move down */
int n_del(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (nargs < 1 || base[0].t != P8_TAB) return 0;
    const Val v = nargs > 1 ? base[1] : V_NIL;
    const int n = seq_len(base);
    int found = 0;
    for (int i = 1; i <= n; i++) {
        if (!found) {
            const Val at = seq_get(base, i);
            found = p8_eq_p(&at, &v) == 1;
        }
        if (found) {
            const Val next = seq_get(base, i + 1);
            seq_set(base, i, &next);
        }
    }
    if (!found) return 0;
    base[0] = v;
    return 1;
}

/* deli(t [, i]): the element at i, #t by default */
int n_deli(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (nargs < 1 || base[0].t != P8_TAB) return 0;
    const int n = seq_len(base);
    fix32_t at = fix32_from_int(n);
    if (nargs > 1 && base[1].t != P8_NIL) {
        if (base[1].t != P8_NUM) p8_error("attempt to compare number with", "value");
        at = base[1].u.n;
    }
    if (at < fix32_from_int(1) || at > fix32_from_int(n)) { base[0] = V_NIL; return 1; }
    const Val key = V_NUM(at);
    Val v;
    const char *err = p8_get_p(&v, base, &key);
    if (err) p8_error("attempt to index a", "value");
    /* the removed value stays reachable while the others move */
    Val *const top = p8_top;
    base[1] = v;
    if (p8_top < base + 2) p8_top = base + 2;
    for (fix32_t j = at; j <= fix32_from_int(n); j += fix32_from_int(1)) {
        const Val from = V_NUM(j + fix32_from_int(1)), to = V_NUM(j);
        Val next;
        err = p8_get_p(&next, base, &from);
        if (err) p8_error("attempt to index a", "value");
        p8_set_p(base, &to, &next);
    }
    p8_top = top;
    base[0] = base[1];
    return 1;
}

int n_nop(Val *base, int nargs, Clo *cl) { (void)base; (void)nargs; (void)cl; return 0; }

#define PEN(i) (nargs > (i) ? (p8g.pen = (uint8_t)INT(i, 0), INT(i, 0)) : p8g.pen)

int n_cls(Val *base, int nargs, Clo *cl) { (void)cl; p8_gfx_cls(nargs == 1 ? INT(0, 0) : 0); return 0; }

/* fillp([pattern]): the integer part is the pattern, .5 makes its pixels
 * transparent; the sprite and secondary palette flags are not supported */
int n_fillp(Val *base, int nargs, Clo *cl) {
    (void)cl;
    const uint32_t v = (uint32_t)NUM(0, 0);
    p8g.fillp = (uint16_t)(v >> 16);
    p8g.fillp_clear = (uint8_t)(v >> 15 & 1);
    return 0;
}

int n_color(Val *base, int nargs, Clo *cl) {
    (void)cl;
    const int prev = p8g.pen;
    p8g.pen = (uint8_t)(nargs == 1 ? INT(0, 0) : 6);
    RET_INT(prev);
}

int n_camera(Val *base, int nargs, Clo *cl) {
    (void)cl;
    const int px = p8g.cam_x, py = p8g.cam_y;
    p8g.cam_x = (int16_t)(nargs >= 1 ? INT(0, 0) : 0);
    p8g.cam_y = (int16_t)(nargs >= 2 ? INT(1, 0) : 0);
    base[0] = V_NUM(fix32_from_int(px));
    base[1] = V_NUM(fix32_from_int(py));
    return 2;
}

int n_clip(Val *base, int nargs, Clo *cl) {
    (void)cl;
    const int px0 = p8g.clip_x0, py0 = p8g.clip_y0, px1 = p8g.clip_x1, py1 = p8g.clip_y1;
    if (!nargs) { p8g.clip_x0 = 0; p8g.clip_y0 = 0; p8g.clip_x1 = P8_W; p8g.clip_y1 = P8_H; }
    else {
        int x0 = INT(0, 0), y0 = INT(1, 0), x1 = x0 + INT(2, 0), y1 = y0 + INT(3, 0);
        int cx0 = 0, cy0 = 0, cx1 = P8_W, cy1 = P8_H;
        if (nargs >= 5 && P8_TRUTHY(base[4])) { cx0 = px0; cy0 = py0; cx1 = px1; cy1 = py1; }
        if (x0 < cx0) x0 = cx0;
        if (y0 < cy0) y0 = cy0;
        if (x1 > cx1) x1 = cx1;
        if (y1 > cy1) y1 = cy1;
        p8g.clip_x0 = (int16_t)x0; p8g.clip_y0 = (int16_t)y0;
        p8g.clip_x1 = (int16_t)(x1 < 0 ? 0 : x1); p8g.clip_y1 = (int16_t)(y1 < 0 ? 0 : y1);
    }
    base[0] = V_NUM(fix32_from_int(px0));
    base[1] = V_NUM(fix32_from_int(py0));
    base[2] = V_NUM(fix32_from_int(px1 - px0));
    base[3] = V_NUM(fix32_from_int(py1 - py0));
    return 4;
}

int n_cursor(Val *base, int nargs, Clo *cl) {
    (void)cl;
    const int px = p8g.cur_x, py = p8g.cur_y;
    p8g.cur_x = (int16_t)(nargs >= 1 ? INT(0, 0) : 0);
    p8g.cur_y = (int16_t)(nargs >= 2 ? INT(1, 0) : 0);
    p8g.margin = p8g.cur_x;
    if (nargs >= 3) p8g.pen = (uint8_t)INT(2, 0);
    base[0] = V_NUM(fix32_from_int(px));
    base[1] = V_NUM(fix32_from_int(py));
    return 2;
}

int n_fget(Val *base, int nargs, Clo *cl) {
    (void)cl;
    const int flags = p8_rom_u8(&p8_cart[0x3000 + (INT(0, 0) & 255)]);
    if (nargs == 2) RET_BOOL(flags & (1 << INT(1, 0)));
    RET_INT(flags);
}

int n_pset(Val *base, int nargs, Clo *cl) {
    (void)cl;
    p8_gfx_pset(INT(0, 0), INT(1, 0), PEN(2));
    return 0;
}

int n_pget(Val *base, int nargs, Clo *cl) { (void)cl; RET_INT(p8_gfx_pget(INT(0, 0), INT(1, 0))); }

static void box_args(const Val *base, int nargs, int *l, int *t, int *r, int *b, int *col) {
    const int x0 = INT(0, 0), y0 = INT(1, 0), x1 = INT(2, 0), y1 = INT(3, 0);
    *l = x0 < x1 ? x0 : x1;
    *r = x0 < x1 ? x1 : x0;
    *t = y0 < y1 ? y0 : y1;
    *b = y0 < y1 ? y1 : y0;
    *col = PEN(4);
}

int n_rect(Val *base, int nargs, Clo *cl) {
    (void)cl;
    int l, t, r, b, c;
    box_args(base, nargs, &l, &t, &r, &b, &c);
    p8_gfx_rect(l, t, r, b, c);
    return 0;
}

int n_rectfill(Val *base, int nargs, Clo *cl) {
    (void)cl;
    int l, t, r, b, c;
    box_args(base, nargs, &l, &t, &r, &b, &c);
    p8_gfx_rectfill(l, t, r, b, c);
    return 0;
}

int n_line(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (nargs >= 4) p8_gfx_line(INT(0, 0), INT(1, 0), INT(2, 0), INT(3, 0), PEN(4));
    return 0;
}

int n_circ(Val *base, int nargs, Clo *cl) {
    (void)cl;
    p8_gfx_circ(INT(0, 0), INT(1, 0), INT(2, 4), PEN(3));
    return 0;
}

int n_oval(Val *base, int nargs, Clo *cl) {
    (void)cl;
    p8_gfx_oval(INT(0, 0), INT(1, 0), INT(2, 0), INT(3, 0), PEN(4), 0);
    return 0;
}

int n_ovalfill(Val *base, int nargs, Clo *cl) {
    (void)cl;
    p8_gfx_oval(INT(0, 0), INT(1, 0), INT(2, 0), INT(3, 0), PEN(4), 1);
    return 0;
}

int n_rrect(Val *base, int nargs, Clo *cl) {
    (void)cl;
    p8_gfx_rrect(INT(0, 0), INT(1, 0), INT(2, 0), INT(3, 0), INT(4, 0), PEN(5), 0);
    return 0;
}

int n_rrectfill(Val *base, int nargs, Clo *cl) {
    (void)cl;
    p8_gfx_rrect(INT(0, 0), INT(1, 0), INT(2, 0), INT(3, 0), INT(4, 0), PEN(5), 1);
    return 0;
}

/* tline(x0, y0, x1, y1, mx, my, [mdx, mdy, layers]), or tline(precision) */
int n_tline(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (nargs == 1) { p8g.tline_precision = (uint8_t)(INT(0, 13) & 31); return 0; }
    if (nargs < 6) return 0;
    p8_gfx_tline(INT(0, 0), INT(1, 0), INT(2, 0), INT(3, 0), (uint32_t)NUM(4, 0), (uint32_t)NUM(5, 0),
                 (uint32_t)NUM(6, 0x2000), (uint32_t)NUM(7, 0), INT(8, 0));
    return 0;
}

int n_sget(Val *base, int nargs, Clo *cl) { (void)cl; RET_INT(p8_gfx_sget(INT(0, 0), INT(1, 0))); }

int n_circfill(Val *base, int nargs, Clo *cl) {
    (void)cl;
    p8_gfx_circfill(INT(0, 0), INT(1, 0), INT(2, 4), PEN(3));
    return 0;
}

int n_spr(Val *base, int nargs, Clo *cl) {
    (void)cl;
    const int n = INT(0, 0), x = INT(1, 0), y = INT(2, 0);
    int w = 1, h = 1;
    if (nargs > 3) {
        const fix32_t wr = NUM(3, 0), hr = NUM(4, 0);
        if ((wr & 0xffff) || (hr & 0xffff)) p8_error("spr with fractional size is not supported", "");
        w = fix32_to_int(wr);
        h = fix32_to_int(hr);
    }
    p8_gfx_sprites(n, x, y, w, h, nargs >= 6 && P8_TRUTHY(base[5]), nargs >= 7 && P8_TRUTHY(base[6]));
    return 0;
}

int n_sspr(Val *base, int nargs, Clo *cl) {
    (void)cl;
    const int sw = INT(2, 0), sh = INT(3, 0);
    p8_gfx_sspr(INT(0, 0), INT(1, 0), sw, sh, INT(4, 0), INT(5, 0), INT(6, sw), INT(7, sh),
                nargs >= 9 && P8_TRUTHY(base[8]), nargs >= 10 && P8_TRUTHY(base[9]));
    return 0;
}

int n_map(Val *base, int nargs, Clo *cl) {
    (void)cl;
    p8_gfx_map(INT(0, 0), INT(1, 0), INT(2, 0), INT(3, 0), INT(4, 128), INT(5, 64), INT(6, 0));
    return 0;
}

int n_mset(Val *base, int nargs, Clo *cl) { (void)cl; p8_gfx_mset(INT(0, 0), INT(1, 0), INT(2, 0)); return 0; }

int n_sset(Val *base, int nargs, Clo *cl) { (void)cl; p8_gfx_sset(INT(0, 0), INT(1, 0), nargs > 2 ? INT(2, 0) : p8g.pen); return 0; }

/* fset(n, value) or fset(n, bit, on) */
int n_fset(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (nargs > 2) p8_gfx_fset(INT(0, 0), INT(1, 0) & 7, P8_TRUTHY(base[2]));
    else p8_gfx_fset(INT(0, 0), -1, INT(1, 0));
    return 0;
}

int n_mget(Val *base, int nargs, Clo *cl) { (void)cl; RET_INT(p8_gfx_mget(INT(0, 0), INT(1, 0))); }

int n_pal(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (nargs == 0) {
        for (int i = 0; i < 16; i++) { p8g.pal_draw[i] = (uint8_t)(i == 0 ? 0x10 : i); p8g.pal_screen[i] = (uint8_t)i; }
        p8_gfx_pal_changed();
        return 0;
    }
    if (base[0].t == P8_TAB) {
        const int p = nargs >= 2 ? INT(1, 0) : 0;
        Val k = V_NIL, v;
        while (p8_tab_next(base[0].u.t, k, &k, &v)) {
            const int c0 = fix32_to_int(k.u.n) & 15, c1 = fix32_to_int(v.u.n);
            if (p == 0) p8g.pal_draw[c0] = (uint8_t)((c1 & 15) | (p8g.pal_draw[c0] & 0xf0));
            else if (p == 1) p8g.pal_screen[c0] = (uint8_t)c1;
        }
        p8_gfx_pal_changed();
        return 0;
    }
    if (nargs == 1) {
        const int p = INT(0, 0);
        for (int i = 0; i < 16; i++) {
            if (p == 0) p8g.pal_draw[i] = (uint8_t)(i == 0 ? 0x10 : i);
            else if (p == 1) p8g.pal_screen[i] = (uint8_t)i;
        }
        p8_gfx_pal_changed();
        return 0;
    }
    const int c0 = INT(0, 0) & 15, c1 = INT(1, 0), p = nargs == 3 ? INT(2, 0) : 0;
    int old;
    if (p == 0) { old = p8g.pal_draw[c0]; p8g.pal_draw[c0] = (uint8_t)((c1 & 15) | (old & 0xf0)); }
    else if (p == 1) { old = p8g.pal_screen[c0]; p8g.pal_screen[c0] = (uint8_t)c1; }
    else old = 0;
    p8_gfx_pal_changed();
    RET_INT(old & 15);
}

int n_palt(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (nargs == 0) {
        for (int i = 0; i < 16; i++) p8g.pal_draw[i] = (uint8_t)(i == 0 ? p8g.pal_draw[i] | 0x10 : p8g.pal_draw[i] & 15);
        p8_gfx_pal_changed();
    } else if (nargs == 1) {
        const unsigned b = (uint32_t)NUM(0, 0) >> 16;
        for (int i = 0; i < 16; i++) {
            const uint8_t c = p8g.pal_draw[i];
            p8g.pal_draw[i] = (b >> (15 - i)) & 1 ? (uint8_t)(c | 0x10) : (uint8_t)(c & 15);
        }
        p8_gfx_pal_changed();
    } else {
        const int col = INT(0, 0) & 15;
        const uint8_t c = p8g.pal_draw[col];
        p8g.pal_draw[col] = P8_TRUTHY(base[1]) ? (uint8_t)(c | 0x10) : (uint8_t)(c & 15);
        p8_gfx_pal_changed();
        RET_BOOL(c & 0x10);
    }
    return 0;
}

/* printh: the host's standard output; consoles have none */
int n_printh(Val *base, int nargs, Clo *cl) {
#if defined(__arm__) || defined(__XTENSA__)
    (void)base; (void)nargs; (void)cl;
#else
    if (nargs && n_tostr(base, 1, cl) == 1) { /* one argument: the text, no flags */
        fwrite(base[0].u.s->s, 1, base[0].u.s->len, stdout);
        putchar('\n');
    }
#endif
    return 0;
}

int n_print(Val *base, int nargs, Clo *cl) {
    (void)cl;
    char numbuf[16];
    const char *s = "";
    size_t len = 0;
    if (nargs >= 1) {
        if (base[0].t == P8_STR) { s = base[0].u.s->s; len = base[0].u.s->len; }
        else if (base[0].t == P8_NUM) { len = (size_t)p8_fix_to_str(numbuf, base[0].u.n); s = numbuf; }
    }
    int x, y, right;
    if (nargs <= 2) {
        const int col = nargs == 2 ? INT(1, 0) : p8g.pen;
        if (nargs == 2) p8g.pen = (uint8_t)col;
        right = p8_gfx_print(s, (unsigned)len, p8g.cur_x, p8g.cur_y, col, p8g.margin, &x, &y);
        p8g.cur_x = (int16_t)p8g.margin;
        p8g.cur_y = (int16_t)(y + 6);
    } else {
        x = INT(1, 0);
        y = INT(2, 0);
        const int col = nargs >= 4 ? INT(3, 0) : p8g.pen;
        if (nargs >= 4) p8g.pen = (uint8_t)col;
        p8g.margin = (int16_t)x;
        right = p8_gfx_print(s, (unsigned)len, x, y, col, x, &x, &y);
        p8g.cur_x = (int16_t)p8g.margin;
        p8g.cur_y = (int16_t)(y + 6);
    }
    RET_INT(right);
}

/* ----------------------------------------------------------------- input */
int n_btn(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (nargs >= 1) {
        const int i = INT(0, 0), p = INT(1, 0);
        RET_BOOL(i >= 0 && i < 7 && p == 0 && (p8_buttons & (1u << i)));
    }
    RET_INT(p8_buttons & 0xff);
}

int n_btnp(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (nargs >= 1) {
        const int i = INT(0, 0), p = INT(1, 0);
        RET_BOOL(i >= 0 && i < 7 && p == 0 && (p8_btnp & (1u << i)));
    }
    RET_INT(p8_btnp & 0xff);
}

/* ----------------------------------------------------------------- sound */
int n_sfx(Val *base, int nargs, Clo *cl) {
    (void)cl;
    const int n = INT(0, 0), channel = INT(1, -1), offset = INT(2, 0), length = INT(3, 32 - offset);
    p8_audio_sfx(n, channel, offset, offset + length);
    return 0;
}

int n_music(Val *base, int nargs, Clo *cl) {
    (void)cl;
    const int previous = p8_audio_stat(54);
    p8_audio_music(INT(0, 0), INT(1, 0), INT(2, 0));
    RET_INT(previous);
}

int n_stat(Val *base, int nargs, Clo *cl) {
    (void)cl;
    const int n = INT(0, 0);
    switch (n) {
    case 0: /* KiB of heap in use: this runtime's, not PICO-8's figure */
        RET_NUM((fix32_t)(((uint64_t)(p8_heap_total_bytes() - p8_heap_free_bytes()) << 16) / 1024));
    case 7: case 8: RET_INT((int)p8_fps);
    case 4: case 6: base[0] = str_val("", 0); return 1; /* clipboard, run parameter */
    case 1: case 2: case 3: case 9: RET_INT(n == 9 ? 1 : 0); /* CPU use unmeasured, one display */
    case 57: RET_BOOL(p8_audio_stat(n)); /* music playing: a boolean, 0 would be true in Lua */
    }
    RET_INT(p8_audio_stat(n));
}

/* cartdata: 64 fixed-point numbers, kept in RAM unless the platform stores them */
static struct { uint8_t open; char id[65]; uint8_t bytes[P8_CARTDATA_BYTES]; } cartdata;

__attribute__((weak)) int p8_cartdata_load(const char *id, uint8_t *bytes) { (void)id; (void)bytes; return 0; }
__attribute__((weak)) void p8_cartdata_save(const char *id, const uint8_t *bytes) { (void)id; (void)bytes; }

int n_cartdata(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (!nargs || base[0].t != P8_STR) p8_error("cartdata needs a name", "");
    const Str *s = base[0].u.s;
    if (cartdata.open) RET_BOOL(0);
    if (!s->len || s->len > 64) p8_error("bad cartdata name", "");
    for (uint32_t i = 0; i < s->len; i++) {
        const char c = s->s[i];
        if (!(c == '_' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')))
            p8_error("bad cartdata name", "");
    }
    if (strlen(cartdata.id) != s->len || memcmp(cartdata.id, s->s, s->len)) memset(cartdata.bytes, 0, sizeof cartdata.bytes);
    memcpy(cartdata.id, s->s, s->len);
    cartdata.id[s->len] = 0;
    cartdata.open = 1;
    /* the manual: true when stored data was loaded (femto8 says true on any first open) */
    RET_BOOL(p8_cartdata_load(cartdata.id, cartdata.bytes));
}

int n_dget(Val *base, int nargs, Clo *cl) {
    (void)cl;
    const int i = INT(0, 0);
    uint32_t v = 0;
    if (i >= 0 && i < P8_CARTDATA_BYTES / 4)
        for (int k = 3; k >= 0; k--) v = v << 8 | cartdata.bytes[4 * i + k];
    RET_NUM((fix32_t)v);
}

int n_dset(Val *base, int nargs, Clo *cl) {
    (void)cl;
    const int i = INT(0, 0);
    const uint32_t v = (uint32_t)NUM(1, 0);
    if (i >= 0 && i < P8_CARTDATA_BYTES / 4) {
        for (int k = 0; k < 4; k++) cartdata.bytes[4 * i + k] = (uint8_t)(v >> (8 * k));
        if (cartdata.open) p8_cartdata_save(cartdata.id, cartdata.bytes);
    }
    RET_NUM((fix32_t)v);
}

/* ------------------------------------------------------------ PICO-8 memory
 * The map as peek and poke see it: cartridge data, user RAM, cartdata, draw
 * state, screen. Compiled in only for the cartridges that use it (p8c). The
 * other hardware registers are plain bytes with no effect. */
#ifdef P8_USES_MEM
static uint8_t mem_ram[0x6000 - 0x4300];
#if UINTPTR_MAX > 0xffffffffu
static uint8_t mem_high[0x8000];
#endif

static int mem_word(int value, unsigned byte) { return (uint16_t)value >> (8 * byte) & 255; }
static void mem_set_word(int16_t *word, unsigned byte, uint8_t v) {
    *word = (int16_t)(byte ? (*word & 0x00ff) | v << 8 : (*word & 0xff00) | v);
}

static uint8_t mem_peek(unsigned a) {
    a &= 0xffffu;
    if (a < P8_CART_BYTES) return p8_rom_u8(&p8_cart[a]);
    if (a >= 0x6000 && a < 0x8000) return p8_screen[a - 0x6000];
    if (a >= 0x8000) {
#if UINTPTR_MAX > 0xffffffffu
        return mem_high[a - 0x8000];
#else
        return 0;
#endif
    }
    if (a >= 0x5e00 && a < 0x5f00) return cartdata.bytes[a - 0x5e00];
    if (a >= 0x5f00 && a < 0x5f10) return p8g.pal_draw[a - 0x5f00];
    if (a >= 0x5f10 && a < 0x5f20) return p8g.pal_screen[a - 0x5f10];
    switch (a) {
    case 0x5f20: return (uint8_t)p8g.clip_x0;
    case 0x5f21: return (uint8_t)p8g.clip_y0;
    case 0x5f22: return (uint8_t)p8g.clip_x1;
    case 0x5f23: return (uint8_t)p8g.clip_y1;
    case 0x5f25: return p8g.pen;
    case 0x5f26: return (uint8_t)p8g.cur_x;
    case 0x5f27: return (uint8_t)p8g.cur_y;
    case 0x5f28: case 0x5f29: return (uint8_t)mem_word(p8g.cam_x, a & 1);
    case 0x5f2a: case 0x5f2b: return (uint8_t)mem_word(p8g.cam_y, a & 1);
    case 0x5f31: case 0x5f32: return (uint8_t)mem_word(p8g.fillp, (a - 0x5f31) & 1);
    case 0x5f33: return p8g.fillp_clear;
    case 0x5f38: case 0x5f39: case 0x5f3a: case 0x5f3b: return p8g.tline[a - 0x5f38];
    }
    return mem_ram[a - 0x4300];
}

static void mem_poke(unsigned a, uint8_t v) {
    a &= 0xffffu;
    if (a < P8_CART_BYTES) {
#ifdef P8_CART_WRITABLE
        p8_cart[a] = v;
#endif
        return;
    }
    if (a >= 0x6000 && a < 0x8000) { P8_SCREEN_WRITE(); p8_screen[a - 0x6000] = v; return; }
    if (a >= 0x8000) {
#if UINTPTR_MAX > 0xffffffffu
        mem_high[a - 0x8000] = v;
#endif
        return;
    }
    if (a >= 0x5e00 && a < 0x5f00) {
        cartdata.bytes[a - 0x5e00] = v;
        if (cartdata.open) p8_cartdata_save(cartdata.id, cartdata.bytes);
        return;
    }
    if (a >= 0x5f00 && a < 0x5f20) {
        if (a < 0x5f10) p8g.pal_draw[a - 0x5f00] = v & 0x1f;
        else p8g.pal_screen[a - 0x5f10] = v & 0x8f;
        p8_gfx_pal_changed();
        return;
    }
    switch (a) {
    case 0x5f20: p8g.clip_x0 = v > 128 ? 128 : v; return;
    case 0x5f21: p8g.clip_y0 = v > 128 ? 128 : v; return;
    case 0x5f22: p8g.clip_x1 = v > 128 ? 128 : v; return;
    case 0x5f23: p8g.clip_y1 = v > 128 ? 128 : v; return;
    case 0x5f25: p8g.pen = v; return;
    case 0x5f26: p8g.cur_x = v; return;
    case 0x5f27: p8g.cur_y = v; return;
    case 0x5f28: case 0x5f29: mem_set_word(&p8g.cam_x, a & 1, v); return;
    case 0x5f2a: case 0x5f2b: mem_set_word(&p8g.cam_y, a & 1, v); return;
    case 0x5f31: p8g.fillp = (uint16_t)((p8g.fillp & 0xff00) | v); return;
    case 0x5f32: p8g.fillp = (uint16_t)((p8g.fillp & 0x00ff) | v << 8); return;
    case 0x5f33: p8g.fillp_clear = v & 1; return;
    case 0x5f38: case 0x5f39: case 0x5f3a: case 0x5f3b: p8g.tline[a - 0x5f38] = v; return;
    }
    mem_ram[a - 0x4300] = v;
}

/* an address or a length: the integer part */
static unsigned mem_arg(const Val *base, int nargs, int i, int def) {
    return (unsigned)p8_arg_int(base, nargs, i, def) & 0xffffu;
}

/* the value of 1, 2 (signed) or 4 bytes, little endian */
static fix32_t mem_read(unsigned a, unsigned size) {
    uint32_t v = 0;
    for (unsigned k = size; k--;) v = v << 8 | mem_peek(a + k);
    if (size == 1) return fix32_from_int((int)v);
    if (size == 2) return fix32_from_int((int16_t)v);
    return (fix32_t)v;
}

static void mem_write(unsigned a, unsigned size, fix32_t value) {
    const uint32_t v = size == 4 ? (uint32_t)value : (uint32_t)value >> 16;
    for (unsigned k = 0; k < size; k++) mem_poke(a + k, (uint8_t)(v >> (8 * k)));
}

static int mem_peek_n(Val *base, int nargs, unsigned size) {
    const unsigned a = mem_arg(base, nargs, 0, 0);
    int n = p8_arg_int(base, nargs, 1, 1);
    if (n > 16) p8_error("too many values to peek", "");
    for (int i = 0; i < n; i++) base[i] = V_NUM(mem_read(a + (unsigned)i * size, size));
    return n < 0 ? 0 : n;
}

static int mem_poke_n(const Val *base, int nargs, unsigned size) {
    const unsigned a = mem_arg(base, nargs, 0, 0);
    for (int i = 1; i < nargs; i++) mem_write(a + (unsigned)(i - 1) * size, size, p8_arg_num(base, nargs, i, 0));
    return 0;
}

int n_peek(Val *base, int nargs, Clo *cl) { (void)cl; return mem_peek_n(base, nargs, 1); }
int n_peek2(Val *base, int nargs, Clo *cl) { (void)cl; return mem_peek_n(base, nargs, 2); }
int n_peek4(Val *base, int nargs, Clo *cl) { (void)cl; return mem_peek_n(base, nargs, 4); }
int n_poke(Val *base, int nargs, Clo *cl) { (void)cl; return mem_poke_n(base, nargs, 1); }
int n_poke2(Val *base, int nargs, Clo *cl) { (void)cl; return mem_poke_n(base, nargs, 2); }
int n_poke4(Val *base, int nargs, Clo *cl) { (void)cl; return mem_poke_n(base, nargs, 4); }

/* the @ % $ operators */
void p8_peek_p(Val *d, const Val *address, int size) {
    *d = V_NUM(mem_read(mem_arg(address, 1, 0, 0), (unsigned)size));
}

int n_memcpy(Val *base, int nargs, Clo *cl) {
    (void)cl;
    const unsigned to = mem_arg(base, nargs, 0, 0), from = mem_arg(base, nargs, 1, 0), n = mem_arg(base, nargs, 2, 0);
    if (to <= from) for (unsigned i = 0; i < n; i++) mem_poke(to + i, mem_peek(from + i));
    else for (unsigned i = n; i--;) mem_poke(to + i, mem_peek(from + i));
    return 0;
}

int n_memset(Val *base, int nargs, Clo *cl) {
    (void)cl;
    const unsigned to = mem_arg(base, nargs, 0, 0), v = mem_arg(base, nargs, 1, 0), n = mem_arg(base, nargs, 2, 0);
    for (unsigned i = 0; i < n; i++) mem_poke(to + i, (uint8_t)v);
    return 0;
}

#ifdef P8_CART_RELOAD
/* reload(dest, source, length): from the cartridge as it was built */
int n_reload(Val *base, int nargs, Clo *cl) {
    (void)cl;
    const unsigned to = mem_arg(base, nargs, 0, 0), from = mem_arg(base, nargs, 1, 0);
    const unsigned n = mem_arg(base, nargs, 2, (int)P8_CART_BYTES);
    for (unsigned i = 0; i < n && from + i < P8_CART_BYTES; i++) mem_poke(to + i, p8_rom_u8(&p8_cart_rom[from + i]));
    return 0;
}
#endif
#else
/* unreachable: p8c sets P8_USES_MEM for a cartridge that names these */
int n_peek(Val *base, int nargs, Clo *cl) { (void)base; (void)nargs; (void)cl; p8_error("not built in", "peek"); }
int n_peek2(Val *base, int nargs, Clo *cl) { (void)base; (void)nargs; (void)cl; p8_error("not built in", "peek2"); }
int n_peek4(Val *base, int nargs, Clo *cl) { (void)base; (void)nargs; (void)cl; p8_error("not built in", "peek4"); }
int n_poke(Val *base, int nargs, Clo *cl) { (void)base; (void)nargs; (void)cl; p8_error("not built in", "poke"); }
int n_poke2(Val *base, int nargs, Clo *cl) { (void)base; (void)nargs; (void)cl; p8_error("not built in", "poke2"); }
int n_poke4(Val *base, int nargs, Clo *cl) { (void)base; (void)nargs; (void)cl; p8_error("not built in", "poke4"); }
int n_memcpy(Val *base, int nargs, Clo *cl) { (void)base; (void)nargs; (void)cl; p8_error("not built in", "memcpy"); }
int n_memset(Val *base, int nargs, Clo *cl) { (void)base; (void)nargs; (void)cl; p8_error("not built in", "memset"); }
#endif
#if !defined(P8_CART_RELOAD)
int n_reload(Val *base, int nargs, Clo *cl) { (void)base; (void)nargs; (void)cl; p8_error("not built in", "reload"); }
#endif

/* run(): cartdata may be opened again, its bytes stay */
void p8_lib_restart(void) { cartdata.open = 0; }

void p8_lib_state_io(p8_state_fn io, void *ctx) {
    io(&rng_hi, sizeof rng_hi, ctx);
    io(&rng_lo, sizeof rng_lo, ctx);
    io(&cartdata, sizeof cartdata, ctx);
#ifdef P8_USES_MEM
    io(mem_ram, sizeof mem_ram, ctx);
#if UINTPTR_MAX > 0xffffffffu
    io(mem_high, sizeof mem_high, ctx);
#endif
#endif
}
