/* The VDP1 drawing on a second thread, inside saturn_vdp.c.
 *
 * The machine needs the time of a command at once, its pixels only when somebody looks at the frame buffer.  The walk
 * therefore runs timing only (V1.fb = NULL) and sends the same commands down a stream; the thread draws them with the
 * same code, from its own copy of the VDP1 memory.  The stores the game makes between two commands travel in the same
 * stream, by pages, so every command reads the memory it would have read on the machine: same pixels, no wait.
 * The automatic erase takes the stream too.  Whoever reads or writes a frame buffer first calls saturn_vdp1_wait().
 *
 * With a device (SaturnVdp1Device) the thread hands it the shapes instead of drawing them.  Each frame buffer then
 * lives on one side at a time: `drawn` says that the device's pixels are newer, `stored` that the CPU's are.
 *
 * One machine of the process owns the thread: saturn_vdp1_thread(s, 1), off by default. */
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>

#ifdef _WIN32
#include <malloc.h>
#define v1w_alloc(size) _aligned_malloc(size, 64)
#define v1w_free(at) _aligned_free(at)
#else
#define v1w_alloc(size) aligned_alloc(64, size)
#define v1w_free(at) free(at)
#endif

enum { V1W_RING = 1 << 22, V1W_PAGE = 1024, V1W_PAGES = (VRAM_MASK + 1) / V1W_PAGE, V1W_BATCH = 1 << 14 };
enum { V1W_WRAP, V1W_STOP, V1W_MEMORY, V1W_STATE, V1W_COMMAND, V1W_ERASE, V1W_FLUSH };

typedef struct { uint32_t kind, size, a, b; } V1Item;   /* 16 bytes, so an item always fits before the end of the ring */
typedef struct { V1Item head; uint8_t *fb; unsigned buffer; unsigned rot8, ewlr, ewrr, fill; } V1Erase;

static struct {
    int on;
    const Saturn *owner;
    int stated;                           /* the thread holds the clip and the origin of the walk */
    int stale;                            /* some page of `dirty` is set */
    uint64_t dirty[V1W_PAGES / 64];
    uint64_t mark[2];                     /* stream position after the last item that draws into each frame buffer */
    uint64_t kicked;
    const SaturnVdp1Device *device;
    uint8_t drawn[2], stored[2], open;    /* open: a bit per frame buffer drawn into since the last flush */
    uint8_t *ring;
    uint8_t *vram;                        /* the thread's copy */
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t wake;
    _Alignas(64) _Atomic uint64_t head;   /* bytes sent */
    _Alignas(64) _Atomic uint64_t tail;   /* bytes done */
    _Alignas(64) _Atomic int asleep;
} v1w = { .lock = PTHREAD_MUTEX_INITIALIZER, .wake = PTHREAD_COND_INITIALIZER };

/* Whether a texture holds an end code, remembered until one of its pages changes (drawing thread only).  Without one,
 * the device need not walk the hidden part of a row to look for it. */
static struct {
    uint32_t stamp, page[V1W_PAGES];
    struct { uint32_t src, size, stamp; uint8_t format, ends; } seen[1024];
} v1w_ends;

static int v1_has_end_code(const uint8_t *vram, uint32_t src, unsigned tw, unsigned th, unsigned format)
{
    const uint32_t bytes = format <= 1 ? (tw >> 1) * th : format <= 4 ? tw * th : tw * th * 2;
    if (!bytes || src + bytes > VRAM_MASK + 1) return 1;
    const uint32_t size = tw << 16 | th;
    uint32_t newest = 0;
    for (uint32_t page = src / V1W_PAGE; page <= (src + bytes - 1) / V1W_PAGE; page++)
        if (v1w_ends.page[page] > newest) newest = v1w_ends.page[page];
    const unsigned slot = (src >> 3 ^ size * 2654435761u >> 20 ^ format) & 1023;
    if (v1w_ends.seen[slot].stamp && v1w_ends.seen[slot].stamp >= newest && v1w_ends.seen[slot].src == src &&
        v1w_ends.seen[slot].size == size && v1w_ends.seen[slot].format == format) return v1w_ends.seen[slot].ends;
    const uint8_t *at = vram + src;
    unsigned ends = 0;
    if (format <= 1) for (uint32_t i = 0; i < bytes; i++) ends |= (at[i] & 15) == 15 || at[i] >= 0xf0;
    else if (format <= 4) for (uint32_t i = 0; i < bytes; i++) ends |= at[i] == 255;
    else for (uint32_t i = 0; i < bytes; i += 2) ends |= (at[i] & 0xc0) == 0x40;
    v1w_ends.seen[slot].src = src; v1w_ends.seen[slot].size = size; v1w_ends.seen[slot].stamp = v1w_ends.stamp;
    v1w_ends.seen[slot].format = (uint8_t)format; v1w_ends.seen[slot].ends = (uint8_t)ends;
    return (int)ends;
}

static inline void v1w_pause(void)
{
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#endif
}

static void v1w_kick(void)
{
    if (!v1w.on) return;
    v1w.kicked = atomic_load_explicit(&v1w.head, memory_order_relaxed);
    atomic_thread_fence(memory_order_seq_cst);
    if (!atomic_load_explicit(&v1w.asleep, memory_order_relaxed)) return;
    pthread_mutex_lock(&v1w.lock);
    pthread_cond_signal(&v1w.wake);
    pthread_mutex_unlock(&v1w.lock);
}

static void v1w_reach(uint64_t position)   /* until the thread is done with everything before `position` */
{
    if (atomic_load_explicit(&v1w.tail, memory_order_acquire) >= position) return;
    v1w_kick();
    for (unsigned n = 0; atomic_load_explicit(&v1w.tail, memory_order_acquire) < position; n++)
        if (n < 4000) v1w_pause(); else sched_yield();
}

/* The device starts on what it was handed. */
static void v1w_flush(void);

/* Room for an item of `size` bytes (a multiple of 16); v1w_sent() hands it over. */
static V1Item *v1w_item(uint32_t kind, uint32_t size)
{
    uint64_t head = atomic_load_explicit(&v1w.head, memory_order_relaxed);
    const uint32_t left = V1W_RING - (uint32_t)(head & (V1W_RING - 1));
    const uint32_t skip = left < size ? left : 0;
    if (head + skip + size > V1W_RING) v1w_reach(head + skip + size - V1W_RING);
    if (skip) {
        *(V1Item *)(v1w.ring + (head & (V1W_RING - 1))) = (V1Item){ V1W_WRAP, skip, 0, 0 };
        head += skip;
        atomic_store_explicit(&v1w.head, head, memory_order_release);
    }
    V1Item *item = (V1Item *)(v1w.ring + (head & (V1W_RING - 1)));
    *item = (V1Item){ kind, size, 0, 0 };
    return item;
}

static uint64_t v1w_sent(const V1Item *item)
{
    const uint64_t head = atomic_load_explicit(&v1w.head, memory_order_relaxed) + item->size;
    atomic_store_explicit(&v1w.head, head, memory_order_release);
    if (head - v1w.kicked >= V1W_BATCH) v1w_kick();
    return head;
}

static void v1w_flush(void)
{
    if (!v1w.open) return;
    const uint64_t at = v1w_sent(v1w_item(V1W_FLUSH, sizeof(V1Item)));
    for (unsigned b = 0; b < 2; b++) if (v1w.open & 1u << b) v1w.mark[b] = at;
    v1w.open = 0;
}

/* Before the device draws into a frame buffer: the CPU's pixels first, when they are the newer ones. */
static void v1w_target(const Saturn *s, unsigned buffer)
{
    if (!v1w.device) return;
    if (v1w.stored[buffer]) {
        v1w_flush();
        v1w_reach(atomic_load_explicit(&v1w.head, memory_order_relaxed));
        v1w.device->write(v1w.device->user, buffer, s->state.framebuffer[buffer]);
        v1w.stored[buffer] = 0;
    }
    v1w.drawn[buffer] = 1;
    v1w.open |= (uint8_t)(1u << buffer);
}

static void v1w_command(const Saturn *s, const V1 *v, uint32_t addr)
{
    if (r16(s->state.vdp1, addr) & 0xc000) return;        /* END or a skipped command */
    if (v1w.stale) {
        v1w.stale = 0;
        for (unsigned w = 0; w < V1W_PAGES / 64; w++)
            while (v1w.dirty[w]) {
                const unsigned page = w * 64 + (unsigned)__builtin_ctzll(v1w.dirty[w]);
                v1w.dirty[w] &= v1w.dirty[w] - 1;
                V1Item *item = v1w_item(V1W_MEMORY, sizeof *item + V1W_PAGE);
                item->a = page * V1W_PAGE;
                memcpy(item + 1, s->state.vdp1 + page * V1W_PAGE, V1W_PAGE);
                v1w_sent(item);
            }
    }
    const unsigned buffer = s->state.vdp1_draw_fb;
    v1w_target(s, buffer);
    if (v1w.stated != (int)buffer + 1) {
        v1w.stated = (int)buffer + 1;
        V1Item *item = v1w_item(V1W_STATE, (sizeof *item + sizeof *v + 15) & ~15u);
        V1 *to = (V1 *)(item + 1);
        *to = *v;
        to->fb = (uint8_t *)s->state.framebuffer[buffer];
        to->vram = v1w.vram;
        to->device = v1w.device; to->buffer = buffer;
        v1w_sent(item);
    }
    V1Item *item = v1w_item(V1W_COMMAND, sizeof *item);
    item->a = addr; item->b = v->eos | v->lace;
    v1w.mark[buffer] = v1w_sent(item);
}

// Automatic erase/write (ST-013 4.4): coordinates in 8- or 16-dot units according to TVMR TVM, rows in Y,
// invalid windows fill 1 dot (8 in rotation or HDTV); 8bpp writes two pixels from EWDR (high byte even X,
// low byte odd X).  The buffers are 512x256 (16bpp), 1024x256 (hi-res 8bpp) or 512x512 (rotation 8bpp).
static void v1_erase(uint8_t *fb, unsigned tvm, unsigned ewlr, unsigned ewrr, unsigned fill)
{
    const int bits8 = tvm == 1u || tvm == 3u;
    const int rot = tvm == 2u || tvm == 3u;
    const int hdtv = tvm == 4u;
    const unsigned fw = tvm == 1u ? 1024u : 512u;
    const unsigned fh = tvm == 3u ? 512u : 256u;
    const unsigned stride = tvm == 3u ? 512u : 1024u;
    const int unit = bits8 ? 16 : 8;
    int x1 = (int)((ewlr >> 9) & 0x3fu) * unit;
    int x3 = (int)((ewrr >> 9) & 0x7fu) * unit - 1;
    int y1 = (int)(ewlr & 0x1ffu), y3 = (int)(ewrr & 0x1ffu);
    if (x1 >= x3 || y1 > y3) {
        x3 = x1 + ((rot || hdtv) ? 7 : 0);
        y3 = y1;
    }
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x3 >= (int)fw) x3 = (int)fw - 1;
    if (y3 >= (int)fh) y3 = (int)fh - 1;
    for (int y = y1; y <= y3; y++) {
        uint8_t *row = fb + (unsigned)y * stride;
        if (bits8) {
            for (int x = x1; x <= x3; x++) row[x] = (uint8_t)((x & 1) ? fill : fill >> 8);
        } else {
            for (int x = x1; x <= x3; x++) { row[x * 2] = (uint8_t)(fill >> 8); row[x * 2 + 1] = (uint8_t)fill; }
        }
    }
}

void saturn_vdp1_erase(Saturn *s, unsigned buffer)
{
    const SaturnState *st = &s->state;
    const unsigned fill = (unsigned)st->vdp1_regs[6] << 8 | st->vdp1_regs[7];   /* EWDR */
    uint8_t *fb = s->state.framebuffer[buffer];
    // A buffer of double interlace drawing stays on the CPU's side (saturn_vdp1_walk()): no round trip for its erase.
    const unsigned tvm = st->vdp1_erase_tvm ? st->vdp1_erase_tvm : (st->vdp1_erase_rot8 ? 3u : 0u);
    if (!v1w.on || s != v1w.owner || (v1w.device && s->vdp1_field[buffer] & 8u && v1w.stored[buffer])) { v1_erase(fb, tvm, st->vdp1_erase_ewlr, st->vdp1_erase_ewrr, fill); return; }
    v1w_target(s, buffer);
    V1Erase *item = (V1Erase *)v1w_item(V1W_ERASE, (sizeof *item + 15) & ~15u);
    item->fb = fb; item->buffer = buffer; item->rot8 = tvm; item->ewlr = st->vdp1_erase_ewlr; item->ewrr = st->vdp1_erase_ewrr; item->fill = fill;
    v1w.mark[buffer] = v1w_sent(&item->head);
    v1w_kick();
}

static void *v1w_run(void *unused)
{
    (void)unused;
    V1 v;
    memset(&v, 0, sizeof v);
    uint64_t tail = 0;
    for (;;) {
        uint64_t head = atomic_load_explicit(&v1w.head, memory_order_acquire);
        for (unsigned n = 0; head == tail && n < 200; n++) { v1w_pause(); head = atomic_load_explicit(&v1w.head, memory_order_acquire); }
        if (head == tail) {
            pthread_mutex_lock(&v1w.lock);
            atomic_store_explicit(&v1w.asleep, 1, memory_order_relaxed);
            atomic_thread_fence(memory_order_seq_cst);
            while (atomic_load_explicit(&v1w.head, memory_order_acquire) == tail) pthread_cond_wait(&v1w.wake, &v1w.lock);
            atomic_store_explicit(&v1w.asleep, 0, memory_order_relaxed);
            pthread_mutex_unlock(&v1w.lock);
            continue;
        }
        while (tail != head) {
            const V1Item *item = (const V1Item *)(v1w.ring + (tail & (V1W_RING - 1)));
            const uint32_t size = item->size, kind = item->kind;
            switch (kind) {
            case V1W_MEMORY:
                memcpy(v1w.vram + item->a, item + 1, V1W_PAGE);
                v1w_ends.page[item->a / V1W_PAGE] = ++v1w_ends.stamp;
                if (v1w.device) v1w.device->memory(v1w.device->user, item->a, v1w.vram + item->a, V1W_PAGE);
                break;
            case V1W_FLUSH: v1w.device->flush(v1w.device->user); break;
            case V1W_STATE: v = *(const V1 *)(item + 1); break;
            case V1W_COMMAND: v.eos = item->b & 0x10u; v.lace = item->b & 0x0cu; v1_command(&v, item->a); break;
            case V1W_ERASE: { const V1Erase *e = (const V1Erase *)item;
                if (v1w.device) {
                    const unsigned tvm = e->rot8, unit = (tvm == 1u || tvm == 3u) ? 16u : 8u;
                    const unsigned fw = tvm == 1u ? 1024u : 512u, fh = tvm == 3u ? 512u : 256u;
                    unsigned x0 = ((e->ewlr >> 9) & 0x3fu) * unit, x1 = ((e->ewrr >> 9) & 0x7fu) * unit;
                    unsigned y0 = e->ewlr & 0x1ffu, y1 = e->ewrr & 0x1ffu;
                    const unsigned single = (tvm == 2u || tvm == 3u || tvm == 4u) ? 8u : 1u;
                    if (x0 >= x1 || y0 > y1) { x1 = x0 + single; y1 = y0; }
                    if (x0 > fw) x0 = fw;
                    if (x1 > fw) x1 = fw;
                    if (y0 > fh) y0 = fh;
                    if (y1 > fh) y1 = fh - 1u;
                    if (y0 <= y1 && x0 < x1) v1w.device->erase(v1w.device->user, e->buffer, y0, y1, x0, x1, tvm, e->fill);
                    break;
                }
                v1_erase(e->fb, e->rot8, e->ewlr, e->ewrr, e->fill); break; }
            default: break;
            }
            tail += size;
            atomic_store_explicit(&v1w.tail, tail, memory_order_release);
            if (kind == V1W_STOP) return NULL;
        }
    }
}

static int v1w_set(Saturn *s, int on, const SaturnVdp1Device *device)
{
    if (v1w.on && (!on || v1w.owner != s || v1w.device != device)) {
        saturn_vdp1_wait(v1w.owner, 0); saturn_vdp1_wait(v1w.owner, 1);
        v1w_sent(v1w_item(V1W_STOP, sizeof(V1Item)));
        v1w_kick();
        pthread_join(v1w.thread, NULL);
        v1w_free(v1w.ring); free(v1w.vram);
        v1w.on = 0; v1w.owner = NULL; v1w.device = NULL;
    }
    if (!on || v1w.on) return v1w.on;
    if (v1_probe_n < 0) v1_probe_init();
    /* the reports count pixels per command, and a device that draws keeps its own copies of the frame buffers */
    if (v1_probe_n || vdp_dbg_level() || getenv("DEEPEEL_SAT_V1STAT") || s->processing || s->draw_vdp1 || s->access_vdp1) return 0;
    v1w.ring = v1w_alloc(V1W_RING);
    v1w.vram = malloc(VRAM_MASK + 1);
    atomic_store(&v1w.head, 0); atomic_store(&v1w.tail, 0); atomic_store(&v1w.asleep, 0);
    v1w.kicked = v1w.mark[0] = v1w.mark[1] = 0;
    v1w.stated = 0; v1w.stale = 1;
    memset(&v1w_ends, 0, sizeof v1w_ends);
    v1w.device = device; v1w.open = 0;
    v1w.drawn[0] = v1w.drawn[1] = 0; v1w.stored[0] = v1w.stored[1] = 1;
    memset(v1w.dirty, 0xff, sizeof v1w.dirty);
    if (!v1w.ring || !v1w.vram || pthread_create(&v1w.thread, NULL, v1w_run, NULL)) { v1w_free(v1w.ring); free(v1w.vram); v1w.device = NULL; return 0; }
    v1w.owner = s;
    return v1w.on = 1;
}

int saturn_vdp1_thread(Saturn *s, int on) { return v1w_set(s, on, NULL); }
int saturn_vdp1_device(Saturn *s, const SaturnVdp1Device *device) { return v1w_set(s, 1, device) && (!device || v1w.device == device); }

void saturn_vdp1_wait(const Saturn *s, unsigned buffer)
{
    if (!v1w.on || s != v1w.owner) return;
    buffer &= 1;
    if (v1w.device) {
        if (!v1w.drawn[buffer]) return;
        v1w_flush();
        v1w_reach(atomic_load_explicit(&v1w.head, memory_order_relaxed));
        v1w.device->read(v1w.device->user, buffer, (uint8_t *)s->state.framebuffer[buffer]);
        v1w.drawn[buffer] = 0;
        return;
    }
    v1w_reach(v1w.mark[buffer]);
}

void saturn_vdp1_own(const Saturn *s, unsigned buffer)
{
    saturn_vdp1_wait(s, buffer);
    v1w.stored[buffer & 1] = 1;
}

int saturn_vdp1_on_device(const Saturn *s, unsigned buffer)
{
    if (!v1w.on || s != v1w.owner || !v1w.device || v1w.stored[buffer &= 1]) return 0;
    if (v1w.open & 1u << buffer) v1w_flush();
    v1w_reach(v1w.mark[buffer]);
    return 1;
}

void saturn_vdp1_stored(const Saturn *s, uint32_t at, uint32_t count)
{
    if (!v1w.on || s != v1w.owner) return;
    v1w.stale = 1;
    for (uint32_t page = at / V1W_PAGE; page <= (at + count - 1) / V1W_PAGE; page++) v1w.dirty[page / 64] |= UINT64_C(1) << page % 64;
}
