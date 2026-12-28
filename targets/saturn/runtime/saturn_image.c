#include "saturn_image.h"
#include "saturn_chd.h"
#include "saturn_pack.h"
#include "saturn_devices.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <sys/mman.h>
#include <unistd.h>
#else
#include <io.h>
#include <windows.h>
#endif

static void *map_track(FILE *file, size_t length)
{
    if (!length) return NULL;
#ifdef _WIN32
    HANDLE fd = (HANDLE)_get_osfhandle(_fileno(file));
    HANDLE mapping = CreateFileMappingW(fd, NULL, PAGE_READONLY, 0, 0, NULL);
    if (!mapping) return NULL;
    void *view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, length);
    CloseHandle(mapping);
    return view;
#else
    void *view = mmap(NULL, length, PROT_READ, MAP_PRIVATE, fileno(file), 0);
    return view == MAP_FAILED ? NULL : view;
#endif
}

static void unmap_track(const void *at, size_t length)
{
    if (!at) return;
#ifndef _WIN32
    munmap((void *)at, length);
#else
    (void)length;
    UnmapViewOfFile(at);
#endif
}

static void unmap_audio(SaturnToc *toc)
{
    for (unsigned i = 0; i < 99; i++) if (toc->audio[i].mapped) unmap_track(toc->audio[i].map, toc->audio[i].mapped);
}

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
    if (offset > file_size || size > file_size - offset) return 0;
#ifndef _WIN32
    return pread(fileno(f), out, size, (off_t)offset) == (ssize_t)size;   /* no shared position: a scout's forks read too */
#else
    return fseek(f, (long)offset, SEEK_SET) == 0 && fread(out, 1, size, f) == size;
#endif
}

static int read_sectors(const SaturnImage *image, uint32_t lba, uint8_t *out, size_t bytes)
{
    for (size_t done = 0; done < bytes; done += SECTOR) {
        const uint64_t offset = ((uint64_t)lba + done / SECTOR) * image->sector_size + image->sector_header;
        const size_t count = bytes - done < SECTOR ? bytes - done : SECTOR;
        if (offset > image->disc_size || count > image->disc_size - offset) return 0;
        saturn_disc_need(&image->toc, image->disc + offset, count);
        memcpy(out + done, image->disc + offset, count);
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
static int load_disc(SaturnImage *image, const uint8_t *header)
{
    uint8_t sector[SECTOR];
    const uint32_t ip_size = be32(header + 0xe0);
    const uint32_t first_addr = saturn_physical(be32(header + 0xf0));
    uint32_t first_lba = 0, first_size = 0;
    if (ip_size <= SATURN_IP_ENTRY - SATURN_IP || ip_size > 16 * SECTOR) return 0;
    if (first_addr) {
        if (!read_sectors(image, 16, sector, sizeof sector) ||
            memcmp(sector, "\x01" "CD001" "\x01", 7) || sector[156] < 34) return 0;
        const uint32_t root = le32(sector + 158);
        const uint32_t root_size = le32(sector + 166);
        if (!root_size || root_size > 256 * SECTOR) return 0;
        for (uint32_t pos = 0; pos < root_size && !first_size; pos += SECTOR) {
            if (root > UINT32_MAX - pos / SECTOR ||
                !read_sectors(image, root + pos / SECTOR, sector, sizeof sector)) return 0;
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
    if (!image->stack) image->stack = SATURN_IP;   // initial IP stack grows below the loaded system area
    image->segments[0] = (SaturnSegment){ SATURN_IP, ip_size, image->sector_header };
    image->count = first_size ? 2 : 1;
    if (first_size) {
        image->segments[1] = (SaturnSegment){ first_addr, first_size,
            (uint64_t)first_lba * image->sector_size + image->sector_header };
    }
    if (!prepare(image) || !read_sectors(image, 0,
            image->bytes + SATURN_IP - image->base, ip_size)) return 0;
    return !first_size || read_sectors(image, first_lba,
            image->bytes + first_addr - image->base, first_size);
}

static const char bad_header[] = "invalid Saturn boot header or unsupported first-read ISO 9660 extent";

static int image_open_data(SaturnImage *image, const char *path, uint32_t load,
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
                image->sector_size = !i ? SECTOR : (size % 2448 == 0 && size % 2352 != 0) ? 2448 : 2352;   // .mdf images carry 96 subchannel bytes per sector
                image->sector_header = headers[i];
                reason = "cannot map image";
                image->disc = size && size <= SIZE_MAX ? map_track(f, (size_t)size) : NULL;
                if (!image->disc) break;
                image->disc_size = (size_t)size;
                reason = bad_header;
                ok = load_disc(image, header);
                break;
            }
        }
    }
    if (f) fclose(f);
    if (!ok) {
        if (error_size) snprintf(error, error_size, "%s: %s", path, reason);
        saturn_image_close(image);
    }
    return ok;
}

// The samples of a WAVE file (44.1 kHz, 16-bit, stereo PCM: the sectors of a CD-DA track): their offset, and their bytes, or 0.
static size_t wave_samples(const uint8_t *wav, size_t size, size_t *at)
{
    int cdda = 0;
    if (!wav || size < 12 || memcmp(wav, "RIFF", 4) || memcmp(wav + 8, "WAVE", 4)) return 0;
    for (size_t chunk = 12; size - chunk >= 8;) {
        const uint32_t length = le32(wav + chunk + 4);
        const size_t body = chunk + 8, left = size - body;
        if (!memcmp(wav + chunk, "fmt ", 4) && length >= 16 && left >= 16) {
            const unsigned tag = wav[body] | wav[body + 1] << 8;
            cdda = (tag == 1 || tag == 0xfffe) && wav[body + 2] == 2 && !wav[body + 3] && le32(wav + body + 4) == 44100 &&
                   wav[body + 14] == 16 && !wav[body + 15];
        } else if (!memcmp(wav + chunk, "data", 4)) {
            *at = body;
            return cdda ? length < left ? length : left : 0;   // a cut file, or one whose writer left the length at -1
        }
        if (length > left || (length & 1) > left - length) return 0;
        chunk = body + length + (length & 1);
    }
    return 0;
}

// A separate 2352-byte BIN per track, or one BIN for the whole disc (tracks placed by their INDEX 01 offsets; PREGAP sectors are
// absent from the file and shift the following tracks, POSTGAP is ignored). MODE2 track 2 may share the first BIN or use its own mapping.
// The plain form of home-made discs is read too: track 1 is an ISO (MODE1/2048), the audio tracks are WAVE files.
static int cue_open(SaturnImage *image, const char *path, uint32_t entry, char *error, size_t error_size)
{
    FILE *cue = fopen(path, "r");
    char line[4096], bin_path[4096], data_path[4096] = "", mode2_path[4096] = "";
    const char *slash = strrchr(path, '/');
    const size_t dir = slash ? (size_t)(slash + 1 - path) : 0;
    uint32_t fad = 150;
    SaturnToc toc = {0};
    unsigned pending = 0, index0 = 0, files = 0, unit = 2352, wave = 0;
    unsigned long single_sectors = 0;
    if (!cue) goto fail;
    while (fgets(line, sizeof line, cue)) {
        char *word = line + strspn(line, " \t");
        word[strcspn(word, "\r\n")] = 0;
        if (!*word || !strncmp(word, "REM ", 4) || !strncmp(word, "CATALOG ", 8)) continue;
        if (!strncmp(word, "FILE \"", 6)) {
            const char *end = strrchr(word + 6, '"');
            if (pending || !end || end == word + 6 || (strcmp(end + 1, " BINARY") && strcmp(end + 1, " WAVE")) || (files == 1 && toc.count > 1)) goto fail;
            const size_t length = (size_t)(end - word - 6);
            const size_t prefix = word[6] == '/' ? 0 : dir;
            if (prefix + length >= sizeof bin_path) goto fail;
            memcpy(bin_path, path, prefix);
            memcpy(bin_path + prefix, word + 6, length);
            bin_path[prefix + length] = 0;
            wave = !strcmp(end + 1, " WAVE");
            pending = 1;
            index0 = 0;
            // The second FILE resolves the ambiguity between a shared BIN and one BIN per track.
            if (files == 1) {
                fad += (uint32_t)single_sectors;
                single_sectors = 0;
            }
            files++;
        } else if (!strncmp(word, "TRACK ", 6)) {
            unsigned track;
            char mode[32], extra;
            if (!(pending == 1 || (pending == 0 && files == 1 && toc.count && unit == 2352)) || sscanf(word + 6, "%u %31s %c", &track, mode, &extra) != 2 ||
                track != toc.count + 1 || track > 99 ||
                (strcmp(mode, track == 1 ? "MODE1/2352" : "AUDIO") &&
                 !(track == 1 && !strcmp(mode, "MODE1/2048")) &&
                 !(track == 2 && !strcmp(mode, "MODE2/2352"))) || (wave && strcmp(mode, "AUDIO"))) goto fail;
            if (track == 1 && !strcmp(mode, "MODE1/2048")) unit = SECTOR;
            toc.track[toc.count] = !strcmp(mode, "AUDIO") ? 0x01000000u : 0x41000000u;
            pending = 2;
        } else if (!strncmp(word, "INDEX ", 6)) {
            unsigned num, minute, second, sector;
            char extra;
            if (pending != 2 || sscanf(word + 6, "%u %u:%u:%u %c", &num, &minute, &second, &sector, &extra) != 4 ||
                minute > 999 || second >= 60 || sector >= 75) goto fail;
            const unsigned offset = (minute * 60 + second) * 75 + sector;
            const int single = files == 1;
            if (single && num == 0) continue;
            if (!single && num == 0 && !offset && toc.count && !index0) {
                index0 = 1;
                continue;
            }
            if (num != 1 || (!single && offset && !index0)) goto fail;
            FILE *bin = fopen(bin_path, "rb");
            if (!bin) goto fail;
            const long length = fseek(bin, 0, SEEK_END) == 0 ? ftell(bin) : -1;
            const int audio = !(toc.track[toc.count] >> 24 & 0x40u);
            const unsigned bytes = toc.count ? 2352 : unit;
            size_t size = length > 0 ? (size_t)length : 0, samples = 0;
            if (audio && !single && size) {
                const uint8_t *map = map_track(bin, size);
                if (map) { toc.audio[toc.count].map = map; toc.audio[toc.count].mapped = size; }
                if (wave) { size = wave_samples(map, size, &samples); size -= size % 2352; }   // the end of the last sector is dropped
                toc.audio[toc.count].raw = map ? map + samples : NULL;
                toc.audio[toc.count].fad = fad;
                toc.audio[toc.count].sectors = (uint32_t)(size / 2352);
            }
            fclose(bin);
            if (!size || size % bytes || size / bytes <= offset || size / bytes > 0xffffffu - fad) goto fail;
            if (!toc.count) memcpy(data_path, bin_path, strlen(bin_path) + 1);
            if (toc.count == 1 && toc.track[1] == 0x41000000u) {
                toc.mode2_index = offset;
                if (!single) {
                    memcpy(mode2_path, bin_path, strlen(bin_path) + 1);
                    toc.mode2_size = size;
                }
            }
            toc.track[toc.count] |= fad + offset;
            if (single) {   // its place in the shared BIN, up to the next track (resolved below)
                toc.audio[toc.count].fad = fad + offset;
                toc.audio[toc.count].sectors = offset;
            }
            toc.count++;
            if (single) single_sectors = (unsigned long)(size / bytes);
            else fad += (uint32_t)(size / bytes);
            pending = 0;
        } else if (!strncmp(word, "PREGAP ", 7) || !strncmp(word, "POSTGAP ", 8)) {
            unsigned minute, second, sector;
            char extra;
            const int pre = word[0] == 'P' && word[1] == 'R';
            if (sscanf(word + (pre ? 7 : 8), "%u:%u:%u %c", &minute, &second, &sector, &extra) != 3 ||
                minute > 99 || second >= 60 || sector >= 75 || (pre ? pending != 2 : pending != 0 || !toc.count)) goto fail;
            if (pre) fad += (minute * 60 + second) * 75 + sector;
        } else {
            goto fail;
        }
    }
    if (!toc.count || pending || ferror(cue)) goto fail;
    fclose(cue);
    if (!image_open_data(image, data_path, 0, entry, error, error_size)) { unmap_audio(&toc); return 0; }
    image->data_path = malloc(strlen(data_path) + 1);
    if (!image->data_path || image->sector_size != unit) {
        saturn_image_close(image);
        cue = NULL;
        goto fail;
    }
    if (*mode2_path) {
        FILE *bin = fopen(mode2_path, "rb");
        if (bin) {
            toc.mode2_bin = map_track(bin, toc.mode2_size);
            fclose(bin);
        }
        if (!toc.mode2_bin) {
            unmap_audio(&toc);
            saturn_image_close(image);
            if (error_size) snprintf(error, error_size, "%s: cannot map MODE2 track", mode2_path);
            return 0;
        }
    }
    strcpy(image->data_path, data_path);
    toc.lead_out = single_sectors ? fad + (uint32_t)single_sectors : fad;
    if (single_sectors && toc.count > 1)
        for (unsigned i = 0; i < toc.count; i++) {
            const uint32_t first = toc.audio[i].sectors, end = i + 1 < toc.count ? toc.audio[i + 1].sectors : (uint32_t)single_sectors;
            toc.audio[i].sectors = end > first ? end - first : 0;
            if (!(toc.track[i] >> 24 & 0x40u)) toc.audio[i].raw = image->disc + (size_t)first * 2352u;
        }
    else if (single_sectors) toc.audio[0].fad = toc.audio[0].sectors = 0;
    image->toc = toc;
    return 1;

fail:
    if (cue) fclose(cue);
    unmap_audio(&toc);
    if (error_size) snprintf(error, error_size, "%s: expected a MODE1/2352 or MODE1/2048 track 1, an optional MODE2/2352 track 2 and AUDIO tracks (BINARY, or WAVE at 44.1 kHz, 16-bit stereo)", path);
    return 0;
}

// A compressed disc, alone or at the end of an executable.  0: there is none; -1: there is one, which does not open.
static int pack_open(SaturnImage *image, const char *path, uint32_t entry, char *error, size_t error_size)
{
    memset(image, 0, sizeof *image);
    if (!saturn_pack_open(path, &image->toc, &image->disc, &image->disc_size, error, error_size))
        return error_size && *error ? -1 : 0;
    image->sector_size = 2352;
    image->sector_header = 16;
    image->entry = saturn_physical(entry);
    image->data_path = malloc(strlen(path) + 1);
    uint8_t header[0xf8];
    if (image->data_path && read_sectors(image, 0, header, sizeof header) && !memcmp(header, "SEGA SEGASATURN ", 16) &&
        load_disc(image, header)) {
        strcpy(image->data_path, path);
        return 1;
    }
    saturn_image_close(image);
    if (error_size) snprintf(error, error_size, "%s: %s", path, bad_header);
    return -1;
}

int saturn_image_open(SaturnImage *image, const char *path, uint32_t load,
                      uint32_t entry, char *error, size_t error_size)
{
    const size_t n = strlen(path);
    if (!load) {
        const int packed = pack_open(image, path, entry, error, error_size);
        if (packed) return packed > 0;
    }
    if (!load && n >= 4 && (!strcmp(path + n - 4, ".chd") || !strcmp(path + n - 4, ".CHD"))) {
        char cue[4096];
        memset(image, 0, sizeof *image);
        if (!saturn_chd_to_cue(path, cue, sizeof cue, error, error_size)) return 0;
        return cue_open(image, cue, entry, error, error_size);
    }
    if (!load && n >= 4 && (!strcmp(path + n - 4, ".cue") || !strcmp(path + n - 4, ".CUE"))) {
        memset(image, 0, sizeof *image);
        return cue_open(image, path, entry, error, error_size);
    }
    return image_open_data(image, path, load, entry, error, error_size);
}

void saturn_image_close(SaturnImage *image)
{
    if (image->toc.pack) saturn_pack_close(image->toc.pack);   // the tracks are its buffers
    else {
        unmap_track(image->toc.mode2_bin, image->toc.mode2_size);
        unmap_track(image->disc, image->disc_size);
        unmap_audio(&image->toc);
    }
    free(image->bytes);
    free(image->data_path);
    free(image->cart_rom);
    memset(image, 0, sizeof *image);
}

int saturn_image_set_cart_rom(SaturnImage *image, const char *path, char *error, size_t error_size)
{
    if (!image || !path) return 0;
    FILE *f = fopen(path, "rb");
    if (!f) {
        if (error_size) snprintf(error, error_size, "%s: cannot read data cartridge ROM", path);
        return 0;
    }
    const long length = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;
    if (length <= 0 || (unsigned long)length > SATURN_CART_ROM_SIZE || fseek(f, 0, SEEK_SET) != 0) {
        if (error_size) snprintf(error, error_size, "%s: data cartridge ROM must be 1 to %u bytes", path, SATURN_CART_ROM_SIZE);
        fclose(f);
        return 0;
    }
    uint8_t *bytes = malloc((size_t)length);
    const int ok = bytes && fread(bytes, 1, (size_t)length, f) == (size_t)length;
    fclose(f);
    if (!ok) {
        free(bytes);
        if (error_size) snprintf(error, error_size, "%s: cannot read data cartridge ROM", path);
        return 0;
    }
    free(image->cart_rom);
    image->cart_rom = bytes;
    image->cart_rom_size = (size_t)length;
    return 1;
}

static void insert_disc(Saturn *s, const SaturnImage *image)
{
    s->disc_toc = image->toc.count ? &image->toc : NULL;
    s->disc = image->disc; s->disc_size = image->disc_size;
    s->disc_sector = image->sector_size; s->disc_header = image->sector_header;
}

int saturn_change_disc(Saturn *s, SaturnImage *image, const char *path, char *error, size_t error_size)
{
    SaturnImage next;
    if (!saturn_image_open(&next, path, 0, 0, error, error_size)) return 0;
    if (!next.sector_size) {
        if (error_size) snprintf(error, error_size, "%s: not a disc image", path);
        saturn_image_close(&next);
        return 0;
    }
    /* the machine's cartridges do not leave with the disc */
    next.cart_ram_enabled = image->cart_ram_enabled;
    next.cart_rom = image->cart_rom; next.cart_rom_size = image->cart_rom_size;
    image->cart_rom = NULL; image->cart_rom_size = 0;
    saturn_image_close(image);
    *image = next;
    insert_disc(s, image);
    return 1;
}

int saturn_boot(Saturn *s, const SaturnImage *image)
{
    insert_disc(s, image);
    s->cart_rom = image->cart_rom; s->cart_rom_size = image->cart_rom_size;
    s->cart_ram_enabled = image->cart_ram_enabled;
    saturn_reset(s, image->entry, image->stack);
    if (s->bios && s->bios_size >= 8) return 1;   // a real BIOS boots from its own reset vector and loads the disc itself
    if (image->sector_size) {
        // The IP enters with interrupts unmasked and the BIOS's master FRT/DMAC vectors configured.
        s->state.sh2[0].cpu.sr = 0;
        s->state.sh2[0].onchip[0x10] = 0x81;    // TIER: enable input capture interrupts
        s->state.sh2[0].onchip[0x1a3] = 0x6d;   // VCRDMA0
        s->state.sh2[0].onchip[0x1ab] = 0x6c;   // VCRDMA1
    }
    saturn_cd_boot_hle(s);
    // The BIOS copies the first 256 bytes of the disc's system area (sector 0 user data: "SEGA SEGASATURN ", maker, product, area codes,
    // IP size and entry) to $06000C00 before running the IP; Yabause's BIOS leaves the same bytes there.
    if (image->disc && image->sector_size && image->disc_size >= (size_t)image->sector_header + 256)
        saturn_load(s, 0x06000c00u, image->disc + image->sector_header, 256);
    /* A real Saturn disc is loaded by the HLE BIOS services from the raw disc
       (IP at $06002000, first root file, System ID).  The preloaded bytes stay
       only for flat binaries and synthetic header-less test fixtures. */
    if (image->disc && image->sector_size && image->disc_size > (size_t)image->sector_header + 0x100 &&
        !memcmp(image->disc + image->sector_header, "SEGA SEGASATURN ", 16))
        return 1;
    return saturn_load(s, image->base, image->bytes, image->size);
}
