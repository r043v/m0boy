/* The built game as deepeel's scout (m0_train.h): it plays a movie, or random
   buttons from the states deepeel gives, and sends the code and states it finds. */
#ifndef M0_GBA_SCOUT_H
#define M0_GBA_SCOUT_H
#include "gba_core.h"
#include "../../common/runtime/m0_train.h"
#include <stddef.h>

#define GBA_COV_HEADER "base 08000000\n"

/* deepeel's state (its src/mach/gba_machine.c): the machine up to the samples
   waiting for the host, one number per page of memory, then each page once, in
   the order of its first use. Page 0 is empty and not written. The last pages
   are deepeel's own (which code of the cartridge the RAM holds): kept as is. */
enum {
    GBA_PAGE = 1024,
    GBA_STATE_HEAD = offsetof(GbaBus, audio.out),
    GBA_STATE_PAGES = (offsetof(GbaBus, pixels) - offsetof(GbaBus, ewram)) / GBA_PAGE,
    GBA_STATE_FROM = (0x48000 / 256 * 4 + GBA_PAGE - 1) / GBA_PAGE,
    GBA_STATE_ALL = GBA_STATE_PAGES + GBA_STATE_FROM,
    GBA_STATE_MAX = GBA_STATE_HEAD + GBA_STATE_ALL * 4 + GBA_STATE_PAGES * GBA_PAGE
};

static uint8_t *scout_page(GbaBus *g, unsigned i)
{
    return i < GBA_STATE_PAGES ? (uint8_t *)g + offsetof(GbaBus, ewram) + (size_t)i * GBA_PAGE
                               : m0_train_tail + (size_t)(i - GBA_STATE_PAGES) * GBA_PAGE;
}

static int scout_load(GbaBus *g, FILE *f)
{
    const uint8_t *bios = g->bios, *rom = g->rom; /* those of the file are another program's */
    uint32_t id[GBA_STATE_ALL];
    int ok = fread(g, GBA_STATE_HEAD, 1, f) == 1 && fread(id, sizeof id, 1, f) == 1;
    for (unsigned i = 0; ok && i < GBA_STATE_ALL; ++i) {
        unsigned first = 0;
        while (id[first] != id[i]) ++first;
        if (!id[i]) memset(scout_page(g, i), 0, GBA_PAGE);
        else if (first < i) memcpy(scout_page(g, i), scout_page(g, first), GBA_PAGE);
        else ok = fread(scout_page(g, i), GBA_PAGE, 1, f) == 1;
    }
    ok = ok && fgetc(f) == EOF;
    g->bios = bios;
    g->rom = rom;
    g->audio.count = 0;
    fclose(f);
    return ok;
}

/* All but deepeel's pages, which m0_train_tail holds. */
static size_t scout_save(GbaBus *g, uint8_t *out)
{
    static const uint8_t empty[GBA_PAGE];
    uint32_t id[GBA_STATE_ALL];
    uint8_t *at = out + GBA_STATE_HEAD + sizeof id;
    memcpy(out, g, GBA_STATE_HEAD);
    for (unsigned i = 0; i < GBA_STATE_ALL; ++i) {
        id[i] = i + 1;
        if (i >= GBA_STATE_PAGES) continue;
        if (!memcmp(scout_page(g, i), empty, GBA_PAGE)) id[i] = 0;
        else {
            memcpy(at, scout_page(g, i), GBA_PAGE);
            at += GBA_PAGE;
        }
    }
    memcpy(out + GBA_STATE_HEAD, id, sizeof id);
    return (size_t)(at - out);
}

static void scout_found(const GbaCode *code, uint32_t at, unsigned thumb)
{
    char line[64];
    gba_code_line(code, at, thumb, line, sizeof line);
    m0_cov_add(at < GBA_CODE_ROM ? 2ul * at : 0xfffffffful, "%s", line);
}

static void scout_screen(const GbaBus *g, uint64_t frame)
{
    static uint32_t picture[160 * 240];
    struct { uint32_t width, height; uint64_t frame; uint32_t zero[1]; } head = {240, 160, frame, {0}};
    for (unsigned i = 0; i < 160 * 240; ++i) {
        uint32_t c = g->pixels[i / 240][i % 240], r = c & 31, v = c >> 5 & 31, b = c >> 10 & 31;
        picture[i] = 0xff000000u | (r << 3 | r >> 2) << 16 | (v << 3 | v >> 2) << 8 | b << 3 | b >> 2;
    }
    m0_scout_send('F', &head, 20, picture, sizeof picture);
}

/* Plays `movie` once, or without one what m0_train.h asks for (it ends the
   program itself). M0_SCOUT_EVERY: frames between two states of a movie. */
static int gba_scout(GbaBus *g, GbaCode *code, const uint8_t *movie, size_t movie_size)
{
    const char *text = getenv("M0_SCOUT_EVERY");
    const unsigned long every = text ? strtoul(text, NULL, 10) : 1500;
    uint8_t *state = malloc(GBA_STATE_MAX), last = 0;
    uint32_t seed = 1, shoulders = 0;
    m0_train_tail = calloc(GBA_STATE_FROM, GBA_PAGE);
    if (!state || !m0_train_tail) return 0;
    m0_train_tail_bytes = m0_train_tail_room = GBA_STATE_FROM * GBA_PAGE;
    for (unsigned long frame = 0; !movie || 2 * frame + 1 < movie_size; ++frame) {
        FILE *f = movie ? NULL : m0_train_frame();
        if (f && !scout_load(g, f)) {
            fprintf(stderr, "scout: this state is not one of this version\n");
            return 0;
        }
        if (movie) gba_keys(g, (movie[2 * frame] | movie[2 * frame + 1] << 8) & 1023);
        else {
            if (m0_train_pad != last) { /* R and L, one time in four */
                last = m0_train_pad;
                seed = seed * 1103515245u + 12345u + last;
                shoulders = seed >> 16 & 3 ? 0 : (seed >> 18 & 3) << 8;
            }
            gba_keys(g, m0_train_pad | shoulders);
        }
#ifndef M0_GBA_AOT
        while (!(g->attention & GBA_VBLANK)) {
            gba_code_add(code, g);
            gba_step(g);
        }
#endif
        (void)code;
        gba_run_frame(g);
        g->audio.count = 0;
        if (m0_scout_fd() < 0) continue;
        if (!(frame & 31)) scout_screen(g, g->frames);
        if (movie) {
            if (every && frame % every == every - 1)
                m0_scout_send('S', state, scout_save(g, state), m0_train_tail, m0_train_tail_bytes);
        } else if ((f = m0_scout_due())) {
            fwrite(state, 1, scout_save(g, state), f);
            m0_scout_saved(f);
        }
    }
    free(state);
    return 1;
}
#endif
