#ifndef M0_SATURN_PORT_H
#define M0_SATURN_PORT_H
/* The port build (SATURN_PORT): the game as C.  What the generated code (recompiler/src/saturn_port.h) and its
 * runtime (saturn_port_core.h) share.  Generated code runs the operations and the memory accesses of the game;
 * time is a budget taken once per block, and the devices move between two slices of it.
 * The cycle model of sh2.c stays the default build: nothing here is compiled without SATURN_PORT. */
#include "saturn.h"
#include <string.h>

typedef void PortFn(Saturn *s, SaturnCpu *c, unsigned entry);
typedef struct { uint16_t part, index; uint32_t range, ranges, bytes; } PortRegion;   /* its function, its code ranges, their bytes */
typedef struct { uint32_t pc, bytes; } PortRange;
typedef struct { uint32_t pc, region, entry; } PortEntry;                             /* sorted by pc */
typedef struct { uint32_t pc, op; } PortPatch;   /* a form of an instruction the game writes over: not in the bytes of its region */
extern PortFn *const *const port_parts[];
extern const PortRegion port_regions[];
extern const PortRange port_ranges[];
extern const PortEntry port_entries[];
extern const uint8_t port_bytes[];
extern const uint32_t port_region_count, port_entry_count, port_patch_count;
extern const PortPatch port_patches[];

#define P_LIKELY(x) __builtin_expect(!!(x), 1)
#define P_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define P_LEFT (s->port.left)

/* Dots shown on each side of the VDP1's 320 or 352: what the edits of a game (targets/saturn/games) widen its field by. */
extern int32_t port_wide;

/* How far the game draws, in percent of its own distance (SATURN_FAR): for the edits of a game that keeps that distance in
 * its memory.  Never past 0x3e800000, 16000 units of the 16.16 the games write. */
extern uint32_t port_far_percent;
static inline uint32_t port_far(uint32_t distance)
{
    const uint64_t far = (uint64_t)distance * port_far_percent / 100;
    return far > 0x3e800000u && far > distance ? (distance > 0x3e800000u ? distance : 0x3e800000u) : (uint32_t)far;
}

/* Accesses the work RAM map does not answer, and stores over code (saturn_port_core.h).  Kept out of line, so that the
 * inlined accesses stay small.  Not `cold`: GCC then builds the device paths behind them for size. */
#define P_SLOW __attribute__((noinline))
P_SLOW uint32_t port_read_slow(Saturn *s, uint32_t addr, unsigned width);
P_SLOW void port_write_slow(Saturn *s, uint32_t addr, unsigned width, uint32_t value);
/* A device register address known at translation time: the generated code calls the device path directly. */
P_SLOW uint32_t port_read_dev(Saturn *s, uint32_t addr, unsigned width);
P_SLOW void port_write_dev(Saturn *s, uint32_t addr, unsigned width, uint32_t value);
P_SLOW void port_code_store(Saturn *s, uint32_t offset, unsigned width);
/* A guest call whose return address is `ret`: comes back with it in PC, or with the dispatcher left to go on. */
void port_call(Saturn *s, SaturnCpu *c, uint32_t ret);
/* A resolved direct call: 1 when the target region and entry are the ones in memory, activating the region if needed. */
P_SLOW int port_region_ready(Saturn *s, uint32_t pc, uint32_t region, uint32_t entry);
P_SLOW PortFn *port_resolve_fn(Saturn *s, uint32_t pc, unsigned *entry);
void port_note_fallback(Saturn *s, unsigned reason, uint32_t pc);
extern uint64_t port_direct_calls, port_dispatcher_calls, port_indirect_calls;
#ifdef SATURN_SLAVE_THREAD
#include <stdint.h>
extern uint64_t port_slave_thread_jobs;
extern uintptr_t port_slave_thread_id;
#endif

/* port.map: the host address of guest address 0 of each megabyte, 0 when it is not plain memory. */
#define PORT_READ(name, type, swap) \
static inline __attribute__((always_inline)) uint32_t name(Saturn *s, uint32_t a) \
{ \
    const uintptr_t base = s->port.map[a >> 20]; \
    if (P_UNLIKELY(!base)) return port_read_slow(s, a, sizeof(type)); \
    type v; \
    memcpy(&v, (const void *)(base + a), sizeof v); \
    return swap(v); \
}
PORT_READ(port_rb, uint8_t, )
PORT_READ(port_rw, uint16_t, __builtin_bswap16)
PORT_READ(port_rl, uint32_t, __builtin_bswap32)

/* port.code: one byte per 32 bytes of work RAM, set while a translated region covers them. */
#define PORT_WRITE(name, type, swap) \
static inline __attribute__((always_inline)) void name(Saturn *s, uint32_t a, uint32_t value) \
{ \
    const uintptr_t base = s->port.map[a >> 20]; \
    if (P_UNLIKELY(!base)) { port_write_slow(s, a, sizeof(type), value); return; } \
    const type v = swap((type)value); \
    const uint32_t at = (uint32_t)(base + a - (uintptr_t)s->state.wram); \
    memcpy((void *)(base + a), &v, sizeof v); \
    if (P_UNLIKELY(s->port.code[at >> 5])) port_code_store(s, at, sizeof(type)); \
}
PORT_WRITE(port_wb, uint8_t, )
PORT_WRITE(port_ww, uint16_t, __builtin_bswap16)
PORT_WRITE(port_wl, uint32_t, __builtin_bswap32)

#define P_RB(a) ((uint32_t)(int32_t)(int8_t)port_rb(s, a))
#define P_RW(a) ((uint32_t)(int32_t)(int16_t)port_rw(s, a))
#define P_RL(a) port_rl(s, a)
#define P_WB(a, v) port_wb(s, a, v)
#define P_WW(a, v) port_ww(s, a, v)
#define P_WL(a, v) port_wl(s, a, v)

/* Known device addresses (literal-loaded registers of SCU, SMPC, CD, sound and VDP): going straight to the device
 * path skips the work RAM map.  A register whose value no longer matches falls back to the general access. */
static inline uint32_t port_rb_known(Saturn *s, uint32_t a, uint32_t known)
{
    return P_LIKELY(a == known) ? port_read_dev(s, known, 1) : port_rb(s, a);
}
static inline uint32_t port_rw_known(Saturn *s, uint32_t a, uint32_t known)
{
    return P_LIKELY(a == known) ? port_read_dev(s, known, 2) : port_rw(s, a);
}
static inline uint32_t port_rl_known(Saturn *s, uint32_t a, uint32_t known)
{
    return P_LIKELY(a == known) ? port_read_dev(s, known, 4) : port_rl(s, a);
}
static inline void port_wb_known(Saturn *s, uint32_t a, uint32_t known, uint32_t value)
{
    if (P_LIKELY(a == known)) port_write_dev(s, known, 1, value);
    else port_wb(s, a, value);
}
static inline void port_ww_known(Saturn *s, uint32_t a, uint32_t known, uint32_t value)
{
    if (P_LIKELY(a == known)) port_write_dev(s, known, 2, value);
    else port_ww(s, a, value);
}
static inline void port_wl_known(Saturn *s, uint32_t a, uint32_t known, uint32_t value)
{
    if (P_LIKELY(a == known)) port_write_dev(s, known, 4, value);
    else port_wl(s, a, value);
}
#define P_RB_DEV(a, k) ((uint32_t)(int32_t)(int8_t)port_rb_known(s, a, k))
#define P_RW_DEV(a, k) ((uint32_t)(int32_t)(int16_t)port_rw_known(s, a, k))
#define P_RL_DEV(a, k) port_rl_known(s, a, k)
#define P_WB_DEV(a, k, v) port_wb_known(s, a, k, v)
#define P_WW_DEV(a, k, v) port_ww_known(s, a, k, v)
#define P_WL_DEV(a, k, v) port_wl_known(s, a, k, v)

/* A PC-relative operand: the region is in the work RAM, so is its literal. */
static inline uint32_t port_literal(const Saturn *s, uint32_t a, unsigned width)
{
    const uint8_t *p = s->state.wram + ((a >> 26 & 1u) << 20 | (a & 0xfffffu));   /* 06xxxxxx follows 002xxxxx */
    if (width == 2) { uint16_t v; memcpy(&v, p, 2); return (uint32_t)(int32_t)(int16_t)__builtin_bswap16(v); }
    uint32_t v;
    memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}
#define P_LITW(a) port_literal(s, a, 2)
#define P_LITL(a) port_literal(s, a, 4)
/* The same in the BIOS: the region only runs when its image is there. */
#define P_ROMW(a) ((uint32_t)(int32_t)(int16_t)(s->bios[(a) & 0x7ffffu] << 8 | s->bios[((a) & 0x7ffffu) + 1u]))
#define P_ROML(a) (P_ROMW(a) << 16 | (P_ROMW((a) + 2u) & 0xffffu))

/* T, Q and M live in locals; the rest of SR in the context. */
#define P_GET_SR ((c->sr & ~0x301u) | t | q << 8 | mm << 9)
#define P_SET_SR(v) do { const uint32_t sr_ = (v) & 0x3f3u; c->sr = sr_; t = sr_ & 1u; q = sr_ >> 8 & 1u; mm = sr_ >> 9 & 1u; } while (0)
/* A request that the new mask may let through: the dispatcher decides. */
#define P_IRQ (s->sh->irq_pending || s->state.scu_isource || (s->sh->onchip[0x10] & s->sh->onchip[0x11] & 0x0e))

#define P_DIV1(n, m) do { \
    const uint32_t top_ = (n) >> 31, d_ = (m), v_ = (n) << 1 | t; \
    uint32_t r_, carry_; \
    if (q == mm) { r_ = v_ - d_; carry_ = v_ < d_; } else { r_ = v_ + d_; carry_ = r_ < v_; } \
    (n) = r_; \
    q = top_ ^ carry_ ^ mm; \
    t = q == mm; \
} while (0)

static inline void port_mac(uint32_t *mach, uint32_t *macl, int32_t a, int32_t b, int saturate, int wide)
{
    const int64_t product = (int64_t)a * b;
    if (!wide && saturate) {
        const int64_t v = (int64_t)(int32_t)*macl + (int32_t)product;
        if (v != (int32_t)v) { *mach |= 1u; *macl = (int32_t)product < 0 ? 0x80000000u : 0x7fffffffu; }
        else *macl = (uint32_t)v;
        return;
    }
    uint64_t sum = ((uint64_t)*mach << 32 | *macl) + (uint64_t)product;
    if (wide && saturate && sum > UINT64_C(0x00007fffffffffff) && sum < UINT64_C(0xffff800000000000))
        sum = (a ^ b) < 0 ? UINT64_C(0xffff800000000000) : UINT64_C(0x00007fffffffffff);
    *mach = (uint32_t)(sum >> 32);
    *macl = (uint32_t)sum;
}
#define P_MACL(n, m) do { const uint32_t a_ = P_RL(m); m += 4u; const uint32_t b_ = P_RL(n); n += 4u; \
    port_mac(&mach, &macl, (int32_t)a_, (int32_t)b_, c->sr & 2u, 1); } while (0)
#define P_MACW(n, m) do { const uint32_t a_ = P_RW(m); m += 2u; const uint32_t b_ = P_RW(n); n += 2u; \
    port_mac(&mach, &macl, (int32_t)a_, (int32_t)b_, c->sr & 2u, 0); } while (0)

/* Time in the translated code.  By default each block takes its cycles from the budget.  SATURN_NATIVE_SYNC, the
 * "true port": nothing is counted, the machine's time advances where the game waits (the wait loops recognised at
 * translation time) and at device accesses.  A loop head that is reached `port_spin` times without either is taken for
 * a wait that was not recognised: the safety valve ends the slice there. */
#ifdef SATURN_NATIVE_SYNC
extern int32_t port_spin, port_spin_reload, port_work;
P_SLOW void port_valve(Saturn *s, uint32_t pc);
#define P_COST(n) ((void)0)
#define P_SPENT(pc) (P_LEFT < 0 || (P_UNLIKELY(--port_spin < 0) && (port_valve(s, pc), 1)))
/* loops that store: a copy or a clear, not a wait, unless it goes on for very long */
#define P_SPENT_WORK(pc) (P_LEFT < 0 || (P_UNLIKELY(--port_work < 0) && (port_valve(s, pc), 1)))
#define P_WAIT() port_sleep(s)
#define P_DELAY(r, cost) ((r) -= port_delay(s, (r), cost))
static inline void port_sleep(Saturn *s)
{
    s->port.idle = 1;
    port_spin = port_spin_reload;
    if (s->port.left >= 0) s->port.left = -1;
}
/* A countdown of `n` more laps: those the budget holds pass at once, the last one is left to run. */
static inline uint32_t port_delay(Saturn *s, uint32_t n, int32_t cost)
{
    port_spin = port_spin_reload;
    if (n <= 1 || s->port.left < 0) return 0;
    uint32_t laps = (uint32_t)(s->port.left / cost);
    if (laps >= n - 1) { laps = n - 1; s->port.left -= (int32_t)laps * cost; }
    else s->port.left = -1;
    return laps;
}
#else
#define P_COST(n) (P_LEFT -= (n))
#define P_SPENT(pc) (P_LEFT < 0)
#define P_SPENT_WORK(pc) P_SPENT(pc)
#define P_WAIT() ((void)0)
#define P_DELAY(r, cost) ((void)0)
#endif

/* A scout's forks: at a conditional one of whose sides the build does not hold, once per side, the scout forks
 * itself and the child takes the side the parent does not (saturn_port_core.h).  Elsewhere the condition as it is. */
#if defined(SATURN_PORT_SCOUT) && !defined(_WIN32)
extern int port_forking;      /* armed */
extern int port_fork_depth;   /* 0 in the scout itself, the number of forced branches in a child */
uint32_t saturn_port_fork(uint32_t site, uint32_t taken);
void saturn_port_fork_start(unsigned max_forks);
#define P_FORK(site, c, taken_unheld, fall_unheld) \
    (P_UNLIKELY(port_forking) && ((c) ? (fall_unheld) : (taken_unheld)) ? saturn_port_fork((site), (c) != 0) : (uint32_t)((c) != 0))
#else
#define P_FORK(site, c, taken_unheld, fall_unheld) (c)
#endif

/* SH-2 instructions run by the generated code (SATURN_PORT_COUNT builds, for the host/guest ratio). */
#ifdef SATURN_PORT_COUNT
extern uint64_t port_count;
#define P_COUNT(n) (port_count += (n))
#else
#define P_COUNT(n) ((void)0)
#endif
/* A block of `n` instructions at `pc` starts.  A scout (host/saturn_scout_host.c) reports each one the first time. */
#ifdef SATURN_PORT_SCOUT
void saturn_port_novel(const Saturn *s, uint32_t pc, uint32_t n);
#define P_BLOCK(pc, n) do { static uint8_t seen_; if (P_UNLIKELY(!seen_)) { seen_ = 1; saturn_port_novel(s, pc, n); } } while (0)
#else
#define P_BLOCK(pc, n) P_COUNT(n)
#endif

/* A loop only an outside event can end: its laps up to the end of the slice, at once. */
static inline int32_t port_idle(Saturn *s, int32_t cost)
{
    s->port.idle = 1;
#ifdef SATURN_NATIVE_SYNC
    port_spin = port_spin_reload;
#endif
    if (s->port.left < 0) return 0;
    const int32_t laps = s->port.left / cost + 1;
    s->port.left -= laps * cost;
    return laps;
}
#define P_IDLE(cost) port_idle(s, cost)

void saturn_port_test(Saturn *s, int interpreted);   /* SATURN_PORT_TEST builds only */
void saturn_port_test_reset(Saturn *s);
void saturn_port_test_step(Saturn *s, int interpreted);

#endif
