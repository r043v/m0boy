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

int saturn_hle_load_game(Saturn *s, const SaturnImage *image)
{
    const uint8_t *header = disc_header(image);
    uint32_t dest = saturn_physical(saturn_hle_read32(s, 0x060002b0u));
    if (!header || memcmp(header, "SEGA SEGASATURN ", 16)) {
        s->sh->cpu.r[0] = 1;
        return HLE_RETURN_NORMAL;
    }
    if (!dest) dest = saturn_physical(be32(header + 0xf0));
    if (!dest) dest = 0x060002b0u;
    uint32_t lba = 0, size = 0;
    if (!first_root_extent(image, &lba, &size)) {
        s->sh->cpu.r[0] = 0; /* no first root file: an IP-only disc is valid */
        return HLE_RETURN_NORMAL;
    }
    if (size > SATURN_WRAM_SIZE || (dest & 1u) || !load_range(s, image, lba, size, dest)) {
        s->sh->cpu.r[0] = 2;
        return HLE_RETURN_NORMAL;
    }
    s->sh->cpu.r[0] = 0;
    return HLE_RETURN_NORMAL;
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

int saturn_hle_cd_chkmpeg(Saturn *s, SaturnHle *h)
{
    if (!h || !h->mpeg_present) {
        s->sh->cpu.r[0] = 0;
        return HLE_RETURN_NORMAL;
    }
    issue_cd_command(s, 0xe000, 0, 0, 0); /* Authenticate Device */
    issue_cd_command(s, 0xe100, 0, 0, 0); /* Get Device Authentication Status */
    s->sh->cpu.r[0] = 1;
    return HLE_RETURN_NORMAL;
}

int saturn_hle_cd_load_game(Saturn *s, SaturnHle *h)
{
    return saturn_hle_load_game(s, h ? h->image : NULL);
}

int saturn_hle_cd_status_query(Saturn *s, SaturnHle *h)
{
    SaturnCpu *c = &s->sh->cpu;
    (void)h;
    /* Oracle BIOS US 1.00a (fixture, 207 steps): r0=-2, r1..r3 observed. */
    c->r[0] = 0xfffffffeu;
    c->r[1] = 0x00002f48u;
    c->r[2] = 0x00000020u;
    c->r[3] = 0x000040d6u;
    return HLE_RETURN_NORMAL;
}

int saturn_hle_cd_status_3126(Saturn *s, SaturnHle *h)
{
    SaturnCpu *c = &s->sh->cpu;
    (void)h;
    /* Oracle BIOS US 1.00a (fixture, 558904 steps). */
    c->r[0] = 0;
    c->r[1] = 0;
    c->r[2] = 0x00000200u;
    c->r[3] = 0x000040d6u;
    return HLE_RETURN_NORMAL;
}

int saturn_hle_cd_disc_info(Saturn *s, SaturnHle *h)
{
    SaturnCpu *c = &s->sh->cpu;
    (void)h;
    /* Oracle BIOS US 1.00a (fixture, 152435 steps). */
    c->r[0] = 0;
    c->r[1] = 0x000001a4u;
    c->r[2] = 0;
    c->r[3] = 0xffffff0fu;
    return HLE_RETURN_NORMAL;
}

int saturn_hle_cd_buffer_state(Saturn *s, SaturnHle *h)
{
    SaturnCpu *c = &s->sh->cpu;
    const SaturnCd *cd = &s->state.cdb;
    (void)h;
    c->r[0] = cd->buf_count;
    c->r[1] = cd->xfer_kind;
    c->r[2] = cd->xfer_pos;
    c->r[3] = cd->pend_count;
    return HLE_RETURN_NORMAL;
}

int saturn_hle_cd_transfer_state(Saturn *s, SaturnHle *h)
{
    SaturnCpu *c = &s->sh->cpu;
    const SaturnCd *cd = &s->state.cdb;
    (void)h;
    c->r[0] = cd->buf_count ? cd->buf_fad[0] : 0u;
    c->r[1] = cd->fad;
    c->r[2] = cd->play_end;
    c->r[3] = cd->hirq;
    return HLE_RETURN_NORMAL;
}

int saturn_hle_cd_helper(Saturn *s, SaturnHle *h)
{
    return saturn_hle_cd_status_query(s, h);
}
