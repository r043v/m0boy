#include "saturn_hle_internal.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BUP_TABLE_PTR 0x06000354u
#define BUP_RAM 0x00180000u
#define BUP_BLOCK_SIZE 64u
#define BUP_BLOCKS 512u

static int bup_wram(uint32_t address, unsigned size, unsigned alignment)
{
    const uint32_t a = saturn_physical(address);
    return !(a & (alignment - 1)) && (a - SATURN_WRAM_H <= SATURN_WRAM_SIZE - size ||
                                     a - SATURN_WRAM_L <= SATURN_WRAM_SIZE - size);
}

static const char bup_signature[] = "BackUpRam Format";

static uint8_t bup_header_byte(unsigned i)
{
    return (uint8_t)bup_signature[i % (sizeof bup_signature - 1)];
}

/* Each block has four reserved bytes.  The remaining bytes form a stream:
   30 bytes of metadata, big-endian continuation numbers terminated by zero,
   then the payload.  The table itself can span several blocks. */
typedef struct {
    uint16_t block[BUP_BLOCKS];
    unsigned count, size;
} BupFile;

static uint32_t bup_address(const BupFile *file, unsigned offset)
{
    const unsigned index = file->block[offset / 60] * BUP_BLOCK_SIZE + 4 + offset % 60;
    return BUP_RAM + 2 * index + 1;
}

static uint32_t bup_marker(unsigned block)
{
    return BUP_RAM + 2 * block * BUP_BLOCK_SIZE + 1;
}

static unsigned bup_get(Saturn *s, const BupFile *file, unsigned offset)
{
    return saturn_bus_read(s, bup_address(file, offset), 1);
}

static int bup_chain(Saturn *s, BupFile *file, unsigned first, uint8_t *used)
{
    file->size = 0;
    file->count = 0;
    unsigned next = first;
    while (next) {
        if (next < 2 || next >= BUP_BLOCKS || used[next]) return 0;
        used[next] = 1;
        file->block[file->count++] = (uint16_t)next;
        const unsigned pos = 30 + 2 * (file->count - 1);
        next = bup_get(s, file, pos) << 8;
        next |= bup_get(s, file, pos + 1);
    }
    for (unsigned i = 26; i < 30; i++)
        file->size = file->size * 256u + bup_get(s, file, i);
    return file->size <= 58 * file->count - 30;
}

static unsigned bup_field(unsigned i)
{
    if (i < 11) return i;
    if (i == 11) return 23;  /* language follows the NUL-terminated comment */
    return i < 22 ? i : i + 2;
}

static int bup_files(Saturn *s, unsigned function)
{
    SaturnCpu *c = &s->sh->cpu;
    const uint32_t name = c->r[5], data = c->r[6];
    uint32_t dest = c->r[7];
    uint8_t used[BUP_BLOCKS] = {1, 1};
    BupFile file, match;
    memset(&file, 0, sizeof file);
    memset(&match, 0, sizeof match);
    unsigned free_blocks = BUP_BLOCKS - 2, entries = 0;
    if (function != 3 && !bup_wram(name, function == 4 ? 32 : 11, 1)) return 0;
    c->r[0] = 8; /* broken chain, including overlaps with another file */
    for (unsigned b = 2; b < BUP_BLOCKS; b++) {
        if (!(saturn_bus_read(s, bup_marker(b), 1) & 0x80)) continue;
        if (!bup_chain(s, &file, b, used)) return 1;
        free_blocks -= file.count;
        if (function == 3) continue;
        unsigned i;
        for (i = 0; i < 11; i++) {
            const unsigned ch = saturn_bus_read(s, name + i, 1);
            if (!ch && function == 7) { i = 11; break; }
            if (ch != bup_get(s, &file, i)) break;
            if (!ch) { i = 11; break; }
        }
        if (i != 11) continue;
        if (function != 7) { match = file; continue; }
        if (entries < data) {
            if (!bup_wram(dest, 36, 4)) return 0;
            for (i = 0; i < 30; i++)
                saturn_bus_write(s, dest + bup_field(i), 1, bup_get(s, &file, i));
            saturn_bus_write(s, dest + 11, 1, 0);
            saturn_bus_write(s, dest + 22, 1, 0);
            saturn_bus_write(s, dest + 32, 2, file.count);
            dest += 36;
        }
        entries++;
    }
    if (function == 7) { c->r[0] = entries > data ? 0u - entries : entries; return 1; }
    if (function == 3) {
        if (!bup_wram(data, 24, 4)) return 0;
        const unsigned bytes = free_blocks ? 58 * free_blocks - 30 : 0;
        const uint64_t blocks = ((uint64_t)name + 30 + 57) / 58;
        const uint32_t values[] = { BUP_BLOCKS * BUP_BLOCK_SIZE, BUP_BLOCKS, BUP_BLOCK_SIZE,
                                    bytes, free_blocks, (uint32_t)(free_blocks / blocks) };
        for (unsigned i = 0; i < 6; i++) saturn_bus_write(s, data + i * 4, 4, values[i]);
    } else if (function == 4) {
        if (match.count && dest) { c->r[0] = 6; return 1; }
        const unsigned size = saturn_bus_read(s, name + 28, 4);
        free_blocks += match.count;
        if (size > 29550 || (size + 87) / 58 > free_blocks) { c->r[0] = 4; return 1; }
        if (size && !bup_wram(data, size, 1)) return 0;
        for (unsigned i = 0; i < match.count; i++) used[match.block[i]] = 0;
        if (match.count) saturn_bus_write(s, bup_marker(match.block[0]), 1, 0);
        file.count = 0;
        for (unsigned b = 2; file.count < (size + 87) / 58; b++) {
            if (used[b]) continue;
            file.block[file.count++] = (uint16_t)b;
            for (unsigned j = 0; j < 4; j++) saturn_bus_write(s, bup_marker(b) + 2 * j, 1, 0);
        }
        for (unsigned i = 0; i < 30; i++)
            saturn_bus_write(s, bup_address(&file, i), 1, saturn_bus_read(s, name + bup_field(i), 1));
        for (unsigned i = 1; i <= file.count; i++) {
            const unsigned next = i < file.count ? file.block[i] : 0;
            saturn_bus_write(s, bup_address(&file, 28 + i * 2), 1, next >> 8);
            saturn_bus_write(s, bup_address(&file, 29 + i * 2), 1, next & 255);
        }
        for (unsigned i = 0; i < size; i++)
            saturn_bus_write(s, bup_address(&file, 30 + 2 * file.count + i), 1,
                             saturn_bus_read(s, data + i, 1));
        saturn_bus_write(s, bup_marker(file.block[0]), 1, 0x80);
    } else if (!match.count) {
        c->r[0] = 5;
        return 1;
    } else if (function == 6) {
        saturn_bus_write(s, bup_marker(match.block[0]), 1, 0);
    } else {
        if (match.size && !bup_wram(data, match.size, 1)) return 0;
        const unsigned payload = 30 + 2 * match.count;
        if (function == 5 && match.size) {
            /* US 1.00a BUP_Read: 30 cycles/byte, plus 78 per block boundary. */
            const unsigned transitions = (payload + match.size - 1) / 60 - payload / 60;
            s->extra_cycles += 22 * match.size + 78 * transitions;
        }
        for (unsigned i = 0; i < match.size; i++) {
            const unsigned byte = bup_get(s, &match, payload + i);
            if (function == 5) saturn_bus_write(s, data + i, 1, byte);
            else if (saturn_bus_read(s, data + i, 1) != byte) { c->r[0] = 7; return 1; }
        }
    }
    c->r[0] = 0;
    return 1;
}

static int bup_date_get(Saturn *s)
{
    SaturnCpu *c = &s->sh->cpu;
    static const unsigned lengths[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const uint32_t minutes = c->r[4], date = c->r[5];
    if (!bup_wram(date, 6, 1)) return 0;
    const unsigned days = minutes / 1440;
    unsigned year = days / 1461 * 4, day = days % 1461, month = 0;
    if (day > 366) {
        year += (day - 1) / 365;
        day = (day - 1) % 365;
    }
    while (month < 11) {
        const unsigned length = lengths[month] + (month == 1 && !(year % 4));
        if (day < length) break;
        day -= length;
        month++;
    }
    saturn_bus_write(s, date + 3, 1, minutes / 60 % 24);
    saturn_bus_write(s, date + 4, 1, minutes % 60);
    saturn_bus_write(s, date + 5, 1, (days + (days > 0xab71 ? 1 : 2)) % 7);
    saturn_bus_write(s, date + 1, 1, month + 1);
    saturn_bus_write(s, date + 2, 1, day + 1);
    c->r[0] = year & 255;
    saturn_bus_write(s, date, 1, c->r[0]);
    return 1;
}

static int bup_date_set(Saturn *s)
{
    SaturnCpu *c = &s->sh->cpu;
    static const unsigned start[] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };
    const uint32_t date = c->r[4];
    if (!bup_wram(date, 5, 1)) return 0;
    const unsigned year = saturn_bus_read(s, date, 1);
    const unsigned month = saturn_bus_read(s, date + 1, 1);
    const unsigned day = saturn_bus_read(s, date + 2, 1);
    const unsigned hour = saturn_bus_read(s, date + 3, 1);
    const unsigned minute = saturn_bus_read(s, date + 4, 1);
    if (!month || month > 12) return 0;
    unsigned days = year * 365 + (year + 3) / 4 + start[month - 1] + day - 1;
    if (!(year % 4) && month > 2) days++;
    c->r[0] = (days * 24 + hour) * 60 + minute;
    return 1;
}

static int bup_storage(Saturn *s, unsigned function)
{
    SaturnCpu *c = &s->sh->cpu;
    if (getenv("DEEPEEL_SAT_BUPLOG"))
        fprintf(stderr, "bup f=%u r4=%08x r5=%08x r6=%08x r7=%08x sp=%08x ret=%08x\n",
                function, c->r[4], c->r[5], c->r[6], c->r[7], c->r[15], c->r[0]);
    if (function == 9) return bup_date_get(s);
    if (function == 10) return bup_date_set(s);
    if (c->r[4] != 0) {   /* cartridge and serial devices: none plugged in here */
        if (!function) return 0;
        c->r[0] = 1;   /* BUP_NON, "not connected": 8 would say the medium is broken (Sega Rally reports it) */
        return 1;
    }

    if (function == 2) { /* BUP_Format */
        for (unsigned i = 0; i < BUP_BLOCKS * BUP_BLOCK_SIZE; i++)
            saturn_bus_write(s, BUP_RAM + i * 2u + 1u, 1, i < BUP_BLOCK_SIZE ? bup_header_byte(i) : 0);
        c->r[0] = 0;
        return 1;
    }
    if (function == 1) { c->r[0] = 0; return 1; }
    if (function < 3 || function > 8) return 0;
    for (unsigned i = 0; i < BUP_BLOCK_SIZE; i++)
        if (saturn_bus_read(s, BUP_RAM + i * 2u + 1u, 1) != bup_header_byte(i)) { c->r[0] = 2; return 1; }
    return bup_files(s, function);
}

static int bup_hle_init(Saturn *s)
{
    SaturnCpu *c = &s->sh->cpu;
    const uint32_t library = c->r[4], work = c->r[5], config = c->r[6];
    if (!bup_wram(library, 0x4000, 4) || !bup_wram(work, 0x2000, 4) || !bup_wram(config, 12, 2))
        return 0;
    saturn_bus_write(s, BUP_TABLE_PTR, 4, work);
    saturn_bus_write(s, work, 4, library);
    for (unsigned i = 1; i < 12; i++)
        saturn_bus_write(s, work + i * 4u, 4, 0x0007d700u + i * 2u);
    /* BupConfig: unit ID and partition count as two 16-bit fields. */
    saturn_bus_write(s, config, 2, 1);
    saturn_bus_write(s, config + 2, 2, 1);
    saturn_bus_write(s, config + 4, 2, 0);
    saturn_bus_write(s, config + 6, 2, 0);
    saturn_bus_write(s, config + 8, 2, 0);
    saturn_bus_write(s, config + 10, 2, 0);
    c->r[0] = 0;
    return 1;
}

int saturn_hle_per_init(Saturn *s, SaturnHle *h)
{
    (void)h;
    if (!bup_hle_init(s)) {
        s->sh->cpu.r[0] = 8; /* invalid buffer, reported rather than left as an unmapped fetch */
    }
    return HLE_RETURN_NORMAL;
}

int saturn_hle_per_entry(Saturn *s, SaturnHle *h)
{
    (void)h;
    s->sh->cpu.r[0] = 0;
    return HLE_RETURN_NORMAL;
}

int saturn_hle_bup_entry(Saturn *s, SaturnHle *h)
{
    const uint32_t pc = h->current_pc;
    if (pc < 0x0007d700u || pc >= 0x0007d730u) {
        s->sh->cpu.r[0] = 8;
        return HLE_RETURN_NORMAL;
    }
    const uint32_t entry = pc - 0x0007d700u;
    if ((entry & 1u) || entry >= 24u) {
        s->sh->cpu.r[0] = 8;
        return HLE_RETURN_NORMAL;
    }
    const unsigned function = entry / 2u;
    if (!bup_storage(s, function)) {
        /* Invalid arguments or unsupported partition: return the public error code. */
        if (function == 9 || function == 10) s->sh->cpu.r[0] = 0;
        else s->sh->cpu.r[0] = 8;
    }
    return HLE_RETURN_NORMAL;
}
