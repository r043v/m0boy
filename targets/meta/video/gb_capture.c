#include "gb_capture.h"
#include "gbl.h"
#include "gbl_internal.h"

#include <string.h>

#if !defined(GB_VIDEO_CAPTURE)
#error "gb_capture needs the runtime built with GB_VIDEO_CAPTURE=1"
#endif

static M0VCapture *active;

int gb_capture_init(M0VCapture *capture)
{
    return m0_vc_init(capture, 144, GB_CAPTURE_REG_WORDS, GB_CAPTURE_MEMORY);
}

void gb_capture_line(M0VCapture *capture, unsigned ly, unsigned lcdc, unsigned win_line, unsigned cgb)
{
    uint32_t *regs = m0_vc_line(capture, ly);
    regs[0] = lcdc;
    regs[1] = gbl_io[0x42];
    regs[2] = gbl_io[0x43];
    regs[3] = gbl_io[0x47];
    regs[4] = gbl_io[0x48];
    regs[5] = gbl_io[0x49];
    regs[6] = gbl_io[0x4A];
    regs[7] = gbl_io[0x4B];
    regs[8] = ly;
    regs[9] = win_line;
    regs[10] = cgb ? 1u : 0u;
    m0_vc_dirty(capture, ly, GB_CAPTURE_VRAM, gbl_vram, sizeof gbl_vram, gb_video_dirty);
    m0_vc_compare(capture, ly, GB_CAPTURE_OAM, gbl_oam, sizeof gbl_oam);
#if GBL_CGB
    if (cgb) {
        m0_vc_compare(capture, ly, GB_CAPTURE_PALETTE, &gbl_cgb_pal[0][0], sizeof gbl_cgb_pal);
    } else
#endif
    {
        m0_vc_compare(capture, ly, GB_CAPTURE_PALETTE, (const uint8_t *)gbl_lcd_palette, sizeof gbl_lcd_palette);
    }
    m0_vc_line_done(capture);
}

static int runtime_line(uint8_t ly, uint8_t lcdc, uint8_t win_line, uint8_t cgb)
{
    if (active) gb_capture_line(active, ly, lcdc, win_line, cgb);
    return 1;
}

void gb_capture_attach(M0VCapture *capture)
{
    active = capture;
    gbl_video_capture_hook = runtime_line;
}

void gb_capture_detach(void)
{
    active = NULL;
    gbl_video_capture_hook = NULL;
}
