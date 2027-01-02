#include <setjmp.h>
#include "p8main.h"
#include "p8_audio.h"
#include <string.h>

/* the driver tells the rate it plays at before the cartridge starts */
unsigned p8_audio_rate_hint = 22050;

void p8_gen_reset_resume(void);
void p8_gen_save_resume(p8_state_fn io, void *ctx);

enum { MAIN, INIT, UPDATE, DRAW };
static uint8_t phase, suspended, pending;
/* A thread owns a private GC-traced array. Its snapshot contains triples
 * (register, return pc, variable top) relative to the worker's function. */
enum { ENTRY, ARGC, SNAPSHOT, THREAD_FIELDS };
/* Active calls live on the C stack. Only suspended threads need snapshots. */
typedef struct ActiveThread {
    Tab *thread;
    struct ActiveThread *parent;
    int returning_from_yield;
    int failed;
    Val failure;
} ActiveThread;
static ActiveThread *running;

static ActiveThread *active_thread(Tab *co) {
    for (ActiveThread *a = running; a; a = a->parent)
        if (a->thread == co) return a;
    return NULL;
}

static Tab *thread_arg(Val *base, int nargs) {
    if (!nargs || base->t != P8_THREAD) p8_error("expected coroutine", "");
    return base->u.t;
}

int n_cocreate(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (!nargs || base->t != P8_FUN) p8_error("expected Lua function", "");
    Tab *co = p8_tab_new(THREAD_FIELDS, 0);
    co->asize = THREAD_FIELDS;
    co->arr[ENTRY] = *base;
    *base = V_THREAD(co);
    return 1;
}

int n_costatus(Val *base, int nargs, Clo *cl) {
    (void)cl;
    Tab *co = thread_arg(base, nargs);
    ActiveThread *active = active_thread(co);
    const char *s = active ? (active == running ? "running" : "normal")
                           : (co->arr[ENTRY].t == P8_NIL ? "dead" : "suspended");
    *base = V_STR(p8_str_new(s, strlen(s)));
    return 1;
}

int n_yield(Val *base, int nargs, Clo *cl) {
    (void)base; (void)nargs; (void)cl;
    if (!running) p8_error("yield outside coroutine", "");
    /* yield() returns nothing: arguments and resume values are discarded */
    if (!running->returning_from_yield) return -1;
    running->returning_from_yield = 0;
    return 0;
}

int p8_fail_access(const char *message) {
    if (!running) p8_error(message, "");
    running->failure = V_STR(p8_str_new(message, strlen(message)));
    running->failed = 1;
    return -1;
}

int n_error(Val *base, int nargs, Clo *cl) {
    (void)cl;
    if (!running || nargs < 2 || base[1].t != P8_NUM || base[1].u.n != 0)
        p8_error("error requires a coroutine and level zero", "");
    running->failed = 1;
    running->failure = base[0];
    /* Unwind through the generated suspension path without allocating. */
    return -1;
}

int n_coresume(Val *base, int nargs, Clo *cl) {
    (void)cl;
    Tab *co = thread_arg(base, nargs);
    int dead = co->arr[ENTRY].t == P8_NIL;
    if (dead || active_thread(co)) {
        const char *message = dead ? "cannot resume dead coroutine"
                                   : "cannot resume non-suspended coroutine";
        base[1] = V_STR(p8_str_new(message, strlen(message)));
        base[0] = V_BOOL(0);
        return 2;
    }
    Val *worker = p8_top;
    P8Resume *points = resume + (worker - p8_stack);
    int room = (int)(p8_stack + P8_STACK_VALS - worker);
    /* During flip replay the entire chain is already on the saved Val stack. */
    int from_yield = !suspended && co->arr[SNAPSHOT].t == P8_TAB;
    ActiveThread current = {co, running, from_yield, 0, V_NIL};
    if (current.returning_from_yield) {
        Tab *saved = co->arr[SNAPSHOT].u.t;
        int count = saved->asize / 3;
        if (count > room) p8_error("coroutine stack overflow", "");
        for (int i = 0; i < count; ++i) {
            Val reg = saved->arr[3*i];
            if (reg.t == P8_SAVED_UPVAL) {
                /* Ascending slots restore the highest-first open list. */
                UpV *u = reg.u.uv;
                worker[i] = u->closed;
                u->v = &worker[i];
                u->closed = V_NIL;
                UPV_NEXT(u) = p8_open_upvals;
                p8_open_upvals = u;
            } else {
                worker[i] = reg;
            }
            points[i].pc = saved->arr[3*i+1].u.n;
            points[i].top = saved->arr[3*i+2].u.n;
        }
        co->arr[SNAPSHOT] = V_NIL;
    } else if (!suspended) {
        if (nargs > room) p8_error("coroutine stack overflow", "");
        worker[0] = co->arr[ENTRY];
        for (int i = 1; i < nargs; ++i) worker[i] = base[i];
        co->arr[ARGC] = V_NUM(nargs - 1);
    }
    running = &current;
    int n = p8_call(worker, co->arr[ARGC].u.n);
    running = current.parent;
    /* Propagate presentation through every coresume without yielding to Lua. */
    if (suspended) return -1;
    if (current.failed) {
        p8_upval_close(worker);
        memset(points, 0, (p8_top - worker) * sizeof *points);
        memset(co->arr, 0, THREAD_FIELDS * sizeof(Val));
        p8_top = worker;
        base[0] = V_BOOL(0);
        base[1] = current.failure;
        return 2;
    }
    if (n < 0) {
        int count = (int)(p8_top - worker);
        if (count >= room || count > UINT16_MAX / 3) p8_error("coroutine stack overflow", "");
        Tab *saved = p8_tab_new(3 * count, 0);
        saved->asize = 3 * count;
        for (int i = 0; i < count; ++i) {
            saved->arr[3*i] = worker[i];
            saved->arr[3*i+1] = V_NUM(points[i].pc);
            saved->arr[3*i+2] = V_NUM(points[i].top);
        }
        /* Keep the cell itself so writes through escaped closures survive.
         * Closing only the worker leaves the caller's captures on the stack. */
        for (UpV *u = p8_open_upvals; u && u->v >= worker; u = UPV_NEXT(u))
            saved->arr[3 * (u->v - worker)] = (Val){{.uv = u}, P8_SAVED_UPVAL};
        p8_upval_close(worker);
        memset(points, 0, count * sizeof *points);
        co->arr[SNAPSHOT] = V_TAB(saved);
        p8_top = worker;
        n = 0;
    } else {
        memset(co->arr, 0, THREAD_FIELDS * sizeof(Val));
        memmove(base + 1, worker, n * sizeof(Val));
    }
    *base = V_BOOL(1);
    return n + 1;
}


int n_flip(Val *base, int nargs, Clo *cl) {
    (void)base; (void)nargs; (void)cl;
    /* The reconstructed call chain reaches the suspended native call once. */
    suspended = !suspended;
    return suspended ? -1 : 0;
}

static void call_cb(Val *cb) {
    if (!suspended) p8_gen_callbacks();
    if (!suspended && cb->t == P8_NIL) return;
    p8_top = p8_stack;
    if (!suspended) p8_stack[0] = *cb;
    p8_call(p8_stack, 0);
}

static void run_until_present(int startup) {
    if (phase == MAIN) {
        p8_top = p8_stack;
        p8_gen_run_main();
        if (suspended) return;
        p8_gen_callbacks();
        if (p8_cb_update60->t != P8_NIL) p8_fps = 60;
        phase = INIT;
    }
    if (phase == INIT) {
        call_cb(p8_cb_init);
        if (suspended) return;
        phase = UPDATE;
        if (startup) return;
    }
    if (phase == UPDATE) {
        call_cb(p8_fps == 60 ? p8_cb_update60 : p8_cb_update);
        if (suspended) return;
        phase = DRAW;
    }
    call_cb(p8_cb_draw);
    if (!suspended) phase = UPDATE;
}

/* run() leaves whatever is executing and starts the cartridge again */
static jmp_buf restart_point;

int n_run(Val *base, int nargs, Clo *cl) {
    (void)base; (void)nargs; (void)cl;
    longjmp(restart_point, 1);
}

int n_reset(Val *base, int nargs, Clo *cl) {
    (void)base; (void)nargs; (void)cl;
    p8_gfx_reset();
    return 0;
}

static void boot(void) {
    running = NULL;
    p8_gen_reset_globals(); /* none may still point into the old heap */
    p8_heap_init();
#if defined(P8_CART_RELOAD) && defined(P8_CART_WRITABLE)
    for (unsigned i = 0; i < P8_CART_BYTES; i++) p8_cart[i] = p8_rom_u8(&p8_cart_rom[i]);
#endif
    P8_SCREEN_WRITE();
    memset(p8_screen, 0, sizeof p8_screen);
    p8_gfx_reset();
    p8_input_reset();
    p8_input_update(0);
    p8_seed_rng(0);
    p8_lib_restart();
    p8_audio_init(p8_audio_rate_hint);
    p8_fps = 30;
    p8_top = p8_stack;
    p8_gen_reset_resume();
    phase = MAIN;
    suspended = pending = 0;
}

/* a run() during the frame boots again and draws up to the first frame */
static void run_or_restart(int startup) {
    volatile int restarted = 0;
    if (setjmp(restart_point)) {
        const uint32_t frames = p8_frames; /* the host's frame count goes on */
        boot();
        p8_frames = frames;
        restarted = 1;
    }
    run_until_present(startup || restarted);
    pending = (startup || restarted) && suspended;
}

void p8_start(void) {
    boot();
    run_or_restart(1);
}

void p8_frame(uint16_t buttons) {
    /* Startup may already have drawn the first explicit frame. */
    if (pending) pending = 0;
    else run_or_restart(0);
    p8_input_update(buttons);
    p8_frames++;
    if (!suspended) p8_gc_between_frames();
}

static p8_state_fn state_fn;
static void *state_ctx;
static void state_global(Val *v) { state_fn(v, sizeof *v, state_ctx); }

void p8_state_io(p8_state_fn io, void *ctx, int load) {
    p8_rt_state_io(io, ctx);
    p8_gfx_state_io(io, ctx);
    p8_lib_state_io(io, ctx);
    p8_audio_state_io(io, ctx);
    state_fn = io;
    state_ctx = ctx;
    p8_gen_state_globals(state_global);
    io(&phase, sizeof phase, ctx);
    io(&pending, sizeof pending, ctx);
    io(&suspended, sizeof suspended, ctx);
    p8_gen_save_resume(io, ctx);
    if (load) {
        if (!suspended) p8_top = p8_stack;
        p8_gfx_pal_changed();
    }
}

static void count_bytes(void *data, uint32_t bytes, void *ctx) {
    (void)data;
    *(uint32_t *)ctx += bytes;
}
uint32_t p8_state_bytes(void) {
    uint32_t n = 0;
    p8_state_io(count_bytes, &n, 0);
    return n;
}
uint32_t p8_state_frame(void) { return p8_frames; }
