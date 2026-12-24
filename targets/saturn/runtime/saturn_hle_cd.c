#include "saturn_hle_internal.h"
#include "saturn_pack.h"

#include <string.h>

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
}

static const uint8_t *disc_header(const SaturnImage *image)
{
    if (!image || !image->disc || !image->sector_size ||
        image->disc_size < (size_t)image->sector_header + 16) return NULL;
    const uint8_t *h = image->disc + image->sector_header;
    if (image->disc_size < (size_t)image->sector_header + 0x100) return NULL;
    return h;
}

static int disc_sector(const SaturnImage *image, uint32_t lba, uint8_t out[2048])
{
    if (!image || !image->disc || !image->sector_size || image->sector_size < 2048) return 0;
    const uint64_t at = (uint64_t)lba * image->sector_size + image->sector_header;
    if (at + 2048 > image->disc_size) return 0;
    saturn_disc_need(&image->toc, image->disc + at, 2048);
    memcpy(out, image->disc + at, 2048);
    return 1;
}

static int load_range(Saturn *s, const SaturnImage *image, uint32_t lba, uint32_t size, uint32_t dest)
{
    uint8_t sector[2048];
    uint32_t done = 0;
    while (done < size) {
        if (!disc_sector(image, lba + done / 2048u, sector)) return 0;
        const uint32_t chunk = size - done < 2048u ? size - done : 2048u;
        for (uint32_t i = 0; i < chunk; i++) saturn_poke(s, dest + done + i, sector[i]);
        done += chunk;
    }
    return 1;
}

static int first_root_extent(const SaturnImage *image, uint32_t *lba, uint32_t *size)
{
    uint8_t sector[2048];
    if (!disc_sector(image, 16, sector) || memcmp(sector + 1, "CD001", 5)) return 0;
    const uint32_t root = le32(sector + 158);
    const uint32_t root_size = le32(sector + 166);
    if (!root_size || root_size > 256u * 2048u) return 0;
    for (uint32_t pos = 0; pos < root_size; pos += 2048u) {
        if (!disc_sector(image, root + pos / 2048u, sector)) return 0;
        const uint32_t left = root_size - pos < 2048u ? root_size - pos : 2048u;
        for (uint32_t at = 0; at < left && sector[at]; at += sector[at]) {
            const uint8_t *rec = sector + at;
            if (rec[0] < 34 || rec[0] > left - at || rec[32] > rec[0] - 33) return 0;
            if (rec[25] & 2u) continue;
            if ((rec[25] & 0x80u) || rec[26] || rec[27]) return 0;
            *lba = le32(rec + 2);
            *size = le32(rec + 10);
            return *size != 0;
        }
    }
    return 0;
}

int saturn_hle_disc_starts(const SaturnImage *image)
{
    const uint8_t *header = image ? disc_header(image) : NULL;
    return header && !memcmp(header, "SEGA SEGASATURN ", 16);
}

int saturn_hle_boot_load_disc(Saturn *s, const SaturnImage *image, uint32_t *entry, uint32_t *stack)
{
    const uint8_t *header = disc_header(image);
    if (!header) return 0;
    if (memcmp(header, "SEGA SEGASATURN ", 16)) return 0;
    const uint32_t ip_size = be32(header + 0xe0);
    if (!ip_size || ip_size > 16u * 2048u) return 0;
    uint32_t first_addr = saturn_physical(be32(header + 0xf0));
    if (!load_range(s, image, 0, ip_size, SATURN_IP)) return 0;
    for (uint32_t i = 0; i < 256u; i++) saturn_poke(s, 0x06000c00u + i, header[i]);
    uint32_t lba = 0, size = 0;
    if (first_root_extent(image, &lba, &size)) {
        if (!first_addr) first_addr = 0x060002b0u;
        if (size > SATURN_WRAM_SIZE || (first_addr & 1u)) return 0;
        if (!load_range(s, image, lba, size, first_addr)) return 0;
    }
    if (entry) *entry = be32(header + 0x10); /* unused by Saturn; caller keeps image entry */
    if (stack) *stack = be32(header + 0xe8);
    return 1;
}

static void wait_cd_command(Saturn *s)
{
    for (unsigned guard = 0; guard < 4096 && s->state.cdb.cmd_cycles; guard++)
        saturn_devices_tick(s, s->state.cdb.cmd_cycles);
}

static int issue_cd_command(Saturn *s, uint16_t cr1, uint16_t cr2, uint16_t cr3, uint16_t cr4)
{
    saturn_bus_write(s, SATURN_CD_REGS + 0x18, 2, cr1);
    saturn_bus_write(s, SATURN_CD_REGS + 0x1c, 2, cr2);
    saturn_bus_write(s, SATURN_CD_REGS + 0x20, 2, cr3);
    saturn_bus_write(s, SATURN_CD_REGS + 0x24, 2, cr4);
    wait_cd_command(s);
    return 1;
}

/* ------------------------------------------------------------------------- *
 * Disc services of the boot ROM.  They drive the CD block with its own commands and take the time the drive takes: a service
 * that has to wait keeps the program counter on its entry (cd_wait) and is entered again at the next step, so interrupts are
 * served meanwhile.  The answers are the ones the console gives (measured service by service on the US and JP images).
 * ------------------------------------------------------------------------- */
#define CD_HIRQ (SATURN_CD_REGS + 0x08u)
#define CD_CR1 (SATURN_CD_REGS + 0x18u)
#define CD_CR2 (SATURN_CD_REGS + 0x1cu)
#define CD_CR4 (SATURN_CD_REGS + 0x24u)
#define HIRQ_DATA_READY 0x0002u
#define HIRQ_BUFFER_DONE 0x0040u
#define HIRQ_TRANSFER_END 0x0080u
#define HIRQ_FILE_DONE 0x0200u
#define WORK_IP_SKIP 0x06000278u     /* sectors skipped in front of the system area being looked for */
#define WORK_IP_SHORT 0x0600027cu    /* the last read was not of the expected size */
#define IP_BUFFER 0x06002000u
#define FIRST_FILE 2u                /* entries 0 and 1 of a directory are itself and its parent */

enum { CD_NO_DISC = -2, CD_NO_DATA_TRACK = -3, CD_NOT_SATURN = -51, CD_BAD_SKIP = -53, CD_NO_FILE = -75, CD_NO_FILE_INFO = -77,
       CD_FILE_SHORT = -78, CD_BAD_DEST = -79, CD_NO_MPEG_CARD = -31, CD_NO_MPEG_ROM = -92 };

/* 16 bits: 0 = the disc is being recognised, 1 = the sectors are coming.  It is the word of $06000380-$060003A0 that the
   interrupt masks leave free: they start one word later on a Japanese console. */
static uint32_t ip_state(const Saturn *s) { return s->hle->profile->area == 'J' ? 0x06000380u : 0x060003a0u; }

static int answer(Saturn *s, int32_t value)
{
    s->sh->cpu.r[0] = (uint32_t)value;
    return HLE_RETURN_NORMAL;
}

static void cd_command(Saturn *s, uint16_t clear, uint16_t cr1, uint16_t cr2, uint16_t cr3, uint16_t cr4)
{
    wait_cd_command(s);
    saturn_bus_write(s, CD_HIRQ, 2, (uint16_t)~(clear | 1u));
    issue_cd_command(s, cr1, cr2, cr3, cr4);
}

/* Short answers only (a few hundred clocks): what the drive itself does is waited for with cd_wait. */
static int cd_flag(Saturn *s, uint16_t flag)
{
    for (unsigned guard = 0; guard < 4096; guard++) {
        if (saturn_bus_read(s, CD_HIRQ, 2) & flag) return 1;
        saturn_devices_tick(s, 16);
    }
    return 0;
}

static unsigned cd_drive(Saturn *s)
{
    cd_command(s, 0, 0, 0, 0, 0);
    return saturn_bus_read(s, CD_CR1, 2) >> 8 & 0xfu;
}

static int cd_no_disc(unsigned drive) { return drive == 6u || drive == 7u; }   /* tray open, no disc */

static void cd_read_words(Saturn *s, uint32_t dest, uint32_t longs, uint32_t keep)
{
    for (uint32_t i = 0; i < longs; i++) {
        const uint32_t v = saturn_bus_read(s, 0x25818000u, 4);
        for (unsigned b = 0; b < 4 && i * 4u + b < keep; b++) saturn_bus_write(s, dest + i * 4u + b, 1, v >> (24 - 8 * b) & 0xffu);
    }
    cd_command(s, HIRQ_DATA_READY | HIRQ_TRANSFER_END, 0x0600, 0, 0, 0);
}

/* Abort what runs, drop the buffers and give every selector its first state; `whole` also puts the drive back at rest. */
static void cd_reset(Saturn *s, int whole)
{
    if (whole) cd_command(s, 0, 0x0400, 0, 0, 0);
    cd_command(s, HIRQ_FILE_DONE, 0x7500, 0, 0, 0);
    (void)cd_flag(s, HIRQ_FILE_DONE);
    cd_command(s, HIRQ_TRANSFER_END, 0x0600, 0, 0, 0);
    cd_command(s, HIRQ_BUFFER_DONE, 0x48fc, 0, 0, 0);
    (void)cd_flag(s, HIRQ_BUFFER_DONE);
    cd_command(s, HIRQ_BUFFER_DONE, 0x6000, 0, 0, 0);
}

static unsigned cd_buffered(Saturn *s)
{
    cd_command(s, 0, 0x5100, 0, 0, 0);
    return saturn_bus_read(s, CD_CR4, 2);
}

/* Takes `count` sectors out of the buffer; only the first `keep` bytes are stored. */
static int cd_take(Saturn *s, unsigned count, uint32_t dest, uint32_t keep)
{
    cd_command(s, HIRQ_DATA_READY | HIRQ_TRANSFER_END, 0x6300, 0, 0, (uint16_t)count);
    if (!cd_flag(s, HIRQ_DATA_READY)) return 0;
    cd_read_words(s, dest, count * 512u, keep);
    return cd_flag(s, HIRQ_TRANSFER_END);
}

/* A service that waits is entered again with the registers of its call: the same service, return address and stack. */
unsigned *saturn_hle_step(Saturn *s, SaturnHle *h)
{
    const SaturnCpu *c = &s->sh->cpu;
    if (h->wait_pc != h->current_pc || h->wait_pr != c->pr || h->wait_sp != c->r[15]) {
        h->wait_pc = h->current_pc; h->wait_pr = c->pr; h->wait_sp = c->r[15];
        h->wait_step = 0;
    }
    return &h->wait_step;
}

static int cd_wait(Saturn *s)
{
    s->extra_cycles += 256u;
    return HLE_RETURN_WAIT;
}

static int cd_end(Saturn *s, SaturnHle *h, int32_t value)
{
    h->wait_pc = 0;
    return answer(s, value);
}

/* Lets the drive recognise the disc: 0, or why it cannot. */
static int32_t disc_auth_start(Saturn *s)
{
    if (cd_no_disc(cd_drive(s))) return CD_NO_DISC;
    cd_command(s, HIRQ_DATA_READY | HIRQ_TRANSFER_END, 0x0200, 0, 0, 0);
    if (!(saturn_bus_read(s, CD_CR1, 2) & 0x4000u) || !cd_flag(s, HIRQ_DATA_READY)) return CD_NO_DISC;
    uint32_t first = 0;
    for (unsigned i = 0; i < 102; i++) {
        const uint32_t v = saturn_bus_read(s, 0x25818000u, 4);
        if (!i) first = v;
    }
    cd_command(s, HIRQ_TRANSFER_END, 0x0600, 0, 0, 0);
    if (first == 0xffffffffu || !(first >> 28 & 4u)) return CD_NO_DATA_TRACK;
    cd_command(s, HIRQ_FILE_DONE, 0xe000, 0, 0, 0);
    return 0;
}

/* 1: a Saturn disc, 0: not known yet. */
static int32_t disc_auth_poll(Saturn *s)
{
    if (!(saturn_bus_read(s, CD_HIRQ, 2) & HIRQ_FILE_DONE)) return 0;
    cd_command(s, 0, 0xe100, 0, 0, 0);
    return saturn_bus_read(s, CD_CR2, 2) == 4u ? 1 : CD_NOT_SATURN;
}

int saturn_hle_cd_disc_auth(Saturn *s, SaturnHle *h)
{
    (void)h;
    return answer(s, (int32_t)s->sh->cpu.r[4] < 0 ? disc_auth_poll(s) : disc_auth_start(s));
}

int saturn_hle_cd_disc_auth_wait(Saturn *s, SaturnHle *h)
{
    unsigned *step = saturn_hle_step(s, h);
    if (!*step) {
        const int32_t r = disc_auth_start(s);
        if (r) return cd_end(s, h, r);
        *step = 1;
        return cd_wait(s);
    }
    const int32_t r = disc_auth_poll(s);
    if (!r) return cd_wait(s);
    if (r == 1) return cd_end(s, h, 0);
    h->wait_pc = 0;
    return saturn_hle_sys_execdmp(s, h);   /* not a Saturn disc: the player takes over */
}

/* System area: `ip_read` starts or ends one read of 16 - skip sectors, 0 while the drive works. */
static int32_t ip_read(Saturn *s, uint32_t dest, uint32_t skip)
{
    if (skip > 14u) return CD_BAD_SKIP;
    const unsigned count = 16u - skip;
    if (!saturn_bus_read(s, ip_state(s), 2)) {
        const int32_t r = disc_auth_poll(s);
        if (r != 1) return r;
        cd_reset(s, 0);
        cd_command(s, 0, 0x3000, 0, 0, 0);
        cd_command(s, 0, 0x1080, (uint16_t)(150u + skip), 0x0080, (uint16_t)count);
        saturn_bus_write(s, ip_state(s), 2, 1);
        return 0;
    }
    if (cd_buffered(s) < count) return 0;
    saturn_bus_write(s, ip_state(s), 2, 0);
    return cd_take(s, count, dest, count * 2048u) ? (int32_t)(count * 2048u) : -1;
}

int saturn_hle_cd_ip_start(Saturn *s, SaturnHle *h)
{
    (void)h;
    saturn_bus_write(s, WORK_IP_SKIP, 4, 0);
    saturn_bus_write(s, WORK_IP_SHORT, 4, 0);
    saturn_bus_write(s, ip_state(s), 2, 0);
    if (cd_no_disc(cd_drive(s))) return answer(s, CD_NO_DISC);
    cd_reset(s, 1);
    return answer(s, disc_auth_start(s));
}

static int is_system_area(Saturn *s, uint32_t at)
{
    static const char mark[] = "SEGA SEGASATURN ";
    for (unsigned i = 0; i < 16; i++) if (saturn_bus_read(s, at + i, 1) != (uint8_t)mark[i]) return 0;
    return 1;
}

/* 0: not there yet, -1: no system area on this disc, else its size; it is left at IP_BUFFER. */
static int32_t ip_poll(Saturn *s)
{
    const uint32_t skip = saturn_bus_read(s, WORK_IP_SKIP, 4);
    int32_t size = ip_read(s, IP_BUFFER, skip);
    if (size <= 0) return size ? -1 : 0;
    if ((uint32_t)size != 0x8000u - (skip << 11)) saturn_bus_write(s, WORK_IP_SHORT, 4, 1);
    for (; size >= 0x1000; size -= 0x800) {
        if (is_system_area(s, IP_BUFFER) && (uint32_t)size >= saturn_bus_read(s, IP_BUFFER + 0xe0u, 4)) return size;
        if (size < 0x1800) break;
        for (uint32_t i = 0; i < (uint32_t)size - 0x800u; i += 4)
            saturn_bus_write(s, IP_BUFFER + i, 4, saturn_bus_read(s, IP_BUFFER + 0x800u + i, 4));
    }
    if (!saturn_bus_read(s, WORK_IP_SHORT, 4) || skip >= 14u) return -1;
    saturn_bus_write(s, WORK_IP_SKIP, 4, skip + 1u);
    saturn_bus_write(s, WORK_IP_SHORT, 4, 0);
    return 0;
}

/* The system area must be a Saturn one, for the area of this console.  A console also compares the security code with its own
   copy (-4) and the licence blocks of the areas (-8): those images are not here, both are taken as good. */
static int32_t ip_check(Saturn *s, const SaturnHle *h, uint32_t size)
{
    if (size < 0x1000u || size > 0x8000u || !is_system_area(s, IP_BUFFER)) return -1;
    for (unsigned i = 0; i < 0x20; i += 4) saturn_bus_write(s, 0x060002a0u + i, 4, saturn_bus_read(s, IP_BUFFER + 0xe0u + i, 4));
    for (unsigned i = 0; i < 0x100; i += 4) saturn_bus_write(s, 0x06000c00u + i, 4, saturn_bus_read(s, IP_BUFFER + i, 4));
    int here = 0;
    for (unsigned i = 0; i < 10; i++) here |= saturn_bus_read(s, IP_BUFFER + 0x40u + i, 1) == (uint8_t)h->profile->area;
    if (!here) return -8;
    saturn_bus_write(s, 0x06000254u, 4, IP_BUFFER + 0x100u);
    return 0;
}

int saturn_hle_cd_ip_poll(Saturn *s, SaturnHle *h) { (void)h; return answer(s, ip_poll(s)); }
int saturn_hle_cd_ip_check(Saturn *s, SaturnHle *h) { return answer(s, ip_check(s, h, s->sh->cpu.r[6])); }

/* 1: wait, 0: a Saturn disc is ready to start, else why it is not. */
int saturn_hle_cd_ip_ready(Saturn *s, SaturnHle *h)
{
    static const char player[] = "SEGAPLAYER";
    int32_t r = ip_poll(s);
    if (!r) return answer(s, 1);
    if ((r = ip_check(s, h, (uint32_t)r)) != 0) return answer(s, r);
    for (unsigned i = 0; i < 10; i++) if (saturn_bus_read(s, IP_BUFFER + 0x20u + i, 1) != (uint8_t)player[i]) return answer(s, 0);
    return answer(s, -2);
}

int saturn_hle_cd_start_disc(Saturn *s, SaturnHle *h)
{
    saturn_bus_write(s, 0x06000290u, 4, 3);
    int32_t r = ip_poll(s);
    if (!r) return answer(s, 1);
    if ((r = ip_check(s, h, (uint32_t)r)) != 0) return answer(s, r);
    return saturn_hle_sys_execdmp(s, h);   /* the disc starts */
}

/* First file of the root directory: `first_file_start` sets the drive on it, `first_file_read` brings it to memory. */
static int first_file_start(Saturn *s, SaturnHle *h, unsigned *step)
{
    if (!*step) {
        if (cd_no_disc(cd_drive(s))) return cd_end(s, h, CD_NO_DISC);
        cd_command(s, HIRQ_FILE_DONE, 0x7000, 0, 0x00ff, 0xffff);
        *step = 1;
        return cd_wait(s);
    }
    if (!(saturn_bus_read(s, CD_HIRQ, 2) & HIRQ_FILE_DONE)) return cd_wait(s);
    cd_command(s, 0, 0x7200, 0, 0, 0);
    if (!saturn_bus_read(s, CD_CR2, 2)) return cd_end(s, h, CD_NO_FILE);
    cd_command(s, HIRQ_FILE_DONE, 0x7400, 0, 0, FIRST_FILE);
    return cd_end(s, h, 0);
}

static int first_file_read(Saturn *s, SaturnHle *h, unsigned *step, uint32_t dest)
{
    dest = (dest + 3u) & ~3u;
    if (!*step) {
        const uint32_t a = dest & 0x1fffffffu;
        if (h->profile->area != 'J' && !(a >= 0x06003000u && a <= 0x06100000u) && !(a >= 0x00200000u && a <= 0x00300000u)) {
            cd_command(s, HIRQ_FILE_DONE, 0x7500, 0, 0, 0);
            return cd_end(s, h, CD_BAD_DEST);
        }
        if (cd_no_disc(cd_drive(s))) return cd_end(s, h, CD_NO_FILE_INFO);
        cd_command(s, 0, 0x7200, 0, 0, 0);
        if (!saturn_bus_read(s, CD_CR2, 2)) return cd_end(s, h, CD_NO_FILE_INFO);
        cd_command(s, HIRQ_DATA_READY | HIRQ_TRANSFER_END, 0x7300, 0, 0, FIRST_FILE);
        if (!cd_flag(s, HIRQ_DATA_READY)) return cd_end(s, h, CD_NO_FILE_INFO);
        (void)saturn_bus_read(s, 0x25818000u, 4);
        h->file_size = saturn_bus_read(s, 0x25818000u, 4);
        (void)saturn_bus_read(s, 0x25818000u, 4);
        cd_command(s, HIRQ_TRANSFER_END, 0x0600, 0, 0, 0);
        h->file_done = 0;
        *step = 1;
    }
    const uint32_t left = h->file_size - h->file_done;
    /* over once the drive has stopped: its end of play must not be taken for the end of what follows */
    if (!left) return cd_drive(s) != 1u ? cd_wait(s) : cd_end(s, h, (int32_t)h->file_size);
    unsigned ready = cd_buffered(s);
    if (!ready) {
        const SaturnCd *cd = &s->state.cdb;
        /* the drive stopped and nothing is left to take */
        return !cd->pend_count && !cd->seek_cycles && !cd->end_detect_cycles && !cd->end_pause_cycles ? cd_end(s, h, CD_FILE_SHORT) : cd_wait(s);
    }
    const uint32_t need = (left + 2047u) / 2048u;
    if (ready > need) ready = need;
    if (ready > 16u) ready = 16u;
    const uint32_t bytes = ready * 2048u < left ? ready * 2048u : left;
    if (!cd_take(s, ready, dest + h->file_done, bytes)) return cd_end(s, h, CD_FILE_SHORT);
    h->file_done += bytes;
    return cd_wait(s);
}

int saturn_hle_cd_first_file_start(Saturn *s, SaturnHle *h) { return first_file_start(s, h, saturn_hle_step(s, h)); }

int saturn_hle_cd_first_file(Saturn *s, SaturnHle *h)
{
    unsigned *step = saturn_hle_step(s, h);
    return s->sh->cpu.r[4] ? first_file_read(s, h, step, s->sh->cpu.r[4]) : first_file_start(s, h, step);
}

/* SYS_LOAD: the first file where the system area wants it (or the program of the cartridge), then the drive at rest. */
int saturn_hle_cd_load_first(Saturn *s, SaturnHle *h)
{
    unsigned *step = saturn_hle_step(s, h);
    const uint32_t dest = saturn_bus_read(s, 0x060002b0u, 4) & ~3u, from_disc = saturn_bus_read(s, 0x06000290u, 4);
    if (!*step) saturn_bus_write(s, 0x06000a00u, 4, saturn_hle_vblank_handler(h->profile));
    if (!from_disc) {
        if (dest) {
            const uint32_t src = saturn_bus_read(s, 0x06000264u, 4), size = saturn_bus_read(s, 0x060002b4u, 4);
            for (uint32_t i = 0; i < size && i < SATURN_WRAM_SIZE; i += 4) saturn_bus_write(s, dest + i, 4, saturn_bus_read(s, src + i, 4));
        }
        return cd_end(s, h, 0);
    }
    if (dest) {
        const int how = first_file_read(s, h, step, dest);
        if (how == HLE_RETURN_WAIT) return how;
        if ((int32_t)s->sh->cpu.r[0] < 0) {
            saturn_bus_write(s, 0x0600022cu, 4, 0);
            return saturn_hle_sys_execdmp(s, h);
        }
    }
    h->wait_pc = 0;
    if (cd_no_disc(cd_drive(s))) return answer(s, CD_NO_DISC);
    cd_reset(s, 1);
    return answer(s, 0);
}

/* 0: put the drive at rest, 1 and 3: the same without a word on a missing disc, 2: wait for the tray (there is none here). */
int saturn_hle_cd_drive_reset(Saturn *s, SaturnHle *h)
{
    const uint32_t how = s->sh->cpu.r[4];
    (void)h;
    if (how != 1u && how != 3u && cd_no_disc(cd_drive(s))) return answer(s, CD_NO_DISC);
    if (how != 2u) cd_reset(s, 1);
    return answer(s, 0);
}

int saturn_hle_cd_chkmpeg(Saturn *s, SaturnHle *h) { return answer(s, h->mpeg_present ? 0 : CD_NO_MPEG_CARD); }

/* The ROM of the MPEG card: no card, no ROM.  The console gives up after a little more than five seconds. */
int saturn_hle_cd_mpeg_rom(Saturn *s, SaturnHle *h)
{
    unsigned *step = saturn_hle_step(s, h);
    if (!*step) { cd_reset(s, 0); *step = 1; h->wait_frame = (uint32_t)s->state.frame; }
    if ((uint32_t)s->state.frame - h->wait_frame < (h->profile->area == 'J' ? 290u : 316u)) return cd_wait(s);
    cd_reset(s, 0);
    return cd_end(s, h, CD_NO_MPEG_ROM);
}
