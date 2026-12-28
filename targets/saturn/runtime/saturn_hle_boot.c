#include "saturn_hle_internal.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static const SaturnHleProfileDesc *profile_or_default(SaturnBiosProfile profile)
{
    return saturn_hle_profile_descriptor(profile);
}

/* Copy the disc system header fields the BIOS keeps in its work area. */
static void seed_header_fields(Saturn *s, const SaturnImage *image)
{
    if (!image || !image->disc || !image->sector_size ||
        image->disc_size < (size_t)image->sector_header + 0x100) return;
    const uint8_t *header = image->disc + image->sector_header;
    for (unsigned i = 0; i < 4; i++) saturn_poke(s, SATURN_WRAM_H + 0x2a0u + i, header[0xe0u + i]);
    for (unsigned i = 0; i < 4; i++) saturn_poke(s, SATURN_WRAM_H + 0x2b0u + i, header[0xf0u + i]);
    saturn_hle_write32(s, SATURN_WRAM_H + 0x290u, 3);   /* the program comes from the disc, not from a cartridge */
}

static uint32_t work_word(const Saturn *s, uint32_t offset)
{
    return saturn_hle_read32(s, SATURN_WRAM_H + offset);
}

static void fix_preamble(Saturn *s, const SaturnImage *image)
{
    if (!image || image->entry != 0x06002e00) return;
    if (work_word(s, 0x2d7c) == 0xd10d200au && work_word(s, 0x2d80) == 0x6212211au &&
        work_word(s, 0x2d84) == 0x22288900u) {
        saturn_hle_write32(s, 0x06002d7c, 0x06000d00u);
        saturn_hle_write32(s, 0x06002d80, 0);
        saturn_hle_write32(s, 0x06002d84, 0);
    }
}

/* ------------------------------------------------------------------------- *
 * Generated full-boot screens (no BIOS artwork bytes are embedded).
 * The VDP2 NBG0 is an RGB555 bitmap at VRAM 0: a procedural intro with a
 * scrolling ringed body, then a generated security notice with a progress
 * bar.  Both phases are declarative profile frame counts and restore the
 * VDP2 register image at the guest hand-off.
 * ------------------------------------------------------------------------- */
#define BOOT_SCREEN_PITCH 512u
#define BOOT_SCREEN_H 224u

/* Generated 5x7 uppercase font, authored for the HLE boot notice. */
static const uint8_t boot_font[26][7] = {
    {0x0e,0x11,0x11,0x1f,0x11,0x11,0x11}, {0x1e,0x11,0x11,0x1e,0x11,0x11,0x1e},
    {0x0f,0x10,0x10,0x10,0x10,0x10,0x0f}, {0x1e,0x11,0x11,0x11,0x11,0x11,0x1e},
    {0x1f,0x10,0x10,0x1e,0x10,0x10,0x1f}, {0x1f,0x10,0x10,0x1e,0x10,0x10,0x10},
    {0x0f,0x10,0x10,0x13,0x11,0x11,0x0f}, {0x11,0x11,0x11,0x1f,0x11,0x11,0x11},
    {0x1f,0x04,0x04,0x04,0x04,0x04,0x1f}, {0x07,0x02,0x02,0x02,0x02,0x12,0x0c},
    {0x11,0x12,0x14,0x18,0x14,0x12,0x11}, {0x10,0x10,0x10,0x10,0x10,0x10,0x1f},
    {0x11,0x1b,0x15,0x15,0x11,0x11,0x11}, {0x11,0x19,0x15,0x13,0x11,0x11,0x11},
    {0x0e,0x11,0x11,0x11,0x11,0x11,0x0e}, {0x1e,0x11,0x11,0x1e,0x10,0x10,0x10},
    {0x0e,0x11,0x11,0x11,0x15,0x12,0x0d}, {0x1e,0x11,0x11,0x1e,0x14,0x12,0x11},
    {0x0f,0x10,0x10,0x0e,0x01,0x01,0x1e}, {0x1f,0x04,0x04,0x04,0x04,0x04,0x04},
    {0x11,0x11,0x11,0x11,0x11,0x11,0x0e}, {0x11,0x11,0x11,0x11,0x11,0x0a,0x04},
    {0x11,0x11,0x11,0x15,0x15,0x1b,0x11}, {0x11,0x11,0x0a,0x04,0x0a,0x11,0x11},
    {0x11,0x11,0x0a,0x04,0x04,0x04,0x04}, {0x1f,0x01,0x02,0x04,0x08,0x10,0x1f},
};

/* Same hand for the digits and the marks a licence notice can hold. */
static const struct { char c; uint8_t rows[7]; } boot_marks[] = {
    {'0',{0x0e,0x11,0x13,0x15,0x19,0x11,0x0e}}, {'1',{0x04,0x0c,0x04,0x04,0x04,0x04,0x0e}},
    {'2',{0x0e,0x11,0x01,0x06,0x08,0x10,0x1f}}, {'3',{0x1e,0x01,0x01,0x0e,0x01,0x01,0x1e}},
    {'4',{0x02,0x06,0x0a,0x12,0x1f,0x02,0x02}}, {'5',{0x1f,0x10,0x1e,0x01,0x01,0x11,0x0e}},
    {'6',{0x0e,0x10,0x10,0x1e,0x11,0x11,0x0e}}, {'7',{0x1f,0x01,0x02,0x04,0x04,0x08,0x08}},
    {'8',{0x0e,0x11,0x11,0x0e,0x11,0x11,0x0e}}, {'9',{0x0e,0x11,0x11,0x0f,0x01,0x01,0x0e}},
    {'.',{0,0,0,0,0,0x0c,0x0c}}, {',',{0,0,0,0,0x0c,0x04,0x08}}, {'-',{0,0,0,0x1f,0,0,0}},
    {'(',{0x02,0x04,0x08,0x08,0x08,0x04,0x02}}, {')',{0x08,0x04,0x02,0x02,0x02,0x04,0x08}},
    {'\'',{0x04,0x04,0x08,0,0,0,0}}, {':',{0,0x0c,0x0c,0,0x0c,0x0c,0}},
    {'/',{0x01,0x01,0x02,0x04,0x08,0x10,0x10}}, {'!',{0x04,0x04,0x04,0x04,0x04,0,0x04}},
    {'&',{0x0c,0x12,0x14,0x08,0x15,0x12,0x0d}},
};

/* Row 0..15 of the 8 x 16 shape of a character: the 5 x 7 one, twice as tall. */
uint8_t saturn_hle_glyph_row(unsigned c, unsigned row)
{
    const uint8_t *rows = NULL;
    if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
    if (c >= 'A' && c <= 'Z') rows = boot_font[c - 'A'];
    for (unsigned i = 0; !rows && i < sizeof boot_marks / sizeof boot_marks[0]; i++)
        if ((unsigned char)boot_marks[i].c == c) rows = boot_marks[i].rows;
    return rows && row >= 1 && row < 15 ? (uint8_t)(rows[(row - 1) >> 1] << 2) : 0;
}

static uint16_t boot_rgb(unsigned r, unsigned g, unsigned b)
{
    return (uint16_t)(0x8000u | (r & 31u) | ((g & 31u) << 5) | ((b & 31u) << 10));
}

static void boot_reg(Saturn *s, unsigned offset, uint16_t value)
{
    saturn_poke(s, SATURN_VDP2_REGS + offset, (uint8_t)(value >> 8));
    saturn_poke(s, SATURN_VDP2_REGS + offset + 1u, (uint8_t)value);
}

static void boot_pixel(Saturn *s, unsigned x, unsigned y, uint16_t color)
{
    if (x >= BOOT_SCREEN_PITCH || y >= BOOT_SCREEN_H) return;
    const uint32_t at = SATURN_VDP2 + (y * BOOT_SCREEN_PITCH + x) * 2u;
    saturn_poke(s, at, (uint8_t)(color >> 8));
    saturn_poke(s, at + 1u, (uint8_t)color);
}

static void boot_fill(Saturn *s, uint16_t color)
{
    for (unsigned y = 0; y < BOOT_SCREEN_H; y++)
        for (unsigned x = 0; x < BOOT_SCREEN_PITCH; x++)
            boot_pixel(s, x, y, color);
}

static void boot_text(Saturn *s, const char *text, unsigned y, unsigned scale, uint16_t color)
{
    const unsigned n = (unsigned)strlen(text);
    if (!n) return;
    const unsigned width = n * 6u * scale - scale;
    unsigned x0 = width < 320u ? (320u - width) / 2u : 0u;
    for (unsigned i = 0; i < n; i++) {
        const char c = text[i];
        if (c >= 'A' && c <= 'Z') {
            const uint8_t *glyph = boot_font[c - 'A'];
            for (unsigned row = 0; row < 7; row++)
                for (unsigned col = 0; col < 5; col++)
                    if (glyph[row] & (1u << (4u - col)))
                        for (unsigned dy = 0; dy < scale; dy++)
                            for (unsigned dx = 0; dx < scale; dx++)
                                boot_pixel(s, x0 + col * scale + dx, y + row * scale + dy, color);
        }
        x0 += 6u * scale;
    }
}

static void boot_screen_enable(Saturn *s)
{
    static const uint8_t zero[0x200] = {0};
    for (unsigned i = 0; i < sizeof zero; i++) saturn_poke(s, SATURN_VDP2_REGS + i, zero[i]);
    boot_reg(s, 0x00, 0x8000);   /* TVMD: display on, 320x224 */
    boot_reg(s, 0x20, 0x0001);   /* BGON: NBG0 */
    boot_reg(s, 0x28, 0x0032);   /* CHCTA: NBG0 RGB555 bitmap */
    boot_reg(s, 0xf8, 0x0007);   /* PRINA: top priority */
}

static void boot_intro_screen(Saturn *s)
{
    boot_fill(s, boot_rgb(2, 3, 8));
    const int cx = 200, cy = 112;
    for (unsigned y = 0; y < BOOT_SCREEN_H; y++) {
        for (unsigned x = 0; x < BOOT_SCREEN_PITCH; x++) {
            const int dx = (int)x - cx, dy = (int)y - cy;
            const unsigned d2 = (unsigned)(dx * dx + dy * dy);
            /* Star field: deterministic sparse bright dots on a dark sky. */
            if ((x * 37u + y * 53u) % 131u == 0u)
                boot_pixel(s, x, y, boot_rgb(20, 22, 26));
            /* Ring ellipse before the body so the body can occlude it. */
            const int ex = dx, ey = dy;
            const unsigned ring = (unsigned)((ex * ex) / 12 + (ey * ey) * 5);
            if (ring > 2400u && ring < 3300u)
                boot_pixel(s, x, y, boot_rgb(28, 22, 6));
            if (d2 <= 38u * 38u) {
                const unsigned rim = (unsigned)(dx + 38) * 12u / 76u;
                boot_pixel(s, x, y, boot_rgb(6 + rim, 14 + (dy + 38 > 0 ? (unsigned)(dy + 38) : 0) / 4, 26));
            }
        }
    }
    /* Bottom caption draws the scrolling body as an intro marker. */
    boot_text(s, "HLE SYSTEM", 198, 2, boot_rgb(22, 28, 31));
}

static void boot_security_screen(Saturn *s)
{
    boot_fill(s, boot_rgb(2, 2, 5));
    for (unsigned y = 0; y < BOOT_SCREEN_H; y++)
        for (unsigned x = 0; x < BOOT_SCREEN_PITCH; x++) {
            const int border = (y < 12 || y >= 212 || x < 12 || x >= 308);
            if (border && (((x + y) / 4u) & 1u))
                boot_pixel(s, x, y, boot_rgb(30, 20, 2));
        }
    boot_text(s, "HLE BIOS", 34, 4, boot_rgb(31, 31, 0));
    boot_text(s, "GENERATED SECURITY SCREEN", 92, 2, boot_rgb(31, 31, 31));
    boot_text(s, "NO BIOS IMAGE REQUIRED", 122, 2, boot_rgb(0, 31, 31));
    boot_text(s, "SYNTHETIC BOOT PHASE", 162, 2, boot_rgb(20, 28, 20));
}

static void boot_security_progress(Saturn *s, unsigned frame, unsigned total)
{
    if (!total) return;
    const unsigned filled = 239u * (frame < total ? frame : total) / total;
    for (unsigned x = 0; x < 239u; x++)
        for (unsigned y = 0; y < 4u; y++)
            boot_pixel(s, 40u + x, 196u + y, x <= filled ? boot_rgb(31, 20, 2) : boot_rgb(5, 5, 8));
}

static void boot_full_start(Saturn *s, SaturnHle *h)
{
    h->boot_entry_cpu = s->state.sh2[0].cpu;
    memcpy(h->boot_saved_vdp2_regs, s->state.vdp2_regs, sizeof h->boot_saved_vdp2_regs);
    /* Calibrated on the US 1.00a DSY timeline (RTC set): TVMD stays off
       during the initial dark phase. */
    boot_reg(s, 0x00, 0x0000);
    h->boot_full = 1;
    h->boot_phase = SATURN_HLE_BOOT_PHASE_DARK;
    h->boot_frame = 0;
    s->state.sh2[0].cpu.pc = HLE_SLAVE_IDLE;
}

static void boot_full_finish(Saturn *s, SaturnHle *h)
{
    for (unsigned i = 0; i < 0x200u; i++)
        saturn_poke(s, SATURN_VDP2_REGS + i, h->boot_saved_vdp2_regs[i]);
    for (unsigned y = 0; y < BOOT_SCREEN_H; y++)
        for (unsigned x = 0; x < BOOT_SCREEN_PITCH; x++)
            boot_pixel(s, x, y, 0);
    h->boot_phase = SATURN_HLE_BOOT_PHASE_NONE;
    h->boot_full = 0;
    h->boot_frame = 0;
    s->state.sh2[0].cpu = h->boot_entry_cpu;
    h->events++;
}

/* The program left through SYS_EXECDMP: the machine goes through its reset and the disc starts again.  What a console keeps
   there is kept: the backup RAM, the settings and the clock (the BIOS clears the work RAM when it starts, and some games
   count on it); and what belongs to the host, which sees one
   machine that goes on: time, beam, controllers, logs, connections. */
static void relaunch(Saturn *s, SaturnHle *h)
{
    const SaturnImage *image = h->image;
    const SaturnBiosProfile profile = h->profile->id;
    h->relaunch = 0;
    Saturn *was = malloc(sizeof *was);
    SaturnImage *plain = malloc(sizeof *plain);
    if (!image || !was || !plain) { free(was); free(plain); return; }
    if (s->owed) saturn_flush(s);
    saturn_vdp1_own(s, 0); saturn_vdp1_own(s, 1);
    *was = *s;
    *plain = *image;
    plain->cart_ram_enabled = s->cart_ram_enabled = 0;   /* the cartridge RAM is left alone */
    const int ok = saturn_boot(s, plain);
    memcpy(&s->observe, &was->observe, sizeof *s - offsetof(Saturn, observe));
    memset(&s->cdda, 0, sizeof s->cdda);
    memset(&s->sound_due, 0, sizeof s->sound_due);
    memset(&s->linec, 0, sizeof s->linec);
    s->bus_halt = s->extra_cycles = s->irq_lag = 0;
    s->view.collecting = s->view.valid = 0;
#define KEEP(field) memcpy(&s->state.field, &was->state.field, sizeof s->state.field)
    KEEP(cycles); KEEP(frame); KEEP(video_phase); KEEP(memory_hash); KEEP(ev_n); KEEP(ev_lost); KEEP(ev);
    KEEP(backup); KEEP(smem); KEEP(smpc_rtc); KEEP(smpc_rtc_next); KEEP(smpc_last_vb);
    KEEP(pad); KEEP(pad3d_enabled); KEEP(pad3d_axes);
    KEEP(irqlog_total); KEEP(irqlog); KEEP(dmalog_total); KEEP(dmalog);
#undef KEEP
    s->state.slave_cycles = s->state.cycles;
    saturn_vdp1_stored(s, 0, sizeof s->state.vdp1);
    if (ok) saturn_hle_boot_mode(s, image, profile, SATURN_HLE_BOOT_DIRECT);
    s->wram_stamp++;
    free(was); free(plain);
}

void saturn_hle_boot_tick(Saturn *s)
{
    if (s && s->hle && s->hle->relaunch && saturn_hle_active(s) && !s->state.in_slave) relaunch(s, s->hle);
    if (!s || !s->hle || !s->hle->boot_full || !saturn_hle_active(s)) return;
    SaturnHle *h = s->hle;
    const SaturnHleProfileDesc *p = h->profile;
    h->boot_frame++;
    if (h->boot_phase == SATURN_HLE_BOOT_PHASE_DARK) {
        if (h->boot_frame > p->boot_dark_frames) {
            boot_screen_enable(s);
            boot_intro_screen(s);
            boot_reg(s, 0x70, 0);
            boot_reg(s, 0x74, 0);
            h->boot_phase = SATURN_HLE_BOOT_PHASE_INTRO;
        }
    } else if (h->boot_phase == SATURN_HLE_BOOT_PHASE_INTRO) {
        if (h->boot_frame > p->boot_dark_frames + p->boot_intro_frames) {
            boot_security_screen(s);
            boot_security_progress(s, 0, p->boot_security_frames);
            boot_reg(s, 0x70, 0);   /* SCXIN0 back to the origin */
            boot_reg(s, 0x74, 0);   /* SCYIN0 */
            h->boot_phase = SATURN_HLE_BOOT_PHASE_SECURITY;
        } else {
            const unsigned f = h->boot_frame - p->boot_dark_frames;
            boot_reg(s, 0x70, (uint16_t)((f * 3u) & 0x1ffu));   /* horizontal scroll */
        }
    } else if (h->boot_phase == SATURN_HLE_BOOT_PHASE_SECURITY) {
        const unsigned total = p->boot_dark_frames + p->boot_intro_frames + p->boot_security_frames;
        if (h->boot_frame >= total) {
            boot_full_finish(s, h);
        } else {
            const unsigned f = h->boot_frame - p->boot_dark_frames - p->boot_intro_frames - 1u;
            boot_security_progress(s, f, p->boot_security_frames);
        }
    }
}

SaturnHleBootPhase saturn_hle_boot_phase(const Saturn *s)
{
    if (!s || !s->hle || !s->hle->boot_full) return SATURN_HLE_BOOT_PHASE_NONE;
    return (SaturnHleBootPhase)s->hle->boot_phase;
}

unsigned saturn_hle_boot_frame(const Saturn *s)
{
    return s && s->hle ? s->hle->boot_frame : 0;
}

static int seed_common(Saturn *s, const SaturnImage *image, SaturnBiosProfile profile)
{
    SaturnHle *h = saturn_hle_ensure(s);
    const SaturnHleProfileDesc *p = profile_or_default(profile);
    if (!h || !p) return 0;
    h->profile = p;
    h->profile_set = 1;
    h->image = image;
    h->active = !s->bios;
    h->mpeg_present = p->mpeg_present ||
        (getenv("DEEPEEL_HLE_MPEG") && atoi(getenv("DEEPEEL_HLE_MPEG")) != 0);
    if (!saturn_hle_mem_seed(s, h)) return 0;
    saturn_hle_write32(s, 0x06000348u, 0xffffffffu);
    saturn_hle_write32(s, HLE_HANDLER_TABLE, HLE_DEFAULT_HANDLER);
    seed_header_fields(s, image);
    fix_preamble(s, image);
    saturn_hle_smpc_boot(s, h);
    saturn_hle_devices_boot(s, h);
    saturn_hle_sound_boot_state(s, h);
    s->state.sh2[0].cpu.r[15] = 0x06002000u;
    s->state.sh2[0].cpu.sr = 0;
    s->state.sh2[0].cpu.vbr = SATURN_WRAM_H;
    s->state.smpc_time_set = 1;
    h->boot_full = 0;
    h->boot_phase = SATURN_HLE_BOOT_PHASE_NONE;
    h->boot_frame = 0;
    h->seeded = 1;
    h->booted = 1;
    return 1;
}

int saturn_hle_seed_profile(Saturn *s, const SaturnImage *image, SaturnBiosProfile profile)
{
    if (!s || !profile_or_default(profile) || !image || !image->disc || !image->sector_size ||
        image->disc_size < (size_t)image->sector_header + 256) return 0;
    return seed_common(s, image, profile);
}

void saturn_hle_seed(void *context, void (*write32)(void *context, uint32_t address, uint32_t value))
{
    Saturn *s = context;
    (void)write32;
    SaturnHle *h = saturn_hle_ensure(s);
    if (!h) return;
    h->profile = saturn_hle_profile_for(SATURN_BIOS_US_100A);
    h->active = !s->bios;
    saturn_hle_mem_seed(s, h);
    saturn_hle_devices_boot(s, h);
    h->seeded = 1;
}

int saturn_hle_boot_mode(Saturn *s, const SaturnImage *image, SaturnBiosProfile profile,
                         SaturnHleBootMode mode)
{
    if (!s || !image || !profile_or_default(profile)) return 0;
    SaturnHle *h = saturn_hle_ensure(s);
    if (!h) return 0;
    if (image->sector_size && image->disc) {
        s->disc = image->disc; s->disc_size = image->disc_size;
        s->disc_sector = image->sector_size; s->disc_header = image->sector_header;
        s->disc_toc = image->toc.count ? &image->toc : NULL;
        if (s->disc && s->state.cdb.status == 7u) s->state.cdb.status = 1u;   /* the drive was reset before it had its disc */
        if (image->cart_ram_enabled) s->cart_ram_enabled = image->cart_ram_enabled;
    }
    if (image->cart_rom) { s->cart_rom = image->cart_rom; s->cart_rom_size = image->cart_rom_size; }
    /* When raw disc data is present, HLE performs the BIOS's own load sequence. */
    if (image->disc && image->sector_size && image->disc_size > image->sector_header + 0x100 &&
        !memcmp(image->disc + image->sector_header, "SEGA SEGASATURN ", 16)) {
        uint32_t entry = 0, stack = 0;
        if (!saturn_hle_boot_load_disc(s, image, &entry, &stack)) return 0;
        s->state.sh2[0].cpu.pc = image->entry ? image->entry : SATURN_IP_ENTRY;
        if (!s->state.sh2[0].cpu.r[15] && stack) s->state.sh2[0].cpu.r[15] = stack;
    }
    if (!seed_common(s, image, profile)) return 0;
    if (mode == SATURN_HLE_BOOT_FULL) boot_full_start(s, h);
    return 1;
}

int saturn_hle_boot(Saturn *s, const SaturnImage *image, SaturnBiosProfile profile)
{
    return saturn_hle_boot_mode(s, image, profile, SATURN_HLE_BOOT_DIRECT);
}

int saturn_hle_valid_state(const Saturn *s)
{
    return s && s->hle && s->hle->seeded && s->hle->active;
}
