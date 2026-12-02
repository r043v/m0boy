#include "dos_le.h"

#include <stdbool.h>
#include <string.h>

static uint32_t u16(const uint8_t *p) {
    return p[0] | ((uint32_t)p[1] << 8);
}

static uint32_t u32(const uint8_t *p) {
    return u16(p) | (u16(p + 2) << 16);
}

static bool fits(size_t capacity, uint64_t offset, uint64_t length) {
    return offset <= capacity && length <= capacity - offset;
}

DosLeResult dos_le_load(const uint8_t *file, size_t size, uint8_t *ram,
                        uint32_t *source, size_t capacity, DosLeEntry *entry) {
    if (size < 64 || size > UINT32_MAX || memcmp(file, "MZ", 2)) return DOS_LE_INVALID;
    uint32_t header = u32(file + 60);
    if (!fits(size, header, 0x84) || memcmp(file + header, "LE\0\0", 4))
        return DOS_LE_INVALID;
    const uint8_t *h = file + header;
    uint32_t pages = u32(h + 0x14), page_size = u32(h + 0x28), tail = u32(h + 0x2c);
    uint32_t objects = u32(h + 0x44), code = u32(h + 0x18), stack = u32(h + 0x20);
    uint32_t ip = u32(h + 0x1c), sp = u32(h + 0x24), data = u32(h + 0x80);
    uint64_t obj = (uint64_t)header + u32(h + 0x40);
    uint64_t map = (uint64_t)header + u32(h + 0x48);
    uint64_t fixpages = (uint64_t)header + u32(h + 0x68);
    uint64_t records = (uint64_t)header + u32(h + 0x6c);
    if (u16(h + 8) != 2 || u32(h + 0x74) || objects > 255) return DOS_LE_UNSUPPORTED;
    if (!pages || !page_size || tail > page_size || !code || !stack ||
        code > objects || stack > objects || !fits(size, obj, 24ull * objects) ||
        !fits(size, map, 4ull * pages) || !fits(size, fixpages, 4ull * (pages + 1ull)))
        return DOS_LE_INVALID;
    uint32_t fixsize = u32(file + fixpages + 4ull * pages);
    if (records < fixpages + 4ull * (pages + 1ull) || !fits(size, records, fixsize) ||
        records + fixsize > data) return DOS_LE_INVALID;
    const uint8_t *code_obj = file + obj + 24u * (code - 1);
    const uint8_t *stack_obj = file + obj + 24u * (stack - 1);
    if (ip >= u32(code_obj) || sp > u32(stack_obj)) return DOS_LE_INVALID;

    // Validate all objects and mappings before writing pages or relocations.
    uint32_t prior_end = 0, prior_page = 0;
    for (unsigned i = 0; i < objects; ++i) {
        const uint8_t *o = file + obj + 24u * i;
        uint32_t len = u32(o), base = u32(o + 4);
        uint32_t first = u32(o + 12), count = u32(o + 16);
        if (!fits(capacity, base, len) || (uint64_t)base + len > UINT32_MAX)
            return DOS_LE_NO_MEMORY;
        if (base < prior_end || (count && (!first || first <= prior_page ||
            (uint64_t)first + count - 1 > pages || (uint64_t)(count - 1) * page_size >= len)))
            return DOS_LE_UNSUPPORTED;
        prior_end = base + len;
        if (count) prior_page = first + count - 1;
    }

    uint64_t fixups = 0;
    for (unsigned pass = 0; pass < 3; ++pass) {
        for (unsigned i = 0; i < objects; ++i) {
            const uint8_t *o = file + obj + 24u * i;
            uint32_t len = u32(o), base = u32(o + 4);
            uint32_t first = u32(o + 12), count = u32(o + 16);
            if (pass == 1) {
                memset(ram + base, 0, len);
                if (source)
                    for (uint32_t j = 0; j < len; ++j) source[base + j] = UINT32_MAX;
            }
            for (uint32_t j = 0; j < count; ++j) {
                uint32_t page = first - 1 + j, offset = j * page_size;
                const uint8_t *p = file + map + 4ull * page;
                uint32_t disk = ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
                if (p[3] || !disk || disk > pages) return DOS_LE_UNSUPPORTED;
                uint32_t length = disk == pages && tail ? tail : page_size;
                uint64_t src = data + (uint64_t)(disk - 1) * page_size;
                if (!fits(size, src, length)) return DOS_LE_INVALID;
                if (length > len - offset) length = len - offset;
                if (pass == 1) {
                    memcpy(ram + base + offset, file + src, length);
                    if (source)
                        for (uint32_t k = 0; k < length; ++k)
                            source[base + offset + k] = (uint32_t)src + k;
                    continue;
                }

                uint32_t begin = u32(file + fixpages + 4ull * page);
                uint32_t end = u32(file + fixpages + 4ull * (page + 1));
                if (begin > end || end > fixsize) return DOS_LE_INVALID;
                for (uint32_t at = begin; at < end;) {
                    const uint8_t *r = file + records + at;
                    if (end - at < 7) return DOS_LE_INVALID;
                    if (r[0] != 7 || (r[1] != 0 && r[1] != 0x10)) return DOS_LE_UNSUPPORTED;
                    unsigned bytes = r[1] ? 9 : 7;
                    if (end - at < bytes || !r[4] || r[4] > objects) return DOS_LE_INVALID;
                    int32_t displacement = (int32_t)u16(r + 2);
                    if (displacement >= 0x8000) displacement -= 0x10000;
                    int64_t where = (int64_t)offset + displacement;
                    const uint8_t *target = file + obj + 24u * (r[4] - 1);
                    uint32_t dest = r[1] ? u32(r + 5) : u16(r + 5);
                    if (where < 0 || !fits(len, (uint64_t)where, 4) || dest > u32(target))
                        return DOS_LE_INVALID;
                    if (pass == 2) {
                        uint32_t value = u32(target + 4) + dest;
                        for (unsigned k = 0; k < 4; ++k)
                            ram[base + where + k] = (uint8_t)(value >> (8 * k));
                        ++fixups;
                    }
                    at += bytes;
                }
            }
        }
    }

    *entry = (DosLeEntry){ .entry = u32(code_obj + 4) + ip, .stack = u32(stack_obj + 4) + sp,
        .first_object = u32(file + obj + 4), .object_end = prior_end, .fixups = (uint32_t)fixups };
    return DOS_LE_OK;
}
