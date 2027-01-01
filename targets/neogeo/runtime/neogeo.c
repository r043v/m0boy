
#include "neogeo.h"

#include "neogeo_native.h"
#include "neogeo_bios_hle.h"

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#ifdef NG_VIDEO_CAPTURE
uint8_t ng_vram_dirty[0x11000 / 256];
uint8_t ng_pal_dirty[0x4000 / 256];
void (*ng_video_capture_hook)(NgMachine *m, unsigned line);
#endif
#if __has_include("m0_partial_cov.h")
#include "m0_partial_cov.h"
#define NG_COV 1
#define NG_COV_HEADER "# deepeel neogeo coverage v1: bank offset flags hits @address ~context\n"
#else
#define NG_COV 0
#endif

#define SPRITES_N 381   /* sprites of the LSPC */
#define SPRITES_PAD 384   /* the same, rounded up to whole vectors */

struct NgMachine {
    NgRoms rom;
    NgState state;
    NgMain main;
    z80_t sound;
    NgObserve observe;
    NgPcm pcm;
    void *pcm_user;
    void *user;
    NgBiosHle *bios_hle;
    uint8_t *card;                 /* host's card data, NULL: empty slot */
    uint8_t card_protected;
    uint32_t exec_offset;
    NgDomain exec_domain;
    uint8_t zfetch;
    uint8_t scanout, picture_ready;
    unsigned scanned;
    uint64_t sound_native, sound_interp;
    uint8_t dac[4][32];
    /* Render caches (not machine state: rebuilt on demand, so they never need saving or invalidating) */
    uint16_t ycopy[SPRITES_N];            /* the vertical words the chain table below was built from */
    /* per sprite, the sticky chain bit resolved: first line and number of lines covered (0: hidden, 512: all) */
    uint16_t chain_y[SPRITES_PAD], chain_lines[SPRITES_PAD];
    uint8_t chain_ok;
    z80_decoded_t zdec[0x8000];   /* decoded sound-CPU instructions of the fixed ROM window, by address (read-only memory) */
    uint8_t zdec_tag[0x8000];     /* 0 not decoded, else 1 + the ROM that was mapped when it was (M1 cart or BIOS SM1) */
    struct QuietCache { uint8_t valid; uint64_t raster_at, watchdog_at, audio_next, frame_phase, cycle, horizon; } quiet;   /* see quiet_ticks */
    uint64_t sound_floor;   /* run_frame: cycles already offered to the sound CPU */
    uint8_t sound_lazy, audio_lazy;     /* run_frame: the sound CPU catches up on demand */
    uint32_t chain_mark;    /* run_frame: the 68000 cycle count state.cycle stands for */
    uint32_t lut[2][4096], lut_word[2][4096];          /* palette word -> ARGB, per bank, keyed by the word it was made from */
    uint8_t lut_shadow, lut_init;
    uint32_t picture[2][NG_WIDTH * NG_HEIGHT];
};

enum { VBLANK_RELOAD = 240 * NG_LINE_CYCLES + 573,
       VBLANK_IRQ = 240 * NG_LINE_CYCLES + 29, WATCHDOG = 1622015, VBLANK_IRQ_LATENCY = 20 };
/* The reference captures a frame this many cycles before the LSPC raises the V-int (the IRQ itself
 * keeps its time: VBLANK_IRQ_LATENCY counts from the capture instant plus this lead). */
enum { FRAME_LEAD = 9 };
enum { FIRST_VISIBLE = 16, SPRITES = SPRITES_N, LINE_SPRITES = 96, ROW_PENS = 512 };

static void video_boundary(NgMachine *m, unsigned line);
static void video_reg_write(NgMachine *m, unsigned reg, uint16_t value);

static void emit_event(NgMachine *m, NgEventKind kind, NgDevice device, NgDomain domain,
                       uint32_t address, uint32_t offset, uint32_t size, uint32_t value)
{
    uint64_t cycle = device == NG_SOUND && domain != NG_V ? m->state.zcycle * 3 : m->state.cycle;
    const NgEvent e = {kind, device, domain, address, offset, value, size, cycle};
    m->observe(m->user, &e);
}
/* The observer test is made at the call site: without an observer the arguments are never even computed. */
#define emit(m, ...) do { if ((m)->observe) emit_event((m), __VA_ARGS__); } while (0)

int ng_native_off;
int ng_skip_audio;

NgDomain ng_main_rom(const NgMachine *m, uint32_t a, uint32_t *offset)
{
    if ((a < 0x80 && !(m->state.sys & 2)) || (a >= 0xc00000 && a < 0xd00000)) {
        *offset = a & 0x1ffff;
        return NG_BIOS;
    }
    if (a < 0x100000) {
        *offset = a;
        return NG_P;
    }
    if (a >= 0x200000 && a < 0x300000) {
        *offset = m->state.p_bank + (a & 0xfffff);
        return NG_P;
    }
    return NG_NONE;
}

NgDomain ng_sound_rom(const NgMachine *m, uint16_t a, uint32_t *offset)
{
    if (a < 0x8000) {
        *offset = a;
        return (m->state.sys & 0x20) || !m->rom.sm1.size ? NG_M : NG_SM1;
    }
    if (a >= 0xf800) return NG_NONE;
    unsigned window = a < 0xc000 ? 3 : a < 0xe000 ? 2 : a < 0xf000 ? 1 : 0;
    unsigned bits = 11 + window;
    const uint32_t size = m->rom.m.size, at = ((unsigned)m->state.m_bank[window] << bits) | (a & ((1u << bits) - 1));
    *offset = size & (size - 1) ? at % size : at & (size - 1);   /* a power of two (the usual M1) needs no division */
    return NG_M;
}


static uint8_t rom_byte(NgRom rom, uint32_t off)
{
    return off < rom.size ? rom.bytes[off] : 0xff;
}

#if NG_COV
/* The assembled-image base of each region, the same layout deepeel indexes:
 * P, BIOS, M and SM1 one after the other, each on a 16 KiB boundary. */
static uint32_t cov_banks(uint32_t size) { return (size + 0x3fffu) & ~0x3fffu; }
static uint32_t cov_base(const NgMachine *m, NgDomain d)
{
    if (d == NG_P) return 0;
    uint32_t base = cov_banks(m->rom.p.size);
    if (d == NG_BIOS) return base;
    base += cov_banks(m->rom.bios.size);
    if (d == NG_M) return base;
    base += cov_banks(m->rom.m.size);
    if (d == NG_SM1) return base;
    return UINT32_MAX;
}

void ng_cov_main(const NgMachine *m, uint32_t pc)
{
    if (!m0_cov_on(NG_COV_HEADER)) return;
    pc &= 0xffffffu;
    uint32_t off = 0;
    const NgDomain d = ng_main_rom(m, pc, &off);
    const uint32_t base = cov_base(m, d);
    if (base == UINT32_MAX) return;
    const uint32_t size = d == NG_P ? m->rom.p.size : d == NG_BIOS ? m->rom.bios.size : 0;
    if (off >= size) return;
    const uint32_t idx = base + off;
    if (!m0_cov_fresh(((uint64_t)idx << 2) | 1u)) return;
    m0_cov_add_v1_fields(idx, idx >> 14, idx & 0x3fffu, 1u | 32u, 1, pc, 6, 0, 1);
}

void ng_cov_sound(const NgMachine *m, uint16_t pc, NgDomain domain, uint32_t off, const z80_decoded_t *d)
{
    if (!m0_cov_on(NG_COV_HEADER)) return;
    if (domain == NG_ZRAM) {
        if (!d || d->length < 1 || d->length > 4 || off + d->length > 0x800u) return;
        const uint8_t *bytes = m->state.zram + off;
        uint64_t h = 1469598103934665603ull ^ pc;
        for (unsigned k = 0; k < d->length; k++) h = (h ^ bytes[k]) * 1099511628211ull;
        if (!m0_cov_fresh(h | 1)) return;
        m0_cov_add_z80_v1(pc, 1u | 32u, bytes, d->length);
        return;
    }
    if (domain != NG_M && domain != NG_SM1) return;
    const uint32_t base = cov_base(m, domain);
    const uint32_t size = domain == NG_M ? m->rom.m.size : m->rom.sm1.size;
    if (base == UINT32_MAX || off >= size) return;
    const uint32_t idx = base + off;
    const uint64_t key = ((uint64_t)idx << 16) ^ pc ^ 2u;
    if (!m0_cov_fresh(key)) return;
    m0_cov_add_v1_fields(idx, idx >> 14, idx & 0x3fffu, 1u | 32u, 1, pc, 4, 1, 1);
}
#else
void ng_cov_main(const NgMachine *m, uint32_t pc) { (void)m; (void)pc; }
void ng_cov_sound(const NgMachine *m, uint16_t pc, NgDomain domain, uint32_t off, const z80_decoded_t *d) { (void)m; (void)pc; (void)domain; (void)off; (void)d; }
#endif

static unsigned rtc_level(uint64_t cycle, uint64_t origin, unsigned half_period, unsigned initial)
{
    if (cycle < origin) return initial ^ 1;   /* a switch of rate pending until `origin`: the old level still holds */
    if (half_period == 1464) {
        /* The 4096 Hz half period is 12e6 / 8192 = 1464.84375 cycles: keep the fraction.  The
         * +128 cycle phase was fitted against the reference (SRAM $20-$22 sample TP); values
         * between 100 and 127 break the boot alignment (a TP edge lands on a BIOS read). */
        /* Phase of the MAME TP timer vs. the emulated cycle count: 128 cycles late during boot,
           about 13 once the clock has run for 50M cycles (fit against the BizHawk reference). */
        uint64_t dt = cycle - origin;
        return initial ^ (unsigned)(((dt + (dt > 50000000u ? 13u : 128u)) * 8192 / 12000000u) & 1);
    }
    return half_period ? initial ^ (unsigned)((cycle - origin) / half_period & 1) : initial;
}

static uint16_t video_read(const NgState *s, unsigned reg)
{
    switch (reg) {
    case 0: case 2: return s->vread;
    case 4: return s->vmod;
    case 6: {
        unsigned y = (unsigned)((s->cycle + s->frame_phase) / NG_LINE_CYCLES % NG_LINES) + 0x100;
        if (y >= 0x200) y -= 0x108;
        return (uint16_t)(y << 7 | (s->anim & 7));
    }
    default: return 0xffff;
    }
}

void ng_card_insert(NgMachine *m, uint8_t *data, int write_protected)
{
    m->card = data;
    m->card_protected = write_protected != 0;
}

static uint32_t main_read(const NgMachine *m, uint32_t a, unsigned n,
                          NgDomain *domain, uint32_t *off)
{
    const NgState *s = &m->state;
    *off = a;
    *domain = ng_main_rom(m, a, off);
    const uint8_t *ram = NULL;
    NgRom rom = {0};
    uint16_t io = 0xffff;
    switch (*domain) {
    case NG_P: rom = m->rom.p; break;
    case NG_BIOS: rom = m->rom.bios; break;
    default:
        if ((a >> 20) == 1) {
            *domain = NG_WRAM;
            *off = a & 0xffff;
            ram = s->wram;
        } else if ((a >> 20) == 0xd) {
            *domain = NG_SRAM;
            *off = a & 0xffff;
            ram = s->sram;
        } else if ((a >> 22) == 1) {
            *domain = NG_PALETTE;
            *off = (a & 0x1fff) | ((s->sys & 0x80) ? 0x2000 : 0);
            io = s->palette[*off >> 13][(*off & 0x1fff) >> 1];
        } else if ((a >> 22) == 2) {
            /* $800000-$BFFFFF: an 8-bit card answers on the low byte of word accesses (a byte access to the low
             * half does not select the card) */
            *domain = NG_IO;
            if (m->card && !(n == 1 && (a & 1))) io = (uint16_t)(0xff00 | m->card[(a >> 1) & (NG_CARD_SIZE - 1)]);
        } else if ((a >> 20) == 3) {
            *domain = NG_IO;
            switch (a & 0xfe0000) {
            case 0x300000:
                io = (a & 0x80) ? (s->input.test ? 0xff00 : 0xff80) :
                    (uint16_t)((uint8_t)~s->input.p1 << 8 | s->input.dips);
                break;
            case 0x320000: {
                unsigned pulse = rtc_level(s->cycle, s->rtc_pulse_origin,
                                           s->rtc_half_period, s->rtc_tp);
                unsigned data = rtc_level(s->cycle, s->rtc_data_origin,
                                           s->rtc_data_period, s->rtc_data);
                io = (uint16_t)(s->sound_reply << 8 | data << 7 | pulse << 6 | (0x1f & ~s->input.coins));
                break;
            }
            case 0x340000: io = (uint16_t)((uint8_t)~s->input.p2 << 8 | 0xff); break;
            case 0x380000:   /* MAME "SYSTEM" port: bit 15 MVS hardware type, memcard status
                                 12-14 set, next/previous game 9/11 set (active low), P1/P2
                                 start 8/10 go low while pressed (MAME startsel_edge_joy_r) */
                io = (uint16_t)(0xfa00 | ((~s->input.starts & 0x05) << 8) | 0xff);
                /* bits 4-5 of the high byte go low with a card in the slot, bit 6 stays high if it is protected */
                if (m->card) io &= (uint16_t)~(m->card_protected ? 0x3000 : 0x7000);
                break;
            case 0x3c0000: io = n == 1 && (a & 1) ? 0xffff : video_read(s, a & 14); break;
            }
        }
        break;
    }
    if (rom.bytes) return n == 1 ? rom_byte(rom, *off) :
                                  rom_byte(rom, *off) << 8 | rom_byte(rom, *off + 1);
    if (ram) return n == 1 ? ram[*off] : ram[*off] << 8 | ram[(*off + 1) & 0xffff];
    return n == 2 ? io : (io >> ((a & 1) ? 0 : 8)) & 0xff;
}

uint16_t ng_peek16(const NgMachine *m, uint32_t a)
{
    NgDomain domain;
    uint32_t off;
    return (uint16_t)main_read(m, a & 0xffffff, 2, &domain, &off);
}

static void sound_catch_up(NgMachine *m, uint64_t end);
static void audio_catch_up(NgMachine *m, uint64_t upto);

/* Brings state.cycle to the start of the instruction in progress, which chained
 * compiled code may have reached without the runtime seeing it.  A wait loop
 * runs one instruction per slice, and the laps it skips hold events that are
 * still to come: nothing to catch up with there. */
static void chain_sync(NgMachine *m)
{
    uint32_t d = m->main.cpu.insn_cycles - m->chain_mark;
    if (!m->sound_lazy || !d || m->main.cpu.wait.length) return;
    m->state.cycle += d;
    m->chain_mark += d;
}

uint32_t ng68k_bank(const NgMachine *m) { return m->state.p_bank; }

uint32_t ng68k_bus_read(M68kMachine *cpu, uint32_t a, unsigned n)
{
    NgMachine *m = cpu->user;
    NgState *s = &m->state;
    if (!m->observe && !s->armed_read) {
        /* Plain code and data fetches (P ROM below 1 MiB, work RAM) skip the domain classification and the event
         * plumbing: same bytes as main_read, nothing to report. */
        if (a < 0x100000 && (a >= 0x80 || (s->sys & 2))) {
            const NgRom rom = m->rom.p;
            return n == 1 ? rom_byte(rom, a) : (uint32_t)(rom_byte(rom, a) << 8 | rom_byte(rom, a + 1));
        }
        if ((a >> 20) == 1) {
            const uint8_t *ram = s->wram;
            return n == 1 ? ram[a & 0xffff] : (uint32_t)(ram[a & 0xffff] << 8 | ram[(a + 1) & 0xffff]);
        }
    }
    chain_sync(m);
    if (m->sound_lazy && (a & 0xfe0000) == 0x320000) sound_catch_up(m, s->cycle);   /* sound reply */
    NgDomain domain;
    uint32_t off;
    uint32_t value = main_read(m, a, n, &domain, &off);
    if (!m->main.trace.quiet && s->armed_read && s->armed_addr >= a && s->armed_addr < a + n) {
        unsigned shift = 8 * (a + n - 1 - s->armed_addr);
        value = (value & ~(0xffu << shift)) | ((uint32_t)s->armed_value << shift);
        s->armed_read = 0;
    }
    if (!m->main.trace.quiet) {
        emit(m, NG_READ, NG_MAIN, domain, a, off, n, value);
        if ((a & 0xfe0000) == 0x3c0000)
            emit(m, NG_READ, NG_VIDEO, NG_LSPC, a & 15, a & 15, n, value);
    }
    return value;
}

static void raster_reload(NgMachine *m)
{
    NgState *s = &m->state;
    s->raster_at = (s->cycle & ~(uint64_t)1) + 2 * ((uint64_t)s->timer_reload + 1);
    emit(m, NG_WRITE, NG_VIDEO, NG_LSPC, 8, 8, 4, s->timer_reload);
}

static uint16_t video_vram_read(NgMachine *m, unsigned word)
{
    uint16_t value = m->state.vram[word];
    emit(m, NG_READ, NG_VIDEO, NG_VRAM, word, word * 2, 2, value);
    return value;
}

static void video_reg_write(NgMachine *m, unsigned reg, uint16_t value)
{
    NgState *s = &m->state;
    emit(m, NG_WRITE, NG_VIDEO, NG_LSPC, reg, reg, 2, value);
    switch (reg) {
    case 0:
        s->vaddr = value & ((value & 0x8000) ? 0x87ff : 0x7fff);
        s->vread = video_vram_read(m, s->vaddr);
        break;
    case 2:
        s->vram[s->vaddr] = value;
#ifdef NG_VIDEO_CAPTURE
        ng_vram_dirty[(s->vaddr * 2u) >> 8] = 1;
#endif
        emit(m, NG_WRITE, NG_VIDEO, NG_VRAM, s->vaddr, 2u * s->vaddr, 2, value);
        s->vaddr = (uint16_t)((s->vaddr & 0x8000) | ((s->vaddr + s->vmod) & 0x7fff));
        if (s->vaddr & 0x8000) s->vaddr &= 0x87ff;
        s->vread = video_vram_read(m, s->vaddr);
        break;
    case 4: s->vmod = value; break;
    case 6: s->vmode = value; break;
    case 8: s->timer_reload = (s->timer_reload & 0xffff) | ((uint32_t)value << 16); break;
    case 10:
        s->timer_reload = (s->timer_reload & 0xffff0000) | value;
        if (s->vmode & 0x20) raster_reload(m);
        break;
    case 12:
        s->irq &= (uint8_t)~value;
        break;
    }
}

static void sound_latch(NgMachine *m, uint8_t value)
{
    NgState *s = &m->state;
    if (s->nmi_enable && !s->sound_pending) m->sound.nmi = 1;
    s->sound_pending = 1;
    s->sound_command = value;
}

static unsigned bcd(unsigned value) { return value / 10 * 16 + value % 10; }

/* rtc_epoch is stored internally as "seconds since 2000-01-01" (the uPD4990A
 * model counts days from there); the public setter takes real Unix seconds. */
#define NG_RTC_UNIX_2000 946684800u   /* 2000-01-01T00:00:00 UTC */

static uint64_t rtc_date(const NgState *s)
{
    uint64_t seconds = s->rtc_epoch + s->cycle / 12000000;
    unsigned days = (unsigned)(seconds / 86400);
    unsigned weekday = (days + 6) % 7; /* 2000-01-01 was Saturday. */
    unsigned year = 2000, month = 1;
    static const unsigned month_days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    for (;;) {
        unsigned leap = !(year % 4) && (year % 100 || !(year % 400));
        unsigned length = month_days[month - 1] + (month == 2 && leap);
        if (days < length) break;
        days -= length;
        if (++month == 13) { month = 1; ++year; }
    }
    return (uint64_t)bcd(year % 100) << 40 | (uint64_t)(month << 4 | weekday) << 32 |
           (uint64_t)bcd(days + 1) << 24 | bcd(seconds / 3600 % 24) << 16 |
           bcd(seconds / 60 % 60) << 8 | bcd(seconds % 60);
}

uint64_t ng_rtc_calendar(const NgMachine *m) { return rtc_date(&m->state); }

static void rtc_write(NgState *s, unsigned pins)
{
    static const uint32_t half_period[] = {
        93750, 23437, 2929, 1464, 6000000, 60000000, 180000000, 360000000
    };
    if (!(s->rtc_pins & 2) && (pins & 2)) {
        if (s->rtc_command == 1) {
            s->rtc_shift = (s->rtc_shift >> 1) | (uint64_t)(s->rtc_serial & 1) << 47;
            s->rtc_data = s->rtc_shift & 1;
        }
        s->rtc_serial = (uint8_t)((s->rtc_serial >> 1) | ((pins & 1) << 3));
    }
    if (!(s->rtc_pins & 4) && (pins & 4)) {
        unsigned command = s->rtc_serial;
        s->rtc_command = (uint8_t)command;
        if (command == 0 || command == 3) {
            s->rtc_data = rtc_level(s->cycle, s->rtc_data_origin,
                                    s->rtc_data_period, s->rtc_data) ^ 1;
            s->rtc_data_period = 6000000;
            s->rtc_data_origin = s->cycle;
            if (command == 3) s->rtc_shift = rtc_date(s);
        } else if (command == 1 || command == 2) {
            s->rtc_data = s->rtc_shift & 1;
            s->rtc_data_period = 0;
        }
        if (command == 0) {
            /* Register hold restarts the 64 Hz time pulse only when none is
             * running; otherwise the uPD4990A keeps the pulse mode last set
             * (MAME: was_testmode || !m_timer_tp->enabled()).  A BIOS loop that
             * polls TP therefore keeps its phase across register-hold commands. */
            if (!s->rtc_half_period) {
                s->rtc_tp = rtc_level(s->cycle, s->rtc_pulse_origin,
                                      s->rtc_half_period, s->rtc_tp) ^ 1;
                s->rtc_half_period = half_period[0];
                s->rtc_pulse_origin = s->cycle;
            }
        } else if (command >= 4 && command <= 11) {
            if (s->rtc_mame_tp && command == 7) {
                /* MAME recorder quirk: the BIOS still sees the old (1 Hz) level for half a
                 * second after the 4096 Hz select (first edge at +6e6 cycles, which keeps the
                 * boot phase aligned with the film), then the fast pulse runs from that edge.
                 * The fast pulse phase is still ~41 cycles / one polarity off the reference
                 * (SRAM bytes $20-$22 sample TP); any shift of it breaks the boot alignment. */
                unsigned level = rtc_level(s->cycle, s->rtc_pulse_origin, s->rtc_half_period, s->rtc_tp);
                uint64_t edge = s->cycle + 6000000u;   /* the first edge comes half a second after the select (observed) */
                s->rtc_tp = level ^ 1;        /* level after the edge; before it rtc_level reports `level` */
                s->rtc_half_period = half_period[3];
                s->rtc_pulse_origin = edge;
            } else {
                s->rtc_tp = rtc_level(s->cycle, s->rtc_pulse_origin,
                                      s->rtc_half_period, s->rtc_tp) ^ 1;
                s->rtc_half_period = half_period[command - 4];
                s->rtc_pulse_origin = s->cycle;
            }
        }
    }
    s->rtc_pins = (uint8_t)pins;
}

void ng68k_bus_write(M68kMachine *cpu, uint32_t a, unsigned n, uint32_t value)
{
    NgMachine *m = cpu->user;
    NgState *s = &m->state;
    /* VRAM address, data and modulo: the bulk of the I/O writes. */
    if ((a & 0xfe0009) == 0x3c0000 && (a & 6) != 6 && n == 2 && !m->observe) {
        video_reg_write(m, a & 14, (uint16_t)value);
        return;
    }
    if (m->sound_lazy && (a >> 20) != 1 && (a >> 22) != 1) {
        /* Anything but work RAM and palette may move an event, raise an
         * interrupt or switch a bank (so may the other video registers): be on
         * time for it and end the slice. */
        chain_sync(m);
        cpu->slice_limit = 0;
    }
    /* Sound latch and sound ROM selection: what the sound CPU can see. */
    if (m->sound_lazy && ((a & 0xfe0000) == 0x320000 || (a & 0xfe0000) == 0x3a0000))
        sound_catch_up(m, s->cycle);
    NgDomain domain = NG_NONE;
    uint32_t off = a;
    unsigned byte = value & 0xff;
    if ((a >> 20) == 1 || (a >> 20) == 0xd) {
        uint8_t *ram = (a >> 20) == 1 ? s->wram : s->sram;
        domain = ram == s->wram ? NG_WRAM : NG_SRAM;
        off = a & 0xffff;
        if (domain == NG_WRAM || (s->sys & 0x40)) {
            if (n == 2) ram[off] = (uint8_t)(value >> 8);
            ram[(off + n - 1) & 0xffff] = (uint8_t)byte;
        }
    } else if ((a >> 22) == 2) {
        domain = NG_IO;
        /* unlocked by $3A0005 (bit 2 low) and $3A0017 (bit 3 high); only a word access reaches the low byte */
        if (m->card && !m->card_protected && n == 2 && (s->sys & 0x0c) == 0x08)
            m->card[(a >> 1) & (NG_CARD_SIZE - 1)] = (uint8_t)byte;
    } else if ((a >> 22) == 1) {
        domain = NG_PALETTE;
        off = (a & 0x1fff) | ((s->sys & 0x80) ? 0x2000 : 0);
        uint16_t *p = &s->palette[off >> 13][(off & 0x1fff) >> 1];
        *p = (uint16_t)(n == 2 ? value : byte * 0x101); /* one write enable for both halves */
#ifdef NG_VIDEO_CAPTURE
        { const unsigned po = (((off >> 13) * 0x1000 + ((off & 0x1fff) >> 1)) * 2) & 0x3fff;
          ng_pal_dirty[po >> 8] = 1; }
#endif
    } else if (a >= 0x2ffff0 && a < 0x300000) {
        off = s->p_bank;
        s->p_bank = (1 + (value & 7)) * 0x100000;
        if (s->p_bank >= m->rom.p.size) s->p_bank = m->rom.p.size > 0x100000 ? 0x100000 : 0;
        if (s->p_bank != off) emit(m, NG_BANK, NG_MAIN, NG_P, a, off, 0, s->p_bank);
        domain = NG_IO;
        off = a;
    } else if ((a >> 20) == 3) {
        domain = NG_IO;
        switch (a & 0xfe0000) {
        case 0x300000:
            if (n == 2 || (a & 1)) s->watchdog_at = s->cycle + WATCHDOG;
            break;
        case 0x320000:
            if (!(a & 1)) sound_latch(m, (uint8_t)(n == 2 ? value >> 8 : value));
            break;
        case 0x380000:
            if (n == 2 || (a & 1)) {
                unsigned reg = (a & 0xfe) >> 1;
                s->board_io[reg] = (uint8_t)byte;
                if (reg == 0x28) rtc_write(s, byte);
            }
            break;
        case 0x3a0000:
            if (n == 2 || (a & 1)) {
                unsigned bit = 1u << ((a >> 1) & 7);
                uint8_t old = s->sys;
                s->sys = (uint8_t)((s->sys & ~bit) | ((a & 16) ? bit : 0));
                static int syslog_on = -1;
                if (syslog_on < 0) syslog_on = getenv("NG_SYSLOG") != NULL;
                if (syslog_on)
                    fprintf(stderr, "SYSLOG cyc=%llu pc=%06x addr=%06x byte=%02x old=%02x new=%02x\n",
                            (unsigned long long)s->cycle, m->main.cpu.pc & 0xffffff, a, byte, old, s->sys);
                if ((old ^ s->sys) & bit) {
                    NgDomain target = bit == 2 ? NG_P : bit == 0x20 ? NG_M : bit == 0x80 ? NG_PALETTE : NG_IO;
                    emit(m, NG_BANK, NG_BOARD, target, a, old, 0, s->sys);
                }
            }
            break;
        case 0x3c0000:
            if (!(a & 1)) video_reg_write(m, a & 14, (uint16_t)(n == 2 ? value : byte * 0x101));
            break;
        }
    }
    emit(m, NG_WRITE, NG_MAIN, domain, a, off, n, value);
}

unsigned ng68k_irq(const NgMachine *m)
{
    unsigned irq = m->state.irq;
    if (!irq) return 0;
    for (unsigned i = 0; i < 3; ++i)
        if ((irq & (1u << i)) && !m->state.irq_delay[i]) return 3 - i;
    return 0;
}

unsigned ng_irq_ready(const NgMachine *m)
{
    unsigned level = ng68k_irq(m);
    return level > ((m->main.cpu.sr >> 8) & 7) ? 1u << (3 - level) : 0;
}

void ng_irq_delay(NgMachine *m, unsigned source, unsigned steps)
{
    if (source < 3) m->state.irq_delay[source] = (uint8_t)steps;
}

int ng_arm_read(NgMachine *m, uint32_t address, uint8_t value)
{
    if (address >= 0x1000000) return 0;
    m->state.armed_addr = address;
    m->state.armed_value = value;
    m->state.armed_read = 1;
    return 1;
}

/* Wait loops of the 68000 (m68k_wait.h): work RAM is written by it alone. */
static uint8_t *main_wait_ram(void *user, uint32_t a, unsigned size)
{
    NgMachine *m = user;
    if ((a >> 20) != 1 || (a & 0xffff) + size > 0x10000) return NULL;
    return m->state.wram + (a & 0xffff);
}

/* Cycles before anything can raise an interrupt: V-blank, the raster timer or
 * the watchdog.  An observer sees every instruction, so nothing is skipped. */
static uint32_t main_wait_horizon(void *user)
{
    const NgMachine *m = user;
    const NgState *s = &m->state;
    if (m->observe || s->irq_late || s->video_write_count || s->armed_read || ng_irq_ready(m)) return 0;
    if (s->irq_delay[0] | s->irq_delay[1] | s->irq_delay[2]) return 0;
    unsigned phase = (unsigned)((s->cycle + s->frame_phase) % NG_FRAME_CYCLES);
    uint64_t limit = (VBLANK_IRQ - FRAME_LEAD + NG_FRAME_CYCLES - phase) % NG_FRAME_CYCLES;
    if (s->raster_at > s->cycle && s->raster_at - s->cycle < limit) limit = s->raster_at - s->cycle;
    if (s->watchdog_at <= s->cycle) return 0;
    if (s->watchdog_at - s->cycle < limit) limit = s->watchdog_at - s->cycle;
    return (uint32_t)limit;
}

void ng68k_irq_taken(NgMachine *m, unsigned level)
{
    emit(m, NG_IRQ, NG_MAIN, NG_IO, m->main.cpu.pc, 0, 0, level);
}

static void main_start(void *user, M68kMachine *cpu, uint32_t pc, uint16_t opcode)
{
    NgMachine *m = user;
    (void)cpu;
    (void)opcode;
    /* The fetch domain only feeds the EXEC event, the HLE BIOS entry points and the BIOS fetch diagnostic. */
    static int trace_real = -1;
    if (trace_real < 0) trace_real = getenv("NG_HLE_TRACE") && getenv("NG_HLE_TRACE_REAL");
    if (!m->observe && !trace_real) {
        /* Only the HLE entry points are left to serve: they are BIOS fetches, from
         * the BIOS window or through the vector table. */
        uint32_t a = pc & 0xffffff;
        if (!m->bios_hle || (a >= 0x80 && (a & 0xf00000) != 0xc00000)) return;
    }
    m->exec_offset = pc;
    m->exec_domain = ng_main_rom(m, pc & 0xffffff, &m->exec_offset);
    if (m->exec_domain == NG_NONE && (pc & 0xf00000) == 0x100000) {
        m->exec_domain = NG_WRAM;
        m->exec_offset = pc & 0xffff;
    }
    /* HLE BIOS: a BIOS entry point is served by neogeo_bios_hle.c instead of
     * the (synthetic) ROM bytes the dispatcher just fetched. */
    if (m->exec_domain == NG_BIOS) {
        if (m->sound_lazy) sound_catch_up(m, m->state.cycle);   /* a service may touch the sound board */
        /* diagnostic: every BIOS instruction fetch, with the machine clock
         * (calibrates the HLE services against the real BIOS run) */
        /* environment read once: this runs on every BIOS instruction fetch */
        static struct { int init, on, real; unsigned long long from, to; } tr;
        if (!tr.init) {
            const char *tf = getenv("NG_HLE_TRACE_FROM");
            tr.from = tf ? strtoull(tf, NULL, 0) : 0;
            tf = getenv("NG_HLE_TRACE_TO");
            tr.to = tf ? strtoull(tf, NULL, 0) : ~0ull;
            tr.on = getenv("NG_HLE_TRACE") != NULL;
            tr.real = getenv("NG_HLE_TRACE_REAL") != NULL;
            tr.init = 1;
        }
        if (tr.on && m->main.trace.quiet == 0 &&
            (m->bios_hle || tr.real) &&
            m->state.frame >= tr.from && m->state.frame <= tr.to)
            fprintf(stderr, "NGHLE%c f=%llu cyc=%llu ins=%llu pc=%06x op=%04x\n",
                    m->bios_hle ? 'H' : 'R',
                    (unsigned long long)m->state.frame, (unsigned long long)m->state.cycle,
                    (unsigned long long)cpu->instructions, pc & 0xffffff, opcode);
        if (m->bios_hle && ng_bios_hle_step(m, pc & 0xffffff, opcode))
            m->main.trace.handled = 1;
    }
}

static void main_end(void *user, M68kMachine *cpu, uint32_t pc, uint32_t next)
{
    NgMachine *m = user;
    (void)next;
    emit(m, NG_EXEC, NG_MAIN, m->exec_domain, pc, m->exec_offset, 2 + m->main.trace.fetched, cpu->last_opcode);
}

static uint8_t sound_read(void *user, uint16_t a)
{
    NgMachine *m = user;
    uint32_t off = a;
    NgDomain d = ng_sound_rom(m, a, &off);
    uint8_t v;
    if (d == NG_NONE) {
        d = NG_ZRAM;
        off = a & 0x7ff;
        v = m->state.zram[off];
    } else v = rom_byte(d == NG_M ? m->rom.m : m->rom.sm1, off);
    if (!m->zfetch) emit(m, NG_READ, NG_SOUND, d, a, off, 1, v);
    return v;
}

static void sound_write(void *user, uint16_t a, uint8_t v)
{
    NgMachine *m = user;
    if (a >= 0xf800) m->state.zram[a & 0x7ff] = v;
    emit(m, NG_WRITE, NG_SOUND, a >= 0xf800 ? NG_ZRAM : NG_NONE, a, a & 0x7ff, 1, v);
}

/* The sound board decodes address bits 2-3 of a port only (Z80 port map):
 * commands at 00, the YM2610 at 04-07, banks or NMI enable at 08-0B, the reply
 * at 0C, and the mirrors of all of them (some drivers use C0).  The NMI switch
 * also looks at bit 4. */
static unsigned sound_port(uint16_t a)
{
    switch (a & 0x0c) {
    case 0x00: return 0;
    case 0x04: return 4 + (a & 3);
    case 0x08: return 8 + (a & 3);
    default: return 0x0c;
    }
}

static uint8_t sound_in(void *user, uint16_t a)
{
    NgMachine *m = user;
    NgState *s = &m->state;
    unsigned port = sound_port(a);
    unsigned v = 0xff;
    if (port == 0) {
        v = s->sound_command;
        s->sound_pending = 0;
    }
    else if (port == 4)
        v = (s->ym_status & 3) | ((s->zcycle * 3 < s->audio.busy_until) ? 0x80 : 0);
    else if (port == 5) {
        unsigned reg = s->ym_addr[0];
        ng_chip_apply(&s->audio);   /* the mirror read sees the pending write */
        v = s->audio.bank ? 0 : reg < 14 ? s->audio.regs[0][reg] :
            reg < 16 ? 0xff : reg == 0xff;
    } else if (port == 6) {
        if (m->audio_lazy) audio_catch_up(m, s->cycle);   /* the samples raise the end flags */
        ng_chip_apply(&s->audio);
        v = s->audio.eos & s->audio.mask;
    }
    else if (port == 7) v = 0;
    else if ((port & 0x0c) == 8) {
        unsigned index = port & 3;
        uint8_t old = s->m_bank[index];
        s->m_bank[index] = (uint8_t)(a >> 8);
        if (old != s->m_bank[index]) emit(m, NG_BANK, NG_SOUND, NG_M, a, old, 0, s->m_bank[index]);
        v = 0;
    }
    emit(m, NG_READ, NG_SOUND, NG_ZPORT, a, port, 1, v);
    return (uint8_t)v;
}

static unsigned ym_period(const NgState *s, unsigned i)
{
    const uint8_t *r = s->audio.regs[0];
    /* 8 MHz / (24 operators * 6 prescale), expressed at 12 MHz. */
    return i ? (256u - r[0x26]) * 3456u :
               (1024u - (r[0x24] * 4u | (r[0x25] & 3))) * 216u;
}

static void sound_out(void *user, uint16_t a, uint8_t v)
{
    NgMachine *m = user;
    NgState *s = &m->state;
    unsigned port = sound_port(a);
    if (port >= 8 && port < 0x0c) port = a & 0x10 ? 0x18 : 8;
    switch (port) {
    case 0: s->sound_pending = s->sound_command = 0; break;
    case 4: case 6:
        s->audio.bank = (uint8_t)((port - 4) >> 1);
        s->ym_addr[s->audio.bank] = v;
        break;
    case 5: case 7: {
        unsigned bank = (port - 5) >> 1;
        if (bank != s->audio.bank) break;
        if (m->audio_lazy) audio_catch_up(m, s->cycle);   /* the samples before this write use the old value */
        unsigned reg = s->ym_addr[bank];
        /* The write joins the chip dated at the sample `next` opens; any
         * write still pending applies first, so the mirror stays current.
         * The board's clocks (busy, timer arming) need the write's exact
         * cycle, which a sample date does not carry: they stay here, at
         * issue. */
        ng_chip_write(&s->audio, s->audio.next / 216u, bank, reg, v);
        s->audio.busy_until = s->zcycle * 3 + 288;
        if (!bank && reg == 0x27) {
            const uint8_t old = s->audio.regs[0][0x27];
            s->ym_status &= (uint8_t)~((v >> 4) & 3);
            for (unsigned i = 0; i < 2; ++i) {
                unsigned bit = 1u << i;
                if (!(v & bit)) s->ym_at[i] = 0;
                else if (!(old & bit)) {
                    unsigned phase = i ? (s->cycle / 216) & 15 : 0;
                    s->ym_at[i] = s->zcycle * 3 + ym_period(s, i) - phase * 216;
                }
            }
        }
        break;
    }
    case 8:
        if (!s->nmi_enable && s->sound_pending) m->sound.nmi = 1;
        s->nmi_enable = 1;
        break;
    case 0x18: s->nmi_enable = 0; break;
    case 0x0c: s->sound_reply = v; break;
    }
    emit(m, NG_WRITE, NG_SOUND, NG_ZPORT, a, port, 1, v);
}

/* The bus the generated Z80 regions read and write: the fixed low window
 * (M or SM1), the four banked M windows and the 2 KiB sound RAM. */
_Thread_local NgSoundBus ng_sound_bus;

void ng_z80_prepare_bus(const z80_t *cpu)
{
    NgMachine *m = (NgMachine *)cpu->user;
    NgState *s = &m->state;
    const int cart = (s->sys & 0x20) || !m->rom.sm1.size;
    const NgRom low = cart ? m->rom.m : m->rom.sm1;
    ng_sound_bus.low = low.bytes;
    ng_sound_bus.low_size = low.size < 0x8000u ? low.size : 0x8000u;
    ng_sound_bus.m = m->rom.m.bytes;
    ng_sound_bus.m_size = m->rom.m.size;
    ng_sound_bus.m_pow2 = (uint8_t)(m->rom.m.size && !(m->rom.m.size & (m->rom.m.size - 1u)));
    ng_sound_bus.ram = s->zram;
    static const uint8_t bits[4] = { 14, 13, 12, 11 };
    static const uint8_t bank[4] = { 3, 2, 1, 0 };
    for (unsigned i = 0; i < 4; ++i) ng_sound_bus.bank_base[i] = (uint32_t)s->m_bank[bank[i]] << bits[i];
}

uint32_t ng_z80_loc(const z80_t *cpu, uint16_t pc)
{
    const NgMachine *m = cpu->user;
    if (pc >= 0xf800u) return 0xffffffffu;
    uint32_t off = pc;
    const NgDomain domain = ng_sound_rom(m, pc, &off);
    if (domain == NG_M) return ((off >> 11) << 16) | pc;
    if (domain == NG_SM1) return ((0x8000u | (off >> 11)) << 16) | pc;
    return 0xffffffffu;
}

#ifdef NG_NATIVE
void z80_ram_run(z80_t *cpu, uint8_t *ram, uint64_t stop);
#endif

static void sound_step(NgMachine *m)
{
    z80_t *c = &m->sound;
    NgState *s = &m->state;
    ng_chip_apply(&s->audio);   /* a fire reads the chip's registers */
    for (unsigned i = 0; i < 2; ++i) {
        if (s->ym_at[i] && s->zcycle * 3 >= s->ym_at[i]) {
            if (s->audio.regs[0][0x27] & (4u << i)) {
                if (!(s->ym_status & (1u << i)))
                    emit(m, NG_IRQ_RAISE, NG_SOUND, NG_ZPORT, 4, i, 0, 1);
                s->ym_status |= (uint8_t)(1u << i);
            }
            s->ym_at[i] += ym_period(s, i);
        }
    }
    c->irq = !!(s->ym_status & 3);
    int irq = c->nmi ? 2 : c->irq && c->iff1 && !c->ei_delay;
    unsigned cycles = z80_service(c);
    if (irq && cycles) emit(m, NG_IRQ, NG_SOUND, NG_ZPORT, c->pc, 0, 0, (uint32_t)irq);
    if (!cycles && !c->fault) {
        const uint16_t pc = c->pc;
#ifdef NG_NATIVE
        /* One translated instruction: the stop one cycle ahead ends the
         * region at the next instruction's sync. */
        if (!m->observe && !ng_native_off && !(c->nmi | c->halted | c->ei_delay) && !(c->irq && c->iff1)) {
            const uint64_t before = c->cycles;
            if (pc >= 0xf800u) z80_ram_run(c, m->state.zram, before + 1u);
            else ng_z80_sound_run(c, before + 1u);
            if (c->cycles != before) {
                cycles = (unsigned)(c->cycles - before);
                ++m->sound_native;
            }
        }
        if (!cycles)
#endif
        {
            uint32_t off = pc;
            NgDomain domain = ng_sound_rom(m, pc, &off);
            z80_decoded_t local;
            const z80_decoded_t *dp = &local;
            /* The window below 0x8000 is ROM: without an observer an instruction is decoded once per address. */
            const unsigned tag = domain == NG_M ? 1u : 2u;
            if (!m->observe && pc < 0x8000 && (domain == NG_M || domain == NG_SM1) && m->zdec_tag[pc] == tag) {
                dp = &m->zdec[pc];
            } else {
                m->zfetch = 1;
                int ok = z80_decode(c, &local);
                m->zfetch = 0;
                if (!ok) { c->fault = 1; return; }
                if (!m->observe && pc + local.length <= 0x8000 && (domain == NG_M || domain == NG_SM1)) {
                    m->zdec[pc] = local;
                    m->zdec_tag[pc] = (uint8_t)tag;
                }
            }
            const z80_decoded_t d = *dp;
            if (domain == NG_NONE) { domain = NG_ZRAM; off = pc & 0x7ff; }
            ng_cov_sound(m, pc, domain, off, &d);
            emit(m, NG_EXEC, NG_SOUND, domain, pc, off, d.length, d.opcode);
            cycles = z80_execute_decoded(c, &d);
            ++m->sound_interp;
            z80_finish(c, cycles);
        }
    }
    s->zcycle += cycles;
}

/* SP-S2 cold boot, in 68000 cycles. Run the actual sound program across
 * the board/cart mapping transitions up to the cartridge handoff. */
int ng_bios_hle_euro_sound(NgMachine *m)
{
    NgState *s = &m->state;
    static const unsigned at[] = {2720, 56036654, 56067138, 56072520, 56687054, 56688166};
    s->zcycle = 0;
    s->ym_at[0] = s->ym_at[1] = 0;
    s->nmi_enable = 0;
    for (unsigned i = 0; i <= 6; ++i) {
        uint64_t end = i == 6 ? s->cycle : at[i];
        while (s->zcycle * 3 < end) {
            sound_step(m);
            if (m->sound.fault) return 0;
        }
        switch (i) {
        case 0: case 3: s->sys &= ~0x20; break;
        case 2: case 4: s->sys |= 0x20; break;
        case 1: sound_latch(m, 1); break;
        case 5: sound_latch(m, 3); break;
        }
    }
    return 1;
}

void ng_reset(NgMachine *m)
{
    NgState *s = &m->state;
    m->main.cpu.wait.length = 0;
    if (m->audio_lazy) audio_catch_up(m, s->cycle);
    s->video_write_count = 0;
    s->sys = 0x20;
    s->p_bank = m->rom.p.size > 0x100000 ? 0x100000 : 0;
    s->m_bank[0] = 0x1e;
    s->m_bank[1] = 0x0e;
    s->m_bank[2] = 6;
    s->m_bank[3] = 2;
    s->nmi_enable = s->sound_pending = s->sound_command = s->sound_reply = 0;
    s->ym_status = 0;
    ng_ym_reset(&s->audio, s->cycle);   /* zeroes the chip, register file included */
    memset(s->ym_addr, 0, sizeof s->ym_addr);
    s->ym_at[0] = s->ym_at[1] = 0;
    s->irq = 1;
#ifdef NG_VIDEO_CAPTURE
    memset(ng_vram_dirty, 1, sizeof ng_vram_dirty);
    memset(ng_pal_dirty, 1, sizeof ng_pal_dirty);
#endif
    s->armed_read = 0;
    memset(s->irq_delay, 0, sizeof s->irq_delay);
    s->raster_at = 0;
    s->zcycle = s->cycle / 3;
    s->watchdog_at = s->cycle + WATCHDOG;
    z80_reset(&m->sound);
    ng68k_reset(&m->main);
    emit(m, NG_RESET, NG_BOARD, NG_NONE, m->main.cpu.pc, 0, 0, 0);
}

static int ng_init(NgMachine *m, const NgRoms *rom)
{
    if (!rom->p.bytes || rom->p.size < 0x80 || !rom->bios.bytes || rom->bios.size < 0x80 ||
        !rom->m.bytes || !rom->m.size) return 0;
    memset(m, 0, sizeof *m);
    m->rom = *rom;
    /* Conductance of the five weighted DAC inputs and the two pulldowns. */
    const double conductance[] = {1.0 / 3900, 1.0 / 2200, 1.0 / 1000, 1.0 / 470, 1.0 / 220};
    double total = 0;
    for (unsigned bit = 0; bit < 5; ++bit) total += conductance[bit];
    for (unsigned value = 0; value < 32; ++value) {
        double active = 0;
        for (unsigned bit = 0; bit < 5; ++bit)
            if (value & (1u << bit)) active += conductance[bit];
        for (unsigned mode = 0; mode < 4; ++mode) {
            double load = total + ((mode & 1) ? 1.0 / 8200 : 0) +
                                  ((mode & 2) ? 1.0 / 150 : 0);
            m->dac[mode][value] = (uint8_t)(255 * active / load + 0.5);
        }
    }
    m->main.cpu.user = m;
    m->main.ram = m->state.wram;
    m->main.ram_page = NG68K_CLOSED;
    m->main.trace.user = m;
    m->main.trace.step = main_start;
    m->main.cpu.wait_ram = main_wait_ram;
    m->main.cpu.wait_horizon = main_wait_horizon;
    m->main.cpu.wait_user = m;
    m->sound.user = m;
    m->sound.read = sound_read;
    m->sound.write = sound_write;
    m->sound.in = sound_in;
    m->sound.out = sound_out;
    m->state.input.dips = 0xff;   /* MAME default DIP word: every switch Off reads 0xff and the euro
                                     BIOS checksums its boot table from this byte */
    m->state.rtc_epoch = 1262304000u - NG_RTC_UNIX_2000;   /* 2010-01-01 UTC */
    /* Recorder compatibility: MAME's 68000 table charges a flat 54 clocks for
     * MULU/MULS where the MC68000 takes 38+2n.  Exploration keeps the hardware
     * timing; TAS replay opts in through the Neo Geo compat profile. */
    const char *mame_alu = getenv("NG_MAME_ALU_TIMING");
    m->main.mul_fixed = mame_alu && strcmp(mame_alu, "0");
    const char *mame_rtc = getenv("NG_MAME_RTC_TP");
    m->state.rtc_mame_tp = mame_rtc && strcmp(mame_rtc, "0");
    ng_reset(m);
    return 1;
}

NgMachine *ng_create(const NgRoms *rom){
    NgMachine *m = malloc(sizeof *m);
    if (m && !ng_init(m, rom)) {
        free(m);
        return NULL;
    }
    return m;
}

void ng_destroy(NgMachine *m) { free(m); }
void ng_cart_roms(const NgMachine *m, NgRoms *out) { *out = m->rom; }
void ng_pcm(NgMachine *m, NgPcm sink, void *user)
{
    m->pcm = sink;
    m->pcm_user = user;
}

void ng_observe(NgMachine *m, NgObserve observe, void *user)
{
    m->observe = observe;
    m->user = user;
}
NgState *ng_state(NgMachine *m) { return &m->state; }
NgBiosHle *ng_bios_hle_state(NgMachine *m) { return m->bios_hle; }
void ng_set_bios_hle_state(NgMachine *m, NgBiosHle *h) { m->bios_hle = h; }
void ng_bios_hle_set_rom(NgMachine *m, NgRom synthetic) { m->rom.bios = synthetic; }
NgRom ng_bios_hle_current_rom(const NgMachine *m) { return m->rom.bios; }
void ng_bios_hle_return(NgMachine *m)
{
    const uint32_t pc = (uint32_t)m68k_rd32(&m->main.cpu, m->main.cpu.a[7]);
    m->main.cpu.a[7] += 4;
    m->main.cpu.pc = pc;
}
void ng_bios_hle_spend(NgMachine *m, unsigned cycles) { m68k_spend(&m->main.cpu, cycles); }
void ng_bios_hle_invalidate_picture(NgMachine *m) { m->scanned = 0; m->picture_ready = 0; }

void ng_bios_hle_regs(const NgMachine *m, uint32_t d[8], uint32_t a[8])
{
    memcpy(d, m->main.cpu.d, sizeof m->main.cpu.d);
    memcpy(a, m->main.cpu.a, sizeof m->main.cpu.a);
}
void ng_bios_hle_set_regs(NgMachine *m, const uint32_t d[8], const uint32_t a[8])
{
    memcpy(m->main.cpu.d, d, sizeof m->main.cpu.d);
    memcpy(m->main.cpu.a, a, sizeof m->main.cpu.a);
    for (unsigned i = 0; i < 8; ++i) m->main.cpu.a[i] &= 0xffffff;
}

void ng_bios_hle_palette_write(NgMachine *m, unsigned index, uint16_t value)
{
    ng68k_bus_write(&m->main.cpu, 0x400000 + 2 * index, 2, value);
}

void ng_bios_hle_video_write(NgMachine *m, unsigned reg, uint16_t value)
{
    video_reg_write(m, reg, value);
}

void ng_bios_hle_rte(NgMachine *m)
{
    M68kMachine *c = &m->main.cpu;
    const uint16_t sr = m68k_rd16(c, c->a[7]);
    const uint32_t pc = m68k_rd32(c, c->a[7] + 2);
    c->a[7] += 6;
    m68k_set_sr(c, sr);
    c->pc = pc & 0xffffff;
}

void ng_bios_hle_set_opcode(NgMachine *m, uint16_t opcode)
{
    m->main.cpu.last_opcode = opcode;
}

void ng_bios_hle_work(NgMachine *m, unsigned cycles, unsigned instructions)
{
    m68k_spend(&m->main.cpu, cycles);
    m->main.cpu.instructions += instructions;
}

void ng_main_state(const NgMachine *m, NgMainState *cpu)
{
    const M68kMachine *c = &m->main.cpu;
    memset(cpu, 0, sizeof *cpu);
    memcpy(cpu->d, c->d, sizeof cpu->d);
    memcpy(cpu->a, c->a, sizeof cpu->a);
    cpu->pc = c->pc & 0xffffff;
    cpu->usp = c->usp;
    cpu->cycles = c->cycles;
    cpu->instructions = c->instructions;
    cpu->sr = c->sr;
    cpu->opcode = c->last_opcode;
    cpu->stopped = c->stopped;
    cpu->fault = c->fault;
}

void ng_code_stats(const NgMachine *m, uint64_t count[4])
{
    count[0] = m->main.cpu.native_hits;
    count[1] = m->main.cpu.fallback_hits;
    count[2] = m->sound_native;
    count[3] = m->sound_interp;
}

const z80_t *ng_sound_state(const NgMachine *m) { return &m->sound; }

void ng_set_sound_pc(NgMachine *m, uint16_t pc)
{
    m->sound.pc = pc;
    m->sound.halted = 0;
}

int ng_invert_sound_condition(NgMachine *m, int condition)
{
    static const uint8_t flags[] = {0x40, 0x01, 0x04, 0x80};
    if (condition < 0 || condition > 7) return 0;
    m->sound.f ^= flags[condition >> 1];
    return 1;
}

void ng_seed_sound(NgMachine *m, uint8_t a, uint16_t sp)
{
    if (a != 0xff) m->sound.a = a;
    if (sp != 0xffff) m->sound.sp = sp;
}

uint64_t ng_wait_skipped(const NgMachine *m)
{
    return m->main.cpu.wait_skipped;
}

void ng_save(const NgMachine *m, NgSnapshot *out)
{
    memset(out, 0, sizeof *out);
    out->board = m->state;
    ng_main_state(m, &out->main);
    memcpy(out->sound, &m->sound, sizeof out->sound);
}

uint64_t ng_state_hash(const NgMachine *m)
{
    NgSnapshot snap;
    ng_save(m, &snap);
    /* WZ, Q and LI are internal latches whose updates the generator skips
     * when the ROM has no instruction that can observe them (BIT n,(HL),
     * SCF/CCF, LD A,I/R); normalise them out of the hash so the hash still
     * compares the architectural Z80 state. */
    const uint16_t zero16 = 0;
    const uint8_t zero8 = 0;
    memcpy(snap.sound + offsetof(z80_t, wz), &zero16, sizeof zero16);
    memcpy(snap.sound + offsetof(z80_t, q), &zero8, sizeof zero8);
    memcpy(snap.sound + offsetof(z80_t, li), &zero8, sizeof zero8);
    uint64_t h = 0xcbf29ce484222325ull;
    const uint8_t *parts[] = {(const uint8_t *)&snap.board, (const uint8_t *)&snap.main,
                              snap.sound};
    const size_t sizes[] = {sizeof snap.board, sizeof snap.main, sizeof snap.sound};
    for (unsigned p = 0; p < 3; ++p)
        for (size_t i = 0; i < sizes[p]; ++i) {
            h ^= parts[p][i];
            h *= 0x100000001b3ull;
        }
    return h;
}

void ng_load(NgMachine *m, const NgSnapshot *in)
{
    const NgMainState *cpu = &in->main;
    M68kMachine *c = &m->main.cpu;
    m->state = in->board;
    m->main.cpu.wait.length = 0;
    m->scanned = 0;
    m->picture_ready = 0;
    memcpy(c->d, cpu->d, sizeof c->d);
    memcpy(c->a, cpu->a, sizeof c->a);
    c->pc = cpu->pc;
    c->usp = cpu->usp;
    c->cycles = c->frame_cycles = cpu->cycles;
    c->instructions = cpu->instructions;
    c->sr = cpu->sr;
    c->last_opcode = cpu->opcode;
    c->stopped = cpu->stopped;
    c->fault = cpu->fault;
    memcpy(&m->sound, in->sound, sizeof in->sound);
}

void ng_bios_hle_set_a7(NgMachine *m, uint32_t a7)
{
    m->main.cpu.a[7] = a7 & 0xffffff;
}

void ng_bios_hle_set_a5(NgMachine *m, uint32_t a5)
{
    m->main.cpu.a[5] = a5 & 0xffffff;
}

uint16_t ng_bios_hle_sr(const NgMachine *m) { return m->main.cpu.sr; }
void ng_bios_hle_set_sr(NgMachine *m, uint16_t sr)
{
    m68k_set_sr(&m->main.cpu, sr);
}

/* Place a freshly constructed machine on the BIOS timeline.  The board cycle
 * drives the video/RTC/watchdog schedule and the CPU cycle drives the 68k
 * timing; both must start at the same point or the first frame is paid twice
 * or not at all. */
void ng_bios_hle_set_timeline(NgMachine *m, uint64_t frame, uint64_t cycle)
{
    NgState *s = &m->state;
    s->frame = frame;
    s->cycle = cycle;
    s->frame_phase = 0;
    s->zcycle = cycle / 3;
    s->watchdog_at = cycle + NG_WATCHDOG_CYCLES;
    s->raster_at = 0;
    s->ym_at[0] = s->ym_at[1] = cycle;
    s->rtc_pulse_origin = s->rtc_data_origin = cycle;
    m->main.cpu.cycles = m->main.cpu.frame_cycles = (uint32_t)cycle;
}

/* RTC epoch as real Unix seconds (the uPD4990A model stores days since 2000).
 * The machine boots on 2010-01-01 UTC (the MAME arcade reference clock); a TAS
 * replay or a live session stamps the movie / host clock after the boot state
 * is loaded. */
void ng_set_rtc_epoch(NgMachine *m, uint32_t seconds)
{
    m->state.rtc_epoch = seconds >= NG_RTC_UNIX_2000 ? seconds - NG_RTC_UNIX_2000 : 0;
}

void ng_set_pc(NgMachine *m, uint32_t pc)
{
    m->main.cpu.pc = pc & 0xffffff;
    m->main.cpu.stopped = 0;
}

int ng_invert_condition(NgMachine *m, int condition)
{
    return ng68k_invert(&m->main.cpu, condition);
}

void ng_poke(NgMachine *m, uint32_t address, uint8_t value)
{
    NgObserve observer = m->observe;
    m->observe = NULL;
    ng68k_bus_write(&m->main.cpu, address & 0xffffff, 1, value);
    m->observe = observer;
}

void ng_poke16(NgMachine *m, uint32_t address, uint16_t value)
{
    NgObserve observer = m->observe;
    m->observe = NULL;
    ng68k_bus_write(&m->main.cpu, address & 0xfffffe, 2, value);
    m->observe = observer;
}

/* A BIOS-visible read through the board bus (the sound reply $320000).  The
 * observer is silenced: the snapshot carries no events. */
uint32_t ng_bios_hle_peek(NgMachine *m, uint32_t address, unsigned n)
{
    NgObserve observer = m->observe;
    m->observe = NULL;
    const uint32_t value = ng68k_bus_read(&m->main.cpu, address & 0xffffff, n);
    m->observe = observer;
    return value;
}

static uint64_t quiet_ticks(NgMachine *m);

/* One 68000 instruction (or interrupt entry), or a slice of compiled ones in
 * run_frame. */
static inline int main_execute(NgMachine *m)
{
    NgState *s = &m->state;
    uint32_t previous = m->main.cpu.cycles;
    m->chain_mark = previous;
    uint32_t slice = 1;
    /* A longer slice needs nothing to happen between its instructions: no interrupt
     * to take or delayed, no deferred write, no loop being watched. */
    /* a pending but masked interrupt does not shorten the slice: an SR write ends it (m68k_set_sr) */
    if (m->sound_lazy && !ng_irq_ready(m) && !s->video_write_count && !s->armed_read && !m->main.cpu.wait.length &&
        !(s->irq_delay[0] | s->irq_delay[1] | s->irq_delay[2])) {
        uint64_t k = quiet_ticks(m);
        slice = (uint32_t)k + 1;
    }
    ng68k_run(&m->main, slice);
    if (s->irq_delay[0] | s->irq_delay[1] | s->irq_delay[2])
        for (unsigned i = 0; i < 3; ++i)
            if (s->irq_delay[i]) --s->irq_delay[i];
    s->main_pending = m->main.cpu.cycles - m->chain_mark;
    return m->main.cpu.cycles != previous && !m->main.cpu.fault;
}

static int main_instruction(NgMachine *m)
{
    m->main.trace.end = m->observe ? main_end : NULL;
    int ok = main_execute(m);
    m->main.trace.end = NULL;
    return ok;
}

static unsigned sample_read(void *user, NgAdpcm *channel, unsigned bank)
{
    NgMachine *m = user;
    uint32_t offset = channel->nibble >> 1;
    unsigned low = channel->nibble++ & 1;
    uint8_t byte = offset < m->rom.v.size ? m->rom.v.bytes[offset] : 0;
    if (!low && offset < m->rom.v.size)
        emit(m, NG_READ, NG_SOUND, NG_V, bank << 24 | offset, offset, 1, byte);
    return low ? byte & 15 : byte >> 4;
}

static int tick(NgMachine *m)
{
    NgState *s = &m->state;
    --s->main_pending;
    ++s->cycle;
    if (s->cycle == s->raster_at) {
        if (s->vmode & 0x10) {
            s->irq |= 2;
            emit(m, NG_IRQ_RAISE, NG_VIDEO, NG_LSPC, 0x68, 0, 0, 2);
        }
        if (s->vmode & 0x80) raster_reload(m);
    }
    unsigned phase = (unsigned)((s->cycle + s->frame_phase) % NG_FRAME_CYCLES);
    if (phase == VBLANK_RELOAD && (s->vmode & 0x40)) raster_reload(m);
    if (s->irq_late && --s->irq_late == 0) s->irq |= 4;
    if (phase == VBLANK_IRQ - FRAME_LEAD) {
        /* Frame boundary: the BIOS (and the movie contract) samples the pads at
         * VBlank, so the frame counter and the movie input advance here, not at
         * the top of the visible scan.  This matches the reference capture's
         * "end of frame N" boundary (it is taken at VBlank). */
        s->input_vblank = s->input;
        s->irq_late = (uint8_t)(VBLANK_IRQ_LATENCY + FRAME_LEAD);   /* MAME's V-int reaches the CPU this many cycles after the LSPC raises it */
        emit(m, NG_IRQ_RAISE, NG_VIDEO, NG_LSPC, 0x64, 0, 0, 1);
        m->picture_ready = m->scanout && m->scanned == NG_HEIGHT;
        ++s->frame;
        if (m->bios_hle) ng_bios_hle_frame(m);
        emit(m, NG_FRAME, NG_VIDEO, NG_NONE, 0, 0, 0, (uint32_t)s->frame);
    }
    /* Auto animation ticks once per frame.  MAME schedules the timer at
     * VSSTART (line 256, inside VBlank): the counter is already advanced when
     * the next visible scan starts, so ticking at the first visible line (16)
     * gives the same value on every drawn line and at the frame capture. */
    if (phase == FIRST_VISIBLE * NG_LINE_CYCLES) {
        if (!s->anim_timer) {
            s->anim_timer = (uint8_t)(s->vmode >> 8);
            ++s->anim;
        } else --s->anim_timer;
        emit(m, NG_ANIMATION, NG_VIDEO, NG_LSPC, 6, 6, 2, s->anim_timer << 8 | s->anim);
    }
    if (!(phase % NG_LINE_CYCLES)) video_boundary(m, phase / NG_LINE_CYCLES);
    /* Commit MOVE writes in the final bus phase, after any scanline
     * boundary reached while the instruction was still executing. */
    if (s->video_write_count && s->main_pending <= 2) {
        for (unsigned i = 0; i < s->video_write_count; ++i) {
            const NgVideoWrite *write = &s->video_writes[i];
            ng68k_bus_write(&m->main.cpu, write->address, write->size, write->value);
        }
        memset(s->video_writes, 0, sizeof s->video_writes);
        s->video_write_count = 0;
    }
    if (!m->audio_lazy && s->cycle >= s->audio.next) {
        if (ng_skip_audio) s->audio.next += 216;
        else ng_ym_sample(&s->audio, sample_read, m, m->pcm, m->pcm_user);
    }
    if (s->cycle >= s->watchdog_at) ng_reset(m);
    if (!m->sound.fault && s->zcycle * 3 < s->cycle) {
        sound_step(m);
        return 1;
    }
    return 0;
}

/* Number of upcoming ticks in which none of the hardware event checks of tick()
 * can fire (the sound CPU is scheduled separately by ng_step).  Skipping them in
 * bulk avoids the per-cycle frame-phase modulo; the result is bit-identical to
 * ticking one by one. */
static uint64_t quiet_ticks(NgMachine *m)
{
    const NgState *s = &m->state;
    if (s->irq_late) return 0;
    const uint64_t sample = m->audio_lazy ? UINT64_MAX : s->audio.next;   /* made in blocks: not an event */
    if (sample <= s->cycle || s->watchdog_at <= s->cycle) return 0;
    /* The line, V-blank, raster, audio and watchdog events only depend on these inputs: their horizon (absolute
     * cycle of the first event) is kept until one of them changes or the clock goes back (state load). */
    struct QuietCache *q = &m->quiet;
    if (!q->valid || q->raster_at != s->raster_at || q->watchdog_at != s->watchdog_at ||
        q->audio_next != sample || q->frame_phase != s->frame_phase || s->cycle < q->cycle || s->cycle >= q->horizon) {
        unsigned phase = (unsigned)((s->cycle + s->frame_phase) % NG_FRAME_CYCLES);
        uint64_t k = NG_LINE_CYCLES - phase % NG_LINE_CYCLES - 1;
        if (phase < VBLANK_RELOAD && VBLANK_RELOAD - phase - 1 < k) k = VBLANK_RELOAD - phase - 1;
        if (phase < VBLANK_IRQ - FRAME_LEAD && VBLANK_IRQ - FRAME_LEAD - phase - 1 < k) k = VBLANK_IRQ - FRAME_LEAD - phase - 1;
        if (s->raster_at > s->cycle && s->raster_at - s->cycle - 1 < k) k = s->raster_at - s->cycle - 1;
        if (sample - s->cycle - 1 < k) k = sample - s->cycle - 1;
        if (s->watchdog_at - s->cycle - 1 < k) k = s->watchdog_at - s->cycle - 1;
        q->valid = 1;
        q->raster_at = s->raster_at;
        q->watchdog_at = s->watchdog_at;
        q->audio_next = sample;
        q->frame_phase = s->frame_phase;
        q->cycle = s->cycle;
        q->horizon = s->cycle + k + 1;   /* the cycle of the first event: k quiet ticks before it */
    }
    uint64_t k = q->horizon - s->cycle - 1;
    /* Pending MOVE writes commit once two cycles or less remain in the instruction. */
    if (s->video_write_count) {
        uint64_t room = s->main_pending > 3 ? s->main_pending - 3 : 0;
        if (room < k) k = room;
    }
    return k;
}

int ng_step(NgMachine *m)
{
    NgState *s = &m->state;
    if (!s->main_pending && !main_instruction(m)) return 0;
    while (s->main_pending) {
        uint64_t k = quiet_ticks(m);
        if (k > s->main_pending) k = s->main_pending;
        if (!k) {
            tick(m);
            continue;
        }
        if (!m->sound.fault) {
            /* The sound CPU steps on the first cycle that passes it: when that
             * cycle is a quiet one, the sound step is all tick() would do. */
            uint64_t due = s->zcycle * 3;
            uint64_t n = due > s->cycle ? due - s->cycle + 1 : 1;
            if (n <= k) {
                s->main_pending -= (uint32_t)n;
                s->cycle += n;
                sound_step(m);
                continue;
            }
        }
        s->main_pending -= (uint32_t)k;
        s->cycle += k;
    }
    return !m->sound.fault;
}

#ifdef NG_NATIVE
/* The sound CPU from `zcycle` up to `end` or its next timer, in compiled
 * regions: same states as sound_step one by one.  Returns 0 when sound_step
 * has to run the next instruction (interrupt, port, banked code, RAM). */
static int sound_chain(NgMachine *m, uint64_t end)
{
    z80_t *c = &m->sound;
    NgState *s = &m->state;
    if (ng_native_off || c->nmi || c->halted || c->ei_delay || c->fault || m->observe) return 0;
    uint64_t limit = end;
    for (unsigned i = 0; i < 2; ++i)
        if (s->ym_at[i] && s->ym_at[i] < limit) limit = s->ym_at[i];
    if (s->zcycle * 3 >= limit || ((s->ym_status & 3) && c->iff1)) return 0;
    c->irq = !!(s->ym_status & 3);
    const uint64_t before = c->cycles, stop = before + ((limit + 2) / 3 - s->zcycle);
    if (c->pc >= 0xf800u) z80_ram_run(c, s->zram, stop);
    else ng_z80_sound_run(c, stop);
    s->zcycle += c->cycles - before;
    if (c->cycles != before) ++m->sound_native;
    return c->cycles != before;
}
#endif

/* The samples due up to cycle `upto`.  Only the sound CPU sees the sound chip,
 * so without an observer they are made in blocks: before it writes a register or
 * reads the end flags, and at the end of the frame. */
static void audio_catch_up(NgMachine *m, uint64_t upto)
{
    if (ng_skip_audio) {
        if (m->state.audio.next <= upto)
            m->state.audio.next += (upto - m->state.audio.next) / 216u * 216u + 216u;
        return;
    }
    while (m->state.audio.next <= upto)
        ng_ym_sample(&m->state.audio, sample_read, m, m->pcm, m->pcm_user);
}

/* Runs the sound CPU through the cycles up to `end`, exactly where ng_step
 * would have: on the first cycle that passes it, one instruction per cycle. */
static void sound_catch_up(NgMachine *m, uint64_t end)
{
    NgState *s = &m->state;
    const uint64_t now = s->cycle;
    while (!m->sound.fault) {
        uint64_t due = s->zcycle * 3;
        uint64_t at = (due > m->sound_floor ? due : m->sound_floor) + 1;
        if (at > end) break;
#ifdef NG_NATIVE
        if (due >= m->sound_floor && sound_chain(m, end)) continue;
#endif
        s->cycle = m->sound_floor = at;
        sound_step(m);
    }
    s->cycle = now;
    if (m->sound_floor < end) m->sound_floor = end;
}

/* A frame without an observer: the 68000 runs instruction after instruction up
 * to the next hardware event; the sound CPU only catches up before an event or
 * when the 68000 reaches something they share.  Same states as ng_step. */
static int run_frame(NgMachine *m)
{
    NgState *s = &m->state;
    const uint64_t frame = s->frame;
    m->sound_floor = s->cycle;
    m->sound_lazy = m->audio_lazy = 1;
    if (!s->armed_read) {
        /* Work RAM, and the P ROM past the vectors the BIOS can swap: the
         * same bytes as the bus functions, without the call. */
        const uint32_t p = m->rom.p.size < 0x100000 ? m->rom.p.size : 0x100000;
        m->main.ram_page = 1;
        m->main.rom = m->rom.p.bytes;
        m->main.rom_len = p > 0x81 ? p - 0x81 : 0;
    }
    int ok = 1;
    do {
        if (!s->main_pending && !main_execute(m)) {
            ok = 0;
            break;
        }
        do {
            uint64_t k = quiet_ticks(m);
            if (k >= s->main_pending) {
                s->cycle += s->main_pending;
                s->main_pending = 0;
            } else if (k) {
                s->cycle += k;
                s->main_pending -= (uint32_t)k;
            } else {
                sound_catch_up(m, s->cycle);
                m->sound_lazy = 0;   /* the event does its own sound step, in order */
                tick(m);
                m->sound_lazy = 1;
                m->sound_floor = s->cycle;
            }
        } while (s->main_pending);
    } while (s->frame == frame && !m->sound.fault);
    sound_catch_up(m, s->cycle);
    audio_catch_up(m, s->cycle);
    m->sound_lazy = m->audio_lazy = 0;
    m->main.ram_page = NG68K_CLOSED;
    m->main.rom_len = 0;
    return ok && !m->sound.fault;
}

int ng_step_sound(NgMachine *m)
{
    NgState *s = &m->state;
    int stepped = 0;
    do {
        if (!s->main_pending && !main_instruction(m)) return 0;
        stepped = tick(m);
    } while (!stepped && !m->sound.fault);
    return !m->sound.fault;
}

int ng_frame(NgMachine *m)
{
    if (!m->observe) return run_frame(m);
    uint64_t n = m->state.frame;
    do {
        if (!ng_step(m)) return 0;
    } while (m->state.frame == n);
    return 1;
}

static uint8_t video_rom(NgMachine *m, NgRom rom, NgDomain domain, uint32_t off, unsigned n)
{
    if (!rom.size) return 0;
    if (off >= rom.size) off %= rom.size;
    if (!m->observe) return rom.bytes[off];
    uint32_t value = rom.bytes[off];
    if (m->observe) {
        for (unsigned i = 1; i < n; ++i) value = value << 8 | rom.bytes[(off + i) % rom.size];
        emit(m, NG_READ, NG_VIDEO, domain, off, off, n, value);
    }
    return rom.bytes[off];
}

static uint32_t color(const NgMachine *m, uint16_t word, int shadow)
{
    unsigned r = ((word >> 7) & 30) | ((word >> 14) & 1);
    unsigned g = ((word >> 3) & 30) | ((word >> 13) & 1);
    unsigned b = ((word << 1) & 30) | ((word >> 12) & 1);
    const uint8_t *dac = m->dac[(word >> 15) | (shadow ? 2 : 0)];
    return 0xff000000u | ((uint32_t)dac[r] << 16) | ((uint32_t)dac[g] << 8) | dac[b];
}

/* Eight pixels at once: byte k of `pixels` is the colour number of row[k], and
 * a zero leaves what is there. */
static inline void paint8(uint16_t *row, uint64_t pixels, unsigned palette)
{
    typedef uint8_t Bytes __attribute__((vector_size(8)));
    typedef uint16_t Pens __attribute__((vector_size(16)));
    Bytes bytes;
    memcpy(&bytes, &pixels, sizeof bytes);
    const Pens pen = __builtin_convertvector(bytes, Pens);
    Pens old;
    memcpy(&old, row, sizeof old);
    const Pens clear = (Pens)(pen == 0);
    const Pens out = (old & clear) | ((pen + (uint16_t)palette) & ~clear);
    memcpy(row, &out, sizeof out);
}

static void fixed_row(NgMachine *m, unsigned y, uint16_t *row)
{
    const NgState *s = &m->state;
    unsigned cart = !!(s->sys & 0x20);
    NgRom rom = cart ? m->rom.s : m->rom.sfix;
    if (!rom.size) return;
    static const unsigned offsets[] = {16, 24, 0, 8};
    for (unsigned x = 0; x < NG_WIDTH / 8; ++x) {
        uint16_t word = video_vram_read(m, 0x7000 + x * 32 + y / 8);
        unsigned addr = (word & 0xfff) * 32 + (y & 7);
        unsigned pens = (word >> 12) * 16;
        if (!m->observe && addr + 24 < rom.size) {   /* the four bytes of the row are inside the ROM: no per-byte wrap or event */
            const uint8_t *src = rom.bytes + addr;
            uint64_t v = src[16] | (uint32_t)src[24] << 8 | (uint32_t)src[0] << 16 | (uint32_t)src[8] << 24;
            if (!v) continue;   /* most of the fixed layer is transparent */
            v = (v | v << 16) & 0x0000ffff0000ffffull;   /* one nibble per byte */
            v = (v | v << 8) & 0x00ff00ff00ff00ffull;
            v = (v | v << 4) & 0x0f0f0f0f0f0f0f0full;
            paint8(row + x * 8, v, pens);
            continue;
        }
        for (unsigned i = 0; i < 4; ++i) {
            uint8_t pix = video_rom(m, rom, cart ? NG_S : NG_SFIX, addr + offsets[i], 1);
            if (pix & 15) row[x * 8 + i * 2] = pens + (pix & 15);
            if (pix >> 4) row[x * 8 + i * 2 + 1] = pens + (pix >> 4);
        }
    }
}

static int sprite_visible(unsigned line, unsigned y, unsigned height)
{
    return !height || height >= 32 || ((line - y) & 511) < height * 16;
}

static unsigned list_base(unsigned line)
{
    return (line & 1) ? 0x8680 : 0x8600;
}

/* The sprites covering `line`, in order, eight tested at once: a sprite covers
 * it when (line - y) modulo 512 is below its number of lines. */
static unsigned match_sprites(const NgMachine *m, unsigned line, uint16_t *list)
{
    typedef uint16_t Lanes __attribute__((vector_size(16)));
    unsigned active = 0;
    for (unsigned base = 0; base < SPRITES_PAD; base += 8) {
        Lanes y, lines;
        memcpy(&y, m->chain_y + base, sizeof y);
        memcpy(&lines, m->chain_lines + base, sizeof lines);
        const Lanes hit = (Lanes)((((uint16_t)line - y) & 511) < lines);
        uint64_t half[2];
        memcpy(half, &hit, sizeof half);
        if (!(half[0] | half[1])) continue;
        for (unsigned k = 0; k < 8; ++k) {
            if (!hit[k]) continue;
            list[active++] = (uint16_t)(base + k);
            if (active == LINE_SPRITES) return active;
        }
    }
    return active;
}

static void select_sprites(NgMachine *m, unsigned line, uint16_t *list)
{
    unsigned active = 0;
    if (!m->observe) {
        /* No observer: the vertical words are not read one by one every line; the chain (sticky bit) is resolved once
         * per change of the table, found by comparing it with the copy it was built from. */
        const uint16_t *vertical = m->state.vram + 0x8200;
        if (!m->chain_ok || memcmp(vertical, m->ycopy, sizeof m->ycopy)) {
            unsigned y = 0, height = 0;
            for (unsigned i = 0; i < SPRITES; ++i) {
                if (!(vertical[i] & 0x40)) {
                    y = (512 - (vertical[i] >> 7)) & 511;
                    height = vertical[i] & 63;
                }
                m->chain_y[i] = (uint16_t)y;
                m->chain_lines[i] = (uint16_t)(height >= 32 ? 512 : height * 16);
            }
            memcpy(m->ycopy, vertical, sizeof m->ycopy);
            m->chain_ok = 1;
        }
        active = match_sprites(m, line, list);
    } else {
        unsigned y = 0, height = 0;
        for (unsigned i = 0; i < SPRITES && active < LINE_SPRITES; ++i) {
            uint16_t vertical = video_vram_read(m, 0x8200 + i);
            if (!(vertical & 0x40)) {
                y = (512 - (vertical >> 7)) & 511;
                height = vertical & 63;
            }
            if (height && sprite_visible(line, y, height)) list[active++] = (uint16_t)i;
        }
    }
    memset(list + active, 0, (LINE_SPRITES + 1 - active) * sizeof *list);
}

/* bit k of the index -> byte k (a constant table: no lazy initialisation, so no race between machines run in threads) */
#define BS(b) ((uint64_t)((b) >> 0 & 1) << 0 | (uint64_t)((b) >> 1 & 1) << 8 | (uint64_t)((b) >> 2 & 1) << 16 | \
               (uint64_t)((b) >> 3 & 1) << 24 | (uint64_t)((b) >> 4 & 1) << 32 | (uint64_t)((b) >> 5 & 1) << 40 | \
               (uint64_t)((b) >> 6 & 1) << 48 | (uint64_t)((b) >> 7 & 1) << 56)
#define BS4(b) BS(b), BS((b) + 1), BS((b) + 2), BS((b) + 3)
#define BS16(b) BS4(b), BS4((b) + 4), BS4((b) + 8), BS4((b) + 12)
#define BS64(b) BS16(b), BS16((b) + 16), BS16((b) + 32), BS16((b) + 48)
static const uint64_t byte_spread[256] = { BS64(0), BS64(64), BS64(128), BS64(192) };

static inline __attribute__((always_inline)) uint16_t sprite_word(NgMachine *m, const int watched, unsigned word)
{
    return watched ? video_vram_read(m, word) : m->state.vram[word];
}

/* `watched` is a constant in each of the two copies, so that the unobserved one
 * does not ask again at every word whether somebody listens. */
static inline __attribute__((always_inline))
void paint_sprites(NgMachine *m, unsigned line, const uint16_t *list, uint16_t *row, const int watched)
{
    static const uint16_t zoom_mask[] = {
        0x0080, 0x0880, 0x0888, 0x2888, 0x288a, 0x2a8a, 0x2aaa, 0xaaaa,
        0xaaea, 0xbaea, 0xbaeb, 0xbbeb, 0xbbef, 0xfbef, 0xfbff, 0xffff
    };
    NgState *s = &m->state;
    if (!m->rom.c.size || !m->rom.lo.size) return;
    const uint32_t lo_mask = m->rom.lo.size - 1;
    unsigned x = 0, y = 0, h = 0, width = 0, zoom_y = 0;
    unsigned count = LINE_SPRITES;
    while (count && !list[count - 1]) --count;
    if (count < LINE_SPRITES) ++count;
    for (unsigned j = 0; j < count; ++j) {
        unsigned i = list[j] & 0x1ff;
        if (watched && list == s->vram + list_base(line))   /* the list is that VRAM line: re-reading it only emits the events */
            i = sprite_word(m, watched, list_base(line) + j) & 0x1ff;
        uint16_t vertical = sprite_word(m, watched, 0x8200 + i);
        uint16_t zoom = sprite_word(m, watched, 0x8000 + i);
        if (vertical & 0x40) x = (x + width) & 511;
        else {
            x = sprite_word(m, watched, 0x8400 + i) >> 7;
            y = (512 - (vertical >> 7)) & 511;
            h = vertical & 63;
            zoom_y = zoom & 255;
        }
        width = ((zoom >> 8) & 15) + 1;
        unsigned dy = (line - y) & 511;
        if (!sprite_visible(line, y, h)) continue;
        if (x >= NG_WIDTH && x <= 496) continue;
        unsigned backwards = dy >> 8;
        unsigned zy = (dy & 255) ^ (backwards ? 255 : 0);
        if (h > 32) {
            unsigned repeat = 2 * (zoom_y + 1);
            zy %= repeat;
            if (zy > zoom_y) {
                zy = repeat - 1 - zy;
                backwards ^= 1;
            }
        }
        unsigned line_tile = watched ? video_rom(m, m->rom.lo, NG_LO, zoom_y * 256 + zy, 1)
                                   : m->rom.lo.bytes[(zoom_y * 256 + zy) & lo_mask];
        unsigned tile = (line_tile >> 4) ^ (backwards ? 31 : 0);
        unsigned py = (line_tile & 15) ^ (backwards ? 15 : 0);
        unsigned cell = i * 64 + tile * 2;
        uint16_t attr = sprite_word(m, watched, cell + 1);
        unsigned code = sprite_word(m, watched, cell) | ((attr & 0xf0u) << 12);
        if (!(s->vmode & 8)) {
            unsigned mask = attr & 8 ? 7 : attr & 4 ? 3 : 0;
            code = (code & ~mask) | (s->anim & mask);
        }
        if (attr & 2) py ^= 15;
        unsigned base = code * 128 + py * 4;
        if (base >= m->rom.c.size) base %= m->rom.c.size;
        unsigned dst = x;
        uint16_t mask = zoom_mask[width - 1];
        for (unsigned half = 0; half < 2; ++half) {
            unsigned src = base + ((half ^ (attr & 1)) ? 0 : 64);
            if (src >= m->rom.c.size) src %= m->rom.c.size;
            uint8_t planes[4];
            if (src + 4 <= m->rom.c.size) memcpy(planes, m->rom.c.bytes + src, 4);
            else for (unsigned j = 0; j < 4; ++j) planes[j] = m->rom.c.bytes[(src + j) % m->rom.c.size];
            if (watched) video_rom(m, m->rom.c, NG_C, src, 4);
            unsigned hmask = (mask >> (8 - half * 8)) & 0xff;   /* bit (7 - p) selects pixel p */
            if (!(planes[0] | planes[1] | planes[2] | planes[3])) {
                dst = (dst + (unsigned)__builtin_popcount(hmask)) & 511;   /* fully transparent half */
                continue;
            }
            uint64_t pixels = byte_spread[planes[0]] | byte_spread[planes[2]] << 1 |
                              byte_spread[planes[1]] << 2 | byte_spread[planes[3]] << 3;
            if (attr & 1) pixels = __builtin_bswap64(pixels);   /* byte p: the p-th pixel on screen */
            unsigned pal = (attr >> 8) * 16;
            if (hmask == 0xff && dst <= ROW_PENS - 8) {   /* full width, no wrap */
                paint8(row + dst, pixels, pal);
                dst = (dst + 8) & 511;
                continue;
            }
            for (unsigned p = 0; p < 8; ++p) {
                if (!(hmask & (0x80u >> p))) continue;
                unsigned pixel = (pixels >> (p * 8)) & 15;
                if (pixel) row[dst] = (uint16_t)(pal + pixel);
                dst = (dst + 1) & 511;
            }
        }
    }
}

static void sprite_row(NgMachine *m, unsigned line, const uint16_t *list, uint16_t *row)
{
    const uint32_t lo = m->rom.lo.size;
    if (m->observe || (lo & (lo - 1)) || lo < 0x10000) paint_sprites(m, line, list, row, 1);
    else paint_sprites(m, line, list, row, 0);
}

static void scan_row(NgMachine *m, unsigned line, const uint16_t *list, uint32_t *pixels)
{
    const NgState *s = &m->state;
    uint16_t pens[ROW_PENS];   /* sprites wrap at 512: only the first NG_WIDTH are shown */
    unsigned bank = s->sys >> 7;
    for (unsigned x = 0; x < ROW_PENS; ++x) pens[x] = 0xfff;
    sprite_row(m, line, list, pens);
    fixed_row(m, line, pens);
    const uint16_t *palette = s->palette[bank];
    unsigned shadow = s->sys & 1;
    if (!m->lut_init || m->lut_shadow != shadow) {   /* the shadow bit changes every colour: start the cache over */
        memset(m->lut_word, 0xff, sizeof m->lut_word);
        m->lut_init = 1;
        m->lut_shadow = (uint8_t)shadow;
    }
    uint32_t *lut = m->lut[bank & 1], *lut_word = m->lut_word[bank & 1];
    if (m->observe) {
        for (unsigned x = 0; x < NG_WIDTH; ++x) {
            const unsigned pen = pens[x];
            emit(m, NG_READ, NG_VIDEO, NG_PALETTE, pen * 2, bank * 0x2000 + pen * 2, 2, palette[pen]);
        }
    }
    for (unsigned x = 0; x < NG_WIDTH; ++x) {
        const unsigned pen = pens[x];
        const uint16_t word = palette[pen];
        if (__builtin_expect(lut_word[pen] != word, 0)) {
            lut_word[pen] = word;
            lut[pen] = color(m, word, shadow);
        }
        pixels[x] = lut[pen];
    }
}

static void video_boundary(NgMachine *m, unsigned line)
{
    NgState *s = &m->state;
    if (m->scanout && line > FIRST_VISIBLE && line <= FIRST_VISIBLE + NG_HEIGHT) {
        unsigned y = line - 1 - FIRST_VISIBLE;
        if (!y) m->scanned = 0;
#ifdef NG_VIDEO_CAPTURE
        if (ng_video_capture_hook)
            ng_video_capture_hook(m, line - 1);
        else
#endif
        scan_row(m, line - 1, s->vram + list_base(line - 1),
                 m->picture[s->frame & 1] + y * NG_WIDTH);
        ++m->scanned;
    }
    emit(m, NG_SCANLINE, NG_VIDEO, NG_LSPC, line, list_base(line) * 2, 0, s->vmode);
    uint16_t active[LINE_SPRITES + 1];
    select_sprites(m, line, active);
    for (unsigned i = 0; i <= LINE_SPRITES; ++i) {
        unsigned word = list_base(line) + i;
        s->vram[word] = active[i];
        emit(m, NG_WRITE, NG_VIDEO, NG_VRAM, word, word * 2, 2, active[i]);
    }
}

void ng_scanout(NgMachine *m, int enabled)
{
    if (m->scanout != !!enabled) {
        m->scanout = !!enabled;
        m->picture_ready = 0;
        m->scanned = 0;
    }
}

const uint32_t *ng_picture(const NgMachine *m)
{
    return m->picture_ready ? m->picture[(m->state.frame - 1) & 1] : NULL;
}

const uint8_t *ng_dac_table(const NgMachine *m) { return &m->dac[0][0]; }

void ng_render_line(NgMachine *m, unsigned line, uint32_t pixels[NG_WIDTH])
{
    NgObserve observer = m->observe;
    m->observe = NULL;
    uint16_t list[LINE_SPRITES + 1];
    select_sprites(m, line, list);
    scan_row(m, line, list, pixels);
    m->observe = observer;
}

void ng_prepare_line_list(NgMachine *m, unsigned line)
{
    uint16_t list[LINE_SPRITES + 1];
    select_sprites(m, line, list);
    unsigned base = list_base(line);
    for (unsigned i = 0; i <= LINE_SPRITES; i++) m->state.vram[base + i] = list[i];
}

void ng_render(NgMachine *m, uint32_t pixels[NG_WIDTH * NG_HEIGHT])
{
    NgObserve observer = m->observe;
    m->observe = NULL;
    for (unsigned y = 0; y < NG_HEIGHT; ++y) {
        unsigned line = y + FIRST_VISIBLE;
        uint16_t list[LINE_SPRITES + 1];
        select_sprites(m, line, list);
        scan_row(m, line, list, pixels + y * NG_WIDTH);
    }
    m->observe = observer;
}
