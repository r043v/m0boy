#include "neogeo_capture.h"

#include <string.h>

#if !defined(NG_VIDEO_CAPTURE)
#error "neogeo_capture needs the runtime built with NG_VIDEO_CAPTURE=1"
#endif

static M0VCapture *active;
static NgRoms roms;
static uint32_t s_off, sfix_off, lo_off, c_off;
static uint32_t s_size, sfix_size, lo_size, c_size;
static uint8_t listbuf[196];
static uint8_t tailbuf[4];

static uint32_t region(uint32_t *off, uint32_t *size, const NgRom *rom)
{
    const uint32_t base = *off;
    *size = rom->size;
    *off += ((rom->size + 255u) >> 8) * 256u;
    return base;
}

int neogeo_capture_init(M0VCapture *capture, const NgMachine *m)
{
    ng_cart_roms(m, &roms);
    uint32_t off = NG_CAPTURE_LIST + 224u * 196u;
    off = (off + 255u) & ~255u;
    s_off = region(&off, &s_size, &roms.s);
    sfix_off = region(&off, &sfix_size, &roms.sfix);
    lo_off = region(&off, &lo_size, &roms.lo);
    c_off = region(&off, &c_size, &roms.c);
    return m0_vc_init(capture, 224, NG_CAPTURE_REG_WORDS, off);
}

static void copy_rom(M0VCapture *capture, unsigned row, uint32_t dst, const NgRom *rom)
{
    if (!rom->size || !rom->bytes) return;
    const uint32_t aligned = rom->size & ~3u;
    if (aligned) m0_vc_compare(capture, row, dst, rom->bytes, aligned);
    if (rom->size & 3u) {
        memset(tailbuf, 0, sizeof tailbuf);
        memcpy(tailbuf, rom->bytes + aligned, rom->size & 3u);
        m0_vc_compare(capture, row, dst + aligned, tailbuf, 4u);
    }
}

void neogeo_capture_line(M0VCapture *capture, NgMachine *m, unsigned line)
{
    const NgState *s = ng_state(m);
    const unsigned row = line - 16u;
    uint32_t *regs = m0_vc_line(capture, row);
    regs[0] = s->sys;
    regs[1] = s->vmode;
    regs[2] = s->anim;
    regs[3] = s_off; regs[4] = s_size;
    regs[5] = sfix_off; regs[6] = sfix_size;
    regs[7] = lo_off; regs[8] = lo_size;
    regs[9] = c_off; regs[10] = c_size;
    if (capture->full) {
        copy_rom(capture, row, s_off, &roms.s);
        copy_rom(capture, row, sfix_off, &roms.sfix);
        copy_rom(capture, row, lo_off, &roms.lo);
        copy_rom(capture, row, c_off, &roms.c);
    }
    m0_vc_dirty(capture, row, NG_CAPTURE_VRAM, (const uint8_t *)s->vram, sizeof s->vram, ng_vram_dirty);
    m0_vc_dirty(capture, row, NG_CAPTURE_PALETTE, (const uint8_t *)s->palette, sizeof s->palette, ng_pal_dirty);
    if (row == 0)
        m0_vc_compare(capture, row, NG_CAPTURE_DAC, ng_dac_table(m), 128u);
    const unsigned lb = (line & 1u) ? 0x8680u : 0x8600u;
    /* as paint_sprites bounds the list: one entry past the last non-zero one */
    unsigned count = 96u;
    while (count && !s->vram[lb + count - 1u]) --count;
    regs[11] = count < 96u ? count + 1u : count;
    memcpy(listbuf, &s->vram[lb], 194u);
    listbuf[194] = 0; listbuf[195] = 0;
    m0_vc_compare(capture, row, NG_CAPTURE_LIST + row * 196u, listbuf, 196u);
    m0_vc_line_done(capture);
}

static void runtime_line(NgMachine *m, unsigned line)
{
    if (active) neogeo_capture_line(active, m, line);
}

void neogeo_capture_attach(M0VCapture *capture)
{
    active = capture;
    ng_video_capture_hook = runtime_line;
}

void neogeo_capture_detach(void)
{
    active = NULL;
    ng_video_capture_hook = NULL;
}
