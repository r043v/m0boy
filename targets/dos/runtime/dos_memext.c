#include "dos_memext.h"

#include <string.h>

enum { FRAME = 0xe0000, EMS_ENTRY = 0x1c40, XMS_ENTRY = 0x1c50 };

static unsigned ems_total(const DosMemext *m) {
    const uint32_t pages = m->pool_size / 2 / DOS_MEMEXT_PAGE;
    return pages < DOS_MEMEXT_EMS_PAGES ? pages : DOS_MEMEXT_EMS_PAGES;
}

static uint32_t xms_total(const DosMemext *m) { return m->pool_size / 2 / 1024; }
static uint32_t xms_base(const DosMemext *m) { return DOS_MEMEXT_POOL + m->pool_size / 2; }

static void move(const DosMemextHost *h, uint32_t to, uint32_t from, uint32_t size) {
    if (h->move) h->move(h->context, to, from, size);
    else memmove(h->ram + to, h->ram + from, size);
}

void dos_memext_start(DosMemext *m, uint8_t *ram, uint32_t pool_size) {
    memset(m, 0, sizeof *m);
    m->pool_size = pool_size;
    if (!pool_size) return;
    const uint32_t bios = (uint32_t)DOS_MEMEXT_STUB_SEGMENT << 4;
    memcpy(ram + bios + 0x0a, "EMMXXXX0", 8);                   /* how programs detect INT 67h */
    ram[bios + EMS_ENTRY] = 0xcf;
    const uint8_t entry[] = { 0xcd, DOS_MEMEXT_XMS_VECTOR, 0xcb };
    memcpy(ram + bios + XMS_ENTRY, entry, sizeof entry);
    const uint8_t vector[] = { EMS_ENTRY & 255, EMS_ENTRY >> 8, DOS_MEMEXT_STUB_SEGMENT & 255, DOS_MEMEXT_STUB_SEGMENT >> 8 };
    memcpy(ram + 0x67 * 4, vector, sizeof vector);
}

/* the pool page that is logical page `logical` of `handle`, plus one; 0 if the handle has fewer */
static unsigned ems_page(const DosMemext *m, unsigned handle, unsigned logical) {
    for (unsigned p = 0; p < ems_total(m); p++)
        if (m->ems_owner[p] == handle && !logical--) return p + 1;
    return 0;
}

static unsigned ems_count(const DosMemext *m, unsigned handle) {
    unsigned count = 0;
    for (unsigned p = 0; p < ems_total(m); p++) count += m->ems_owner[p] == handle;
    return count;
}

static void ems_map(DosMemext *m, const DosMemextHost *h, unsigned physical, unsigned page) {
    const uint32_t frame = FRAME + physical * DOS_MEMEXT_PAGE;
    if (m->ems_mapped[physical] == page) return;
    if (m->ems_mapped[physical])
        move(h, DOS_MEMEXT_POOL + (m->ems_mapped[physical] - 1u) * DOS_MEMEXT_PAGE, frame, DOS_MEMEXT_PAGE);
    m->ems_mapped[physical] = (uint16_t)page;
    if (page) move(h, frame, DOS_MEMEXT_POOL + (page - 1u) * DOS_MEMEXT_PAGE, DOS_MEMEXT_PAGE);
}

static void ems(DosMemext *m, const DosMemextHost *h, DosMemextRegs *r) {
    const unsigned function = r->ax >> 8, al = r->ax & 255, handle = r->dx;
    const bool live = handle > 0 && handle < 64 && ems_count(m, handle);
    unsigned status = 0, free_pages = 0, handles = 0;
    for (unsigned p = 0; p < ems_total(m); p++) free_pages += !m->ems_owner[p];
    for (unsigned n = 1; n < 64; n++) handles += ems_count(m, n) != 0;
    switch (function) {
    case 0x40: break;
    case 0x41: r->bx = FRAME >> 4; break;
    case 0x42: r->bx = (uint16_t)free_pages; r->dx = (uint16_t)ems_total(m); break;
    case 0x43: {
        unsigned n = 1;
        while (n < 64 && ems_count(m, n)) n++;
        if (!r->bx) status = 0x89;
        else if (r->bx > ems_total(m)) status = 0x87;
        else if (r->bx > free_pages) status = 0x88;
        else if (n == 64) status = 0x85;
        else {
            for (unsigned p = 0, left = r->bx; left; p++)
                if (!m->ems_owner[p]) { m->ems_owner[p] = (uint8_t)n; left--; }
            r->dx = (uint16_t)n;
        }
        break;
    }
    case 0x44: {
        const unsigned page = r->bx == 0xffff ? 0 : ems_page(m, handle, r->bx);
        if (!live) status = 0x83;
        else if (al > 3) status = 0x8b;
        else if (r->bx != 0xffff && !page) status = 0x8a;
        else ems_map(m, h, al, page);
        break;
    }
    case 0x45:
        if (!live) { status = 0x83; break; }
        for (unsigned i = 0; i < 4; i++)
            if (m->ems_mapped[i] && m->ems_owner[m->ems_mapped[i] - 1] == handle) m->ems_mapped[i] = 0;
        for (unsigned p = 0; p < ems_total(m); p++)
            if (m->ems_owner[p] == handle) m->ems_owner[p] = 0;
        break;
    case 0x46: r->ax = (uint16_t)((r->ax & 0xff00) | 0x40); break;
    case 0x47:
        if (!live) status = 0x83;
        else memcpy(m->ems_saved[handle], m->ems_mapped, sizeof m->ems_mapped);
        break;
    case 0x48:
        if (!live) status = 0x83;
        else for (unsigned i = 0; i < 4; i++) ems_map(m, h, i, m->ems_saved[handle][i]);
        break;
    case 0x4b: r->bx = (uint16_t)handles; break;
    case 0x4c:
        if (!live) status = 0x83;
        else r->bx = (uint16_t)ems_count(m, handle);
        break;
    default: status = 0x84; break;
    }
    r->ax = (uint16_t)(status << 8 | (r->ax & 255));
}

/* first fit of `size` KiB among the other handles; UINT32_MAX when there is none */
static uint32_t xms_place(const DosMemext *m, uint32_t size, unsigned self) {
    uint32_t base = 0;
    for (bool moved = true; moved;) {
        moved = false;
        for (unsigned i = 0; i < DOS_MEMEXT_XMS_HANDLES; i++)
            if (i != self && m->xms[i].used && base < m->xms[i].base + m->xms[i].size &&
                m->xms[i].base < base + (size ? size : 1)) {
                base = m->xms[i].base + m->xms[i].size;
                moved = true;
            }
    }
    return base <= xms_total(m) && size <= xms_total(m) - base ? base : UINT32_MAX;
}

static uint32_t read32(const uint8_t *p) {
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* one side of an XMS move: handle 0 is a conventional seg:offset */
static bool xms_address(const DosMemext *m, unsigned handle, uint32_t offset, uint32_t size, uint32_t *linear) {
    if (!handle) {
        *linear = (offset >> 16 << 4) + (offset & 0xffff);
        return *linear < 0x100000 && size <= 0x100000 - *linear;
    }
    if (handle > DOS_MEMEXT_XMS_HANDLES || !m->xms[handle - 1].used) return false;
    const uint32_t bytes = m->xms[handle - 1].size * 1024;
    if (offset > bytes || size > bytes - offset) return false;
    *linear = xms_base(m) + m->xms[handle - 1].base * 1024 + offset;
    return true;
}

static void xms(DosMemext *m, const DosMemextHost *h, DosMemextRegs *r) {
    const unsigned function = r->ax >> 8, handle = r->dx;
    const bool live = handle > 0 && handle <= DOS_MEMEXT_XMS_HANDLES && m->xms[handle - 1].used;
    unsigned error = 0;
    switch (function) {
    case 0x00: r->ax = 0x0200; r->bx = 0x0200; r->dx = 0; return;
    case 0x03: case 0x04: case 0x05: case 0x06: case 0x07: break;   /* A20 is always open */
    case 0x08: {
        uint32_t largest = 0, used = 0;
        for (unsigned i = 0; i < DOS_MEMEXT_XMS_HANDLES; i++) if (m->xms[i].used) used += m->xms[i].size;
        for (uint32_t low = 1, high = xms_total(m); low <= high;) {
            const uint32_t middle = (low + high) >> 1;
            if (xms_place(m, middle, DOS_MEMEXT_XMS_HANDLES) != UINT32_MAX) { largest = middle; low = middle + 1; }
            else high = middle - 1;
        }
        r->ax = (uint16_t)largest;
        r->dx = (uint16_t)(xms_total(m) - used);
        r->bx = (uint16_t)((r->bx & 0xff00) | (largest ? 0 : 0xa0));
        return;
    }
    case 0x09: {
        unsigned i = 0;
        while (i < DOS_MEMEXT_XMS_HANDLES && m->xms[i].used) i++;
        const uint32_t base = xms_place(m, r->dx, DOS_MEMEXT_XMS_HANDLES);
        if (i == DOS_MEMEXT_XMS_HANDLES) error = 0xa1;
        else if (base == UINT32_MAX) error = 0xa0;
        else {
            m->xms[i].used = true;
            m->xms[i].base = base;
            m->xms[i].size = r->dx;
            r->dx = (uint16_t)(i + 1);
        }
        break;
    }
    case 0x0a:
        if (!live) error = 0xa2;
        else m->xms[handle - 1].used = false;
        break;
    case 0x0b: {
        uint8_t block[16];
        const uint32_t at = ((uint32_t)r->ds << 4) + r->si;
        if (at > 0xffff0) { error = 0xa7; break; }
        memcpy(block, h->ram + at, sizeof block);
        const uint32_t size = read32(block);
        uint32_t from, to;
        if (size & 1) error = 0xa7;
        else if (!xms_address(m, block[4] | block[5] << 8, read32(block + 6), size, &from)) error = 0xa3;
        else if (!xms_address(m, block[10] | block[11] << 8, read32(block + 12), size, &to)) error = 0xa5;
        else move(h, to, from, size);
        break;
    }
    case 0x0e:
        if (!live) error = 0xa2;
        else {
            unsigned left = 0;
            for (unsigned i = 0; i < DOS_MEMEXT_XMS_HANDLES; i++) left += !m->xms[i].used;
            r->bx = (uint16_t)left;
            r->dx = (uint16_t)m->xms[handle - 1].size;
        }
        break;
    case 0x0f: {
        if (!live) { error = 0xa2; break; }
        const uint32_t base = xms_place(m, r->bx, handle - 1);
        if (base == UINT32_MAX) { error = 0xa0; break; }
        const uint32_t kept = r->bx < m->xms[handle - 1].size ? r->bx : m->xms[handle - 1].size;
        if (base != m->xms[handle - 1].base)
            move(h, xms_base(m) + base * 1024, xms_base(m) + m->xms[handle - 1].base * 1024, kept * 1024);
        m->xms[handle - 1].base = base;
        m->xms[handle - 1].size = r->bx;
        break;
    }
    case 0x10: error = 0xb1; r->dx = 0; break;                       /* no upper memory blocks */
    default: error = 0x80; break;
    }
    r->ax = error ? 0 : 1;
    if (error) r->bx = (uint16_t)((r->bx & 0xff00) | error);
}

bool dos_memext_interrupt(DosMemext *m, const DosMemextHost *h, uint8_t vector, DosMemextRegs *r) {
    if (!m->pool_size) return false;
    if (vector == 0x67) { ems(m, h, r); return true; }
    if (vector == 0x2f && r->ax == 0x4300) { r->ax = 0x4380; return true; }
    if (vector == 0x2f && r->ax == 0x4310) { r->es = DOS_MEMEXT_STUB_SEGMENT; r->bx = XMS_ENTRY; return true; }
    if (vector == DOS_MEMEXT_XMS_VECTOR && r->cs == DOS_MEMEXT_STUB_SEGMENT) { xms(m, h, r); return true; }
    return false;
}
