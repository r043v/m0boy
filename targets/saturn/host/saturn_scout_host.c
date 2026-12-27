/* The scout of a Saturn game: the recompiled code without window, sound output, Vulkan nor saves, for an explorer that
 * wants the code it has not seen.  It plays states with a random pad as fast as it can and sends what it finds down
 * M0_SCOUT_FD (m0_partial_cov.h).  Environment: M0_SCOUT_ROM the disc, M0_SCOUT_BIOS a BIOS image (else the HLE),
 * M0_SCOUT_CART=1 the 4 MB cartridge, and M0_TRAIN_* / M0_SCOUT_SECS (m0_train.h).  M0_SCOUT_PADS names a film
 * instead, 8 bytes per frame as saturn_host --pads takes it: it is played once, to its end; the SATURN_TICK_*
 * variables give its pads by game time (saturn_ticks.h). */
#include "saturn.h"
#include "saturn_image.h"
#include "saturn_vdp.h"
#include "saturn_hle.h"
#include "saturn_ticks.h"
#include "saturn_desync.h"
#include "saturn_port.h"
#include "m0_train.h"

enum { KEPT = 8, SENT = 16 };   /* states kept to start again from, states sent in a run */

static uint32_t random_state = 0x9e3779b9u;
static uint32_t random_next(void)
{
    random_state ^= random_state << 13; random_state ^= random_state >> 17; random_state ^= random_state << 5;
    return random_state;
}

static uint16_t pad_of(uint8_t train)   /* m0_train_pad to the bits of SaturnState.pad */
{
    static const uint8_t bit[8] = { 4, 5, 6, 7, 3, 2, 0, 1 };
    uint16_t pad = 0;
    for (unsigned i = 0; i < 8; i++) if (train >> i & 1) pad |= (uint16_t)(1u << bit[i]);
    if ((pad & 3u) == 3u) pad &= (uint16_t)~2u;
    if ((pad & 12u) == 12u) pad &= (uint16_t)~8u;
    return pad;
}

static void send_screen(const Saturn *s)
{
    static uint32_t argb[704 * 512];
    unsigned w = 0, h = 0;
    if (saturn_render(s, argb, &w, &h) || !w || !h) return;   /* 0: drawn; -1: the display is off, the last picture stays */
    struct { uint32_t w, h; uint64_t frame; uint32_t zero; } __attribute__((packed)) head = { w, h, s->state.frame, 0 };
    m0_scout_send('F', &head, sizeof head, argb, (size_t)w * h * 4);
}

static void format_backup(Saturn *s)   /* what the BIOS leaves in an empty internal backup RAM (saturn_host.c) */
{
    static const char tag[17] = "BackUpRam Format";
    for (unsigned i = 0; i < sizeof s->state.backup; i += 2) { s->state.backup[i] = 0xff; s->state.backup[i + 1] = 0; }
    for (unsigned i = 0; i < 64; i++) s->state.backup[i * 2 + 1] = (uint8_t)tag[i & 15];
}

/* The whole film, then the program ends: 0 when the last frame was played. */
/* A fork of the scout (saturn_port_core.h) runs the rest of its frame and FORK_FRAMES more, and ends there: it
 * sends what it met and nothing else (no picture, no state), and takes nothing the parent reads. */
#if !defined(_WIN32) && !defined(SATURN_FAITHFUL)
enum { FORK_FRAMES = 2 };
static void fork_frame(int stopped)
{
    static unsigned frames;
    if (port_fork_depth && (stopped || frames++ >= FORK_FRAMES)) _exit(0);
}
#define IN_FORK port_fork_depth
#else
#define fork_frame(stopped) ((void)0)
#define IN_FORK 0
#endif

static int play_film(Saturn *s, const char *path)
{
    FILE *f = fopen(path, "rb");
    Ticks ticks;
    if (!f) { perror(path); return 2; }
    if (!ticks_open(&ticks, s)) { fprintf(stderr, "scout: SATURN_TICK_*: no time or scene address, or unreadable file\n"); return 2; }
    SaturnDesync desync;
    if (!saturn_desync_open(&desync)) { perror("scout: DEEPEEL_REF_PIPE"); return 2; }
    uint8_t record[8], head[64];
    uint32_t steps = 0;
    unsigned long frames = 0;
    unsigned drawing = 8, sent = 0;
    int stopped = 0;
    time_t shown = 0;
    while (fread(record, 1, sizeof record, f) == sizeof record) {
#ifndef SATURN_FAITHFUL
        s->vdp1_blind = !drawing;
#endif
        if (!ticks_frame(&ticks, s, record, &steps)) { fork_frame(1); stopped = 1; break; }
        fork_frame(0);
        if (IN_FORK) continue;
        if (!saturn_desync_frame(&desync, s, ticks.pads ? ticks.given + 1 : (uint32_t)s->state.frame)) { fprintf(stderr, "scout: the desync reader left\n"); break; }
        const time_t now = time(NULL);
        if (now != shown && !drawing) { shown = now; drawing = 8; }
        else if (drawing && !--drawing) send_screen(s);
        /* places of the film the explorer can fork from */
        if (++frames % 4096 == 0 && sent < SENT) {
            sent++;
            const unsigned n = saturn_scout_head(s, head);
            m0_scout_send('S', head, n, &s->state, sizeof s->state);
        }
    }
    fclose(f);
    saturn_desync_close(&desync);
    ticks_close(&ticks);
    fprintf(stderr, "scout: film %s, %lu frames\n", stopped ? "stopped by the machine" : "played", frames);
    return stopped;
}

int main(int argc, char **argv)
{
#ifndef SATURN_FAITHFUL
    setenv("SATURN_SND_SLICE", "256", 0);   /* the sound CPU may lag 23 us: a quarter of the device ticks */
#endif
    const char *disc = argc > 1 ? argv[1] : getenv("M0_SCOUT_ROM"), *bios = getenv("M0_SCOUT_BIOS");
    const char *seed = getenv("M0_TRAIN_SEED"), *cart = getenv("M0_SCOUT_CART");
    char error[256];
    static SaturnImage image;
    if (!disc) { fprintf(stderr, "usage: saturn_scout IMAGE (or M0_SCOUT_ROM)\n"); return 2; }
    if (!saturn_image_open(&image, disc, 0, 0, error, sizeof error)) { fprintf(stderr, "%s\n", error); return 2; }
    image.cart_ram_enabled = cart && *cart == '1';
    Saturn *s = calloc(1, sizeof *s);
    if (s && bios && *bios) {
        FILE *f = fopen(bios, "rb");
        uint8_t *data = f ? malloc(0x80000) : NULL;
        s->bios_size = data ? (uint32_t)fread(data, 1, 0x80000, f) : 0;
        s->bios = data;
        if (f) fclose(f);
        if (!s->bios_size) { fprintf(stderr, "cannot read BIOS %s\n", bios); return 2; }
    }
    if (!s || !saturn_boot(s, &image)) { fprintf(stderr, "cannot initialize Saturn\n"); return 2; }
    format_backup(s);
    if (s->bios) s->state.smpc_time_set = 1;
    else {
        const char *chosen = NULL;
        int warning = 0;
        if (!saturn_hle_boot(s, &image, saturn_hle_select_profile(&image, NULL, &chosen, &warning))) { fprintf(stderr, "saturn_hle: boot failed\n"); return 2; }
    }
    if (seed) random_state ^= (uint32_t)strtoul(seed, NULL, 10) * 2654435761u;
    if (!random_state) random_state = 1;
    m0_cov_on("# deepeel saturn coverage v1: bank offset flags hits @address ~context\n");

#if !defined(_WIN32) && !defined(SATURN_FAITHFUL)
    const char *forks = getenv("M0_FORKS");
    if (forks && atoi(forks) > 0) saturn_port_fork_start((unsigned)atoi(forks));
#endif
    const char *film = getenv("M0_SCOUT_PADS");
    if (film && *film) return play_film(s, film);

    static SaturnState *kept[KEPT];
    unsigned long seen = 0;
    unsigned used = 0, turn = 0, sent = 0;
    unsigned drawing = 8;   /* frames drawn before a picture is sent: the draw and display buffers both */
    time_t last = time(NULL), shown = 0;
    kept[used++] = malloc(sizeof(SaturnState));   /* the boot: always one of the starting points */
    if (!kept[0]) return 2;
    memcpy(kept[0], &s->state, sizeof s->state);
    for (;;) {
        FILE *f = IN_FORK ? NULL : m0_train_frame();
        int again = m0_train_over;
        m0_train_over = 0;
        if (f) {
            again = random_next() % 4 == 0 && used > 1;   /* its own finds take part too */
            if (!again && !saturn_scout_load(s, f)) { fprintf(stderr, "scout: a state of another build is left out\n"); again = 1; }
            fclose(f);
        }
        s->state.pad[0] = pad_of(m0_train_pad);
#ifndef SATURN_FAITHFUL
        s->vdp1_blind = !drawing;   /* one picture a second is sent: the others are not drawn */
#endif
        if (!again) again = saturn_run(s, UINT32_MAX, s->state.frame + 1) != UINT32_MAX;   /* a dead end */
        fork_frame(again);
        if (IN_FORK) continue;
        if (again) saturn_scout_take(s, kept[random_next() % used]);
        const time_t now = time(NULL);
        if (now != shown && !drawing) { shown = now; drawing = 8; }
        else if (drawing && !--drawing) send_screen(s);
        if (m0_cov_found == seen || now - last < 2 || again) continue;
        /* new code within the last seconds: a place to come back to */
        seen = m0_cov_found;
        last = now;
        uint8_t head[64];
        const unsigned n = saturn_scout_head(s, head);
        if (sent < SENT) { sent++; m0_scout_send('S', head, n, &s->state, sizeof s->state); }
        const unsigned at = used < KEPT ? used : 1 + turn++ % (KEPT - 1);
        if (!kept[at] && !(kept[at] = malloc(sizeof(SaturnState)))) continue;
        if (at == used) used++;
        memcpy(kept[at], &s->state, sizeof s->state);
    }
}
