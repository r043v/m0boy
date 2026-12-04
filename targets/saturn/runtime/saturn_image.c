#include "saturn_image.h"
#include "saturn_devices.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <sys/mman.h>
#endif

#define SECTOR 2048u

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
}

static int read_at(FILE *f, uint64_t file_size, uint64_t offset, void *out, size_t size)
{
    return offset <= file_size && size <= file_size - offset &&
           fseek(f, (long)offset, SEEK_SET) == 0 && fread(out, 1, size, f) == size;
}

static int read_sectors(FILE *f, uint64_t size, const SaturnImage *image,
                        uint32_t lba, uint8_t *out, size_t bytes)
{
    for (size_t done = 0; done < bytes; done += SECTOR) {
        const uint64_t offset = ((uint64_t)lba + done / SECTOR) * image->sector_size + image->sector_header;
        const size_t count = bytes - done < SECTOR ? bytes - done : SECTOR;
        if (!read_at(f, size, offset, out + done, count)) return 0;
    }
    return 1;
}

static int in_wram(uint32_t addr, uint32_t size)
{
    uint32_t off = addr - SATURN_WRAM_H;
    if (off >= SATURN_WRAM_SIZE) off = addr - SATURN_WRAM_L;
    return off < SATURN_WRAM_SIZE && size <= SATURN_WRAM_SIZE - off;
}

static int prepare(SaturnImage *image)
{
    uint32_t end = 0;
    image->base = image->segments[0].addr;
    for (unsigned i = 0; i < image->count; i++) {
        const SaturnSegment *s = &image->segments[i];
        if (!s->size || !in_wram(s->addr, s->size)) return 0;
        if (s->addr < image->base) image->base = s->addr;
        if (s->addr + s->size > end) end = s->addr + s->size;
    }
    if (!in_wram(image->base, end - image->base) || (image->entry & 1)) return 0;
    int has_entry = 0;
    for (unsigned i = 0; i < image->count; i++) {
        const SaturnSegment *s = &image->segments[i];
        if (s->size >= 2 && image->entry - s->addr <= s->size - 2) has_entry = 1;
    }
    if (!has_entry) return 0;
    image->size = end - image->base;
    image->bytes = calloc(image->size, 1);
    return image->bytes != NULL;
}

// The same quick-boot layout as Yabause: IP at 06002000 and the first root
// file at the IP's first-read address. The BIOS and its services are absent.
static int load_disc(FILE *f, uint64_t size, SaturnImage *image, const uint8_t *header)
{
    uint8_t sector[SECTOR];
    const uint32_t ip_size = be32(header + 0xe0);
    const uint32_t first_addr = saturn_physical(be32(header + 0xf0));
    uint32_t first_lba = 0, first_size = 0;
    if (ip_size <= SATURN_IP_ENTRY - SATURN_IP || ip_size > 16 * SECTOR) return 0;
    if (first_addr) {
        if (!read_sectors(f, size, image, 16, sector, sizeof sector) ||
            memcmp(sector, "\x01" "CD001" "\x01", 7) || sector[156] < 34) return 0;
        const uint32_t root = le32(sector + 158);
        const uint32_t root_size = le32(sector + 166);
        if (!root_size || root_size > 256 * SECTOR) return 0;
        for (uint32_t pos = 0; pos < root_size && !first_size; pos += SECTOR) {
            if (root > UINT32_MAX - pos / SECTOR ||
                !read_sectors(f, size, image, root + pos / SECTOR, sector, sizeof sector)) return 0;
            const uint32_t left = root_size - pos;
            const unsigned limit = left < SECTOR ? left : SECTOR;
            for (unsigned at = 0; at < limit && sector[at]; at += sector[at]) {
                const uint8_t *record = sector + at;
                if (record[0] < 34 || record[0] > limit - at || record[32] > record[0] - 33) return 0;
                if (record[25] & 2) continue;
                if ((record[25] & 0x80) || record[26] || record[27]) return 0;
                first_lba = le32(record + 2);
                first_size = le32(record + 10);
                break;
            }
        }
        if (!first_size) return 0;
    }
    if (!image->entry) image->entry = SATURN_IP_ENTRY;
    image->stack = be32(header + 0xe8);
    if (!image->stack) image->stack = SATURN_WRAM_H + SATURN_WRAM_SIZE;
    image->segments[0] = (SaturnSegment){ SATURN_IP, ip_size, image->sector_header };
    image->count = first_size ? 2 : 1;
    if (first_size) {
        image->segments[1] = (SaturnSegment){ first_addr, first_size,
            (uint64_t)first_lba * image->sector_size + image->sector_header };
    }
    if (!prepare(image) || !read_sectors(f, size, image, 0,
            image->bytes + SATURN_IP - image->base, ip_size)) return 0;
    return !first_size || read_sectors(f, size, image, first_lba,
            image->bytes + first_addr - image->base, first_size);
}

int saturn_image_open(SaturnImage *image, const char *path, uint32_t load,
                      uint32_t entry, char *error, size_t error_size)
{
    memset(image, 0, sizeof *image);
    FILE *f = fopen(path, "rb");
    const char *reason = "cannot read image";
    int ok = 0;
    if (f && !fseek(f, 0, SEEK_END)) {
        const long length = ftell(f);
        const uint64_t size = length < 0 ? 0 : (uint64_t)length;
        uint8_t header[0xf8];
        if (load) {
            reason = "invalid flat binary, load address or entry";
            load = saturn_physical(load);
            image->entry = entry ? saturn_physical(entry) : load;
            image->stack = SATURN_WRAM_H + SATURN_WRAM_SIZE;
            image->count = 1;
            image->segments[0] = (SaturnSegment){ load, (uint32_t)size, 0 };
            ok = size <= SATURN_WRAM_SIZE && prepare(image) &&
                 read_at(f, size, 0, image->bytes, image->size);
        } else {
            image->entry = saturn_physical(entry);
            static const unsigned headers[] = { 0, 16, 24 };
            reason = "expected a Saturn data-track image or a flat binary with --load";
            for (unsigned i = 0; i < sizeof headers / sizeof headers[0]; i++) {
                if (!read_at(f, size, headers[i], header, sizeof header) ||
                    memcmp(header, "SEGA SEGASATURN ", 16)) continue;
                reason = "invalid Saturn boot header or unsupported first-read ISO 9660 extent";
                image->sector_size = !i ? SECTOR : (size % 2448 == 0 && size % 2352 != 0) ? 2448 : 2352;   // .mdf images carry 96 subchannel bytes per sector
                image->sector_header = headers[i];
                ok = load_disc(f, size, image, header);
                break;
            }
        }
    }
#ifndef _WIN32
    if (ok && f && image->sector_size) {   // a disc: map it for the CD block (failure leaves the drive empty)
        fseek(f, 0, SEEK_END);
        const size_t length = (size_t)ftell(f);   // the reads above moved the position
        void *map = length ? mmap(NULL, length, PROT_READ, MAP_PRIVATE, fileno(f), 0) : MAP_FAILED;
        if (map != MAP_FAILED) { image->disc = map; image->disc_size = length; }
    }
#endif
    if (f) fclose(f);
    if (!ok) {
        if (error_size) snprintf(error, error_size, "%s: %s", path, reason);
        saturn_image_close(image);
    }
    return ok;
}

void saturn_image_close(SaturnImage *image)
{
#ifndef _WIN32
    if (image->disc) munmap((void *)image->disc, image->disc_size);
#endif
    free(image->bytes);
    memset(image, 0, sizeof *image);
}

int saturn_boot(Saturn *s, const SaturnImage *image)
{
    s->disc = image->disc; s->disc_size = image->disc_size;
    s->disc_sector = image->sector_size; s->disc_header = image->sector_header;
    saturn_reset(s, image->entry, image->stack);
    if (s->bios && s->bios_size >= 8) return 1;   // a real BIOS boots from its own reset vector and loads the disc itself
    saturn_cd_boot_hle(s);
    // The BIOS copies the first 256 bytes of the disc's system area (sector 0 user data: "SEGA SEGASATURN ", maker, product, area codes,
    // IP size and entry) to $06000C00 before running the IP; Yabause's BIOS leaves the same bytes there.
    if (image->disc && image->sector_size && image->disc_size >= (size_t)image->sector_header + 256)
        saturn_load(s, 0x06000c00u, image->disc + image->sector_header, 256);
    return saturn_load(s, image->base, image->bytes, image->size);
}
