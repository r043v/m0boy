/* The scout of a Saturn game: the recompiled code without window, sound output, Vulkan nor saves, for an explorer that
 * wants the code it has not seen.  It plays states with a random pad as fast as it can and sends what it finds down
 * M0_SCOUT_FD (m0_partial_cov.h).  Environment: M0_SCOUT_ROM the disc, M0_SCOUT_BIOS a BIOS image (else the HLE),
 * M0_SCOUT_CART=1 the 4 MB cartridge, and M0_TRAIN_* / M0_SCOUT_SECS (m0_train.h). */
#include "saturn.h"
#include "saturn_image.h"
#include "saturn_vdp.h"
#include "saturn_hle.h"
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

    static SaturnState *kept[KEPT];
    unsigned long seen = 0;
    unsigned used = 0, turn = 0, sent = 0;
    unsigned drawing = 8;   /* frames drawn before a picture is sent: the draw and display buffers both */
    time_t last = time(NULL), shown = 0;
    kept[used++] = malloc(sizeof(SaturnState));   /* the boot: always one of the starting points */
    if (!kept[0]) return 2;
    memcpy(kept[0], &s->state, sizeof s->state);
    for (;;) {
        FILE *f = m0_train_frame();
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
