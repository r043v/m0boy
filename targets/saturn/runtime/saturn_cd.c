#include <stdio.h>
#include <stdlib.h>
#include "saturn_devices.h"

#include <string.h>

// HLE of the Saturn CD block at command level (no drive timing, no subcode, no CD-DA): a command written to
// CR1..CR4 is answered after a short command latency and the sectors it asks for are in the buffer when it
// returns.  The disc is the read-only image the `Saturn` points at; the buffer holds frame addresses, not
// data, so a fork copies a few hundred bytes of state and the data is read from the image when it is
// transferred.  Unhandled commands are counted and the last one is recorded: nothing is silently accepted.
#define REG_HIRQ 0x08u
#define REG_MASK 0x0cu
#define REG_CR1 0x18u
#define REG_CR2 0x1cu
#define REG_CR3 0x20u
#define REG_CR4 0x24u

// Approximate host handshake latency, separate from mechanical and sector timing.
#define COMMAND_CYCLES 64u

#define HIRQ_CMOK 0x0001u
#define HIRQ_DRDY 0x0002u
#define HIRQ_CSCT 0x0004u
#define HIRQ_BFUL 0x0008u
#define HIRQ_PEND 0x0010u
#define HIRQ_DCHG 0x0020u
#define HIRQ_SCDQ 0x0400u
#define HIRQ_EHST 0x0080u
#define HIRQ_ESEL 0x0040u
#define HIRQ_EFLS 0x0200u

#define ST_PAUSE 0x01u
#define ST_PLAY 0x03u
#define ST_STANDBY 0x02u
#define ST_NODISC 0x07u
#define ST_SEEK 0x04u
#define FAD_ORIGIN 150u
#define SECTOR_USER 2048u

static uint16_t reg_get(const Saturn *s, unsigned reg)
{
    return (uint16_t)(s->state.cd[reg] << 8 | s->state.cd[reg + 1]);
}

static void reg_set(Saturn *s, unsigned reg, uint16_t value)
{
    s->state.cd[reg] = (uint8_t)(value >> 8);
    s->state.cd[reg + 1] = (uint8_t)value;
}

static uint32_t disc_sectors(const Saturn *s)
{
    if (!s->disc || !s->disc_sector) return 0;
    return (uint32_t)(s->disc_size / s->disc_sector);
}

// Byte `offset` of the user data of the data track (sector = offset / 2048), or -1 past the end of the image.
static int disc_byte(const Saturn *s, uint32_t offset)
{
    const uint64_t at = (uint64_t)(offset / SECTOR_USER) * s->disc_sector + s->disc_header + offset % SECTOR_USER;
    return s->disc && at < s->disc_size ? s->disc[at] : -1;
}

static void sync(Saturn *s)
{
    // CSCT mirrors the buffer (Yabause derives it on each HIRQ read): up while a sector is stored, down once all are freed.
    if (s->state.cdb.buf_count) s->state.cdb.hirq |= HIRQ_CSCT; else s->state.cdb.hirq &= (uint16_t)~HIRQ_CSCT;
    reg_set(s, REG_HIRQ, s->state.cdb.hirq);
    // The interrupt output follows HIRQ & HIRQMASK; the SCU latches it on the rising edge (external interrupt 0).
    const uint8_t line = (s->state.cdb.hirq & reg_get(s, REG_MASK)) != 0;
    if (line && !s->state.cdb.irq_line) saturn_raise_ext0(s);
    s->state.cdb.irq_line = line;
}

static void respond_status(Saturn *s)
{
    const SaturnCd *cd = &s->state.cdb;
    reg_set(s, REG_CR1, (uint16_t)(cd->status << 8 | cd->options << 4));   // low byte: options and repeat count, both 0 here (the oracle reports 0 too)
    reg_set(s, REG_CR2, 0x4101);
    reg_set(s, REG_CR3, (uint16_t)(0x0100 | (cd->fad >> 16 & 0xff)));
    reg_set(s, REG_CR4, (uint16_t)cd->fad);
}

static void respond_periodic_status(Saturn *s)
{
    respond_status(s);
    reg_set(s, REG_CR1, (uint16_t)(reg_get(s, REG_CR1) | 0x2000));
}

static void drop_sectors(SaturnCd *cd, unsigned first, unsigned count)
{
    if (first >= cd->buf_count) return;
    if (count > cd->buf_count - first) count = cd->buf_count - first;
    memmove(&cd->buf_fad[first], &cd->buf_fad[first + count], (cd->buf_count - first - count) * sizeof cd->buf_fad[0]);
    cd->buf_count -= count;
}

// A play or a file read feeds the buffer as it has room: what does not fit stays pending (the drive keeps playing)
// and moves in when the host frees sectors.  The end of the stream raises PEND (and EFLS for a file read).
// A play runs at the drive's pace (150 sectors/s at double speed = 2.5 per video frame, the rate seen on the Yabause oracle; two ticks per frame);
// a file read stays instantaneous.  `paced` limits the sectors moved by this call to that rate.
#define SECTOR_CYCLES 180523u   // one video frame (263 x 1716) / 2.5 = 150 sectors/s
#define SEEK_CYCLES 40000u   // what the Yabause oracle shows between Play and the first sector (about 20 polls of Get Sector Number)
static void stream_fill(Saturn *s, int paced)
{
    SaturnCd *cd = &s->state.cdb;
    if (!cd->pend_count) return;
    const uint32_t before = cd->pend_fad;
    unsigned room = paced ? 1u : ~0u;
    while (room-- && cd->pend_count && cd->pend_fad - FAD_ORIGIN < disc_sectors(s) && cd->buf_count < SATURN_CD_BUFFER) {
        cd->buf_fad[cd->buf_count++] = cd->pend_fad++;
        cd->pend_count--;
    }
    if (cd->pend_fad - FAD_ORIGIN >= disc_sectors(s)) cd->pend_count = 0;   // the disc ends
    if (cd->pend_fad != before) cd->hirq |= HIRQ_CSCT | HIRQ_SCDQ;
    cd->fad = cd->pend_fad;
    if (cd->pend_count) { cd->hirq |= HIRQ_BFUL; cd->status = ST_PLAY; return; }
    cd->hirq |= HIRQ_PEND | (cd->pend_file ? HIRQ_EFLS : 0u);
    cd->pend_file = 0;
    cd->play_end = cd->fad;
    cd->status = ST_PAUSE;
}

static void stream_begin(Saturn *s, uint32_t fad, uint32_t count, int file)
{
    SaturnCd *cd = &s->state.cdb;
    cd->pend_fad = fad; cd->pend_count = count; cd->pend_file = (uint8_t)file;
    cd->fad = fad;
    if (!count) { cd->hirq |= HIRQ_PEND | (file ? HIRQ_EFLS : 0u); cd->play_end = fad; cd->status = ST_PAUSE; return; }
    cd->status = ST_PLAY; cd->seek_cycles = SEEK_CYCLES;   // a play and a file read both go through the seek, then deliver sector by sector at the drive's pace (the oracle's Read File gives 3, 1, 1 sectors per poll)   // the drive seeks before the first sector (the Yabause game polls ~20 times)
}

static void play(Saturn *s, uint16_t cr1, uint16_t cr2, uint16_t cr3, uint16_t cr4)
{
    s->state.cdb.options = 0;
    SaturnCd *cd = &s->state.cdb;
    const uint32_t first = (uint32_t)(cr1 & 0xff) << 16 | cr2, last = (uint32_t)(cr3 & 0xff) << 16 | cr4;
    // Start: bit 23 flags a frame address, otherwise a track (track 1, the one data track, starts at FAD 150).
    // End: with bit 23, a number of frames counted from the start; otherwise a track, i.e. the end of that track,
    // which on this one-track image is the end of the disc.  All ones mean "no change" (the current end).
    uint32_t fad = first == 0xffffffu ? cd->fad : first & 0x800000u ? first & 0xfffffu : FAD_ORIGIN;
    const uint32_t disc_end = disc_sectors(s) + FAD_ORIGIN;
    uint32_t count = last == 0xffffffu ? (cd->play_end > fad ? cd->play_end - fad : 0)
                   : last & 0x800000u ? last & 0xfffffu : (disc_end > fad ? disc_end - fad : 0);
    stream_begin(s, fad, count, 0);
    cd->play_end = fad + count;
}

static void toc(Saturn *s)
{
    SaturnCd *cd = &s->state.cdb;
    uint8_t *t = cd->inline_buf;
    memset(t, 0xff, 408);
    const uint32_t lead_out = disc_sectors(s) + FAD_ORIGIN;
    // 102 entries of 4 bytes: tracks 1-99, then A0 (first track), A1 (last track), A2 (lead-out); ctrl/adr 41 = data track
    const uint32_t track1 = 0x41000000u | FAD_ORIGIN, a0 = 0x41010000u, a1 = 0x41010000u, a2 = 0x41000000u | lead_out;
    const uint32_t entries[4] = { track1, a0, a1, a2 }, at[4] = { 0, 99, 100, 101 };
    for (unsigned i = 0; i < 4; i++)
        for (unsigned b = 0; b < 4; b++) t[at[i] * 4 + b] = (uint8_t)(entries[i] >> (24 - 8 * b));
    cd->xfer_kind = 2;
    cd->xfer_pos = 0;
    cd->xfer_count = 1;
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

typedef struct { uint32_t lba, size; uint8_t flags, unit, gap; } IsoEntry;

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
            out->flags = (uint8_t)disc_byte(s, at + 25); out->unit = (uint8_t)disc_byte(s, at + 26); out->gap = (uint8_t)disc_byte(s, at + 27);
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
    IsoEntry e = { 0, 0, 0, 0, 0 };
    int found = 0;
    switch (op) {
    case 0x70: case 0x71:                                                   // Change Directory / Read Directory
        if (id == 0xffffffu) { cd->dir_lba = 0; }
        else {
            iso_entries(s, (unsigned)id, &e, &found);
            if (found && (e.flags & 2)) { cd->dir_lba = e.lba; cd->dir_size = e.size; }
        }
        // Read Directory fills the block's own file-system area (as on the Ymir oracle), never the selector buffer: the
        // directory sectors left in it would come out first at the next Get Sector Data.
        cd->hirq |= HIRQ_EFLS;
        respond_status(s);
        break;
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
            r[8] = e.unit; r[9] = e.gap; r[10] = (uint8_t)i; r[11] = e.flags;
            put += 12;
        }
        cd->xfer_kind = 2; cd->xfer_pos = 0; cd->xfer_count = 1;
        cd->hirq |= HIRQ_DRDY;
        reg_set(s, REG_CR1, (uint16_t)(cd->status << 8)); reg_set(s, REG_CR2, (uint16_t)(put / 2));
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
        stream_begin(s, fad, count, 1);
        respond_status(s);
        break;
    }
    default:                                                                // 75: Abort File
        cd->pend_count = 0; cd->pend_file = 0; if (cd->status == ST_PLAY) cd->status = ST_PAUSE;
        cd->hirq |= HIRQ_EFLS;
        respond_status(s);
        break;
    }
}

static void command(Saturn *s)
{
    SaturnCd *cd = &s->state.cdb;
    const uint16_t cr1 = cd->cmd_words[0], cr2 = cd->cmd_words[1], cr3 = cd->cmd_words[2], cr4 = cd->cmd_words[3];
    cd->commands++;
    static int cd_log = -1;
    if (cd_log < 0) cd_log = getenv("SATURN_CD_LOG") != NULL;
    if (cd_log) fprintf(stderr, "cd#%u %04x %04x %04x %04x pc=%08x\n", (unsigned)cd->commands, cr1, cr2, cr3, cr4, (unsigned)s->state.cpu.pc);
    cd->cmd_partial = 0; cd->quiet_ticks = 0;
    if (!s->disc) cd->status = ST_NODISC;
    cd->hirq |= HIRQ_CMOK;
    switch (cr1 >> 8) {
    case 0x00: respond_status(s); break;                                    // Get Status
    case 0x01:                                                              // Get Hardware Info
        reg_set(s, REG_CR1, (uint16_t)(cd->status << 8 | cd->options << 4)); reg_set(s, REG_CR2, 0x0201);   // hardware flags, then the hardware version
        reg_set(s, REG_CR3, 0); reg_set(s, REG_CR4, 0x0400);
        break;
    case 0x02: toc(s); cd->hirq |= HIRQ_DRDY;                               // Get TOC
        reg_set(s, REG_CR1, (uint16_t)(cd->status << 8)); reg_set(s, REG_CR2, 0xcc);   // no option flags here: the game reads CR1:CR2 as a 24-bit word count
        reg_set(s, REG_CR3, 0); reg_set(s, REG_CR4, 0);
        break;
    case 0x03: {                                                            // Get Session Info
        const uint32_t out = disc_sectors(s) + FAD_ORIGIN;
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
        cd->buf_count = 0; cd->xfer_kind = 0; cd->pend_count = 0; cd->pend_file = 0; cd->status = s->disc ? ST_PAUSE : ST_NODISC; cd->fad = FAD_ORIGIN;
        cd->hirq |= HIRQ_ESEL;   // the selectors are reset: a game waits for this flag after the initialisation
        respond_status(s);
        break;
    case 0x06:                                                              // End Data Transfer
        if (cd->xfer_kind == 1 && cd->xfer_delete) drop_sectors(cd, cd->xfer_first, cd->xfer_count);
        {   // the response carries the number of words that were read from the data port (0xffffff when none)
            const uint32_t words = cd->xfer_kind ? cd->xfer_pos / 2 : 0;
            cd->xfer_kind = 0; cd->xfer_delete = 0;
            cd->hirq |= HIRQ_EHST;
            reg_set(s, REG_CR1, (uint16_t)(cd->status << 8 | (words ? words >> 16 & 0xff : 0xff)));
            reg_set(s, REG_CR2, words ? (uint16_t)words : 0xffff); reg_set(s, REG_CR3, 0); reg_set(s, REG_CR4, 0);
        }
        break;
    case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75:
        file_system(s, cr1 >> 8, cr1, cr2, cr3, cr4); break;
    case 0x10: play(s, cr1, cr2, cr3, cr4); respond_status(s); break;       // Play Disc
    case 0x30: case 0x40: case 0x42: case 0x44: case 0x46:                  // device connection, filter range/subheader/mode/connection
        cd->hirq |= HIRQ_ESEL; respond_status(s); break;                    // single buffer partition: the filters are not modelled, but the selector flag is raised
    case 0x11: case 0x12:                                                   // Seek: start 0 stops the drive (standby), otherwise it pauses on its frame address
        cd->status = (cr1 >> 8) == 0x11 && !(cr1 & 0xff) && !cr2 && s->disc ? ST_STANDBY : ST_PAUSE; cd->hirq |= HIRQ_PEND; respond_status(s); break;
    case 0x54: {                                                            // Get Sector Info: frame address of a buffered sector, no subheader
        const unsigned i = cr2 & 0xff;
        if (i >= cd->buf_count) { cd->unhandled++; cd->last_unhandled = 0x54; reg_set(s, REG_CR1, (uint16_t)(0x80u << 8 | (cr1 & 0xff))); break; }   // rejected
        const uint32_t fad = cd->buf_fad[i];
        reg_set(s, REG_CR1, (uint16_t)(cd->status << 8 | cd->options << 4 | (fad >> 16 & 0xff))); reg_set(s, REG_CR2, (uint16_t)fad);
        reg_set(s, REG_CR3, 0); reg_set(s, REG_CR4, 0);
        cd->hirq |= HIRQ_ESEL;
        break;
    }
    case 0x67:                                                              // Get Copy Error: no copy ever fails
        reg_set(s, REG_CR1, (uint16_t)(cd->status << 8 | cd->options << 4)); reg_set(s, REG_CR2, 0); reg_set(s, REG_CR3, 0); reg_set(s, REG_CR4, 0);
        break;
    case 0x60: cd->hirq |= HIRQ_ESEL; respond_status(s); break;                                    // Set Sector Length: only 2048-byte user data is modelled
    case 0x48: cd->buf_count = 0; cd->hirq |= HIRQ_ESEL; respond_status(s); break;   // Reset Selector
    case 0x50:                                                              // Get Buffer Size
        reg_set(s, REG_CR1, (uint16_t)(cd->status << 8 | cd->options << 4)); reg_set(s, REG_CR2, (uint16_t)(SATURN_CD_BUFFER - cd->buf_count));   // free blocks
        reg_set(s, REG_CR3, 0x1800); reg_set(s, REG_CR4, SATURN_CD_BUFFER);   // 24 selectors, total blocks
        break;
    case 0x51:                                                              // Get Sector Number
        reg_set(s, REG_CR1, (uint16_t)(cd->status << 8 | cd->options << 4)); reg_set(s, REG_CR2, 0); reg_set(s, REG_CR3, 0);
        reg_set(s, REG_CR4, cd->buf_count);
        break;
    case 0x52: {                                                            // Calculate Actual Size: 2048-byte sectors, counted in words
        const unsigned first = cr2, count = cr4;
        const unsigned avail = first < cd->buf_count ? cd->buf_count - first : 0;
        cd->calc_words = (uint32_t)(count < avail ? count : avail) * (SECTOR_USER / 2);
        cd->hirq |= HIRQ_ESEL; respond_status(s); break;
    }
    case 0x53:                                                              // Get Actual Size
        reg_set(s, REG_CR1, (uint16_t)(cd->status << 8 | cd->options << 4 | (cd->calc_words >> 16 & 0xff))); reg_set(s, REG_CR2, (uint16_t)cd->calc_words);
        reg_set(s, REG_CR3, 0); reg_set(s, REG_CR4, 0);
        cd->hirq |= HIRQ_ESEL;
        break;
    case 0x61: case 0x63: {                                                 // Get Sector Data / Get then Delete
        const unsigned first = cr2, count = cr4 == 0xffff ? cd->buf_count - (first < cd->buf_count ? first : cd->buf_count) : cr4;
        if (first >= cd->buf_count || !count) { cd->unhandled++; cd->last_unhandled = cr1 >> 8; respond_status(s); break; }
        cd->xfer_kind = 1; cd->xfer_pos = 0; cd->xfer_first = (uint16_t)first;
        cd->xfer_count = (uint16_t)(count > (unsigned)(cd->buf_count - first) ? cd->buf_count - first : count);
        cd->xfer_delete = (cr1 >> 8) == 0x63;
        cd->hirq |= HIRQ_DRDY | HIRQ_EHST;
        respond_status(s);
        break;
    }
    case 0x62:                                                              // Delete Sector Data
        drop_sectors(cd, cr2, cr4 == 0xffff ? cd->buf_count : cr4);
        cd->hirq |= HIRQ_EHST;
        respond_status(s);
        break;
    case 0xe0:                                                              // Authenticate Device: the disc is taken as an authentic Saturn disc
        cd->hirq |= HIRQ_EFLS; respond_status(s); break;
    case 0xe1:                                                              // Get Device Authentication Status: 4 = Saturn disc authenticated
        reg_set(s, REG_CR1, (uint16_t)(cd->status << 8 | cd->options << 4)); reg_set(s, REG_CR2, s->disc ? 4 : 0);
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

unsigned saturn_cd_deadline(const Saturn *s)
{
    const SaturnCd *cd = &s->state.cdb;
    unsigned d = UINT32_MAX;
    if (cd->seek_cycles) d = cd->seek_cycles;
    else if (cd->pend_count) d = cd->pace_acc < SECTOR_CYCLES ? SECTOR_CYCLES - cd->pace_acc : 1;
    if (cd->cmd_cycles && cd->cmd_cycles < d) d = cd->cmd_cycles;
    return d ? d : 1;
}

void saturn_cd_advance(Saturn *s, unsigned cycles)
{
    SaturnCd *cd = &s->state.cdb;
    unsigned credit = cycles;
    if (cd->seek_cycles) {
        credit = s->last_cycles && s->last_cycles < cycles ? s->last_cycles : cycles;   // a seek ending inside a batch: only the closing instruction ran streaming
        cd->seek_cycles = cycles < cd->seek_cycles ? cd->seek_cycles - cycles : 0;
        if (!cd->seek_cycles) { stream_fill(s, 1); sync(s); }   // the first sector lands when the seek ends
    }
    if (cd->pend_count && !cd->seek_cycles) {   // the drive delivers one sector every 1/150 s of emulated time
        cd->pace_acc += credit;
        while (cd->pace_acc >= SECTOR_CYCLES) { cd->pace_acc -= SECTOR_CYCLES; stream_fill(s, 1); sync(s); }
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
        if (op != 0x00 && op != 0x50 && op != 0x51) {
            memmove(cd->log[0], cd->log[1], sizeof cd->log - sizeof cd->log[0]);
            for (unsigned i = 0; i < 4; i++) { cd->log[255][i] = cd->cmd_words[i]; cd->log[255][4 + i] = reg_get(s, REG_CR1 + 4 * i); }
            cd->log_total++;
        }
    }
    if (getenv("SATURN_CD_LOG")) fprintf(stderr, "  -> %04x %04x %04x %04x hirq=%04x\n", reg_get(s, REG_CR1), reg_get(s, REG_CR2), reg_get(s, REG_CR3), reg_get(s, REG_CR4), (unsigned)cd->hirq);
}

// The drive reports a subcode-Q update about every 1/75 s while the disc turns: the host raises it at each video edge.
void saturn_cd_tick(Saturn *s)
{
    SaturnCd *cd = &s->state.cdb;
    if (!s->disc) return;
    cd->hirq |= HIRQ_SCDQ;
    if (getenv("DEEPEEL_SAT_CDTRACE")) fprintf(stderr, "cdt f%u buf=%u pend=%u fad=%x xfer=%u seek=%u\n", (unsigned)s->state.frame, (unsigned)cd->buf_count, (unsigned)cd->pend_count, (unsigned)cd->fad, (unsigned)cd->xfer_kind, cd->seek_cycles);
    // Idle drive: the response registers carry the periodic status report (status code | 0x20) instead of the last response.
    if ((cd->commands || cd->quiet_ticks) && !cd->cmd_cycles && !cd->cmd_partial && cd->quiet_ticks < 255 && ++cd->quiet_ticks >= 2)
        respond_periodic_status(s);
    sync(s);
}

void saturn_cd_reset(Saturn *s)
{
    SaturnCd *cd = &s->state.cdb;
    memset(cd, 0, sizeof *cd);
    cd->status = s->disc ? ST_PAUSE : ST_NODISC;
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
    cd->quiet_ticks = 2;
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
        cd->cmd_cycles = COMMAND_CYCLES;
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
    const uint32_t sector = cd->xfer_pos / SECTOR_USER;
    if (sector >= cd->xfer_count) return 0;
    const uint32_t fad = cd->buf_fad[cd->xfer_first + sector];
    const uint32_t offset = (fad - FAD_ORIGIN) * SECTOR_USER + cd->xfer_pos % SECTOR_USER;
    cd->xfer_pos++;
    const int byte = disc_byte(s, offset);
    if (byte < 0) return 0;
    *disc_offset = offset;
    return (uint8_t)byte;
}

uint32_t saturn_cd_signature(const SaturnCd *cd)
{
    uint32_t h = cd->hirq * 2654435761u ^ cd->status ^ cd->fad * 40503u;
    if (cd->cmd_cycles) {
        h = (h ^ cd->cmd_cycles) * 2654435761u;
        for (unsigned i = 0; i < 4; i++) h = (h ^ cd->cmd_words[i]) * 2654435761u;
    }
    h = (h ^ cd->buf_count) * 2654435761u;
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
