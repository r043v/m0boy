#include "neogeo_rom.h"

#include <archive.h>
#include <archive_entry.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

enum { MB = 0x100000, SMALL_ROM = 0x20000 };

/* Generic cartridge loader: regions are recognised from MVS chip suffixes, so
 * any MAME-conforming set loads without a per-game table.
 *   p1/sp2../pN  P (68000 program, 16-bit word swap)   mN  M (Z80 program)
 *   sN           S (fix graphics)                      cN  C (sprites, pairs)
 *   vN           V (ADPCM samples)                     sp1 security chip (BIOS zip)
 *   sm1 YM2610 delta-T ROM, sfix fix board ROM, lo zoom table (BIOS zip)
 * FBNeo sets keep the role in the stem under a .bin/.rom extension
 * ("cnbe-c1.bin"); the role tag falls back to the stem after the last
 * "-" / "_".  A whole TerraOnion .neo container (bare file, or zipped like
 * the Geolith sets) loads directly: header + P/S/M/V1/V2/C, C already
 * hardware-interleaved, decrypted protected carts included. */
enum { RP, RM, RS, RC, RV, RSM1, RSFIX, RLO, RBIOS, R_REGIONS };

typedef struct {
    uint8_t *data;
    const char *name;
    uint32_t size, number, crc;
    unsigned region;
} Chip;

/* Suffix = letters then digits after the last dot; "sp2".. are P chips 2+. */
/* Role tag ("p1", "sp2", "sm1", "sfix", "lo") shared by the extension and the
 * FBNeo stem fallback ("cnbe-c1.bin" carries it after the last separator). */
static int chip_role(const char *s, unsigned *region, uint32_t *number)
{
    if (!*s) return 0;
    for (const char *p = s; *p; ++p)
        if ((*p < '0' || *p > '9') && (*p < 'a' || *p > 'z')) return 0;
    size_t letters = strspn(s, "abcdefghijklmnopqrstuvwxyz");
    const char *digits = s + letters;
    if (!strcmp(s, "sm1")) { *region = RSM1; *number = 0; return 1; }
    if (!strcmp(s, "sfix")) { *region = RSFIX; *number = 0; return 1; }
    if (!strcmp(s, "lo")) { *region = RLO; *number = 0; return 1; }
    if (!letters || !*digits || strspn(digits, "0123456789") != strlen(digits)) return 0;
    uint32_t n = (uint32_t)strtoul(digits, NULL, 10);
    if (letters == 2 && s[0] == 's' && s[1] == 'p') {
        if (n < 2) { *region = RBIOS; *number = 1; return 1; }   /* sp1: security chip */
        *region = RP;
        *number = n;
        return 1;
    }
    /* "ep1": the FBNeo / MAME name of an alternate/encrypted P chip
     * (Puzzle Bobble d96-07.ep1, Metal Slug X 250-p2.ep1).  It follows the
     * normal P chip of the same cart, so number it after it; the encrypted
     * ones are dropped by the signature check in collect_chips. */
    if (letters == 2 && s[0] == 'e' && s[1] == 'p') {
        *region = RP;
        *number = n + 1;
        return 1;
    }
    if (letters != 1) return 0;
    switch (s[0]) {
    case 'p': *region = RP; *number = n; return 1;
    case 'm': *region = RM; *number = n; return 1;
    case 's': *region = RS; *number = n; return 1;
    case 'c': *region = RC; *number = n; return 1;
    case 'v': *region = RV; *number = n; return 1;
    }
    return 0;
}

static int chip_suffix(const char *base, unsigned *region, uint32_t *number)
{
    const char *dot = strrchr(base, '.');
    if (dot && dot != base && chip_role(dot + 1, region, number)) return 1;
    /* FBNeo sets rename chips but keep the role in the stem: "cnbe-c1.bin",
     * "pong_p1.rom".  The extension alone failed, so try after the last
     * "-" / "_" separator before the dot. */
    const char *sep = dot ? dot : base + strlen(base);
    while (sep > base && *(sep - 1) != '-' && *(sep - 1) != '_') --sep;
    if (sep == base) return 0;
    size_t len = (dot ? dot : base + strlen(base)) - sep;
    char tail[16];
    if (len >= sizeof tail) return 0;
    memcpy(tail, sep, len);
    tail[len] = 0;
    return chip_role(tail, region, number);
}

/* The cart signature ("NEO-GEO\0" at $100 of the low P bank, in either byte
 * order, in the straight or half-reversed file layout).  Encrypted P chips
 * fail this test; the loader refuses to boot them. */
static int p_has_signature(const uint8_t *data, uint32_t size)
{
    static const char sn[7] = {'N', 'E', 'O', '-', 'G', 'E', 'O'};
    if (size < 0x120) return 0;
    for (unsigned o = 0; o < 2; ++o) {
        uint32_t base = o ? size / 2 + 0x100 : 0x100;
        if (base + 8 > size) continue;
        unsigned sig = 0, straight = 0;
        for (unsigned j = 0; j < 7; ++j) {   /* $107 is the holder id, not text */
            if (data[base + (j ^ 1)] == (uint8_t)sn[j]) ++sig;
            if (data[base + j] == (uint8_t)sn[j]) ++straight;
        }
        if (sig == 7 || straight == 7) return 1;
    }
    return 0;
}

/* "ep<N>" role tag (after the last dot, or the FBNeo stem fallback). */
static int role_is_ep(const char *s)
{
    return s[0] == 'e' && s[1] == 'p' && s[2] >= '0' && s[2] <= '9';
}
static int chip_role_is_ep(const char *base)
{
    const char *dot = strrchr(base, '.');
    unsigned region, number;
    if (dot && dot != base && chip_role(dot + 1, &region, &number))
        return role_is_ep(dot + 1);          /* the extension is the role */
    const char *sep = dot ? dot : base + strlen(base);
    while (sep > base && sep[-1] != '-' && sep[-1] != '_') --sep;
    return sep != base && role_is_ep(sep);   /* FBNeo stem fallback */
}

typedef struct { const char *name; uint32_t crc; } Bios;
static const Bios bios_table[] = {
    {"euro", 0x9036d879}, {"euro-s1", 0xc7f2fa45}, {"asia-mv1c", 0x03cc9f6a},
    {"asia-mv1b", 0x91b64be3}, {"us", 0xe72943de}, {"us-e", 0x2723a5b5},
    {"us-v2", 0x62f021f4}, {"us-u4", 0x1179a30f}, {"us-u3", 0x2025b7a2},
    {"japan", 0xf0e8f27d}, {"japan-s2", 0xacede59c}, {"japan-s1", 0x9fb0abe4},
    {"japan-mv1b", 0xdff6d41f}, {"japan-j3a", 0xfbc6d469}, {"japan-mv1c", 0x486cb450},
    {"japan-hotel", 0x162f0ebe}
};


/* Containers a ROM can arrive in: MAME/FBNeo zips, 7z and rar packs (the
 * archiver's own formats; libarchive decodes all three).  A bare .neo file is
 * handled before any archive pass. */
static void archive_support_formats(struct archive *a)
{
    archive_read_support_format_zip(a);
    archive_read_support_format_7zip(a);
    archive_read_support_format_rar(a);
    archive_read_support_format_rar5(a);
}

/* One archive pass: collect every accepted member into its own chip buffer.
 * Carts accept only game chips; the BIOS zip also carries sm1/sfix/lo and the
 * security chip named by bios_entry (or any "sp1" member when absent). */
static int collect_chips(const char *path, Chip **out, unsigned *count, int cart,
                         const char *bios_entry, char *error, size_t cap)
{
    struct archive *zip = archive_read_new();
    uint8_t *buffer = malloc(MB);
    Chip *chips = NULL;
    unsigned n = 0, room = 0;
    int ok = 0, status;
    if (!zip || !buffer) {
        snprintf(error, cap, "out of memory");
        goto done;
    }
    archive_support_formats(zip);
    if (archive_read_open_filename(zip, path, 16384) != ARCHIVE_OK) {
        snprintf(error, cap, "%s: %s", path, archive_error_string(zip));
        goto done;
    }
    struct archive_entry *entry;
    while ((status = archive_read_next_header(zip, &entry)) == ARCHIVE_OK) {
        const char *name = archive_entry_pathname(entry);
        if (archive_entry_filetype(entry) != AE_IFREG || strchr(name, '/')) continue;
        const char *slash = strrchr(name, '/');
        const char *base = slash ? slash + 1 : name;
        unsigned region;
        uint32_t number;
        if (cart) {
            if (!chip_suffix(base, &region, &number) ||
                region == RSM1 || region == RSFIX || region == RLO || region == RBIOS)
                continue;
        } else {
            /* BIOS zip: sm1/sfix/lo by suffix, security chips as candidates
             * (by suffix, member name, or provisional: MVS chip size, decided
             * by CRC after the read) */
            if (bios_entry && !strcmp(base, bios_entry)) {
                region = RBIOS;
                number = 1;
            } else if (!chip_suffix(base, &region, &number)) {
                uint32_t sz = (uint32_t)archive_entry_size(entry);
                if (sz != 0x20000 && sz != 0x80000) continue;
                region = RBIOS;
                number = 3;   /* provisional: dropped unless the CRC is known */
            } else if (region != RSM1 && region != RSFIX && region != RLO &&
                       (region != RBIOS || number > 1)) {
                continue;
            }
        }
        uint32_t size = (uint32_t)archive_entry_size(entry);
        if (!size) {
            snprintf(error, cap, "%s: empty member %s", path, name);
            goto done;
        }
        if (n == room) {
            room = room ? room * 2 : 16;
            Chip *next = realloc(chips, room * sizeof *chips);
            if (!next) {
                snprintf(error, cap, "out of memory");
                goto done;
            }
            chips = next;
        }
        Chip *c = chips + n;
        char *stored = malloc(strlen(base) + 1);
        strcpy(stored, base);
        *c = (Chip){malloc(size), stored, size, number, 0, region};
        if (!c->data) {
            snprintf(error, cap, "out of memory");
            goto done;
        }
        for (unsigned k = 0; k < n; ++k)
            if (chips[k].region == region && chips[k].number == number &&
                region != RBIOS) {   /* several security chip variants may sit in a BIOS zip */
                snprintf(error, cap, "%s: duplicate member %s", path, name);
                goto done;
            }
        size_t got = 0;
        while (got < size) {
            la_ssize_t r = archive_read_data(zip, buffer, size - got < MB ? size - got : MB);
            if (r <= 0) break;
            memcpy(c->data + got, buffer, (size_t)r);
            got += (size_t)r;
        }
        if (got != size) {
            snprintf(error, cap, "%s: truncated member %s", path, name);
            goto done;
        }
        c->crc = crc32(0, c->data, size);
        /* An encrypted "ep" P chip (Metal Slug X 250-p2.ep1) has no cart
         * signature: drop it, exactly as the loader ignored it before, instead
         * of feeding ciphertext to the CPU.  A plain one (Puzzle Bobble
         * d96-07.ep1) is kept as P. */
        if (cart && c->region == RP && chip_role_is_ep(base) &&
            !p_has_signature(c->data, size)) {
            free(c->name);
            free(c->data);
            continue;
        }
        if (!cart && c->number == 3) {   /* provisional security chip: only a known BIOS keeps it */
            unsigned known = 0;
            for (unsigned b = 0; b < sizeof bios_table / sizeof *bios_table; ++b)
                if (bios_table[b].crc == c->crc) known = 1;
            if (!known) {
                free(c->name);
                free(c->data);
                continue;
            }
        }
        ++n;
    }
    if (status != ARCHIVE_EOF) {
        snprintf(error, cap, "%s: %s", path, archive_error_string(zip));
        goto done;
    }
    *out = chips;
    *count = n;
    chips = NULL;
    ok = 1;
done:
    if (!ok) {
        *out = NULL;
        *count = 0;
    }
    for (unsigned k = 0; k < n; ++k) if (chips) { free(chips[k].name); free(chips[k].data); }
    free(chips);
    archive_read_free(zip);
    free(buffer);
    return ok;
}

static int cmp_chip(const void *a, const void *b)
{
    const Chip *x = a, *y = b;
    return x->region != y->region ? (int)x->region - (int)y->region
         : (int)x->number - (int)y->number;
}

/* Assemble regions: P words swapped, C pairs interleaved, the rest raw. */
/* P dumps are byte-swapped 16-bit words (MAME ROM_LOAD16_WORD_SWAP). Some SNK mask
 * ROMs (Metal Slug NGM-201…) ship the upper bank first: MAME's ROM_LOAD at size/2 +
 * ROM_CONTINUE(0). The halves' order is decided by the "NEO-GEO" cart signature that
 * lives at offset $100 of the low bank (read after the byte swap); dumps without the
 * signature fall back to a padding test (leading 0x00/FF padding against real code at
 * the midpoint). */
static int p_halves_swapped(const uint8_t *data, uint32_t size)
{
    uint32_t half = size / 2;
    if (half >= 0x110) {
        /* "NEO-GEO" at $100 of the low bank, byte-swapped in the file
         * (odd/even swap).  $107 is the holder id, not text: some sets put
         * 0x01 there (Galaxy Fight, Twin Spri, Ragnagard), so match 7 bytes. */
        static const char sig[7] = {'N', 'E', 'O', '-', 'G', 'E', 'O'};
        unsigned swapped = 0, straight = 0;
        for (unsigned j = 0; j < 7; ++j) {
            if (data[half + 0x100 + (j ^ 1)] == (uint8_t)sig[j]) ++swapped;
            if (data[0x100 + (j ^ 1)] == (uint8_t)sig[j]) ++straight;
        }
        if (swapped == 7) return 1;
        if (straight == 7) return 0;
    }
    for (uint32_t j = 0; j < 64; ++j) {
        uint8_t a = data[(j * 2) ^ 1] | data[j * 2];
        if (a != 0x00 && a != 0xff) return 0;   /* first half holds code: file order stands */
    }
    for (uint32_t j = 0; j < 64; ++j) {
        uint8_t b = data[(half + j * 2) ^ 1] | data[half + j * 2];
        if (b != 0x00 && b != 0xff) return 1;   /* first half is padding, second is code: reversed */
    }
    return 0;
}

/* The BIOS's $000-lo.lo zoom table, rebuilt rather than copied.  The 64 KiB
 * table is the ascending prefix order of one fixed sequence: source line
 * n is (bitrev4(n & 15) ^ 8) * 16 + (bitrev4(n >> 4) ^ 8).  Row z holds the
 * first z+1 values sorted, padded with $FF; the real 128 KiB ROM repeats the
 * 64 KiB block.  The order is what the LSPC's Y-zoom DDA needs, the table
 * itself carries no per-cartridge data, so the HLE boot can generate it. */
static uint8_t bitrev4(uint8_t v)
{
    return (uint8_t)(((v & 1) << 3) | ((v & 2) << 1) | ((v & 4) >> 1) | ((v & 8) >> 3));
}

static int lo_table(uint8_t **out, uint32_t *size)
{
    uint8_t seq[256], *t = malloc(0x20000);
    if (!t) return 0;
    for (unsigned n = 0; n < 256; ++n)
        seq[n] = (uint8_t)(((bitrev4((uint8_t)(n & 15)) ^ 8) << 4) | (bitrev4((uint8_t)(n >> 4)) ^ 8));
    for (unsigned z = 0; z < 256; ++z) {
        uint8_t *row = t + z * 256;
        memcpy(row, seq, z + 1);
        for (unsigned i = 0; i < z + 1; ++i)   /* insertion sort: 256 rows, <=256 entries */
            for (unsigned j = i; j > 0 && row[j - 1] > row[j]; --j) {
                uint8_t tmp = row[j]; row[j] = row[j - 1]; row[j - 1] = tmp;
            }
        memset(row + z + 1, 0xff, 255 - z);
    }
    memcpy(t + 0x10000, t, 0x10000);
    *out = t; *size = 0x20000;
    return 1;
}

static int assemble(NgRoms *r, Chip *chips, unsigned n, char *error, size_t cap,
                    int require_cart)
{
    qsort(chips, n, sizeof *chips, cmp_chip);
    NgRom *regions[R_REGIONS] = {[RP] = &r->p, [RM] = &r->m, [RS] = &r->s, [RC] = &r->c,
        [RV] = &r->v, [RSM1] = &r->sm1, [RSFIX] = &r->sfix, [RLO] = &r->lo, [RBIOS] = &r->bios};
    uint32_t total[R_REGIONS] = {0};
    unsigned counts[R_REGIONS] = {0};
    for (unsigned i = 0; i < n; ++i) {
        total[chips[i].region] += chips[i].size;
        ++counts[chips[i].region];
    }
    if (require_cart && (!counts[RP] || !counts[RM])) {
        snprintf(error, cap, "cart has no program or sound chip");
        return 0;
    }
    if (counts[RC] & 1) {
        snprintf(error, cap, "odd number of sprite chips (%u)", counts[RC]);
        return 0;
    }
    for (unsigned k = 0; k < n; ++k) {
        Chip *c = chips + k;
        NgRom *rom = regions[c->region];
        if (!rom->bytes) {
            rom->bytes = malloc(total[c->region]);
            rom->size = total[c->region];
            if (!rom->bytes) {
                snprintf(error, cap, "out of memory");
                return 0;
            }
        }
    }
    uint32_t offset[R_REGIONS] = {0};
    uint32_t c_pair_size = 0;
    for (unsigned k = 0; k < n; ++k) {
        Chip *c = chips + k;
        if (c->region == RBIOS) continue;   /* copied by ng_cart_load after selection */
        uint8_t *dest = regions[c->region]->bytes + offset[c->region];
        if (c->region == RP) {
            if (c->number == 1 && offset[RP] == 0 && c->size >= 0x220) {
                /* encrypted MAME sets (kof95+, garou, svc…) ship a scrambled
                 * first chip: no "NEO-GEO" signature at $100 — of either half
                 * (half-reversed dumps), in either byte order.  Reject them
                 * here rather than booting garbage. */
                if (!p_has_signature(c->data, c->size)) {
                    snprintf(error, cap,
                             "P ROM without the NEO-GEO signature at $100 "
                             "(encrypted MAME set? not supported)");
                    return 0;
                }
            }
            if (c->size & 1) {
                snprintf(error, cap, "odd P chip %u (%u bytes)", c->number, c->size);
                return 0;
            }
            if (c->size >= 0x200000 && p_halves_swapped(c->data, c->size)) {
                /* MAME loads the upper half first (ROM_LOAD at size/2, ROM_CONTINUE at 0):
                 * Metal Slug NGM-201 and friends keep the vectors' bank last in the file. */
                for (uint32_t j = 0; j < c->size / 2; ++j) {
                    dest[j] = c->data[c->size / 2 + (j ^ 1)];
                    dest[c->size / 2 + j] = c->data[j ^ 1];
                }
            } else {
                for (uint32_t j = 0; j < c->size; ++j) dest[j] = c->data[j ^ 1];
            }
            offset[RP] += c->size;
        } else if (c->region == RC) {
            uint32_t half = (c->number - 1) & 1;
            if (!half) c_pair_size = c->size;
            else if (c->size != c_pair_size) {
                snprintf(error, cap, "sprite pair %u/%u sizes differ", c->number - 1, c->number);
                return 0;
            }
            dest = regions[RC]->bytes + offset[RC] + half;
            for (uint32_t j = 0; j < c->size; ++j) dest[j * 2] = c->data[j];
            if (half) offset[RC] += 2 * c->size;   /* the pair spans 2 * size */
        } else {
            memcpy(dest, c->data, c->size);
            offset[c->region] += c->size;
        }
    }
    return 1;
}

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


/* MAME BIOS short names (MAME 0.252 NEOGEO_BIOS, the version BizHawk 2.9.1
 * drives) to security chip CRCs. Member names in a BIOS zip vary, the chip
 * contents do not. */

/* Security chip selection: the CRC keyed by the MAME BIOS short name wins,
 * else the member named bios_entry, else the single candidate present. */
static int select_bios(Chip *chips, unsigned n, const char *bios_key,
                       const char *bios_entry, Chip **out, char *error, size_t cap)
{
    uint32_t want = 0;
    for (unsigned i = 0; i < sizeof bios_table / sizeof *bios_table; ++i)
        if (!strcmp(bios_table[i].name, bios_key)) want = bios_table[i].crc;
    Chip *named = NULL, *unique = NULL;
    unsigned candidates = 0;
    for (unsigned i = 0; i < n; ++i) {
        if (chips[i].region != RBIOS) continue;
        ++candidates;
        if (want && chips[i].crc == want) { *out = chips + i; return 1; }
        if (bios_entry && !strcmp(bios_entry, chips[i].name)) named = chips + i;
        if (candidates == 1) unique = chips + i;
    }
    if (named) { *out = named; return 1; }
    if (candidates == 1 && unique) { *out = unique; return 1; }
    snprintf(error, cap, "no security chip for BIOS %s", bios_key);
    return 0;
}

/* TerraOnion .neo container (NeoSD / Geolith packs): 4096-byte header, then
 * P, S, M, V1, V2, C raw.  C is already hardware-interleaved (even bytes c1,
 * odd c2) and V is the v1+v2 concatenation — both match this runtime's
 * assembled layout byte for byte (checked against the MAME route).  P carries
 * the MAME word-swap with the reset vectors already in the low half, so only
 * P needs de-interleaving here.  Protected carts ship decrypted this way;
 * their MAME zips hold encrypted chips instead. */
static int load_neo(NgRoms *r, const uint8_t *data, uint32_t size, char *error, size_t cap)
{
    enum { HEADER = 4096, REGIONS = 6 };
    if (size < HEADER || memcmp(data, "NEO\x01", 4)) {
        snprintf(error, cap, "not a .neo container");
        return 0;
    }
    uint32_t sz[REGIONS] = {0};
    uint64_t total = HEADER;
    for (unsigned i = 0; i < REGIONS; ++i) {
        for (unsigned k = 0; k < 4; ++k) sz[i] |= (uint32_t)data[4 + 4 * i + k] << (8 * k);
        total += sz[i];
    }
    if (total != size) {
        snprintf(error, cap, ".neo: header sizes sum to %llu, file is %u bytes",
                 (unsigned long long)total, size);
        return 0;
    }
    const uint8_t *cur = data + HEADER;
    NgRom *region[REGIONS] = {&r->p, &r->s, &r->m, &r->v, &r->v, &r->c};
    for (unsigned i = 0; i < REGIONS; ++i) {
        NgRom *rom = region[i];
        if (i == 4) {   /* V2 appends to the V1 bytes already in place */
            uint8_t *grown = realloc((void *)rom->bytes, rom->size + sz[i]);
            if (sz[i] && !grown) { snprintf(error, cap, "out of memory"); return 0; }
            rom->bytes = grown;
            memcpy((void *)rom->bytes + rom->size, cur, sz[i]);
            rom->size += sz[i];
        } else if (sz[i]) {
            rom->bytes = malloc(sz[i]);
            rom->size = sz[i];
            if (!rom->bytes) { snprintf(error, cap, "out of memory"); return 0; }
            if (i == 0)   /* P: MAME-style word swap */
                for (uint32_t j = 0; j < sz[0]; ++j) ((uint8_t *)rom->bytes)[j] = cur[j ^ 1];
            else memcpy((void *)rom->bytes, cur, sz[i]);
        }
        cur += sz[i];
    }
    if (!r->p.size || !r->m.size) {
        snprintf(error, cap, ".neo: empty program or sound region");
        return 0;
    }
    return 1;
}

/* A .neo source is either a bare .neo file or an archive holding one (the
 * Geolith sets zip each container).  1 = loaded, 0 = not a .neo source,
 * -1 = read error. */
static int read_neo_source(const char *path, uint8_t **out, uint32_t *size,
                           char *error, size_t cap)
{
    *out = NULL;
    *size = 0;
    FILE *f = fopen(path, "rb");
    uint8_t magic[4] = {0};
    size_t got = f ? fread(magic, 1, 4, f) : 0;
    if (f) fclose(f);
    if (got == 4 && !memcmp(magic, "NEO\x01", 4)) {   /* bare container */
        f = fopen(path, "rb");
        if (!f) { snprintf(error, cap, "%s: cannot open", path); return -1; }
        fseek(f, 0, SEEK_END);
        long end = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (end < 0 || (unsigned long)end > 0xfffffffful) { fclose(f); return -1; }
        uint8_t *data = malloc((size_t)end);
        if (!data || fread(data, 1, (size_t)end, f) != (size_t)end) {
            free(data);
            fclose(f);
            snprintf(error, cap, "%s: read error", path);
            return -1;
        }
        fclose(f);
        *out = data;
        *size = (uint32_t)end;
        return 1;
    }
    struct archive *zip = archive_read_new();
    uint8_t *buffer = malloc(MB);
    int ok = 0, status = ARCHIVE_EOF;
    if (!zip || !buffer) goto done;
    archive_support_formats(zip);
    if (archive_read_open_filename(zip, path, 16384) != ARCHIVE_OK) goto done;
    struct archive_entry *entry;
    while ((status = archive_read_next_header(zip, &entry)) == ARCHIVE_OK) {
        const char *name = archive_entry_pathname(entry);
        const char *base = strrchr(name, '/');
        base = base ? base + 1 : name;
        size_t len = strlen(base);
        if (archive_entry_filetype(entry) != AE_IFREG || len < 4 ||
            strcasecmp(base + len - 4, ".neo"))
            continue;
        uint32_t esize = (uint32_t)archive_entry_size(entry);
        uint8_t *data = malloc(esize);
        if (!data) goto done;
        size_t filled = 0;
        while (filled < esize) {
            la_ssize_t got2 = archive_read_data(zip, buffer, esize - filled < MB ? esize - filled : MB);
            if (got2 <= 0) break;
            memcpy(data + filled, buffer, (size_t)got2);
            filled += (size_t)got2;
        }
        if (filled != esize) { free(data); goto done; }
        *out = data;
        *size = esize;
        ok = 1;
        break;
    }
done:
    if (ok != 1) {
        free(*out);
        *out = NULL;
        *size = 0;
        if (ok == -1 && error && cap) snprintf(error, cap, "%s: read error", path);
    }
    archive_read_free(zip);
    free(buffer);
    return ok;
}

int ng_cart_load(NgRoms *out, const char *cart, const char *bios,
                 const char *bios_key, const char *bios_entry, char *error, size_t cap)
{
    NgRoms r = {0};
    if (!bios_key) bios_key = "us-v2";
    Chip *chips = NULL;
    unsigned n = 0;
    uint8_t *neo = NULL;
    uint32_t neo_size = 0;
    int is_neo = read_neo_source(cart, &neo, &neo_size, NULL, 0);
    if (is_neo < 0) {
        snprintf(error, cap, "%s: read error", cart);
        goto fail;
    }
    if (is_neo) {
        /* the cart regions come whole from the container; only the BIOS zip
         * feeds the chip list (security chip, sfix, lo, sm1) */
        if (!load_neo(&r, neo, neo_size, error, cap)) goto fail;
        free(neo);
        neo = NULL;
        if (bios && !collect_chips(bios, &chips, &n, 0, bios_entry, error, cap)) goto fail;
    } else {
        if (!collect_chips(cart, &chips, &n, 1, NULL, error, cap)) goto fail;
        if (bios) {
            Chip *bios_chips = NULL;
            unsigned bios_n = 0;
            if (!collect_chips(bios, &bios_chips, &bios_n, 0, bios_entry, error, cap)) {
                for (unsigned i = 0; i < n; ++i) { free(chips[i].name); free(chips[i].data); }
                free(chips);
                return 0;
            }
            Chip *all = realloc(chips, (n + bios_n) * sizeof *all);
            if (!all) {
                snprintf(error, cap, "out of memory");
                goto fail;
            }
            chips = all;
            memcpy(chips + n, bios_chips, bios_n * sizeof *bios_chips);
            free(bios_chips);
            n += bios_n;
        }
    }
    if (!assemble(&r, chips, n, error, cap, !is_neo)) goto fail;
    if (bios) {
        /* after assemble: its qsort moves the chip slots, and a selection made
         * earlier would point at a different chip once sorted */
        Chip *security = NULL;
        if (!select_bios(chips, n, bios_key, bios_entry, &security, error, cap)) goto fail;
        r.bios.bytes = malloc(security->size);
        r.bios.size = security->size;
        if (!r.bios.bytes) {
            snprintf(error, cap, "out of memory");
            goto fail;
        }
        for (uint32_t j = 0; j < security->size; ++j)   /* MAME loads the BIOS word-swapped (ROM_LOAD16_WORD_SWAP_BIOS) */
            ((uint8_t *)r.bios.bytes)[j] = security->data[j ^ 1];
        if (!r.sfix.bytes || !r.lo.bytes) {
            snprintf(error, cap, "%s: missing sfix or zoom table", bios);
            goto fail;
        }
    } else {
        /* HLE boot: no BIOS image is needed.  The machine still wants a BIOS
         * region to exist before ng_bios_hle_enable replaces it with the
         * synthetic one, so hand it a zeroed window.  The fix layer uses the
         * cartridge's own S chip (sys bit $20), but sprites always sample the
         * BIOS zoom table: generate it, or every sprite row is skipped and
         * the screen stays black. */
        r.bios.size = 0x20000;
        r.bios.bytes = calloc(1, r.bios.size);
        r.sfix.bytes = calloc(1, 1); r.sfix.size = 1;
        uint8_t *lo = NULL;
        if (!r.bios.bytes || !r.sfix.bytes || !lo_table(&lo, &r.lo.size)) {
            snprintf(error, cap, "out of memory");
            goto fail;
        }
        r.lo.bytes = lo;
    }
    for (unsigned i = 0; i < n; ++i) { free(chips[i].name); free(chips[i].data); }
    free(chips);
    *out = r;
    return 1;
fail:
    free(neo);
    for (unsigned i = 0; i < n; ++i) free(chips ? chips[i].data : NULL);
    free(chips);
    ng_roms_free(&r);
    return 0;
}

int ng_cart_verify(const char *cart)
{
    NgRoms r = {0};
    Chip *chips = NULL;
    unsigned n = 0;
    char error[128];
    int ok = collect_chips(cart, &chips, &n, 1, NULL, error, sizeof error) && assemble(&r, chips, n, error, sizeof error, 1);
    for (unsigned i = 0; i < n; ++i) free(chips ? chips[i].data : NULL);
    free(chips);
    ng_roms_free(&r);
    return ok;
}

/* Top Hunter pin for the TASVideos database line: same chips as the pinned table. */
static int chip_is(Chip *chips, unsigned n, unsigned region, uint32_t number, uint32_t crc)
{
    for (unsigned i = 0; i < n; ++i)
        if (chips[i].region == region && chips[i].number == number)
            return chips[i].crc == crc;
    return 0;
}

int ng_tophuntr_verify(const char *cart)
{
    Chip *chips = NULL;
    unsigned n = 0;
    char error[128];
    int ok = collect_chips(cart, &chips, &n, 1, NULL, error, sizeof error) &&
        chip_is(chips, n, RP, 1, 0x69fa9e29) && chip_is(chips, n, RM, 1, 0x3f84bb9f) &&
        chip_is(chips, n, RC, 1, 0xfa720a4a) && chip_is(chips, n, RV, 1, 0xc1f9c2db);
    for (unsigned i = 0; i < n; ++i) free(chips ? chips[i].data : NULL);
    free(chips);
    return ok;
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
