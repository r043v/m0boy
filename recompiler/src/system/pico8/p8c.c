/* PICO-8 recompiler: reads a .p8 / .p8.png cartridge on the host,
 * compiles its Lua with femto8's compiler (PICO-8 syntax, 16.16 numbers) and
 * writes the bytecode out as C for the runtime in targets/pico8/runtime:
 * one C function per Lua function, the registers in the runtime's value
 * stack, globals as C variables.
 *
 *   p8c cart.p8.png -o dir        writes dir/p8_gen.c, dir/p8_cart.c
 *   p8c cart.p8.png --info        prints what the cartridge uses */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lua.h"
#include "lauxlib.h"
#include "lobject.h"
#include "lopcodes.h"
#include "lstate.h"
#include "lstring.h"
#include "p8_text.h"
#include "p8_png.h"
#include "p8_parser.h"

uint8_t *m_file_buffer;
#include "lua_api.h"
#define CART_BYTES 0x4300

static uint8_t cart[CART_BYTES + 0x2000];
/* Allow the entire decoded cart plus the API buffer and up to 32 separators. */
static char lua_source[128 * 1024 + 8192 + 32];

/* ---------------------------------------------------------------- natives */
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
#define N_NATIVES (sizeof native_names / sizeof *native_names)
static const struct { const char *name; uint32_t raw; } const_globals[] = {
#define P8_CONST(name, raw) { (const char[]){ name, 0 }, raw },
#include "p8_consts.def"
#undef P8_CONST
};
#define N_CONSTS (sizeof const_globals / sizeof *const_globals)

/* ------------------------------------------------------------- registries */
typedef struct { char *name; size_t len; int set, get, native, constant; } Global;

static int has_global_slot(const Global *g) {
    return g->set || (g->native < 0 && g->constant < 0);
}

static Global globals[512];
static int n_globals;
static int global_id(const char *name, size_t len, int is_set) {
    for (int i = 0; i < n_globals; i++)
        if (globals[i].len == len && !memcmp(globals[i].name, name, len)) {
            if (is_set) globals[i].set = 1; else globals[i].get = 1;
            return i;
        }
    if (n_globals == 512) { fprintf(stderr, "too many globals\n"); exit(1); }
    Global *g = &globals[n_globals];
    g->name = malloc(len + 1);
    memcpy(g->name, name, len);
    g->name[len] = 0;
    g->len = len;
    g->native = g->constant = -1;
    for (size_t i = 0; i < N_NATIVES; i++)
        if (strlen(native_names[i]) == len && !memcmp(native_names[i], name, len)) g->native = (int)i;
    for (size_t i = 0; i < N_CONSTS; i++)
        if (strlen(const_globals[i].name) == len && !memcmp(const_globals[i].name, name, len)) g->constant = (int)i;
    if (is_set) g->set = 1; else g->get = 1;
    return n_globals++;
}

typedef struct { char *s; size_t len; } StrK;
static StrK strs[4096];
static int n_strs;
static int str_id(const char *s, size_t len) {
    for (int i = 0; i < n_strs; i++)
        if (strs[i].len == len && !memcmp(strs[i].s, s, len)) return i;
    if (n_strs == 4096) { fprintf(stderr, "too many strings\n"); exit(1); }
    strs[n_strs].s = malloc(len + 1);
    memcpy(strs[n_strs].s, s, len);
    strs[n_strs].len = len;
    return n_strs++;
}

static int uses_pow;
/* constants (numbers, booleans, nil, strings) as static values, passed by pointer */
typedef struct { int kind; int32_t num; int str; } KConst; /* kind: 0 nil, 1 false, 2 true, 3 number, 4 string */
static KConst konsts[4096];
static int n_konsts;
static int konst_id(int kind, int32_t num, int str) {
    for (int i = 0; i < n_konsts; i++)
        if (konsts[i].kind == kind && konsts[i].num == num && konsts[i].str == str) return i;
    if (n_konsts == 4096) { fprintf(stderr, "too many constants\n"); exit(1); }
    konsts[n_konsts] = (KConst){ kind, num, str };
    return n_konsts++;
}
static const Proto *protos[1024];
static int n_protos;
static int proto_id(const Proto *p) {
    for (int i = 0; i < n_protos; i++) if (protos[i] == p) return i;
    return -1;
}
static void collect(const Proto *p) {
    if (n_protos == 1024) { fprintf(stderr, "too many functions\n"); exit(1); }
    protos[n_protos++] = p;
    for (int i = 0; i < p->sizep; i++) collect(p->p[i]);
}

/* Set when the cartridge handles _ENV itself: the globals then live in a table
 * and _ENV is an upvalue like any other. Otherwise they are C variables. */
static int env_table;

static int is_env_upvalue(const Proto *p, int idx) {
    if (env_table) return 0;
    const TString *name = p->upvalues[idx].name;
    return name && !strcmp(getstr(name), "_ENV");
}

/* Closures hold only the upvalues that are not _ENV (globals are C variables):
 * the index of upvalue u among them, and how many there are. */
static int up_index(const Proto *p, int u) {
    int n = 0;
    for (int i = 0; i < u; i++) n += !is_env_upvalue(p, i);
    return n;
}
static int up_count(const Proto *p) { return up_index(p, p->sizeupvalues); }

/* GETTABUP / SETTABUP on _ENV with a constant name is a global; on any other
 * upvalue it is an ordinary table access.  Returns the global's number, or -1. */
static int global_of(const Proto *p, int upv, int rk, int is_set) {
    if (!is_env_upvalue(p, upv)) return -1;
    if (!ISK(rk) || !ttisstring(&p->k[INDEXK(rk)])) {
        fprintf(stderr, "error: dynamic global access (_G or a computed name) is not supported\n");
        exit(1);
    }
    const TString *s = rawtsvalue(&p->k[INDEXK(rk)]);
    return global_id(getstr(s), s->tsv.len, is_set);
}

/* ------------------------------------------------------------------ emit */
static FILE *out;
#define E(...) fprintf(out, __VA_ARGS__)

/* RK operand as a pointer: a register of the frame or a constant */
static void emit_rk(const Proto *p, int rk) {
    if (!ISK(rk)) { E("&R[%d]", rk); return; }
    const TValue *k = &p->k[INDEXK(rk)];
    int id;
    if (ttisnil(k)) { E("&p8_k_nil"); return; }
    else if (ttisboolean(k)) { E(bvalue(k) ? "&p8_k_true" : "&p8_k_false"); return; }
    else if (ttisnumber(k)) id = konst_id(3, (int32_t)nvalue(k), 0);
    else if (ttisstring(k)) id = konst_id(4, 0, str_id(svalue(k), tsvalue(k)->len));
    else { fprintf(stderr, "bad constant\n"); exit(1); }
    E("&K%d", id);
}

/* the constant itself, to copy into a register */
static void emit_k(const Proto *p, int idx) { E("*"); emit_rk(p, idx | BITRK); }

static int rk_is_str(const Proto *p, int rk) { return ISK(rk) && ttisstring(&p->k[INDEXK(rk)]); }

static const char *const ARITH_FN[] = { "p8_add_p", "p8_sub_p", "p8_mul_p", "p8_div_p", "p8_mod_p" };

static void emit_str_key(const Proto *p, int rk) { E("&S%d", str_id(svalue(&p->k[INDEXK(rk)]), tsvalue(&p->k[INDEXK(rk)])->len)); }

static void emit_sites(void) {
    E("#ifdef P8_PROFILE_SITES\n"
      "const struct P8Site { const char *function, *opcode; int proto, pc, line; } p8_sites[] = {\n");
    for (int id = 0; id < n_protos; id++) {
        const Proto *p = protos[id];
        for (int pc = 0; pc < p->sizecode; pc++) {
            int line = p->lineinfo && pc < p->sizelineinfo ? p->lineinfo[pc] : 0;
            E("    { \"f%d\", \"%s\", %d, %d, %d },\n", id,
              luaP_opnames[GET_OPCODE(p->code[pc])], id, pc, line);
        }
    }
    E("};\nunsigned long long p8_hits[sizeof p8_sites / sizeof *p8_sites];\n"
      "P8SiteStats p8_site_stats[sizeof p8_sites / sizeof *p8_sites];\n"
      "static struct { unsigned long long fused, field_fail, type_fail, native, native_fail, skipped; } p8_routes[sizeof p8_sites / sizeof *p8_sites];\n"
      "#define P8_ROUTE(i, field) (++p8_routes[i].field)\n"
      "#define P8_NATIVE_OK(i, test) ((test) ? (P8_ROUTE(i, native), 1) : (P8_ROUTE(i, native_fail), 0))\n"
      "#define P8_SCAN_START(r) const int scan_start_ = (r).u.n >> 16\n"
      "#define P8_SCAN_END(i, r) (p8_routes[i].skipped += ((r).u.n >> 16) - scan_start_)\n"
      "#define P8_ENTER() P8SiteStats *const caller_site = p8_current_site\n"
      "#define P8_HIT(i) (p8_current_site = &p8_site_stats[i], ++p8_hits[i])\n"
      "#define P8_LEAVE() (p8_current_site = caller_site)\n"
      "#else\n#define P8_ENTER() ((void)0)\n#define P8_HIT(i) ((void)0)\n"
      "#define P8_ROUTE(i, field) ((void)0)\n#define P8_NATIVE_OK(i, test) (test)\n"
      "#define P8_SCAN_START(r) ((void)0)\n#define P8_SCAN_END(i, r) ((void)0)\n"
      "#define P8_LEAVE() ((void)0)\n#endif\n");
}

static int resumable;
static int cart_writable;
static int uses_mem, uses_reload, uses_run;
static int in_slow_run;

/* A failed access unwinds like error(), with no resume point of its own. */
/* A metamethod can suspend: the access site is then a resume point, entered at
 * meta<pc> without repeating the lookup. */
static void emit_access_end(int pc) {
    E("); if (err_) { ");
    if (resumable)
        E("if (err_ == p8_suspended) { resume[slot].pc = %d; resume[slot].top = top; P8_LEAVE(); return -1; } ", pc + 1);
    E("P8_LEAVE(); return p8_fail_access(err_); } }\n");
}

static int name_slot(int name);

/* 255: a name no record holds */
static int key_slot(const Proto *p, int rk) {
    const TValue *k = &p->k[INDEXK(rk)];
    const int slot = name_slot(str_id(svalue(k), tsvalue(k)->len));
    return slot < 0 ? 255 : slot;
}

static void emit_get(const Proto *p, int pc, int dst, int src, int key, int upvalue) {
    int literal = rk_is_str(p, key);
    E("{ const char *err_; ");
    if (resumable) E("if (0) { meta%d: err_ = p8_meta_resume_p(&R[%d], 2); } else ", pc, dst);
    E("err_ = %s(&R[%d], ", literal ? (in_slow_run ? "p8_gets_p" : "p8_gets_i") : "p8_get_p", dst);
    if (upvalue) E("cl->up[%d]->v, ", up_index(p, src));
    else E("&R[%d], ", src);
    if (literal) { emit_str_key(p, key); E(", %d", key_slot(p, key)); }
    else emit_rk(p, key);
    emit_access_end(pc);
}

/* Only a coroutine can survive a failed write: other cartridges keep the
 * plain call. */
static void emit_set(const Proto *p, int pc, int dst, int key, int val, int upvalue) {
    const int literal = rk_is_str(p, key);
    if (resumable) E("{ const char *err_; if (0) { meta%d: err_ = p8_meta_resume_p(0, 3); } else err_ = %s(", pc,
                     literal ? "p8_trysetf_p" : "p8_tryset_p");
    else E(literal ? "p8_setf_p(" : "p8_set_p(");
    if (upvalue) E("cl->up[%d]->v, ", up_index(p, dst));
    else E("&R[%d], ", dst);
    if (literal) emit_str_key(p, key);
    else emit_rk(p, key);
    E(", "); emit_rk(p, val);
    if (literal) E(", %d", key_slot(p, key));
    if (resumable) emit_access_end(pc);
    else E(");\n");
}

static void emit_suspend(int pc) {
    if (resumable)
        E(" if (n_ < 0) { resume[slot].pc = %d; resume[slot].top = top; P8_LEAVE(); return -1; }", pc + 1);
}

/* ---- which registers hold a number (forward dataflow) ----
 * in[pc] has a bit per register that is a number whenever pc runs, whatever
 * path led there.  A register a closure captures is never known: a call can
 * change it.  An opcode not listed forgets its A and every register above.
 * The precise mode (generic_mode) turns the specialization off. */
typedef struct { uint32_t w[8]; } Regs;
static int specialized_ops;

/* --precise (or P8C_GENERIC=1): every opcode goes through the runtime's
 * generic helpers, the oracle the specialized code is compared with. */
static int precise_arg;
static int generic_mode(void) {
    const char *env = getenv("P8C_GENERIC");
    return precise_arg || (env && *env == '1');
}

static int reg_in(const Regs *s, int r) { return (s->w[r >> 5] >> (r & 31)) & 1u; }
static void reg_put(Regs *s, int r, int number) {
    if (r >= 256) return;
    if (number) s->w[r >> 5] |= 1u << (r & 31);
    else s->w[r >> 5] &= ~(1u << (r & 31));
}
static int rk_num(const Proto *p, const Regs *s, int rk) { return ISK(rk) ? ttisnumber(&p->k[INDEXK(rk)]) : reg_in(s, rk); }

static void transfer(const Proto *p, int pc, Regs *s) {
    const Instruction i = p->code[pc];
    const int a = GETARG_A(i), b = GETARG_B(i), c = GETARG_C(i);
    switch (GET_OPCODE(i)) {
    case OP_MOVE: reg_put(s, a, reg_in(s, b)); break;
    case OP_LOADK: reg_put(s, a, ttisnumber(&p->k[GETARG_Bx(i)])); break;
    case OP_LOADKX: reg_put(s, a, ttisnumber(&p->k[GETARG_Ax(p->code[pc + 1])])); break;
    case OP_LOADNIL: for (int r = a; r <= a + b; r++) reg_put(s, r, 0); break;
    /* anything but two numbers may reach a metamethod, which returns what it likes */
    case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD: case OP_POW: case OP_IDIV:
    case OP_BAND: case OP_BOR: case OP_BXOR: case OP_SHL: case OP_SHR: case OP_LSHR: case OP_ROTL: case OP_ROTR:
        reg_put(s, a, rk_num(p, s, b) && rk_num(p, s, c));
        break;
    case OP_UNM: reg_put(s, a, reg_in(s, b)); break;
    case OP_FORPREP: case OP_FORLOOP: for (int r = a; r < a + 4; r++) reg_put(s, r, 1); break;
    case OP_LOADBOOL: case OP_GETUPVAL: case OP_GETTABUP: case OP_GETTABLE: case OP_NEWTABLE: case OP_NOT:
    case OP_LEN: case OP_CONCAT: case OP_CLOSURE: case OP_TESTSET: case OP_TFORLOOP:
    case OP_PEEK: case OP_PEEK2: case OP_PEEK4:
        reg_put(s, a, 0);
        break;
    case OP_SELF: reg_put(s, a, 0); reg_put(s, a + 1, 0); break;
    case OP_SETTABUP: case OP_SETUPVAL: case OP_SETTABLE: case OP_JMP: case OP_EQ: case OP_LT: case OP_LE:
    case OP_TEST: case OP_RETURN: case OP_SETLIST: case OP_EXTRAARG:
        break;
    case OP_TFORCALL: for (int r = a + 3; r < 256; r++) reg_put(s, r, 0); break;
    default: for (int r = a; r < 256; r++) reg_put(s, r, 0); break;
    }
}

static Regs *number_flow(const Proto *p) {
    const int n = p->sizecode;
    Regs *in = malloc(sizeof *in * (size_t)(n + 2));
    memset(in, 0xff, sizeof *in * (size_t)(n + 2)); /* not reached yet: everything */
    memset(&in[0], 0, sizeof in[0]);                /* parameters and nils: unknown */
    Regs captured;
    memset(&captured, 0, sizeof captured);
    for (int k = 0; k < p->sizep; k++)
        for (int u = 0; u < p->p[k]->sizeupvalues; u++)
            if (p->p[k]->upvalues[u].instack) reg_put(&captured, p->p[k]->upvalues[u].idx, 1);
    for (int changed = 1; changed;) {
        changed = 0;
        for (int pc = 0; pc < n; pc++) {
            const Instruction i = p->code[pc];
            Regs out = in[pc];
            transfer(p, pc, &out);
            for (int w = 0; w < 8; w++) out.w[w] &= ~captured.w[w];
            int next[2] = { pc + 1, -1 };
            switch (GET_OPCODE(i)) {
            case OP_JMP: case OP_FORPREP: next[0] = pc + 1 + GETARG_sBx(i); break;
            case OP_FORLOOP: case OP_TFORLOOP: next[1] = pc + 1 + GETARG_sBx(i); break;
            case OP_EQ: case OP_LT: case OP_LE: case OP_TEST: case OP_TESTSET: next[1] = pc + 2; break;
            case OP_LOADBOOL: if (GETARG_C(i)) next[0] = pc + 2; break;
            case OP_RETURN: next[0] = -1; break;
            default: break;
            }
            for (int e = 0; e < 2; e++) {
                if (next[e] < 0 || next[e] >= n) continue;
                for (int w = 0; w < 8; w++) {
                    const uint32_t met = in[next[e]].w[w] & out.w[w];
                    if (met != in[next[e]].w[w]) { in[next[e]].w[w] = met; changed = 1; }
                }
            }
        }
    }
    return in;
}

/* the number in an operand known to be one */
static void emit_raw(const Proto *p, int rk) {
    if (ISK(rk)) E("(fix32_t)0x%xu", (unsigned)(uint32_t)(int32_t)nvalue(&p->k[INDEXK(rk)]));
    else E("R[%d].u.n", rk);
}

/* ------------------------------------------------------------ method sets */
/* A run of `obj.name = function ... end` whose functions capture only obj, on a
 * table made here, with names assigned nowhere else: the functions never differ
 * from one object to the next but by obj. They stay in ROM and the table only
 * records which set it has; no closure, no upvalue, no field per method. */
typedef struct { int proto, pc, reg, first, count; } MethodSet;
static MethodSet method_sets[64];
static struct { int proto, name; } methods[512];
static int n_method_sets, n_methods;

static int is_method_proto(int id) {
    for (int i = 0; i < n_methods; i++) if (methods[i].proto == id) return 1;
    return 0;
}

static int const_string_key(const Proto *p, int rk) { return ISK(rk) && ttisstring(&p->k[INDEXK(rk)]); }

/* how many instructions of the whole program assign the field `name` */
static int field_writes(const TValue *name) {
    int count = 0;
    for (int id = 0; id < n_protos; id++) {
        const Proto *p = protos[id];
        for (int pc = 0; pc < p->sizecode; pc++) {
            const Instruction i = p->code[pc];
            const int op = GET_OPCODE(i);
            /* assigning a global is not a field of a table */
            if (op == OP_SETTABUP && is_env_upvalue(p, GETARG_A(i))) continue;
            if ((op == OP_SETTABLE || op == OP_SETTABUP) && const_string_key(p, GETARG_B(i)) &&
                !strcmp(svalue(&p->k[INDEXK(GETARG_B(i))]), svalue(name)))
                count++;
        }
    }
    return count;
}

/* the closure at pc, stored at pc+1 into R[obj] under a name of its own */
static int method_pair(const Proto *p, int pc, int obj) {
    if (pc + 1 >= p->sizecode) return 0;
    const Instruction c = p->code[pc], s = p->code[pc + 1];
    if (GET_OPCODE(c) != OP_CLOSURE || GET_OPCODE(s) != OP_SETTABLE) return 0;
    if (GETARG_A(s) != obj || GETARG_C(s) != GETARG_A(c) || GETARG_A(c) == obj) return 0;
    if (!const_string_key(p, GETARG_B(s)) || field_writes(&p->k[INDEXK(GETARG_B(s))]) != 1) return 0;
    const Proto *f = p->p[GETARG_Bx(c)];
    int u = -1;
    for (int i = 0; i < f->sizeupvalues; i++) {
        if (is_env_upvalue(f, i)) continue;
        if (u >= 0) return 0;
        u = i;
    }
    if (u < 0 || !f->upvalues[u].instack || f->upvalues[u].idx != obj) return 0;
    for (int at = 0; at < f->sizecode; at++)
        if (GET_OPCODE(f->code[at]) == OP_SETUPVAL && GETARG_B(f->code[at]) == u) return 0;
    for (int k = 0; k < f->sizep; k++)
        for (int i = 0; i < f->p[k]->sizeupvalues; i++)
            if (!f->p[k]->upvalues[i].instack && f->p[k]->upvalues[i].idx == u) return 0;
    return 1;
}

static int writes_register(Instruction i, int obj) {
    const int op = GET_OPCODE(i), a = GETARG_A(i);
    if (op == OP_CALL || op == OP_TAILCALL || op == OP_VARARG) return obj >= a;
    if (op == OP_LOADNIL) return obj >= a && obj <= a + GETARG_B(i);
    if (op == OP_SELF) return obj == a || obj == a + 1;
    if (op == OP_TFORCALL) return obj >= a + 3;
    if (op == OP_FORLOOP || op == OP_FORPREP) return obj >= a && obj <= a + 3;
    return testAMode(op) && a == obj;
}

/* R[obj] is the local a NEWTABLE made before pc: nothing calls between the two,
 * and nothing writes the register afterwards (earlier instructions used it for
 * something else, before the local existed) */
static int fresh_table(const Proto *p, int obj, int pc) {
    int made = -1;
    for (int at = 0; at < pc; at++)
        if (GET_OPCODE(p->code[at]) == OP_NEWTABLE && GETARG_A(p->code[at]) == obj) made = at;
    if (made < 0) return 0;
    for (int at = made + 1; at < p->sizecode; at++) {
        const Instruction i = p->code[at];
        const int op = GET_OPCODE(i);
        if (at < pc && (op == OP_CALL || op == OP_TAILCALL || op == OP_TFORCALL || op == OP_JMP)) return 0;
        if (writes_register(i, obj)) return 0;
    }
    return 1;
}

static void find_method_sets(void) {
    if (env_table || generic_mode()) return;
    for (int id = 0; id < n_protos; id++) {
        const Proto *p = protos[id];
        unsigned char *target = calloc((size_t)p->sizecode + 2, 1);
        for (int pc = 0; pc < p->sizecode; pc++) {
            const Instruction i = p->code[pc];
            switch (GET_OPCODE(i)) {
            case OP_JMP: case OP_FORLOOP: case OP_FORPREP: case OP_TFORLOOP: target[pc + 1 + GETARG_sBx(i)] = 1; break;
            case OP_EQ: case OP_LT: case OP_LE: case OP_TEST: case OP_TESTSET: target[pc + 2] = 1; break;
            case OP_LOADBOOL: if (GETARG_C(i)) target[pc + 2] = 1; break;
            default: break;
            }
        }
        for (int pc = 0; pc + 1 < p->sizecode; pc++) {
            if (GET_OPCODE(p->code[pc]) != OP_CLOSURE || GET_OPCODE(p->code[pc + 1]) != OP_SETTABLE) continue;
            const int obj = GETARG_A(p->code[pc + 1]);
            int count = 0;
            while (method_pair(p, pc + 2 * count, obj) && (!count || !target[pc + 2 * count]) && !target[pc + 2 * count + 1] &&
                   n_methods + count < (int)(sizeof methods / sizeof *methods))
                count++;
            /* one method would cost as much as it saves */
            if (count < 2 || n_method_sets == 63 || !fresh_table(p, obj, pc)) continue;
            method_sets[n_method_sets++] = (MethodSet){ id, pc, obj, n_methods, count };
            for (int m = 0; m < count; m++) {
                const Instruction c = p->code[pc + 2 * m], s = p->code[pc + 2 * m + 1];
                const TValue *name = &p->k[INDEXK(GETARG_B(s))];
                methods[n_methods].proto = proto_id(p->p[GETARG_Bx(c)]);
                methods[n_methods++].name = str_id(svalue(name), tsvalue(name)->len);
            }
            pc += 2 * count - 1;
        }
        free(target);
    }
}

static int method_set_at(int proto, int pc) {
    for (int i = 0; i < n_method_sets; i++)
        if (method_sets[i].proto == proto && method_sets[i].pc == pc) return i;
    return -1;
}

/* ----------------------------------------------------------------- shapes */
/* The constant keys a function stores into a table it has just made, up to the
 * next write of the register.  A wrong guess only costs the slot: any other key
 * goes to the table's hash part, and an unset slot reads as nil. */
#define SHAPE_KEYS 32
typedef struct { int proto, pc, n, keys[SHAPE_KEYS]; } Shape;
static Shape shapes[255];
static int n_shapes;

static int method_name(int proto, int obj, int name) {
    for (int s = 0; s < n_method_sets; s++)
        if (method_sets[s].proto == proto && method_sets[s].reg == obj)
            for (int m = method_sets[s].first; m < method_sets[s].first + method_sets[s].count; m++)
                if (methods[m].name == name) return 1;
    return 0;
}

static void find_shapes(void) {
    if (env_table || generic_mode()) return;
    for (int id = 0; id < n_protos; id++) {
        const Proto *p = protos[id];
        for (int pc = 0; pc < p->sizecode && n_shapes < 255; pc++) {
            if (GET_OPCODE(p->code[pc]) != OP_NEWTABLE) continue;
            const int obj = GETARG_A(p->code[pc]);
            int has_methods = 0;
            Shape s = { id, pc, 0, { 0 } };
            for (int at = pc + 1; at < p->sizecode; at++) {
                const Instruction i = p->code[at];
                if (writes_register(i, obj)) break;
                if (GET_OPCODE(i) != OP_SETTABLE || GETARG_A(i) != obj || !const_string_key(p, GETARG_B(i))) continue;
                if (method_set_at(id, at - 1) >= 0) has_methods = 1;
                const TValue *key = &p->k[INDEXK(GETARG_B(i))];
                const int name = str_id(svalue(key), tsvalue(key)->len);
                int k = 0;
                while (k < s.n && s.keys[k] != name) k++;
                if (k == s.n && s.n < SHAPE_KEYS && !method_name(id, obj, name)) s.keys[s.n++] = name;
            }
            /* one key costs about the same in a node */
            if (s.n >= 2 || has_methods) shapes[n_shapes++] = s;
        }
    }
}

/* Each field name gets one slot, the same in every shape that holds it: a read
 * or a write compares one key, and another name there means the field is not in
 * the record.  Names that live in the same shape get different slots, the most
 * widely shared ones first so that small records stay dense. */
static int *slot_of; /* name id -> slot, -1 when it has none */
static int n_slot_of;

static int name_slot(int name) { return name < n_slot_of ? slot_of[name] : -1; }

static void place_shapes(void) {
    n_slot_of = n_strs;
    slot_of = malloc((size_t)n_strs * sizeof *slot_of + 1);
    int *uses = calloc((size_t)n_strs + 1, sizeof *uses);
    for (int i = 0; i < n_strs; i++) slot_of[i] = -1;
    for (int s = 0; s < n_shapes; s++)
        for (int k = 0; k < shapes[s].n; k++) uses[shapes[s].keys[k]]++;
    for (;;) {
        int best = -1;
        for (int i = 0; i < n_strs; i++)
            if (uses[i] && (best < 0 || uses[i] > uses[best])) best = i;
        if (best < 0) break;
        uses[best] = 0;
        unsigned long long taken = 0;
        for (int s = 0; s < n_shapes; s++) {
            int here = 0;
            for (int k = 0; k < shapes[s].n; k++) here |= shapes[s].keys[k] == best;
            if (here)
                for (int k = 0; k < shapes[s].n; k++)
                    if (slot_of[shapes[s].keys[k]] >= 0) taken |= 1ull << slot_of[shapes[s].keys[k]];
        }
        int slot = 0;
        while (slot < 64 && taken >> slot & 1) slot++;
        if (slot < 64) slot_of[best] = slot; /* else the name stays in the hash part */
    }
    free(uses);
}

static int shape_at(int proto, int pc) {
    for (int i = 0; i < n_shapes; i++)
        if (shapes[i].proto == proto && shapes[i].pc == pc) return i;
    return -1;
}

/* ------------------------------------------------------------ loop filters */
/* for i=a,b do [local t = ...] local o = t[i]; if [o ~= nil and] o.field == x ...
 * A rejected element has no effect but on registers the next iteration writes
 * again, so the runtime walks past them without running the body. */
typedef struct { int at, loop, table, want, key, skip_nil; } Filter;

static int jump_to(const Proto *p, int pc, int loop) {
    for (int depth = 0; depth < 8 && pc < p->sizecode; depth++) {
        const Instruction i = p->code[pc];
        if (pc == loop) return 1;
        if (GET_OPCODE(i) != OP_JMP || GETARG_A(i)) return 0;
        pc += 1 + GETARG_sBx(i);
    }
    return 0;
}

/* the filter of the loop whose body starts at pc */
static int loop_filter(const Proto *p, int pc, Filter *f) {
    if (pc < 1 || GET_OPCODE(p->code[pc - 1]) != OP_FORPREP || pc + 6 >= p->sizecode) return 0;
    const int base = GETARG_A(p->code[pc - 1]), index = base + 3;
    const int loop = pc + GETARG_sBx(p->code[pc - 1]);
    int at = pc, loaded = -1;
    const Instruction first = p->code[at];
    if (GET_OPCODE(first) == OP_GETUPVAL || (GET_OPCODE(first) == OP_GETTABUP && global_of(p, GETARG_B(first), GETARG_C(first), 0) >= 0)) {
        loaded = GETARG_A(first);
        at++;
    }
    const Instruction get = p->code[at];
    if (GET_OPCODE(get) != OP_GETTABLE || GETARG_C(get) != index || (loaded >= 0 && GETARG_B(get) != loaded)) return 0;
    const int element = GETARG_A(get);
    f->at = at;
    f->loop = loop;
    f->table = GETARG_B(get);
    f->skip_nil = 0;
    if (element == f->table || (element >= base && element <= index)) return 0;
    at++;
    Instruction i = p->code[at];
    if (GET_OPCODE(i) == OP_EQ && GETARG_A(i) == 1 && GETARG_B(i) == element && ISK(GETARG_C(i)) &&
        ttisnil(&p->k[INDEXK(GETARG_C(i))])) { /* o ~= nil */
        if (!jump_to(p, at + 1, loop)) return 0;
        f->skip_nil = 1;
        at += 2;
    }
    i = p->code[at];
    if (GET_OPCODE(i) != OP_GETTABLE || GETARG_B(i) != element || !const_string_key(p, GETARG_C(i))) return 0;
    const int field = GETARG_A(i);
    f->key = GETARG_C(i);
    if (field == element || (field == f->table && loaded < 0) || (field >= base && field <= index)) return 0;
    const Instruction eq = p->code[at + 1];
    if (GET_OPCODE(eq) != OP_EQ || GETARG_A(eq) != 0 || !jump_to(p, at + 2, loop)) return 0;
    if (GETARG_B(eq) == field) f->want = GETARG_C(eq);
    else if (GETARG_C(eq) == field) f->want = GETARG_B(eq);
    else return 0;
    if (!ISK(f->want) && (f->want == field || f->want == element || f->want == loaded || (f->want >= base && f->want <= index))) return 0;
    return 1;
}

static void emit_filter(const Proto *p, const Filter *f) {
    const int base = GETARG_A(p->code[f->loop]);
    E("    p8_scan_p(&R[%d], &R[%d], ", f->table, base);
    emit_str_key(p, f->key);
    E(", %d, ", key_slot(p, f->key));
    emit_rk(p, f->want);
    E(", %d);\n", f->skip_nil);
}

/* ------------------------------------------------------- fused comparisons */
/* A run of field reads and sums that ends in a comparison, such as
 * a.x+a.box.x+a.box.w > b.x+ox, is computed in C locals: each field is read once
 * and no register is written but those still read later.  Any value of another
 * kind leaves for the plain code, before anything was written. */
static void use_reg(Regs *s, int r) { if (r >= 0 && r < 256) s->w[r >> 5] |= 1u << (r & 31); }
static void use_rk(Regs *s, int rk) { if (!ISK(rk)) use_reg(s, rk); }
static void use_from(Regs *s, int r) { for (; r < 256; r++) use_reg(s, r); }

/* registers that may be read from pc on (a superset) */
static Regs *live_flow(const Proto *p) {
    const int n = p->sizecode;
    Regs *live = calloc((size_t)n + 3, sizeof *live);
    for (int changed = 1; changed;) {
        changed = 0;
        for (int pc = n - 1; pc >= 0; pc--) {
            const Instruction i = p->code[pc];
            const int a = GETARG_A(i), b = GETARG_B(i), c = GETARG_C(i), op = GET_OPCODE(i);
            int next[2] = { pc + 1, -1 };
            switch (op) {
            case OP_JMP: case OP_FORPREP: next[0] = pc + 1 + GETARG_sBx(i); break;
            case OP_FORLOOP: case OP_TFORLOOP: next[1] = pc + 1 + GETARG_sBx(i); break;
            case OP_EQ: case OP_LT: case OP_LE: case OP_TEST: case OP_TESTSET: next[1] = pc + 2; break;
            case OP_LOADBOOL: if (c) next[0] = pc + 2; break;
            case OP_RETURN: next[0] = -1; break;
            default: break;
            }
            Regs in, def;
            memset(&in, 0, sizeof in);
            memset(&def, 0, sizeof def);
            for (int e = 0; e < 2; e++)
                if (next[e] >= 0 && next[e] < n)
                    for (int w = 0; w < 8; w++) in.w[w] |= live[next[e]].w[w];
            Regs use;
            memset(&use, 0, sizeof use);
            switch (op) {
            case OP_MOVE: case OP_UNM: case OP_NOT: case OP_LEN: use_reg(&use, b); use_reg(&def, a); break;
            case OP_LOADK: case OP_LOADKX: case OP_LOADBOOL: case OP_GETUPVAL: case OP_NEWTABLE: use_reg(&def, a); break;
            case OP_LOADNIL: for (int r = a; r <= a + b; r++) use_reg(&def, r); break;
            case OP_GETTABUP: use_rk(&use, c); use_reg(&def, a); break;
            case OP_GETTABLE: use_reg(&use, b); use_rk(&use, c); use_reg(&def, a); break;
            case OP_SETTABUP: use_rk(&use, b); use_rk(&use, c); break;
            case OP_SETUPVAL: case OP_TEST: use_reg(&use, a); break;
            case OP_SETTABLE: use_reg(&use, a); use_rk(&use, b); use_rk(&use, c); break;
            case OP_SELF: use_reg(&use, b); use_rk(&use, c); use_reg(&def, a); use_reg(&def, a + 1); break;
            case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD: use_rk(&use, b); use_rk(&use, c); use_reg(&def, a); break;
            case OP_EQ: case OP_LT: case OP_LE: use_rk(&use, b); use_rk(&use, c); break;
            case OP_TESTSET: use_reg(&use, b); break;
            case OP_JMP: break;
            case OP_CALL: case OP_TAILCALL:
                if (b) for (int r = a; r < a + b; r++) use_reg(&use, r);
                else use_from(&use, a);
                break;
            case OP_RETURN:
                if (b) for (int r = a; r < a + b - 1; r++) use_reg(&use, r);
                else use_from(&use, a);
                break;
            case OP_FORPREP: case OP_FORLOOP: case OP_TFORCALL: for (int r = a; r < a + 3; r++) use_reg(&use, r); break;
            case OP_TFORLOOP: use_reg(&use, a + 1); break;
            case OP_CONCAT: for (int r = b; r <= c; r++) use_reg(&use, r); use_reg(&def, a); break;
            case OP_SETLIST:
                if (b) for (int r = a; r <= a + b; r++) use_reg(&use, r);
                else use_from(&use, a);
                break;
            case OP_CLOSURE: { /* the captured registers are live everywhere (see below) */
                use_reg(&def, a);
                break;
            }
            default: use_from(&use, 0); break;
            }
            for (int w = 0; w < 8; w++) {
                const uint32_t v = use.w[w] | (in.w[w] & ~def.w[w]);
                if (v != live[pc].w[w]) { live[pc].w[w] = v; changed = 1; }
            }
        }
    }
    return live;
}

static int fusable_read(const Proto *p, Instruction i) {
    const int op = GET_OPCODE(i);
    if (op == OP_GETTABLE) return const_string_key(p, GETARG_C(i));
    if (op == OP_GETTABUP) return const_string_key(p, GETARG_C(i));
    return 0;
}

/* the comparison that ends a fusable run from s, or -1 */
static int fuse_end(const Proto *p, const unsigned char *target, int s) {
    int reads = 0;
    for (int pc = s; pc + 1 < p->sizecode && pc < s + 64; pc++) {
        const Instruction i = p->code[pc];
        const int op = GET_OPCODE(i);
        if (pc > s && target[pc]) return -1;
        if (fusable_read(p, i)) { reads++; continue; }
        if (op == OP_ADD || op == OP_SUB) continue;
        if (op == OP_EQ || op == OP_LT || op == OP_LE)
            return reads >= 2 && GET_OPCODE(p->code[pc + 1]) == OP_JMP && !target[pc + 1] ? pc : -1;
        return -1;
    }
    return -1;
}

#define FUSE_VALS 64
typedef struct {
    int reg[256]; /* register -> local holding it, -1: the register itself */
    struct { char source[48]; int key; int local; } read[FUSE_VALS];
    int reads, locals, number[FUSE_VALS], table[FUSE_VALS];
} Fuse;

static void fuse_source(const Fuse *f, int r, char *text) {
    if (f->reg[r] < 0) sprintf(text, "R[%d]", r);
    else sprintf(text, "v%d", f->reg[r]);
}

/* a number operand: constant, or a value checked to be a number */
static void fuse_number(const Proto *p, Fuse *f, int rk, int fail, int site, char *text) {
    if (ISK(rk)) {
        sprintf(text, "(fix32_t)0x%xu", (unsigned)(uint32_t)(int32_t)nvalue(&p->k[INDEXK(rk)]));
        return;
    }
    char at[24];
    fuse_source(f, rk, at);
    const int local = f->reg[rk];
    if (local < 0 || !f->number[local]) {
        E("        if (%s.t != P8_NUM) { P8_ROUTE(%d, type_fail); goto U%d; }\n", at, site, fail);
        if (local >= 0) f->number[local] = 1;
    }
    sprintf(text, "%s.u.n", at);
}

static int fuse_fits(const Proto *p, int s, int e) {
    if (e - s > FUSE_VALS - 2) return 0;
    for (int pc = s; pc <= e; pc++) {
        const Instruction i = p->code[pc];
        const int op = GET_OPCODE(i), b = GETARG_B(i), c = GETARG_C(i);
        if (op == OP_GETTABLE || op == OP_GETTABUP) continue;
        if (ISK(b) && !ttisnumber(&p->k[INDEXK(b)])) return 0;
        if (ISK(c) && !ttisnumber(&p->k[INDEXK(c)])) return 0;
    }
    return 1;
}

static void emit_fused(const Proto *p, int s, int e, const Regs *live, int first_site) {
    Fuse f;
    memset(&f, 0, sizeof f);
    for (int r = 0; r < 256; r++) f.reg[r] = -1;
    E("    { /* %d..%d in C */\n        Val ", s, e);
    for (int v = 0; v < e - s; v++) E("%sv%d", v ? ", " : "", v);
    E(";\n");
    for (int pc = s; pc < e; pc++) {
        const Instruction i = p->code[pc];
        const int a = GETARG_A(i), b = GETARG_B(i), c = GETARG_C(i), op = GET_OPCODE(i);
        if (op == OP_GETTABLE || op == OP_GETTABUP) {
            char source[48];
            const int g = op == OP_GETTABUP ? global_of(p, b, c, 0) : -1;
            if (op == OP_GETTABLE) fuse_source(&f, b, source);
            else if (g < 0) sprintf(source, "(*cl->up[%d]->v)", up_index(p, b));
            else source[0] = 0;
            const int name = g < 0 ? str_id(svalue(&p->k[INDEXK(c)]), tsvalue(&p->k[INDEXK(c)])->len) : -1;
            int local = -1;
            for (int m = 0; g < 0 && m < f.reads; m++)
                if (f.read[m].key == name && !strcmp(f.read[m].source, source)) local = f.read[m].local;
            if (local < 0) {
                local = f.locals++;
                if (g >= 0) {
                    if (globals[g].native >= 0 && !globals[g].set) E("        v%d.u.f = %s; v%d.t = P8_CFN;\n", local, native_fns[globals[g].native], local);
                    else if (globals[g].constant >= 0 && !globals[g].set) E("        v%d.u.n = (fix32_t)0x%xu; v%d.t = P8_NUM;\n", local, const_globals[globals[g].constant].raw, local);
                    else E("        v%d = G%d;\n", local, g);
                } else {
                    E("        if (!p8_fld(&v%d, &%s, ", local, source);
                    emit_str_key(p, c);
                    E(", %d)) { P8_ROUTE(%d, field_fail); goto U%d; }\n", key_slot(p, c), first_site + s, s);
                    snprintf(f.read[f.reads].source, sizeof f.read[0].source, "%s", source);
                    f.read[f.reads].key = name;
                    f.read[f.reads++].local = local;
                }
            }
            f.reg[a] = local;
        } else {
            char x[40], y[40];
            fuse_number(p, &f, b, s, first_site + s, x);
            fuse_number(p, &f, c, s, first_site + s, y);
            const int local = f.locals++;
            E("        v%d.u.n = %s(%s, %s); v%d.t = P8_NUM;\n", local, op == OP_ADD ? "fix32_add" : "fix32_sub", x, y, local);
            f.number[local] = 1;
            f.reg[a] = local;
        }
    }
    const Instruction i = p->code[e];
    const int op = GET_OPCODE(i);
    char x[40], y[40];
    fuse_number(p, &f, GETARG_B(i), s, first_site + s, x);
    fuse_number(p, &f, GETARG_C(i), s, first_site + s, y);
    for (int r = 0; r < 256; r++)
        if (f.reg[r] >= 0 && (reg_in(&live[e + 1], r) || reg_in(&live[e + 2], r))) E("        R[%d] = v%d;\n", r, f.reg[r]);
    for (int pc = s; pc <= e; pc++) E("        P8_HIT(%d); P8_ROUTE(%d, fused);\n", first_site + pc, first_site + pc);
    E("        if ((%s %s %s) != %d) goto L%d;\n        goto L%d;\n    }\nU%d:;\n", x,
      op == OP_EQ ? "==" : op == OP_LT ? "<" : "<=", y, GETARG_A(i), e + 2, e + 1, s);
}

/* ------------------------------------------------- loops of rejected elements */
/* The body of `for i ... do o=t[i] if <tests on o> then ... end end` up to its
 * last test only reads fields, adds and compares, and every failing test goes to
 * the next iteration.  Nothing is written that anything else reads, so the whole
 * run of rejected elements is walked in C: what does not depend on the element
 * is computed once, and the loop stops at the first element that passes, or at
 * anything that is not a plain read. */
#define SKIP_LEN 60
typedef struct { int base, end, element; } Skip;

static int skip_reads(int *read_first, const int *written, int rk, int index) {
    if (ISK(rk)) return 1;
    if (rk == index) return 0;
    if (!written[rk]) read_first[rk] = 1;
    return 1;
}

static int skip_loop(const Proto *p, const unsigned char *target, int s, Skip *k) {
    if (s < 1 || GET_OPCODE(p->code[s - 1]) != OP_FORPREP) return 0;
    const int base = GETARG_A(p->code[s - 1]), index = base + 3, loop = s + GETARG_sBx(p->code[s - 1]);
    int written[256] = { 0 }, read_first[256] = { 0 }, element = -1, at = -1, tests = 0, end = 0;
    for (int pc = s; pc < loop && pc < s + SKIP_LEN; pc++) {
        const Instruction i = p->code[pc];
        const int a = GETARG_A(i), b = GETARG_B(i), c = GETARG_C(i), op = GET_OPCODE(i);
        if (pc > s && target[pc] && pc != end) break; /* a test skips its jump to here */
        if (op == OP_EQ || op == OP_LT || op == OP_LE || op == OP_TEST) {
            if (op == OP_TEST ? !skip_reads(read_first, written, a, index)
                              : !skip_reads(read_first, written, b, index) || !skip_reads(read_first, written, c, index)) break;
            if (op != OP_TEST && op != OP_EQ && ((ISK(b) && !ttisnumber(&p->k[INDEXK(b)])) || (ISK(c) && !ttisnumber(&p->k[INDEXK(c)])))) break;
            if (GET_OPCODE(p->code[pc + 1]) != OP_JMP || !jump_to(p, pc + 1, loop)) break;
            tests++;
            end = ++pc + 1;
            continue;
        }
        if (op == OP_GETTABLE && c == index && element < 0) {
            if (!skip_reads(read_first, written, b, index)) break;
            element = a;
            at = pc;
        } else if (op == OP_GETTABLE) {
            if (!const_string_key(p, c) || !skip_reads(read_first, written, b, index)) break;
        } else if (op == OP_GETTABUP) {
            if (global_of(p, b, c, 0) < 0 && !const_string_key(p, c)) break;
        } else if (op == OP_ADD || op == OP_SUB) {
            if ((ISK(b) && !ttisnumber(&p->k[INDEXK(b)])) || (ISK(c) && !ttisnumber(&p->k[INDEXK(c)]))) break;
            if (!skip_reads(read_first, written, b, index) || !skip_reads(read_first, written, c, index)) break;
        } else if (op != OP_GETUPVAL) break;
        /* a local that outlives the loop must be written by every iteration */
        if (read_first[a] || (a >= base && a <= index) || (a < base && tests)) break;
        written[a] = 1;
    }
    if (element < 0 || at >= end || tests < 2) return 0;
    k->base = base;
    k->end = end;
    k->element = at;
    return 1;
}

typedef struct { Fuse f; int varies[FUSE_VALS]; } SkipEmit;

/* a number operand of the loop: its fix32 expression, checked once */
static void skip_number(const Proto *p, SkipEmit *e, int rk, int emit, const char *fail, char *text) {
    if (ISK(rk)) { sprintf(text, "(fix32_t)0x%xu", (unsigned)(uint32_t)(int32_t)nvalue(&p->k[INDEXK(rk)])); return; }
    char at[24];
    fuse_source(&e->f, rk, at);
    const int local = e->f.reg[rk];
    if (emit && (local < 0 || !e->f.number[local])) E("            if (%s.t != P8_NUM) %s;\n", at, fail);
    sprintf(text, "%s.u.n", at);
}

/* the operand of an equality: a pointer to the value */
static void skip_pointer(const Proto *p, SkipEmit *e, int rk) {
    if (ISK(rk)) emit_rk(p, rk);
    else if (e->f.reg[rk] < 0) E("&R[%d]", rk);
    else E("&v%d", e->f.reg[rk]);
}

/* one pass over the body: the invariant part (inside 0) or the loop (inside 1) */
static void skip_pass(const Proto *p, const Skip *k, int s, int inside) {
    SkipEmit e;
    memset(&e, 0, sizeof e);
    for (int r = 0; r < 256; r++) e.f.reg[r] = -1;
    char leave[24];
    sprintf(leave, inside ? "break" : "goto S%d", s);
    for (int pc = s; pc < k->end; pc++) {
        const Instruction i = p->code[pc];
        const int a = GETARG_A(i), b = GETARG_B(i), c = GETARG_C(i), op = GET_OPCODE(i);
        if (op == OP_EQ || op == OP_LT || op == OP_LE) {
            if (inside) {
                const int nil = ISK(c) && ttisnil(&p->k[INDEXK(c)]) && !ISK(b);
                if (op == OP_EQ && nil) {
                    char at[24];
                    fuse_source(&e.f, b, at);
                    E("            if (%s.t %s P8_NIL) continue;\n", at, a ? "==" : "!=");
                } else if (op == OP_EQ) {
                    E("            { const int q_ = p8_pure_eq(");
                    skip_pointer(p, &e, b);
                    E(", ");
                    skip_pointer(p, &e, c);
                    E("); if (q_ < 0) break; if (q_ == %d) continue; }\n", a);
                } else {
                    char x[40], y[40];
                    skip_number(p, &e, b, 1, leave, x);
                    skip_number(p, &e, c, 1, leave, y);
                    E("            if ((%s %s %s) == %d) continue;\n", x, op == OP_LT ? "<" : "<=", y, a);
                }
            }
            pc++;
            continue;
        }
        if (op == OP_TEST) {
            if (inside) {
                char at[24];
                fuse_source(&e.f, a, at);
                E("            if ((%s.t != P8_NIL && (%s.t != P8_BOOL || %s.u.b)) == %d) continue;\n", at, at, at, c);
            }
            pc++;
            continue;
        }
        if (op == OP_ADD || op == OP_SUB) {
            int varies = 0;
            if (!ISK(b) && e.f.reg[b] >= 0) varies |= e.varies[e.f.reg[b]];
            if (!ISK(c) && e.f.reg[c] >= 0) varies |= e.varies[e.f.reg[c]];
            char x[40], y[40];
            const int emit = varies == inside;
            skip_number(p, &e, b, emit, leave, x);
            skip_number(p, &e, c, emit, leave, y);
            const int local = e.f.locals++;
            if (emit) E("            v%d.u.n = %s(%s, %s); v%d.t = P8_NUM;\n", local, op == OP_ADD ? "fix32_add" : "fix32_sub", x, y, local);
            e.f.number[local] = 1;
            e.varies[local] = varies;
            e.f.reg[a] = local;
            continue;
        }
        char source[48];
        int local = e.f.locals, varies = 0;
        const int g = op == OP_GETTABUP ? global_of(p, b, c, 0) : -1;
        if (op == OP_GETUPVAL) {
            if (!inside) E("            v%d = *cl->up[%d]->v;\n", local, up_index(p, b));
        } else if (op == OP_GETTABLE && pc == k->element) {
            char table[24];
            fuse_source(&e.f, b, table);
            varies = 1;
            if (inside) {
                E("            if (%s.t != P8_TAB || (unsigned)(i_ - 1) >= %s.u.t->asize) break;\n", table, table);
                E("            v%d = %s.u.t->arr[i_ - 1];\n", local, table);
                E("            if (v%d.t == P8_NIL && p8_tab_meta(%s.u.t)) break;\n", local, table);
            }
        } else if (g >= 0) {
            if (!inside) {
                if (globals[g].native >= 0 && !globals[g].set) E("            v%d.u.f = %s; v%d.t = P8_CFN;\n", local, native_fns[globals[g].native], local);
                else if (globals[g].constant >= 0 && !globals[g].set) E("            v%d.u.n = (fix32_t)0x%xu; v%d.t = P8_NUM;\n", local, const_globals[globals[g].constant].raw, local);
                else E("            v%d = G%d;\n", local, g);
            }
        } else {
            if (op == OP_GETTABLE) {
                fuse_source(&e.f, b, source);
                varies = e.f.reg[b] >= 0 && e.varies[e.f.reg[b]];
            } else sprintf(source, "(*cl->up[%d]->v)", up_index(p, b));
            const int name = str_id(svalue(&p->k[INDEXK(c)]), tsvalue(&p->k[INDEXK(c)])->len);
            int found = -1;
            for (int m = 0; m < e.f.reads; m++)
                if (e.f.read[m].key == name && !strcmp(e.f.read[m].source, source)) found = e.f.read[m].local;
            if (found >= 0) { e.f.reg[a] = found; continue; }
            if (varies == inside) {
                E("            if (!p8_fld(&v%d, &%s, ", local, source);
                emit_str_key(p, c);
                E(", %d)) %s;\n", key_slot(p, c), leave);
            }
            snprintf(e.f.read[e.f.reads].source, sizeof e.f.read[0].source, "%s", source);
            e.f.read[e.f.reads].key = name;
            e.f.read[e.f.reads++].local = local;
        }
        e.f.locals++;
        e.varies[local] = varies;
        e.f.reg[a] = local;
    }
}

static void emit_skip(const Proto *p, const Skip *k, int s) {
    E("    { /* %d..%d: rejected elements, in C */\n        int i_, last_;\n        Val ", s, k->end - 1);
    for (int v = 0; v < k->end - s; v++) E("%sv%d", v ? ", " : "", v);
    E(";\n        if (p8_loop_span(&R[%d], &i_, &last_)) {\n", k->base);
    skip_pass(p, k, s, 0);
    E("          for (; i_ < last_; i_++) {\n");
    skip_pass(p, k, s, 1);
    E("            break;\n          }\n");
    E("          R[%d].u.n = R[%d].u.n = fix32_from_int(i_);\n        }\n    }\nS%d:;\n", k->base, k->base + 3, s);
}

/* --------------------------------------------------------- inline natives */
/* A call of a built-in the cartridge never redefines, on numbers: the C
 * operation in line, the plain call for anything else. */
static const struct { const char *name, *fn; int args; } INLINE_NATIVE[] = {
    { "count", "p8_len_p", 1 }, /* a table: its length */
    { "abs", "fix32_abs", 1 }, { "flr", "fix32_flr", 1 }, { "max", "fix32_max", 2 }, { "min", "fix32_min", 2 },
};

static int inline_native(const Proto *p, const unsigned char *target, int pc) {
    const Instruction call = p->code[pc];
    const int a = GETARG_A(call);
    if (GETARG_C(call) != 2 || !GETARG_B(call)) return -1;
    for (int at = pc; at > 0 && !target[at]; at--) {
        const Instruction i = p->code[at - 1];
        if (!writes_register(i, a)) continue;
        if (GET_OPCODE(i) != OP_GETTABUP || GETARG_A(i) != a) return -1;
        const int g = global_of(p, GETARG_B(i), GETARG_C(i), 0);
        if (g < 0 || globals[g].native < 0 || globals[g].set) return -1;
        for (unsigned n = 0; n < sizeof INLINE_NATIVE / sizeof *INLINE_NATIVE; n++)
            if (!strcmp(globals[g].name, INLINE_NATIVE[n].name) && INLINE_NATIVE[n].args == GETARG_B(call) - 1) return (int)n;
        return -1;
    }
    return -1;
}

static void emit_proto(const Proto *p, int id, int first_site, const char **paths) {
    const int n = p->sizecode;
    unsigned char *target = calloc((size_t)n + 2, 1);
    int has_closure_upvals = 0;
    for (int pc = 0; pc < n; pc++) {
        const Instruction i = p->code[pc];
        switch (GET_OPCODE(i)) {
        case OP_JMP: case OP_FORLOOP: case OP_FORPREP: case OP_TFORLOOP: target[pc + 1 + GETARG_sBx(i)] = 1; break;
        case OP_EQ: case OP_LT: case OP_LE: case OP_TEST: case OP_TESTSET: target[pc + 2] = 1; break;
        case OP_LOADBOOL: if (GETARG_C(i)) target[pc + 2] = 1; break;
        case OP_CLOSURE: {
            const Proto *child = p->p[GETARG_Bx(i)];
            for (int u = 0; u < child->sizeupvalues; u++)
                if (child->upvalues[u].instack && !is_env_upvalue(child, u)) has_closure_upvals = 1;
            break;
        }
        default: break;
        }
    }
    Regs *const numbers = generic_mode() ? NULL : number_flow(p);
    const int vararg = p->is_vararg != 0;
    const int fusing = !generic_mode() && !env_table;
    Regs *const live = fusing ? live_flow(p) : NULL;
    /* registers a closure holds are read behind the code's back */
    if (live)
        for (int k = 0; k < p->sizep; k++)
            for (int u = 0; u < p->p[k]->sizeupvalues; u++)
                if (p->p[k]->upvalues[u].instack)
                    for (int pc = 0; pc < n + 3; pc++) use_reg(&live[pc], p->p[k]->upvalues[u].idx);
    int *const fused = calloc((size_t)n + 1, sizeof *fused); /* end + 1 of the run from pc */
    for (int pc = 0; fusing && pc < n; pc++) {
        const int e = fusable_read(p, p->code[pc]) ? fuse_end(p, target, pc) : -1;
        if (e < 0 || !fuse_fits(p, pc, e)) continue;
        fused[pc] = e + 1;
        target[e + 1] = 1;
        pc = e;
    }
    int slow_until = -1; /* the plain code of a fused run: out of line reads */
    const int maxstack = p->maxstacksize;
    E("static int f%d(Val *base, int nargs, Clo *cl) {\n", id);
    E("    P8_ENTER();\n");
    if (is_method_proto(id)) /* cl is the table itself: give the body its upvalue */
        E("    Val self_ = V_TAB((Tab *)cl); UpV up_ = { &self_ }; struct { P8Fn fn; UpV *up[1]; } env_ = { 0, { &up_ } }; cl = (Clo *)&env_;\n");
    E("    Val *R = %s; Val *const old_top = p8_top; int top = 0; (void)cl; (void)top;\n", vararg ? "base + nargs" : "base");
    if (vararg) E("    const int nvar = nargs > %d ? nargs - %d : 0; (void)nvar;\n", p->numparams, p->numparams);
    E("    if (R + %d > p8_stack + P8_STACK_VALS) p8_error(\"stack overflow\", \"\");\n", maxstack);
    if (resumable) {
        E("    const int slot = base - p8_stack;\n");
        E("    if (resume[slot].pc) { top = resume[slot].top; p8_top = R + %d;\n", maxstack);
        E("        int pc = resume[slot].pc; resume[slot].pc = 0; switch (pc) {\n");
        for (int pc = 0; pc < n; ++pc) {
            OpCode op = GET_OPCODE(p->code[pc]);
            if (op == OP_CALL || op == OP_TAILCALL || op == OP_TFORCALL)
                E("        case %d: goto resume%d;\n", pc + 1, pc);
            const Instruction at = p->code[pc];
            if (op == OP_GETTABLE || op == OP_SETTABLE || op == OP_SELF ||
                (op == OP_GETTABUP && !is_env_upvalue(p, GETARG_B(at))) ||
                (op == OP_SETTABUP && !is_env_upvalue(p, GETARG_A(at))))
                E("        case %d: goto meta%d;\n", pc + 1, pc);
        }
        E("        default: p8_error(\"invalid resume point\", \"\"); } }\n");
    }
    if (vararg) E("    for (int i = 0; i < %d; i++) R[i] = i < %d && i < nargs ? base[i] : V_NIL;\n", maxstack, p->numparams);
    else E("    for (int i = nargs; i < %d; i++) R[i] = V_NIL;\n", maxstack);
    E("    p8_top = R + %d; P8_TRACK_STACK(p8_top);\n", maxstack);
    for (int pc = 0; pc < n; pc++) {
        const Instruction i = p->code[pc];
        const int a = GETARG_A(i), b = GETARG_B(i), c = GETARG_C(i), bx = GETARG_Bx(i), sbx = GETARG_sBx(i);
        const OpCode op = GET_OPCODE(i);
        if (target[pc]) E("L%d:;\n", pc);
        {
            Filter filter;
            Skip skip;
            if (fusing && skip_loop(p, target, pc, &skip)) {
                E("    { P8_SCAN_START(R[%d]);\n", skip.base);
                emit_skip(p, &skip, pc);
                E("    P8_SCAN_END(%d, R[%d]); }\n", first_site + pc, skip.base);
            }
            /* before the element is read: the table is in its register by then */
            else if (!(fusing && (skip_loop(p, target, pc - 1, &skip) || skip_loop(p, target, pc - 2, &skip))))
            for (int start = pc - 1; start <= pc; start++)
                if (!generic_mode() && start >= 0 && loop_filter(p, start, &filter) && filter.at == pc) {
                    const int base = GETARG_A(p->code[filter.loop]);
                    E("    { P8_SCAN_START(R[%d]);\n", base);
                    emit_filter(p, &filter);
                    E("    P8_SCAN_END(%d, R[%d]); }\n", first_site + pc, base);
                }
        }
        const int both = numbers && (op == OP_ADD || op == OP_SUB || op == OP_MUL || op == OP_DIV || op == OP_MOD ||
                                     op == OP_BAND || op == OP_BOR || op == OP_BXOR || op == OP_EQ || op == OP_LT || op == OP_LE) &&
                         rk_num(p, &numbers[pc], b) && rk_num(p, &numbers[pc], c);
        const int site = first_site + pc;
        const char *path = NULL;
        if (fused[pc]) {
            emit_fused(p, pc, fused[pc] - 1, live, first_site);
            slow_until = fused[pc] - 1;
        }
        in_slow_run = pc <= slow_until;
        E("    P8_HIT(%d); ", first_site + pc);
        E("/* %d %s %d %d %d */ ", pc, luaP_opnames[op], a, b, c);
        switch (op) {
        case OP_MOVE: E("R[%d] = R[%d];\n", a, b); break;
        case OP_LOADK: E("R[%d] = ", a); emit_k(p, bx); E(";\n"); break;
        case OP_LOADKX: E("R[%d] = ", a); emit_k(p, (int)GETARG_Ax(p->code[pc + 1])); E(";\n"); break;
        case OP_LOADBOOL: E("R[%d] = %s;\n", a, b ? "p8_k_true" : "p8_k_false"); if (c) E("    goto L%d;\n", pc + 2); break;
        case OP_LOADNIL: E("for (int i = %d; i <= %d; i++) R[i] = p8_k_nil;\n", a, a + b); break;
        case OP_GETUPVAL:
            if (is_env_upvalue(p, b)) { fprintf(stderr, "error: _ENV as a value is not supported\n"); exit(1); }
            E("R[%d] = *cl->up[%d]->v;\n", a, up_index(p, b));
            break;
        case OP_GETTABUP: {
            const int g = global_of(p, b, c, 0);
            if (g >= 0 && globals[g].native >= 0 && !globals[g].set) E("R[%d].u.f = %s; R[%d].t = P8_CFN;\n", a, native_fns[globals[g].native], a);
            else if (g >= 0 && globals[g].constant >= 0 && !globals[g].set) E("R[%d].u.n = (fix32_t)0x%xu; R[%d].t = P8_NUM;\n", a, const_globals[globals[g].constant].raw, a);
            else if (g >= 0) E("R[%d] = G%d;\n", a, g);
            else { path = rk_is_str(p, c) ? "read_string" : "read"; emit_get(p, pc, a, b, c, 1); }
            break;
        }
        case OP_GETTABLE:
            path = rk_is_str(p, c) ? "read_string" : "read";
            emit_get(p, pc, a, b, c, 0);
            break;
        case OP_SETTABUP: {
            const int g = global_of(p, a, b, 1);
            if (g >= 0) { E("G%d = *", g); emit_rk(p, c); E(";\n"); }
            else { path = "write"; emit_set(p, pc, a, b, c, 1); }
            break;
        }
        case OP_SETUPVAL: E("*cl->up[%d]->v = R[%d];\n", up_index(p, b), a); break;
        case OP_SETTABLE: path = "write"; emit_set(p, pc, a, b, c, 0); break;
        case OP_NEWTABLE: {
            const int shape = shape_at(id, pc);
            const int hinted = luaO_fb2int(c);
            if (shape < 0) E("p8_newtab_p(&R[%d], %d, %d);\n", a, luaO_fb2int(b), hinted);
            else E("p8_newrec_p(&R[%d], %d, %d, %d);\n", a, shape, luaO_fb2int(b), hinted > shapes[shape].n ? hinted - shapes[shape].n : 0);
            break;
        }
        case OP_SELF:
            E("R[%d] = R[%d]; ", a + 1, b);
            path = rk_is_str(p, c) ? "read_string" : "read";
            emit_get(p, pc, a, a + 1, c, 0);
            break;
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD:
            if (both) {
                static const char *const raw[] = { "fix32_add", "fix32_sub", "fix32_mul", "fix32_div", "fix32_mod" };
                if (paths) specialized_ops++;
                E("R[%d].u.n = %s(", a, raw[op - OP_ADD]); emit_raw(p, b); E(", "); emit_raw(p, c); E("); R[%d].t = P8_NUM;\n", a);
                break;
            }
            path = "numeric"; E("%s(&R[%d], ", ARITH_FN[op - OP_ADD], a); emit_rk(p, b); E(", "); emit_rk(p, c); E(");\n");
            break;
        case OP_POW: case OP_IDIV: case OP_BAND: case OP_BOR: case OP_BXOR: case OP_SHL: case OP_SHR: case OP_LSHR: case OP_ROTL: case OP_ROTR: {
            static const struct { OpCode op; const char *name; } map[] = {
                { OP_POW, "P8_OP_POW" }, { OP_IDIV, "P8_OP_IDIV" }, { OP_BAND, "P8_OP_BAND" }, { OP_BOR, "P8_OP_BOR" },
                { OP_BXOR, "P8_OP_BXOR" }, { OP_SHL, "P8_OP_SHL" }, { OP_SHR, "P8_OP_SHR" }, { OP_LSHR, "P8_OP_LSHR" },
                { OP_ROTL, "P8_OP_ROTL" }, { OP_ROTR, "P8_OP_ROTR" },
            };
            const char *name = "";
            if (both) { /* AND, OR, XOR act on the raw bits */
                if (paths) specialized_ops++;
                E("R[%d].u.n = (fix32_t)((uint32_t)", a); emit_raw(p, b);
                E(" %c (uint32_t)", op == OP_BAND ? '&' : op == OP_BOR ? '|' : '^'); emit_raw(p, c);
                E("); R[%d].t = P8_NUM;\n", a);
                break;
            }
            if (op == OP_POW) uses_pow = 1;
            for (unsigned m = 0; m < sizeof map / sizeof *map; m++) if (map[m].op == op) name = map[m].name;
            path = "numeric"; E("p8_arith_p(%s, &R[%d], ", name, a); emit_rk(p, b); E(", "); emit_rk(p, c); E(");\n");
            break;
        }
        case OP_UNM: path = "numeric"; E("p8_unm_p(&R[%d], &R[%d]);\n", a, b); break;
        case OP_PEEK: case OP_PEEK2: case OP_PEEK4:
            uses_mem = 1;
            E("p8_peek_p(&R[%d], &R[%d], %d);\n", a, b, op == OP_PEEK ? 1 : op == OP_PEEK2 ? 2 : 4);
            break;
        case OP_NOT: E("R[%d] = P8_TRUTHY(R[%d]) ? p8_k_false : p8_k_true;\n", a, b); break;
        case OP_LEN: path = "length"; E("p8_len_p(&R[%d], &R[%d]);\n", a, b); break;
        case OP_CONCAT: path = "concat"; E("p8_concat_p(&R[%d], &R[%d], %d);\n", a, b, c - b + 1); break;
        case OP_JMP:
            if (a) E("p8_upval_close(&R[%d]); ", a - 1);
            E("goto L%d;\n", pc + 1 + sbx);
            break;
        case OP_EQ: case OP_LT: case OP_LE: {
            static const char *const fn[] = { "p8_eqi_p", "p8_lti_p", "p8_lei_p" };
            if (both) {
                static const char *const sign[] = { "==", "<", "<=" };
                if (paths) specialized_ops++;
                E("if (("); emit_raw(p, b); E(" %s ", sign[op - OP_EQ]); emit_raw(p, c); E(") != %d) goto L%d;\n", a, pc + 2);
                break;
            }
            path = "compare"; E("if (%s(", fn[op - OP_EQ]); emit_rk(p, b); E(", "); emit_rk(p, c); E(") != %d) goto L%d;\n", a, pc + 2);
            break;
        }
        case OP_TEST: E("if (P8_TRUTHY(R[%d]) != %d) goto L%d;\n", a, c, pc + 2); break;
        case OP_TESTSET: E("if (P8_TRUTHY(R[%d]) != %d) goto L%d; else R[%d] = R[%d];\n", b, c, pc + 2, a, b); break;
        case OP_CALL: {
            path = "call";
            const int native = fusing ? inline_native(p, target, pc) : -1;
            if (native >= 0 && !strcmp(INLINE_NATIVE[native].name, "count"))
                E("if (P8_NATIVE_OK(%d, R[%d].t == P8_TAB)) p8_len_p(&R[%d], &R[%d]); else ", site, a + 1, a, a + 1);
            else if (native >= 0) {
                const int args = INLINE_NATIVE[native].args;
                E("if (P8_NATIVE_OK(%d, R[%d].t == P8_NUM", site, a + 1);
                if (args == 2) E(" && R[%d].t == P8_NUM", a + 2);
                E(")) { R[%d].u.n = %s(R[%d].u.n", a, INLINE_NATIVE[native].fn, a + 1);
                if (args == 2) E(", R[%d].u.n", a + 2);
                E("); R[%d].t = P8_NUM; } else ", a);
            }
            if (resumable) E("resume%d: ", pc);
            E("{ int n_ = p8_call(&R[%d], ", a);
            if (b) E("%d", b - 1); else E("top - %d", a + 1);
            E(");");
            emit_suspend(pc);
            if (c == 0) E(" top = %d + n_;", a);
            else if (c > 1) E(" for (int i_ = n_; i_ < %d; i_++) R[%d + i_] = V_NIL;", c - 1, a);
            /* c == 1: the results are dropped, and p8_call returns n_ >= 0 */
            E(" }\n");
            break;
        }
        case OP_TAILCALL:
            path = "call";
            if (has_closure_upvals) E("p8_upval_close(R); ");
            if (resumable) E("resume%d: ", pc);
            E("{ int n_ = p8_call(&R[%d], ", a);
            if (b) E("%d", b - 1); else E("top - %d", a + 1);
            E(");");
            emit_suspend(pc);
            E(" for (int i_ = 0; i_ < n_; i_++) base[i_] = R[%d + i_]; p8_top = old_top; P8_LEAVE(); return n_; }\n", a);
            break;
        case OP_RETURN:
            if (has_closure_upvals) E("p8_upval_close(R); ");
            E("{ int n_ = ");
            if (b) E("%d", b - 1); else E("top - %d", a);
            E("; for (int i_ = 0; i_ < n_; i_++) base[i_] = R[%d + i_]; p8_top = old_top; P8_LEAVE(); return n_; }\n", a);
            break;
        case OP_FORPREP: path = "numeric"; E("p8_forprep(&R[%d]); goto L%d;\n", a, pc + 1 + sbx); break;
        case OP_FORLOOP:
            E("{ const fix32_t step_ = R[%d].u.n, prev_ = R[%d].u.n, idx_ = fix32_add(prev_, step_), limit_ = R[%d].u.n;\n", a + 2, a, a + 1);
            E("      const int wrapped_ = step_ > 0 ? (idx_ < prev_ && prev_ <= limit_) : (prev_ < idx_ && limit_ <= prev_);\n");
            E("      if (!wrapped_ && (step_ > 0 ? idx_ <= limit_ : limit_ <= idx_)) { R[%d] = V_NUM(idx_); R[%d] = V_NUM(idx_); goto L%d; } }\n", a, a + 3, pc + 1 + sbx);
            break;
        case OP_TFORCALL:
            path = "call";
            E("R[%d] = R[%d]; R[%d] = R[%d]; R[%d] = R[%d];\n", a + 5, a + 2, a + 4, a + 1, a + 3, a);
            if (resumable) E("resume%d: ", pc);
            E("    { int n_ = p8_call(&R[%d], 2);", a + 3);
            emit_suspend(pc);
            E(" for (int i_ = n_; i_ < %d; i_++) R[%d + i_] = V_NIL; }\n", c, a + 3);
            break;
        case OP_TFORLOOP: E("if (R[%d].t != P8_NIL) { R[%d] = R[%d]; goto L%d; }\n", a + 1, a, a + 1, pc + 1 + sbx); break;
        case OP_SETLIST: {
            path = "write_list"; int cc = c;
            if (cc == 0) cc = (int)GETARG_Ax(p->code[pc + 1]);
            E("{ const int n_ = ");
            if (b) E("%d", b); else E("top - %d", a + 1);
            E("; for (int i_ = 1; i_ <= n_; i_++) p8_tab_seti(R[%d].u.t, %d + i_, R[%d + i_]); }\n", a, (cc - 1) * LFIELDS_PER_FLUSH, a);
            break;
        }
        case OP_CLOSURE: {
            const int set = method_set_at(id, pc);
            if (set >= 0) {
                E("p8_tab_methods(R[%d].u.t, %d);\n", method_sets[set].reg, set);
                pc += 2 * method_sets[set].count - 1;
                break;
            }
            const Proto *child = p->p[bx];
            const int cid = proto_id(child), nup = up_count(child);
            if (nup == 0) E("R[%d] = V_FUN(&C%d);\n", a, cid);
            else {
                E("{ Clo *c_ = p8_clo_new(f%d, %d); R[%d] = V_FUN(c_);", cid, nup, a);
                for (int u = 0; u < child->sizeupvalues; u++) {
                    if (is_env_upvalue(child, u)) continue;
                    if (child->upvalues[u].instack) E(" c_->up[%d] = p8_upval_find(&R[%d]);", up_index(child, u), child->upvalues[u].idx);
                    else E(" c_->up[%d] = cl->up[%d];", up_index(child, u), up_index(p, child->upvalues[u].idx));
                }
                E(" }\n");
            }
            break;
        }
        case OP_VARARG:
            E("{ const int n_ = ");
            if (b) E("%d", b - 1); else E("nvar");
            E("; for (int i_ = 0; i_ < n_; i_++) R[%d + i_] = i_ < nvar ? base[%d + i_] : V_NIL;", a, p->numparams);
            if (b) E(" }\n"); else E(" top = %d + n_; }\n", a);
            break;
        case OP_EXTRAARG: E(";\n"); break;
        default:
            fprintf(stderr, "error: unsupported opcode %s in function %d\n", luaP_opnames[op], id);
            exit(1);
        }
        if (paths) paths[site] = path;
    }
    E("}\n\n");
    free(target);
    free(numbers);
}

/* ------------------------------------------------------------------ main */
static void c_string(FILE *f, const char *s, size_t len) {
    fputc('"', f);
    for (size_t i = 0; i < len; i++) {
        const unsigned char ch = (unsigned char)s[i];
        if (ch == '"' || ch == '\\') fprintf(f, "\\%c", ch);
        else if (ch >= 32 && ch < 127 && ch != '?') fputc(ch, f);
        else fprintf(f, "\\%03o", ch);
    }
    fputc('"', f);
}

/* Lexical preorder, independent of the numbering chosen for C symbols. */
static void emit_identity(const Proto *p, int *ordinal) {
    E("    { f%d, %d, (const char *const[]){ ", proto_id(p), (*ordinal)++);
    for (int u = 0; u < p->sizeupvalues; ++u) {
        if (is_env_upvalue(p, u)) continue;
        const TString *name = p->upvalues[u].name;
        if (!name) { fprintf(stderr, "missing capture name\n"); exit(1); }
        c_string(out, getstr(name), strlen(getstr(name)));
        E(", ");
    }
    E("0 } },\n");
    for (int i = 0; i < p->sizep; ++i) emit_identity(p->p[i], ordinal);
}

static uint32_t p8c_hash(const char *s, size_t len) {
    uint32_t h = 2166136261u;
    while (len--) h = (h ^ (uint8_t)*s++) * 16777619u;
    return h;
}

static int word_at(const char *text, const char *name, size_t len) {
    for (const char *p = text; (p = strstr(p, name)); p += len) {
        const int before = p == text || !(isalnum((unsigned char)p[-1]) || p[-1] == '_');
        const int after = !(isalnum((unsigned char)p[len]) || p[len] == '_');
        if (before && after) return 1;
    }
    return 0;
}

/* femto8's Lua-written API (add, del, all, foreach, ...): the definitions
 * the cartridge reaches, directly or through each other, go in front of it. */
static void build_source(const char *cart_lua, char *dest, size_t size) {
    static char api[8192];
    strncpy(api, lua_api_string, sizeof api - 1);
    char *start[32], *stop[32];
    char name[32][24];
    int n = 0;
    for (char *p = api; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : 0) {
        if (strncmp(p, "function ", 9) || n == 32) continue;
        start[n] = p;
        size_t k = 0;
        for (const char *q = p + 9; *q && *q != '(' && k < 23; q++) name[n][k++] = *q;
        name[n][k] = 0;
        n++;
    }
    for (int i = 0; i < n; i++) stop[i] = i + 1 < n ? start[i + 1] : api + strlen(api);
    int need[32] = { 0 };
    for (int pass = 0, changed = 1; changed && pass < 8; pass++) {
        changed = 0;
        for (int i = 0; i < n; i++) {
            if (need[i]) continue;
            int native = 0;
            for (size_t k = 0; k < N_NATIVES; k++) native |= !strcmp(native_names[k], name[i]);
            if (native || !strcmp(name[i], "pack")) continue;
            int used = word_at(cart_lua, name[i], strlen(name[i]));
            for (int j = 0; j < n && !used; j++) {
                if (!need[j]) continue;
                const char tmp = *stop[j];
                *stop[j] = 0;
                used = word_at(start[j] + 9 + strlen(name[j]), name[i], strlen(name[i]));
                *stop[j] = tmp;
            }
            if (used) { need[i] = 1; changed = 1; }
        }
    }
    size_t len = 0;
    for (int i = 0; i < n; i++)
        if (need[i]) len += (size_t)snprintf(dest + len, size - len, "%.*s\n", (int)(stop[i] - start[i]), start[i]);
    snprintf(dest + len, size - len, "%s", cart_lua);
}

static int is_env_name(const TString *name) { return name && !strcmp(getstr(name), "_ENV"); }

/* _ENV read or written as a value, a computed global name, or a local _ENV */
static int needs_env_table(void) {
    for (int f = 0; f < n_protos; f++) {
        const Proto *p = protos[f];
        for (int v = 0; v < p->sizelocvars; v++) if (is_env_name(p->locvars[v].varname)) return 1;
        for (int pc = 0; pc < p->sizecode; pc++) {
            const Instruction i = p->code[pc];
            const OpCode op = GET_OPCODE(i);
            int upv = -1, key = 0;
            if (op == OP_GETUPVAL || op == OP_SETUPVAL) {
                if (is_env_name(p->upvalues[GETARG_B(i)].name)) return 1;
                continue;
            }
            if (op == OP_GETTABUP) { upv = GETARG_B(i); key = GETARG_C(i); }
            if (op == OP_SETTABUP) { upv = GETARG_A(i); key = GETARG_B(i); }
            if (upv >= 0 && is_env_name(p->upvalues[upv].name) && (!ISK(key) || !ttisstring(&p->k[INDEXK(key)]))) return 1;
        }
    }
    return 0;
}

/* what a name the cartridge can reach asks of the runtime */
static void note_name(const char *name) {
    if (!strcmp(name, "run")) uses_run = 1;
    if (!strcmp(name, "flip") || !strcmp(name, "coresume")) resumable = 1;
    if (!strcmp(name, "mset") || !strcmp(name, "sset") || !strcmp(name, "fset")) cart_writable = 1;
    if (!strncmp(name, "peek", 4) || !strncmp(name, "poke", 4) || !strncmp(name, "mem", 3) || !strcmp(name, "reload")) {
        uses_mem = 1;
        if (strncmp(name, "peek", 4)) cart_writable = 1;
        if (!strcmp(name, "reload")) uses_reload = 1;
    }
}

/* A .p8 source may hold raw NUL bytes inside string literals, but the cart
 * reader returns a C string.  Returns the path of a temporary copy with each NUL
 * written as the Lua escape \000, or NULL if the file needs none. */
static const char *escape_nuls(const char *path) {
    static char out[512];
    size_t len = strlen(path);
    if (len < 3 || strcmp(path + len - 3, ".p8")) return NULL;
    FILE *in = fopen(path, "rb");
    if (!in) return NULL;
    int c, found = 0;
    while (!found && (c = fgetc(in)) != EOF) found = c == 0;
    if (!found) { fclose(in); return NULL; }
    const char *tmp = getenv("TMPDIR");
    snprintf(out, sizeof out, "%s/p8c-XXXXXX.p8", tmp && *tmp ? tmp : ".");
    int fd = mkstemps(out, 3);
    FILE *copy = fd < 0 ? NULL : fdopen(fd, "wb");
    if (!copy) { fclose(in); return NULL; }
    rewind(in);
    while ((c = fgetc(in)) != EOF)
        if (c) fputc(c, copy);
        else fputs("\\000", copy);
    fclose(in);
    fclose(copy);
    return out;
}

int p8c_main(int argc, char **argv) {
    const char *path = 0, *outdir = 0;
    int info = 0, dump_lua = 0, legacy = 0;
    precise_arg = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc) outdir = argv[++i];
        else if (!strcmp(argv[i], "--info")) info = 1;
        else if (!strcmp(argv[i], "--lua")) dump_lua = 1;
        else if (!strcmp(argv[i], "--precise")) precise_arg = 1;
        else if (!strcmp(argv[i], "--legacy-reader")) legacy = 1;
        else path = argv[i];
    }
    if (!path || (!outdir && !info && !dump_lua)) { fprintf(stderr, "usage: p8c [--legacy-reader] cart.p8|cart.p8.png (-o dir | --info)\n"); return 1; }
    static char cart_lua[128 * 1024];
    size_t len = strlen(path);
    if (!legacy && len >= 3 && path[len-3] == '.' &&
        (path[len-2] == 'p' || path[len-2] == 'P') && path[len-1] == '8') {
        if (p8_read_text(path, cart, cart_lua, sizeof cart_lua)) return 1;
    } else if (!legacy) {
        if (p8_read_png(path, cart, cart_lua, sizeof cart_lua)) return 1;
    } else {
        static uint8_t scratch[128 * 1024];
        m_file_buffer = malloc(sizeof scratch);
        if (!m_file_buffer) return 1;
        const char *escaped = escape_nuls(path);
        int parsed = parse_cart_file(escaped ? escaped : path, cart, scratch, scratch, cart_lua, NULL);
        if (escaped) remove(escaped);
        if (parsed != 0) return 1;
    }
    build_source(cart_lua, lua_source, sizeof lua_source);
    if (dump_lua) { fputs(lua_source, stdout); return 0; }
    lua_State *L = luaL_newstate();
    if (luaL_loadbuffer(L, lua_source, strlen(lua_source), "=cart") != 0) {
        fprintf(stderr, "%s\n", lua_tostring(L, -1));
        return 1;
    }
    const Proto *main_proto = clLvalue(L->top - 1)->p;
    collect(main_proto);
    env_table = needs_env_table();
    find_method_sets();
    find_shapes();
    place_shapes();
    if (env_table) /* any name can be reached: go by the strings the cartridge holds */
        for (int f = 0; f < n_protos; f++)
            for (int k = 0; k < protos[f]->sizek; k++)
                if (ttisstring(&protos[f]->k[k])) note_name(svalue(&protos[f]->k[k]));

    /* discover the globals and strings first: they are numbered by use */
    out = fopen("/dev/null", "w");
    for (int i = 0; i < n_protos; i++) emit_proto(protos[i], i, 0, NULL);
    fclose(out);

    int warnings = 0;
    for (int i = 0; i < n_globals; i++) {
        const Global *g = &globals[i];
        if (g->get && !strcmp(g->name, "flip")) resumable = 1;
        if (g->get && !strcmp(g->name, "coresume")) resumable = 1;
        if (g->get && !g->set) note_name(g->name);
        if (g->get && !g->set && g->native < 0 && g->constant < 0) {
            fprintf(stderr, "warning: global '%s' is read but never defined (calling it stops the cartridge)\n", g->name);
            warnings++;
        }
    }
    if (uses_run && cart_writable) uses_reload = 1; /* run() takes the data as built again */
    if (info) {
        printf("functions %d, globals %d, strings %d, warnings %d\n", n_protos, n_globals, n_strs, warnings);
        return 0;
    }

    char file[1024];
    snprintf(file, sizeof file, "%s/p8_gen.c", outdir);
    out = fopen(file, "w");
    if (!out) { perror(file); return 1; }
    E("/* Generated by p8c from %s. */\n", path);
    /* The generated Lua code carries the game logic (field accesses, loops,
     * fixed-point math), so it is compiled for speed by default.  P8_GEN_SIZE
     * restores -Os for a cartridge that would not fit in flash. */
    E("#if defined(__GNUC__) && !defined(__clang__)\n"
      "#if defined(P8_GEN_SIZE)\n#pragma GCC optimize (\"Os\")\n#else\n#pragma GCC optimize (\"O2\")\n#endif\n#endif\n");
    E("#include \"p8rt.h\"\n#include <string.h>\n\n");
    E("#define P8_GEN_FUNCTIONS %d\n", n_protos);
    for (int i = 0; i < n_protos; i++) E("static int f%d(Val *base, int nargs, Clo *cl);\n", i);
    E("\n");
    for (int i = 0; i < n_protos; i++) if (up_count(protos[i]) == 0) E("static const Clo C%d = { f%d, { 0 } };\n", i, i);
    E("\n#define P8_NATIVE(name, fn) extern int fn(Val *base, int nargs, Clo *cl);\n");
    E("#include \"p8_natives.def\"\n#undef P8_NATIVE\n\n");
    for (int i = 0; i < n_strs; i++) {
        E("static const char T%d[] = ", i); c_string(out, strs[i].s, strs[i].len); E(";\n");
        E("static const Str S%d = { T%d, 0x%xu, %zu };\n", i, i, p8c_hash(strs[i].s, strs[i].len), strs[i].len);
    }
    E("\n");
    for (int i = 0; i < n_konsts; i++) {
        if (konsts[i].kind == 3) E("static const Val K%d = {{ .n = (fix32_t)%dL }, P8_NUM};\n", i, konsts[i].num);
        else E("static const Val K%d = {{ .s = &S%d }, P8_STR};\n", i, konsts[i].str);
    }
    E("\n");
    for (int i = 0; i < n_shapes; i++) {
        int key_at[64], width = 0;
        for (int k = 0; k < 64; k++) key_at[k] = -1;
        for (int k = 0; k < shapes[i].n; k++) {
            const int name = shapes[i].keys[k], slot = name_slot(name);
            if (slot < 0) continue;
            key_at[slot] = name;
            if (slot >= width) width = slot + 1;
        }
        E("static const Str *const H%d[] = {", i);
        for (int k = 0; k < width; k++)
            if (key_at[k] < 0) E(" 0,");
            else E(" &S%d,", key_at[k]);
        E("%s };\n", width ? "" : " 0");
        shapes[i].n = width;
    }
    E("const P8Shape p8_shapes[] = {");
    for (int i = 0; i < n_shapes; i++) E(" { H%d, %d },", i, shapes[i].n);
    E("%s };\n", n_shapes ? "" : " { 0, 0 }");
    E("const P8Method p8_methods[] = {");
    for (int i = 0; i < n_methods; i++) E("\n    { f%d, &S%d },", methods[i].proto, methods[i].name);
    E("%s };\nconst P8MethodSet p8_method_sets[] = {", n_methods ? "" : " { 0, 0 }");
    for (int i = 0; i < n_method_sets; i++) E(" { %d, %d },", method_sets[i].first, method_sets[i].count);
    E("%s };\n\n", n_method_sets ? "" : " { 0, 0 }");
    /* a global the cartridge never assigns and that is one of ours is a constant in the code */
    for (int i = 0; i < n_globals; i++) {
        const Global *g = &globals[i];
        if (!has_global_slot(g)) continue;
        if (g->native >= 0) E("static Val G%d = {{ .f = %s }, P8_CFN}; /* %s */\n", i, native_fns[g->native], g->name);
        else if (g->constant >= 0) E("static Val G%d = {{ .n = (fix32_t)0x%xu }, P8_NUM}; /* glyph */\n", i, const_globals[g->constant].raw);
        else E("static Val G%d; /* %s */\n", i, g->name);
    }
    if (env_table) E("static Val env_value, main_value;\n");
    E("#ifdef P8_CAPTURE_IDENTITIES\nP8Binding p8_bindings[] = {\n");
    if (env_table) E("    { \"@env\", &env_value }, { \"@main\", &main_value },\n");
    for (int i = 0; i < n_globals; ++i) {
        if (!has_global_slot(&globals[i])) continue;
        E("    { ");
        c_string(out, globals[i].name, globals[i].len);
        E(", &G%d },\n", i);
    }
    E("    { 0, 0 }\n};\nconst P8Identity p8_identities[] = {\n");
    int ordinal = 0;
    emit_identity(main_proto, &ordinal);
    E("    { 0, 0, 0 }\n};\n#endif\n");
    E("\nvoid p8_gen_reset_globals(void) {\n");
    for (int i = 0; i < n_globals; i++) {
        const Global *g = &globals[i];
        if (!has_global_slot(g)) continue;
        if (g->native >= 0) E("    G%d = (Val)V_CFN(%s);\n", i, native_fns[g->native]);
        else if (g->constant >= 0) E("    G%d = (Val)V_NUM((fix32_t)0x%xu);\n", i, const_globals[g->constant].raw);
        else E("    G%d = p8_k_nil;\n", i);
    }
    E("}\n");
    E("\nvoid p8_gen_mark_roots(void (*mark)(const Val *v)) {\n");
    if (env_table) E("    mark(&env_value);\n    mark(&main_value);\n");
    for (int i = 0; i < n_globals; i++) {
        const Global *g = &globals[i];
        if (!has_global_slot(g)) continue;
        E("    mark(&G%d);\n", i);
    }
    E("}\n\n");
    /* every global the cartridge can change, natives it reassigns included: save states */
    E("void p8_gen_state_globals(void (*visit)(Val *v)) {\n");
    if (env_table) E("    visit(&env_value);\n    visit(&main_value);\n");
    for (int i = 0; i < n_globals; i++) {
        const Global *g = &globals[i];
        if (!has_global_slot(g)) continue;
        E("    visit(&G%d);\n", i);
    }
    E("}\n\n");
    if (resumable) {
        /* Rebuild C calls from the still-live Val stack, never save C pointers to locals. */
        E("P8Resume resume[P8_STACK_VALS + 1];\n");
        E("void p8_gen_reset_resume(void) { memset(resume, 0, sizeof resume); %s}\n", env_table ? "env_value = main_value = p8_k_nil; " : "");
        E("void p8_gen_save_resume(p8_state_fn io, void *ctx) { io(resume, sizeof resume, ctx); io(p8_stack, sizeof p8_stack, ctx); io(&p8_top, sizeof p8_top, ctx); }\n");
    } else {
        E("P8Resume resume[1];\n");
        E("void p8_gen_reset_resume(void) { %s}\nvoid p8_gen_save_resume(p8_state_fn io, void *ctx) { (void)io; (void)ctx; }\n", env_table ? "env_value = main_value = p8_k_nil; " : "");
    }
    emit_sites();
    int site_count = 0;
    for (int i = 0; i < n_protos; i++) site_count += protos[i]->sizecode;
    const char **paths = calloc((size_t)site_count, sizeof *paths);
    if (!paths) { fclose(out); return 1; }
    specialized_ops = 0;
    int first_site = 0;
    for (int i = 0; i < n_protos; i++) {
        emit_proto(protos[i], i, first_site, paths);
        first_site += protos[i]->sizecode;
    }
    E("#ifdef P8_PROFILE_SITES\nstatic const char *const p8_paths[] = {\n");
    for (int i = 0; i < site_count; i++) {
        if (paths[i]) E("    \"%s\",\n", paths[i]);
        else E("    0,\n");
    }
    E("};\n#endif\n");
    free(paths);
    const char *cbs[] = { "_init", "_update", "_update60", "_draw" };
    if (env_table) {
        const int n_natives = (int)(sizeof native_names / sizeof *native_names);
        const int n_glyphs = (int)(sizeof const_globals / sizeof *const_globals);
        for (int i = 0; i < n_natives + n_glyphs + 4; i++) {
            const char *name = i < n_natives ? native_names[i] : i < n_natives + n_glyphs ? const_globals[i - n_natives].name : cbs[i - n_natives - n_glyphs];
            E("static const char NT%d[] = ", i); c_string(out, name, strlen(name)); E(";\n");
            E("static const Str N%d = { NT%d, 0x%xu, %zu };\n", i, i, p8c_hash(name, strlen(name)), strlen(name));
        }
        E("static Val callbacks[4];\n");
        for (int k = 0; k < 4; k++) E("Val *const p8_cb%s = &callbacks[%d];\n", cbs[k], k);
        E("\nvoid p8_gen_callbacks(void) {\n    if (env_value.t != P8_TAB) return;\n");
        for (int k = 0; k < 4; k++) E("    callbacks[%d] = p8_get_str(env_value, &N%d);\n", k, n_natives + n_glyphs + k);
        E("}\n\n/* runs the cartridge's main chunk: defines the globals and the callbacks */\n");
        E("void p8_gen_run_main(void) {\n    P8_COUNT_SITE(direct_lua);\n    if (main_value.t == P8_NIL) {\n");
        E("        p8_stack[0] = V_TAB(p8_tab_new(0, %d));\n        p8_top = p8_stack + 1;\n", n_natives + n_glyphs + 16);
        for (int i = 0; i < n_natives; i++) E("        p8_set(p8_stack[0], V_STR(&N%d), V_CFN(%s));\n", i, native_fns[i]);
        for (int i = 0; i < n_glyphs; i++) E("        p8_set(p8_stack[0], V_STR(&N%d), V_NUM((fix32_t)0x%xu));\n", n_natives + i, const_globals[i].raw);
        E("        env_value = p8_stack[0];\n        Clo *c = p8_clo_new(f0, 1);\n        p8_stack[1] = V_FUN(c);\n        p8_top = p8_stack + 2;\n");
        E("        c->up[0] = p8_upval_find(&p8_stack[0]);\n        p8_upval_close(&p8_stack[0]);\n        main_value = p8_stack[1];\n    }\n");
        E("    p8_top = p8_stack;\n    f0(p8_stack, 0, (Clo *)main_value.u.c);\n}\n");
    } else {
        E("void p8_gen_callbacks(void) {}\n");
    E("static Val nil_cb;\n");
    for (int k = 0; k < 4; k++) {
        int found = -1;
        for (int i = 0; i < n_globals; i++) if (!strcmp(globals[i].name, cbs[k])) found = i;
        if (found >= 0) E("Val *const p8_cb%s = &G%d;\n", cbs[k], found);
        else E("Val *const p8_cb%s = &nil_cb;\n", cbs[k]);
    }
    E("\n/* runs the cartridge's main chunk: defines the globals and the callbacks */\nvoid p8_gen_run_main(void) { P8_COUNT_SITE(direct_lua); f0(p8_stack, 0, 0); }\n");
    }
    fclose(out);

    snprintf(file, sizeof file, "%s/p8_cart.c", outdir);
    out = fopen(file, "w");
    if (!out) { perror(file); return 1; }
    E("/* Generated by p8c: the cartridge's sprites, map, flags, music and sound effects. */\n#include \"p8gfx.h\"\n\n");
    E(cart_writable ? "uint8_t p8_cart[P8_CART_BYTES] = {" : "const uint8_t p8_cart[P8_CART_BYTES] P8_ROM = {");
    for (int i = 0; i < CART_BYTES; i++) E("%s%u,", i % 32 ? "" : "\n", cart[i]);
    E("\n};\n");
    if (uses_reload) {
        E("const uint8_t p8_cart_rom[P8_CART_BYTES] P8_ROM = {");
        for (int i = 0; i < CART_BYTES; i++) E("%s%u,", i % 32 ? "" : "\n", cart[i]);
        E("\n};\n");
    }
    /* the window title: the cartridge's first comment line, else the file name */
    const char *title = cart_lua + strspn(cart_lua, " \t\r\n");
    size_t length = 0;
    if (!strncmp(title, "--", 2) && title[2] != '[') {
        title += 2 + strspn(title + 2, " \t-~");
        length = strcspn(title, "\r\n");
    }
    if (!length) {
        const char *slash = strrchr(path, '/');
        title = slash ? slash + 1 : path;
        length = strcspn(title, ".");
    }
    while (length && strchr(" \t-~", title[length - 1])) length--;
    E("const char m0_pc_title[] = \"");
    for (size_t i = 0; i < length && i < 63; i++)
        if (title[i] >= ' ' && title[i] < 127 && title[i] != '"' && title[i] != '\\' && title[i] != '?') E("%c", title[i]);
    E("\";\n");
    fclose(out);
    snprintf(file, sizeof file, "%s/p8_gen_config.h", outdir);
    out = fopen(file, "w");
    if (!out) { perror(file); return 1; }
    E("/* Generated by p8c. */\n#pragma once\n");
    if (cart_writable) E("#define P8_CART_WRITABLE 1 /* mset, sset or fset: the cartridge data is in RAM */\n");
    if (uses_mem) E("#define P8_USES_MEM 1 /* peek, poke, memcpy: the PICO-8 memory map */\n");
    if (uses_reload) E("#define P8_CART_RELOAD 1 /* reload: the data as built is kept */\n");
    if (!uses_pow) E("#define P8_NO_POW 1 /* no ^ operator: the floating-point pow stays out */\n");
    fclose(out);
    fprintf(stderr, "p8c: %d functions, %d globals, %d strings, %d operations on known numbers\n", n_protos, n_globals, n_strs, specialized_ops);
    return 0;
}
