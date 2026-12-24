#include "saturn_hle_internal.h"
#include "saturn_devices.h"

#include <stdlib.h>
#include <string.h>

static uint32_t sign16(uint32_t v) { return (uint32_t)(int32_t)(int16_t)(v & 0xffffu); }

static int in_wram(uint32_t addr, uint32_t size)
{
    const uint32_t a = saturn_physical(addr);
    return (a >= SATURN_WRAM_H && a - SATURN_WRAM_H <= SATURN_WRAM_SIZE - size) ||
           (a >= SATURN_WRAM_L && a - SATURN_WRAM_L <= SATURN_WRAM_SIZE - size);
}

static void read_bytes(Saturn *s, uint32_t addr, uint8_t *out, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) out[i] = (uint8_t)saturn_bus_read(s, addr + i, 1);
}

static void write_bytes(Saturn *s, uint32_t addr, const uint8_t *in, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) saturn_bus_write(s, addr + i, 1, in[i]);
}

static void drain_device_cycles(Saturn *s, unsigned cycles)
{
    while (cycles) {
        const unsigned next = saturn_next_event(s);
        const unsigned step = cycles < next ? cycles : next;
        saturn_devices_tick(s, step);
        cycles -= step;
    }
}

static uint32_t hle_region_code(const Saturn *s, const SaturnHle *h)
{
    uint32_t region = h ? h->profile->region_default : 0x04u;
    if (h && h->image && h->image->disc && h->image->sector_size &&
        h->image->disc_size >= (size_t)h->image->sector_header + 0x50) {
        const uint8_t *id = h->image->disc + h->image->sector_header;
        static const char zones[] = "JT?UBK???A?EL";
        static const char priority[] = "UJKEBTAL";
        for (const char *w = priority; *w; w++) {
            int seen = 0;
            for (unsigned j = 0; j < 16; j++) seen |= id[0x40 + j] == (uint8_t)*w;
            if (!seen) continue;
            for (unsigned i = 0; i < 13; i++)
                if (zones[i] == *w) { region = i + 1u; return region; }
        }
    }
    return region;
}

static uint8_t hle_area_char(const SaturnHle *h)
{
    return h && h->profile ? (uint8_t)h->profile->area : (uint8_t)'U';
}

static void hle_init_scu_registers(Saturn *s)
{
    for (unsigned base = 0; base < 0x60; base += 0x20) {
        for (unsigned reg = 0; reg <= 0x10; reg += 4)
            saturn_bus_write(s, SATURN_SCU + base + reg, 4, 0);
        saturn_bus_write(s, SATURN_SCU + base + 0x14, 4, 7);
    }
    saturn_bus_write(s, SATURN_SCU + 0x60, 4, 0);
    saturn_bus_write(s, SATURN_SCU + 0x80, 4, 0);
    saturn_bus_write(s, SATURN_SCU + 0xb0, 4, 0x1ff01ff0u);
    saturn_bus_write(s, SATURN_SCU + 0xb4, 4, 0x1ff01ff0u);
    saturn_bus_write(s, SATURN_SCU + 0xb8, 4, 0x1fu);
    saturn_bus_write(s, SATURN_SCU + 0xa8, 4, 1);
    saturn_bus_write(s, SATURN_SCU + 0x90, 4, 0x3ff);
    saturn_bus_write(s, SATURN_SCU + 0x94, 4, 0x1ff);
    saturn_bus_write(s, SATURN_SCU + 0x98, 4, 0);
}

int saturn_hle_sys_chgsysck(Saturn *s, SaturnHle *h)
{
    SaturnCpu *c = &s->sh->cpu;
    const unsigned mode = c->r[4] & 1u;
    if (s->owed) saturn_flush(s);
    if (h->clock_wait) {
        /* The console sleeps until the NMI that ends the command: no interrupt, no picture, no second processor. */
        unsigned *step = saturn_hle_step(s, h);
        if (!*step) {
            *step = 1u + c->sr;
            h->wait_frame = (uint32_t)s->state.frame;
            c->sr |= 0xf0u;
            saturn_bus_write(s, SATURN_SMPC + 0x1f, 1, 0x03);
            saturn_bus_write(s, SATURN_SMPC + 0x1f, 1, 0x07);
            saturn_bus_write(s, SATURN_VDP2_REGS, 2, mode);
        }
        if ((uint32_t)s->state.frame - h->wait_frame < 3u) {
            s->extra_cycles += 256u;
            return HLE_RETURN_WAIT;
        }
        c->sr = *step - 1u;
        h->wait_pc = 0;
    }
    saturn_bus_write(s, SATURN_SMPC + 0x1f, 1, 0x1a);   /* RESDISA */
    saturn_bus_write(s, SATURN_SMPC + 0x1f, 1, 0x03);   /* SSHOFF */
    saturn_bus_write(s, SATURN_SMPC + 0x1f, 1, 0x07);   /* SNDOFF */
    saturn_bus_write(s, SATURN_SMPC + 0x1f, 1, mode ? SATURN_SMPC_CKCHG352 : SATURN_SMPC_CKCHG320);
    saturn_bus_write(s, SATURN_SCU + 0xa8, 4, 0);
    saturn_bus_write(s, SATURN_SCU + 0xb8, 4, 0);
    saturn_bus_write(s, SATURN_SCU + 0xc4, 4, 1);
    saturn_bus_write(s, 0x06000324u, 4, mode);
    saturn_bus_write(s, SATURN_VDP2_REGS, 2, mode);
    saturn_devices_tick(s, 300);
    /* The next command replaces CKCHG before its three frames are over: this service is what waits for it. */
    saturn_smpc_set_clock(s, (int)mode);
    saturn_bus_write(s, SATURN_SMPC + 0x1f, 1, 0);
    saturn_devices_tick(s, 300);

    c->r[0] = 0xffffff81u;
    c->r[1] = 0xfffffe10u;
    c->r[2] = 0;
    c->r[3] = 0x25f80000u;
    c->r[4] = mode;
    c->r[5] = 0x2010001fu;
    c->r[6] = c->sr;
    return HLE_RETURN_NORMAL;
}

int saturn_hle_sys_initscu(Saturn *s, SaturnHle *h)
{
    SaturnCpu *c = &s->sh->cpu;
    (void)h;
    if (s->owed) saturn_flush(s);
    hle_init_scu_registers(s);
    c->r[0] = 0;
    c->r[1] = c->vbr = 0x06000000u;
    c->r[3] = 0x25fe0060u;
    c->r[4] = saturn_hle_read32(s, 0x06000348u);
    c->r[5] = saturn_hle_read32(s, 0x06000340u);
    c->r[6] = 7;
    c->r[7] = c->gbr;
    c->pc = c->r[5];   /* tail-call the installed SYS_CHGSCUIM service */
    saturn_devices_tick(s, 1);
    s->deadline = 0;
    return HLE_RETURN_PC_SET;
}

static void hle_scu_write_masks(Saturn *s, uint32_t ims, uint32_t ist_source)
{
    SaturnCpu *c = &s->sh->cpu;
    const uint32_t old_sr = c->sr;
    c->sr = (c->sr & 0xffffff0fu) | 0x00f0u;
    saturn_bus_write(s, 0x06000348u, 4, ims);
    saturn_bus_write(s, SATURN_SCU + 0xa0, 4, ims);
    const uint32_t ist = sign16(ist_source);
    saturn_bus_write(s, SATURN_SCU + 0xa4, 4, ist);
    if ((int16_t)(ist_source & 0xffffu) >= 0)
        saturn_bus_write(s, SATURN_SCU + 0xa8, 4, 1);
    c->sr = old_sr;
}

int saturn_hle_sys_setscuim(Saturn *s, SaturnHle *h)
{
    SaturnCpu *c = &s->sh->cpu;
    const uint32_t mask = c->r[4];
    hle_scu_write_masks(s, mask, mask);
    c->r[0] = sign16(mask);
    if (h) h->events++;
    return HLE_RETURN_NORMAL;
}

int saturn_hle_sys_chgscuim(Saturn *s, SaturnHle *h)
{
    SaturnCpu *c = &s->sh->cpu;
    const uint32_t and_mask = c->r[4], or_mask = c->r[5];
    const uint32_t shadow = saturn_hle_read32(s, 0x06000348u);
    const uint32_t ims = (shadow & and_mask) | or_mask;
    hle_scu_write_masks(s, ims, and_mask | or_mask);
    c->r[0] = sign16(and_mask | or_mask);
    if (h) h->events++;
    return HLE_RETURN_NORMAL;
}

int saturn_hle_sys_getscuim(Saturn *s, SaturnHle *h)
{
    (void)h;
    s->sh->cpu.r[0] = saturn_hle_read32(s, 0x06000348u);
    return HLE_RETURN_NORMAL;
}

int saturn_hle_sys_fill(Saturn *s, SaturnHle *h)
{
    SaturnCpu *c = &s->sh->cpu;
    const uint32_t dst = c->r[4], count = c->r[5], value = c->r[6];
    (void)h;
    if (count && !in_wram(dst, count)) { c->r[0] = 0; return HLE_RETURN_NORMAL; }
    for (uint32_t i = 0; i < count; i++) saturn_bus_write(s, dst + i, 1, value & 0xffu);
    c->r[0] = dst + count;
    return HLE_RETURN_NORMAL;
}

int saturn_hle_sys_copy(Saturn *s, SaturnHle *h)
{
    SaturnCpu *c = &s->sh->cpu;
    const uint32_t dst = c->r[4], src = c->r[5], count = c->r[6];
    (void)h;
    if (count && (!in_wram(dst, count) || !in_wram(src, count))) { c->r[0] = 0; return HLE_RETURN_NORMAL; }
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t byte = saturn_bus_read(s, src + i, 1);
        saturn_bus_write(s, dst + i, 1, byte);
    }
    c->r[0] = dst + count;
    return HLE_RETURN_NORMAL;
}

int saturn_hle_sys_clear_ist(Saturn *s, SaturnHle *h)
{
    saturn_hle_write32(s, HLE_IST_CLEAR, 0);
    saturn_bus_write(s, SATURN_SCU + 0xa4, 4, 0);
    s->sh->irq_pending &= ~((1u << SATURN_IRQ_COUNT) - 1u | 1u << SATURN_IRQ_SPRITE | 1u << SATURN_IRQ_EXT0);
    s->sh->cpu.r[0] = 0;
    (void)h;
    return HLE_RETURN_NORMAL;
}

int saturn_hle_sys_chguipr(Saturn *s, SaturnHle *h)
{
    SaturnCpu *c = &s->sh->cpu;
    const uint32_t src = c->r[4], dst = HLE_MASK_TABLE;
    (void)h;
    for (unsigned i = 0; i < 32; i++) {
        const uint32_t v = saturn_bus_read(s, src + i * 4u, 4);
        saturn_bus_write(s, dst + i * 4u, 4, v);
    }
    c->r[0] = dst + 32u * 4u;
    return HLE_RETURN_NORMAL;
}

static int vector_target(Saturn *s, const SaturnCpu *c, uint32_t num,
                         uint32_t *slot, unsigned *index)
{
    /* BIOS $06000784 scales the whole index by four. In particular,
       $94 selects the slave entry at VBR+$250, not exception $14. */
    const uint32_t idx = num & 0xffu;
    if (num & ~0x1ffu) return 0;
    const uint32_t base = (num & 0x100u && !s->state.in_slave) ? HLE_SLAVE_VBR : c->vbr;
    *slot = base + idx * 4u;
    *index = idx;
    return 1;
}

/* SYS_GETSINT: vector registered in the ordinary VBR table (master or slave with Num+$100). */
int saturn_hle_sys_getuint(Saturn *s, SaturnHle *h)
{
    SaturnCpu *c = &s->sh->cpu;
    uint32_t slot = 0; unsigned idx = 0;
    (void)h;
    c->r[0] = vector_target(s, c, c->r[4], &slot, &idx) ? saturn_bus_read(s, slot, 4) : 0;
    return HLE_RETURN_NORMAL;
}

/* SYS_GETUINT: SCU interrupt routine table at $06000900 + vector*4. */
int saturn_hle_sys_getuint_default(Saturn *s, SaturnHle *h)
{
    SaturnCpu *c = &s->sh->cpu;
    const uint32_t idx = c->r[4];
    (void)h;
    c->r[0] = idx >= 0x40u && idx <= 0x5fu ? saturn_bus_read(s, 0x06000900u + idx * 4u, 4) : 0;
    return HLE_RETURN_NORMAL;
}

/* SYS_SETSINT: handler 0 restores the default (SCU default routine or dummy RTE). */
int saturn_hle_sys_setuint(Saturn *s, SaturnHle *h)
{
    SaturnCpu *c = &s->sh->cpu;
    const uint32_t num = c->r[4];
    uint32_t handler = c->r[5], slot = 0;
    unsigned idx = 0;
    if (!vector_target(s, c, num, &slot, &idx)) { c->r[0] = 0; return HLE_RETURN_NORMAL; }
    if (!handler) handler = saturn_hle_default_vector_entry(h ? h->profile->id : SATURN_BIOS_US_100A, idx);
    saturn_bus_write(s, slot, 4, handler);
    c->r[0] = handler;
    return HLE_RETURN_NORMAL;
}

/* SYS_SETUINT: handler 0 installs the default dummy SCU handler. */
int saturn_hle_sys_setuint_default(Saturn *s, SaturnHle *h)
{
    SaturnCpu *c = &s->sh->cpu;
    const uint32_t idx = c->r[4];
    uint32_t handler = c->r[5];
    (void)h;
    if (idx < 0x40u || idx > 0x5fu) { c->r[0] = 0; return HLE_RETURN_NORMAL; }
    if (!handler) handler = HLE_DEFAULT_HANDLER;
    saturn_bus_write(s, 0x06000900u + idx * 4u, 4, handler);
    c->r[0] = handler;
    return HLE_RETURN_NORMAL;
}

int saturn_hle_sys_tassem(Saturn *s, SaturnHle *h)
{
    SaturnCpu *c = &s->sh->cpu;
    const uint32_t addr = 0x06000b00u + c->r[4];
    const uint8_t old = (uint8_t)saturn_bus_read(s, addr, 1);
    saturn_bus_write(s, addr, 1, old | 0x80u);
    c->r[0] = old == 0 ? 1u : 0u;   /* SH-2 TAS sets T when the byte was zero */
    (void)h;
    return HLE_RETURN_NORMAL;
}

int saturn_hle_sys_clrsem(Saturn *s, SaturnHle *h)
{
    SaturnCpu *c = &s->sh->cpu;
    const uint32_t addr = 0x06000b00u + c->r[4];
    saturn_bus_write(s, addr, 1, 0);
    c->r[0] = 0x06000b00u;
    (void)h;
    return HLE_RETURN_NORMAL;
}

/* Unused entries of the public table. */
int saturn_hle_sys_none(Saturn *s, SaturnHle *h)
{
    (void)h;
    s->sh->cpu.r[0] = 0xffffffffu;
    return HLE_RETURN_NORMAL;
}

int saturn_hle_sys_trivial(Saturn *s, SaturnHle *h)
{
    (void)h;
    s->sh->cpu.r[0] = 0;
    return HLE_RETURN_NORMAL;
}

/* Region/language/clock helpers exposed by the work-area table. */
int saturn_hle_sys_region(Saturn *s, SaturnHle *h)
{
    s->sh->cpu.r[0] = hle_region_code(s, h);
    s->sh->cpu.r[1] = hle_area_char(h);
    return HLE_RETURN_NORMAL;
}

int saturn_hle_sys_getsysck(Saturn *s, SaturnHle *h)
{
    (void)h;
    s->sh->cpu.r[0] = saturn_hle_read32(s, 0x06000324u) & 1u;
    return HLE_RETURN_NORMAL;
}

int saturn_hle_sys_reset_priority(Saturn *s, SaturnHle *h)
{
    (void)h;
    for (unsigned i = 0; i < 32; i++)
        saturn_bus_write(s, 0x06000a00u + i * 4u, 4, HLE_DEFAULT_HANDLER);
    s->sh->cpu.r[0] = HLE_DEFAULT_HANDLER;
    return HLE_RETURN_NORMAL;
}

int saturn_hle_sys_init_helper(Saturn *s, SaturnHle *h)
{
    SaturnCpu *c = &s->sh->cpu;
    const uint32_t mode = c->r[4] & 1u;
    if (saturn_hle_sys_chgsysck(s, h) == HLE_RETURN_WAIT) return HLE_RETURN_WAIT;
    hle_init_scu_registers(s);
    saturn_bus_write(s, 0x06000324u, 4, mode);
    c->r[0] = 0;
    return HLE_RETURN_NORMAL;
}

int saturn_hle_sys_execdmp(Saturn *s, SaturnHle *h)
{
    /* SYS_EXECDMP gives the console back to its player and never returns.  There is no player here: the master waits in the
       idle loop, and the disc starts again at the next frame.  Measured on the US 1.01 image: the player clears both work RAMs,
       keeps the SMPC settings and waits; its first button (A) starts the disc with this same stack, SR and clock. */
    h->shell_entered = 1;
    h->relaunch = saturn_hle_disc_starts(h->image);
    h->events++;
    s->sh->cpu.sr = 0xf0u;
    s->sh->cpu.pc = HLE_SLAVE_IDLE;
    return HLE_RETURN_PC_SET;
}

/* The word a program calls to have the processor as it was at power-on: the cache purged then on, the on-chip timers, interrupt
   levels and DMA channels at rest, a stack at $06002000; the drive is reset last.  The SCU and the VDPs are left alone. */
int saturn_hle_sys_public_init(Saturn *s, SaturnHle *h)
{
    SaturnCpu *c = &s->sh->cpu;
    c->r[15] = 0x06001ffcu;   /* one word is pushed and never taken back */
    saturn_bus_write(s, c->r[15], 4, c->r[7]);
    for (unsigned i = 0; i < 4; i++) saturn_bus_write(s, 0xfffffe92u, 1, 0x10);
    for (unsigned i = 0; i < 4; i++) saturn_bus_write(s, 0xfffffe92u, 1, 0x01);
    for (unsigned base = 0xffffff40u; base <= 0xffffff60u; base += 0x20u)
        for (unsigned r = 0; r <= 8; r += 2) saturn_bus_write(s, base + r, 2, 0);
    for (unsigned r = 0; r <= 8; r += 2) saturn_bus_write(s, 0xffffff70u + r, 2, 0);
    saturn_bus_write(s, 0xfffffe71u, 1, 0);
    saturn_bus_write(s, 0xfffffe72u, 1, 0);
    for (unsigned ch = 0; ch < 2; ch++) {
        const uint32_t at = 0xffffff80u + ch * 0x10u;
        saturn_bus_write(s, at, 4, 0);
        saturn_bus_write(s, at + 4, 4, 0);
        saturn_bus_write(s, at + 8, 4, 1);
        (void)saturn_bus_read(s, at + 12, 4);   /* the end flag only clears once read */
        saturn_bus_write(s, at + 12, 4, 0);
    }
    saturn_bus_write(s, 0xffffff08u, 4, 0);
    (void)saturn_bus_read(s, 0xffffffb0u, 4);
    saturn_bus_write(s, 0xffffffb0u, 4, 0);
    (void)h;
    c->r[4] = 3;
    c->pc = saturn_bus_read(s, 0x060002dcu, 4);   /* through the vector: a program may have put its own service there */
    return HLE_RETURN_PC_SET;
}

/* Slot 3: the licence font. 256 characters of 8 x 16 dots, one bit a dot, are
   left in work RAM at $06000E20, then expanded to 4-bit cells (colour 13) at the
   start of VDP2 VRAM: character c owns cells 2c (top) and 2c + 1 (bottom).
   The shapes are the ones authored for the HLE screens. */
#define HLE_FONT_1BPP 0x06000e20u
int saturn_hle_sys_public_font(Saturn *s, SaturnHle *h)
{
    static const uint8_t pair[4] = { 0x00, 0x0d, 0xd0, 0xdd };
    (void)h;
    for (unsigned ch = 0; ch < 256; ch++)
        for (unsigned row = 0; row < 16; row++) {
            const uint8_t bits = saturn_hle_glyph_row(ch, row);
            const uint32_t at = ch * 16u + row;
            saturn_bus_write(s, HLE_FONT_1BPP + at, 1, bits);
            for (unsigned k = 0; k < 4; k++)
                saturn_bus_write(s, 0x25e00000u + at * 4u + k, 1, pair[bits >> (6 - 2 * k) & 3]);
        }
    s->sh->cpu.r[0] = 0;
    return HLE_RETURN_NORMAL;
}

/* One line of licence text: the top cells, then the bottom ones a row below. */
static void licence_line(Saturn *s, uint32_t cell, const uint8_t *text)
{
    for (; *text; text++, cell += 2) {
        saturn_bus_write(s, cell, 2, (uint32_t)*text * 2u);
        saturn_bus_write(s, cell + 0x80u, 2, (uint32_t)*text * 2u + 1u);
    }
}

/* Slot 4: the licence notice, R4 = 20 then 12 characters, R5 = the name of the
   company (ends with a zero), in the NBG page at $25E06000. PAL is two rows lower. */
int saturn_hle_sys_public_text(Saturn *s, SaturnHle *h)
{
    SaturnCpu *c = &s->sh->cpu;
    const uint32_t down = saturn_hle_read32(s, 0x06000248u) & 0x800u ? 0x100u : 0u;
    uint8_t line[41];
    (void)h;
    read_bytes(s, c->r[4], line, 20);
    line[20] = 0;
    licence_line(s, 0x25e06988u + down, line);
    read_bytes(s, c->r[4] + 20, line, 12);
    line[12] = 0;
    licence_line(s, 0x25e06988u + down + 42u, line);
    unsigned n = 0;
    while (n < sizeof line - 1 && (line[n] = (uint8_t)saturn_bus_read(s, c->r[5] + n, 1)) != 0) n++;
    line[n] = 0;
    licence_line(s, 0x25e06b14u + down, line);
    c->r[0] = 0;
    return HLE_RETURN_NORMAL;
}

/* Slot 5: the end of a disc's security code. Interrupts masked, the stack back
   at [$060002A8] or $06002000, then the clear routine published at [$06000234]
   over $06000D00-$06001FFF; the caller then starts its program. Devices are
   left as they are. A program that replaced the clear routine gets the call. */
int saturn_hle_sys_public_reset(Saturn *s, SaturnHle *h)
{
    SaturnCpu *c = &s->sh->cpu;
    const uint32_t clear = saturn_hle_read32(s, 0x06000234u), stack = saturn_hle_read32(s, 0x060002a8u);
    (void)h;
    c->sr = 0xf0u;
    c->r[15] = stack ? stack : 0x06002000u;
    c->r[4] = 0;
    if (clear >= 0x06000000u && !(clear & 1u)) {
        c->pc = clear;
        return HLE_RETURN_PC_SET;
    }
    for (uint32_t at = 0x06000d00u; at < 0x06002000u; at += 4) saturn_hle_write32(s, at, 0);
    return HLE_RETURN_NORMAL;
}

int saturn_hle_sys_lzss(Saturn *s, SaturnHle *h)
{
    SaturnCpu *c = &s->sh->cpu;
    const uint32_t src = c->r[4], dest_slot = c->r[5];
    uint32_t dst = saturn_hle_read32(s, dest_slot);
    uint32_t cap = c->r[6];
    (void)h;
    if (!in_wram(src, 2) || !in_wram(dest_slot, 4) || !dst || cap > SATURN_WRAM_SIZE) { c->r[0] = 0; return HLE_RETURN_NORMAL; }
    const uint32_t header = ((uint32_t)saturn_bus_read(s, src, 1) << 8) | saturn_bus_read(s, src + 1, 1);
    uint32_t in = src + 2;
    if (!(header & 1u)) {
        const uint32_t size = header >> 4;
        if (!in_wram(dst, size) || size > cap) { c->r[0] = 0; return HLE_RETURN_NORMAL; }
        for (uint32_t i = 0; i < size; i++) saturn_bus_write(s, dst + i, 1, saturn_bus_read(s, in + i, 1));
        saturn_hle_write32(s, dest_slot, dst + size);
        c->r[0] = 1;
        return HLE_RETURN_NORMAL;
    }
    /* LZSS stream: alternating flag bytes and literal/back-reference tokens.
       This is the standard 4 KiB ring codec used by the BIOS; bounds keep
       malformed inputs from leaving work RAM. */
    uint8_t ring[0x1000];
    memset(ring, 0, sizeof ring);
    uint32_t ring_pos = 0x0feeu;
    uint32_t out = 0;
    uint8_t flags = 0;
    unsigned bits = 0;
    while (out < cap) {
        if (!bits) { flags = (uint8_t)saturn_bus_read(s, in++, 1); bits = 8; }
        if (flags & 1u) {
            const uint8_t b = (uint8_t)saturn_bus_read(s, in++, 1);
            ring[ring_pos] = b; ring_pos = (ring_pos + 1u) & 0xfffu;
            if (!in_wram(dst + out, 1)) break;
            saturn_bus_write(s, dst + out++, 1, b);
        } else {
            const uint8_t lo = (uint8_t)saturn_bus_read(s, in++, 1);
            const uint8_t hi = (uint8_t)saturn_bus_read(s, in++, 1);
            const uint32_t pos = (uint32_t)lo | ((uint32_t)(hi & 0xf0u) << 4);
            unsigned len = (hi & 0x0fu) + 2u;
            if (len > cap - out) len = cap - out;
            for (unsigned k = 0; k < len; k++) {
                const uint8_t b = ring[(pos + k) & 0xfffu];
                ring[ring_pos] = b; ring_pos = (ring_pos + 1u) & 0xfffu;
                if (!in_wram(dst + out, 1)) break;
                saturn_bus_write(s, dst + out++, 1, b);
            }
        }
        flags >>= 1; bits--;
    }
    saturn_hle_write32(s, dest_slot, dst + out);
    c->r[0] = 1;
    return HLE_RETURN_NORMAL;
}

int saturn_hle_svc_legacy_420(Saturn *s, SaturnHle *h)
{
    s->state.master_nmi_pending = 0;
    s->sh->cpu.r[0] = 0;
    if (h) h->events++;
    return HLE_RETURN_NORMAL;
}

int saturn_hle_svc_legacy_1cf4(Saturn *s, SaturnHle *h)
{
    /* Default SCU VBlank handler: acknowledge source 0 in IST and the latch. */
    s->sh->irq_pending &= ~(1u << 0);
    const uint32_t ist = saturn_hle_read32(s, SATURN_SCU + 0xa4) & ~1u;
    saturn_bus_write(s, SATURN_SCU + 0xa4, 4, ist);
    s->sh->cpu.r[0] = 0;
    if (h) h->events++;
    return HLE_RETURN_NORMAL;
}

int saturn_hle_svc_vblank(Saturn *s, SaturnHle *h)
{
    return saturn_hle_svc_legacy_1cf4(s, h);
}

int saturn_hle_svc_legacy_wram_646(Saturn *s, SaturnHle *h)
{
    (void)h;
    s->sh->cpu.r[0] = 0;
    return HLE_RETURN_NORMAL;
}
