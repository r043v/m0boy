/* The port as a producer of `deepeel desync ingest` (memscan src/core/refpipe.h, stream "DRP1"): the domains the Saturnus
 * reference sends, under the same names and in the Saturn's byte order.
 *
 *   DEEPEEL_REF_PIPE=path       set by the supervisor; a plain file works too
 *   DEEPEEL_DSY_DOMAINS=a,b     only these domains
 *   SATURN_DSY_FIRST/_LAST=N    only these frames
 *
 * With a reference movie (SATURN_TICK_PADS) a record carries the number of the reference's frame it stands for, so that
 * desync compares the same instant of the game: loads are shorter here.  Frames that stand for none ahead are not sent. */
#ifndef SATURN_DESYNC_H
#define SATURN_DESYNC_H
#include "saturn.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { FILE *out; uint32_t last, from, to; const char *only; } SaturnDesync;

static inline int saturn_desync_open(SaturnDesync *d)
{
    memset(d, 0, sizeof *d);
    const char *path = getenv("DEEPEEL_REF_PIPE"), *from = getenv("SATURN_DSY_FIRST"), *to = getenv("SATURN_DSY_LAST");
    if (!path || !*path) return 1;
    d->only = getenv("DEEPEEL_DSY_DOMAINS");
    d->from = from ? (uint32_t)strtoul(from, NULL, 0) : 0;
    d->to = to ? (uint32_t)strtoul(to, NULL, 0) : UINT32_MAX;
#ifdef SIGPIPE
    signal(SIGPIPE, SIG_IGN);     /* a reader that left is a write error */
#endif
    d->out = fopen(path, "wb");
    return d->out && fwrite("DRP1", 4, 1, d->out) == 1;
}

static inline int saturn_desync_wants(const SaturnDesync *d, const char *name)
{
    const size_t n = strlen(name);
    if (!d->only) return 1;
    for (const char *p = d->only; (p = strstr(p, name)); p += n)
        if ((p == d->only || p[-1] == ',') && (!p[n] || p[n] == ',')) return 1;
    return 0;
}

static inline void saturn_desync_u32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; i++) p[i] = (uint8_t)(v >> 8 * i);
}

static inline int saturn_desync_frame(SaturnDesync *d, const Saturn *s, uint32_t frame)
{
    if (!d->out || frame <= d->last || frame < d->from || frame > d->to) return 1;
    const struct { const char *name; const uint8_t *data; uint32_t size; } all[] = {
        {"wram", s->state.wram + 0x100000, 0x100000}, {"lram", s->state.wram, 0x100000},
        {"vram", s->state.vdp2, 0x80000}, {"cram", s->state.cram, 0x1000}, {"vdp1", s->state.vdp1, 0x80000},
        {"sound", s->state.sound, 0x80000}, {"vdp2reg", s->state.vdp2_regs, 0x200},
    };
    uint8_t head[10];
    uint32_t size = 2, count = 0;
    for (unsigned i = 0; i < sizeof all / sizeof *all; i++)
        if (saturn_desync_wants(d, all[i].name)) size += 5 + (uint32_t)strlen(all[i].name) + all[i].size, count++;
    saturn_desync_u32(head, frame);
    saturn_desync_u32(head + 4, size);
    head[8] = (uint8_t)count;
    head[9] = 0;
    fwrite(head, sizeof head, 1, d->out);
    for (unsigned i = 0; i < sizeof all / sizeof *all; i++) {
        if (!saturn_desync_wants(d, all[i].name)) continue;
        const uint8_t length = (uint8_t)strlen(all[i].name);
        uint8_t bytes[4];
        saturn_desync_u32(bytes, all[i].size);
        fwrite(&length, 1, 1, d->out);
        fwrite(all[i].name, length, 1, d->out);
        fwrite(bytes, 4, 1, d->out);
        fwrite(all[i].data, all[i].size, 1, d->out);
    }
    d->last = frame;
    return !ferror(d->out) && !fflush(d->out);
}

static inline void saturn_desync_close(SaturnDesync *d) { if (d->out) fclose(d->out); }
#endif
