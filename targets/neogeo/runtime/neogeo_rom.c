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

/* Little-endian, versioned post-BIOS state. Keep host and core structs out of
 * the file format so a reference build can generate profiles for any host. */
static uint32_t boot_read(const uint8_t **cursor, unsigned size)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < size; ++i) value |= (uint32_t)*(*cursor)++ << (8 * i);
    return value;
}

int ng_boot_profile(NgMachine *machine, const char *path, uint32_t *frame)
{
    enum { HEADER = 154, PROFILE = HEADER + 2 * 65536 + 2048 + 16384 + 69632 + 4 };
    uint8_t *raw = malloc(PROFILE);
    NgSnapshot *snapshot = malloc(sizeof *snapshot);
    FILE *file = fopen(path, "rb");
    int ok = 0;
    if (!raw || !snapshot || !file || fread(raw, 1, PROFILE, file) != PROFILE ||
        fgetc(file) != EOF || ferror(file) || memcmp(raw, "NGB2", 4)) goto done;
    const uint8_t *p = raw + PROFILE - 4;
    if (boot_read(&p, 4) != crc32(0, raw, PROFILE - 4)) goto done;

    ng_save(machine, snapshot);
    NgState *s = &snapshot->board;
    NgMainState *main = &snapshot->main;
    p = raw + 4;
    uint32_t boot_frame = boot_read(&p, 4);
    s->p_bank = boot_read(&p, 4);
    s->frame_phase = boot_read(&p, 4);
    if (!boot_frame || s->p_bank != 0x100000 || s->frame_phase >= NG_FRAME_CYCLES) goto done;
    for (unsigned i = 0; i < 8; ++i) main->d[i] = boot_read(&p, 4);
    for (unsigned i = 0; i < 8; ++i) main->a[i] = boot_read(&p, 4);
    main->pc = boot_read(&p, 4);
    main->usp = boot_read(&p, 4);
    main->sr = (uint16_t)boot_read(&p, 2);
    main->stopped = 0;
    main->fault = 0;
    if ((main->pc & 1) || !((main->pc >= 0x80 && main->pc < 0x100000) ||
        (main->pc >= 0xc00000 && main->pc < 0xc20000))) goto done;

    z80_t sound = *ng_sound_state(machine);
    sound.f = *p++;
    sound.a = *p++;
    sound.bc = (uint16_t)boot_read(&p, 2);
    sound.de = (uint16_t)boot_read(&p, 2);
    sound.hl = (uint16_t)boot_read(&p, 2);
    sound.af2 = (uint16_t)boot_read(&p, 2);
    sound.bc2 = (uint16_t)boot_read(&p, 2);
    sound.de2 = (uint16_t)boot_read(&p, 2);
    sound.hl2 = (uint16_t)boot_read(&p, 2);
    sound.ix = (uint16_t)boot_read(&p, 2);
    sound.iy = (uint16_t)boot_read(&p, 2);
    sound.sp = (uint16_t)boot_read(&p, 2);
    sound.pc = (uint16_t)boot_read(&p, 2);
    sound.i = *p++;
    sound.r = *p++ & 127;
    sound.r7 = *p++ & 128;
    sound.im = *p++;
    sound.iff1 = *p++;
    sound.iff2 = *p++;
    sound.halted = *p++;
    sound.ei_delay = *p++;
    sound.nmi = *p++;
    memcpy(snapshot->sound, &sound, sizeof snapshot->sound);

    s->timer_reload = boot_read(&p, 4);
    s->vaddr = (uint16_t)boot_read(&p, 2);
    s->vmod = (uint16_t)boot_read(&p, 2);
    s->vread = (uint16_t)boot_read(&p, 2);
    s->vmode = (uint16_t)boot_read(&p, 2);
    s->sys = *p++;
    s->irq = *p++;
    s->anim = *p++;
    s->anim_timer = *p++;
    s->sound_command = *p++;
    s->sound_reply = *p++;
    s->sound_pending = *p++;
    s->nmi_enable = *p++;
    s->rtc_pins = *p++;
    s->rtc_command = *p++;
    s->rtc_serial = *p++;
    s->rtc_tp = *p++;
    s->rtc_data = *p++;
    s->rtc_shift = boot_read(&p, 4);
    s->rtc_shift |= (uint64_t)boot_read(&p, 2) << 32;
    if (p != raw + HEADER || s->vaddr >= 0x8800 || s->irq > 7 || s->rtc_command != 1 ||
        !(s->sys & 2) || (s->vmode & 0x90) || sound.im > 2) goto done;

    memcpy(s->wram, p, sizeof s->wram); p += sizeof s->wram;
    memcpy(s->sram, p, sizeof s->sram); p += sizeof s->sram;
    memcpy(s->zram, p, sizeof s->zram); p += sizeof s->zram;
    for (unsigned bank = 0; bank < 2; ++bank)
        for (unsigned i = 0; i < 0x1000; ++i) s->palette[bank][i] = (uint16_t)boot_read(&p, 2);
    for (unsigned i = 0; i < 0x8800; ++i) s->vram[i] = (uint16_t)boot_read(&p, 2);

    s->frame = boot_frame;
    s->cycle = (uint64_t)boot_frame * NG_FRAME_CYCLES;
    s->zcycle = s->cycle / 3;
    s->watchdog_at += s->cycle;
    s->rtc_pulse_origin = s->cycle;
    s->rtc_half_period = 93750;
    s->rtc_data_period = 0;
    s->raster_at = 0;
    s->main_pending = 0;
    ng_ym_reset(&s->audio, s->cycle);
    ng_load(machine, snapshot);
    if (frame) *frame = boot_frame;
    ok = 1;

done:
    if (file) fclose(file);
    free(snapshot);
    free(raw);
    return ok;
}
