#include "neogeo_rom.h"
#include "neogeo_bios_hle.h"
#include "m0_desync.h"
#include "m0_train.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <zlib.h>

#ifdef NEOGEO_HOST_SDL
#include "pc_frontend.h"
#endif
#ifdef M0BOY_PC_VULKAN
#include "m0_vk.h"
#include "neogeo_capture.h"
#include "neogeo_lspc_spirv.h"
static M0VCapture ng_capture;
static int ng_gpu_on, ng_gpu_last;
static uint32_t ng_gpu_saved[NG_WIDTH * NG_HEIGHT];
static int ng_gpu_saved_ok;
#endif

/* NG_RTC / --rtc: the Neo Geo RTC epoch (seconds since 1970).  Accepted forms:
 * "system" (host clock, interactive play), "YYYY-MM-DD[THH:MM:SS]" (the
 * BizHawk / TAS SyncSettings form), or a decimal epoch.  The TAS path uses the
 * movie's own InitialTime; this option is the explicit override for non-TAS
 * runs and the live host clock.  Default: 2010-01-01T00:00:00 (the MAME arcade
 * clock the reference TASes pin). */
static uint32_t rtc_days_from_civil(int y, unsigned m, unsigned d)
{
    y -= m <= 2;
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153u * (m + (m > 2 ? -3u : 9u)) + 2u) / 5u + d - 1u;
    unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return (uint32_t)(era * 146097 + (int)doe - 719468);
}
static int parse_rtc(const char *s, uint32_t *out)
{
    if (!s || !*s) return 0;
    if (!strcmp(s, "system") || !strcmp(s, "host")) {
        time_t now = time(NULL);
        if (now < 0) return 0;
        *out = (uint32_t)now;
        return 1;
    }
    int Y, M, D, h = 0, mi = 0, se = 0;
    if (sscanf(s, "%d-%d-%dT%d:%d:%d", &Y, &M, &D, &h, &mi, &se) == 6 ||
        sscanf(s, "%d-%d-%d", &Y, &M, &D) == 3) {
        if (M < 1 || M > 12 || D < 1 || D > 31 || h < 0 || h > 23 ||
            mi < 0 || mi > 59 || se < 0 || se > 60) return 0;
        *out = rtc_days_from_civil(Y, (unsigned)M, (unsigned)D) * 86400u +
               (uint32_t)h * 3600u + (uint32_t)mi * 60u + (uint32_t)se;
        return 1;
    }
    char *end;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno || *end || v > 0xfffffffful) return 0;
    *out = (uint32_t)v;
    return 1;
}
/* 2010-01-01T00:00:00 UTC, the reference clock (real Unix seconds). */
#define NG_DEFAULT_RTC 1262304000u

/* ---- HLE BIOS freeze and differential check ---------------------------- */

/* NGB3: whole-machine snapshot at the game's first instruction, the state the
 * official BIOS leaves at game start (the HLE boot source and its reference). */
static int write_freeze(NgMachine *m, const char *path)
{
    NgSnapshot snap;
    ng_save(m, &snap);
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    int ok = fwrite("NGB3", 1, 4, f) == 4;
    const uint64_t fields[] = {ng_state(m)->cycle, ng_state(m)->frame,
                               ng_state(m)->frame_phase};
    for (unsigned i = 0; i < 3; ++i) {
        uint64_t v = fields[i];
        uint8_t le[8];
        for (unsigned k = 0; k < 8; ++k) le[k] = (uint8_t)(v >> (8 * k));
        ok = ok && fwrite(le, 1, 8, f) == 8;
    }
    ok = ok && fwrite(&snap, sizeof snap, 1, f) == 1;
    ok = !fclose(f) && ok;
    fprintf(stderr, "neogeo_host: freeze %s at frame %llu (cycle %llu)\n", path,
            (unsigned long long)ng_state(m)->frame, (unsigned long long)ng_state(m)->cycle);
    return ok;
}

typedef struct { int armed; uint32_t entry_pc; NgMachine *m; const char *entry_dump; } FreezeWatch;

static void freeze_observe(void *user, const NgEvent *e)
{
    FreezeWatch *w = user;
    if (w->armed || e->kind != NG_EXEC || e->device != NG_MAIN || e->domain != NG_P) return;
    /* NG_FREEZE_PC=122: capture at the BIOS's real hand-off jump instead of
     * the first cart fetch (which is the game's VBlank handler, not its entry) */
    const char *want = getenv("NG_FREEZE_PC");
    if (want && (e->address & 0xffffff) != (strtoul(want, NULL, 0) & 0xffffff)) return;
    if (!want && e->address < 0x80) return;
    w->armed = 1;   /* the BIOS jumped into the game: first cart instruction */
    w->entry_pc = e->address;
    if (w->entry_dump && w->m) {   /* debug: dump the state at the hand-off */
        NgSnapshot snap;
        ng_save(w->m, &snap);
        FILE *f = fopen(w->entry_dump, "wb");
        if (f) { fwrite(&snap, sizeof snap, 1, f); fclose(f); }
        fprintf(stderr, "neogeo_host: entry dump %s pc=%06x frame=%llu cycle=%llu\n",
                w->entry_dump, e->address,
                (unsigned long long)ng_state(w->m)->frame,
                (unsigned long long)ng_state(w->m)->cycle);
    }
}

typedef struct { int armed; uint32_t pc; } LiveWatch;
/* The BIOS hands the machine to the cartridge with `jmp $122.w`; arming the
 * HLE exactly there keeps the real boot RAM/palette/controller state and
 * measures the frames the original BIOS needed (the skip count). */
static void live_observe(void *user, const NgEvent *e)
{
    LiveWatch *w = user;
    if (w->armed || e->kind != NG_EXEC || e->device != NG_MAIN) return;
    if ((e->address & 0xffffff) != 0x122) return;
    w->armed = 1;
    w->pc = e->address;
}

/* divergence forensics: which machine writes the contested WRAM bytes, when */
typedef struct { FILE *f; char tag; NgMachine *m; } ProbeCtx;
static void wram_probe(void *user, const NgEvent *e)
{
    ProbeCtx *p = user;
    if (e->kind == NG_IRQ_RAISE && e->device == NG_VIDEO)
        fprintf(p->f, "%c irq-raise cycle %llu src %u\n", p->tag,
                (unsigned long long)e->cycle, e->address);
    if (e->kind != NG_WRITE || e->address < 0x10F200 || e->address >= 0x10FF00) return;
    NgMainState c;
    ng_main_state(p->m, &c);
    fprintf(p->f, "%c frame? cycle %llu pc %06x %06x <- %0*x (%u b)\n", p->tag,
            (unsigned long long)e->cycle, c.pc, e->address, e->size * 2, e->value, e->size);
}

/* NG_SRAMLOG: every write into the battery-backed SRAM, with the instruction
 * that made it (PC after the store) and the cycle.  Forensics for deriving the
 * boot state in C instead of shipping a frozen dump. */
typedef struct { NgMachine *m; char tag; } SramCtx;
static void sram_log(void *user, const NgEvent *e)
{
    SramCtx *c = user;
    if (e->kind != NG_WRITE || (e->address & 0xff0000) != 0xd00000) return;
    NgMainState st;
    ng_main_state(c->m, &st);
    fprintf(stderr, "NGSRAM %c cyc=%llu a=%06x v=%0*x (%u b) pc=%06x\n",
            c->tag, (unsigned long long)e->cycle, e->address,
            e->size * 2, e->value, e->size, st.pc & 0xffffff);
}

typedef struct { char tag; } CoinCtx;
static void coin_log(void *user, const NgEvent *e)
{
    CoinCtx *c = user;
    if (e->kind != NG_READ) return;
    if ((e->address & 0xffff00) != 0x320000) return;
    fprintf(stderr, "NGCOIN %c cyc=%llu a=%06x v=%04x\n", c->tag,
            (unsigned long long)e->cycle, e->address, e->value);
}

typedef struct { NgMachine *m; char tag; } RegCtx;
static void reg_log(void *user, const NgEvent *e)
{
    RegCtx *c = user;
    uint32_t pc = e->address & 0xffffff;
    if (e->kind != NG_EXEC) return;
    if (pc != 0xc1881a && pc != 0xc18838 && pc != 0xc18852 && pc != 0xc187da) return;
    NgMainState st;
    ng_main_state(c->m, &st);
    fprintf(stderr, "NGREG %c pc=%06x cyc=%llu a1=%06x a2=%06x d0=%08x d2=%08x d5=%08x d7=%08x\n", c->tag,
            pc, (unsigned long long)e->cycle, st.a[1], st.a[2], st.d[0], st.d[2], st.d[5], st.d[7]);
}

typedef struct { char tag; } VidCtx;
static void vid_log(void *user, const NgEvent *e)
{
    VidCtx *c = user;
    if (e->kind != NG_WRITE) return;
    if (e->device == NG_VIDEO && e->domain == NG_VRAM) {
        fprintf(stderr, "NGVID %c cyc=%llu vram=%04x v=%04x\n", c->tag,
                (unsigned long long)e->cycle, e->address, e->value);
        return;
    }
    if ((e->address & 0xffff00) != 0x3c0000) return;
    fprintf(stderr, "NGVID %c cyc=%llu a=%06x v=%04x\n", c->tag,
            (unsigned long long)e->cycle, e->address, e->value);
}

typedef struct { NgMachine *m; uint32_t pc; unsigned n; } WatchPc;
static void watch_pc_observe(void *user, const NgEvent *e)
{
    WatchPc *w = user;
    if (e->kind != NG_EXEC || e->device != NG_MAIN || (e->address & 0xffffff) != w->pc) return;
    NgMainState st;
    ng_main_state(w->m, &st);
    uint32_t sp = st.a[7] & 0xffffff;
    uint32_t ret = (uint32_t)ng_peek16(w->m, sp) << 16 | ng_peek16(w->m, sp + 2);
    if (w->n++ < 20)
        fprintf(stderr, "NGWATCH pc=%06x cyc=%llu a7=%06x [a7]=%08x pc_next=%06x\n",
                (unsigned)(e->address & 0xffffff), (unsigned long long)e->cycle, sp, ret,
                st.pc & 0xffffff);
}

typedef struct { uint32_t pc[131072]; uint64_t cyc[131072]; unsigned n; } PcRing;
static void pc_ring_observe(void *user, const NgEvent *e)
{
    PcRing *r = user;
    if (e->kind != NG_EXEC || e->device != NG_MAIN) return;
    r->pc[r->n & 131071] = e->address & 0xffffff; r->cyc[r->n & 131071] = e->cycle; ++r->n;
}
static void pc_ring_dump(const PcRing *r)
{
    uint64_t lo = getenv("NG_PC_FROM") ? strtoull(getenv("NG_PC_FROM"), NULL, 0) : 0;
    uint64_t hi = getenv("NG_PC_TO") ? strtoull(getenv("NG_PC_TO"), NULL, 0) : ~(uint64_t)0;
    unsigned start = r->n > 131072 ? r->n - 131072 : 0;
    fprintf(stderr, "neogeo_host: main PCs:");
    for (unsigned i = start; i < r->n; ++i) {
        uint64_t c = r->cyc[i & 131071];
        if (c >= lo && c <= hi) fprintf(stderr, " %06x@%llu", r->pc[i & 131071], (unsigned long long)c);
    }
    fprintf(stderr, "\n");
}

typedef struct { uint32_t lo, hi; uint64_t clo, chi; char tag; } ExecCtx;
static void exec_log(void *user, const NgEvent *e)
{
    ExecCtx *c = user;
    if (e->kind != NG_EXEC || e->device != NG_MAIN) return;
    uint32_t a = e->address & 0xffffff;
    if (c->chi && (e->cycle < c->clo || e->cycle >= c->chi)) return;
    if (a < c->lo || a >= c->hi) return;
    fprintf(stderr, "NGEXEC %c cyc=%llu pc=%06x\n", c->tag,
            (unsigned long long)e->cycle, a);
}

/* NG_CHECK_CALL=hex: make both machines call a BIOS call-table entry (for
 * example c004d4 = CONTROLLER_SETUP) at one frame boundary, returning to the
 * game PC through the address pushed on the stack.  Both machines receive the
 * same injection, so a snapshot difference afterwards is the C port's own;
 * this exercises entries no game in the sweep calls directly yet.  The frame
 * is NG_CHECK_CALL_FRAME (default 300). */
static void inject_bios_call(NgMachine *m, uint32_t target)
{
    NgMainState c;
    ng_main_state(m, &c);
    uint32_t sp = (c.a[7] - 4) & 0xffffff;
    for (unsigned i = 0; i < 4; ++i)
        ng_poke(m, sp + i, (uint8_t)(c.pc >> (24 - 8 * i)));
    ng_bios_hle_set_a7(m, sp);
    ng_set_pc(m, target);
}

/* NG_CHECK_CALL_STEP=1: run the injected call to its rts on each machine one
 * instruction at a time and report the exact cycle cost and register residue.
 * This removes the frame-boundary ambiguity (an atomic service and the real
 * instruction stream can stop at different points inside a frame). */
typedef struct {
    unsigned steps;
    unsigned long long cycles;
    uint32_t d0, a2, a4, a5, sp, pc;
} CallProbe;

static void verify_bios_call(NgMachine *m, uint32_t target, char tag, CallProbe *out)
{
    NgMainState before, after;
    ng_main_state(m, &before);
    uint32_t ret = before.pc & 0xffffff;
    uint64_t cycle0 = before.cycles;
    unsigned steps = 0;
    inject_bios_call(m, target);
    do {
        if (!ng_step(m)) break;
        ng_main_state(m, &after);
        ++steps;
    } while ((after.pc & 0xffffff) != ret && steps < 200000);
    out->steps = steps;
    out->cycles = after.cycles - cycle0;
    out->d0 = after.d[0]; out->a2 = after.a[2] & 0xffffff;
    out->a4 = after.a[4] & 0xffffff; out->a5 = after.a[5] & 0xffffff;
    out->sp = after.a[7] & 0xffffff; out->pc = after.pc & 0xffffff;
    fprintf(stderr, "NG_CALL_STEP %c %06x: %u steps, %llu cycles, d0=%08x a2=%06x a4=%06x a5=%06x sp=%06x pc=%06x\n",
            tag, target, out->steps, out->cycles, out->d0, out->a2,
            out->a4, out->a5, out->sp, out->pc);
}

/* the first differing byte of two snapshots, described */
/* NG_CHECK_IGNORE=lo-hi: skip WRAM offsets in [lo,hi) (dead stack residue
 * forensics: proves a divergence lives only below the game's stack pointer). */
static int diff_ignored(size_t i)
{
    static struct { unsigned lo, hi; } r[16];
    static unsigned n = 0;
    static int ready = 0;
    if (!ready) {
        const char *s = getenv("NG_CHECK_IGNORE");
        while (s && *s && n < 16) {
            unsigned lo = 0, hi = 0;
            int used = 0;
            if (sscanf(s, "%x-%x%n", &lo, &hi, &used) != 2) break;
            r[n].lo = lo; r[n].hi = hi; ++n;
            s += used;
            while (*s == ',' || *s == ' ') ++s;
        }
        ready = 1;
    }
    for (unsigned k = 0; k < n; ++k)
        if (i >= r[k].lo && i < r[k].hi) return 1;
    return 0;
}
static int snapshot_diff(const NgSnapshot *a, const NgSnapshot *b, uint32_t *at)
{
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    size_t size = offsetof(NgSnapshot, sound) + sizeof a->sound;
    for (size_t i = 0; i < size; ++i)
        if (x[i] != y[i] && !diff_ignored(i)) {
            *at = (uint32_t)i;
            return 1;
        }
    return 0;
}

static int bios_check(NgRoms *roms, const NgBiosVariant *v, unsigned frames,
                      const char *profile, int from_armed,
                      uint32_t rtc_epoch)
{
    uint32_t cart = (uint32_t)crc32(0, roms->p.bytes, roms->p.size);
    fprintf(stderr, "neogeo_host: cart p-crc %08x (%u bytes)\n",
            cart, roms->p.size);
    NgMachine *real = ng_create(roms);
    NgMachine *hle = ng_create(roms);
    int ok = real && hle;
    /* NG_HLE_BOOT_LATE=1: enable/boot the HLE only after the real arm, to
     * bisect whether the pre-boot perturbs the real machine's timing */
    int late = getenv("NG_HLE_BOOT_LATE") != NULL;
    if (from_armed) {
        /* both machines run the real BIOS from reset; only the service ports
         * differ, so any divergence is a C-port bug (any cart, any variant) */
        if (ok && !ng_bios_hle_arm(hle, v)) ok = 0;
        if (ok) fprintf(stderr, "neogeo_host: check from reset with armed services %s\n", v->name);
    } else if (profile) {
        /* compare from a captured post-menu game state instead of the reset
         * boot: both machines load the same NGB2 profile, only the HLE
         * services differ from the real BIOS for the frames that follow */
        if (ok && !ng_bios_hle_enable(hle, v)) ok = 0;
        if (ok && (!ng_boot_profile(real, profile, NULL) ||
                   !ng_boot_profile(hle, profile, NULL))) {
            fprintf(stderr, "neogeo_host: cannot load check profile %s\n", profile);
            ok = 0;
        }
        if (ok) fprintf(stderr, "neogeo_host: check from profile %s\n", profile);
    } else if (ok && !late && (!ng_bios_hle_enable(hle, v) || !ng_bios_hle_boot(hle))) {
        fprintf(stderr, "neogeo_host: no HLE boot state for %s\n", v->name);
        ok = 0;
    }
    CoinCtx cr = {'R'};
    if (getenv("NG_COINLOG")) ng_observe(real, coin_log, &cr);
    RegCtx rr = {real, 'R'};
    if (getenv("NG_REGLOG")) ng_observe(real, reg_log, &rr);
    VidCtx vr = {'R'};
    if (getenv("NG_VIDLOG")) ng_observe(real, vid_log, &vr);
    ExecCtx ec = {0, 0, 0, 0, 'R'};
    if (getenv("NG_EXECLOG")) {
        unsigned lo = 0, hi = 0x1000;
        sscanf(getenv("NG_EXECLOG"), "%x-%x", &lo, &hi);
        ec.lo = lo; ec.hi = hi;
        ng_observe(real, exec_log, &ec);
    } else if (getenv("NG_EXECLOG_CYC")) {
        unsigned long long lo = 0, hi = 0;
        sscanf(getenv("NG_EXECLOG_CYC"), "%llu-%llu", &lo, &hi);
        ec.lo = 0; ec.hi = 0x1000000; ec.clo = lo; ec.chi = hi;
        ng_observe(real, exec_log, &ec);
    }
    /* both machines start on the game's first instruction: the real one by
     * booting the BIOS from reset (deterministic, no input), the HLE one from
     * its frozen state */
    if (ok && !profile && !from_armed) {
        FreezeWatch watch = {0};
        ng_observe(real, freeze_observe, &watch);
        while (!watch.armed && ng_frame(real)) ;
        ng_observe(real, NULL, NULL);
        ok = watch.armed;
        if (!ok) fprintf(stderr, "neogeo_host: the BIOS never reached the game\n");
    }
    FILE *probe = getenv("NG_PROBE_WRAM") ? fopen(getenv("NG_PROBE_WRAM"), "w") : NULL;
    ProbeCtx pr = {probe, 'R', real}, ph = {probe, 'H', hle};
    if (probe) {
        ng_observe(real, wram_probe, &pr);
        ng_observe(hle, wram_probe, &ph);
    }
    SramCtx sr = {real, 'R'};
    if (getenv("NG_SRAMLOG")) ng_observe(real, sram_log, &sr);
    /* NG_PROBE_WRAM: log every WRAM write in 0x10F200-0x10F400 from both
     * machines over the compared frames (divergence forensics, not a feature) */
    if (late && !profile && !from_armed && (!ng_bios_hle_enable(hle, v) || !ng_bios_hle_boot(hle))) {
        fprintf(stderr, "neogeo_host: no HLE boot state for %s\n", v->name);
        ok = 0;
    }
    /* the RTC is not part of the boot state contract: stamp the requested
     * clock on both machines after every boot/profile load */
    if (ok) { ng_set_rtc_epoch(real, rtc_epoch); ng_set_rtc_epoch(hle, rtc_epoch); }
    if (probe)
        fprintf(probe, "# arm real cycle %llu frame %u | hle cycle %llu frame %u\n",
                (unsigned long long)ng_state(real)->cycle, (unsigned)ng_state(real)->frame,
                (unsigned long long)ng_state(hle)->cycle, (unsigned)ng_state(hle)->frame);
    if (getenv("NG_CHECK_INIT")) {   /* initial states after arming: are they the same point? */
        NgSnapshot a, b;
        ng_save(real, &a); ng_save(hle, &b);
        unsigned n = 0;
        for (uint32_t i = 0; i < sizeof a; ++i)
            if (((uint8_t *)&a)[i] != ((uint8_t *)&b)[i]) {
                if (n++ < 12) fprintf(stderr, "NG_CHECK_INIT diff +%06x real %02x hle %02x\n",
                                      i, ((uint8_t *)&a)[i], ((uint8_t *)&b)[i]);
            }
        fprintf(stderr, "NG_CHECK_INIT %u differing bytes (real cycle %llu frame %u, hle cycle %llu frame %u)\n",
                n, (unsigned long long)a.board.cycle, (unsigned)a.board.frame,
                (unsigned long long)b.board.cycle, (unsigned)b.board.frame);
    }
    unsigned skipped = 0, skipped_run = 0;
    long long final_drift = 0;
    int call_probe = 0;
    uint32_t check_call = 0;
    unsigned check_call_frame = 300;
    if (getenv("NG_CHECK_CALL")) {
        sscanf(getenv("NG_CHECK_CALL"), "%x", &check_call);
        if (getenv("NG_CHECK_CALL_FRAME")) check_call_frame = (unsigned)atoi(getenv("NG_CHECK_CALL_FRAME"));
    }
    for (unsigned f = 0; ok && f < frames; ++f) {
        if (check_call && f == check_call_frame) {
            if (getenv("NG_CHECK_CALL_STEP")) {
                CallProbe pr, ph;
                verify_bios_call(real, check_call, 'R', &pr);
                verify_bios_call(hle, check_call, 'H', &ph);
                int match = pr.cycles == ph.cycles && pr.d0 == ph.d0 &&
                            pr.a2 == ph.a2 && pr.a4 == ph.a4 && pr.a5 == ph.a5 &&
                            pr.sp == ph.sp && pr.pc == ph.pc;
                fprintf(stderr, "NG_CALL_STEP %s\n", match ? "match" : "MISMATCH");
                ok = match;
                call_probe = 1;
                /* the injected call clobbers live caller-saved registers, so
                 * the following frames are a different game run: stop here */
                break;
            }
            inject_bios_call(real, check_call);
            inject_bios_call(hle, check_call);
            fprintf(stderr, "neogeo_host: injected call %06x at frame %u\n", check_call, f);
        }
        if (!ng_frame(real) || !ng_frame(hle)) { fprintf(stderr, "frame %u: a machine halted\n", f); ok = 0; break; }
        /* An atomic HLE service (one instruction costing thousands of cycles)
         * can straddle the video frame boundary: the machine then stops a few
         * hundred cycles past the boundary while the real BIOS is still in the
         * middle of the same service.  That frame's snapshot compares two
         * different points of the same work, so it is not a divergence.  Let
         * both run on; the cycle counts realign at the next boundary.  A drift
         * larger than any single service cannot be explained this way and is
         * still reported. */
        if (from_armed) {
            long long drift = (long long)ng_state(hle)->cycle - (long long)ng_state(real)->cycle;
            /* While either machine is still in the BIOS, the two run the same
             * boot code with different service representations and can stay
             * phase-shifted for the whole boot (jockeygp: 108 frames, s1945p:
             * 9).  The snapshots at those boundaries compare two points of the
             * same boot work; skip them without a run cap, since any real state
             * difference would show at the hand-off.  After both are in the
             * cartridge the strict cap applies again, so a persistent drift is
             * still an error. */
            NgMainState rp, hp;
            ng_main_state(real, &rp);
            ng_main_state(hle, &hp);
            int in_bios = (rp.pc >= 0xc00000 && rp.pc < 0xc80000) ||
                          (hp.pc >= 0xc00000 && hp.pc < 0xc80000);
            if (in_bios) skipped_run = 0;
            if (drift) {
                if (drift < -8192 || drift > 8192 || (!in_bios && skipped_run >= 8)) {
                    fprintf(stderr, "neogeo_host: cycle drift %lld at frame %u exceeds a service\n",
                            drift, f);
                    ok = 0;
                    break;
                }
                ++skipped;
                ++skipped_run;
                final_drift = drift;
                if (getenv("NG_CHECK_DRIFT")) {
                    NgMainState rp2, hp2;
                    ng_main_state(real, &rp2);
                    ng_main_state(hle, &hp2);
                    fprintf(stderr, "NG_CHECK_SKIP frame %u drift %lld pc %06x/%06x\n", f, drift,
                            rp2.pc, hp2.pc);
                }
                continue;
            }
            final_drift = 0;
        }
        skipped_run = 0;
        if (probe)
            fprintf(probe, "# frame %u real cycle %llu hle cycle %llu (drift %lld)\n", f,
                    (unsigned long long)ng_state(real)->cycle, (unsigned long long)ng_state(hle)->cycle,
                    (long long)(ng_state(hle)->cycle - ng_state(real)->cycle));
        NgSnapshot a, b;
        ng_save(real, &a);
        ng_save(hle, &b);
        uint32_t at = 0;
        int d = snapshot_diff(&a, &b, &at);
        if (getenv("NG_CHECK_DRIFT"))
            fprintf(stderr, "NG_CHECK_DRIFT frame %u real %llu hle %llu drift %lld pc %06x/%06x vaddr %04x/%04x vmod %04x/%04x\n",
                    f, (unsigned long long)a.board.cycle, (unsigned long long)b.board.cycle,
                    (long long)(b.board.cycle - a.board.cycle), a.main.pc, b.main.pc,
                    a.board.vaddr, b.board.vaddr, a.board.vmod, b.board.vmod);
        if (getenv("NG_PROBE_STATE")) {
            fprintf(stderr, "frame %u:", f);
            for (unsigned i = 0xFD94; i < 0xFDB0; ++i) fprintf(stderr, " %02x/%02x", a.board.wram[i], b.board.wram[i]);
            fprintf(stderr, " | fee8:");
            for (unsigned i = 0xFEE8; i < 0xFEF8; ++i) fprintf(stderr, " %02x/%02x", a.board.wram[i], b.board.wram[i]);
            fprintf(stderr, " | sram14: %02x/%02x d=%d at=%u\n", a.board.sram[0x14], b.board.sram[0x14], d, at);
        }
        if (d) {
            unsigned shown = 0;
            unsigned limit = getenv("NG_CHECK_ALL") ? 4096 : 8;
            if (getenv("NG_CHECK_ALL")) {
                unsigned counts[6] = {0};
                for (uint32_t i = 0; i < sizeof a; ++i)
                    if (((uint8_t *)&a)[i] != ((uint8_t *)&b)[i] && !diff_ignored(i)) {
                        unsigned area = i < 0x10000 ? 0 : i < 0x20000 ? 1
                                     : i < 0x20800 ? 2 : i < 0x24800 ? 3
                                     : i < 0x35800 ? 4 : 5;
                        ++counts[area];
                    }
                fprintf(stderr, "NG_CHECK_ALL wram %u sram %u zram %u palette %u vram %u cpu/board %u\n",
                        counts[0], counts[1], counts[2], counts[3], counts[4], counts[5]);
            }
            fprintf(stderr, "neogeo_host: bios-check diverged at frame %u\n", f);
            {
                NgMainState rp, hp;
                ng_main_state(real, &rp);
                ng_main_state(hle, &hp);
                fprintf(stderr, "  at divergence: real pc %06x sp %06x | hle pc %06x sp %06x\n",
                        rp.pc, rp.a[7], hp.pc, hp.a[7]);
            }
            for (uint32_t i = 0; i < sizeof a && shown < limit; ++i)
                if (((uint8_t *)&a)[i] != ((uint8_t *)&b)[i] && !diff_ignored(i)) {
                    const char *area = i < 0x10000 ? "wram" : i < 0x20000 ? "sram"
                                     : i < 0x20800 ? "zram" : i < 0x24800 ? "palette"
                                     : i < 0x35800 ? "vram" : "cpu/board";
                    uint32_t off = i < 0x10000 ? i : i < 0x20000 ? i - 0x10000
                                 : i < 0x20800 ? i - 0x20000 : i < 0x24800 ? (i - 0x20800) / 2
                                 : i < 0x35800 ? (i - 0x24800) / 2 : i;
                    fprintf(stderr, "  %s+%06x real %02x hle %02x\n", area, off,
                            ((uint8_t *)&a)[i], ((uint8_t *)&b)[i]);
                    ++shown;
                }
            ok = 0;
            break;
        }
    }
    if (ok && final_drift && !call_probe) {
        fprintf(stderr, "neogeo_host: cycle drift %lld persists at the last compared frame\n", final_drift);
        ok = 0;
    }
    if (ok && call_probe)
        fprintf(stderr, "neogeo_host: injected call probe %06x: implementation matches the real BIOS\n", check_call);
    else if (ok)
        fprintf(stderr, "neogeo_host: bios-check %s: %u frames bit-identical (%u service-straddle frames skipped)\n", v->name, frames, skipped);
    if (probe) { ng_observe(real, NULL, NULL); ng_observe(hle, NULL, NULL); fclose(probe); }
    ng_destroy(real);
    ng_destroy(hle);
    return ok;
}

static int write_picture(NgMachine *m, const char *path)
{
    uint32_t *pixels = malloc(NG_WIDTH * NG_HEIGHT * sizeof *pixels);
    FILE *f = pixels ? fopen(path, "wb") : NULL;
    if (!f) { free(pixels); return 0; }
#ifdef M0BOY_PC_VULKAN
    if (ng_gpu_saved_ok) memcpy(pixels, ng_gpu_saved, NG_WIDTH * NG_HEIGHT * sizeof *pixels);
    else
#endif
    {
    const uint32_t *picture = ng_picture(m);
    if (picture) memcpy(pixels, picture, NG_WIDTH * NG_HEIGHT * sizeof *pixels);
    else ng_render(m, pixels);
    }
    fprintf(f, "P6\n%d %d\n255\n", NG_WIDTH, NG_HEIGHT);
    for (unsigned i = 0; i < NG_WIDTH * NG_HEIGHT; ++i) {
        uint32_t p = pixels[i];
        uint8_t rgb[] = {(uint8_t)(p >> 16), (uint8_t)(p >> 8), (uint8_t)p};
        if (fwrite(rgb, 1, 3, f) != 3) break;
    }
    int ok = !ferror(f);
    if (fclose(f)) ok = 0;
    free(pixels);
    return ok;
}

typedef struct { FILE *file; uint32_t frames; } NgWavSink;
static void wav_pcm(void *user, int16_t left, int16_t right)
{
    NgWavSink *sink = user;
    if (sink->file) {
        const int16_t pair[2] = {left, right};
        if (fwrite(pair, sizeof pair[0], 2, sink->file) != 2) { /* keep counting */ }
    }
    ++sink->frames;
}
static void write_wav_header(FILE *f, uint32_t frames)
{
    const uint32_t bytes = frames * 4u, riff = bytes + 36u, rate = NG_PCM_RATE;
    const uint8_t h[44] = {
        'R','I','F','F', (uint8_t)riff, (uint8_t)(riff >> 8), (uint8_t)(riff >> 16), (uint8_t)(riff >> 24),
        'W','A','V','E','f','m','t',' ', 16,0,0,0, 1,0, 2,0,
        (uint8_t)rate, (uint8_t)(rate >> 8), (uint8_t)(rate >> 16), (uint8_t)(rate >> 24),
        (uint8_t)(rate * 4u), (uint8_t)((rate * 4u) >> 8), (uint8_t)((rate * 4u) >> 16), (uint8_t)((rate * 4u) >> 24),
        4,0, 16,0, 'd','a','t','a', (uint8_t)bytes, (uint8_t)(bytes >> 8), (uint8_t)(bytes >> 16), (uint8_t)(bytes >> 24)
    };
    fseek(f, 0, SEEK_SET);
    fwrite(h, 1, sizeof h, f);
}

/* One frame, then its state for `deepeel desync ingest` (m0_desync.h) under
 * the domain names and layouts of deepeel's Neo Geo machine. */
static int host_frame(NgMachine *m)
{
    if (!ng_frame(m)) return 0;
    if (!m0_desync_on()) return 1;
    static uint32_t frame;
    const NgState *s = ng_state(m);
    const z80_t *z = ng_sound_state(m);
    NgMainState c;
    ng_main_state(m, &c);
    uint8_t regs[M0_DESYNC_M68K], sound[M0_DESYNC_Z80], board[22], clocks[52], *p;
    M0_DESYNC_M68K_REGS(regs, &c, c.opcode);
    M0_DESYNC_Z80_REGS(sound, z);
    p = m0_desync_le(board, s->p_bank, 4);
    for (unsigned i = 0; i < 4; i++) *p++ = s->m_bank[i];
    *p++ = s->sys; *p++ = s->sound_command; *p++ = s->sound_reply; *p++ = s->sound_pending; *p++ = s->nmi_enable;
    *p++ = s->armed_read; p = m0_desync_le(p, s->armed_addr, 4); *p++ = s->armed_value;
    for (unsigned i = 0; i < 3; i++) *p++ = s->irq_delay[i];
    p = m0_desync_le(clocks, s->cycle, 8); p = m0_desync_le(p, s->frame, 8); p = m0_desync_le(p, s->zcycle, 8);
    p = m0_desync_le(p, z->cycles, 8); p = m0_desync_le(p, s->watchdog_at, 8);
    p = m0_desync_le(p, c.cycles, 4); p = m0_desync_le(p, c.instructions, 4); m0_desync_le(p, s->main_pending, 4);
    const m0_block blocks[] = {
        {"wram", s->wram, sizeof s->wram}, {"sram", s->sram, sizeof s->sram}, {"zram", s->zram, sizeof s->zram},
        {"vram", s->vram, sizeof s->vram}, {"palette", s->palette, sizeof s->palette},
        {"m68k_regs", regs, sizeof regs}, {"z80_regs", sound, sizeof sound}, {"board", board, sizeof board},
        {"clocks", clocks, sizeof clocks}};
    m0_desync_frame(++frame, blocks, sizeof blocks / sizeof *blocks);
    return 1;
}

#ifdef NEOGEO_HOST_SDL
enum { PCM_FRAME_SAMPLES = NG_FRAME_CYCLES / 216 + 2 };

typedef struct {
    int16_t samples[PCM_FRAME_SAMPLES * 2];
    unsigned count;
} NgPcmFrame;

static void collect_pcm(void *user, int16_t left, int16_t right)
{
    NgPcmFrame *frame = user;
    if (frame->count + 2 > sizeof frame->samples / sizeof frame->samples[0]) return;
    frame->samples[frame->count++] = left;
    frame->samples[frame->count++] = right;
}

static int play(NgMachine *m, unsigned *frame, unsigned limit, int input_trace, const char *video_arg)
{
    PcFrontend pc = {0};
    pc.video = video_arg;
#ifdef __linux__
    /* Prefer the kernel input mapping, including the 8BitDo D-input mode. */
    SDL_SetHintWithPriority(SDL_HINT_JOYSTICK_HIDAPI, "0", SDL_HINT_DEFAULT);
#endif
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER) != 0) {
        fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return 0;
    }
    if (!pc_frontend_open(&pc, "m0boy Neo Geo", NG_WIDTH, NG_HEIGHT)) {
        SDL_Quit();
        return 0;
    }
#ifdef M0BOY_PC_VULKAN
    if (pc.vk && neogeo_capture_init(&ng_capture, m) &&
        m0_vk_compositor(pc.vk, neogeo_lspc_spirv, sizeof neogeo_lspc_spirv, NG_WIDTH, NG_HEIGHT,
                         ng_capture.memory_size, NG_CAPTURE_REG_WORDS)) {
        neogeo_capture_attach(&ng_capture);
        ng_gpu_on = 1;
    }
#endif
    NgPcmFrame pcm = {0};
    const SDL_AudioDeviceID device = pc_audio_open(NG_PCM_RATE);
    if (device) ng_pcm(m, collect_pcm, &pcm);
    else fprintf(stderr, "SDL audio: %s\n", SDL_GetError());
    SDL_GameController *previous_pad = NULL;
    SDL_Joystick *previous_joystick = NULL;
    pc.nominal_hz = 12000000.0 / NG_FRAME_CYCLES;
    int ok = 1;
    while ((!limit || *frame < limit) && ok) {
        pc_frontend_poll(&pc, 1);
        if (pc.quit) break;
        if (pc.pad && pc.pad != previous_pad)
            fprintf(stderr, "Gamepad: %s\n", SDL_GameControllerName(pc.pad));
        else if (!pc.pad && pc.joystick && pc.joystick != previous_joystick)
            fprintf(stderr, "Joystick: %s\n", SDL_JoystickName(pc.joystick));
        previous_pad = pc.pad;
        previous_joystick = pc.joystick;
        uint16_t buttons = pc_frontend_buttons(&pc);
        NgInputs *in = &ng_state(m)->input;
        uint8_t pad = (uint8_t)(buttons & 0x7f) | ((buttons & PC_D) ? 0x80 : 0);
        uint8_t coin = !!(buttons & (PC_SELECT | PC_L));
        uint8_t start = !!(buttons & PC_START);
        if (input_trace && (pad != in->p1 || coin != in->coins || start != in->starts))
            fprintf(stderr, "frame=%u pad=%02x coin=%u start=%u\n", *frame, pad, coin, start);
        in->p1 = pad;
        in->coins = coin;
        in->starts = start;
        pcm.count = 0;
        if (!(ok = host_frame(m))) break;
        pc_audio_queue(device, pcm.samples, pcm.count, NG_PCM_RATE);
        ++*frame;
#ifdef M0BOY_PC_VULKAN
        if (ng_gpu_on) {
            if (pc_frontend_present_gpu(&pc, &ng_capture, NG_WIDTH, NG_HEIGHT)) ng_gpu_last = 1;
            else { m0_vc_invalidate(&ng_capture); neogeo_capture_detach(); ng_gpu_on = 0; ng_gpu_last = 0; }
        } else
#endif
        {
        const uint32_t *picture = ng_picture(m);
        if (picture) ok = pc_frontend_present(&pc, picture, NG_WIDTH, NG_HEIGHT, NG_WIDTH);
        }
        pc_frontend_pace(&pc);
    }
    ng_pcm(m, NULL, NULL);
#ifdef M0BOY_PC_VULKAN
    if (ng_gpu_last && pc.vk && m0_vk_read(pc.vk, ng_gpu_saved)) ng_gpu_saved_ok = 1;
#endif
    if (device) SDL_CloseAudioDevice(device);
    pc_frontend_close(&pc);
    SDL_Quit();
    return ok;
}
#endif

int main(int argc, char **argv)
{
    const char *bios_entry = NULL, *picture = NULL, *boot_profile = NULL;
    const char *bios_key = NULL, *freeze_path = NULL, *hle_variant = NULL;
    const char *check_profile = NULL, *card_path = NULL, *rtc_arg = NULL, *video_arg = NULL, *wav_arg = NULL;
    uint32_t rtc_epoch = NG_DEFAULT_RTC;
    int check_armed = 0;
    unsigned frames = 0, check_frames = 0, live_frames = 0;
    int interactive = 0, input_trace = 0, interp = 0, norender = 0, noaudio = 0;
    if (argc < 2) goto usage;
    const char *bios_path = (argc > 2 && argv[2][0] != '-') ? argv[2] : NULL;
    for (int i = bios_path ? 3 : 2; i < argc; ++i) {
        if (!strcmp(argv[i], "--bios-entry") && i + 1 < argc) bios_entry = argv[++i];
        else if (!strcmp(argv[i], "--bios-key") && i + 1 < argc) bios_key = argv[++i];
        else if (!strcmp(argv[i], "--boot-profile") && i + 1 < argc) boot_profile = argv[++i];
        else if (!strcmp(argv[i], "--play")) interactive = 1;
        else if (!strcmp(argv[i], "--input-trace")) input_trace = 1;
        else if (!strcmp(argv[i], "--ppm") && i + 1 < argc) picture = argv[++i];
        else if (!strcmp(argv[i], "--wav") && i + 1 < argc) wav_arg = argv[++i];
        else if (!strcmp(argv[i], "--no-render")) norender = 1;
        else if (!strcmp(argv[i], "--no-audio")) noaudio = 1;
        else if (!strcmp(argv[i], "--video") && i + 1 < argc) video_arg = argv[++i];
        else if (!strcmp(argv[i], "--bios-freeze") && i + 1 < argc) freeze_path = argv[++i];
        else if (!strcmp(argv[i], "--check-profile") && i + 1 < argc) check_profile = argv[++i];
        else if (!strcmp(argv[i], "--rtc") && i + 1 < argc) rtc_arg = argv[++i];
        else if (!strcmp(argv[i], "--card") && i + 1 < argc) card_path = argv[++i];
        else if (!strcmp(argv[i], "--check-blob")) {
            fprintf(stderr, "neogeo_host: --check-blob removed: the boot state is computed, not frozen\n");
            return 2;
        }
        else if (!strcmp(argv[i], "--check-armed")) check_armed = 1;
        else if (!strcmp(argv[i], "--live-run") && i + 1 < argc) {
            char *end;
            errno = 0;
            unsigned long n = strtoul(argv[++i], &end, 10);
            if (errno || *end || !n || n > 100000) goto usage;
            live_frames = (unsigned)n;
        }
        else if (!strcmp(argv[i], "--bios-check") && i + 1 < argc) {
            char *end;
            errno = 0;
            unsigned long n = strtoul(argv[++i], &end, 10);
            if (errno || *end || !n || n > 100000) goto usage;
            check_frames = (unsigned)n;
        }
        else if (!strncmp(argv[i], "--bios-hle", 10) && (!argv[i][10] || argv[i][10] == '=')) {
            hle_variant = argv[i][10] == '=' ? argv[i] + 11 : "";
        }
        else if (!strcmp(argv[i], "--interp")) interp = 1;
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) {
            char *end;
            errno = 0;
            unsigned long n = strtoul(argv[++i], &end, 10);
            if (errno || *end || !n || n > UINT32_MAX) goto usage;
            frames = (unsigned)n;
        } else goto usage;
    }
    if (m0_training() && !frames) frames = UINT32_MAX;
    if (!frames) { const char *e = getenv("M0_FRAMES"); if (e) frames = (unsigned)strtoul(e, NULL, 10); }
    if (!picture) picture = getenv("M0_PPM");
    if (!rtc_arg) rtc_arg = getenv("NG_RTC");
    if (rtc_arg && !parse_rtc(rtc_arg, &rtc_epoch)) {
        fprintf(stderr, "neogeo_host: invalid --rtc value %s\n", rtc_arg);
        return 2;
    }
    if (input_trace && !interactive) goto usage;
#ifndef NEOGEO_HOST_SDL
    if (interactive) {
        fprintf(stderr, "neogeo_host: --play requires an SDL2 build\n");
        return 2;
    }
#endif
    if (!interactive && !frames && !freeze_path && !check_frames && !live_frames) frames = 300;
    NgRoms rom;
    char error[256];
    /* `--bios-hle` alone follows the BIOS the run is compared with (--bios-key);
     * `--bios-hle=NAME` stays the optional override. */
    if (hle_variant && !*hle_variant && bios_key && ng_bios_variant(bios_key)) hle_variant = bios_key;
    /* No BIOS image: the HLE BIOS is the default. */
    if (!bios_path && !hle_variant && !getenv("NG_BIOS_HLE"))
        hle_variant = bios_key && ng_bios_variant(bios_key) ? bios_key : "euro";
    if (check_frames && !bios_path) {
        fprintf(stderr, "neogeo_host: --bios-check needs the real BIOS image as reference\n");
        return 2;
    }
    if (!ng_cart_load(&rom, argv[1], bios_path, bios_key, bios_entry, error, sizeof error)) {
        fprintf(stderr, "neogeo_host: %s\n", error);
        return 1;
    }
    if (check_frames) {
        const NgBiosVariant *v = ng_bios_variant(hle_variant);
        if (!v) { fprintf(stderr, "neogeo_host: unknown BIOS variant %s\n", hle_variant); ng_roms_free(&rom); return 2; }
        int ok = bios_check(&rom, v, check_frames, check_profile, check_armed, rtc_epoch);
        ng_roms_free(&rom);
        return ok ? 0 : 1;
    }
    if (live_frames) {
        const NgBiosVariant *v = ng_bios_variant(hle_variant);
        if (!v) { fprintf(stderr, "neogeo_host: unknown BIOS variant %s\n", hle_variant); ng_roms_free(&rom); return 2; }
        fprintf(stderr, "neogeo_host: cart p-crc %08x (%u bytes)\n",
                (unsigned)crc32(0, rom.p.bytes, rom.p.size), rom.p.size);
        NgMachine *lm = ng_create(&rom);
        if (!lm) { ng_roms_free(&rom); return 1; }
        ng_set_rtc_epoch(lm, rtc_epoch);
        LiveWatch watch = {0};
        ng_observe(lm, live_observe, &watch);
        unsigned f = 0;
        int boot_input = getenv("NG_LIVE_INPUT") != NULL;
        int noarm = getenv("NG_LIVE_NOARM") != NULL;
        while (!watch.armed && f < 900) {
            if (boot_input) {
                NgInputs *in = &ng_state(lm)->input;
                in->coins = (f >= 300 && f < 320) ? 1 : 0;
                in->starts = (f >= 400 && f < 410) ? 1 : 0;
            }
            if (!ng_frame(lm)) break;
            ++f;
            if (noarm && f >= 270) {
                NgMainState st; ng_main_state(lm, &st);
                if (st.pc < 0x100000 || (f >= 270 && f <= 285))
                    fprintf(stderr, "NG_LIVE f=%u pc=%06x sr=%04x a7=%06x\n", f, st.pc, st.sr, st.a[7]);
            }
        }
        ng_observe(lm, NULL, NULL);
        if (!watch.armed) {
            fprintf(stderr, "neogeo_host: live boot: the BIOS never jumped to $122\n");
            ng_destroy(lm); ng_roms_free(&rom); return 1;
        }
        if (getenv("NG_LIVE_NOARM")) { ng_destroy(lm); ng_roms_free(&rom); return 0; }
        fprintf(stderr, "neogeo_host: live boot: real BIOS handed off at frame %u pc=%06x "
                        "(skip %u frames)\n", f, watch.pc, f);
        if (!ng_bios_hle_enable(lm, v)) {
            fprintf(stderr, "neogeo_host: live boot: cannot arm HLE\n");
            ng_destroy(lm); ng_roms_free(&rom); return 1;
        }
        int ok = 1;
        for (unsigned i = 0; i < live_frames && ok; ++i)
            if (!ng_frame(lm)) { fprintf(stderr, "neogeo_host: live boot: halted after %u frames\n", i); ok = 0; }
        NgMainState st;
        ng_main_state(lm, &st);
        fprintf(stderr, "neogeo_host: live run %u frames after handoff, pc=%06x fault=%u\n",
                live_frames, st.pc, st.fault);
        ng_destroy(lm); ng_roms_free(&rom);
        return ok ? 0 : 1;
    }
    ng_native_off = interp;
    if (noaudio) ng_skip_audio = 1;
    NgMachine *m = ng_create(&rom);
    if (!m) { ng_roms_free(&rom); return 1; }
    if (freeze_path) {   /* boot the real BIOS, freeze at the game's first instruction */
        fprintf(stderr, "neogeo_host: cart p-crc %08x (%u bytes)\n",
                (unsigned)crc32(0, rom.p.bytes, rom.p.size), rom.p.size);
        FreezeWatch watch = {0};
        watch.m = m;
        watch.entry_dump = getenv("NG_FREEZE_ENTRY");
        if (getenv("NG_DUMP_RESET")) {
            NgSnapshot snap;
            ng_save(m, &snap);
            FILE *rf = fopen(getenv("NG_DUMP_RESET"), "wb");
            if (rf) { fwrite(&snap, sizeof snap, 1, rf); fclose(rf); }
            fprintf(stderr, "neogeo_host: reset dump %s\n", getenv("NG_DUMP_RESET"));
        }
        ng_observe(m, freeze_observe, &watch);
        unsigned f = 0;
        while (!watch.armed && f < 600 && ng_frame(m)) ++f;
        int ok = watch.armed && write_freeze(m, freeze_path);
        if (watch.armed) fprintf(stderr, "neogeo_host: game entry pc %06x\n", watch.entry_pc);
        ng_destroy(m);
        ng_roms_free(&rom);
        return ok ? 0 : 1;
    }
    if (hle_variant || getenv("NG_BIOS_HLE")) {   /* delivery path: no BIOS image executes */
        const NgBiosVariant *v = ng_bios_variant(hle_variant);
        if (!v) {
            fprintf(stderr, "neogeo_host: unknown BIOS variant %s\n", hle_variant);
            ng_destroy(m);
            ng_roms_free(&rom);
            return 2;
        }
        if (!ng_bios_hle_enable(m, v) || !ng_bios_hle_boot(m)) {
            fprintf(stderr, "neogeo_host: no frozen boot state for %s yet\n", v->name);
            ng_destroy(m);
            ng_roms_free(&rom);
            return 2;
        }
        /* the timing the HLE gained over the real BIOS boot: a movie runner
         * schedules movie frame F on machine frame F - boot_frames */
        uint32_t boot_frames; uint64_t boot_cycle;
        fprintf(stderr, "neogeo_host: hle bios variant: %s\n", ng_bios_hle_variant_name(m));
        if (ng_bios_hle_offset(m, &boot_frames, &boot_cycle))
            fprintf(stderr, "neogeo_host: hle boot offset: %u frames (cycle %llu) — schedule movie frame F on machine frame F-%u\n",
                    boot_frames, (unsigned long long)boot_cycle, boot_frames);
    }
    if (boot_profile && ((bios_entry && strcmp(bios_entry, "sp1-u2")) ||
                         !ng_boot_profile(m, boot_profile, NULL))) {
        fprintf(stderr, "neogeo_host: invalid US MVS v2 boot profile %s\n", boot_profile);
        ng_destroy(m);
        ng_roms_free(&rom);
        return 2;
    }
    ng_set_rtc_epoch(m, rtc_epoch);
    static uint8_t card[NG_CARD_SIZE];   /* --card: a missing file is a blank card, to be formatted */
    if (card_path && (hle_variant || getenv("NG_BIOS_HLE"))) {
        /* the HLE BIOS has no CARD services: their checksums are not documented */
        fprintf(stderr, "neogeo_host: --card needs the real BIOS\n");
        ng_destroy(m); ng_roms_free(&rom); return 2;
    }
    if (card_path) {
        FILE *cf = fopen(card_path, "rb");
        if (cf && fread(card, 1, sizeof card, cf) != sizeof card) {
            fprintf(stderr, "neogeo_host: %s: a memory card file is %u bytes\n", card_path, (unsigned)sizeof card);
            fclose(cf); ng_destroy(m); ng_roms_free(&rom); return 1;
        }
        if (cf) fclose(cf);
        ng_card_insert(m, card, 0);
    }
    PcRing ring = {0};
    if (getenv("NG_PC_RING")) ng_observe(m, pc_ring_observe, &ring);
    WatchPc wp = {m, 0, 0};
    if (getenv("NG_WATCH_PC")) { wp.pc = (uint32_t)strtoul(getenv("NG_WATCH_PC"), NULL, 16); ng_observe(m, watch_pc_observe, &wp); }
    unsigned f = 0;
    int want_vulkan = 0;
#ifdef M0BOY_PC_VULKAN
    {
        const char *ev = getenv("M0BOY_VIDEO");
        want_vulkan = video_arg ? !strcmp(video_arg, "vulkan") : (ev && !strcmp(ev, "vulkan"));
    }
#endif
    ng_scanout(m, !norender && (interactive || picture || want_vulkan));
    NgWavSink wav_sink = {NULL, 0};
    if (wav_arg && !interactive) {
        wav_sink.file = fopen(wav_arg, "wb+");
        if (!wav_sink.file) { perror(wav_arg); ng_destroy(m); ng_roms_free(&rom); return 1; }
        const uint8_t zeros[44] = {0};
        fwrite(zeros, 1, sizeof zeros, wav_sink.file);
        ng_pcm(m, wav_pcm, &wav_sink);
    }
    int ok;
    if (m0_training()) {
        static NgSnapshot boot, state;
        static uint32_t pixels[NG_WIDTH * NG_HEIGHT];
        ng_save(m, &boot);
        while (f < frames) {
            FILE *file = m0_train_frame();
            if (file) {
                if (fread(&state, sizeof state, 1, file) != 1) return 1;
                ng_load(m, &state);
                m0_train_loaded(file);
                /* The explorer's RAM provenance cannot survive untraced writes. */
                if (m0_train_tail_bytes) memset(m0_train_tail, 0, m0_train_tail_bytes);
            } else if (m0_train_over) {
                m0_train_over = 0;
                ng_load(m, &boot);
            }
            NgInputs *in = &ng_state(m)->input;
            in->p1 = m0_train_udlrab();
            in->p2 = 0;
            in->coins = !!(m0_train_pad & 4);
            in->starts = !!(m0_train_pad & 8);
            int draw = m0_train_draw();
            ng_scanout(m, draw);
            if (!host_frame(m)) break;
            ++f;
            if (draw) {
                ng_render(m, pixels);
                m0_train_screen(NG_WIDTH, NG_HEIGHT, pixels);
            }
            FILE *out = m0_scout_due();
            if (out) {
                ng_save(m, &state);
                m0_train_write(&state, sizeof state, out);
                m0_scout_saved(out);
            }
        }
        ok = f == frames;
    } else
#ifdef NEOGEO_HOST_SDL
    if (interactive) ok = play(m, &f, frames, input_trace, video_arg);
    else
#endif
#ifdef M0BOY_PC_VULKAN
    if (!interactive && want_vulkan) {
        PcFrontend pc = {0};
        pc.video = video_arg;
        ok = 1;
        if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_TIMER) == 0 &&
            pc_frontend_open(&pc, "m0boy | Neo Geo MVS", NG_WIDTH, NG_HEIGHT)) {
            if (pc.vk && neogeo_capture_init(&ng_capture, m) &&
                m0_vk_compositor(pc.vk, neogeo_lspc_spirv, sizeof neogeo_lspc_spirv, NG_WIDTH, NG_HEIGHT,
                                 ng_capture.memory_size, NG_CAPTURE_REG_WORDS)) {
                neogeo_capture_attach(&ng_capture);
                ng_gpu_on = 1;
            }
            while (f < frames && host_frame(m)) {
                ++f;
                if (ng_gpu_on) {
                    if (pc_frontend_present_gpu(&pc, &ng_capture, NG_WIDTH, NG_HEIGHT)) ng_gpu_last = 1;
                    else { m0_vc_invalidate(&ng_capture); neogeo_capture_detach(); ng_gpu_on = 0; ng_gpu_last = 0; }
                }
            }
            ok = f == frames;
            if (ng_gpu_last && pc.vk && m0_vk_read(pc.vk, ng_gpu_saved)) ng_gpu_saved_ok = 1;
            pc_frontend_close(&pc);
        } else {
            while (f < frames && host_frame(m)) ++f;
            ok = f == frames;
        }
        SDL_Quit();
    } else
#endif
    {
        while (f < frames && host_frame(m)) ++f;
        ok = f == frames;
    }
    if (!ok && getenv("NG_PC_RING")) pc_ring_dump(&ring);
    if (wav_sink.file) {
        write_wav_header(wav_sink.file, wav_sink.frames);
        if (fclose(wav_sink.file)) ok = 0;
    }
    NgMainState c;
    ng_main_state(m, &c);
    const z80_t *z = ng_sound_state(m);
    printf("frames=%u m68k_pc=%06" PRIx32 " z80_pc=%04x m68k_instructions=%" PRIu32
           " cycles=%" PRIu64 " faults=%u,%u state_hash=%016" PRIx64 "\n",
           f, c.pc, z->pc, c.instructions, ng_state(m)->cycle, c.fault, z->fault,
           ng_state_hash(m));
    uint64_t code[4];
    ng_code_stats(m, code);
    if (code[0] + code[1] + code[2] + code[3])
        printf("native: m68k %" PRIu64 " compiled / %" PRIu64 " interpreted, z80 %" PRIu64 " compiled / %" PRIu64 " interpreted\n",
               code[0], code[1], code[2], code[3]);
    if (ng_wait_skipped(m))
        printf("wait loops: m68k %" PRIu64 " instructions skipped\n", ng_wait_skipped(m));
    ok = ok && (!picture || write_picture(m, picture));
    if (card_path) {
        FILE *cf = fopen(card_path, "wb");
        const int stored = cf && fwrite(card, 1, sizeof card, cf) == sizeof card;
        if (!cf || fclose(cf) || !stored) { perror(card_path); ok = 0; }
    }
    ng_destroy(m);
    ng_roms_free(&rom);
    return ok ? 0 : 1;
usage:
    fprintf(stderr, "usage: neogeo_host cart.zip neogeo.zip [--bios-entry NAME] [--boot-profile FILE]\n"
                    "  [--bios-key NAME] [--bios-hle[=VARIANT]] [--bios-freeze FILE] [--bios-check FRAMES]\n"
                    "  BIOS is optional with --bios-hle: the boot state is computed in C\n"
                    "  [--check-profile FILE] [--check-blob] [--check-armed] [--live-run FRAMES]\n"
                    "  [--rtc ISO|SECONDS|system] [--play [--input-trace]] [--frames N] [--ppm FILE] [--wav FILE]\n"
                    "  [--interp] [--no-render] [--no-audio] [--video sdl|vulkan] [--card FILE]\n");
    return 2;
}
