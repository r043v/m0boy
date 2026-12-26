/* The bus accessors against the byte-wise semantics they replace.
 *  - saturn_peek over the whole 27-bit space and saturn_poke over every mapped megabyte, against the region ladder
 *    written out below;
 *  - saturn_peek_wide / saturn_poke_wide against the byte calls;
 *  - 8, 16 and 32-bit accesses at any alignment through the fast paths (no observer) against the byte path (an
 *    observer set), in two machines that must stay identical.
 * Built twice: as the port (port_read_slow / port_write_slow) and as the interpreter (read_bus / write_bus).
 * `saturn_bus_port_test bench` runs a fixed mix of device accesses, to be counted with `perf stat -e instructions`. */
#ifdef SATURN_PORT
#include "saturn_port.h"
#include "saturn_devices.h"
#define BUS_READ(s, a, w) port_read_slow(s, a, w)
#define BUS_WRITE(s, a, w, v) port_write_slow(s, a, w, v)
#else
#include "sh2.c"
#define BUS_READ(s, a, w) read_bus(s, a, w)
#define BUS_WRITE(s, a, w, v) write_bus(s, a, w, v)
#endif
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t seed = 12345;
static uint32_t rnd(void) { seed ^= seed << 13; seed ^= seed >> 17; return seed ^= seed << 5; }

static uint8_t rom[0x80000];
static unsigned failures;
#define FAIL(...) do { if (failures++ < 20) printf(__VA_ARGS__); } while (0)

static Saturn *machine(int bus_cache, int cart)
{
    Saturn *s = calloc(1, sizeof *s);
    if (!s) exit(2);
    s->bios = rom; s->bios_size = sizeof rom;
    s->cart_ram_enabled = (uint8_t)cart;
    saturn_reset(s, 0x06004000u, 0x06002000u);
    s->bus_cache = bus_cache;
    return s;
}

/* The dump offset of the byte a bus address reaches, 0 when no region answers. */
static size_t reference_offset(const Saturn *s, uint32_t a)
{
#define REGION(base, member) if (a - (base) < sizeof(((SaturnStateDump *)0)->member)) return offsetof(SaturnStateDump, member) + (a - (base))
    if (a - SATURN_WRAM_L < SATURN_WRAM_SIZE) return offsetof(SaturnStateDump, wram) + (a - SATURN_WRAM_L);
    if (a - SATURN_WRAM_H < SATURN_WRAM_SIZE) return offsetof(SaturnStateDump, wram) + SATURN_WRAM_SIZE + (a - SATURN_WRAM_H);
    if (s->cart_ram_enabled) { REGION(SATURN_CART_RAM_BASE, cart_ram); }
    REGION(0x00000000u, bios);
    REGION(SATURN_BIOS_VECTOR_DEFAULTS, bios_default_vectors);
    REGION(SATURN_SMPC, smpc);
    REGION(0x00180000u, backup);
    if (a - 0x05890000u < sizeof(((SaturnStateDump *)0)->cd)) return offsetof(SaturnStateDump, cd) + (a - 0x05890000u);
    REGION(0x05a00000u, sound);
    REGION(0x05b00000u, scsp);
    REGION(SATURN_VDP1, vdp1);
    REGION(SATURN_VDP1_REGS, vdp1_regs);
    REGION(SATURN_VDP2, vdp2);
    REGION(0x05f00000u, cram);
    REGION(0x05f80000u, vdp2_regs);
    REGION(0x05fe0000u, scu);
    REGION(SATURN_ONCHIP_BASE, onchip);
#undef REGION
    return 0;
}

static uint8_t reference_peek(const Saturn *s, const SaturnStateDump *d, uint32_t addr)
{
    const uint32_t a = saturn_bus_address(addr);
    const uint8_t *bytes = (const uint8_t *)d;
    if (a - SATURN_WRAM_H >= SATURN_WRAM_SIZE && a - SATURN_WRAM_L >= SATURN_WRAM_SIZE) {
        if (a < s->bios_size) return s->bios[a];
        if (a - SATURN_VDP1_FB < 2u * 0x40000u) return d->framebuffer[d->vdp1_draw_fb][(a - SATURN_VDP1_FB) & 0x3ffffu];
    }
    const size_t offset = reference_offset(s, a);
    if (s->cart_ram_enabled && a == 0x04ffffffu) return 0x5c;
    if (!offset) return a - 0x02000000u < 0x03000000u || a - 0x05800000u < 0x00100000u ? 0xff : 0;
    return bytes[offset];
}

static void reference_poke(const Saturn *s, SaturnStateDump *d, uint32_t addr, uint8_t value)
{
    const uint32_t a = saturn_bus_address(addr);
    uint8_t *bytes = (uint8_t *)d;
    if (a - SATURN_WRAM_H >= SATURN_WRAM_SIZE && a - SATURN_WRAM_L >= SATURN_WRAM_SIZE) {
        if (a < s->bios_size) return;
        if (a - SATURN_VDP1_FB < 2u * 0x40000u) { d->framebuffer[d->vdp1_draw_fb][(a - SATURN_VDP1_FB) & 0x3ffffu] = value; return; }
    }
    const size_t offset = reference_offset(s, a);
    if (!offset) return;
    const size_t reg = offset - offsetof(SaturnStateDump, vdp2_regs);
    if (reg - 4 < 2 || reg - 8 < 4) return;
    bytes[offset] = value;
    const size_t cram = offset - offsetof(SaturnStateDump, cram);
    if (cram < sizeof d->cram && !(d->vdp2_regs[0x0e] & 0x30)) d->cram[cram ^ 0x800] = value;
}

static void same_state(const SaturnStateDump *x, const SaturnStateDump *y, const char *what)
{
    if (!memcmp(x, y, sizeof *x)) return;
    size_t i = 0;
    while (((const uint8_t *)x)[i] == ((const uint8_t *)y)[i]) i++;
    FAIL("%s: states differ at dump offset %zx: %02x / %02x\n", what, i, ((const uint8_t *)x)[i], ((const uint8_t *)y)[i]);
}

static void bytes_test(SaturnStateDump *ref, SaturnStateDump *got)
{
    for (int cart = 0; cart < 2; cart++) {
        Saturn *s = machine(0, cart);
        uint8_t *st = (uint8_t *)&s->state;   /* every region gets bytes of its own */
        for (size_t i = offsetof(SaturnState, cdb); i < sizeof s->state; i++) st[i] = (uint8_t)rnd();
        for (size_t i = 0; i < sizeof s->state.wram; i++) s->state.wram[i] = (uint8_t)rnd();
        for (size_t i = 0; i < sizeof s->state.bios; i++) s->state.bios[i] = (uint8_t)rnd();
        s->state.vdp1_draw_fb &= 1;
        saturn_state_dump(s, ref);
        for (uint32_t a = 0; a < 0x08000000u; a++)
            if (saturn_peek(s, a) != reference_peek(s, ref, a)) FAIL("peek %08x cart %d\n", a, cart);
        for (uint32_t a = 0; a < 0x08000000u; a += 251) {
            if (saturn_peek(s, a | 0x20000000u) != reference_peek(s, ref, a)) FAIL("peek mirror %08x\n", a);
            if (saturn_peek(s, a | 0x40000000u) != reference_peek(s, ref, a | 0x40000000u)) FAIL("peek window %08x\n", a);
        }
        /* every megabyte that holds a region, one byte in three past the work RAM, the whole register pages */
        static const uint32_t areas[] = { 0x00000000u, 0x00100000u, 0x00200000u, 0x02400000u, 0x02700000u, 0x04f00000u,
            0x05800000u, 0x05a00000u, 0x05b00000u, 0x05c00000u, 0x05d00000u, 0x05e00000u, 0x05f00000u, 0x06000000u };
        for (unsigned mode = 0; mode < 2; mode++) {
            s->state.vdp2_regs[0x0e] = ref->vdp2_regs[0x0e] = mode ? 0x10 : 0;
            for (unsigned k = 0; k < sizeof areas / sizeof *areas; k++)
                for (uint32_t i = 0; i < 0x100000u; i += 1u + (rnd() & 3u)) {
                    const uint32_t a = areas[k] + i;
                    const uint8_t v = (uint8_t)rnd();
                    if (a == 0x05f8000eu) continue;
                    saturn_poke(s, a, v);
                    reference_poke(s, ref, a, v);
                }
            saturn_state_dump(s, got);
            same_state(got, ref, "poke");
        }
        free(s);
    }
}

/* saturn_peek_wide and saturn_poke_wide against the byte calls, at every address of every region they take (and past
 * its ends), for each width; with the VBlank view off and collecting, CRAM in both bank modes. */
static void direct_test(SaturnStateDump *x, SaturnStateDump *y)
{
    static const struct { uint32_t base, size; } area[] = {
        { SATURN_SMPC, 0x80 }, { SATURN_CD_REGS, 0x40 }, { 0x05a00000u, 0x80000 }, { 0x05b00000u, 0x1000 },
        { SATURN_VDP1, 0x80000 }, { SATURN_VDP1_REGS, 0x20 }, { SATURN_VDP2, 0x80000 }, { 0x05f00000u, 0x1000 },
        { 0x05f80000u, 0x200 }, { SATURN_SCU, 0x100 },
    };
    Saturn *a = machine(0, 0), *b = machine(0, 0);
    for (unsigned mode = 0; mode < 4; mode++) {
        a->view.collecting = b->view.collecting = mode & 1;
        a->state.vdp2_regs[0x0e] = b->state.vdp2_regs[0x0e] = mode & 2 ? 0x10 : 0;
        for (unsigned k = 0; k < sizeof area / sizeof *area; k++) {
            unsigned taken = 0;
            for (unsigned width = 1; width <= 4; width *= 2)
                for (uint32_t at = 0; at < area[k].size + 8; at++) {
                    const uint32_t addr = area[k].base - 4 + at;
                    const uint32_t value = rnd() & (at & 16 ? 0xffffffffu : 0x01010101u);
                    if (area[k].base == 0x05f80000u && addr + width > 0x05f8000eu && addr <= 0x05f8000eu) continue;
                    a->view.count = b->view.count = 0;
                    const int wide = saturn_poke_wide(a, addr, width, value);
                    for (unsigned i = 0; i < width; i++) {
                        if (!wide) saturn_poke(a, addr + i, (uint8_t)(value >> 8 * (width - 1 - i)));
                        saturn_poke(b, addr + i, (uint8_t)(value >> 8 * (width - 1 - i)));
                    }
                    taken += wide != 0;
                    /* the log holds the same bytes, in the same order */
                    if (a->view.count != b->view.count || memcmp(a->view.offset, b->view.offset, a->view.count * sizeof *a->view.offset) ||
                        memcmp(a->view.old, b->view.old, a->view.count)) FAIL("view log %08x width %u\n", addr, width);
                    uint32_t v = 0, bytes = 0;
                    if (saturn_peek_wide(a, addr, width, &v)) {
                        for (unsigned i = 0; i < width; i++) bytes = bytes << 8 | saturn_peek(b, addr + i);
                        if (v != bytes) FAIL("peek_wide %08x width %u: %08x / %08x\n", addr, width, v, bytes);
                    }
                }
            if (!taken) FAIL("no direct store at %08x\n", area[k].base);
        }
        saturn_state_dump(a, x); saturn_state_dump(b, y);
        same_state(x, y, "direct");
    }
    free(a); free(b);
}

static void observer(void *user, SaturnAccess access, uint32_t addr, uint8_t value) { (void)user; (void)access; (void)addr; (void)value; }

static uint32_t wide_address(void)
{
    static const struct { uint32_t base, size; } area[] = {
        { SATURN_VDP1, 0x80000 }, { SATURN_VDP2, 0x80000 }, { 0x05f00000u, 0x1000 }, { 0x05f80000u, 0x200 },
        { SATURN_VDP1_REGS, 0x20 }, { SATURN_SCU, 0x100 }, { SATURN_CD_REGS, 0x40 }, { SATURN_SMPC, 0x80 },
        { 0x05a00000u, 0x80000 }, { 0x05b00000u, 0x1000 }, { SATURN_VDP1_FB, 0x80000 }, { 0x00180000u, 0x10000 },
        { 0, 0x80 }, { SATURN_WRAM_L, 0x100000 }, { SATURN_WRAM_H, 0x100000 }, { 0x04fffff0u, 0x10 }, { 0x05fc0000u, 0x10 },
    };
    const unsigned k = rnd() % (sizeof area / sizeof *area);
    const uint32_t edge = area[k].size < 0x200 ? area[k].size : 0x200;
    const unsigned where = rnd() % 4;
    const uint32_t at = where == 0 ? area[k].base + area[k].size - 8 + rnd() % 16
                      : where == 1 ? area[k].base + rnd() % edge : area[k].base + rnd() % area[k].size;
    return at | (rnd() & 1u ? 0x20000000u : 0);
}

static void wide_test(SaturnStateDump *x, SaturnStateDump *y, int bus_cache)
{
    Saturn *a = machine(bus_cache, 0), *b = machine(bus_cache, 0);
    a->observe = observer;
    for (unsigned n = 0; n < 400000; n++) {
        if (n % 5000 == 0) {
            const int collect = n / 5000 & 1;
            a->view.collecting = b->view.collecting = collect;
            a->view.count = b->view.count = 0;
#ifdef SATURN_PORT
            a->port.left = b->port.left = a->port.quota = b->port.quota = 1 << 30;
#endif
        }
        uint32_t addr = wide_address();
        const unsigned width = 1u << rnd() % 3;
        if (rnd() % 8) addr &= ~(width - 1u);
        uint32_t value = rnd();
        if (rnd() & 1u) value &= 0x0f0f0f0fu;
        /* no transfer of the DMA engines and no drawing: they take long and are not what is compared here */
        const uint32_t p = saturn_bus_address(addr) & ~3u;
        if (p - SATURN_SCU < 0x60u || p - (SATURN_SCU + 0x80) < 0x10u) value = 0;
        a->state.vdp1_draw_fb &= 1; b->state.vdp1_draw_fb &= 1;
        if (rnd() % 3) {
            BUS_WRITE(a, addr, width, value);
            BUS_WRITE(b, addr, width, value);
        } else {
            const uint32_t va = BUS_READ(a, addr, width), vb = BUS_READ(b, addr, width);
            if (va != vb) FAIL("read %08x width %u: %08x / %08x (cache %d, step %u)\n", addr, width, va, vb, bus_cache, n);
        }
#ifdef SATURN_PORT
        if (a->port.left != b->port.left) FAIL("slice time %08x width %u step %u\n", addr, width, n);
#endif
        if (a->extra_cycles != b->extra_cycles) FAIL("time %08x width %u step %u\n", addr, width, n);
        if (a->view.count != b->view.count) FAIL("view log %08x width %u: %u / %u\n", addr, width, a->view.count, b->view.count);
        if (n % 5000 == 4999) {
            if (memcmp(a->view.offset, b->view.offset, a->view.count * sizeof *a->view.offset) || memcmp(a->view.old, b->view.old, a->view.count))
                FAIL("view log contents, step %u\n", n);
            saturn_state_dump(a, x); saturn_state_dump(b, y);
            same_state(x, y, "wide");
            if (failures) break;
        }
    }
    free(a); free(b);
}

#ifdef SATURN_PORT
/* The accesses of a game's frame that leave the work RAM, without what needs a device tick to make progress. */
static void bench(void)
{
    Saturn *s = machine(0, 0);
    uint32_t sum = 0;
    for (unsigned n = 0; n < 20000; n++) {
        const uint32_t i = n * 4u & 0xffcu;
        s->port.left = s->port.quota = 1 << 30;
        s->view.collecting = n >> 8 & 1;
        s->view.count = 0;
        BUS_WRITE(s, 0x25e00000u + i, 4, n * 0x01010101u);    /* VDP2 VRAM */
        BUS_WRITE(s, 0x25e10000u + i, 2, n);
        BUS_WRITE(s, 0x25f00000u + (i & 0x7fcu), 4, n);       /* CRAM */
        BUS_WRITE(s, 0x25f00000u + (i & 0x7feu), 2, n);
        BUS_WRITE(s, 0x25f80070u, 4, n);                      /* VDP2 registers */
        BUS_WRITE(s, 0x25f80020u, 2, n);
        sum += BUS_READ(s, 0x25f80004u, 2);
        sum += BUS_READ(s, 0x25f80000u, 4);
        BUS_WRITE(s, 0x25fe00a0u, 4, 0);                      /* SCU registers */
        sum += BUS_READ(s, 0x25fe00a4u, 4);
        sum += BUS_READ(s, 0x25890008u, 2);                   /* CD block */
        sum += BUS_READ(s, 0x25890018u, 2);
        sum += BUS_READ(s, 0x25d00010u, 2);                   /* VDP1 registers */
        BUS_WRITE(s, 0x25d00006u, 2, n);
        sum += BUS_READ(s, 0x20100061u, 1);                   /* SMPC */
        BUS_WRITE(s, 0x25c00000u + i, 4, n);                  /* plain memories */
        sum += BUS_READ(s, 0x25a00000u + i, 4);
        sum += BUS_READ(s, 0x25e00000u + i, 4);
        BUS_WRITE(s, 0x25b00100u + (i & 0xfcu), 2, n);        /* SCSP */
        sum += BUS_READ(s, 0x25b00100u + (i & 0xfcu), 2);
    }
    printf("400000 accesses, sum %08x\n", sum);
    free(s);
}
#endif

int main(int argc, char **argv)
{
#ifdef SATURN_PORT
    if (argc > 1 && !strcmp(argv[1], "bench")) { bench(); return 0; }
#endif
    (void)argc; (void)argv;
    SaturnStateDump *x = calloc(1, sizeof *x), *y = calloc(1, sizeof *y);
    if (!x || !y) return 2;
#ifdef SATURN_PORT
    bytes_test(x, y);
    direct_test(x, y);
    wide_test(x, y, 0);
#else
    direct_test(x, y);   /* with the memory hash */
    wide_test(x, y, 0);
    wide_test(x, y, 1);
#endif
    printf("%u failures\n", failures);
    return failures != 0;
}
