#include "saturn_devices.h"
#include "saturn_nvram.h"

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>

uint32_t saturn_physical(uint32_t addr)
{
    // P0 and P1 alias the same external bus. On-chip registers are separate.
    return addr < 0x40000000u ? addr & 0x1fffffffu : addr;
}

static size_t bus_offset(const Saturn *s, uint32_t addr)
{
    const uint32_t a = saturn_physical(addr);
#define REGION(base, member) \
    if (a - (base) < sizeof(((SaturnState *)0)->member)) \
        return offsetof(SaturnState, member) + (a - (base))
    if (a - SATURN_WRAM_L < SATURN_WRAM_SIZE)
        return offsetof(SaturnState, wram) + (a - SATURN_WRAM_L);
    if (a - SATURN_WRAM_H < SATURN_WRAM_SIZE)
        return offsetof(SaturnState, wram) + SATURN_WRAM_SIZE + (a - SATURN_WRAM_H);
    if (s->cart_ram_enabled) { REGION(SATURN_CART_RAM_BASE, cart_ram); }
    REGION(0x00000000u, bios);
    REGION(SATURN_BIOS_VECTOR_DEFAULTS, bios_default_vectors);
    REGION(SATURN_SMPC, smpc);
    REGION(0x00180000u, backup);
    // The block's registers sit once at $25890000-$2589003F: elsewhere in CS2 nothing answers (the Yabause oracle reads $FF there
    // and ignores writes), which is how the NetLink kernel finds no modem when it echo-tests the UART scratch register at $25895001.
    if (a - 0x05890000u < sizeof(((SaturnState *)0)->cd)) return offsetof(SaturnState, cd) + (a - 0x05890000u);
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

static uint64_t byte_hash(size_t offset, uint8_t value)
{
    if (!value) return 0;
    uint64_t h = (uint64_t)offset * 256 + value;
    h = (h ^ (h >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    h = (h ^ (h >> 27)) * UINT64_C(0x94d049bb133111eb);
    return h ^ (h >> 31);
}

// No BIOS image is shipped.  A game's IP.BIN calls BIOS services through function pointers the BIOS leaves in
// the work area ($06000200..), and some of those slots are data pointers (relocation targets), so they cannot be
// guessed.  The stand-in leaves them zero and makes address 0 (the BIOS ROM window) answer `rts; nop`: a call to
// an unset service returns (r0 and every other register untouched) instead of stopping the machine.  This is
// an HLE approximation of the BIOS surface, not its behaviour: what a real BIOS service computes is not modelled.
static void bios_stand_in(Saturn *s)
{
    static const uint8_t stub[4] = { 0x00, 0x0b, 0x00, 0x09 };   // rts ; nop
    for (unsigned i = 0; i < sizeof stub; i++) saturn_poke(s, SATURN_BIOS_STUB + i, stub[i]);
    // The BIOS sound driver leaves pointers to its memory manager at +$400 (the game's own driver image, uploaded to sound RAM
    // later, overwrites them with the same layout).  Words big endian, as Yabause and the real driver image hold them.
    static const struct { uint16_t at; uint32_t v; } bios_sound[] = {
        { 0x400, 0x00000440 }, { 0x404, 0x00000700 }, { 0x408, 0x00000500 }, { 0x40c, 0x00000600 }, { 0x414, 0x04800000 },
        { 0x440, 0x00001000 }, { 0x444, 0x00006000 }, { 0x448, 0x0000a000 }, { 0x44c, 0x00001000 }, { 0x450, 0x00007000 }, { 0x454, 0x00003000 },
    };
    for (unsigned i = 0; i < sizeof bios_sound / sizeof *bios_sound; i++)
        for (unsigned k = 0; k < 4; k++) s->state.sound[bios_sound[i].at + k] = (uint8_t)(bios_sound[i].v >> (24 - 8 * k));
}

void saturn_reset(Saturn *s, uint32_t pc, uint32_t sp)
{
    const uint8_t *bios = s->bios; const size_t bios_size = s->bios_size;   // the images outlive a reset
    const uint8_t *disc = s->disc; const size_t disc_size = s->disc_size;
    const unsigned disc_sector = s->disc_sector, disc_header = s->disc_header;
    const SaturnToc *disc_toc = s->disc_toc;
    const uint8_t cart_ram_enabled = s->cart_ram_enabled;
    if (cart_ram_enabled) memset(s, 0, sizeof *s);
    else {
        memset(&s->state, 0, offsetof(SaturnState, cart_ram));
        memset(&s->observe, 0, sizeof *s - offsetof(Saturn, observe));
    }
    s->cart_ram_enabled = cart_ram_enabled;
    s->bios = bios; s->bios_size = bios_size;
    s->disc_toc = disc_toc;
    s->disc = disc; s->disc_size = disc_size; s->disc_sector = disc_sector; s->disc_header = disc_header;
    if (bios && bios_size >= 8) {   // power-on reset: PC and SP come from the BIOS vector table
        pc = ((uint32_t)bios[0] << 24) | (uint32_t)bios[1] << 16 | (uint32_t)bios[2] << 8 | bios[3];
        sp = ((uint32_t)bios[4] << 24) | (uint32_t)bios[5] << 16 | (uint32_t)bios[6] << 8 | bios[7];
    }
    {   // Shared SH-2 bus and cache are the default model; DEEPEEL_SAT_BUS_CACHE=0 keeps the old free-access timing.
        const char *e = getenv("DEEPEEL_SAT_BUS_CACHE");
        s->bus_cache = !e || atoi(e) != 0;
    }
    s->state.cpu.pc = pc;
    s->state.cpu.r[15] = sp;
    s->state.cpu.sr = 0xf0;
    s->state.cpu.vbr = 0x06000000u;   // the BIOS leaves VBR on the work RAM vector table that the disc fills
    {   // VDP1 power-on contents as Saturnus (vdp1.cpp Reset, which the TAS reference runs): VRAM words 0x8000 every 16th, else
        // 0x5555 (odd) / 0xAAAA (even); both framebuffers 0xFFFF.  The erase window only clears part of the framebuffer, so
        // the columns beyond it (x >= 320 in a 320-dot mode) keep this pattern and show once the game widens the mode.
        for (unsigned i = 0; i < 0x40000u; i++) {
            const unsigned v = (i & 0xfu) == 0 ? 0x8000u : (i & 1u) ? 0x5555u : 0xaaaau;
            s->state.vdp1[i * 2] = (uint8_t)(v >> 8); s->state.vdp1[i * 2 + 1] = (uint8_t)v;
        }
        memset(s->state.framebuffer, 0xff, sizeof s->state.framebuffer);
    }
    saturn_devices_reset(s);
    // Power-on backup RAM: BizHawk 2.2.1 (the TAS reference) fills the first bytes with four
    // repetitions of "BackUpRam Format" over 0xFF, and the real BIOS then reports it formatted.
    saturn_format_backup(s);
    if (!bios) bios_stand_in(s);
}

int saturn_load(Saturn *s, uint32_t addr, const uint8_t *image, size_t size)
{
    const uint32_t a = saturn_physical(addr);
    uint32_t offset = a - SATURN_WRAM_H;
    if (offset >= SATURN_WRAM_SIZE) offset = a - SATURN_WRAM_L;
    if (offset >= SATURN_WRAM_SIZE || size > SATURN_WRAM_SIZE - offset) return 0;
    for (size_t i = 0; i < size; i++) saturn_poke(s, a + (uint32_t)i, image[i]);
    return 1;
}

// The 4 Mbit backup memory cartridge Saturnus plugs in by default (compat with its TAS): A-bus CS1 $04000000-$04FFFFFF, 512 KiB seen on the odd
// bytes (the even ones read $FF), cartridge ID $21 in the last word.  The games test the ID at $04FFFFFF to learn what
// is in the slot (0x20..0x3F: backup RAM).  Opt-in (DEEPEEL_SAT_CART=backup): a real console has an empty slot (open bus, $FF).
static uint8_t backup_ram[0x80000];
static int backup_cart(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("DEEPEEL_SAT_CART");
        on = e && !strcmp(e, "backup");
        if (on) for (unsigned i = 0; i < 0x200; i += 0x10) memcpy(backup_ram + i, "BackUpRam Format", 16);
    }
    return on;
}
static uint8_t backup_read(uint32_t a)
{
    if (!(a & 1u)) return (a & ~1u) == 0x04fffffeu ? 0x00 : 0xff;
    return (a & ~1u) == 0x04fffffeu ? 0x21 : backup_ram[(a >> 1) & 0x7ffffu];
}

// SH7604 DIVU: $FFFFFF20-$FFFFFF3F aliases the whole register bank.
static inline uint32_t onchip_offset(uint32_t addr)
{
    if (addr - 0xffffff20u < 0x20u) addr -= 0x20u;
    return addr - SATURN_ONCHIP_BASE;
}

uint8_t saturn_peek(const Saturn *s, uint32_t addr)
{
    {   // fast path: work RAM (HWRAM / LWRAM, cached or not) is by far the most frequent target
        const uint32_t a = addr < 0x40000000u ? addr & 0x1fffffffu : addr;
        if (a - SATURN_WRAM_H < SATURN_WRAM_SIZE) return s->state.wram[SATURN_WRAM_SIZE + (a - SATURN_WRAM_H)];
        if (a - SATURN_WRAM_L < SATURN_WRAM_SIZE) return s->state.wram[a - SATURN_WRAM_L];
    }
    // the SH-2's own registers: the divider and the timers are polled in tight loops
    if (addr >= SATURN_ONCHIP_BASE) return saturn_onchip(&s->state)[onchip_offset(addr)];
    if (s->bios) {
        const uint32_t a = saturn_physical(addr);
        if (a < s->bios_size) return s->bios[a];
    }
    {   // Both halves of the CPU window address the current draw buffer.
        const uint32_t a = saturn_physical(addr);
        if (a - SATURN_VDP1_FB < 2u * 0x40000u) {
            unsigned buffer = s->state.vdp1_draw_fb;
            if (s->access_vdp1) s->access_vdp1(s->user, buffer, SATURN_VDP1_READ);
            return s->state.framebuffer[buffer][(a - SATURN_VDP1_FB) & 0x3ffffu];
        }
    }
    const size_t offset = bus_offset(s, addr);
    if (s->cart_ram_enabled && saturn_physical(addr) == 0x04ffffffu) return 0x5c;
    // A-bus CS0/CS1 with no cartridge: the slot reads $FF, including the cartridge ID byte at $04FFFFFF ($FF = none);
    // a game that reads 0 there believes a NetLink modem is plugged in and waits for it.
    if (!offset) { const uint32_t a = saturn_physical(addr); if (backup_cart() && a - 0x04000000u < 0x01000000u) return backup_read(a); return a - 0x02000000u < 0x03000000u || a - 0x05800000u < 0x00100000u ? 0xff : 0; }
    if (s->state.in_slave && offset - offsetof(SaturnState, onchip) < sizeof s->state.onchip)
        return s->state.slave.onchip[offset - offsetof(SaturnState, onchip)];
    return ((const uint8_t *)&s->state)[offset];
}

// Every changing store (byte or wider) passes here: the VBlank display view keeps the shown VRAM/CRAM byte
// (writes to VDP2 VRAM/CRAM reach it from both the byte and the wide store paths).
static inline void note_write(Saturn *s, size_t offset, uint8_t old, uint8_t value)
{
    if (s->view.collecting) {   // VBlank writes to VRAM/CRAM: keep the shown byte
        size_t o = offset - offsetof(SaturnState, vdp2);
        if (o >= sizeof s->state.vdp2) { o = offset - offsetof(SaturnState, cram); if (o < sizeof s->state.cram) o += sizeof s->state.vdp2; else o = ~(size_t)0; }
        if (o != ~(size_t)0) {
            if (s->view.count < (1u << 16)) { s->view.offset[s->view.count] = (uint32_t)o; s->view.old[s->view.count++] = old; }
            else s->view.valid = 0;
        }
    }
}

static void store_bus_byte(Saturn *s, size_t offset, uint8_t value)
{
    uint8_t *byte = (uint8_t *)&s->state + offset;
    // The slave's on-chip block sits elsewhere but hashes at the same address as the master's.
    if (s->state.in_slave && offset - offsetof(SaturnState, onchip) < sizeof s->state.onchip)
        byte = &s->state.slave.onchip[offset - offsetof(SaturnState, onchip)];
    if (*byte == value) return;   // the two hash terms cancel
    note_write(s, offset, *byte, value);
    s->state.memory_hash ^= byte_hash(offset, *byte) ^ byte_hash(offset, value);
    *byte = value;
}

void saturn_poke_state(Saturn *s, size_t offset, uint8_t value) { store_bus_byte(s, offset, value); }

// A big-endian store of `width` bytes at `at`, hashed as the state bytes from `offset`.
static inline void store_bytes(Saturn *s, uint8_t *at, size_t offset, unsigned width, uint32_t value)
{
    uint64_t hash = 0;
    for (unsigned i = 0; i < width; i++) {
        const uint8_t byte = (uint8_t)(value >> ((width - i - 1) * 8));
        if (at[i] == byte) continue;   // the two hash terms cancel
        note_write(s, offset + i, at[i], byte);
        hash ^= byte_hash(offset + i, at[i]) ^ byte_hash(offset + i, byte);
        at[i] = byte;
    }
    s->state.memory_hash ^= hash;
}

void saturn_poke_ram(Saturn *s, uint8_t *at, unsigned width, uint32_t value)
{
    store_bytes(s, at, (size_t)(at - (uint8_t *)&s->state), width, value);
}

void saturn_poke_chip32(Saturn *s, unsigned reg, uint32_t value)
{
    // the slave's on-chip block hashes at the same address as the master's
    store_bytes(s, saturn_onchip(&s->state) + reg, offsetof(SaturnState, onchip) + reg, 4, value);
}

void saturn_poke(Saturn *s, uint32_t addr, uint8_t value)
{
    {
        const uint32_t a = addr < 0x40000000u ? addr & 0x1fffffffu : addr;
        size_t offset = SIZE_MAX;
        if (a - SATURN_WRAM_H < SATURN_WRAM_SIZE) offset = SATURN_WRAM_SIZE + (a - SATURN_WRAM_H);
        else if (a - SATURN_WRAM_L < SATURN_WRAM_SIZE) offset = a - SATURN_WRAM_L;
        if (offset != SIZE_MAX) {   // same bookkeeping as the general path
            uint8_t *byte = s->state.wram + offset;
            if (*byte != value) s->state.memory_hash ^= byte_hash(offsetof(SaturnState, wram) + offset, *byte) ^ byte_hash(offsetof(SaturnState, wram) + offset, value);
            *byte = value;
            return;
        }
    }
    if (addr >= SATURN_ONCHIP_BASE) {
        store_bus_byte(s, offsetof(SaturnState, onchip) + onchip_offset(addr), value);
        return;
    }
    if (s->bios && saturn_physical(addr) < s->bios_size) return;   // ROM
    {   // Both halves of the CPU window address the current draw buffer.
        const uint32_t a = saturn_physical(addr);
        if (a - SATURN_VDP1_FB < 2u * 0x40000u) {
            unsigned buffer = s->state.vdp1_draw_fb;
            if (s->access_vdp1) s->access_vdp1(s->user, buffer, SATURN_VDP1_WRITE);
            uint8_t *byte = &s->state.framebuffer[buffer][(a - SATURN_VDP1_FB) & 0x3ffffu];
            if (*byte != value) s->state.memory_hash ^= byte_hash((size_t)(byte - (uint8_t *)&s->state), *byte) ^ byte_hash((size_t)(byte - (uint8_t *)&s->state), value);
            *byte = value;
            return;
        }
    }
    const size_t offset = bus_offset(s, addr);
    if (!offset) {
        const uint32_t a = saturn_physical(addr);
        if (backup_cart() && (a & 1u) && a - 0x04000000u < 0x01000000u) backup_ram[(a >> 1) & 0x7ffffu] = value;
        return;
    }
    // TVSTAT, HCNT and VCNT are read-only even during a bulk SCU DMA.
    const size_t reg = offset - offsetof(SaturnState, vdp2_regs);
    if (reg - 4 < 2 || reg - 8 < 4) return;
    {   // diagnostic: DEEPEEL_SAT_V2W=LO:HI logs VDP2 register byte writes in [LO,HI] with the beam position
        static int lo = -2, hi;
        if (lo == -2) { const char *e = getenv("DEEPEEL_SAT_V2W"); lo = -1; if (e) { char *x; lo = (int)strtol(e, &x, 0); hi = *x == ':' ? (int)strtol(x + 1, NULL, 0) : lo; } }
        if (lo >= 0 && reg < 0x200 && (int)reg >= lo && (int)reg <= hi)
            fprintf(stderr, "v2w f=%llu reg=%03zx val=%02x vcnt=%u hcnt=%u pc=%08x\n", (unsigned long long)s->state.frame, reg, value,
                    ((unsigned)s->state.vdp2_regs[10] << 8) | s->state.vdp2_regs[11], ((unsigned)s->state.vdp2_regs[8] << 8) | s->state.vdp2_regs[9], s->state.cpu.pc);
    }
    store_bus_byte(s, offset, value);
    // Both physical banks receive writes in 1024-color RGB555 mode.
    // A later RAMCTL mode change can expose the two banks independently.
    const size_t cram = offset - offsetof(SaturnState, cram);
    if (cram < sizeof s->state.cram && !(s->state.vdp2_regs[0x0e] & 0x30))
        store_bus_byte(s, offsetof(SaturnState, cram) + (cram ^ 0x800), value);
}

const char *saturn_stop_name(SaturnStop stop)
{
    switch (stop) {
    case SATURN_RUNNING: return "running";
    case SATURN_SLEEP: return "sleep";
    case SATURN_ILLEGAL: return "illegal opcode";
    case SATURN_SLOT_ILLEGAL: return "illegal delay slot";
    case SATURN_BAD_FETCH: return "unmapped instruction fetch";
    case SATURN_ADDRESS_ERROR: return "misaligned access";
    }
    return "unknown stop";
}
