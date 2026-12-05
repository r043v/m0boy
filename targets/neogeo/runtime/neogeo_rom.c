#include "neogeo_rom.h"

#include <archive.h>
#include <archive_entry.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

enum { MB = 0x100000, SMALL_ROM = 0x20000 };

typedef struct {
    const char *name;
    NgRom *region;
    uint32_t offset, size, crc;
    unsigned stride, swap;
    int seen;
} Member;

void ng_roms_free(NgRoms *r)
{
    free((void *)r->p.bytes);
    free((void *)r->bios.bytes);
    free((void *)r->m.bytes);
    free((void *)r->sm1.bytes);
    free((void *)r->s.bytes);
    free((void *)r->sfix.bytes);
    free((void *)r->c.bytes);
    free((void *)r->v.bytes);
    free((void *)r->lo.bytes);
    memset(r, 0, sizeof *r);
}

static int read_archive(const char *path, Member *files, unsigned count, char *error, size_t cap)
{
    struct archive *zip = archive_read_new();
    uint8_t *buffer = malloc(MB);
    int ok = 0, status;
    if (!zip || !buffer) {
        snprintf(error, cap, "out of memory");
        goto done;
    }
    archive_read_support_format_zip(zip);
    if (archive_read_open_filename(zip, path, 16384) != ARCHIVE_OK) {
        snprintf(error, cap, "%s: %s", path, archive_error_string(zip));
        goto done;
    }
    struct archive_entry *entry;
    while ((status = archive_read_next_header(zip, &entry)) == ARCHIVE_OK) {
        const char *name = archive_entry_pathname(entry);
        for (unsigned i = 0; i < count; ++i) {
            Member *f = &files[i];
            if (strcmp(name, f->name)) continue;
            if (f->seen || archive_entry_filetype(entry) != AE_IFREG ||
                archive_entry_size(entry) != f->size) {
                snprintf(error, cap, "%s: invalid or duplicate member %s", path, name);
                goto done;
            }
            size_t n = 0;
            while (n < f->size) {
                la_ssize_t got = archive_read_data(zip, buffer + n, f->size - n);
                if (got <= 0) break;
                n += (size_t)got;
            }
            if (n != f->size || (f->crc && crc32(0, buffer, (uInt)n) != f->crc)) {
                snprintf(error, cap, "%s: wrong ROM dump for %s", path, name);
                goto done;
            }
            if (f->region->bytes) {
                uint8_t *dest = (uint8_t *)f->region->bytes + f->offset;
                if (f->stride == 1 && !f->swap) memcpy(dest, buffer, n);
                else for (size_t j = 0; j < n; ++j) dest[j * f->stride] = buffer[j ^ f->swap];
            }
            f->seen = 1;
            break;
        }
    }
    if (status != ARCHIVE_EOF) {
        snprintf(error, cap, "%s: %s", path, archive_error_string(zip));
        goto done;
    }
    for (unsigned i = 0; i < count; ++i) {
        if (files[i].seen) continue;
        snprintf(error, cap, "%s: missing member %s", path, files[i].name);
        goto done;
    }
    ok = 1;
done:
    if (zip) archive_read_free(zip);
    free(buffer);
    return ok;
}

static int tophuntr_cart(NgRoms *r, const char *path, char *error, size_t cap)
{
    Member cart_files[] = {
        {"046-p1.p1", &r->p, 0, MB, 0x69fa9e29, 1, 1},
        {"046-p2.sp2", &r->p, MB, MB, 0xf182cb3e, 1, 1},
        {"046-m1.m1", &r->m, 0, SMALL_ROM, 0x3f84bb9f, 1, 0},
        {"046-s1.s1", &r->s, 0, SMALL_ROM, 0x14b01d7b, 1, 0},
        {"046-c1.c1", &r->c, 0, MB, 0xfa720a4a, 2, 0},
        {"046-c2.c2", &r->c, 1, MB, 0xc900c205, 2, 0},
        {"046-c3.c3", &r->c, 2 * MB, MB, 0x880e3c25, 2, 0},
        {"046-c4.c4", &r->c, 2 * MB + 1, MB, 0x7a2248aa, 2, 0},
        {"046-c5.c5", &r->c, 4 * MB, MB, 0x4b735e45, 2, 0},
        {"046-c6.c6", &r->c, 4 * MB + 1, MB, 0x273171df, 2, 0},
        {"046-c7.c7", &r->c, 6 * MB, MB, 0x12829c4c, 2, 0},
        {"046-c8.c8", &r->c, 6 * MB + 1, MB, 0xc944e03d, 2, 0},
        {"046-v1.v1", &r->v, 0, MB, 0xc1f9c2db, 1, 0},
        {"046-v2.v2", &r->v, MB, MB, 0x56254a64, 1, 0},
        {"046-v3.v3", &r->v, 2 * MB, MB, 0x58113fb1, 1, 0},
        {"046-v4.v4", &r->v, 3 * MB, MB, 0x4f54c187, 1, 0},
    };
    return read_archive(path, cart_files, sizeof cart_files / sizeof *cart_files, error, cap);
}

int ng_tophuntr_verify(const char *cart)
{
    NgRoms r = {0};
    char error[128];
    return tophuntr_cart(&r, cart, error, sizeof error);
}

int ng_tophuntr_load(NgRoms *out, const char *cart, const char *bios,
                    const char *bios_entry, char *error, size_t cap)
{
    NgRoms r = {0};
    if (!bios_entry) bios_entry = "sp1-u2";
    uint32_t bios_crc = strcmp(bios_entry, "sp1-u2") ? 0 : 0x62f021f4;
    Member bios_files[] = {
        {bios_entry, &r.bios, 0, SMALL_ROM, bios_crc, 1, 1},
        {"sm1.sm1", &r.sm1, 0, SMALL_ROM, 0x94416d67, 1, 0},
        {"sfix.sfix", &r.sfix, 0, SMALL_ROM, 0xc2ea0cfd, 1, 0},
        {"000-lo.lo", &r.lo, 0, SMALL_ROM, 0x5a86cff2, 1, 0},
    };
    NgRom *regions[] = {&r.p, &r.m, &r.s, &r.c, &r.v, &r.bios, &r.sm1, &r.sfix, &r.lo};
    const uint32_t sizes[] = {2 * MB, SMALL_ROM, SMALL_ROM, 8 * MB, 4 * MB,
                              SMALL_ROM, SMALL_ROM, SMALL_ROM, SMALL_ROM};
    for (unsigned i = 0; i < sizeof sizes / sizeof *sizes; ++i) {
        *regions[i] = (NgRom){malloc(sizes[i]), sizes[i]};
        if (!regions[i]->bytes) {
            snprintf(error, cap, "out of memory");
            ng_roms_free(&r);
            return 0;
        }
    }
    if (!tophuntr_cart(&r, cart, error, cap) ||
        !read_archive(bios, bios_files, sizeof bios_files / sizeof *bios_files, error, cap)) {
        ng_roms_free(&r);
        return 0;
    }
    *out = r;
    return 1;
}
