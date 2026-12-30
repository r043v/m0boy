#include "arm920t.h"

#include <string.h>

#define N UINT32_C(0x80000000)
#define Z UINT32_C(0x40000000)
#define C UINT32_C(0x20000000)
#define V UINT32_C(0x10000000)
enum { T = 32, F = 64, I = 128, USER = 16, FIQ = 17, IRQ = 18,
       SVC = 19, ABT = 23, UND = 27, SYS = 31 };
enum { BUFFERABLE = 4, CACHEABLE = 8, PAGE_MAPPING = 16 };

static uint32_t swapped(uint32_t x, unsigned width)
{
    if (width == 1) return x;
    if (width == 2) return ((x & 255) << 8) | ((x >> 8) & 255);
    return (x << 24) | ((x & 0xff00) << 8) | ((x >> 8) & 0xff00) | (x >> 24);
}

/* No program seen runs big endian: only the test belongs in every access. */
static inline uint32_t endian(const Arm920t *cpu, uint32_t x, unsigned width)
{
    return __builtin_expect(cpu->control & 128, 0) ? swapped(x, width) : x;
}

static uint32_t modified_address(const Arm920t *cpu, uint32_t va)
{
    return va < 0x02000000 ? va | cpu->pid : va;
}

static void drain(Arm920t *cpu);

static bool read_descriptor(Arm920t *cpu, uint32_t address, uint32_t *descriptor)
{
    S3c2400Access entry = s3c2400_bus_read(cpu->config.bus, S3C2400_PAGE_TABLE_LOAD,
                                           address, 4);
    if (!entry.accepted) return false;
    *descriptor = endian(cpu, entry.value, 4);
    return true;
}

static unsigned walk(Arm920t *cpu, uint32_t mva, Arm920tTlbEntry *mapping,
                     unsigned *domain)
{
    drain(cpu);
    uint32_t desc, mask;
    unsigned ap;
    if (!read_descriptor(cpu, cpu->ttbr | ((mva >> 20) * 4), &desc)) return 12;
    unsigned first = desc & 3;
    if (!first) return 5;
    *domain = (desc >> 5) & 15;
    if (first == 2) {
        mask = 0xfffff;
        ap = (desc >> 10) & 3;
    } else {
        bool fine = first == 3;
        uint32_t table = desc & (fine ? 0xfffff000u : 0xfffffc00u);
        unsigned index = (mva & 0xfffff) >> (fine ? 10 : 12);
        if (!read_descriptor(cpu, table + index * 4, &desc)) return 14;
        switch (desc & 3) {
        case 1: mask = 0xffff; break;
        case 2: mask = 0xfff; break;
        case 3:
            if (!fine) return 7;
            mask = 0x3ff;
            break;
        default: return 7;
        }
        ap = (desc >> 4) & (mask == 0x3ff ? 3 : 255);
    }
    /* Commit only after both descriptor reads and validation succeed. */
    *mapping = (Arm920tTlbEntry){
        .virtual_base = mva & ~mask, .physical_base = desc & ~mask,
        .offset_mask = mask, .domain = *domain, .permissions = ap,
        .attributes = (desc & (BUFFERABLE | CACHEABLE)) | (first == 2 ? 0 : PAGE_MAPPING)
    };
    return 0;
}

static unsigned check_permissions(const Arm920t *cpu, const Arm920tTlbEntry *mapping,
                                  uint32_t mva, bool write, bool user)
{
    bool page = mapping->attributes & PAGE_MAPPING;
    unsigned access = (cpu->domains >> (mapping->domain * 2)) & 3;
    if (access == 3) return 0;
    if (access != 1) return page ? 11 : 9;

    unsigned ap = mapping->permissions;
    /* Large and small pages carry four AP pairs, even on a TLB hit. */
    if (mapping->offset_mask == 0xffff) ap >>= 2 * ((mva >> 14) & 3);
    if (mapping->offset_mask == 0xfff) ap >>= 2 * ((mva >> 10) & 3);
    switch (ap & 3) {
    case 0:
        if (!write && ((cpu->control & 0x300) == 0x200 ||
                       (!user && (cpu->control & 0x300) == 0x100))) return 0;
        break;
    case 1: if (!user) return 0; break;
    case 2: if (!user || !write) return 0; break;
    case 3: return 0;
    }
    return page ? 15 : 13;
}

static bool tlb_match(const Arm920tTlbEntry *entry, uint32_t mva)
{
    return entry->offset_mask && (mva & ~entry->offset_mask) == entry->virtual_base;
}

static GP32_HOT unsigned translate(Arm920t *cpu, uint32_t va, bool write, bool user,
                          bool fetch, uint32_t *pa, unsigned *domain, unsigned *attributes)
{
    uint32_t mva = modified_address(cpu, va);
    *domain = 0;
    *pa = mva;
    *attributes = fetch ? CACHEABLE : 0;
    if (!(cpu->control & 1)) return 0;
    unsigned port = fetch ? 0 : 1;
    Arm920tTlbEntry *entries = cpu->tlb[port];
    uint8_t *hint = &cpu->tlb_hint[port][(mva >> 12) & 255];
    unsigned slot = *hint;
    if (!tlb_match(&entries[slot], mva))
        for (slot = 0; slot < 64 && !tlb_match(&entries[slot], mva); ++slot) {}
    if (slot == 64) {
        slot = cpu->victim[port];
        unsigned fault = walk(cpu, mva, &entries[slot], domain);
        if (fault) return fault;
        ++cpu->tlb_generation;
        entries[slot].preserved = cpu->tlb_preserve[port];
        cpu->victim[port] = slot == 63 ? cpu->tlb_base[port] : slot + 1;
    }
    *hint = (uint8_t)slot;
    const Arm920tTlbEntry *mapping = &entries[slot];
    *domain = mapping->domain;
    *attributes = mapping->attributes;
    *pa = mapping->physical_base | (mva & mapping->offset_mask);
    return check_permissions(cpu, mapping, mva, write, user);
}

static void drain_oldest(Arm920t *cpu)
{
    Arm920tBufferedWrite *entry = &cpu->writes[cpu->write_head];
    s3c2400_bus_write(cpu->config.bus, entry->kind, entry->physical,
                     entry->width, entry->value);
    cpu->write_head = (cpu->write_head + 1) % 16;
    --cpu->write_count;
}

static inline void drain_word(Arm920t *cpu)
{
    if (__builtin_expect(cpu->write_count, 0)) drain_oldest(cpu);
}

static void drain(Arm920t *cpu)
{
    while (cpu->write_count) drain_word(cpu);
}

static void enqueue(Arm920t *cpu, S3c2400AccessKind kind, uint32_t physical,
                    unsigned width, uint32_t value)
{
    ++cpu->effects;
    if (cpu->write_count == 16) drain_word(cpu);
    unsigned tail = (cpu->write_head + cpu->write_count) % 16;
    cpu->writes[tail] = (Arm920tBufferedWrite){physical, value, width, kind};
    ++cpu->write_count;
}

static Arm920tCacheLine *cache_lookup(Arm920t *cpu, unsigned port, uint32_t mva)
{
    unsigned segment = (mva >> 5) & 7;
    /* Stores do not allocate. Repeated stores to an absent line stay
       misses until a fill installs that exact tag. */
    uint32_t key = (mva & ~31u) + 1;
    if (port && cpu->data_miss == key) return NULL;
    Arm920tCacheLine *set = cpu->cache[port].lines[segment];
    uint8_t *hint = &cpu->way_hint[port][(mva >> 5) & 1023];
    Arm920tCacheLine *last = &set[*hint];
    /* A line is filled only on a miss, so a tag has at most one way. */
    if (last->valid && last->tag == (mva & ~31u)) return last;
    for (unsigned way = 0; way < 64; ++way)
        if (set[way].valid && set[way].tag == (mva & ~31u)) {
            *hint = (uint8_t)way;
            return &set[way];
        }
    if (port) cpu->data_miss = key;
    return NULL;
}

static void cache_clean(Arm920t *cpu, Arm920tCacheLine *line)
{
    for (unsigned i = 0; i < 8; ++i)
        if (line->dirty & (1u << (i / 4)))
            enqueue(cpu, S3C2400_CACHE_WRITEBACK, line->physical + 4 * i, 4, line->words[i]);
    line->dirty = 0;
}

static Arm920tCacheLine *cache_fill(Arm920t *cpu, unsigned port, uint32_t mva,
                                   uint32_t physical)
{
    Arm920tCache *cache = &cpu->cache[port];
    unsigned segment = (mva >> 5) & 7, way = cache->victim[segment];
    Arm920tCacheLine *line = &cache->lines[segment][way];
    Arm920tCacheLine incoming = {.tag = mva & ~31u, .physical = physical & ~31u, .valid = true};
    S3c2400AccessKind kind = port ? S3C2400_DCACHE_FILL : S3C2400_ICACHE_FILL;
    if (!port) ++cpu->effects;
    /* Write back the victim before issuing the external line read. */
    if (line->valid) cache_clean(cpu, line);
    drain(cpu);
    if (!s3c2400_bus_line(cpu->config.bus, incoming.physical, incoming.words))
        for (unsigned i = 0; i < 8; ++i) {
            S3c2400Access access = s3c2400_bus_read(cpu->config.bus, kind,
                                                    incoming.physical + 4 * i, 4);
            if (!access.accepted) return NULL;
            incoming.words[i] = access.value;
        }
    *line = incoming;
    cpu->way_hint[port][(mva >> 5) & 1023] = (uint8_t)way;
    if (port && cpu->data_miss == incoming.tag + 1) cpu->data_miss = 0;
    if (cpu->control & (1u << 14)) {
        cache->victim[segment] = way == 63 ? cache->base : way + 1;
    } else {
        uint32_t random = cpu->replacement_random;
        random ^= random << 13;
        random ^= random >> 17;
        random ^= random << 5;
        cpu->replacement_random = random;
        /* All 64 ways, or a power of two of them, need no division. */
        uint32_t ways = 64 - cache->base;
        uint64_t way_offset = random & (ways - 1);
        if (ways & (ways - 1))
            arm920t_divide(random, ways, &way_offset);
        cache->victim[segment] = cache->base + (uint32_t)way_offset;
    }
    return line;
}

/* Mix the section into data indices so RAM and peripheral pages at the
   same offset can stay resident together in a polling loop. */
static inline unsigned read_slot(unsigned port, uint32_t mva)
{
    return ((mva >> 10) ^ (port ? mva >> 20 : 0)) & 63;
}

static bool memory_full(Arm920t *cpu, S3c2400AccessKind kind, uint32_t va,
                   unsigned width, bool user, bool swap, uint32_t *data, uint32_t *physical)
{
    bool write = kind == S3C2400_STORE, fetch = kind == S3C2400_FETCH;
    unsigned fault, domain = 0, attributes;
    uint32_t aligned = va & ~(width - 1), mva = modified_address(cpu, aligned);
    if (!fetch && (cpu->control & 2) && va != aligned) fault = 1;
    else fault = translate(cpu, aligned, write, user || (cpu->cpsr & 31) == USER,
                           fetch, physical, &domain, &attributes);
    if (fault) goto abort;
    unsigned port = fetch ? 0 : 1;
    bool enabled = fetch ? (cpu->control & 0x1000) != 0 : (cpu->control & 5) == 5;
    bool cacheable = enabled && (attributes & CACHEABLE);
    Arm920tCacheLine *line = (cacheable || (enabled && write)) ? cache_lookup(cpu, port, mva) : NULL;
    bool hit = line != NULL;
    if (!line && cacheable && !write) {
        line = cache_fill(cpu, port, mva, *physical);
        if (!line) goto external_abort;
    }
    bool buffered = false;
    uint32_t raw = write ? endian(cpu, *data, width) : 0;
    uint32_t mask = UINT32_MAX >> (32 - 8 * width);
    if (line) {
        unsigned index = (mva >> 2) & 7, shift = (mva & 3) * 8;
        if (write) {
            line->words[index] = (line->words[index] & ~(mask << shift)) | ((raw & mask) << shift);
            if (cacheable && (attributes & BUFFERABLE)) line->dirty |= 1u << (index / 4);
        } else raw = (line->words[index] >> shift) & mask;
    }
    if (write)
        buffered = (cacheable || (!swap && (attributes & BUFFERABLE))) &&
                   !(line && cacheable && (attributes & BUFFERABLE));
    if (buffered) {
        enqueue(cpu, kind, *physical, width, raw & mask);
    } else if (!line || (write && !cacheable)) {
        drain(cpu);
        S3c2400Access access = write
            ? s3c2400_bus_write(cpu->config.bus, kind, *physical, width, raw)
            : s3c2400_bus_read(cpu->config.bus, kind, *physical, width);
        if (!access.accepted) goto external_abort;
        if (!write) raw = access.value;
    }
    if (!write && (cacheable || !fetch)) {
        uint32_t page = mva & ~0x3ffu;
        cpu->read_pages[port][read_slot(port, mva)] = (Arm920tReadPage){
            page, *physical & ~0x3ffu, cpu->control, cpu->domains, cpu->tlb_generation,
            user || (cpu->cpsr & 31) == USER, !cacheable};
    }
    if (!write) *data = endian(cpu, raw, width);
    if (M0_OBSERVER(cpu->config.access)) {
        Arm920tAccess event = {kind, va, *physical, *data & mask, width, hit, buffered};
        cpu->config.access(cpu->config.context, &event);
    }
    return true;

external_abort:
    fault = (attributes & PAGE_MAPPING) ? 10 : 8;
abort:
    if (fetch) cpu->ifsr = fault | (domain << 4);
    else {
        cpu->dfsr = fault | (domain << 4);
        cpu->far = modified_address(cpu, va);
    }
    return false;
}

/* A load whose translation is known to be allowed and uncached. Refused, it
   takes the complete path, which reports the abort. */
static GP32_HOT bool read_uncached(Arm920t *cpu, uint32_t physical, unsigned width,
                                   uint32_t *data)
{
    drain(cpu);
    S3c2400Access access = s3c2400_bus_read(cpu->config.bus, S3C2400_LOAD, physical, width);
    if (access.accepted) *data = endian(cpu, access.value, width);
    return access.accepted;
}

/* Specialize the direct SDRAM path for each access width and kind in
   translated port code, without duplicating the cache lookup there. */
#if defined(M0_ARM_PORT) && defined(M0_GP32_AOT) && defined(__GNUC__)
#define GP32_DIRECT_ACCESS inline __attribute__((always_inline))
#define GP32_CACHE_LOOKUP __attribute__((noinline))
#else
#define GP32_DIRECT_ACCESS inline
#define GP32_CACHE_LOOKUP inline
#endif

static GP32_CACHE_LOOKUP bool memory_cached(Arm920t *cpu, S3c2400AccessKind kind, uint32_t va,
                          unsigned width, bool user, bool swap, uint32_t *data,
                          uint32_t *physical)
{
    bool fetch = kind == S3C2400_FETCH;
    /* A cache hit on a page already read under the same permissions has no
       side effect to reproduce. */
    if (kind != S3C2400_STORE && !user && !swap && !M0_OBSERVER(cpu->config.access) &&
        (fetch || va == (va & ~(uint32_t)(width - 1)) || !(cpu->control & 2))) {
        uint32_t mva = modified_address(cpu, va & ~(uint32_t)(width - 1));
        unsigned port = fetch ? 0 : 1;
        const Arm920tReadPage *page = &cpu->read_pages[port][read_slot(port, mva)];
        if (page->page == (mva & ~0x3ffu) && page->generation == cpu->tlb_generation &&
            page->control == cpu->control && page->domains == cpu->domains &&
            page->user == ((cpu->cpsr & 31) == USER)) {
            if (page->uncached) {
                *physical = page->physical | (mva & 0x3ffu);
                return !fetch && read_uncached(cpu, *physical, width, data);
            }
            const Arm920tCacheLine *line = &cpu->cache[port]
                .lines[(mva >> 5) & 7][cpu->way_hint[port][(mva >> 5) & 1023]];
            if (line->valid && line->tag == (mva & ~31u)) {
                uint32_t raw = line->words[(mva >> 2) & 7] >> ((mva & 3) * 8);
                *physical = page->physical | (mva & 0x3ffu);
                *data = endian(cpu, raw & (UINT32_MAX >> (32 - 8 * width)), width);
                return true;
            }
        }
    }
    return false;
}

static GP32_DIRECT_ACCESS bool memory_fast(Arm920t *cpu, S3c2400AccessKind kind, uint32_t va,
                          unsigned width, bool user, bool swap, uint32_t *data,
                          uint32_t *physical)
{
#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    bool fetch = kind == S3C2400_FETCH;
    const S3c2400Bus *bus = cpu->config.bus;
    uint32_t aligned = va & ~(uint32_t)(width - 1);
    uint32_t offset = aligned - S3C2400_SDRAM_BASE;
    uint32_t cache_bits = fetch ? 0x1001u : 0x0001u;
    if (!(cpu->control & cache_bits) && offset < S3C2400_BANK_SIZE &&
        (size_t)offset + width <= bus->ram_size && !cpu->write_count &&
        !M0_OBSERVER(cpu->config.access) && !M0_OBSERVER(bus->hooks.access) && bus->ram &&
        (fetch || va == aligned || !(cpu->control & 2))) {
        uint8_t *memory = GP32_RAM(bus->ram, offset);
        *physical = aligned;
        if (kind == S3C2400_STORE) {
            gp32_store(memory, endian(cpu, *data, width) & (UINT32_MAX >> (32 - 8 * width)), width);
        } else {
            *data = endian(cpu, gp32_load(memory, width), width);
        }
        return true;
    }
#endif
    return memory_cached(cpu, kind, va, width, user, swap, data, physical);
}

static GP32_DIRECT_ACCESS bool memory(Arm920t *cpu, S3c2400AccessKind kind, uint32_t va,
                          unsigned width, bool user, bool swap, uint32_t *data,
                          uint32_t *physical)
{
    return memory_fast(cpu, kind, va, width, user, swap, data, physical) ||
           memory_full(cpu, kind, va, width, user, swap, data, physical);
}

#undef GP32_DIRECT_ACCESS
#undef GP32_CACHE_LOOKUP

static bool cache_operation(Arm920t *cpu, unsigned crm, unsigned op, uint32_t value)
{
    if (op == 4 && (crm == 0 || crm == 10)) {
        drain(cpu);
        if (crm == 0) cpu->waiting = true;
        return true;
    }
    if (crm == 13 && op == 1) {
        uint32_t physical;
        unsigned domain, attributes;
        if (!translate(cpu, value, false, false, true, &physical, &domain, &attributes) &&
            (attributes & CACHEABLE) && !cache_lookup(cpu, 0, value))
            cache_fill(cpu, 0, value, physical);
        return true;
    }
    if (op == 0 && crm >= 5 && crm <= 7) {
        for (unsigned port = 0; port < 2; ++port) {
            if (crm != 7 && crm != 5 + port) continue;
            for (unsigned segment = 0; segment < 8; ++segment)
                for (unsigned way = 0; way < 64; ++way)
                    cpu->cache[port].lines[segment][way].valid = false;
        }
        return true;
    }
    bool clean = crm == 10 || crm == 14;
    if (!(clean || crm == 5 || crm == 6) || (op != 1 && !(clean && op == 2)))
        return false;
    Arm920tCache *cache = &cpu->cache[crm == 5 ? 0 : 1];
    Arm920tCacheLine *line = op == 1 ? cache_lookup(cpu, crm == 5 ? 0 : 1, value)
                                  : &cache->lines[(value >> 5) & 7][value >> 26];
    if (line && line->valid) {
        if (clean) cache_clean(cpu, line);
        if (crm != 10) line->valid = false;
    }
    return true;
}

static bool cp15(Arm920t *cpu, uint32_t ins)
{
    if ((cpu->cpsr & 31) == USER || ((ins >> 8) & 15) != 15 ||
        ((ins >> 21) & 7)) return false;
    unsigned crn = (ins >> 16) & 15, crm = ins & 15, op = (ins >> 5) & 7;
    unsigned rd = (ins >> 12) & 15;
    bool read = (ins & (1u << 20)) != 0;
    ++cpu->effects;
    uint32_t value = 0, mask = ~0u, *reg = NULL;
    switch (crn) {
    case 0:
        if (!read || crm || op > 1) return false;
        value = op ? 0x0d172172 : 0x41129200;
        break;
    case 1: reg = &cpu->control; mask = 0xc0007387; break;
    case 2: reg = &cpu->ttbr; mask = 0xffffc000; break;
    case 3: reg = &cpu->domains; break;
    case 5:
        if (op > 1) return false;
        reg = op ? &cpu->ifsr : &cpu->dfsr;
        mask = 255;
        break;
    case 6: reg = &cpu->far; break;
    case 7:
        return !read && rd != 15 && cache_operation(cpu, crm, op, cpu->r[rd]);
    case 8:
        if (read || rd == 15 || crm < 5 || crm > 7 || op > 1 || (crm == 7 && op))
            return false;
        ++cpu->tlb_generation;
        for (unsigned port = 0; port < 2; ++port) {
            if (crm != 7 && crm != 5 + port) continue;
            for (unsigned slot = 0; slot < 64; ++slot) {
                Arm920tTlbEntry *entry = &cpu->tlb[port][slot];
                if (op ? tlb_match(entry, cpu->r[rd]) : !entry->preserved)
                    entry->offset_mask = 0;
            }
        }
        return true;
    case 9: case 10: {
        if (crm || op > 1 || (!read && rd == 15)) return false;
        unsigned port = op ? 0 : 1;
        if (crn == 9) {
            Arm920tCache *cache = &cpu->cache[port];
            if (read) value = (uint32_t)cache->base << 26;
            else {
                cache->base = cpu->r[rd] >> 26;
                memset(cache->victim, cache->base, sizeof cache->victim);
            }
        } else if (read) {
            value = (cpu->tlb_base[port] << 26) | (cpu->victim[port] << 20) |
                    cpu->tlb_preserve[port];
        } else {
            cpu->tlb_base[port] = cpu->r[rd] >> 26;
            cpu->victim[port] = (cpu->r[rd] >> 20) & 63;
            cpu->tlb_preserve[port] = (cpu->r[rd] & 1) != 0;
        }
        if (!read) return true;
        break;
    }
    case 13: reg = &cpu->pid; mask = 0xfe000000; break;
    default: return false;
    }
    if (crm || (op && crn != 0 && crn != 5 && crn != 9 && crn != 10)) return false;
    if (read) {
        if (reg) value = *reg;
        if (rd == 15) cpu->cpsr = (cpu->cpsr & 0x0fffffff) | (value & 0xf0000000);
        else cpu->r[rd] = value;
    } else {
        if (rd == 15 || !reg) return false;
        *reg = (cpu->r[rd] & mask) | (crn == 1 ? 0x78 : 0);
    }
    return true;
}

#include "arm920t_v4t.inc"
