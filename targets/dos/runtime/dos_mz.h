#ifndef M0BOY_DOS_MZ_H
#define M0BOY_DOS_MZ_H

/* Real-mode MZ/COM loader, shared by the generator and the generated host.
 * The layout is deepeel's: PSP at segment 0x1000, image one segment group
 * higher, so a coverage file offset names the same linear address in both. */
#include <stdint.h>
#include <string.h>

enum { DOS_MZ_PSP = 0x1000, DOS_MZ_END = 0xa000, DOS_MZ_BASE = (DOS_MZ_PSP + 0x10) << 4 };

typedef struct {
    uint32_t file_base;   /* file offset of the first loaded byte */
    uint32_t load_size;   /* bytes loaded at DOS_MZ_BASE */
    uint16_t cs, ip, ss, sp;
    uint16_t end;         /* first segment past the program's memory */
} DosMzEntry;

static inline uint16_t dos_mz_u16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

/* ram holds at least the first MiB; returns 0 for a file that does not fit. */
static inline int dos_mz_load(const uint8_t *f, size_t size, int com, uint8_t *ram, DosMzEntry *e)
{
    const unsigned seg = DOS_MZ_PSP + 0x10;
    memset(e, 0, sizeof *e);
    e->end = DOS_MZ_END;
    if (com) {
        if (!size || size > 0xff00) return 0;
        e->load_size = (uint32_t)size;
        e->cs = e->ss = DOS_MZ_PSP;
        e->ip = 0x100;
        e->sp = 0xfffe;
        memcpy(ram + DOS_MZ_BASE, f, size);
        return 1;
    }
    if (size < 28 || f[0] != 'M' || f[1] != 'Z') return 0;
    const unsigned pages = dos_mz_u16(f + 4), tail = dos_mz_u16(f + 2);
    const unsigned reloc = dos_mz_u16(f + 6), table = dos_mz_u16(f + 24);
    const unsigned header = 16u * dos_mz_u16(f + 8);
    if (!pages || tail > 511 || header < 28) return 0;
    const size_t mz_size = (pages - 1) * (size_t)512 + (tail ? tail : 512);
    if (mz_size > size || mz_size <= header || table > header || reloc > (header - table) / 4) return 0;
    e->file_base = header;
    e->load_size = (uint32_t)(mz_size - header);
    const uint32_t first_free = seg + (e->load_size + 15) / 16;
    const uint32_t min = first_free + dos_mz_u16(f + 10), max = first_free + dos_mz_u16(f + 12);
    if (min > DOS_MZ_END || max < min) return 0;
    if (max < e->end) e->end = (uint16_t)max;
    const uint32_t cs = dos_mz_u16(f + 22);
    e->ip = dos_mz_u16(f + 20);
    if ((cs << 4) + e->ip >= e->load_size) return 0;
    e->cs = (uint16_t)(seg + cs);
    e->ss = (uint16_t)(seg + dos_mz_u16(f + 14));
    e->sp = dos_mz_u16(f + 16);
    memcpy(ram + DOS_MZ_BASE, f + header, e->load_size);
    for (unsigned i = 0; i < reloc; ++i) {
        const uint8_t *r = f + table + 4 * i;
        const uint32_t offset = ((uint32_t)dos_mz_u16(r + 2) << 4) + dos_mz_u16(r);
        if (offset + 1 >= e->load_size) return 0;
        uint8_t *word = ram + DOS_MZ_BASE + offset;
        const uint16_t v = (uint16_t)(dos_mz_u16(word) + seg);
        word[0] = (uint8_t)v;
        word[1] = (uint8_t)(v >> 8);
    }
    return 1;
}

#endif
