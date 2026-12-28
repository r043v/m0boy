#include <stdio.h>
#include <stdlib.h>
#include "saturn_devices.h"
#include "saturn_pack.h"

#include <string.h>

// Command-level HLE of the Saturn CD block. Timed reads keep only sector addresses in machine state
// and fetch the actual bytes from the shared image on transfer.
#define REG_HIRQ 0x08u
#define REG_MASK 0x0cu
#define REG_CR1 0x18u
#define REG_CR2 0x1cu
#define REG_CR3 0x20u
#define REG_CR4 0x24u

// Approximate host handshake latency, separate from mechanical and sector timing.

#define HIRQ_CMOK 0x0001u
#define HIRQ_DRDY 0x0002u
#define HIRQ_CSCT 0x0004u
#define HIRQ_BFUL 0x0008u
#define HIRQ_PEND 0x0010u
#define HIRQ_DCHG 0x0020u
#define HIRQ_SCDQ 0x0400u
#define HIRQ_EHST 0x0080u
#define HIRQ_ECPY 0x0100u
#define HIRQ_MPED 0x0800u
#define HIRQ_ESEL 0x0040u
#define HIRQ_EFLS 0x0200u

#define ST_BUSY 0x00u
#define ST_PAUSE 0x01u
#define ST_PLAY 0x03u
#define ST_STANDBY 0x02u
#define ST_NODISC 0x07u
#define ST_SEEK 0x04u
#define ST_OPEN 0x06u
#define ST_WAIT 0x80u
#define FAD_ORIGIN 150u
#define SECTOR_USER 2048u

// Diagnostic override (unit fixtures cannot spend the ~3M-cycle real seek of a step budget):
// the seek completes instantly and the pending stream is delivered in one burst instead of 150 sectors/s.
static int drive_fast(void)
{
    static int v = -1;
    if (v < 0) v = getenv("DEEPEEL_SAT_DRIVE_FAST") != NULL;
    return v;
}

// SATURN_CD_SPEED=2..64: a data sector, a seek and the end of a read take that many times less.  Music keeps its speed.
// The original drive (1) unless asked: a recorded movie only holds with it.
static unsigned faster(uint64_t cycles)
{
    static unsigned speed;
    if (!speed) {
        const char *text = getenv("SATURN_CD_SPEED");
        const long asked = text ? atol(text) : 1;
        speed = asked < 1 ? 1u : asked > 64 ? 64u : (unsigned)asked;
    }
    if (speed == 1u || !cycles) return (unsigned)cycles;
    return cycles > speed ? (unsigned)(cycles / speed) : 1u;
}

static uint16_t reg_get(const Saturn *s, unsigned reg)
{
    return (uint16_t)(s->state.cd[reg] << 8 | s->state.cd[reg + 1]);
}

static void reg_set(Saturn *s, unsigned reg, uint16_t value)
{
    s->state.cd[reg] = (uint8_t)(value >> 8);
    s->state.cd[reg + 1] = (uint8_t)value;
}

// Convert Saturnus CDB clocks (11.2896 MHz, scaled by the SMPC clock divisor) to SH-2 master cycles.
// The NTSC and PAL master constants (65536 x dot clock x divisor: 26.874/28.636 MHz and 26.6875/28.4375 MHz,
// ST-169 table 1.1) are the ones Saturnus passes to CDB_SetClockRatio.
// Constant denominators on both clocks so the division compiles to a multiplication (this runs at every device deadline).
static inline unsigned cd_clocks_div(unsigned clocks, const unsigned long long master, const unsigned long long den)
{
    return (unsigned)(((uint64_t)clocks * master + den - 1) / den);
}
static unsigned cd_clocks(const Saturn *s, unsigned clocks)
{
    if (saturn_is_pal(s))
        return s->state.smpc_dot352 ? cd_clocks_div(clocks, 1734687500ull, 11289600ull * 61u) : cd_clocks_div(clocks, 1734687500ull, 11289600ull * 65u);
    return s->state.smpc_dot352 ? cd_clocks_div(clocks, 1746818182ull, 11289600ull * 61u) : cd_clocks_div(clocks, 1746818182ull, 11289600ull * 65u);
}

// Saturnus raises the command's base HIRQ (usually CMOK) after 84 CDB clocks, then some
// commands wait further CMD_EAT_CLOCKS before raising a secondary flag (ESEL, DRDY, EHST...).
static void delayed_hirq(Saturn *s, unsigned clocks, uint16_t bits)
{
    SaturnCd *cd = &s->state.cdb;
    const unsigned cycles = cd_clocks(s, clocks);
    if (!cd->delayed_hirq_cycles || cycles <= cd->delayed_hirq_cycles) {
        cd->delayed_hirq = bits;
        cd->delayed_hirq_cycles = cycles;
    } else {
        cd->delayed_hirq |= bits;
    }
}

static uint32_t disc_sectors(const Saturn *s)
{
    if (!s->disc || !s->disc_sector) return 0;
    const SaturnToc *toc = s->disc_toc;
    if (toc && toc->count >= 2 && (toc->track[1] >> 24) == 0x41)
        return (toc->count >= 3 ? toc->track[2] & 0xffffffu : toc->lead_out) - FAD_ORIGIN;
    return (uint32_t)(s->disc_size / s->disc_sector);
}

// Whether `fad` belongs to a CD-DA (audio) track.  Audio tracks are not loaded into host buffers:
// the pickup still advances through them at the real-time sector pace and raises play-end at the end.
static int fad_is_audio(const Saturn *s, uint32_t fad)
{
    const SaturnToc *toc = s->disc_toc;
    if (!toc || !toc->count) return 0;
    unsigned i = 0;
    while (i + 1 < toc->count && fad >= (toc->track[i + 1] & 0xffffffu)) i++;
    if (fad < (toc->track[i] & 0xffffffu)) return 0;
    return ((toc->track[i] >> 24) & 0x40u) == 0;
}


// Byte `offset` of the user data of the data track (sector = offset / 2048), or -1 past the end of the image.
static int disc_byte(const Saturn *s, uint32_t offset)
{
    const SaturnToc *toc = s->disc_toc;
    const uint32_t fad = FAD_ORIGIN + offset / SECTOR_USER;
    if (toc && toc->count >= 2 && (toc->track[1] >> 24) == 0x41 && fad >= (toc->track[1] & 0xffffffu)) {
        const uint8_t *bin = toc->mode2_bin ? toc->mode2_bin : s->disc;
        const size_t size = toc->mode2_bin ? toc->mode2_size : s->disc_size;
        const uint64_t sector = (uint64_t)toc->mode2_index + fad - (toc->track[1] & 0xffffffu);
        // The 2048-byte transfer starts after sync, header and the duplicated XA subheader.
        const uint64_t at = sector * 2352u + 24u + offset % SECTOR_USER;
        if (!bin || at >= size) return -1;
        saturn_disc_need(toc, bin + at, 1);
        return bin[at];
    }
    const uint64_t at = (uint64_t)(offset / SECTOR_USER) * s->disc_sector + s->disc_header + offset % SECTOR_USER;
    if (!s->disc || at >= s->disc_size) return -1;
    saturn_disc_need(toc, s->disc + at, 1);
    return s->disc[at];
}

static void sync(Saturn *s)
{
    reg_set(s, REG_HIRQ, s->state.cdb.hirq);
    // The interrupt output follows HIRQ & HIRQMASK; the SCU latches it on the rising edge (external interrupt 0).
    const uint8_t line = (s->state.cdb.hirq & reg_get(s, REG_MASK)) != 0;
    if (line && !s->state.cdb.irq_line) saturn_raise_ext0(s);
    s->state.cdb.irq_line = line;
}

static uint32_t lead_out_fad(const Saturn *s);

// CR1 bit 7 (Saturnus CurPosInfo.is_cdrom): the pickup sits on a CD-ROM (data) sector — true whenever the current
static void respond_status(Saturn *s)
{
    const SaturnCd *cd = &s->state.cdb;
    if (cd->startup_cycles) {
        reg_set(s, REG_CR1, 0x0080);
        reg_set(s, REG_CR2, 0xffff);
        reg_set(s, REG_CR3, 0xffff);
        reg_set(s, REG_CR4, 0xffff);
        return;
    }
    // CR2 is CONTROL/ADR followed by the binary track number.
    const SaturnToc *toc = s->disc_toc;
    unsigned track = 1;
    if (toc)
        while (track < toc->count && cd->fad >= (toc->track[track] & 0xffffffu)) ++track;
    const unsigned control = toc && toc->count ? toc->track[track - 1] >> 24 : 0x41;
    const unsigned lead_out = s->disc && cd->fad >= lead_out_fad(s);
    const unsigned data_track = s->disc && !lead_out && cd->fad >= FAD_ORIGIN &&
                                !cd->seek_cycles && cd->status != ST_SEEK && (control & 0x40);
    reg_set(s, REG_CR1, (uint16_t)(cd->status << 8 | data_track << 7 | s->state.cdx.repeat_count));
    reg_set(s, REG_CR2, (uint16_t)(control << 8 | (lead_out ? 0xaa : track)));
    reg_set(s, REG_CR3, (uint16_t)(0x0100 | (cd->fad >> 16 & 0xff)));
    reg_set(s, REG_CR4, (uint16_t)cd->fad);
    if (cd->status == ST_OPEN || cd->status == ST_NODISC) {   // no disc to report: every field is invalid (ST-162 4)
        reg_set(s, REG_CR1, (uint16_t)(cd->status << 8 | 0xff));
        reg_set(s, REG_CR2, 0xffff); reg_set(s, REG_CR3, 0xffff); reg_set(s, REG_CR4, 0xffff);
    }
}

static void respond_periodic_status(Saturn *s)
{
    respond_status(s);
    reg_set(s, REG_CR1, s->state.cdb.startup_cycles ? 0x2000 : (uint16_t)(reg_get(s, REG_CR1) | 0x2000));
}

static uint8_t disc_auth_type(const Saturn *s)
{
    static const char id[] = "SEGA SEGASATURN ";
    if (!s->disc) return 0;
    for (unsigned i = 0; i < sizeof id - 1; ++i)
        if (disc_byte(s, i) != id[i]) return 2;
    return 4;
}

// Keep each partition contiguous in the shared pool. Transfer offsets stay
// partition-relative when sectors arrive in a lower-numbered partition.
static unsigned partition_base(const SaturnCd *cd, unsigned part)
{
    unsigned base = 0;
    for (unsigned i = 0; i < part; ++i) base += cd->partition_size[i];
    return base;
}

static void drop_sectors(SaturnCd *cd, unsigned part, unsigned first, unsigned count)
{
    if (part >= SATURN_CD_SELECTORS || first >= cd->partition_size[part]) return;
    unsigned available = cd->partition_size[part] - first;
    if (count > available) count = available;
    first += partition_base(cd, part);
    memmove(cd->buf_fad + first, cd->buf_fad + first + count,
            (cd->buf_count - first - count) * sizeof cd->buf_fad[0]);
    cd->buf_count -= count;
    cd->partition_size[part] -= count;
}

static void reset_selectors(SaturnCd *cd, unsigned flags)
{
    if (flags & 4) {
        memset(cd->partition_size, 0, sizeof cd->partition_size);
        cd->buf_count = 0;
    }
    if (flags & 0x20) cd->device_filter = 0xff;
    for (unsigned i = 0; i < SATURN_CD_SELECTORS; ++i) {
        SaturnCdFilter *f = &cd->filters[i];
        if (flags & 0x10) *f = (SaturnCdFilter){ .yes = f->yes, .no = f->no };
        if (flags & 0x40) f->yes = i;
        if (flags & 0xa0) f->no = 0xff;
    }
}

static const uint8_t *sector_header(const Saturn *s, uint32_t fad)
{
    static const uint8_t empty[4] = {0};
    const SaturnToc *t = s->disc_toc;
    if (!t || t->count < 2 || t->track[1] >> 24 != 0x41 || fad < (t->track[1] & 0xffffffu)) return empty;
    const uint8_t *bin = t->mode2_bin ? t->mode2_bin : s->disc;
    size_t size = t->mode2_bin ? t->mode2_size : s->disc_size;
    uint64_t at = ((uint64_t)t->mode2_index + fad - (t->track[1] & 0xffffffu)) * 2352u + 16;
    if (!bin || at + 4 > size) return empty;
    saturn_disc_need(t, bin + at - 1, 5);
    return bin[at - 1] == 2 ? bin + at : empty;
}

// The 2352 bytes of a data sector, or NULL when the image keeps user data only.
static const uint8_t *raw_sector(const Saturn *s, uint32_t fad)
{
    const SaturnToc *t = s->disc_toc;
    const uint8_t *bin = s->disc;
    size_t size = s->disc_size;
    uint64_t index = fad - FAD_ORIGIN;
    if (t && t->count >= 2 && t->track[1] >> 24 == 0x41 && fad >= (t->track[1] & 0xffffffu)) {
        if (t->mode2_bin) { bin = t->mode2_bin; size = t->mode2_size; }
        index = (uint64_t)t->mode2_index + fad - (t->track[1] & 0xffffffu);
    } else if (s->disc_sector != 2352) return NULL;
    if (!bin || (index + 1) * 2352u > size) return NULL;
    saturn_disc_need(t, bin + index * 2352u, 2352);
    return bin + index * 2352u;
}

// ST-162 5.4: the part of a sector a transfer hands over, as set by CDC_SetSctLen.  At 2048 a mode 2 form 2 sector
// gives its 2324 bytes.  `start` is where it begins in the raw sector.
static unsigned sector_part(const Saturn *s, const uint8_t *raw, unsigned *start)
{
    static const uint16_t lengths[4] = { 2048, 2336, 2340, 2352 };
    const int mode2 = raw && raw[15] == 2;
    unsigned length = lengths[s->state.cdx.get_length];
    if (length == 2048 && mode2 && (raw[18] & 0x20)) length = 2324;
    if (start) *start = length > 2324 ? 2352u - length : mode2 ? 24u : 16u;
    return length;
}

static unsigned sector_length(const Saturn *s, uint32_t fad) { return sector_part(s, raw_sector(s, fad), NULL); }

static void route_sector(Saturn *s, uint32_t fad)
{
    SaturnCd *cd = &s->state.cdb;
    const uint8_t *h = sector_header(s, fad);
    unsigned n = cd->device_filter;
    for (unsigned hop = 0; hop < SATURN_CD_SELECTORS && n < SATURN_CD_SELECTORS; ++hop) {
        const SaturnCdFilter *f = &cd->filters[n];
        unsigned mode = f->mode;
        int match = (!(mode & 1) || h[0] == f->file) &&
                    (!(mode & 2) || h[1] == f->channel) &&
                    (!(mode & 4) || (h[2] & f->submask) == f->submode) &&
                    (!(mode & 8) || (h[3] & f->coding_mask) == f->coding);
        if ((mode & 16) && (mode & 15)) match = !match;
        if ((mode & 64) && fad - f->start >= f->range) match = 0;
        if (!match) { n = f->no; continue; }
        unsigned part = f->yes;
        if (part >= SATURN_CD_SELECTORS) return;
        unsigned at = partition_base(cd, part) + cd->partition_size[part];
        memmove(cd->buf_fad + at + 1, cd->buf_fad + at, (cd->buf_count - at) * sizeof cd->buf_fad[0]);
        cd->buf_fad[at] = fad;
        cd->partition_size[part]++;
        cd->buf_count++;
        {   // diagnostic: DEEPEEL_SAT_SECDELIV=1 logs every sector handed to the host buffer
            static int sd = -1;
            if (sd < 0) sd = getenv("DEEPEEL_SAT_SECDELIV") != NULL;
            if (sd) fprintf(stderr, "secdeliv f=%llu fad=%x clock=%llu\n", (unsigned long long)s->state.frame, fad, (unsigned long long)s->state.cycles);
        }
        return;
    }
}

// A play or a file read feeds the buffer as it has room: what does not fit stays pending (the drive keeps playing)
// and moves in when the host frees sectors.  The end of the stream goes busy for two report frames, then shows the
// pause state and raises PEND (and EFLS for a file read) — cd_end_pause below.
// Play and file reads run at the drive's pace (150 sectors/s at double speed).
#define REPORT_SECTOR_DELAY(s) cd_clocks((s), 17712u)
// Saturnus cdb.cpp clocks the drive on the 11,289,600 Hz CD master clock against the 28,636,360 Hz SH-2:
// after the last sector is buffered the drive still reports PLAY until the next short periodic report
// (17712 CD clocks), then BUSY for two periodic reports (187065 clocks each) before PEND/PAUSE.
#define CD_CLOCK_TO_SH2(clocks) ((unsigned)((uint64_t)(clocks) * 28636360u / 11289600u))
#define PLAY_END_DETECT_CYCLES CD_CLOCK_TO_SH2(17712u)
#define PERIODIC_REPORT_CYCLES CD_CLOCK_TO_SH2(187065u)
// One video frame / 2.5: the drive hands over 150 sectors per second at double speed.

// The emulated time the drive needs to hand over one sector of the stream at the configured speed.
// Saturnus paces the drive on the CD master clock (DriveCounter += (44100*256)/150), which is
// 28,636,360/150 = 190,909 SH-2 cycles at double speed.  The video frame here is 478,660 cycles at a
// nominal 60 Hz (28,719,600 Hz), so deriving the pace from the frame (478,660*2/5 = 191,464) adds
// 0.29 % per sector; use the CD clock instead.
// Saturnus starts its drive (ejected -> startup -> StartSeek) about 0.39 s after reset, so its startup seek ends in
// the PLAY phase -- where the sector clock starts -- this many master cycles after the end of startup_cycles
// (measured on the cdb.cpp reference: first PLAY sector tick at frame 89, 141k cycles into the frame).
// Kept in CD clocks so it follows the dot clock; 4680381 clocks = 11141330 cycles at 320 dots (re-measured 2026-12-19 against the
// reference REF_PERLOG report phase once CKCHG and the CD block clock were exact: the previous 11158547 cycles were 17.2k late).
#define SPIN_START_CLOCKS 4680381u

// Default on (DEEPEEL_SAT_SPIN=0 disables): keep the pickup "spinning" in Saturnus' PLAY phase so the short periodic report
// (SCDQ) follows the sector clock while paused, three per frame like the reference.  Once CKCHG and the CD block clock were
// exact and SPIN_START_CLOCKS re-measured, NiGHTS has 1 frame >5 % over 3000 (232 without) and the persistent 2.5-5 % screen
// offset after frame 2145 drops to 0.065 %.
static int spin_model(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("DEEPEEL_SAT_SPIN"); on = !(e && *e == '0'); }
    return on;
}
static unsigned sector_cycles(const Saturn *s)
{
    return cd_clocks(s, 75264u);   // 44100*256/150 CD clocks: a fixed time, so fewer SH-2 cycles on the 26.87 MHz 320-dot clock
}

// How long the pickup stays on a sector: 150 a second for data, 75 for music, 150 while it waits in place.
static unsigned pickup_period(const Saturn *s)
{
    const SaturnCd *cd = &s->state.cdb;
    if (!cd->pend_count) return sector_cycles(s);
    if (fad_is_audio(s, cd->pend_fad)) return sector_cycles(s) * 2u;
    // A game that lets sectors pile up plays a movie: full buffers before it starts would hang it (NiGHTS, from 8 times on).
    return cd->buf_count < SATURN_CD_BUFFER / 4u ? faster(sector_cycles(s)) : sector_cycles(s);
}

// Hardware model (default): the Sega Saturn Overview Manual (3.6, table 3.10) specifies the average access
// time from PLAY command accepted to PLAY status for a 1/3-stroke seek -- 15:00:00 to 35:00:00, i.e. 20
// minutes of disc, 90000 sectors at 75 sectors/s -- as 500 ms or less at double speed.  The pickup travel is
// taken as constant over the stroke and the value is capped at that one documented bound (the manual gives no
// full-stroke figure).  The 1 s spin-up before the first command is added by saturn_cd_reset.
//
// Reference model (saturn_cd_set_reference_seek): BizHawk's Saturnus cdb.cpp arms 256000 clocks of pickup
// startup, then 2 * (44100 * 256) / 150 clocks of settling and abs(delta) * (44100 * 256) / 300000 / 2 clocks
// of travel.  That is the clock a TAS recorded on that emulator was timed against, not a measured drive, so it
// is selected for movie replay only.
#define SEEK_STROKE_SECTORS 90000u
static int seek_reference_env(void)
{
    static int v = -2;
    if (v == -2) {
        const char *e = getenv("DEEPEEL_SAT_CD_SEEK");
        v = e && !strcmp(e, "saturnus") ? 1 : e && !strcmp(e, "hardware") ? 0 : -1;
    }
    return v;
}
static int seek_is_reference(const Saturn *s)
{
    const int env = seek_reference_env();
    return env > 0 || (env < 0 && s->state.cdb.seek_reference);
}

static unsigned seek_time(Saturn *s, uint32_t from, uint32_t to)
{
    const uint32_t distance = to >= from ? to - from : from - to;
    if (seek_is_reference(s)) {
        const unsigned sector_clocks = 44100u * 256u / 150u;
        // Saturnus cdb.cpp evaluates the stroke term in 32 bits (the product wraps for large
        // deltas, and the compiler divides it as unsigned): reproduce that movie clock exactly.
        const uint32_t stroke = (uint32_t)distance * (44100u * 256u);
        const uint32_t stroke_clocks = stroke / 300000u / 2u;
        // StartSeek (256000) + SEEK_START (2 sector clocks) + SEEK->PLAY and the first PLAY tick, then one more tick (data: 1 sector
        // clock, 150/s; audio: 2, 75/s) before the sector it read reaches the buffers (data: delivered at 4, audio: first read at 4).
        const uint64_t clocks = 256000u + 4u * sector_clocks + stroke_clocks;
        if (getenv("DEEPEEL_SAT_PERLOG")) fprintf(stderr, "ourseek f=%llu from=%06x to=%06x delta=%d base=%u\n", (unsigned long long)s->state.frame, (unsigned)from, (unsigned)to, (int)(to - from), (unsigned)(clocks - 2u * sector_clocks));
        return (unsigned)(clocks * (uint64_t)sector_cycles(s) / sector_clocks);
    }
    const uint64_t bound = 30ull * saturn_frame_cycles(s);   // 500 ms at the frame clock used by the sector pacing
    uint64_t cycles = (uint64_t)distance * bound / SEEK_STROKE_SECTORS;
    if (cycles < saturn_frame_cycles(s)) cycles = saturn_frame_cycles(s);   // a same-position Play still waits for servo settle
    return (unsigned)(cycles < bound ? cycles : bound);
}
static void cd_end_pause(Saturn *s);
#define END_SECTOR_REPORTS 4u  // end_efls flag: end detection and PAUSE both count from delivery
#define END_ABORTED 2u   // end_efls: the play end was cancelled, pause without raising anything
// An audio sector on its way to the SCSP.  The sound runs on the same clock: one or two sectors wait here, the oldest
// goes when the pickup gains on it.
static void cdda_push(Saturn *s, uint32_t fad)
{
    if (s->cdda.count == 4) { s->cdda.head = (s->cdda.head + 1u) & 3u; s->cdda.count--; s->cdda.at = 0; }
    saturn_cdda_sector(s->disc_toc, fad, s->cdda.pcm[(s->cdda.head + s->cdda.count) & 3u]);
    s->cdda.count++;
}

static int unpaced(const Saturn *s)   // the fast drive, on data
{
    return drive_fast() && !(s->state.cdb.pend_count && fad_is_audio(s, s->state.cdb.pend_fad));
}

static void stream_begin(Saturn *s, uint32_t fad, uint32_t count, int file);

static void stream_fill(Saturn *s, int paced)
{
    SaturnCd *cd = &s->state.cdb;
    if (!cd->pend_count) return;
    const uint32_t before = cd->pend_fad;
    const uint32_t end_fad = lead_out_fad(s);
    unsigned room = paced ? 1u : ~0u;
    int routed = 0;
    while (room-- && cd->pend_count && cd->pend_fad < end_fad) {
        const uint32_t fad = cd->pend_fad;
        if (fad_is_audio(s, fad)) {
            if (!paced) break;   // the fast drive too plays music at its own speed
            cdda_push(s, fad);
            cd->pend_fad++;
            cd->pend_count--;
            continue;
        }
        if (cd->buf_count >= SATURN_CD_BUFFER) break;
        route_sector(s, cd->pend_fad++);
        cd->pend_count--;
        routed = 1;
    }
    if (cd->pend_fad >= end_fad) cd->pend_count = 0;   // the disc ends
    if (cd->pend_fad != before) {
        if (routed) {
            cd->hirq |= HIRQ_CSCT;
            cd->report_cycles = REPORT_SECTOR_DELAY(s);
            if (getenv("SATURN_CD_SECTORS"))
                fprintf(stderr, "sect f=%llu phase=%u fad=%x buf=%u\n",
                        (unsigned long long)s->state.frame, s->state.video_phase, cd->pend_fad - 1, cd->buf_count);
        }
    }
    cd->fad = cd->pend_fad;
    if (cd->buf_count == SATURN_CD_BUFFER) cd->hirq |= HIRQ_BFUL;
    if (cd->pend_count) {
        // ST-162 4.2: a full buffer pauses the drive; it goes on by itself when there is room.
        cd->status = cd->buf_count >= SATURN_CD_BUFFER && !fad_is_audio(s, cd->pend_fad) ? ST_PAUSE : ST_PLAY;
        return;
    }
    // ST-162 4.2: with repeats left the pickup returns to the start of the range, without PEND.  The sound already on its
    // way to the SCSP is kept.
    if (!cd->pend_file && cd->play_end == cd->fad && s->state.cdx.play_start < cd->play_end &&
        (s->state.cdx.repeat_max == 15 || s->state.cdx.repeat_count < s->state.cdx.repeat_max)) {
        if (s->state.cdx.repeat_count < 14) s->state.cdx.repeat_count++;
        const unsigned count = s->cdda.count, head = s->cdda.head, at = s->cdda.at, playing = s->cdda.playing;
        stream_begin(s, s->state.cdx.play_start, cd->play_end - s->state.cdx.play_start, 0);
        s->cdda.count = count; s->cdda.head = head; s->cdda.at = at; s->cdda.playing = playing;
        return;
    }
    // The end of a play or a file read is not instantaneous: like the drive (Saturnus cdb.cpp), the status goes
    // busy for about two periodic-report frames before the pause state is shown and the play-end IRQ is raised.
    cd->play_end = cd->fad;
    if (getenv("SATURN_CD_TRACE2")) fprintf(stderr, "rd end f%u fad=%x buf=%u\n", (unsigned)s->state.frame, cd->fad, cd->buf_count);
    // The pickup is still on the last sector: the drive keeps reporting PLAY until the end is
    // detected at the next short periodic report, then enters the BUSY pause before PEND.
    cd->status = ST_PLAY;
    cd->end_efls = cd->pend_file;
    cd->pend_file = 0;
    cd->end_detect_cycles = drive_fast() ? 0u : faster(cd_clocks(s, 17712u));
    cd->end_pause_cycles = drive_fast() ? 0u : faster(2u * cd_clocks(s, 187065u));
    // Saturnus rereads the end sector on every pickup tick, even
    // after a buffered transfer. The third short report raises PEND.
    if (paced && routed && seek_is_reference(s) && cd->spin) {
        cd->end_efls |= END_SECTOR_REPORTS;
        cd->end_pause_cycles = cd->end_detect_cycles + faster(2u * sector_cycles(s));
    }
    if (!cd->end_detect_cycles) {
        cd->status = ST_BUSY;
        if (!cd->end_pause_cycles) cd_end_pause(s);
    }
}

// Abort File also cancels a play end that has not landed: Saturnus clears PlayEndIRQType and moves the play range
// behind the pickup, so the drive pauses at its next sector, with neither PEND nor the two BUSY reports.
static void abort_play_end(Saturn *s)
{
    SaturnCd *cd = &s->state.cdb;
    const unsigned detect = faster(cd_clocks(s, 17712u)), busy = faster(2u * cd_clocks(s, 187065u));
    unsigned elapsed;                                          // since the last sector was delivered
    if (cd->end_detect_cycles) elapsed = detect - cd->end_detect_cycles;
    else if (cd->end_efls & END_SECTOR_REPORTS) elapsed = detect + faster(2u * sector_cycles(s)) - cd->end_pause_cycles;
    else if (cd->end_pause_cycles) elapsed = detect + busy - cd->end_pause_cycles;
    else return;
    const unsigned period = sector_cycles(s);
    elapsed %= period;
    cd->end_detect_cycles = 0;
    cd->end_pause_cycles = period - elapsed + detect;
    cd->end_efls = END_ABORTED;
    cd->status = ST_BUSY;
}

static void stream_begin(Saturn *s, uint32_t fad, uint32_t count, int file)
{
    SaturnCd *cd = &s->state.cdb;
    cd->dir_seek_cycles = 0;
    s->cdda.count = s->cdda.playing = 0; s->cdda.at = 0;
    const uint32_t old_fad = cd->fad;
    cd->pend_fad = fad; cd->pend_count = count; cd->pend_file = (uint8_t)file;
    cd->fad = fad;
    cd->pace_acc = 0;
    cd->seek_cycles = 0;
    cd->end_detect_cycles = 0; cd->end_pause_cycles = 0; cd->end_efls = 0;   // a new stream replaces a play end that has not landed yet
    if (!count) { cd->hirq |= HIRQ_PEND | (file ? HIRQ_EFLS : 0u); cd->play_end = fad; cd->status = ST_PAUSE; return; }
    cd->seek_cycles = drive_fast() ? 0 : faster(seek_time(s, old_fad, fad));
    if (cd->seek_cycles && seek_is_reference(s) && fad_is_audio(s, fad))
        cd->report_cycles = cd_clocks(s, 187065u);
    if (spin_model()) cd->spin = 1;
    // StartSeek: BUSY while the pickup starts moving, then SEEK during the travel (Saturnus cdb.cpp).
    cd->status = cd->seek_cycles ? ST_BUSY : ST_SEEK;
    // Before sector delivery the drive clock counts down seek startup: the pickup reports BUSY while it
    // settles, then SEEK while it travels.  The Saturnus model separates a 256000-clock startup; the Sega
    // stroke model has only a total access time, split here as its first third.
    if (cd->seek_cycles)
        cd->pace_acc = seek_is_reference(s)
            ? faster(256000ull * sector_cycles(s) / (44100u * 256u / 150u))
            : cd->seek_cycles / 3u;
    if (getenv("SATURN_CD_TRACE2")) fprintf(stderr, "rd begin f%u fad=%x n=%u file=%d seek=%u pc=%08x pr=%08x\n", (unsigned)s->state.frame, fad, count, file, cd->seek_cycles, s->sh->cpu.pc, s->sh->cpu.pr);
}

// Play takes a frame address when bit 23 is set, otherwise a track in bits 8-15 and an index in bits 0-7
// (the same encoding the TOC uses).  All ones mean "no change".
static uint32_t play_track_fad(const Saturn *s, uint32_t value, int end)
{
    const SaturnToc *t = s->disc_toc;
    const unsigned track = (value >> 8) & 0xff;
    if (!end) {
        if (track >= 1 && t && track <= t->count) return t->track[track - 1] & 0xffffffu;
        return FAD_ORIGIN;   // a missing or zero track: the data track, as before
    }
    // The end is the start of the next track: track 17 plays through the whole of track 17.
    if (t && track < t->count) return t->track[track] & 0xffffffu;
    return lead_out_fad(s);
}

static void play(Saturn *s, uint16_t cr1, uint16_t cr2, uint16_t cr3, uint16_t cr4)
{
    s->state.cdb.options = 0;
    SaturnCd *cd = &s->state.cdb;
    const uint32_t first = (uint32_t)(cr1 & 0xff) << 16 | cr2, last = (uint32_t)(cr3 & 0xff) << 16 | cr4;
    // ST-162 6.5: CR3 high byte = play mode: bit 7 leaves the pickup, bits 6-0 the repeat count (0x7f: unchanged).
    // A new range or count restarts the repeat count; resuming (nothing changed) keeps it.
    const unsigned mode = cr3 >> 8 & 0x7f;
    if (mode != 0x7f) s->state.cdx.repeat_max = (uint8_t)(mode & 0x0f);
    if (mode != 0x7f || first != 0xffffffu || last != 0xffffffu) s->state.cdx.repeat_count = 0;
    uint32_t fad = first == 0xffffffu ? cd->fad
                 : first & 0x800000u ? first & 0xfffffu : play_track_fad(s, first, 0);
    uint32_t count = last == 0xffffffu ? (cd->play_end > fad ? cd->play_end - fad : 0)
                   : last & 0x800000u ? last & 0xfffffu
                   : (play_track_fad(s, last, 1) > fad ? play_track_fad(s, last, 1) - fad : 0);
    // Play mode bit 7 changes the endpoint without moving a pickup that is already playing (Saturnus StartSeek:
    // no_pickup_change returns only in the PLAY drive phase).  During the seek the Play restarts it: the drive
    // pays startup + settle again (NiGHTS issues its second Play mid-seek and waits for that restart).
    if ((cr3 & 0x8000) && cd->pend_count && !cd->seek_cycles && fad + count > cd->pend_fad) {
        cd->play_end = fad + count;
        if (first != 0xffffffu) s->state.cdx.play_start = fad;
        cd->pend_count = cd->play_end - cd->pend_fad;
        cd->pend_file = 0;
        return;
    }
    if (first != 0xffffffu) s->state.cdx.play_start = fad;
    stream_begin(s, fad, count, 0);
    cd->play_end = fad + count;
}

static uint32_t lead_out_fad(const Saturn *s)
{
    return s->disc_toc ? s->disc_toc->lead_out : disc_sectors(s) + FAD_ORIGIN;
}

static void toc_entry(uint8_t *t, unsigned i, uint32_t value)
{
    for (unsigned b = 0; b < 4; b++) t[i * 4 + b] = (uint8_t)(value >> (24 - 8 * b));
}

static void toc(Saturn *s)
{
    SaturnCd *cd = &s->state.cdb;
    uint8_t *t = cd->inline_buf;
    memset(t, 0xff, sizeof cd->inline_buf);
    cd->xfer_kind = 2;
    cd->xfer_pos = 0;
    cd->xfer_count = 1;
    if (cd->status == ST_OPEN || cd->status == ST_NODISC) return;   // the TOC is lost with the disc (ST-162 5.5)
    const SaturnToc *info = s->disc_toc;
    const unsigned count = info ? info->count : 1;
    const uint32_t last_control = info ? info->track[count - 1] & 0xff000000u : 0x41000000u;
    for (unsigned i = 0; i < count; ++i)
        toc_entry(t, i, info ? info->track[i] : 0x41000000u | FAD_ORIGIN);
    toc_entry(t, 99, 0x41010000u);
    toc_entry(t, 100, last_control | count << 16);
    toc_entry(t, 101, last_control | lead_out_fad(s));
}

// ISO9660 view of the data track for the file-system commands (70-75).  Entry 0 is the directory itself, 1 its
// parent, 2.. the files, the numbering the CD block gives a game.
static uint32_t le32(const Saturn *s, uint32_t offset)
{
    uint32_t v = 0;
    for (unsigned i = 0; i < 4; i++) { const int b = disc_byte(s, offset + i); v |= (uint32_t)(b < 0 ? 0 : b) << (8 * i); }
    return v;
}

static void cd_root(const Saturn *s, uint32_t *lba, uint32_t *size)
{
    *lba = le32(s, 16 * SECTOR_USER + 156 + 2);
    *size = le32(s, 16 * SECTOR_USER + 156 + 10);
}

static void cd_dir(Saturn *s, uint32_t *lba, uint32_t *size)
{
    SaturnCd *cd = &s->state.cdb;
    if (!cd->dir_lba) cd_root(s, &cd->dir_lba, &cd->dir_size);
    *lba = cd->dir_lba; *size = cd->dir_size;
}

typedef struct { uint32_t lba, size; uint8_t flags, unit, gap, file_number; } IsoEntry;

// Number of entries of the current directory; fills `out` with entry `id` when it exists.
static unsigned iso_entries(Saturn *s, unsigned id, IsoEntry *out, int *found)
{
    uint32_t lba, size;
    cd_dir(s, &lba, &size);
    unsigned n = 0;
    *found = 0;
    for (uint32_t pos = 0; pos < size;) {
        const uint32_t at = lba * SECTOR_USER + pos;
        const int len = disc_byte(s, at);
        if (len <= 0) { pos = (pos / SECTOR_USER + 1) * SECTOR_USER; continue; }   // padding up to the next sector
        if (n == id && out) {
            out->lba = le32(s, at + 2); out->size = le32(s, at + 10);
            out->flags = (uint8_t)disc_byte(s, at + 25) & 2u; out->unit = (uint8_t)disc_byte(s, at + 26); out->gap = (uint8_t)disc_byte(s, at + 27);
            out->file_number = 0;
            const int name_len = disc_byte(s, at + 32);
            const unsigned xa = 33u + ((unsigned)name_len | 1u);
            if (name_len >= 0 && xa + 14u <= (unsigned)len &&
                disc_byte(s, at + xa + 6) == 'X' && disc_byte(s, at + xa + 7) == 'A') {
                out->flags |= (uint8_t)disc_byte(s, at + xa + 4) & 0xf8u;
                out->file_number = (uint8_t)disc_byte(s, at + xa + 8);
            }
            *found = 1;
        }
        n++;
        pos += (uint32_t)len;
    }
    return n;
}

static void file_system(Saturn *s, unsigned op, uint16_t cr1, uint16_t cr2, uint16_t cr3, uint16_t cr4)
{
    SaturnCd *cd = &s->state.cdb;
    const uint32_t id = (uint32_t)(cr3 & 0xff) << 16 | cr4;
    if (cd->dir_cycles && op != 0x75) {
        respond_status(s);
        reg_set(s, REG_CR1, (uint16_t)(reg_get(s, REG_CR1) | (ST_WAIT << 8)));
        return;
    }
    IsoEntry e = {0};
    int found = 0;
    switch (op) {
    case 0x70: case 0x71: {                                                 // Change Directory / Read Directory
        respond_status(s);
        if (op == 0x70 && id == 0) { cd->hirq |= HIRQ_EFLS; break; }
        uint32_t lba, size;
        cd_dir(s, &lba, &size);
        if (op == 0x70 && id == 0xffffffu) {
            cd_root(s, &lba, &size);
        } else if (op == 0x70) {
            iso_entries(s, (unsigned)id, &e, &found);
            if (found && (e.flags & 2)) { lba = e.lba; size = e.size; }
        }
        // Directory sectors are consumed privately by the CD block, outside the host transfer buffer.
        uint32_t pickup = cd->fad;
        cd->dir_cycles = 0;
        if (!cd->root_cached) {
            cd->dir_cycles = faster(seek_time(s, pickup, FAD_ORIGIN + 16));
            pickup = FAD_ORIGIN + 17;
        }
        const uint32_t sectors = size / SECTOR_USER + (size % SECTOR_USER != 0);
        cd->dir_cycles += faster(seek_time(s, pickup, lba + FAD_ORIGIN));
        if (sectors > 1) cd->dir_cycles += faster((uint64_t)(sectors - 1) * sector_cycles(s));
        cd->dir_lba = lba; cd->dir_size = size;
        cd->dir_end_fad = lba + FAD_ORIGIN + sectors;
        cd->dir_seek_fad = cd->root_cached ? lba + FAD_ORIGIN : FAD_ORIGIN + 16;
        // The drive reports the target shortly after starting its mechanical seek.
        cd->dir_seek_cycles = 500u * (uint64_t)sector_cycles(s) / (44100u * 256u / 150u);
        cd->pend_count = 0; cd->pend_file = 0; cd->seek_cycles = 0;
        cd->status = ST_SEEK;
        cd->hirq &= (uint16_t)~HIRQ_EFLS;
        break;
    }
    case 0x72: {                                                            // Get File System Scope
        const unsigned n = iso_entries(s, 0, NULL, &found);
        reg_set(s, REG_CR1, (uint16_t)(cd->status << 8)); reg_set(s, REG_CR2, (uint16_t)(n > 2 ? n - 2 : 0));
        reg_set(s, REG_CR3, 0x0100); reg_set(s, REG_CR4, 2);
        cd->hirq |= HIRQ_EFLS;
        break;
    }
    case 0x73: {                                                            // Get File Info (one entry, or all of them for 0xffffff)
        const unsigned n = iso_entries(s, 0, NULL, &found);
        const unsigned first = id == 0xffffffu ? 2 : (unsigned)id, last = id == 0xffffffu ? n : first + 1;
        unsigned put = 0;
        memset(cd->inline_buf, 0, sizeof cd->inline_buf);
        for (unsigned i = first; i < last && put + 12 <= sizeof cd->inline_buf; i++) {
            iso_entries(s, i, &e, &found);
            if (!found) break;
            const uint32_t fad = e.lba + FAD_ORIGIN;
            uint8_t *r = &cd->inline_buf[put];
            for (unsigned b = 0; b < 4; b++) { r[b] = (uint8_t)(fad >> (24 - 8 * b)); r[4 + b] = (uint8_t)(e.size >> (24 - 8 * b)); }
            r[8] = e.unit; r[9] = e.gap; r[10] = e.file_number; r[11] = e.flags;
            put += 12;
        }
        cd->xfer_kind = 2; cd->xfer_pos = 0; cd->xfer_count = 1;
        delayed_hirq(s, 128, HIRQ_DRDY);   // reference: results first, then 128 block clocks before DRDY
        reg_set(s, REG_CR1, (uint16_t)(cd->status << 8 | 0x4000u)); reg_set(s, REG_CR2, (uint16_t)(put / 2));
        reg_set(s, REG_CR3, 0); reg_set(s, REG_CR4, 0);
        break;
    }
    case 0x74: {                                                            // Read File: the sectors of a file go into the buffer
        const uint32_t offset = (uint32_t)(cr1 & 0xff) << 16 | cr2;
        iso_entries(s, (unsigned)id, &e, &found);
        uint32_t count = found ? (e.size + SECTOR_USER - 1) / SECTOR_USER : 0;
        uint32_t fad = e.lba + FAD_ORIGIN + (offset < count ? offset : count);
        count = offset < count ? count - offset : 0;
        cd->options = 8;
        if (cr3 >> 8 < SATURN_CD_SELECTORS) cd->device_filter = cr3 >> 8;   // the sectors go through the filter the command names
        stream_begin(s, fad, count, 1);
        respond_status(s);
        break;
    }
    default:                                                                // 75: Abort File
        if (cd->seek_cycles || cd->status == ST_PLAY || cd->status == ST_SEEK)
            cd->status = cd->auth_seek_cycles ? ST_BUSY : ST_PAUSE;
        cd->pend_count = 0; cd->pend_file = 0; cd->seek_cycles = 0;
        abort_play_end(s);
        cd->dir_cycles = 0;
        // Saturnus: the abort is carried out by the next FLS_Run pass of the CD thread, which raises EFLS ~860 SH-2 cycles after the
        // command write (CMOK lands ~270 after it)
        if (getenv("DEEPEEL_SAT_EFLSNOW")) cd->hirq |= HIRQ_EFLS; else delayed_hirq(s, 205, HIRQ_EFLS);
        respond_status(s);
        break;
    }
}

static void command(Saturn *s)
{
    SaturnCd *cd = &s->state.cdb;
    const uint16_t cr1 = cd->cmd_words[0], cr2 = cd->cmd_words[1], cr3 = cd->cmd_words[2], cr4 = cd->cmd_words[3];
    SAT_EV(s, SAT_EV_CDCMD, 0, s->sh->cpu.pc, (uint32_t)cr1 << 16 | cr2, (uint32_t)cr3 << 16 | cr4, 0);
    const unsigned part = cr3 >> 8;
    const unsigned sectors = part < SATURN_CD_SELECTORS ? cd->partition_size[part] : 0;
    cd->commands++;
    static int cd_log = -1;
    if (cd_log < 0) cd_log = getenv("SATURN_CD_LOG") != NULL;
    if (cd_log)
        fprintf(stderr, "cd#%u %04x %04x %04x %04x pc=%08x pr=%08x frame=%llu clock=%llu\n",
                cd->commands, cr1, cr2, cr3, cr4, s->sh->cpu.pc, s->sh->cpu.pr,
                (unsigned long long)s->state.frame, (unsigned long long)s->state.cycles);
    cd->cmd_partial = 0; cd->results_read = 0;
    if (!cd->report_cycles && s->disc) cd->report_cycles = cd_clocks(s, 187065u);
    if (!s->disc && cd->status != ST_OPEN) cd->status = ST_NODISC;
    cd->hirq |= HIRQ_CMOK;
    if (cd->auth_cycles) {
        for (unsigned reg = REG_CR1; reg <= REG_CR4; reg += 4) reg_set(s, reg, 0xffff);
        sync(s);
        return;
    }
    if (cd->status == ST_OPEN) {
        // Nothing moves the drive while the lid is open (the console cannot close it), and the file information is gone
        // (ST-162 4.1, 5.5).  Selectors, buffered sectors and their commands stay available.
        const unsigned op = cr1 >> 8;
        if ((op >= 0x10 && op <= 0x12) || op == 0xe0 || (op >= 0x70 && op <= 0x74)) {
            respond_status(s);
            if (op >= 0x70) reg_set(s, REG_CR1, (uint16_t)(0xff00u | 0xff));   // REJECT
            sync(s);
            return;
        }
    }
    switch (cr1 >> 8) {
    case 0x00: respond_status(s); break;                                    // Get Status
    case 0x01:                                                              // Get Hardware Info
        // A Saturn without an MPEG card reports CD-block version 2 and drive version 6.
        reg_set(s, REG_CR1, (uint16_t)(cd->status << 8));
        reg_set(s, REG_CR2, 0x0002);
        reg_set(s, REG_CR3, 0);
        reg_set(s, REG_CR4, 0x0600);
        break;
    case 0x02:                                                              // Get TOC
        if (cd->startup_cycles || cd->xfer_kind) {
            respond_status(s);
            reg_set(s, REG_CR1, (uint16_t)(reg_get(s, REG_CR1) | 0x8000));
            break;
        }
        toc(s);
        delayed_hirq(s, 128, HIRQ_DRDY);
        reg_set(s, REG_CR1, (uint16_t)(cd->status << 8 | 0x4000));           // DTREQ
        reg_set(s, REG_CR2, 0xcc);                                          // 204 words
        reg_set(s, REG_CR3, 0);
        reg_set(s, REG_CR4, 0);
        break;
    case 0x03: {                                                            // Get Session Info
        const uint32_t out = lead_out_fad(s);
        reg_set(s, REG_CR1, (uint16_t)(cd->status << 8)); reg_set(s, REG_CR2, 0);
        // session 0: the session count and the lead-out; session 1: the first track and the start of the session as an LBA
        // (0: the BIOS adds the 150-frame lead-in itself, a FAD here would put every read 150 frames too far); beyond: none
        const unsigned session = cr1 & 0xff;
        const uint32_t fad = session ? 0 : out;
        reg_set(s, REG_CR3, session > 1 ? 0xffffu : (uint16_t)(0x0100 | (fad >> 16 & 0xff)));
        reg_set(s, REG_CR4, session > 1 ? 0xffffu : (uint16_t)fad);
        break;
    }
    case 0x04:                                                              // Initialize CD System
        reset_selectors(cd, 0xd4);
        cd->device_filter = 0;
        if (cr1 & 1u) { s->state.cdx.repeat_max = s->state.cdx.repeat_count = 0; s->state.cdx.get_length = 0; }   // software reset
        cd->xfer_kind = 0; cd->pend_count = 0; cd->pend_file = 0; cd->end_detect_cycles = 0; cd->end_pause_cycles = 0; cd->end_efls = 0;
        if (!cd->auth_seek_cycles && cd->status != ST_OPEN) {
            cd->status = s->disc ? ST_PAUSE : ST_NODISC;
            // Saturnus' Initialize leaves the pickup where it is (only the buffers/filters reset); Ymir parks it at 150
            if (!seek_is_reference(s)) cd->fad = FAD_ORIGIN;
        }
        cd->seek_cycles = 0; cd->dir_cycles = 0;
        // Saturnus keeps the root directory info across Initialize (RootDirInfoValid is cleared only by the disc authentication and
        // an eject), so the next Change Directory skips the volume descriptor read
        if (!seek_is_reference(s)) { cd->root_cached = 0; cd->dir_lba = 0; cd->dir_size = 0; }
        respond_status(s);
        // Saturnus answers Initialize without a status code (high byte 0 = BUSY); Ymir also reports BUSY for a few cycles
        if (seek_is_reference(s)) reg_set(s, REG_CR1, (uint16_t)(reg_get(s, REG_CR1) & 0x00ff));
        if (cr1 & 1u) delayed_hirq(s, 8192, HIRQ_MPED | HIRQ_EFLS | HIRQ_ECPY | HIRQ_EHST | HIRQ_ESEL | HIRQ_CMOK);
        break;
    case 0x06:                                                              // End Data Transfer
        if (cd->xfer_kind == 1 && cd->xfer_delete) drop_sectors(cd, cd->xfer_partition, cd->xfer_first, cd->xfer_count);
        {   // the response carries the number of words that were read from the data port (0xffffff when none)
            const int active = cd->xfer_kind != 0;
            const uint32_t words = cd->xfer_kind ? cd->xfer_pos / 2 : 0;
            cd->xfer_kind = 0; cd->xfer_delete = 0;
            if (active) delayed_hirq(s, 130, HIRQ_EHST);
            reg_set(s, REG_CR1, (uint16_t)(cd->status << 8 | (words ? words >> 16 & 0xff : 0xff)));
            reg_set(s, REG_CR2, words ? (uint16_t)words : 0xffff); reg_set(s, REG_CR3, 0); reg_set(s, REG_CR4, 0);
        }
        break;
    case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75:
        file_system(s, cr1 >> 8, cr1, cr2, cr3, cr4); break;
    case 0x10:                                                                 // Play Disc
        // The command acknowledges BUSY at the old position. Only subsequent
        // reports expose the target and the transition from BUSY to SEEK.
        respond_status(s);
        if (s->disc) {
            reg_set(s, REG_CR1, (uint16_t)(reg_get(s, REG_CR1) & 0xff));
            play(s, cr1, cr2, cr3, cr4);
        }
        break;
    case 0x30: case 0x40: case 0x42: case 0x44: case 0x46: case 0x48: {
        const unsigned flags = cr1 & 255;
        if ((cr1 >> 8) == 0x30 && part == 255) cd->device_filter = 255;
        else if ((cr1 >> 8) == 0x48 && flags) reset_selectors(cd, flags);
        else if (part >= SATURN_CD_SELECTORS) { reg_set(s, REG_CR1, 0x8000); break; }
        else {
            SaturnCdFilter *f = &cd->filters[part];
            switch (cr1 >> 8) {
            case 0x30: cd->device_filter = part; break;
            case 0x40:
                f->start = flags << 16 | cr2;
                f->range = (uint32_t)(cr3 & 255) << 16 | cr4;
                break;
            case 0x42:
                f->file = cr3; f->channel = flags;
                f->submask = cr2 >> 8; f->coding_mask = cr2;
                f->submode = cr4 >> 8; f->coding = cr4;
                break;
            case 0x44:
                if (flags & 128) *f = (SaturnCdFilter){ .yes = f->yes, .no = f->no };
                else f->mode = flags;
                break;
            case 0x46:
                if (flags & 1) f->yes = cr2 >> 8;
                if (flags & 2) f->no = cr2;
                break;
            case 0x48: drop_sectors(cd, part, 0, sectors); break;
            }
        }
        respond_status(s);
        if ((cr1 >> 8) == 0x48u)
            delayed_hirq(s, flags ? 300 : 150, HIRQ_ESEL);
        else
            delayed_hirq(s, 96, HIRQ_ESEL);
        break;
    }
    case 0x11: {                                                            // Seek, Stop, or Pause
        const uint32_t target = (uint32_t)(cr1 & 0xff) << 16 | cr2;
        // Saturnus Pause clears PlayEndIRQType without stopping the pickup.
        // The short report after prefetch enters PAUSE without raising PEND.
        if (target == 0xffffffu && seek_is_reference(s)) {
            if (cd->seek_cycles) {
                // For data, the seek deadline includes one sector between
                // prefetch and delivery. For audio it already ends at prefetch.
                if (cd->end_efls != END_ABORTED && !fad_is_audio(s, cd->pend_fad)) {
                    const unsigned period = sector_cycles(s);
                    if (cd->seek_cycles > period) cd->seek_cycles -= period;
                    else if (cd->seek_cycles > period - REPORT_SECTOR_DELAY(s)) {
                        // The sector is already prefetched, awaiting its report.
                        cd->pace_acc = period - cd->seek_cycles;
                        cd->seek_cycles = 0;
                        cd->end_pause_cycles = REPORT_SECTOR_DELAY(s) - cd->pace_acc;
                        cd->report_cycles = cd->end_pause_cycles;
                    }
                }
                cd->pend_count = 0;
                cd->pend_file = 0;
                cd->end_efls = END_ABORTED;
                cd->status = ST_BUSY;
                respond_status(s);
                break;
            }
            if (cd->spin && ((cd->status == ST_PAUSE && !cd->pend_count) || (cd->end_efls & END_SECTOR_REPORTS)) &&
                !fad_is_audio(s, cd->fad)) {
                // Pause cancels PlayEndIRQType even between the last sector
                // and PEND. The pickup keeps rotating and the next short
                // report exposes PAUSE, just as on an already paused drive.
                cd->end_detect_cycles = 0;
                const unsigned delay = REPORT_SECTOR_DELAY(s);
                const unsigned period = sector_cycles(s);
                const unsigned phase = cd->pace_acc % period;
                cd->end_efls = END_ABORTED;
                cd->end_pause_cycles = (phase < delay ? delay : period + delay) - phase;
                cd->status = ST_BUSY;
                respond_status(s);
                break;
            }
        }
        // Stop feeding sectors from the previous Play. Buffered sectors stay
        // available until the host deletes them or resets the selector.
        cd->pend_count = 0;
        cd->pend_file = 0;
        cd->seek_cycles = 0;
        cd->pace_acc = 0;
        cd->end_detect_cycles = 0;
        cd->end_pause_cycles = 0;
        cd->end_efls = 0;
        cd->status = !target && s->disc ? ST_STANDBY : ST_PAUSE;
        if (!target) cd->spin = 0;
        // A seek moves the pickup: the status report then shows the target (a FAD, or track/index start).
        else if (target != 0xffffffu && s->disc) cd->fad = target & 0x800000u ? target & 0xfffffu : play_track_fad(s, target, 0);
        if (target != 0xffffffu) cd->hirq |= HIRQ_PEND;
        respond_status(s);
        break;
    }
    case 0x12:                                                              // Scan
        cd->end_detect_cycles = 0; cd->end_pause_cycles = 0; cd->end_efls = 0;
        cd->status = ST_PAUSE; cd->hirq |= HIRQ_PEND; respond_status(s); break;
    case 0x54: {                                                            // Get Sector Info: frame address of a buffered sector, XA subheader
        const unsigned i = cr2 & 0xff;
        if (i >= sectors) { cd->unhandled++; cd->last_unhandled = 0x54; reg_set(s, REG_CR1, (uint16_t)(0x80u << 8 | (cr1 & 0xff))); break; }   // rejected
        const uint32_t fad = cd->buf_fad[partition_base(cd, part) + i];
        reg_set(s, REG_CR1, (uint16_t)(cd->status << 8 | cd->options << 4 | (fad >> 16 & 0xff))); reg_set(s, REG_CR2, (uint16_t)fad);
        const uint8_t *h = sector_header(s, fad);
        reg_set(s, REG_CR3, h[0] << 8 | h[1]); reg_set(s, REG_CR4, h[2] << 8 | h[3]);
        cd->hirq |= HIRQ_ESEL;
        break;
    }
    case 0x67:                                                              // Get Copy Error: no copy ever fails
        reg_set(s, REG_CR1, (uint16_t)(cd->status << 8 | cd->options << 4)); reg_set(s, REG_CR2, 0); reg_set(s, REG_CR3, 0); reg_set(s, REG_CR4, 0);
        break;
    case 0x60:                                                              // Set Sector Length: the fetch side (no writes are modelled)
        if ((cr1 & 0xff) < 4) s->state.cdx.get_length = (uint8_t)cr1;
        cd->hirq |= HIRQ_ESEL; respond_status(s); break;
    case 0x50:                                                              // Get Buffer Size
        reg_set(s, REG_CR1, (uint16_t)(cd->status << 8 | cd->options << 4)); reg_set(s, REG_CR2, (uint16_t)(SATURN_CD_BUFFER - cd->buf_count));   // free blocks
        reg_set(s, REG_CR3, 0x1800); reg_set(s, REG_CR4, SATURN_CD_BUFFER);   // 24 selectors, total blocks
        break;
    case 0x51:                                                              // Get Sector Number
        reg_set(s, REG_CR1, (uint16_t)(cd->status << 8)); reg_set(s, REG_CR2, 0); reg_set(s, REG_CR3, 0);
        reg_set(s, REG_CR4, sectors);
        break;
    case 0x52: {                                                            // Calculate Actual Size, in words
        const unsigned first = cr2, count = cr4;
        const unsigned avail = first < sectors ? sectors - first : 0;
        const unsigned base = first < sectors ? partition_base(cd, part) + first : 0;
        cd->calc_words = 0;
        for (unsigned i = 0; i < (count < avail ? count : avail); i++) cd->calc_words += sector_length(s, cd->buf_fad[base + i]) / 2;
        respond_status(s); delayed_hirq(s, 240, HIRQ_ESEL); break;
    }
    case 0x53:                                                              // Get Actual Size
        reg_set(s, REG_CR1, (uint16_t)(cd->status << 8 | cd->options << 4 | (cd->calc_words >> 16 & 0xff))); reg_set(s, REG_CR2, (uint16_t)cd->calc_words);
        reg_set(s, REG_CR3, 0); reg_set(s, REG_CR4, 0);
        cd->hirq |= HIRQ_ESEL;
        break;
    case 0x61: case 0x63: {                                                 // Get Sector Data / Get then Delete
        const unsigned first = cr2, count = cr4 == 0xffff ? sectors - (first < sectors ? first : sectors) : cr4;
        if (first >= sectors || !count) { cd->unhandled++; cd->last_unhandled = cr1 >> 8; respond_status(s); break; }
        cd->xfer_partition = part; cd->xfer_kind = 1; cd->xfer_pos = 0; cd->xfer_first = (uint16_t)first;
        s->state.cdx.xfer_index = s->state.cdx.xfer_base = 0;
        cd->xfer_count = (uint16_t)(count > (unsigned)(sectors - first) ? sectors - first : count);
        cd->xfer_delete = (cr1 >> 8) == 0x63;
        respond_status(s);
        delayed_hirq(s, 460, HIRQ_DRDY);
        reg_set(s, REG_CR1, (uint16_t)(reg_get(s, REG_CR1) | 0x4000)); // DTREQ
        break;
    }
    case 0x62:                                                              // Delete Sector Data
        drop_sectors(cd, part, cr2, cr4 == 0xffff ? sectors : cr4);
        respond_status(s);
        delayed_hirq(s, 485, HIRQ_EHST);
        break;
    case 0xe0:                                                              // Authenticate Device
        respond_status(s);
        if (!s->disc) {
            cd->hirq |= HIRQ_EFLS;
            break;
        }
        cd->auth_type = 0;
        // Reference drive: StartSeek 256000 clocks, SEEK_START two sector clocks (+ travel), then the PLAY phase one
        // sector clock before the PVD sector is grabbed -- three sector clocks, one fewer than the four seek_time
        // charges for a Play.  Measured on NiGHTS: the next command (e100) lands on the same cycle as Saturnus.
        cd->auth_cycles = seek_is_reference(s) ? seek_time(s, cd->fad, FAD_ORIGIN) - sector_cycles(s)
                                               : seek_time(s, cd->fad, FAD_ORIGIN) + sector_cycles(s);
        cd->auth_seek_cycles = 0;
        cd->dir_seek_cycles = 0;
        cd->pend_count = 0;
        cd->seek_cycles = 0;
        cd->dir_cycles = 0;
        cd->status = ST_BUSY;
        break;
    case 0xe1:                                                              // Get Device Authentication Status
        reg_set(s, REG_CR1, (uint16_t)(cd->status << 8 | cd->options << 4)); reg_set(s, REG_CR2, cd->auth_type);
        reg_set(s, REG_CR3, 0); reg_set(s, REG_CR4, 0);
        break;
    default:
        cd->unhandled++;
        cd->last_unhandled = cr1 >> 8;
        respond_status(s);
        break;
    }
    sync(s);
}

// The end of the busy pause: the pause status becomes visible and the play-end IRQ (PEND, plus EFLS for a
// file read) is raised — two periodic-report frames after the last sector, like the drive.
static void cd_end_pause(Saturn *s)
{
    SaturnCd *cd = &s->state.cdb;
    cd->end_pause_cycles = 0;
    cd->status = ST_PAUSE;
    {   static int pl = -1; if (pl < 0) pl = getenv("DEEPEEL_SAT_PERLOG") != NULL;   // twin of the reference refper pend line
        if (pl && cd->end_efls != END_ABORTED) fprintf(stderr, "refper pend f=%llu t=%u cy=%llu\n", (unsigned long long)s->state.frame, s->state.video_phase, (unsigned long long)s->state.cycles); }
    if (cd->end_efls != END_ABORTED) cd->hirq |= HIRQ_PEND | ((cd->end_efls & 1u) ? HIRQ_EFLS : 0u);
    cd->end_efls = 0;
    // Saturnus enters PAUSE inside a periodic report: the report carries it and restarts the period.
    if (!cd->cmd_partial && !cd->cmd_cycles) {
        if (cd->results_read) respond_periodic_status(s);
        else respond_status(s);
    }
    cd->report_cycles = cd_clocks(s, 187065u);
    sync(s);
}

unsigned saturn_cd_deadline(const Saturn *s)
{
    const SaturnCd *cd = &s->state.cdb;
    unsigned d = UINT32_MAX;
    if (cd->seek_cycles) d = cd->pace_acc && cd->pace_acc < cd->seek_cycles ? cd->pace_acc : cd->seek_cycles;
    // The streamed sector's period, the one the advance loop delivers on (a CD-DA sector lasts two data sectors): a
    // deadline shorter than the time left would end every batch until the sector is due.
    else if (cd->pend_count || cd->spin) {
        const unsigned period = pickup_period(s);
        d = cd->pace_acc < period ? period - cd->pace_acc : 1;
    }
    if (cd->report_cycles && cd->report_cycles < d) d = cd->report_cycles;
    if (cd->spin_wait && cd->spin_wait < d) d = cd->spin_wait;
    if (cd->dir_seek_cycles && cd->dir_seek_cycles < d) d = cd->dir_seek_cycles;
    if (cd->dir_cycles && cd->dir_cycles < d) d = (unsigned)cd->dir_cycles;
    if (cd->auth_cycles && cd->auth_cycles < d) d = cd->auth_cycles;
    if (cd->auth_seek_cycles && cd->auth_seek_cycles < d) d = cd->auth_seek_cycles;
    if (cd->startup_cycles && cd->startup_cycles < d) d = cd->startup_cycles;
    if (cd->cmd_cycles && cd->cmd_cycles < d) d = cd->cmd_cycles;
    if (cd->end_detect_cycles && cd->end_detect_cycles < d) d = cd->end_detect_cycles;
    if (cd->end_pause_cycles && cd->end_pause_cycles < d) d = cd->end_pause_cycles;
    if (cd->delayed_hirq_cycles && cd->delayed_hirq_cycles < d) d = (unsigned)cd->delayed_hirq_cycles;
    return d ? d : 1;
}

static __attribute__((noinline)) void cd_advance_events(Saturn *s, unsigned cycles)
{
    SaturnCd *cd = &s->state.cdb;
    if (cd->delayed_hirq_cycles) {
        if (cycles >= cd->delayed_hirq_cycles) {
            cd->delayed_hirq_cycles = 0;
            cd->hirq |= cd->delayed_hirq;
            cd->delayed_hirq = 0;
            sync(s);
        } else cd->delayed_hirq_cycles -= cycles;
    }
    unsigned spin_credit = cycles;
    if (cd->spin_wait) {
        if (cycles >= cd->spin_wait) { spin_credit = cycles - cd->spin_wait; cd->pace_acc = 0; cd->spin_wait = 0; cd->spin = 1; }
        else cd->spin_wait -= cycles;
    }
    if (cd->auth_seek_cycles && cycles >= cd->auth_seek_cycles) {
        cd->auth_seek_cycles = 0;
        if (cd->status == ST_BUSY) cd->status = ST_PAUSE;
    } else if (cd->auth_seek_cycles) {
        cd->auth_seek_cycles -= cycles;
    }
    if (cd->auth_cycles && cycles >= cd->auth_cycles) {
        cd->auth_cycles = 0;
        cd->auth_type = disc_auth_type(s);
        // Saturnus' authentication reads the volume descriptor (FAD 150+16) and keeps the root directory info from it
        cd->fad = seek_is_reference(s) ? FAD_ORIGIN + 16 : FAD_ORIGIN;
        if (seek_is_reference(s)) cd->root_cached = 1;
        cd->auth_seek_cycles = seek_time(s, FAD_ORIGIN, FAD_ORIGIN);
        cd->hirq |= HIRQ_EFLS;
        sync(s);
    } else if (cd->auth_cycles) {
        cd->auth_cycles -= cycles;
    }
    if (cd->startup_cycles && cycles >= cd->startup_cycles) {
        cd->startup_cycles = 0;
        cd->status = ST_PAUSE;
        if (spin_model()) cd->spin_wait = cd_clocks(s, SPIN_START_CLOCKS);
        // The first valid position report is generated by the pickup reaching track 1.
        cd->hirq |= HIRQ_SCDQ;
        if (!cd->cmd_partial && !cd->cmd_cycles) respond_periodic_status(s);
        sync(s);
    } else if (cd->startup_cycles) {
        cd->startup_cycles -= cycles;
    }
    if (cd->seek_cycles && cd->pace_acc) {
        cd->pace_acc = cycles >= cd->pace_acc ? 0 : cd->pace_acc - cycles;
        if (!cd->pace_acc) cd->status = ST_SEEK;
    }
    // The short report must already contain BUSY.
    if (cd->end_detect_cycles && cycles >= cd->end_detect_cycles && (cd->end_efls & END_SECTOR_REPORTS))
        cd->status = ST_BUSY;
    if (cd->report_cycles && cycles >= cd->report_cycles) {
        cd->report_cycles = cd_clocks(s, 187065u);
        { static int pl = -1; if (pl < 0) pl = getenv("DEEPEEL_SAT_PERLOG") != NULL;   // diagnostic twin of the reference REF_PERLOG
          if (pl) fprintf(stderr, "refper report f=%llu t=%u rr=%d\n", (unsigned long long)s->state.frame, s->state.video_phase, cd->results_read); }
        cd->hirq |= HIRQ_SCDQ;
        if (cd->results_read && !cd->cmd_partial && !cd->cmd_cycles) respond_periodic_status(s);
        sync(s);
    } else if (cd->report_cycles) {
        cd->report_cycles -= cycles;
    }
    int end_detected = 0;
    if (cd->end_detect_cycles) {
        if (cycles >= cd->end_detect_cycles) {
            cd->end_detect_cycles = 0;
            cd->status = ST_BUSY;
            if (getenv("DEEPEEL_SAT_PERLOG")) fprintf(stderr, "refper busy f=%llu t=%u cy=%llu\n", (unsigned long long)s->state.frame, s->state.video_phase, (unsigned long long)s->state.cycles);
            end_detected = 1;
            if (!cd->end_pause_cycles) cd_end_pause(s);
        } else cd->end_detect_cycles -= cycles;
    }
    // Both sector-report deadlines run from delivery, including a tick
    // crossing the first report (as in saturn_cd_advance's fast path).
    if ((!end_detected || (cd->end_efls & END_SECTOR_REPORTS)) && cd->end_pause_cycles) {
        if (cycles >= cd->end_pause_cycles) cd_end_pause(s);
        else cd->end_pause_cycles -= cycles;
    }
    if (cd->dir_seek_cycles && cycles >= cd->dir_seek_cycles) {
        cd->dir_seek_cycles = 0;
        cd->fad = cd->dir_seek_fad;
    } else if (cd->dir_seek_cycles) {
        cd->dir_seek_cycles -= cycles;
    }
    if (cd->dir_cycles && cycles >= cd->dir_cycles) {
        cd->dir_cycles = 0;
        cd->root_cached = 1;
        cd->fad = cd->dir_end_fad;
        cd->status = ST_PAUSE;
        cd->hirq |= HIRQ_EFLS;
        sync(s);
    } else if (cd->dir_cycles) {
        cd->dir_cycles -= cycles;
    }
    unsigned credit = cycles;
    if (cd->seek_cycles) {
        if (cycles >= cd->seek_cycles) {
            credit -= cd->seek_cycles;
            cd->seek_cycles = 0;
            stream_fill(s, !unpaced(s));
            if (cd->end_efls == END_ABORTED) {
                cd->pace_acc = 0;
                cd->report_cycles = cd->end_pause_cycles = REPORT_SECTOR_DELAY(s);
                spin_credit = credit;
            }
            if (cd->end_efls & END_SECTOR_REPORTS) spin_credit = 0;
            {   static int pl = -1; if (pl < 0) pl = getenv("DEEPEEL_SAT_PERLOG") != NULL;   // first delivery after the seek (reference: refper sector)
                if (pl) fprintf(stderr, "refper sector f=%llu t=%u cy=%llu fad=%06x free=%d held=0 seekend\n", (unsigned long long)s->state.frame, s->state.video_phase, (unsigned long long)s->state.cycles,
                                (unsigned)cd->pend_fad, SATURN_CD_BUFFER - (int)cd->buf_count); }
            sync(s);
        } else {
            cd->seek_cycles -= cycles;
        }
    }
    if (cd->pend_count && !cd->seek_cycles && unpaced(s)) stream_fill(s, 0);
    else if (cd->pend_count && !cd->seek_cycles) {   // 150 data sectors/s, 75 CD-DA audio sectors/s
        cd->pace_acc += credit;
        for (;;) {
            const unsigned period = pickup_period(s);
            if (!cd->pend_count || cd->pace_acc < period) break;
            cd->pace_acc -= period;
            const uint32_t held = cd->pend_fad;
            stream_fill(s, !unpaced(s));
            // Saturnus cdb.cpp restarts the short periodic report at every sector tick, also when the sector stays in the pre-buffer
            // because every buffer is full (the sector is held and re-read): the report then still follows the tick.
            if (cd->pend_fad == held && cd->pend_count) cd->report_cycles = REPORT_SECTOR_DELAY(s);
            {   static int pl = -1; if (pl < 0) pl = getenv("DEEPEEL_SAT_PERLOG") != NULL;   // twin of the reference refper sector line
                if (pl) fprintf(stderr, "refper sector f=%llu t=%u cy=%llu fad=%06x free=%d held=%d\n", (unsigned long long)s->state.frame, s->state.video_phase, (unsigned long long)s->state.cycles,
                                (unsigned)cd->pend_fad, SATURN_CD_BUFFER - (int)cd->buf_count, cd->pend_fad == held); }
            sync(s);
        }
    }
    else if (cd->spin && !cd->seek_cycles) {   // paused pickup: Saturnus keeps re-reading the sector, every tick restarts the short periodic report
        cd->pace_acc += spin_credit;
        const unsigned period = sector_cycles(s);
        if (cd->pace_acc >= period) {
            cd->pace_acc %= period;
            cd->report_cycles = REPORT_SECTOR_DELAY(s);
        }
    }
    if (!cd->cmd_cycles) return;
    if (cycles < cd->cmd_cycles) {
        cd->cmd_cycles -= cycles;
        return;
    }
    cd->cmd_cycles = 0;
    command(s);
    {   // the command ring the DSY block "cdlog" exports (same entries as the oracle patch: tools/yabause_dsy.patch)
        const unsigned op = cd->cmd_words[0] >> 8;
        static int log_sector_count = -1;
        if (log_sector_count < 0) log_sector_count = getenv("DEEPEEL_SAT_CDLOG_SECTOR_COUNT") != NULL;
        if (op != 0x00 && op != 0x50 && (op != 0x51 || log_sector_count)) {
            memmove(cd->log[0], cd->log[1], sizeof cd->log - sizeof cd->log[0]);
            for (unsigned i = 0; i < 4; i++) { cd->log[255][i] = cd->cmd_words[i]; cd->log[255][4 + i] = reg_get(s, REG_CR1 + 4 * i); }
            cd->log_total++;
        }
    }
    static int reply_log = -1;
    if (reply_log < 0) reply_log = getenv("SATURN_CD_LOG") != NULL;
    if (reply_log) fprintf(stderr, "  -> f=%llu phase=%u cmd=%04x %04x %04x %04x hirq=%04x st=%02x fad=%u pend=%u seek=%u spin=%u\n", (unsigned long long)s->state.frame, s->state.video_phase, cd->cmd_words[0], cd->cmd_words[1], cd->cmd_words[2], cd->cmd_words[3], (unsigned)cd->hirq, cd->status, cd->fad, cd->pend_count, cd->seek_cycles, cd->spin);
}

// Most ticks reach no drive event: every running countdown stays above zero and they only move down.
void saturn_cd_advance(Saturn *s, unsigned cycles)
{
    SaturnCd *cd = &s->state.cdb;

    // Charge only the part after pickup arrival to newly armed reports.
    if (cd->seek_cycles && cycles > cd->seek_cycles &&
        (cd->end_efls == END_ABORTED || (cd->pend_count == 1 && cd->spin && seek_is_reference(s)))) {
        const unsigned seek = cd->seek_cycles;
        cd_advance_events(s, seek);
        cycles -= seek;
    }
#define LATER(x) ((x) - 1u >= cycles)   /* idle (0 wraps) or expiring after this tick */
    // Streaming (sectors pending, no seek): until the pace accumulator reaches the sector period a tick only adds to it.
    // the streamed period, as the delivery loop and the deadline count it (a CD-DA sector lasts two data sectors)
    const unsigned stream_period = pickup_period(s);
    const unsigned stream = cd->pend_count && !cd->seek_cycles && !unpaced(s);
    if ((cd->pend_count ? stream && cd->pace_acc + cycles < stream_period : (!cd->seek_cycles && (!cd->spin || cd->pace_acc + cycles < sector_cycles(s)))) && LATER(cd->spin_wait) && LATER(cd->auth_seek_cycles) && LATER(cd->auth_cycles) && LATER(cd->startup_cycles) &&
        LATER(cd->report_cycles) && LATER(cd->end_detect_cycles) && LATER(cd->end_pause_cycles) && LATER(cd->dir_seek_cycles) &&
        LATER(cd->dir_cycles) && LATER(cd->seek_cycles) && LATER(cd->cmd_cycles) && LATER(cd->delayed_hirq_cycles)) {
#define PASS(x) if (x) (x) -= cycles
        PASS(cd->auth_seek_cycles); PASS(cd->auth_cycles); PASS(cd->startup_cycles); PASS(cd->report_cycles);
        PASS(cd->end_detect_cycles); PASS(cd->end_pause_cycles); PASS(cd->dir_seek_cycles); PASS(cd->dir_cycles); PASS(cd->seek_cycles);
        PASS(cd->cmd_cycles); PASS(cd->delayed_hirq_cycles); PASS(cd->spin_wait);
        if (stream || (cd->spin && !cd->seek_cycles)) cd->pace_acc += cycles;
#undef PASS
#undef LATER
        return;
    }
    cd_advance_events(s, cycles);
}

void saturn_cd_tick(Saturn *s)
{
    const SaturnCd *cd = &s->state.cdb;
    static int trace = -1;
    if (trace < 0) trace = getenv("DEEPEEL_SAT_CDTRACE") != NULL;
    if (s->disc && trace)
        fprintf(stderr, "cdt f%u buf=%u pend=%u fad=%x xfer=%u seek=%u\n", (unsigned)s->state.frame, (unsigned)cd->buf_count, (unsigned)cd->pend_count, (unsigned)cd->fad, (unsigned)cd->xfer_kind, cd->seek_cycles);
}

void saturn_cd_read(Saturn *s, uint32_t address, unsigned width)
{
    const unsigned reg = (saturn_physical(address) - SATURN_CD_REGS) & 0x3f;
    if (reg == REG_CR4 && width >= 2 && !s->state.cdb.cmd_cycles) s->state.cdb.results_read = 1;
    {   // diagnostic: DEEPEEL_SAT_CDRR=1 logs every register read like the reference REF_CDRR probe
        static int rl = -1;
        if (rl < 0) rl = getenv("DEEPEEL_SAT_CDRR") != NULL;
        if (rl) fprintf(stderr, "cdrr f=%llu o=%x v=%04x pc=%08x phase=%u cy=%llu\n", (unsigned long long)s->state.frame, reg >> 2,
                        reg == REG_HIRQ ? s->state.cdb.hirq : reg_get(s, reg), s->sh->cpu.pc,
                        s->state.video_phase, (unsigned long long)s->state.cycles);
    }
}

// The CD block runs on its own 11.2896 MHz clock, so what is left of every pending delay is a fixed time: when the SH-2 clock
// changes (CKCHG 320 <-> 352 dots) the remaining master cycles are rescaled, as Saturnus keeps its drive counters in CD clocks.
void saturn_cd_clock_changed(Saturn *s, int old_dot352)
{
    SaturnCd *cd = &s->state.cdb;
    const unsigned old_div = old_dot352 ? 61u : 65u, new_div = s->state.smpc_dot352 ? 61u : 65u;
    if (old_div == new_div) return;
#define SCALE(x) (x) = (__typeof__(x))(((uint64_t)(x) * old_div + new_div / 2u) / new_div)
    SCALE(cd->dir_cycles); SCALE(cd->dir_seek_cycles); SCALE(cd->auth_cycles); SCALE(cd->auth_seek_cycles); SCALE(cd->startup_cycles);
    SCALE(cd->cmd_cycles); SCALE(cd->spin_wait); SCALE(cd->pace_acc); SCALE(cd->seek_cycles); SCALE(cd->report_cycles);
    SCALE(cd->end_detect_cycles); SCALE(cd->end_pause_cycles); SCALE(cd->delayed_hirq_cycles);
#undef SCALE
}

void saturn_cd_set_reference_seek(Saturn *s, int on)
{
    s->state.cdb.seek_reference = on ? 1 : 0;
}

// Lid opened by hand (ST-162 4.1, CDC_CdOpen): the drive stops, the TOC and the file information are lost, DCHG and EFLS
// are raised before the status reads OPEN.  Buffered sectors and selector settings stay.
void saturn_cd_open_lid(Saturn *s)
{
    SaturnCd *cd = &s->state.cdb;
    if (cd->status == ST_OPEN) return;
    abort_play_end(s);
    cd->pend_count = cd->pend_file = 0;
    cd->seek_cycles = cd->pace_acc = cd->spin = cd->spin_wait = 0;
    cd->dir_cycles = cd->dir_seek_cycles = 0;
    cd->auth_cycles = cd->auth_seek_cycles = cd->startup_cycles = 0;
    cd->end_detect_cycles = cd->end_pause_cycles = cd->end_efls = 0;
    cd->root_cached = 0; cd->dir_lba = cd->dir_size = 0;
    cd->auth_type = 0;
    cd->xfer_kind = 0;
    s->cdda.count = s->cdda.playing = 0; s->cdda.at = 0;
    cd->status = ST_OPEN;
    cd->hirq |= HIRQ_DCHG | HIRQ_EFLS;
    if (!cd->report_cycles) cd->report_cycles = cd_clocks(s, 187065u);
    sync(s);
}

int saturn_cd_lid_open(const Saturn *s) { return s->state.cdb.status == ST_OPEN; }

// Lid closed: the drive is BUSY while it spins up and reads the TOC of whatever disc is there now, then pauses at the
// start of track 1; NODISC when it can read none (ST-162 4.1).
void saturn_cd_close_lid(Saturn *s)
{
    SaturnCd *cd = &s->state.cdb;
    if (cd->status != ST_OPEN) return;
    cd->fad = FAD_ORIGIN;
    if (!s->disc) cd->status = ST_NODISC;
    else {
        cd->startup_cycles = (unsigned)((uint64_t)sector_cycles(s) * 150u) + seek_time(s, FAD_ORIGIN, FAD_ORIGIN);
        cd->status = ST_BUSY;
    }
    sync(s);
}

void saturn_cd_reset(Saturn *s)
{
    SaturnCd *cd = &s->state.cdb;
    const uint8_t seek_reference = cd->seek_reference;
    memset(cd, 0, sizeof *cd);
    cd->seek_reference = seek_reference;   // a movie's timing choice survives a device reset
    reset_selectors(cd, 0xd4);
    cd->status = s->disc ? ST_PAUSE : ST_NODISC;
    if (s->disc && s->bios && s->bios_size >= 8) {
        // Cold spin-up takes one second before the pickup can settle at the start of track 1.
        cd->startup_cycles = (unsigned)((uint64_t)sector_cycles(s) * 150u) + seek_time(s, FAD_ORIGIN, FAD_ORIGIN);
        cd->status = ST_BUSY;
    }
    cd->fad = FAD_ORIGIN;
    cd->hirq = 0x0be1u;   // power-on: command-ready, disc changed (the BIOS reads the new disc and clears it), selector/host/copy/file flags
    reg_set(s, REG_MASK, 0);
    // Until the first command the response registers hold the block's signature, ASCII "\0CDBLOCK" (seen on the Ymir oracle).
    reg_set(s, REG_CR1, 0x0043); reg_set(s, REG_CR2, 0x4442); reg_set(s, REG_CR3, 0x4c4f); reg_set(s, REG_CR4, 0x434b);
    sync(s);
}

// Direct disc boot starts after disc detection and the first periodic report.
void saturn_cd_boot_hle(Saturn *s)
{
    if (!s->disc) return;
    SaturnCd *cd = &s->state.cdb;
    cd->hirq = (cd->hirq & (uint16_t)~HIRQ_DCHG) | HIRQ_SCDQ;
    cd->results_read = 1;
    cd->auth_type = disc_auth_type(s);
    cd->report_cycles = cd_clocks(s, 187065u);
    respond_periodic_status(s);
    sync(s);
}

void saturn_cd_write(Saturn *s, uint32_t address, unsigned width, uint32_t value)
{
    const uint32_t reg = (saturn_physical(address) - SATURN_CD_REGS) & 0x3f;
    if (reg == REG_HIRQ && width == 2) s->state.cdb.hirq &= (uint16_t)value;
    if (reg == REG_CR1 || reg == REG_CR2 || reg == REG_CR3) s->state.cdb.cmd_partial = 1;
    SaturnCd *cd = &s->state.cdb;
    if (reg == REG_CR4 && width == 2 && !cd->cmd_cycles) {
        cd->cmd_words[0] = reg_get(s, REG_CR1);
        cd->cmd_words[1] = reg_get(s, REG_CR2);
        cd->cmd_words[2] = reg_get(s, REG_CR3);
        cd->cmd_words[3] = (uint16_t)value;
        {
            const unsigned base = cd_clocks(s, 84);
            const uint64_t now = s->state.cycles + s->owed, bus = s->state.bus_until;
            const unsigned lead = bus > now && bus - now < 0x10000u ? (unsigned)(bus - now) : 0u;
            cd->cmd_cycles = base + lead;
        }
        cd->hirq &= (uint16_t)~HIRQ_CMOK;
    }
    sync(s);   // the generic store may have overwritten HIRQ; its value lives in the block state
}

int saturn_cd_is_data_port(uint32_t address)
{
    const uint32_t a = saturn_physical(address);
    return a - SATURN_CD_DATA < 4 || a - SATURN_CD_DATA16 < 4;
}

uint8_t saturn_cd_data_byte(Saturn *s, uint32_t *disc_offset)
{
    SaturnCd *cd = &s->state.cdb;
    *disc_offset = UINT32_MAX;
    if (cd->xfer_kind == 2) {
        const uint8_t v = cd->xfer_pos < sizeof cd->inline_buf ? cd->inline_buf[cd->xfer_pos] : 0;
        cd->xfer_pos++;
        return v;
    }
    if (cd->xfer_kind != 1) return 0;
    SaturnCdExtra *x = &s->state.cdx;
    if (cd->xfer_pos < x->xfer_base) x->xfer_index = x->xfer_base = 0;
    for (;;) {
        const uint32_t sector = x->xfer_index;
        if (sector >= cd->xfer_count || cd->xfer_first + sector >= cd->partition_size[cd->xfer_partition]) return 0;
        const uint32_t fad = cd->buf_fad[partition_base(cd, cd->xfer_partition) + cd->xfer_first + sector];
        const uint8_t *raw = raw_sector(s, fad);
        unsigned start;
        const unsigned length = sector_part(s, raw, &start), at = cd->xfer_pos - x->xfer_base;
        if (at >= length) { x->xfer_index++; x->xfer_base += length; continue; }
        cd->xfer_pos++;
        const unsigned in_raw = start + at, user = raw && raw[15] == 2 ? 24u : 16u;
        if (in_raw - user < SECTOR_USER) {   // user data: it has a disc offset
            const uint32_t offset = (fad - FAD_ORIGIN) * SECTOR_USER + (in_raw - user);
            const int byte = disc_byte(s, offset);
            if (byte < 0) return 0;
            *disc_offset = offset;
            return (uint8_t)byte;
        }
        if (raw) return raw[in_raw];
        // A user-data image: the sync pattern and a mode 1 header, nothing after the data.
        const unsigned frame = fad, m = frame / 4500u, sec = frame / 75u % 60u, f = frame % 75u;
        const uint8_t header[4] = { (uint8_t)(m / 10 << 4 | m % 10), (uint8_t)(sec / 10 << 4 | sec % 10), (uint8_t)(f / 10 << 4 | f % 10), 1 };
        return in_raw < 12 ? (in_raw == 0 || in_raw == 11 ? 0 : 0xff) : in_raw < 16 ? header[in_raw - 12] : 0;
    }
}

uint32_t saturn_cd_signature(const SaturnCd *cd)
{
    uint32_t h = cd->hirq * 2654435761u ^ cd->status ^ cd->fad * 40503u;
    if (cd->startup_cycles) h ^= cd->startup_cycles * 2654435761u;
    if (cd->auth_cycles || cd->auth_seek_cycles || cd->auth_type)
        h = (h ^ cd->auth_cycles ^ cd->auth_seek_cycles ^ cd->auth_type) * 2654435761u;
    if (cd->cmd_cycles) {
        h = (h ^ cd->cmd_cycles) * 2654435761u;
        for (unsigned i = 0; i < 4; i++) h = (h ^ cd->cmd_words[i]) * 2654435761u;
    }
    if (cd->pend_count) {
        h = (h ^ cd->pend_count) * 2654435761u;
        h = (h ^ cd->pend_fad) * 2654435761u;
        h = (h ^ cd->seek_cycles ^ cd->pace_acc ^ cd->spin ^ cd->spin_wait) * 2654435761u;
    }
    h = (h ^ cd->dir_lba ^ cd->dir_size ^ cd->root_cached) * 2654435761u;
    if (cd->dir_seek_cycles) h = (h ^ cd->dir_seek_cycles ^ cd->dir_seek_fad) * 2654435761u;
    if (cd->dir_cycles) h = (h ^ (uint32_t)cd->dir_cycles ^ (uint32_t)(cd->dir_cycles >> 32) ^ cd->dir_end_fad) * 2654435761u;
    h = (h ^ cd->report_cycles ^ cd->results_read) * 2654435761u;
    h = (h ^ cd->buf_count ^ cd->device_filter << 8 ^ cd->xfer_partition << 16) * 2654435761u;
    for (unsigned i = 0; i < SATURN_CD_SELECTORS; ++i) {
        const SaturnCdFilter *f = &cd->filters[i];
        h = (h ^ cd->partition_size[i] ^ f->mode << 8 ^ f->yes << 16 ^ (uint32_t)f->no << 24) * 2654435761u;
        h = (h ^ f->start) * 2654435761u;
        h = (h ^ f->range) * 2654435761u;
        h = (h ^ f->file ^ f->channel << 8 ^ f->submode << 16 ^ (uint32_t)f->coding << 24) * 2654435761u;
        h = (h ^ f->submask ^ f->coding_mask << 8) * 2654435761u;
    }
    for (unsigned i = 0; i < cd->buf_count; i++) h = (h ^ cd->buf_fad[i]) * 2654435761u;
    h = (h ^ cd->xfer_kind ^ (uint32_t)cd->xfer_first << 8 ^ (uint32_t)cd->xfer_count << 16) * 2654435761u;
    return (h ^ cd->xfer_pos) * 2654435761u;
}

// The DSY block "cdlog" (4112 bytes): {u32 total, 3 zero words}, then the 256 entries as little-endian words.
void saturn_cd_export_log(const Saturn *s, uint8_t out[4112])
{
    const SaturnCd *cd = &s->state.cdb;
    memset(out, 0, 16);
    for (unsigned k = 0; k < 4; k++) out[k] = (uint8_t)(cd->log_total >> (8 * k));
    // header bytes 4..15: HIRQ, HIRQ mask, CR1..CR4 as they are now (the same layout as the oracle's export)
    const uint16_t now[6] = { cd->hirq, reg_get(s, REG_MASK), reg_get(s, REG_CR1), reg_get(s, REG_CR2), reg_get(s, REG_CR3), reg_get(s, REG_CR4) };
    for (unsigned k = 0; k < 6; k++) { out[4 + k * 2] = (uint8_t)now[k]; out[5 + k * 2] = (uint8_t)(now[k] >> 8); }
    for (unsigned e = 0; e < 256; e++)
        for (unsigned w = 0; w < 8; w++) { out[16 + e * 16 + w * 2] = (uint8_t)cd->log[e][w]; out[17 + e * 16 + w * 2] = (uint8_t)(cd->log[e][w] >> 8); }
}
