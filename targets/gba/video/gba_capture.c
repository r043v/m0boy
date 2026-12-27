#include "gba_capture.h"

#include <string.h>
#include <stdlib.h>

#if !defined(GBA_VIDEO_CAPTURE)
#error "gba_capture needs the runtime built with GBA_VIDEO_CAPTURE=1"
#endif

static M0VCapture *active;
static GbaBus *active_bus;
/* DMA can cross several VBlanks before the host regains control. Rotate
   buffers at the LCD boundary and reuse them after synchronous presentation. */
typedef struct Frame {
    M0VCapture image;
    struct Frame *next;
} Frame;
static Frame *first, *last, *spare;
static int exhausted;

static void seal(GbaBus *bus)
{
    if (active_bus && bus != active_bus) return;
    if (exhausted) return;
    Frame *f = spare;
    if (f) spare = f->next;
    else {
        f = malloc(sizeof *f);
        if (!f || !gba_capture_init(&f->image)) {
            free(f);
            exhausted = active->failed = 1;
            return;
        }
    }
    M0VCapture next = f->image;
    f->image = *active;
    *active = next;
    m0_vc_reset(active);
    active->full = f->image.failed;
    f->next = NULL;
    if (last) last->next = f;
    else first = f;
    last = f;
}

M0VCapture *gba_capture_take(void)
{
    Frame *f = first;
    if (!f) return NULL;
    first = f->next;
    if (!first) last = NULL;
    f->next = spare;
    spare = f;
    return &f->image;
}


int gba_capture_init(M0VCapture *capture)
{
    return m0_vc_init(capture, GBA_CAPTURE_HEIGHT, GBA_CAPTURE_REG_WORDS, GBA_CAPTURE_MEMORY);
}

void gba_capture_line(M0VCapture *capture, const GbaBus *g, unsigned y)
{
    uint32_t *regs = m0_vc_line(capture, y);
    regs[GBA_REG_DISPCNT] = g->dispcnt;
    regs[GBA_REG_GREEN_SWAP] = g->green_swap;
    for (unsigned bg = 0; bg < 4; ++bg) regs[GBA_REG_BGCNT + bg] = g->io[(0x08 + 2 * bg) / 2];
    for (unsigned i = 0; i < 8; ++i) regs[GBA_REG_HOFS + i] = g->io[(0x10 + 2 * i) / 2];
    regs[GBA_REG_ORIGIN + 0] = (uint32_t)g->affine[0][0];
    regs[GBA_REG_ORIGIN + 1] = (uint32_t)g->affine[0][1];
    regs[GBA_REG_ORIGIN + 2] = (uint32_t)g->affine[1][0];
    regs[GBA_REG_ORIGIN + 3] = (uint32_t)g->affine[1][1];
    for (unsigned bg = 0; bg < 2; ++bg)
        for (unsigned i = 0; i < 4; ++i)
            regs[GBA_REG_AFFINE + 4 * bg + i] = g->io[(0x20 + 16 * bg + 2 * i) / 2];
    regs[GBA_REG_MOSAIC_LINE_BG] = g->mosaic_line[0];
    regs[GBA_REG_MOSAIC_LINE_OBJ] = g->mosaic_line[1];
    regs[GBA_REG_MOSAIC] = g->io[0x4c / 2];
    regs[GBA_REG_WININ] = g->io[0x48 / 2];
    regs[GBA_REG_WINOUT] = g->io[0x4a / 2];
    regs[GBA_REG_WIN0H] = g->io[0x40 / 2];
    regs[GBA_REG_WIN1H] = g->io[0x42 / 2];
    regs[GBA_REG_WINDOW_ON0] = g->window_on[0];
    regs[GBA_REG_WINDOW_ON1] = g->window_on[1];
    regs[GBA_REG_BLDCNT] = g->io[0x50 / 2];
    regs[GBA_REG_BLDALPHA] = g->io[0x52 / 2];
    regs[GBA_REG_BLDY] = g->io[0x54 / 2];
    m0_vc_dirty(capture, y, GBA_CAPTURE_VRAM, g->vram, sizeof g->vram, gba_vram_dirty);
    m0_vc_dirty(capture, y, GBA_CAPTURE_PALETTE, g->palette, sizeof g->palette, gba_palette_dirty);
    m0_vc_dirty(capture, y, GBA_CAPTURE_OAM, g->oam, sizeof g->oam, gba_oam_dirty);
    m0_vc_line_done(capture);
}

static void runtime_line(GbaBus *g, unsigned y)
{
    if (active && (!active_bus || g == active_bus)) gba_capture_line(active, g, y);
}

void gba_capture_attach(M0VCapture *capture)
{
    active = capture;
    active_bus = NULL;
    gba_video_end_hook = seal;
    gba_video_capture_hook = runtime_line;
}

void gba_capture_attach_bus(GbaBus *bus, M0VCapture *capture)
{
    active = capture;
    active_bus = bus;
    gba_video_end_hook = seal;
    gba_video_capture_hook = runtime_line;
}

void gba_capture_detach(void)
{
    active_bus = NULL;
    gba_video_end_hook = NULL;
    while (gba_capture_take()) {}
    while (spare) {
        Frame *f = spare;
        spare = f->next;
        m0_vc_close(&f->image);
        free(f);
    }
    exhausted = 0;
    active = NULL;
    gba_video_capture_hook = NULL;
}
