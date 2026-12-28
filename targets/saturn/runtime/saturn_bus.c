#include "saturn_devices.h"
#include "saturn_nvram.h"
#include "saturn_hle_internal.h"
#include "saturn_image.h"

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>

uint32_t saturn_physical(uint32_t addr)
{
    // P0 and P1 alias the same external bus. On-chip registers are separate.
    return saturn_bus_address(addr);
}

/* The memory hash addresses a state byte by the exchange layout (SaturnStateDump, saturn.h): the hash of a machine
 * does not depend on where the live state keeps a region.  The two layouts differ only around the SH-2 cores: the
 * head (up to `cdb`) has another size, and the master's on-chip block, which followed `backup`, lives in its
 * SaturnSh2.  A hash address is turned into the live byte by hash_to_live(); it is 0 for an address no region answers. */
#define HASH_ONCHIP offsetof(SaturnStateDump, onchip)   /* the master's on-chip block; the slave's hashes at the same addresses */
#define HASH_TO_LIVE (offsetof(SaturnState, cdb) - offsetof(SaturnStateDump, cdb))   /* from `cdb` to the end of `backup` */
#define HASH_TO_LIVE_AFTER (offsetof(SaturnState, bios_default_vectors) - offsetof(SaturnStateDump, bios_default_vectors))   /* from `bios_default_vectors` on */

static inline const uint8_t *hash_to_live(const Saturn *s, size_t hash)
{
    if (hash - HASH_ONCHIP < 0x200u) return s->state.sh2[0].onchip + (hash - HASH_ONCHIP);
    return (const uint8_t *)&s->state + hash + (hash < HASH_ONCHIP ? HASH_TO_LIVE : HASH_TO_LIVE_AFTER);
}

/* The regions of the bus, found by the 64 KiB page of the address.  A region starts on a page boundary but for the two
 * of page 0 (the BIOS stand-in and the vector defaults) and the on-chip block, above the bus: kept apart.
 * WIDE: no byte of the region does more than hold its value (and the sound memories wait for the mixer), so an access
 * may move 2 or 4 bytes at once; the exceptions inside a region are in bus_span. */
enum { R_NONE, R_WRAM_L, R_WRAM_H, R_CART, R_SMPC, R_BACKUP, R_CD, R_SOUND, R_SCSP, R_VDP1, R_VDP1_REGS, R_VDP2, R_CRAM,
       R_VDP2_REGS, R_SCU };
typedef struct { uint32_t base, size, offset; uint8_t wide, sound; } BusRegion;
#define MEMBER(member) offsetof(SaturnStateDump, member), sizeof(((SaturnStateDump *)0)->member)
#define REGION(id, base, member, wide, sound) [id] = { base, sizeof(((SaturnStateDump *)0)->member), offsetof(SaturnStateDump, member), wide, sound }
static const BusRegion bus_region[] = {
    [R_WRAM_L] = { SATURN_WRAM_L, SATURN_WRAM_SIZE, offsetof(SaturnStateDump, wram), 0, 0 },
    [R_WRAM_H] = { SATURN_WRAM_H, SATURN_WRAM_SIZE, offsetof(SaturnStateDump, wram) + SATURN_WRAM_SIZE, 0, 0 },
    REGION(R_CART, SATURN_CART_RAM_BASE, cart_ram, 0, 0),
    REGION(R_SMPC, SATURN_SMPC, smpc, 1, 0),
    REGION(R_BACKUP, 0x00180000u, backup, 0, 0),
    // The block's registers sit once at $25890000-$2589003F: elsewhere in CS2 nothing answers (the Yabause oracle reads $FF there
    // and ignores writes), which is how the NetLink kernel finds no modem when it echo-tests the UART scratch register at $25895001.
    REGION(R_CD, SATURN_CD_REGS, cd, 1, 0),
    REGION(R_SOUND, 0x05a00000u, sound, 1, 1),
    REGION(R_SCSP, 0x05b00000u, scsp, 1, 1),
    REGION(R_VDP1, SATURN_VDP1, vdp1, 1, 0),
    REGION(R_VDP1_REGS, SATURN_VDP1_REGS, vdp1_regs, 1, 0),
    REGION(R_VDP2, SATURN_VDP2, vdp2, 1, 0),
    REGION(R_CRAM, 0x05f00000u, cram, 1, 0),
    REGION(R_VDP2_REGS, 0x05f80000u, vdp2_regs, 1, 0),
    REGION(R_SCU, SATURN_SCU, scu, 1, 0),
};
#undef REGION
#undef MEMBER
#define PAGES(base, count) [(base) >> 16 ... ((base) >> 16) + (count) - 1]
static const uint8_t bus_page[0x800] = {
    PAGES(SATURN_SMPC, 1) = R_SMPC, PAGES(0x00180000u, 1) = R_BACKUP,
    PAGES(SATURN_WRAM_L, SATURN_WRAM_SIZE >> 16) = R_WRAM_L, PAGES(SATURN_CART_RAM_BASE, SATURN_CART_RAM_SIZE >> 16) = R_CART,
    PAGES(SATURN_CD_REGS, 1) = R_CD, PAGES(0x05a00000u, 8) = R_SOUND, PAGES(0x05b00000u, 1) = R_SCSP,
    PAGES(SATURN_VDP1, 8) = R_VDP1, PAGES(SATURN_VDP1_REGS, 1) = R_VDP1_REGS, PAGES(SATURN_VDP2, 8) = R_VDP2,
    PAGES(0x05f00000u, 1) = R_CRAM, PAGES(0x05f80000u, 1) = R_VDP2_REGS, PAGES(SATURN_SCU, 1) = R_SCU,
    PAGES(SATURN_WRAM_H, SATURN_WRAM_SIZE >> 16) = R_WRAM_H,
};
#undef PAGES

static size_t bus_offset(const Saturn *s, uint32_t addr)
{
    const uint32_t a = saturn_physical(addr);
    if (a < 0x08000000u) {
        const unsigned id = bus_page[a >> 16];
        const BusRegion *r = &bus_region[id];
        if (a - r->base < r->size) {
            if (id == R_CART && (!s->cart_ram_enabled || (s->cart_ram_enabled == SATURN_CART_RAM_8M && ((a - r->base) & 0x180000u))))
                return 0;   // no cartridge, or between the two DRAMs of the 8 Mbit one
            return r->offset + (a - r->base);
        }
        if (a < sizeof(((SaturnStateDump *)0)->bios)) return offsetof(SaturnStateDump, bios) + a;
        if (a - SATURN_BIOS_VECTOR_DEFAULTS < sizeof(((SaturnStateDump *)0)->bios_default_vectors))
            return offsetof(SaturnStateDump, bios_default_vectors) + (a - SATURN_BIOS_VECTOR_DEFAULTS);
        return 0;
    }
    if (a - SATURN_ONCHIP_BASE < sizeof(((SaturnStateDump *)0)->onchip)) return offsetof(SaturnStateDump, onchip) + (a - SATURN_ONCHIP_BASE);
    return 0;
}

/* The port computes HCNT, VCNT and TVSTAT when the VDP2 registers are reached (saturn_beam_sync). */
static inline void bus_beam(const Saturn *s, size_t offset)
{
#ifdef SATURN_PORT
    if (__builtin_expect(offset - offsetof(SaturnStateDump, vdp2_regs) < 0x10u, 0)) saturn_beam_sync((Saturn *)s);
#else
    (void)s; (void)offset;
#endif
}

/* The live bytes of a `width`-byte access that may be done at once, NULL when it has to go byte by byte; *offset is the
 * hash address of the first. */
static inline uint8_t *bus_span(const Saturn *s, uint32_t a, unsigned width, int write, size_t *offset)
{
    if (a >= 0x08000000u || (s->bios && a < s->bios_size)) return NULL;
    const BusRegion *r = &bus_region[bus_page[a >> 16]];
    const uint32_t at = a - r->base;
    if (!r->wide || at >= r->size || width > r->size - at) return NULL;
    if (write) {
        // TVSTAT, HCNT and VCNT are read-only; the SCSP timers and MCIRE have effects of their own (write_bus).
        if (r->offset == offsetof(SaturnStateDump, vdp2_regs)) {
            static int logged = -1;
            if (logged < 0) logged = getenv("DEEPEEL_SAT_V2W") != NULL;
            if (logged || (at < 12 && at + width > 4 && (at < 6 || at + width > 8))) return NULL;
        } else if (r->offset == offsetof(SaturnStateDump, scsp) && at + width > 0x418 && at < 0x430) return NULL;
    }
    if (r->sound) saturn_sound_settle((Saturn *)s);
    *offset = r->offset + at;
    bus_beam(s, *offset);
    return (uint8_t *)&s->state + *offset + (*offset < HASH_ONCHIP ? HASH_TO_LIVE : HASH_TO_LIVE_AFTER);
}

static uint64_t byte_hash(size_t offset, uint8_t value)
{
#ifdef SATURN_PORT
    (void)offset; (void)value;
    return 0;   // the port keeps no memory hash
#endif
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
void saturn_reset(Saturn *s, uint32_t pc, uint32_t sp)
{
    const uint8_t *bios = s->bios; const size_t bios_size = s->bios_size;   // the images outlive a reset
    SaturnHle *hle = s->hle;
    const SaturnSmpcPort smpc_port0 = s->smpc_port[0], smpc_port1 = s->smpc_port[1];
    const uint8_t *disc = s->disc; const size_t disc_size = s->disc_size;
    const unsigned disc_sector = s->disc_sector, disc_header = s->disc_header;
    const SaturnToc *disc_toc = s->disc_toc;
    const uint8_t *cart_rom = s->cart_rom; const size_t cart_rom_size = s->cart_rom_size;
    const uint8_t cart_ram_enabled = s->cart_ram_enabled;
    if (cart_ram_enabled) memset(s, 0, sizeof *s);
    else {
        memset(&s->state, 0, offsetof(SaturnState, cart_ram));
        memset(&s->observe, 0, sizeof *s - offsetof(Saturn, observe));
    }
    s->cart_ram_enabled = cart_ram_enabled;
    s->hle = hle;
    s->state.system_reset_pending = 0;
    s->smpc_port[0] = smpc_port0; s->smpc_port[1] = smpc_port1;
    memset(s->smpc_port_latch, 0, sizeof s->smpc_port_latch);
    s->state.vdp1_erase_tvm = 0;
    s->state.scu_timer0_count = 0; s->state.scu_timer1_value = 0; s->state.scu_timer1_cycles = 0;
    s->state.scu_timer0_line = 0; s->state.sound_req = 0;
    s->bios = bios; s->bios_size = bios_size;
    s->disc_toc = disc_toc;
    s->disc = disc; s->disc_size = disc_size; s->disc_sector = disc_sector; s->disc_header = disc_header;
    s->cart_rom = cart_rom; s->cart_rom_size = cart_rom_size;
    saturn_select(s, 0);   // the master executes: the reset below sets its registers and its on-chip block
    if (bios && bios_size >= 8) {   // power-on reset: PC and SP come from the BIOS vector table
        pc = ((uint32_t)bios[0] << 24) | (uint32_t)bios[1] << 16 | (uint32_t)bios[2] << 8 | bios[3];
        sp = ((uint32_t)bios[4] << 24) | (uint32_t)bios[5] << 16 | (uint32_t)bios[6] << 8 | bios[7];
    }
    {   // Shared SH-2 bus and cache are the default model; DEEPEEL_SAT_BUS_CACHE=0 keeps the old free-access timing.
        const char *e = getenv("DEEPEEL_SAT_BUS_CACHE");
        s->bus_cache = !e || atoi(e) != 0;
    }
    s->sh->cpu.pc = pc;
    s->sh->cpu.r[15] = sp;
    s->sh->cpu.sr = 0xf0;
    s->sh->cpu.vbr = 0x06000000u;   // the BIOS leaves VBR on the work RAM vector table that the disc fills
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
    if (s->hle || !bios) {
        saturn_hle_reset_state(s);
        if (!bios && s->hle) saturn_hle_sound_boot_state(s, s->hle);
    }
}

// SYSRES (ST-169 2.3 command $0D): the entire system resets, the master restarts at the power-on vector and the
// console boots again.  Only the 256 Kbit battery-backed memory survives; host time, beam, input and logs stay,
// as on a console whose reset does not stop the outside world.  The cartridge RAM and all other memories clear.
void saturn_system_reset(Saturn *s)
{
    SaturnHle *hle = s->hle;
    const SaturnImage *image = hle && hle->active && !s->bios ? hle->image : NULL;
    const SaturnBiosProfile profile = hle && hle->profile ? hle->profile->id : SATURN_BIOS_DEFAULT;
    Saturn *was = malloc(sizeof *was);
    if (!was) return;
    if (s->owed) saturn_flush(s);
    saturn_vdp1_own(s, 0); saturn_vdp1_own(s, 1);
    *was = *s;
    SaturnImage plain;
    if (image) { plain = *image; saturn_boot(s, &plain); }
    else saturn_reset(s, 0, 0);
    memcpy(&s->observe, &was->observe, sizeof *s - offsetof(Saturn, observe));
    memset(&s->cdda, 0, sizeof s->cdda);
    memset(&s->sound_due, 0, sizeof s->sound_due);
    memset(&s->linec, 0, sizeof s->linec);
    s->bus_halt = 0; s->extra_cycles = 0; s->irq_lag = 0;
    s->owed = 0; s->deadline = 0; s->last_cycles = 0;
    s->view.collecting = s->view.valid = 0; s->view.count = 0;
    for (unsigned i = 0; i < sizeof s->state.backup; i++) saturn_poke(s, 0x00180000u + i, was->state.backup[i]);
    memcpy(s->state.smem, was->state.smem, sizeof s->state.smem);
    memcpy(s->state.smpc_rtc, was->state.smpc_rtc, sizeof s->state.smpc_rtc);
    s->state.smpc_time_set = was->state.smpc_time_set;
    s->state.smpc_rtc_next = was->state.smpc_rtc_next;
    memcpy(s->state.pad, was->state.pad, sizeof s->state.pad);
    s->state.pad3d_enabled = was->state.pad3d_enabled;
    memcpy(s->state.pad3d_axes, was->state.pad3d_axes, sizeof s->state.pad3d_axes);
    s->state.cycles = was->state.cycles;
    s->state.frame = was->state.frame;
    s->state.video_phase = was->state.video_phase;
    s->state.slave_cycles = was->state.cycles;
    memcpy(s->state.irqlog_total, was->state.irqlog_total, sizeof s->state.irqlog_total);
    memcpy(s->state.irqlog, was->state.irqlog, sizeof s->state.irqlog);
    s->state.dmalog_total = was->state.dmalog_total;
    memcpy(s->state.dmalog, was->state.dmalog, sizeof s->state.dmalog);
    if (hle && hle->active && !s->bios) {
        if (image) saturn_hle_boot_mode(s, image, profile, SATURN_HLE_BOOT_DIRECT);
        else saturn_hle_seed(s, NULL);
    }
    s->wram_stamp++;
    free(was);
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
        const uint32_t a = saturn_bus_address(addr);
        if (a - SATURN_WRAM_H < SATURN_WRAM_SIZE) return s->state.wram[SATURN_WRAM_SIZE + (a - SATURN_WRAM_H)];
        if (a - SATURN_WRAM_L < SATURN_WRAM_SIZE) return s->state.wram[a - SATURN_WRAM_L];
    }
    // the SH-2's own registers: the divider and the timers are polled in tight loops
    if (addr >= SATURN_ONCHIP_BASE) return s->sh->onchip[onchip_offset(addr)];
    if (s->hle && !s->bios) {
        uint8_t hle_byte = 0;
        const uint32_t physical = saturn_physical(addr);
        if (physical < 0x80000u && saturn_hle_rom_read_byte(s, physical, &hle_byte)) return hle_byte;
    }

    if (s->bios) {
        const uint32_t a = saturn_physical(addr);
        if (a < s->bios_size) return s->bios[a];
    }
    {   // A-bus CS0 data cartridge ROM (ST-TECH-46 1, ST-097 1.2): the RAM cartridge overlays its window when enabled.
        const uint32_t a = saturn_physical(addr);
        if (s->cart_rom && !(s->cart_ram_enabled && a - SATURN_CART_RAM_BASE < SATURN_CART_RAM_SIZE) &&
            a - SATURN_CART_ROM_BASE < SATURN_CART_ROM_SIZE) {
            const uint32_t offset = a - SATURN_CART_ROM_BASE;
            return offset < s->cart_rom_size ? s->cart_rom[offset] : 0xff;
        }
    }
    {   // Both halves of the CPU window address the current draw buffer.
        const uint32_t a = saturn_physical(addr);
        if (a - SATURN_VDP1_FB < 2u * 0x40000u) {
            unsigned buffer = s->state.vdp1_draw_fb;
            if (s->access_vdp1) s->access_vdp1(s->user, buffer, SATURN_VDP1_READ);
            saturn_vdp1_wait(s, buffer);
            return s->state.framebuffer[buffer][(a - SATURN_VDP1_FB) & 0x3ffffu];
        }
    }
    const size_t offset = bus_offset(s, addr);
    bus_beam(s, offset);
    if (s->cart_ram_enabled && saturn_physical(addr) == 0x04ffffffu) return s->cart_ram_enabled == SATURN_CART_RAM_8M ? 0x5a : 0x5c;
    // A-bus CS0/CS1 with no cartridge: the slot reads $FF, including the cartridge ID byte at $04FFFFFF ($FF = none);
    // a game that reads 0 there believes a NetLink modem is plugged in and waits for it.
    if (!offset) { const uint32_t a = saturn_physical(addr); if (backup_cart() && a - 0x04000000u < 0x01000000u) return backup_read(a); return a - 0x02000000u < 0x03000000u || a - 0x05800000u < 0x00100000u ? 0xff : 0; }
    if (offset - offsetof(SaturnStateDump, sound) < sizeof s->state.sound + sizeof s->state.scsp) saturn_sound_settle((Saturn *)s);
    if (s->state.in_slave && offset - HASH_ONCHIP < 0x200u) return s->sh->onchip[offset - HASH_ONCHIP];
    return *hash_to_live(s, offset);
}

// Every changing store (byte or wider) passes here: the VBlank display view keeps the shown VRAM/CRAM byte
// (writes to VDP2 VRAM/CRAM reach it from both the byte and the wide store paths).
static inline void note_write(Saturn *s, size_t offset, uint8_t old, uint8_t value)
{
    if (offset - offsetof(SaturnStateDump, vdp1) < sizeof s->state.vdp1) saturn_vdp1_stored(s, (uint32_t)(offset - offsetof(SaturnStateDump, vdp1)), 1);
    if (s->view.collecting) {   // VBlank writes to VRAM/CRAM: keep the shown byte
        size_t o = offset - offsetof(SaturnStateDump, vdp2);
        if (o >= sizeof s->state.vdp2) { o = offset - offsetof(SaturnStateDump, cram); if (o < sizeof s->state.cram) o += sizeof s->state.vdp2; else o = ~(size_t)0; }
        if (o != ~(size_t)0) {
            if (s->view.count < (1u << 16)) { s->view.offset[s->view.count] = (uint32_t)o; s->view.old[s->view.count++] = old; }
            else s->view.valid = 0;
        }
    }
}

static void store_bus_byte(Saturn *s, size_t offset, uint8_t value)
{
    // The slave's on-chip block sits elsewhere but hashes at the same address as the master's.
    uint8_t *byte = s->state.in_slave && offset - HASH_ONCHIP < 0x200u ? s->sh->onchip + (offset - HASH_ONCHIP)
                                                                       : (uint8_t *)hash_to_live(s, offset);
    if (*byte == value) return;   // the two hash terms cancel
    if (offset - offsetof(SaturnStateDump, wram) < sizeof s->state.wram) { s->trace_valid = 0; s->wram_stamp++; }
    note_write(s, offset, *byte, value);
    s->state.memory_hash ^= byte_hash(offset, *byte) ^ byte_hash(offset, value);
    *byte = value;
}

void saturn_poke_state(Saturn *s, size_t offset, uint8_t value) { store_bus_byte(s, offset, value); }

// A big-endian store of `width` bytes at `at`, hashed as the state bytes of the hash addresses `offset`..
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
    s->trace_valid = 0;
    s->wram_stamp++;
    store_bytes(s, at, offsetof(SaturnStateDump, wram) + (size_t)(at - s->state.wram), width, value);
#ifdef SATURN_PORT
    if (s->port.code[(size_t)(at - s->state.wram) >> 5]) saturn_port_ram_changed(s, (uint32_t)(at - s->state.wram), width);
#endif
}

#ifdef SATURN_PORT
static uint8_t *copy_target(Saturn *s, uint32_t addr, uint32_t count)
{
#define REGION(base, member) if (addr - (base) < sizeof s->state.member) return count <= sizeof s->state.member - (addr - (base)) ? s->state.member + (addr - (base)) : NULL
    REGION(0x05a00000u, sound);
    REGION(SATURN_VDP1, vdp1);
    REGION(SATURN_VDP2, vdp2);
    REGION(0x05f00000u, cram);
#undef REGION
    for (unsigned high = 0; high < 2; high++) {
        const uint32_t at = addr - (high ? SATURN_WRAM_H : SATURN_WRAM_L);
        if (at < SATURN_WRAM_SIZE) return count <= SATURN_WRAM_SIZE - at ? s->state.wram + high * SATURN_WRAM_SIZE + at : NULL;
    }
    return NULL;
}

/* Bytes that reach a VDP2 memory: between VBlank-in and the end of the frame, those that change are noted first. */
static void copy_shown(Saturn *s, uint8_t *to, size_t offset, const uint8_t *from, uint32_t count)
{
    if (s->view.collecting) for (uint32_t i = 0; i < count; i++) {
        if (i + 8 <= count && !memcmp(to + i, from + i, 8)) { i += 7; continue; }
        if (to[i] != from[i]) note_write(s, offset + i, to[i], from[i]);
    }
    memcpy(to, from, count);
}

/* The bytes of a transfer from the work RAM to a memory, all at once: 0 when it takes the byte path (registers, a range
 * that overlaps itself or leaves its memory).  The port keeps no memory hash to update. */
int saturn_copy_block(Saturn *s, uint32_t dst, uint32_t src, uint32_t count)
{
    const uint8_t *wram = s->state.wram, *wram_end = wram + sizeof s->state.wram;
    const uint8_t *from = copy_target(s, src, count);
    uint8_t *to = copy_target(s, dst, count);
    if (!from || !to || from < wram || from >= wram_end || (from < to + count && to < from + count)) return 0;
    if (to >= s->state.sound && to < s->state.sound + sizeof s->state.sound) saturn_sound_settle(s);
    if (to >= s->state.vdp2 && to < s->state.vdp2 + sizeof s->state.vdp2) {
        copy_shown(s, to, offsetof(SaturnStateDump, vdp2) + (size_t)(to - s->state.vdp2), from, count);
        return 1;
    }
    if (to >= s->state.cram && to < s->state.cram + sizeof s->state.cram) {   /* as saturn_poke: both banks in 1024-colour mode */
        const int both = !(s->state.vdp2_regs[0x0e] & 0x30);
        for (uint32_t at = (uint32_t)(to - s->state.cram), part; count; at += part, from += part, count -= part) {
            part = both && 0x800u - (at & 0x7ffu) < count ? 0x800u - (at & 0x7ffu) : count;
            for (int bank = 0; bank <= both; bank++) {
                const uint32_t c = at ^ (bank ? 0x800u : 0u);
                copy_shown(s, s->state.cram + c, offsetof(SaturnStateDump, cram) + c, from, part);
            }
        }
        return 1;
    }
    memcpy(to, from, count);
    if (to >= s->state.vdp1 && to < s->state.vdp1 + sizeof s->state.vdp1) saturn_vdp1_stored(s, (uint32_t)(to - s->state.vdp1), count);
    if (to < wram || to >= wram_end) return 1;
    s->trace_valid = 0;
    s->wram_stamp++;
    const uint32_t at = (uint32_t)(to - wram);
    for (uint32_t line = at >> 5; line <= (at + count - 1u) >> 5; line++)
        if (s->port.code[line]) { saturn_port_ram_changed(s, at, count); break; }
    return 1;
}
#endif

void saturn_poke_chip32(Saturn *s, unsigned reg, uint32_t value)
{
    // the slave's on-chip block hashes at the same address as the master's
    store_bytes(s, s->sh->onchip + reg, HASH_ONCHIP + reg, 4, value);
}

void saturn_poke(Saturn *s, uint32_t addr, uint8_t value)
{
    {
        const uint32_t a = saturn_bus_address(addr);
        size_t offset = SIZE_MAX;
        if (a - SATURN_WRAM_H < SATURN_WRAM_SIZE) offset = SATURN_WRAM_SIZE + (a - SATURN_WRAM_H);
        else if (a - SATURN_WRAM_L < SATURN_WRAM_SIZE) offset = a - SATURN_WRAM_L;
        if (offset != SIZE_MAX) {   // same bookkeeping as the general path
            s->trace_valid = 0;
            s->wram_stamp++;
            uint8_t *byte = s->state.wram + offset;
            if (*byte != value) s->state.memory_hash ^= byte_hash(offsetof(SaturnStateDump, wram) + offset, *byte) ^ byte_hash(offsetof(SaturnStateDump, wram) + offset, value);
            *byte = value;
#ifdef SATURN_PORT
            if (s->port.code[offset >> 5]) saturn_port_ram_changed(s, (uint32_t)offset, 1);
#endif
            return;
        }
    }
    if (addr >= SATURN_ONCHIP_BASE) {
        store_bus_byte(s, HASH_ONCHIP + onchip_offset(addr), value);

        return;
    }
    if (s->bios && saturn_physical(addr) < s->bios_size) return;   // ROM
    {   // Both halves of the CPU window address the current draw buffer.
        const uint32_t a = saturn_physical(addr);
        if (a - SATURN_VDP1_FB < 2u * 0x40000u) {
            unsigned buffer = s->state.vdp1_draw_fb;
            if (s->access_vdp1) s->access_vdp1(s->user, buffer, SATURN_VDP1_WRITE);
            saturn_vdp1_own(s, buffer);
            uint8_t *byte = &s->state.framebuffer[buffer][(a - SATURN_VDP1_FB) & 0x3ffffu];
            const size_t hash = offsetof(SaturnStateDump, framebuffer) + (size_t)(byte - s->state.framebuffer[0]);
            if (*byte != value) s->state.memory_hash ^= byte_hash(hash, *byte) ^ byte_hash(hash, value);
            *byte = value;
            return;
        }
    }
    const size_t offset = bus_offset(s, addr);
    bus_beam(s, offset);
    if (!offset) {
        const uint32_t a = saturn_physical(addr);
        if (backup_cart() && (a & 1u) && a - 0x04000000u < 0x01000000u) backup_ram[(a >> 1) & 0x7ffffu] = value;
        return;
    }
    // TVSTAT, HCNT and VCNT are read-only even during a bulk SCU DMA.
    const size_t reg = offset - offsetof(SaturnStateDump, vdp2_regs);
    if (reg - 4 < 2 || reg - 8 < 4) return;
    {   // diagnostic: DEEPEEL_SAT_V2W=LO:HI logs VDP2 register byte writes in [LO,HI] with the beam position
        static int lo = -2, hi;
        if (lo == -2) { const char *e = getenv("DEEPEEL_SAT_V2W"); lo = -1; if (e) { char *x; lo = (int)strtol(e, &x, 0); hi = *x == ':' ? (int)strtol(x + 1, NULL, 0) : lo; } }
        if (lo >= 0 && reg < 0x200 && (int)reg >= lo && (int)reg <= hi)
            fprintf(stderr, "v2w f=%llu reg=%03zx val=%02x vcnt=%u hcnt=%u pc=%08x\n", (unsigned long long)s->state.frame, reg, value,
                    ((unsigned)s->state.vdp2_regs[10] << 8) | s->state.vdp2_regs[11], ((unsigned)s->state.vdp2_regs[8] << 8) | s->state.vdp2_regs[9], s->sh->cpu.pc);
    }
    if (offset - offsetof(SaturnStateDump, sound) < sizeof s->state.sound + sizeof s->state.scsp) saturn_sound_settle(s);
    store_bus_byte(s, offset, value);
    // Both physical banks receive writes in 1024-color RGB555 mode.
    // A later RAMCTL mode change can expose the two banks independently.
    const size_t cram = offset - offsetof(SaturnStateDump, cram);
    if (cram < sizeof s->state.cram && !(s->state.vdp2_regs[0x0e] & 0x30))
        store_bus_byte(s, offsetof(SaturnStateDump, cram) + (cram ^ 0x800), value);
}

/* saturn_peek of `width` bytes, big endian, when the region allows it at once: 0 otherwise. */
int saturn_peek_wide(const Saturn *s, uint32_t addr, unsigned width, uint32_t *value)
{
    size_t offset;
    const uint8_t *at = bus_span(s, saturn_bus_address(addr), width, 0, &offset);
    if (!at) return 0;
    if (width == 1) *value = at[0];
    else if (width == 2) { uint16_t v; memcpy(&v, at, 2); *value = __builtin_bswap16(v); }
    else { uint32_t v; memcpy(&v, at, 4); *value = __builtin_bswap32(v); }
    return 1;
}

/* The same for saturn_poke of each byte of `value`, in order. */
int saturn_poke_wide(Saturn *s, uint32_t addr, unsigned width, uint32_t value)
{
    size_t offset;
    uint8_t *at = bus_span(s, saturn_bus_address(addr), width, 1, &offset);
    if (!at) return 0;
    const size_t cram = offset - offsetof(SaturnStateDump, cram);
    if (cram < sizeof s->state.cram && (cram & (width - 1))) return 0;
    const int both = cram < sizeof s->state.cram && !(s->state.vdp2_regs[0x0e] & 0x30);   // as saturn_poke
#ifdef SATURN_PORT
    /* No memory hash and nothing to note: plain stores (VDP1 memory marks the pages that changed). */
    if (!s->view.collecting && offset - offsetof(SaturnStateDump, vdp1) >= sizeof s->state.vdp1) {
        const uint32_t big = __builtin_bswap32(value << (32 - 8 * width));
        const uint16_t half = __builtin_bswap16((uint16_t)value);
        for (int bank = 0; bank <= both; bank++) {
            uint8_t *to = bank ? s->state.cram + (cram ^ 0x800) : at;   // an aligned access stays in its bank
            if (width == 4) memcpy(to, &big, 4);
            else if (width == 2) memcpy(to, &half, 2);
            else *to = (uint8_t)value;
        }
        return 1;
    }
#endif
    if (both) for (unsigned i = 0; i < width; i++) {
        const uint8_t byte = (uint8_t)(value >> ((width - i - 1) * 8));
        store_bus_byte(s, offset + i, byte);
        store_bus_byte(s, offsetof(SaturnStateDump, cram) + ((cram + i) ^ 0x800), byte);
    }
    else store_bytes(s, at, offset, width, value);
    return 1;
}

/* The state in the exchange layout.  Only for dumps: out of line, and every field is copied by name, so a field
 * added to the live state without its line here is missing from the dumps, not silently shifted.  The padding
 * of the layout is zero. */
void saturn_state_dump(const Saturn *s, SaturnStateDump *out)
{
    const SaturnState *st = &s->state;
    memset(out, 0, sizeof *out);
    saturn_sound_settle((Saturn *)s);
    saturn_vdp1_wait(s, 0); saturn_vdp1_wait(s, 1);
    // the two SH-2s: the 8abee05 layout kept the master's context, on-chip block, interrupts and timer phases
    // at the top of the state, the slave's in `slave`, and the bus deadlines and the caches in per-CPU arrays
    for (unsigned cpu = 0; cpu < 2; cpu++) {
        const SaturnSh2 *sh = &st->sh2[cpu];
        SaturnCpu *c = cpu ? &out->slave.cpu : &out->cpu;
        uint8_t *onchip = cpu ? out->slave.onchip : out->onchip;
        memcpy(c->r, sh->cpu.r, sizeof c->r);
        c->pc = sh->cpu.pc; c->pr = sh->cpu.pr; c->sr = sh->cpu.sr; c->gbr = sh->cpu.gbr; c->vbr = sh->cpu.vbr;
        c->mach = sh->cpu.mach; c->macl = sh->cpu.macl; c->stop = sh->cpu.stop;
        c->fault_pc = sh->cpu.fault_pc; c->fault_opcode = sh->cpu.fault_opcode;
        c->addr_err_pending = sh->cpu.addr_err_pending; c->pending_load = sh->cpu.pending_load; c->addr_err_pc = sh->cpu.addr_err_pc;
        memcpy(onchip, sh->onchip, 0x200);
        if (cpu) { out->slave.irq_pending = sh->irq_pending; out->slave.irq_hold = sh->irq_hold; out->slave.wdt_acc = sh->wdt_acc; out->slave.frt_acc = sh->frt_acc; }
        else { out->irq_pending = sh->irq_pending; out->irq_hold = sh->irq_hold; out->wdt_acc = sh->wdt_acc; out->frt_acc = sh->frt_acc; }
        if (cpu) out->slave.irq_pipe = sh->irq_pipe; else out->irq_pipe = sh->irq_pipe;
        out->ma_until[cpu] = sh->ma_until; out->mm_until[cpu] = sh->mm_until; out->write_finish[cpu] = sh->write_finish;
        memcpy(&out->cache[cpu], &sh->cache, sizeof out->cache[cpu]);
    }
    out->slave_on = st->slave_on; out->slave_wait = st->slave_wait; out->in_slave = st->in_slave; out->master_ici = st->master_ici;
    out->scu_timer1_cycles = st->scu_timer1_cycles;
    out->cycles = st->cycles; out->slave_cycles = st->slave_cycles; out->bus_until = st->bus_until;
    out->memory_hash = st->memory_hash; out->frame = st->frame;
    out->ev_n = st->ev_n; out->ev_lost = st->ev_lost;
    memcpy(out->ev, st->ev, sizeof out->ev);
    out->video_phase = st->video_phase;
    out->scu_isource = st->scu_isource;
    out->sound_req = st->sound_req;
    out->dma_unsupported = st->dma_unsupported;
    out->divide_until[0] = st->divide_until[0]; out->divide_until[1] = st->divide_until[1];
    memcpy(&out->scsp_dsp, &st->scsp_dsp, sizeof out->scsp_dsp);
    memcpy(&out->scsp_snd, &st->scsp_snd, sizeof out->scsp_snd);
    // from `cdb` on, the two layouts carry the same fields in the same order (but for the on-chip block): copied per field
    {
        const SaturnCd *a = &st->cdb; SaturnCd *b = &out->cdb;
        b->hirq = a->hirq; b->status = a->status; b->xfer_kind = a->xfer_kind; b->fad = a->fad; b->play_end = a->play_end;
        memcpy(b->buf_fad, a->buf_fad, sizeof b->buf_fad);
        memcpy(b->filters, a->filters, sizeof b->filters);
        memcpy(b->partition_size, a->partition_size, sizeof b->partition_size);
        b->device_filter = a->device_filter; b->xfer_partition = a->xfer_partition;
        b->buf_count = a->buf_count; b->xfer_first = a->xfer_first; b->xfer_count = a->xfer_count;
        b->xfer_pos = a->xfer_pos; b->xfer_delete = a->xfer_delete; b->calc_words = a->calc_words;
        memcpy(b->inline_buf, a->inline_buf, sizeof b->inline_buf);
        b->dir_lba = a->dir_lba; b->dir_size = a->dir_size; b->dir_cycles = a->dir_cycles; b->dir_seek_cycles = a->dir_seek_cycles;
        b->dir_seek_fad = a->dir_seek_fad; b->dir_end_fad = a->dir_end_fad; b->root_cached = a->root_cached;
        b->commands = a->commands; b->unhandled = a->unhandled; b->last_unhandled = a->last_unhandled;
        b->seek_reference = a->seek_reference; b->pend_fad = a->pend_fad; b->pend_count = a->pend_count; b->pend_file = a->pend_file;
        b->irq_line = a->irq_line;
        memcpy(b->cmd_words, a->cmd_words, sizeof b->cmd_words);
        b->auth_cycles = a->auth_cycles; b->auth_seek_cycles = a->auth_seek_cycles; b->auth_type = a->auth_type;
        b->startup_cycles = a->startup_cycles; b->cmd_cycles = a->cmd_cycles; b->options = a->options; b->spin_wait = a->spin_wait;
        b->spin = a->spin; b->pace_acc = a->pace_acc; b->seek_cycles = a->seek_cycles; b->log_total = a->log_total;
        memcpy(b->log, a->log, sizeof b->log);
        b->cmd_partial = a->cmd_partial; b->results_read = a->results_read; b->report_cycles = a->report_cycles;
        b->end_detect_cycles = a->end_detect_cycles; b->end_pause_cycles = a->end_pause_cycles; b->end_efls = a->end_efls;
        b->delayed_hirq = a->delayed_hirq; b->delayed_hirq_cycles = a->delayed_hirq_cycles;
    }
    memcpy(out->wram, st->wram, sizeof out->wram);
    memcpy(out->sound, st->sound, sizeof out->sound); memcpy(out->scsp, st->scsp, sizeof out->scsp);
    memcpy(out->vdp1, st->vdp1, sizeof out->vdp1); memcpy(out->framebuffer, st->framebuffer, sizeof out->framebuffer);
    memcpy(out->vdp1_regs, st->vdp1_regs, sizeof out->vdp1_regs);
    out->vdp1_draw_fb = st->vdp1_draw_fb;
    memcpy(out->vdp2, st->vdp2, sizeof out->vdp2); memcpy(out->cram, st->cram, sizeof out->cram); memcpy(out->vdp2_regs, st->vdp2_regs, sizeof out->vdp2_regs);
    memcpy(out->smpc, st->smpc, sizeof out->smpc); memcpy(out->scu, st->scu, sizeof out->scu); memcpy(out->cd, st->cd, sizeof out->cd);
    {
        const SaturnScuDsp *a = &st->scu_dsp; SaturnScuDsp *b = &out->scu_dsp;
        memcpy(b->prog, a->prog, sizeof b->prog); memcpy(b->data, a->data, sizeof b->data);
        b->ac = a->ac; b->p = a->p; b->rx = a->rx; b->ry = a->ry; b->rao = a->rao; b->wao = a->wao;
        memcpy(b->ct, a->ct, sizeof b->ct);
        b->lop = a->lop; b->top = a->top; b->pc = a->pc; b->ra = a->ra; b->execute = a->execute; b->paused = a->paused; b->looped = a->looped;
        b->next = a->next; b->jump_pending = a->jump_pending; b->jump_target = a->jump_target;
        b->flag_z = a->flag_z; b->flag_s = a->flag_s; b->flag_v = a->flag_v; b->flag_c = a->flag_c; b->flag_end = a->flag_end;
        b->cycle_acc = a->cycle_acc; b->t0_until = a->t0_until;
    }
    memcpy(out->smem, st->smem, sizeof out->smem); memcpy(out->smpc_rtc, st->smpc_rtc, sizeof out->smpc_rtc);
    out->smpc_time_set = st->smpc_time_set; out->smpc_rtc_next = st->smpc_rtc_next;
    out->scu_timer0_count = st->scu_timer0_count; out->scu_timer1_value = st->scu_timer1_value;
    out->vdp1_manual_pending = st->vdp1_manual_pending; out->vdp1_erase_pending = st->vdp1_erase_pending; out->vdp1_erase_rot8 = st->vdp1_erase_rot8;
    out->vdp1_erase_tvm = st->vdp1_erase_tvm;
    out->vdp1_erase_ewlr = st->vdp1_erase_ewlr; out->vdp1_erase_ewrr = st->vdp1_erase_ewrr; out->vdp_vblank_seen = st->vdp_vblank_seen;
    out->vdp1_drawing = st->vdp1_drawing; out->vdp1_gpu = st->vdp1_gpu; out->scu_timer0_line = st->scu_timer0_line;
    out->vdp1_credit = st->vdp1_credit;
    out->vdp1_since = st->vdp1_since; out->vdp1_wait = st->vdp1_wait; out->vdp1_cur = st->vdp1_cur; out->vdp1_ret = st->vdp1_ret;
    out->vdp1_sys_x = st->vdp1_sys_x; out->vdp1_sys_y = st->vdp1_sys_y;
    out->vdp1_usr_x0 = st->vdp1_usr_x0; out->vdp1_usr_y0 = st->vdp1_usr_y0; out->vdp1_usr_x1 = st->vdp1_usr_x1; out->vdp1_usr_y1 = st->vdp1_usr_y1;
    out->vdp1_loc_x = st->vdp1_loc_x; out->vdp1_loc_y = st->vdp1_loc_y;
    out->smpc_done = st->smpc_done; out->smpc_sf_until = st->smpc_sf_until; out->smpc_last_vb = st->smpc_last_vb;
    out->smpc_opt_wait = st->smpc_opt_wait; out->smpc_opt_read = st->smpc_opt_read;
    for (unsigned ch = 0; ch < 2; ch++) {
        const SaturnDmaChannel *a = &st->dmac[ch]; SaturnDmaChannel *b = &out->dmac[ch];
        b->sar = a->sar; b->dar = a->dar; b->tcr = a->tcr; b->acc = a->acc; b->cost = a->cost; b->chcr = a->chcr; b->unit = a->unit;
        b->sstep = a->sstep; b->dstep = a->dstep; b->active = a->active;
    }
    out->master_nmi_pending = st->master_nmi_pending; out->smpc_reset_disabled = st->smpc_reset_disabled;
    out->intback_status = st->intback_status; out->intback_ports = st->intback_ports; out->intback_next = st->intback_next; out->intback_no_scan = st->intback_no_scan;
    out->smpc_dot352 = st->smpc_dot352; out->pad3d_enabled = st->pad3d_enabled;
    memcpy(out->pad3d_axes, st->pad3d_axes, sizeof out->pad3d_axes); memcpy(out->pad, st->pad, sizeof out->pad);
    memcpy(out->intback_latch, st->intback_latch, sizeof out->intback_latch);
    out->intback_latch3d = st->intback_latch3d; memcpy(out->intback_latch_axes, st->intback_latch_axes, sizeof out->intback_latch_axes);
    memcpy(out->backup, st->backup, sizeof out->backup);
    memcpy(out->bios_default_vectors, st->bios_default_vectors, sizeof out->bios_default_vectors);
    out->system_reset_pending = st->system_reset_pending;
    memcpy(&out->snd.d, &st->snd.d, sizeof out->snd.d); memcpy(&out->snd.a, &st->snd.a, sizeof out->snd.a);
    out->snd.pc = st->snd.pc; out->snd.usp = st->snd.usp; out->snd.sr = st->snd.sr; out->snd.on = st->snd.on; out->snd.stopped = st->snd.stopped;
    out->snd.budget = st->snd.budget; out->snd.sample_acc = st->snd.sample_acc;
    memcpy(&out->snd.timer_div, &st->snd.timer_div, sizeof out->snd.timer_div); memcpy(&out->snd.slot_pos, &st->snd.slot_pos, sizeof out->snd.slot_pos);
    out->snd.slot_on = st->snd.slot_on;
    memcpy(out->irqlog_total, st->irqlog_total, sizeof out->irqlog_total); memcpy(out->irqlog, st->irqlog, sizeof out->irqlog);
    out->dmalog_total = st->dmalog_total; memcpy(out->dmalog, st->dmalog, sizeof out->dmalog);
    memcpy(out->bios, st->bios, sizeof out->bios);
    memcpy(out->cart_ram, st->cart_ram, sizeof out->cart_ram);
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
