#include "saturn_devices.h"
#include "saturn_scudsp.h"
#include "saturn_vdp.h"
#include "saturn_hle.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// NTSC video cadence for polling and VBlank events.  The VDP2 H counter divides the line into four-clock
// dots: 427 in 320/352-dot mode and 455 in 640/704-dot mode (Saturnus vdp2.cpp HTimings).  One frame is 263
// lines, so the CPU budget of a movie frame depends on TVMD.HRESO just like the hardware counter.
unsigned saturn_line_cycles(const Saturn *s)
{
    return ((s->state.vdp2_regs[1] & 1u) ? 455u : 427u) * 4u;
}
static uint8_t smpc_area_code(const Saturn *s);
// PAL follows the SMPC area code like Saturnus ss.cpp (SMPC_AREA__PAL_MASK: Asia A, Europe C, Latin America D): 313 lines at 50 Hz.
// The area code is a pure function of the disc, so the answer is cached per disc image.
int saturn_is_pal(const Saturn *s)
{
    static const uint8_t *disc;
    static int pal = -1;
    if (pal < 0 || disc != s->disc) {
        const unsigned a = smpc_area_code(s);
        pal = a == 0xau || a == 0xcu || a == 0xdu;
        disc = s->disc;
    }
    return pal;
}
unsigned saturn_frame_lines(const Saturn *s) { return saturn_is_pal(s) ? 313u : 263u; }
unsigned saturn_frame_cycles(const Saturn *s) { return saturn_frame_lines(s) * saturn_line_cycles(s); }
// CPU cycles in one second of console time: 60 frames NTSC, 50 PAL.
static uint64_t second_cycles(const Saturn *s) { return (saturn_is_pal(s) ? 50u : 60u) * (uint64_t)saturn_frame_cycles(s); }
// TVMD.VRES selects the active lines per field, even in double density.
static unsigned active_lines(const Saturn *s)
{
    const unsigned vres = (s->state.vdp2_regs[1] >> 4) & 3u;
    return vres == 0 ? 224u : vres == 1 ? 240u : 256u;
}
// The SCU VBlank-IN source and the SMPC VB input are asserted at the end of the bottom border, not
// at the end of the active display: Saturnus VTimings ends the bottom border at line 232 for the
// 224-line modes and 240 for the 240-line ones, and the measured VB edge is the next line.  On the
// NiGHTS replay that is phase 397964 in 320-dot mode and 424069 in 352-dot mode (233 * 1820),
// against 407680 here before; the interrupt fires there (src=0, vector 64).
static unsigned vblank_line(const Saturn *s)
{
    const unsigned vres = (s->state.vdp2_regs[1] >> 4) & 3u;
    if (saturn_is_pal(s)) return vres == 0 ? 257u : vres == 1 ? 265u : 273u;   // Saturnus PAL VTimings: bottom blanking begin + 1
    return (vres & 1u) ? 241u : 233u;
}
// Experimental: raise SCU source 2 on every line of the frame (the hblank pin toggles on the
// 263 lines, borders and VBlank included — the Mednafen oracle keeps the HPhase machine running
// through VBlank) instead of the end of the 224 visible lines only.  Tried for a TAS sync, it
// did not turn out to be the desync cause: off by default.
#ifndef SATURN_HBLANK_EVERY_LINE
#define SATURN_HBLANK_EVERY_LINE 0
#endif
#define DMA_INDIRECT (1u << 24)
#define SCU_IMS (SATURN_SCU + 0xa0)
#define SCU_IST (SATURN_SCU + 0xa4)

// VDP2 register write that skips the bus when the byte already holds the value (the beam registers are refreshed every instruction).
static void vdp2reg_set(Saturn *s, unsigned index, uint8_t value)
{
    if (s->state.vdp2_regs[index] != value) saturn_poke_state(s, offsetof(SaturnStateDump, vdp2_regs) + index, value);
}

/* HCNT (+$08), VCNT (+$0A) and the HBLANK, odd field and PAL bits of TVSTAT at `phase` of the frame: a dot lasts four
 * cycles of a 320/352 mode, HBLANK is set once the visible dots of the line are drawn (320 or 352).  The odd field bit is set outside
 * interlace; in the interlace modes (TVMD bits 7-6) it alternates with the field (ST-058 2.5). */
static void beam_write(Saturn *s, uint32_t line, uint32_t pos)
{
    const uint32_t dot = pos >> 2;
    vdp2reg_set(s, 0x0a, (uint8_t)(line >> 8));
    vdp2reg_set(s, 0x0b, (uint8_t)line);
    // ST-058 table 2.3: the 320/352 modes hold the dot in HCT9-HCT1 (HCT0 invalid), the 640/704 modes hold
    // their own dot, twice as fine, in HCT9-HCT0.  The 31 kHz monitor modes are not modelled.
    const uint32_t hcnt = (s->state.vdp2_regs[1] & 2u) ? pos >> 1 : dot << 1;
    vdp2reg_set(s, 0x08, (uint8_t)(hcnt >> 8));
    vdp2reg_set(s, 0x09, (uint8_t)hcnt);
    const unsigned odd = (s->state.vdp2_regs[1] & 0x80u) ? (unsigned)(~s->state.frame & 1u) : 1u;
    const uint8_t tv = (uint8_t)((s->state.vdp2_regs[5] & ~3u) | odd << 1 | (unsigned)saturn_is_pal(s));   // bit 1 = ODD, 0 = PAL
    const uint32_t active_dots = (s->state.vdp2_regs[1] & 1u) ? 352u : 320u;
    vdp2reg_set(s, 5, dot >= active_dots ? (tv | 4u) : (tv & ~4u));
}

#ifdef SATURN_PORT
/* The port computes these when they are looked at, not at every tick. */
void saturn_beam_sync(Saturn *s)
{
    if (!s->port.beam_stale) return;
    s->port.beam_stale = 0;
    const uint32_t lc = saturn_line_cycles(s), phase = s->state.video_phase;
    beam_write(s, phase / lc, phase % lc);
}
#endif

static uint32_t peek32(const Saturn *s, uint32_t addr)
{
    if (addr - SATURN_SCU <= sizeof s->state.scu - 4u) {   // the SCU's registers, read at every line
        const uint8_t *at = s->state.scu + (addr - SATURN_SCU);
        return (uint32_t)at[0] << 24 | (uint32_t)at[1] << 16 | (uint32_t)at[2] << 8 | at[3];
    }
    uint32_t value = 0;
    for (unsigned i = 0; i < 4; i++) value = (value << 8) | saturn_peek(s, addr + i);
    return value;
}

static void poke32(Saturn *s, uint32_t addr, uint32_t value)
{
    for (unsigned i = 0; i < 4; i++) saturn_poke(s, addr + i, value >> (24 - i * 8));
}

static uint32_t peek_long(const Saturn *s, uint32_t a)
{
    return (uint32_t)saturn_peek(s, a) << 24 | (uint32_t)saturn_peek(s, a + 1) << 16 | (uint32_t)saturn_peek(s, a + 2) << 8 | saturn_peek(s, a + 3);
}

static void ici_apply(uint8_t *onchip, uint32_t *pending)
{
    onchip[0x18] = onchip[0x12];   // the capture copies FRC into ICR (SH7604 11.2.3)
    onchip[0x19] = onchip[0x13];
    onchip[0x11] |= 0x80;   // FTCSR.ICF
    if (onchip[0x10] & 0x80) *pending |= 1u << SATURN_IRQ_FRT_ICI;   // TIER.ICIE
}

static void slave_hle_start(Saturn *s)
{
    const uint32_t entry = peek_long(s, 0x06000250u);
    // The seeded BIOS points here at its default idle loop.
    s->state.slave_wait = !entry || entry == 0x06000646u;
    {   // diagnostic: DEEPEEL_SAT_SLAVEDBG=1 logs the slave entry chosen at power-on
        static int sd = -1;
        if (sd < 0) sd = getenv("DEEPEEL_SAT_SLAVEDBG") != NULL;
        if (sd) fprintf(stderr, "slave start frame=%llu entry=%08x wait=%u\n",
                        (unsigned long long)s->state.frame, entry, s->state.slave_wait);
    }
    if (s->state.slave_wait) return;
    SaturnCpu *cpu = &s->state.sh2[1].cpu;
    cpu->pc = entry;
    cpu->vbr = 0x06000400u;
    const uint32_t sp = peek_long(s, 0x060002acu);
    cpu->r[15] = sp ? sp : 0x06001000u;
}

// A write at $01000000.. (MINIT) triggers the FRT input capture of the slave, one at $01800000.. (SINIT) the master's.
void saturn_ici(Saturn *s, int to_slave)
{
    if (!!s->state.in_slave == !!to_slave) { ici_apply(s->sh->onchip, &s->sh->irq_pending); return; }   // the running CPU's own FRT
    if (!to_slave) { s->state.master_ici = 1; return; }   // the master is parked: delivered when the slave's step ends
    SaturnSh2 *p = &s->state.sh2[1];
    ici_apply(p->onchip, &p->irq_pending);
    if (s->state.slave_on && s->state.slave_wait) slave_hle_start(s);
}

static uint32_t scu_status_bit(unsigned source)
{
    if (source == SATURN_IRQ_EXT0) return 1u << 16;
    if (source == SATURN_IRQ_SPRITE) return 1u << 13;
    return source < SATURN_IRQ_COUNT ? 1u << source : 0;
}

#ifndef SAT_SCU_LATCH
#define SAT_SCU_LATCH 1   // Saturnus behaviour; 0 gives the plain status bit of Ymir
#endif
#if SAT_SCU_LATCH
// Saturnus SCU (RecalcMasterIntOut): the highest-priority unmasked pending source is moved out of IPending into a
// latch (ILevel/IVec) the master takes when its SR mask allows; while the latch is held no other SCU source is
// presented, and the source can assert again into IPending behind it.  A game that keeps interrupts masked over two
// VBlanks therefore gets two VBlank-IN interrupts, where a plain status bit would give one.
#define SCU_SOURCES (((1u << SATURN_IRQ_COUNT) - 1) | 1u << SATURN_IRQ_SPRITE | 1u << SATURN_IRQ_EXT0)
static void scu_latch_update(Saturn *s)
{
    if (s->state.scu_isource || s->state.in_slave) return;
    const uint8_t *scu = s->state.scu + 0xa0;
    const uint32_t ims = (uint32_t)scu[0] << 24 | (uint32_t)scu[1] << 16 | (uint32_t)scu[2] << 8 | scu[3];
    uint32_t internal = s->sh->irq_pending & ~ims & ((1u << SATURN_IRQ_COUNT) - 1);
    if (!internal && !(ims & 0x2000u)) internal = s->sh->irq_pending & (1u << SATURN_IRQ_SPRITE);
    const uint32_t ext = (ims & 0x8000u) ? 0 : s->sh->irq_pending & (1u << SATURN_IRQ_EXT0);
    unsigned src = internal ? (unsigned)__builtin_ctz(internal) : 99u;
    if (ext && (src == 99u || saturn_irq_level(s, SATURN_IRQ_EXT0) > saturn_irq_level(s, src))) src = SATURN_IRQ_EXT0;
    if (src == 99u) return;
    s->state.scu_isource = (uint8_t)(src + 1);
    s->sh->irq_pending &= ~(1u << src);
    poke32(s, SCU_IST, peek32(s, SCU_IST) & ~scu_status_bit(src));
}
#else
#define scu_latch_update(s) ((void)0)
#endif

/* The slave's own HBlank-in (IRL2, vector $41) and VBlank-in (IRL6, vector $43) requests, not gated by the SCU
 * (Sega "Using Dual CPUs on the SEGA SATURN" 2.3).  They are levels held for the blank period; here each blank asks
 * once, and only a slave whose SR mask lets it in (a request its mask holds off would stop its wait loops from being
 * skipped for nothing). */
static void slave_blank_irq(Saturn *s, unsigned source, unsigned level)
{
    SaturnSh2 *p = &s->state.sh2[1];
    if (s->state.slave_on && !s->state.slave_wait && ((p->cpu.sr >> 4) & 15u) < level) p->irq_pending |= 1u << source;
}

static void raise_irq(Saturn *s, unsigned source)
{
    s->sh->irq_pending |= 1u << source;
    poke32(s, SCU_IST, peek32(s, SCU_IST) | scu_status_bit(source));
    scu_latch_update(s);
}

#ifdef SATURN_NATIVE_SYNC
/* Under the true port a compatible DMA copies its block at once; its end interrupt arrives when the transfer
 * would have finished, so the code between the start and the end still sees the "running" state. */
void saturn_dma_end_schedule(Saturn *s, unsigned source, uint64_t cycles)
{
    const uint64_t due = s->state.cycles + s->port.owed + cycles;
    unsigned slot = 8;
    for (unsigned i = 0; i < 8; i++) if (!s->port.dma_end[i].live) { slot = i; break; }
    if (slot == 8) {   /* queue full: fire now rather than lose the event */
        raise_irq(s, source);
        return;
    }
    s->port.dma_end[slot].due = due;
    s->port.dma_end[slot].source = (uint8_t)source;
    s->port.dma_end[slot].live = 1;
    s->port.quiet = 0;
}

uint64_t saturn_dma_end_next(const Saturn *s)
{
    uint64_t next = UINT64_MAX;
    for (unsigned i = 0; i < 8; i++)
        if (s->port.dma_end[i].live && s->port.dma_end[i].due < next) next = s->port.dma_end[i].due;
    return next;
}

void saturn_dma_end_process(Saturn *s, uint64_t now)
{
    for (int pass = 0; pass < 8; pass++) {
        int found = -1;
        for (unsigned i = 0; i < 8; i++)
            if (s->port.dma_end[i].live && s->port.dma_end[i].due <= now) { found = (int)i; break; }
        if (found < 0) break;
        const unsigned source = s->port.dma_end[found].source;
        s->port.dma_end[found].live = 0;
        raise_irq(s, source);
    }
}
#endif

// SCU source 5: the DSP finished with ENDI.  A status read drops the line again.
void saturn_scu_dsp_irq(Saturn *s) { raise_irq(s, 5); }
void saturn_scu_dsp_clear_irq(Saturn *s)
{
    s->sh->irq_pending &= ~(1u << 5);
    poke32(s, SCU_IST, peek32(s, SCU_IST) & ~(1u << 5));
}

void saturn_raise_ext0(Saturn *s)
{
    raise_irq(s, SATURN_IRQ_EXT0);
}

void saturn_irq_ack(Saturn *s, unsigned source)
{
#if SAT_SCU_LATCH
    if (!s->state.in_slave && s->state.scu_isource == source + 1u) { s->state.scu_isource = 0; scu_latch_update(s); return; }
#endif
    s->sh->irq_pending &= ~(1u << source);
    const uint32_t mask = scu_status_bit(source);
    if (mask) poke32(s, SCU_IST, peek32(s, SCU_IST) & ~mask);
}

// SH7604 INTC: the watchdog level is IPRA bits 7-4 ($FFFFFEE2), its vector VCRWDT bits 14-8 ($FFFFFEE4).
unsigned saturn_irq_level(const Saturn *s, unsigned source)
{
    if (source == SATURN_IRQ_EXT0) return 7;   // SCU A-bus external interrupt 0
    if (source == SATURN_IRQ_SPRITE) return 2;   // SCU draw end
    if (source == SATURN_IRQ_SLAVE_VBLANK) return 6;
    if (source == SATURN_IRQ_SLAVE_HBLANK) return 2;
    if (source == SATURN_IRQ_DIVU) return s->sh->onchip[0xe2] >> 4;   // IPRA high byte: DIVU 15-12
    if (source >= SATURN_IRQ_FRT_ICI) return s->sh->onchip[0x60] & 15;   // IPRB high byte: FRT 11-8
    if (source == SATURN_IRQ_WDT) return (s->sh->onchip[0xe3] >> 4) & 15;   // IPRA low byte: WDT 7-4
    if (source > SATURN_IRQ_WDT) return s->sh->onchip[0xe2] & 15;   // IPRA high byte: DMAC 11-8
    static const uint8_t levels[SATURN_IRQ_COUNT] = { 15, 14, 13, 12, 11, 10, 9, 8, 8, 6, 6, 5, 3 };
    return levels[source];
}

unsigned saturn_irq_vector(const Saturn *s, unsigned source)
{
    if (source == SATURN_IRQ_EXT0) return 0x50u;
    if (source == SATURN_IRQ_SPRITE) return 0x4du;
    if (source == SATURN_IRQ_SLAVE_VBLANK) return 0x43u;
    if (source == SATURN_IRQ_SLAVE_HBLANK) return 0x41u;
    if (source == SATURN_IRQ_DIVU) return s->sh->onchip[0x10f] & 0x7f;   // VCRDIV $FFFFFF0C
    if (source == SATURN_IRQ_FRT_ICI) return s->sh->onchip[0x66] & 0x7f;   // VCRC: FICV
    if (source == SATURN_IRQ_FRT_OCI) return s->sh->onchip[0x67] & 0x7f;   // VCRC: FOCV
    if (source == SATURN_IRQ_FRT_OVI) return s->sh->onchip[0x68] & 0x7f;   // VCRD: FOVV
    if (source == SATURN_IRQ_WDT) return s->sh->onchip[0xe4] & 0x7f;
    if (source == SATURN_IRQ_DMAC0) return s->sh->onchip[0x1a3] & 0x7f;   // VCRDMA0 $FFFFFFA0
    if (source == SATURN_IRQ_DMAC1) return s->sh->onchip[0x1ab] & 0x7f;   // VCRDMA1 $FFFFFFA8
    return 0x40u + source;
}

int saturn_irq_ready(const Saturn *s)
{
    if (s->sh->irq_hold || (!s->sh->irq_pending && !s->state.scu_isource && !(s->sh->onchip[0x10] & s->sh->onchip[0x11] & 0x0e))) return -1;
    const uint8_t *scu = s->state.scu + 0xa0;   // IMS, read straight from the register image (called for every instruction)
    const uint32_t ims = (uint32_t)scu[0] << 24 | (uint32_t)scu[1] << 16 | (uint32_t)scu[2] << 8 | scu[3];
    uint32_t pending = s->sh->irq_pending & (~ims | 7u << SATURN_IRQ_WDT | 1u << SATURN_IRQ_FRT_ICI |
                                             1u << SATURN_IRQ_SLAVE_VBLANK | 1u << SATURN_IRQ_SLAVE_HBLANK |
                                             1u << SATURN_IRQ_DIVU);
    if (ims & 0x8000u) pending &= ~(1u << SATURN_IRQ_EXT0);   // IMS bit 15 masks the A-bus (external) interrupts
    else pending |= s->sh->irq_pending & (1u << SATURN_IRQ_EXT0);
    if (ims & 0x2000u) pending &= ~(1u << SATURN_IRQ_SPRITE);   // IMS bit 13 masks the sprite draw end
    else pending |= s->sh->irq_pending & (1u << SATURN_IRQ_SPRITE);
    const uint8_t frt = s->sh->onchip[0x10] & s->sh->onchip[0x11];   // TIER & FTCSR: the compare / overflow requests stay while the flag is set
    if (frt & 0x0c) pending |= 1u << SATURN_IRQ_FRT_OCI;
    if (frt & 0x02) pending |= 1u << SATURN_IRQ_FRT_OVI;
#if SAT_SCU_LATCH
    if (!s->state.in_slave && s->state.scu_isource)   // the latched SCU source is the only one on offer, whatever IMS says now
        pending = (pending & ~SCU_SOURCES) | 1u << (s->state.scu_isource - 1u);
#endif
    const unsigned mask = (s->sh->cpu.sr >> 4) & 15;
    pending &= (2u << SATURN_IRQ_DIVU) - 1u;
    while (pending) {   // lowest source first, as the plain loop did; only the set bits are visited
        const unsigned i = (unsigned)__builtin_ctz(pending);
        if (saturn_irq_level(s, i) > mask) return (int)i;
        pending &= pending - 1u;
    }
    return -1;
}

static int range_contains(uint32_t addr, unsigned width, uint32_t base, unsigned size)
{
    return addr - base <= size - width;
}

static void dmalog_add(Saturn *s, uint32_t src, uint32_t dst, uint32_t count, uint32_t add)
{
    uint32_t *e = s->state.dmalog[s->state.dmalog_total++ & 255u];
    e[0] = src; e[1] = dst; e[2] = count; e[3] = add;
    SAT_EV(s, SAT_EV_DMA, 0, s->sh->cpu.pc, src, dst, count);
}

void saturn_dmalog_export(const Saturn *s, uint8_t *out)
{
    const uint32_t total = s->state.dmalog_total;
    memset(out, 0, 4112);
    for (unsigned i = 0; i < 4; i++) out[i] = (uint8_t)(total >> (8 * i));
    const uint32_t n = total < 256u ? total : 256u;
    for (uint32_t k = 0; k < n; k++) {
        const uint32_t *e = s->state.dmalog[(total - n + k) & 255u];
        for (unsigned w = 0; w < 4; w++) for (unsigned b = 0; b < 4; b++)
            out[16 + k * 16 + w * 4 + b] = (uint8_t)(e[w] >> (8 * b));
    }
}

static int in_wram(uint32_t addr, unsigned width)
{
    return range_contains(addr, width, SATURN_WRAM_L, SATURN_WRAM_SIZE) ||
           range_contains(addr, width, SATURN_WRAM_H, SATURN_WRAM_SIZE);
}

static int dma_destination(uint32_t addr, unsigned width)
{
    return in_wram(addr, width) ||
           range_contains(addr, width, 0x05a00000, 0x80000) ||
           range_contains(addr, width, SATURN_VDP1, 0x80000) ||          // VDP1 command/texture VRAM
           range_contains(addr, width, SATURN_VDP1_FB, 0x80000) ||       // mirrored draw buffer
           range_contains(addr, width, SATURN_VDP1_REGS, 0x20) ||
           range_contains(addr, width, SATURN_VDP2, 0x80000) ||
           range_contains(addr, width, 0x05f00000, 0x1000) ||            // CRAM
           range_contains(addr, width, SATURN_VDP2_REGS, 0x200);         // the register file: games upload a whole table there
}

// A source on the B bus: the video and sound memories are read like the work RAM (a game reads the VDP1 draw buffer
// back into WRAM to add it over the picture).
static int dma_b_bus_source(uint32_t addr, unsigned width)
{
    return range_contains(addr, width, 0x05a00000, 0x80000) ||            // sound RAM
           range_contains(addr, width, SATURN_VDP1, 0x80000) ||
           range_contains(addr, width, SATURN_VDP1_FB, 0x40000) ||
           range_contains(addr, width, SATURN_VDP2, 0x80000) ||
           range_contains(addr, width, 0x05f00000, 0x1000);               // CRAM
}

// A-bus sources: CS0 (data ROM or extension RAM cartridge) and the dummy space are readable by SCU DMA;
// writes to the A bus are always prohibited (ST-210 No. 1, SCU manual figure 2.2).
static int dma_a_bus_source(const Saturn *s, uint32_t addr, unsigned width)
{
    return range_contains(addr, width, SATURN_CART_ROM_BASE, SATURN_CART_ROM_SIZE) ||
           range_contains(addr, width, SATURN_CART_DUMMY_BASE, SATURN_CART_DUMMY_SIZE) ||
           (s->cart_ram_enabled && range_contains(addr, width, SATURN_CART_RAM_BASE, SATURN_CART_RAM_SIZE));
}

// SCU DMA bus time, in SH-2 clocks per 16-bit access (the figures of the reference's SCU model; VDP2 access-slot
// contention is not included).  High work RAM (the C bus) itself is free.
static unsigned dma_word_cost(uint32_t addr, int write)
{
    if (addr - 0x05a00000u < 0x200000u) return 13;                       // SCSP
    if (addr - 0x05c00000u < 0x3c0000u) return write ? 1 : 10;           // VDP1, VDP2
    if (addr - 0x05800000u < 0x100000u) return 8;                        // A-bus CS2: the CD block
    return addr - 0x02000000u < 0x03000000u ? 1 : 0;                     // A-bus CS0 / CS1
}

static uint64_t dma_cycles(uint32_t src, uint32_t dst, uint32_t count)
{
    return (uint64_t)((count + 1u) / 2u) * (dma_word_cost(src, 0) + dma_word_cost(dst, 1));
}

// A transfer from or to high work RAM stops both SH-2s until it ends (A-bus <-> B-bus transfers do not).
static void dma_halt(Saturn *s, uint32_t src, uint32_t dst, uint32_t count)
{
    if (src - SATURN_WRAM_H >= SATURN_WRAM_SIZE && dst - SATURN_WRAM_H >= SATURN_WRAM_SIZE) return;
#ifdef SATURN_NATIVE_SYNC
    (void)s; (void)src; (void)dst; (void)count;
    return;   // the true port copies at once; dma() programs the end interrupt
#endif
    s->bus_halt += (count + 1u) / 2u * (dma_word_cost(src, 0) + dma_word_cost(dst, 1));
    // The transfer is done at once here, but on the machine the CPU goes on from its cache until it needs the bus:
    // the instructions right after the start are over long before the end interrupt.  A program may arm its "transfer
    // running" flag there; taken any earlier, the handler's "ended" mark would be overwritten and awaited for ever.
    if (s->bus_halt && !s->state.in_slave) s->irq_lag = 1;
}

// One direct burst. Returns 0, or -1 when the source/destination bus is not modelled.  `end`, when given, receives the
// source and destination addresses reached, for the address update bits.
static int dma_burst(Saturn *s, uint32_t src, uint32_t dst, uint32_t count, uint32_t add, uint32_t end[2])
{
    const uint32_t dst0 = dst;
    const unsigned burst_width = dst >= 0x05a00000u && dst < 0x05ff0000u ? 2 : 4;
    const unsigned write_add = (add & 7) ? 1u << (add & 7) : 0;
    const int port = saturn_cd_is_data_port(src);
    if ((src | dst) & (burst_width - 1)) return -1;
    if (end) {
        end[0] = (add & 0x100) ? src + count : src;
        end[1] = dst + (write_add == burst_width ? count : (count + burst_width - 1) / burst_width * write_add);
    }
    dma_halt(s, src, dst, count);
#ifdef SATURN_PORT
    if (write_add == burst_width && (add & 0x100) && !port && !s->copy && saturn_copy_block(s, dst, src, count)) {
        saturn_cache_invalidate(s, dst, count);
        return 0;
    }
#endif
    for (uint32_t off = 0; off < count; off += burst_width) {
        // The transfer count is in bytes. The last bus access can write a partial word.
        const unsigned remaining = count - off;
        const unsigned width = remaining < burst_width ? remaining : burst_width;
        const uint32_t from = (add & 0x100) ? src + off : src + (off & (4u - burst_width));
        if ((!port && !in_wram(from, width) && !dma_b_bus_source(from, width) && !dma_a_bus_source(s, from, width)) ||
            !dma_destination(dst, width)) return -1;
        uint8_t data[4];
        uint32_t seen = from;   // the address the observers see: a disc window address for CD data
        for (unsigned i = 0; i < width; i++) {
            uint32_t disc;
            data[i] = port ? saturn_cd_data_byte(s, &disc) : saturn_peek(s, from + i);
            if (port && !i) seen = disc == UINT32_MAX ? from : SATURN_DISC_WINDOW + disc;
        }
        if (s->copy) s->copy(s->user, seen, dst, width);
        for (unsigned i = 0; i < width; i++) saturn_poke(s, dst + i, data[i]);
        if (write_add != burst_width) saturn_cache_invalidate(s, dst, width);
        if (dst - SATURN_VDP1_REGS < 0x20)
            saturn_mmio_write(s, dst, width, 0, width == 1 ? data[0] : (data[0] << 8) | data[1]);
        dst += write_add;
    }
    if (write_add == burst_width) saturn_cache_invalidate(s, dst0, count);   // sequential destination
    return 0;
}

static void dma(Saturn *s, unsigned channel)
{
    const uint32_t base = SATURN_SCU + channel * 0x20;
    uint32_t src = saturn_physical(peek32(s, base));
    uint32_t dst = saturn_physical(peek32(s, base + 4));
    const uint32_t size_mask = channel ? 0x0fffu : 0xfffffu;
    uint32_t count = peek32(s, base + 8) & size_mask;
    if (!count) count = size_mask + 1;
    const uint32_t mode = peek32(s, base + 0x14);
    const uint32_t add = peek32(s, base + 0x0c);
    {   // diagnostic: DEEPEEL_SAT_DMADBG=1 logs every SCU DMA start with its size and direction
        static int dd = -1;
        if (dd < 0) dd = getenv("DEEPEEL_SAT_DMADBG") != NULL;
        if (dd) fprintf(stderr, "dma ch=%u frame=%llu src=%08x dst=%08x count=%u mode=%08x pc=%08x\n",
                        channel, (unsigned long long)s->state.frame, src, dst, count, mode, s->sh->cpu.pc);
    }
#ifdef SATURN_NATIVE_SYNC
    uint64_t dma_time = 0;
#endif
    if (mode & DMA_INDIRECT) {
        // Indirect: the write-address register points at a table of {byte count, destination, source|end<<31}.
        uint32_t table = dst;
        // The table ends at its end code (SCU manual 2.1); the bound only stops a table that has none.
        for (unsigned entry = 0; entry < 0x4000; entry++, table += 12) {
            if (!in_wram(table, 12)) goto unsupported;
            if (s->observe)
                for (unsigned i = 0; i < 12; ++i)
                    s->observe(s->user, SATURN_DEVICE_READ, table + i, saturn_peek(s, table + i));
            const uint32_t n = peek32(s, table) & 0xfffffu, d = saturn_physical(peek32(s, table + 4));
            const uint32_t r = peek32(s, table + 8);
            const uint32_t bytes = n ? n : 0x100000u;
            dmalog_add(s, r & 0x7fffffffu, d, bytes, add);
            if (dma_burst(s, saturn_physical(r & 0x7fffffffu), d, bytes, add, NULL) < 0) goto unsupported;
#ifdef SATURN_NATIVE_SYNC
            dma_time += dma_cycles(saturn_physical(r & 0x7fffffffu), d, bytes);
#endif
            if (r & 0x80000000u) { table += 12; break; }
        }
        // DxWUP (bit 8): the table pointer stays past the last entry (SCU manual 2.1, indirect mode).
        if (mode & 0x100u) poke32(s, base + 4, peek32(s, base + 4) + (table - dst));
#ifdef SATURN_NATIVE_SYNC
        saturn_dma_end_schedule(s, 11 - channel, dma_time);
#else
        raise_irq(s, 11 - channel);
#endif
        return;
    }
    dmalog_add(s, src, dst, count, add);
    uint32_t end[2];
    if (dma_burst(s, src, dst, count, add, end) < 0) goto unsupported;
    // DxRUP (bit 16) and DxWUP (bit 8): the next start goes on from the addresses reached (SCU manual 2.1, 3.2).
    if (mode & 0x10000u) poke32(s, base, peek32(s, base) + (end[0] - src));
    if (mode & 0x100u) poke32(s, base + 4, peek32(s, base + 4) + (end[1] - dst));
#ifdef SATURN_NATIVE_SYNC
    saturn_dma_end_schedule(s, 11 - channel, dma_cycles(src, dst, count));
#else
    raise_irq(s, 11 - channel);
#endif
    return;
unsupported:
    s->state.dma_unsupported++;
    raise_irq(s, 12);
}

static void trigger(Saturn *s, unsigned event)
{
    for (unsigned channel = 0; channel < 3; channel++) {
        const uint32_t base = SATURN_SCU + channel * 0x20;
        if ((peek32(s, base + 0x10) & 0x100) && (peek32(s, base + 0x14) & 7) == event)
            dma(s, channel);
    }
}

// MODR (ST-013 p.57): the write-only registers read back, with the version of the VDP1 (1) on top.
static void vdp1_mode_status(Saturn *s)
{
    uint8_t *r = s->state.vdp1_regs;
    r[0x16] = (uint8_t)(0x10u | (r[5] >> 1 & 1u));                        // VER, PTM1
    r[0x17] = (uint8_t)((r[3] & 0x1eu) << 3 | (r[1] & 0x0fu));            // EOS DIE DIL FCM, VBE TVM
}

void saturn_devices_reset(Saturn *s)
{
    static const uint8_t cold_clock[7] = { 0x19, 0x93, 0x5c, 0x31, 0x23, 0x59, 0x59 };
    memcpy(s->state.smpc_rtc, cold_clock, sizeof cold_clock);
    s->state.smpc_rtc_next = second_cycles(s);
    s->state.smpc_reset_disabled = 1;
    poke32(s, SCU_IMS, 0xbfff);
    // SH7604 on-chip register reset values (hardware manual): SCI SMR/BRR/SCR/TDR/SSR, FRT TIER/OCR/TOCR, bus state controller BCR1/BCR2/WCR.
    uint8_t *oc = s->sh->onchip;
    oc[0x01] = 0xff; oc[0x03] = 0xff; oc[0x04] = 0x84;
    oc[0x10] = 0x01; oc[0x14] = 0xff; oc[0x15] = 0xff; oc[0x17] = 0xe0;
    oc[0x80] = 0x18;   // WTCSR: bits 4-3 reserved, read as 1 (SH7604 12.2.2)
    oc[0x1e2] = 0x03; oc[0x1e3] = 0xf0;   // BCR1 $FFFFFFE0
    oc[0x1e6] = 0x00; oc[0x1e7] = 0xfc;   // BCR2 $FFFFFFE4
    oc[0x1ea] = 0xaa; oc[0x1eb] = 0xff;   // WCR  $FFFFFFE8
    // VDP1 state after video init: 16-bit colour (TVMR TVM 0; TVM 3 is rotation 8 in ST-013 table 4.2, so the
    // normal 16bpp mode is seeded for the default drawing path), manual frame change (FBCR.FCM — no automatic
    // exchange at VBlank), drawing ready to run (PTMR), erase window over the full screen (EWRR).  Measured with
    // the real US 1.00a BIOS on NiGHTS: TVMR is written 0x0000 before the game entry and reads 0x00 at the IP
    // entry 0x06002e00 (frame 680), so the seed also matches the BIOS hand-off.
    const uint8_t vdp1_init[] = { 0x00, 0x00, 0x00, 0x02, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x58, 0xe0 };
    memcpy(s->state.vdp1_regs, vdp1_init, sizeof vdp1_init);
    vdp1_mode_status(s);
    s->state.vdp1_regs[0x11] = 0x01;   // EDSR: before-frame end (BEF, bit 0; the other bits read 0)
    saturn_cd_reset(s);
    saturn_scudsp_reset(s);
}

// WTCSR/WTCNT are written as words: $A5xx sets WTCSR (OVF only clears), $5Axx sets WTCNT.
void saturn_wdt_write(Saturn *s, uint32_t value)
{
    uint8_t *csr = &s->sh->onchip[0x80], *cnt = &s->sh->onchip[0x81];
    const uint8_t lo = (uint8_t)value;
    value &= 0xffffu;   // a word store arrives sign-extended
    if ((value >> 8) == 0xa5) { *csr = (uint8_t)((*csr & lo & 0x80) | (lo & 0x67) | 0x18); if (!(*csr & 0x80)) s->sh->irq_pending &= ~(1u << SATURN_IRQ_WDT); }
    else if ((value >> 8) == 0x5a) *cnt = lo;
}

#define SMPC_COMREG 0x1fu
#define SMPC_SR 0x61u
#define SMPC_SF 0x63u
#define SMPC_OREG31 0x5fu
#define SMPC_INTBACK 0x10u
static void smpc_peripherals(Saturn *s);
static void smpc_status(Saturn *s, int peripherals_follow);

static unsigned from_bcd(uint8_t value) { return 10u * (value >> 4) + (value & 15u); }
static uint8_t to_bcd(unsigned value) { return (uint8_t)((value / 10u << 4) | (value % 10u)); }

static int rtc_increment(uint8_t *field, unsigned limit)
{
    const unsigned next = from_bcd(*field) + 1;
    *field = next < limit ? to_bcd(next) : 0;
    return next >= limit;
}

static void smpc_rtc_second(Saturn *s)
{
    uint8_t *date = s->state.smpc_rtc;
    if (!rtc_increment(&date[6], 60) || !rtc_increment(&date[5], 60) || !rtc_increment(&date[4], 24)) return;
    unsigned year = from_bcd(date[0]) * 100 + from_bcd(date[1]);
    unsigned month = date[2] & 15u;
    if (!month || month > 12) month = 1;
    const unsigned weekday = ((date[2] >> 4) + 1) % 7;
    static const unsigned days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const int leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    unsigned day = from_bcd(date[3]) + 1;
    if (day > days[month - 1] + (month == 2 && leap)) {
        day = 1;
        if (++month == 13) {
            month = 1;
            year = (year + 1) % 10000;
            date[0] = to_bcd(year / 100);
            date[1] = to_bcd(year % 100);
        }
    }
    date[2] = (uint8_t)(weekday << 4 | month);
    date[3] = to_bcd(day);
}

// Sound driver command $08 (the game's bank loader: byte +$702 = bank number).  Port of the driver routine at $190C: the
// 256-byte entry table at +$500 (32 entries of 8 bytes: {type/index/address, size|loaded flag}) is cleared and refilled from
// the directory the game uploaded at +$A000 (the driver stops at +$B000).  Bank 0 is the directory head; bank n skips n
// sentinel entries (first byte bit 7).  The driver's own work state (+$7000, SCSP registers) is not modelled.
void saturn_sound_load_directory(Saturn *s, unsigned bank)
{
    uint8_t *ram = s->state.sound;
    memset(ram + 0x500, 0, 0x100);
    unsigned from = 0xa000;
    for (unsigned left = bank & 0xff; left; ) {
        if (ram[from] & 0x80) { from += 1; left--; continue; }
        from += 8;
        if (from >= 0xb000) return;   // the driver flags error 1 and leaves the table empty
    }
    for (unsigned i = 0; i < 0x100; i++) ram[0x500 + i] = ram[(from + i) & 0x7ffff];
}

// Cycles after which the next device event can fire if nothing but time passes (each source is a threshold on an
// accumulator, so the sum of the cycles in between is what a per-instruction tick would have added up).
static uint64_t deadline_n[7], deadline_hist[12];   // SATURN_DEADLINE_STATS: sources 0 line, 1 FRT, 2 WDT, 3 DMA, 4 CD, 5 sound, 6 SMPC, 7 VDP1; cycles 1, 2..8, 9..64, .., >2^20
static void deadline_print(void)
{
    static const char *const name[8] = { "line", "FRT", "WDT", "DMA", "SCU DSP/CD", "sound", "SMPC", "VDP1" };
    for (unsigned i = 0; i < 7; i++) fprintf(stderr, "deadline source %-10s %llu\n", name[i], (unsigned long long)deadline_n[i]);
    fprintf(stderr, "deadline cycles: 1 %llu, 2..8 %llu, 9..64 %llu, 65..512 %llu, 513..4096 %llu, 4097..65536 %llu, more %llu\n",
            (unsigned long long)deadline_hist[0], (unsigned long long)deadline_hist[1], (unsigned long long)deadline_hist[2], (unsigned long long)deadline_hist[3],
            (unsigned long long)deadline_hist[4], (unsigned long long)deadline_hist[5], (unsigned long long)deadline_hist[6]);
}

static void deadline_stats(uint32_t d, unsigned src)
{
    static int on = -1;
    if (on < 0) on = getenv("SATURN_DEADLINE_STATS") != NULL;
    if (on) { static int once; if (!once++) atexit(deadline_print); }
    if (!on) return;
    deadline_n[src]++;
    unsigned b = d == 1 ? 0 : d <= 8 ? 1 : d <= 64 ? 2 : d <= 512 ? 3 : d <= 4096 ? 4 : d <= 65536 ? 5 : 6;
    deadline_hist[b]++;
}

static uint32_t cycles_to_event(const Saturn *s)
{
    const SaturnState *st = &s->state;
    unsigned src = 0;   // SATURN_DEADLINE_STATS: which source set the shortest deadline
    uint32_t d = saturn_line_cycles(s) - st->video_phase % saturn_line_cycles(s);   // HBlank, VBlank, ACTIVE and FRAME edges sit on line edges
    d = sh_timer_event(s->sh, d, &src);   // the selected SH-2: compare matches, overflow, the watchdog
    // The SH-2 DMAC and the SCU DSP write the work RAM as time passes, and the DSP keeps at most 64 cycles of
    // credit: a batch must not straddle their next unit.
    for (unsigned ch = 0; ch < 2; ch++) {
        const SaturnDmaChannel *dma = &st->dmac[ch];
        if (!dma->active) continue;
        const uint32_t c = dma->cost > dma->acc ? (uint32_t)(dma->cost - dma->acc) : 1u;
        if (c < d) { d = c; src = 2; }
    }
    uint32_t x = saturn_scudsp_deadline(s); if (x < d) d = x;
    x = saturn_cd_deadline(s); if (x < d) { d = x; src = 3; }
    x = saturn_snd_deadline(s); if (x < d) { d = x; src = 4; }
    const uint64_t now = st->cycles;
    const uint64_t at[2] = { st->smpc_rtc_next, st->smpc_done };
    for (unsigned i = 0; i < 2; i++) {
        if (!at[i] && i) continue;
        const uint64_t c = at[i] > now ? at[i] - now : 1;
        if (c < d) { d = (uint32_t)c; src = 5; }
    }
    if (st->vdp1_drawing) {   // the next VDP1 walk (it may reach END and raise an interrupt)
        const uint32_t c = st->vdp1_wait > st->vdp1_since ? st->vdp1_wait - st->vdp1_since : 1u;
        if (c < d) { d = c; src = 6; }
    }
    deadline_stats(d, src);
    return d ? d : 1;
}

uint32_t saturn_next_event(const Saturn *s) { return cycles_to_event(s); }   /* cycles to the next device event (sleep wait loop) */

void saturn_flush(Saturn *s)
{
    const unsigned c = s->owed;
    s->owed = 0;
    if (c) { s->flushes++; saturn_devices_tick(s, c); }
    s->last_cycles = 0;
    s->deadline = cycles_to_event(s);
}

// A waiting slave only advances its on-chip timers: they run on its own context.  It is selected for the call
// and the SH-2 that was executing is selected again afterwards.
void saturn_slave_idle(Saturn *s, uint64_t target)
{
    const int was = s->state.in_slave;
    saturn_select(s, 1);
    SaturnState *st = &s->state;
    while (st->slave_cycles < target) {
        const uint64_t gap = target - st->slave_cycles;
        const unsigned cycles = gap > 0x10000 ? 0x10000u : (unsigned)gap;
        frt_tick(s->sh->onchip, &s->sh->frt_acc, cycles);
        wdt_tick(s->sh->onchip, &s->sh->wdt_acc, &s->sh->irq_pending, cycles);
        st->slave_cycles += cycles;
    }
    saturn_select(s, was);
}

static void frame_end(Saturn *s);
static void vdp1_exchange(Saturn *s);

static void intback_sample(Saturn *s)
{
    s->state.intback_latch[0] = s->state.pad[0];
    s->state.intback_latch[1] = s->state.pad[1];
    s->state.intback_latch3d = s->state.pad3d_enabled;
    memcpy(s->state.intback_latch_axes, s->state.pad3d_axes, sizeof s->state.intback_latch_axes);
    memcpy(s->smpc_port_latch, s->smpc_port, sizeof s->smpc_port_latch);
}

// The time-optimised read (IREG1 bit 1 clear) scans the ports late in the frame, just before VBlank-IN.
static int intback_time_optimised(const Saturn *s)
{
    return !s->state.intback_status && (s->state.intback_ports & 8u) && !(s->state.intback_ports & 2u);
}

// The machine's clock: 26.85 MHz (320 dots) or 28.64 MHz (352 dots).  The sound and the CD block keep their own rate.
void saturn_smpc_set_clock(Saturn *s, int dot352)
{
    const int old_dot352 = s->state.smpc_dot352;
    s->state.smpc_dot352 = dot352 != 0;
    saturn_cd_clock_changed(s, old_dot352);
}

// Publish the pending SMPC command when its scheduled time has passed.
void saturn_smpc_service(Saturn *s)
{
    if (!s->state.smpc_done || s->state.cycles < s->state.smpc_done) return;
    s->state.smpc_done = 0;
    if (!s->state.smpc_sf_until || s->state.cycles >= s->state.smpc_sf_until) s->state.smpc[SMPC_SF] = 0;
    const uint8_t command = s->state.smpc[SMPC_OREG31];
    {   // diagnostic: DEEPEEL_SAT_SMPCDBG=1 logs the completion edge of each command
        static int dbg = -1; if (dbg < 0) dbg = getenv("DEEPEEL_SAT_SMPCDBG") != NULL;
        if (dbg) fprintf(stderr, "smpc ok=%02x frame=%llu phase=%u clock=%llu pad=%04x\n", command,
                         (unsigned long long)s->state.frame, s->state.video_phase,
                         (unsigned long long)s->state.cycles, s->state.pad[0]);
    }
    if (command == 0x19u || command == 0x1au)
        s->state.smpc_reset_disabled = command == 0x1au;
    if (command == 0x06u || command == 0x07u) saturn_snd_command(s, command == 0x06u);   // SNDON / SNDOFF: Saturnus applies them after the 92-clock dispatch
    if (command == 0x18u) s->state.master_nmi_pending = 1;   // NMIREQ (ST-169 2.3)
    if (command == 0x0du) { s->state.system_reset_pending = 1; return; }   // SYSRES (ST-169 2.3)
    if (command == SMPC_INTBACK) {
        if (s->state.intback_status) {
            smpc_status(s, s->state.intback_ports & 8u);
            // Saturnus smpc.cpp: with the peripheral phase still to come the command is not over, so SF stays
            // busy until CONTINUE, BREAK, or the next VBlank-in that aborts it.
            if (s->state.intback_next) {
                const unsigned phase = s->state.video_phase;
                const unsigned vb_in = vblank_line(s) * saturn_line_cycles(s);
                s->state.smpc[SMPC_SF] = 1;
                s->state.smpc_sf_until = s->state.cycles +
                    (phase < vb_in ? vb_in - phase : saturn_frame_cycles(s) - phase + vb_in);
            }
        }
        else if (s->state.intback_ports & 8u) {
            if (intback_time_optimised(s)) intback_sample(s);
            smpc_peripherals(s);
        }
        raise_irq(s, 7);
    }
    if (saturn_smpc_clock_change(command)) {
        saturn_smpc_set_clock(s, command == SATURN_SMPC_CKCHG352);
        s->state.master_nmi_pending = 1;
    }
}

// The VDP1 is an event, not a per-tick consumer (Saturnus VDP1::Update): the next walk comes max(263, -credit)
// cycles after the previous one, so the result does not depend on how the ticks are cut.
static int vdp1_event(Saturn *s, unsigned cycles)
{
    SaturnState *st = &s->state;
    if (!st->vdp1_drawing) return 0;
    st->vdp1_since += cycles;
    int end = 0;
    // The reference runs the handler at the exact event time (cycles == the wait, never the CPU's overshoot): hand the walk exactly
    // `wait` cycles and keep the remainder, or a credit that lands on 1..8 instead of 0 fetches a command early and the draw ends sooner.
    while (st->vdp1_since >= st->vdp1_wait) {
        const uint32_t w = st->vdp1_wait;
        st->vdp1_since -= w;
        end |= saturn_vdp1_walk(s, w);
        st->vdp1_wait = st->vdp1_credit < -263 ? (uint32_t)-st->vdp1_credit : 263u;
        if (!st->vdp1_drawing) { st->vdp1_since = 0; break; }
    }
    return end;
}

// The video line holding `phase`: the tick advances by a few cycles, so the answer is the cached line or the next one; a division
// only runs after a state load, a mode change or a frame wrap.
static inline uint32_t line_of(Saturn *s, uint32_t phase, uint32_t lc, uint32_t *start)
{
    uint32_t idx = s->linec.idx, st = s->linec.start;
    if (s->linec.lc != lc || phase - st >= lc) {
        if (s->linec.lc == lc && phase - st - lc < lc) { idx++; st += lc; }
        else { idx = phase / lc; st = idx * lc; }
        s->linec.lc = lc; s->linec.idx = idx; s->linec.start = st;
    }
    *start = st;
    return idx;
}

// SCU timer 1 mode register (ST-097 3.4): bit 8 = T1MD (0 each line, 1 only on Timer 0 lines), bit 0 = TENB.
static uint32_t scu_t1md(const Saturn *s)
{
    const uint8_t *scu = s->state.scu;
    return (uint32_t)scu[0x98] << 24 | (uint32_t)scu[0x99] << 16 | (uint32_t)scu[0x9a] << 8 | scu[0x9b];
}

// Timer 1 counts down at about 7 MHz (one count every four master clocks; ST-097 2.2, ST-210 No. 31).
static void scu_timer1_advance(Saturn *s, unsigned cycles)
{
    if (!(scu_t1md(s) & 1u)) { s->state.scu_timer1_value = 0; s->state.scu_timer1_cycles = 0; return; }
    if (!s->state.scu_timer1_value) { s->state.scu_timer1_cycles = 0; return; }
    s->state.scu_timer1_cycles += cycles;
    while (s->state.scu_timer1_value && s->state.scu_timer1_cycles >= 4u) {
        s->state.scu_timer1_cycles -= 4u;
        if (--s->state.scu_timer1_value == 0) {
            const uint32_t md = scu_t1md(s);
            if (!(md & 0x100u) || s->state.scu_timer0_line) { raise_irq(s, 4); trigger(s, 4); }
        }
    }
    if (!s->state.scu_timer1_value) s->state.scu_timer1_cycles = 0;
}

// One H-Blank-IN edge at a line boundary: Timer 0 is cleared by V-Blank-OUT and incremented by H-Blank-IN (ST-097
// 2.2/figure 2.12, ST-210 No. 30); Timer 1 reloads T1S at H-Blank when stopped (ST-210 No. 31).  line is the
// 1-based boundary in the frame; out_lines is the V-Blank-OUT position.
static void scu_timer_line(Saturn *s, uint32_t line, uint32_t frame_lines, uint32_t out_lines)
{
    const uint8_t *scu = s->state.scu;
    const uint32_t t0c = ((uint32_t)scu[0x92] << 8 | scu[0x93]) & 0x3ffu;
    const uint32_t k = line % frame_lines;
    int t0 = 0;
    if (k == out_lines) {
        s->state.scu_timer0_count = 0;
        if (t0c == 0) { t0 = 1; raise_irq(s, 3); trigger(s, 3); }
    }
    s->state.scu_timer0_count = (uint16_t)((s->state.scu_timer0_count + 1u) & 0x3ffu);
    if (t0c && s->state.scu_timer0_count == t0c) { t0 = 1; raise_irq(s, 3); trigger(s, 3); }
    s->state.scu_timer0_line = (uint8_t)t0;
    if (scu_t1md(s) & 1u) {
        if (!s->state.scu_timer1_value) {
            uint32_t load = ((uint32_t)(scu[0x96] & 1u) << 8) | scu[0x97];
            if (!load) load = 512;
            s->state.scu_timer1_value = (uint16_t)load;
            s->state.scu_timer1_cycles = 0;
        }
    } else { s->state.scu_timer1_value = 0; s->state.scu_timer1_cycles = 0; }
}

void saturn_devices_tick(Saturn *s, unsigned cycles)
{
    uint8_t *oc = s->sh->onchip;
    frt_tick(oc, &s->sh->frt_acc, cycles);
    wdt_tick(oc, &s->sh->wdt_acc, &s->sh->irq_pending, cycles);
    // The SCU DSP runs on the shared bus clock, whichever SH-2 is executing.
    saturn_scudsp_tick(s, cycles);
    if (s->state.in_slave) { s->state.slave_cycles += cycles; return; }   // the slave only advances its own on-chip timers
#ifdef SATURN_PORT
    s->port.quiet = 0;
#endif
    saturn_dmac_advance(s, cycles);
    s->state.cycles += cycles;
#ifdef SATURN_PORT
    saturn_cd_advance(s, cycles - s->port.cd_ahead);
    s->port.cd_ahead = 0;
#else
    saturn_cd_advance(s, cycles);
#endif
    if (s->state.cycles >= s->state.smpc_rtc_next) {
        smpc_rtc_second(s);
        s->state.smpc_rtc_next += second_cycles(s);
    }
    if (vdp1_event(s, cycles) > 0) {   // VDP1 reached END: SCU 'sprite draw end'
        s->state.vdp1_regs[0x11] |= 2u;
        raise_irq(s, SATURN_IRQ_SPRITE);
        trigger(s, 6);
    }
    saturn_smpc_service(s);
    if (s->state.smpc_sf_until && s->state.cycles >= s->state.smpc_sf_until) {
        s->state.smpc_sf_until = 0;
        if (!s->state.smpc_done) {
            s->state.smpc[SMPC_SF] = 0;
            s->state.intback_next = 0;   // a CONTINUE that never came: the command is aborted
        }
    }
    // The sound CPU: with the 68000 running (SNDON) it executes the driver; without it, the driver's command byte at sound RAM
    // +$700 is acknowledged here (HLE of the BIOS driver).
    if (s->state.snd.on) {
        const int req = saturn_snd_tick(s, cycles);
        if (req && !s->state.sound_req) trigger(s, 5);   // SCU DMA start factor 5: rising edge of Sound Request
        s->state.sound_req = (uint8_t)(req != 0);
        if (req) raise_irq(s, 6);
        if (s->hle && saturn_hle_active(s)) saturn_hle_sound_mix(s);
    }
    else {
        s->state.sound_req = 0;
        if (!(s->hle && saturn_hle_active(s))) {
            if (s->state.sound[0x700] == 0x08) saturn_sound_load_directory(s, s->state.sound[0x702]);
            if (s->state.sound[0x700]) s->state.sound[0x700] = 0;
        }
    }
    const uint32_t old = s->state.video_phase;
    uint32_t now = old + cycles;
    // HBlank-in: the end of each visible line (the last coincides with VBlank-in)
    // raises SCU source 2 and starts the DMA of start factor 2 — every line of the frame under
    // SATURN_HBLANK_EVERY_LINE (see above).  VCNT (VDP2 +$0A) follows the line counter.
    const uint32_t lcyc = saturn_line_cycles(s);
    uint32_t line_start;
    const uint32_t first_line = line_of(s, old, lcyc, &line_start) + 1;
    const uint32_t last_line = line_of(s, now, lcyc, &line_start);
#ifdef SATURN_PORT
    // HBlank, the timers, VBlank and the frame all sit on line edges.
    if (first_line > last_line && now < saturn_frame_cycles(s)) {
        scu_timer1_advance(s, now - old);
        s->state.video_phase = now;
        s->port.beam_stale = 1;
        return;
    }
#endif
    const uint32_t frame_lines = saturn_frame_lines(s);
    const unsigned vres_out = (s->state.vdp2_regs[1] >> 4) & 3u;
    const unsigned out_lines = !saturn_is_pal(s) ? 8u : vres_out == 0 ? 32u : vres_out == 1 ? 24u : 16u;
    uint32_t elapsed = 0;
    for (uint32_t line = first_line; line <= last_line; line++) {
        const int64_t at64 = (int64_t)line * (int64_t)lcyc - (int64_t)old;
        const uint32_t at = at64 > (int64_t)cycles ? cycles : at64 < (int64_t)elapsed ? elapsed : (uint32_t)at64;
        scu_timer1_advance(s, at - elapsed);
        elapsed = at;
        scu_timer_line(s, line, frame_lines, out_lines);
        // Preserve raster effects before HBlank DMA or the timer handler
        // changes the rotation map and parameter table for later lines.
#if SATURN_HBLANK_EVERY_LINE
        const int hblank = 1;
#else
        const int hblank = line <= active_lines(s);
#endif
        if (hblank) {
            if (line <= 256) {
                uint8_t *row = s->view.lines[line - 1];
                memcpy(row, s->state.vdp2_regs, sizeof s->view.lines[0]);
                memset(row + 4, 0, 8);  // live status and counters are not display inputs
            }
            raise_irq(s, 2);
            trigger(s, 2);
            slave_blank_irq(s, SATURN_IRQ_SLAVE_HBLANK, 2);
        }
    }
    if (elapsed < cycles) scu_timer1_advance(s, cycles - elapsed);
    const uint32_t frame = saturn_frame_cycles(s);
    const uint32_t vcnt = now >= frame ? last_line - saturn_frame_lines(s) : last_line;   // the frame is a whole number of lines
#ifndef SATURN_PORT
    beam_write(s, vcnt, now - line_start);
#endif
    {
        const int64_t active = (int64_t)vblank_line(s) * saturn_line_cycles(s);
        if ((int64_t)old < active && (int64_t)now >= active) {
#ifdef SATURN_PORT
            beam_write(s, vcnt, now - line_start);   // the view copies the registers
#endif
            vdp2reg_set(s, 5, s->state.vdp2_regs[5] | 8);
            s->state.vdp_vblank_seen = 1;
            memcpy(s->view.regs, s->state.vdp2_regs, sizeof s->view.regs);
            {   static int off = -1;   // DEEPEEL_SAT_NOVIEW=1: show the end-of-frame state (pre-fix behaviour), for comparison
                if (off < 0) off = getenv("DEEPEEL_SAT_NOVIEW") != NULL;
                s->view.count = 0; s->view.valid = !off; s->view.collecting = !off; }
            raise_irq(s, 0);
            trigger(s, 0);
            slave_blank_irq(s, SATURN_IRQ_SLAVE_VBLANK, 6);
            saturn_cd_tick(s);
        }
    }
    if (now >= frame) {
#ifdef SATURN_PORT
        beam_write(s, vcnt, now - line_start);
        s->port.beam_stale = 0;
#endif
        now -= frame;
        frame_end(s);
    }
    {   // VBlank OUT: the SCU output signal clears at the top of the active area, eight lines into the
        // frame (Saturnus VTimings: the active display starts after the top border; the reference raises
        // vector 65 at phase ~14 525 in 352-dot mode).  The framebuffer exchange and the automatic VDP1
        // start follow on the next horizontal sync (~16 285), not at the frame wrap.
        const int64_t line = saturn_line_cycles(s);
        // VBlank OUT: the top border length (NTSC 8 lines; PAL 32/24/16 by vertical resolution, Saturnus VTimings).
        const int64_t out = out_lines * line;
        const int64_t prev = (int64_t)old >= (int64_t)frame ? (int64_t)old - (int64_t)frame : (int64_t)old;
        if (prev < out && (int64_t)now >= out) {
            raise_irq(s, 1); trigger(s, 1);
            s->state.sh2[1].irq_pending &= ~(1u << SATURN_IRQ_SLAVE_VBLANK);   // the level ends with the blank
        }
        if (prev < (out_lines + 1) * line && (int64_t)now >= (out_lines + 1) * line && s->state.vdp_vblank_seen) {
            s->state.vdp_vblank_seen = 0;
            vdp1_exchange(s);
        }
    }
    s->state.video_phase = now;
#ifdef SATURN_PORT
    s->port.beam_stale = 1;
#endif
    if (s->state.system_reset_pending) { s->state.system_reset_pending = 0; saturn_system_reset(s); }
}

// The work of a frame boundary, out of the per-instruction tick.
#if defined(__GNUC__)
__attribute__((noinline))
#endif
// The framebuffer exchange, on the first horizontal sync after leaving VBlank (Saturnus applies its
// vbcdpending block on the first HB edge after vb_status falls).  The oracle swaps at t ~= 16 285 in a
// 352-dot frame, one line after the VBlank OUT edge at 14 560.
static void vdp1_exchange(Saturn *s)
{
    const uint8_t fbcr = s->state.vdp1_regs[3];
    // Saturnus vdp1.cpp erases the displayed framebuffer with the window latched at the previous exchange (EWLR upper left,
    // EWRR lower right, X in 8-pixel units, at least 8 words a row), after the picture was read (automatic erase of the
    // frame-change modes) or at the VBlank end (TVMR.VBE); the words outside the window keep their old contents.  Both
    // framebuffers power on as 0xFFFF, so the columns beyond a 320-dot window stay white until a wider mode erases them.
    if (s->state.vdp1_erase_pending || (s->state.vdp1_regs[1] & 8u)) {
        const unsigned shown = s->state.vdp1_draw_fb ^ 1u;
        if (s->access_vdp1) s->access_vdp1(s->user, shown, SATURN_VDP1_ERASE);
        saturn_vdp1_erase(s, shown);
        s->state.vdp1_erase_pending = 0;
    }
    if (!(fbcr & 2u) || (s->state.vdp1_manual_pending && (fbcr & 1u))) {
        // A buffer change moves the current draw completion flag to the previous buffer (and copies COPR to
        // LOPR), then the two framebuffers exchange: the display shows the drawing that just finished, the VDP1
        // draws into the other one from now on.  With TVMR.VBE the buffer being drawn into is erased first.
        {   // diagnostic: DEEPEEL_SAT_V1ERASE=1 prints the erase parameters at every framebuffer exchange (Saturnus referase)
            static int ee = -1; if (ee < 0) ee = getenv("DEEPEEL_SAT_V1ERASE") != NULL;
            if (ee) fprintf(stderr, "v1erase f=%llu swap tvmr=%x fbcr=%x ewdr=%02x%02x ewlr=%02x%02x ewrr=%02x%02x draw=%d\n", (unsigned long long)s->state.frame,
                            s->state.vdp1_regs[1], fbcr, s->state.vdp1_regs[6], s->state.vdp1_regs[7], s->state.vdp1_regs[8], s->state.vdp1_regs[9],
                            s->state.vdp1_regs[10], s->state.vdp1_regs[11], s->state.vdp1_draw_fb ^ 1);
        }
        s->state.vdp1_regs[0x11] >>= 1;
        s->state.vdp1_regs[0x12] = s->state.vdp1_regs[0x14];
        s->state.vdp1_regs[0x13] = s->state.vdp1_regs[0x15];
        s->state.vdp1_draw_fb ^= 1u;
        s->vdp1_changes++;
        s->state.vdp1_erase_rot8 = (s->state.vdp1_regs[1] & 7u) == 3u;
        s->state.vdp1_erase_tvm = s->state.vdp1_regs[1] & 7u;   // latched TVMR TVM
        s->state.vdp1_erase_ewlr = (uint16_t)((s->state.vdp1_regs[8] << 8) | s->state.vdp1_regs[9]);
        s->state.vdp1_erase_ewrr = (uint16_t)((s->state.vdp1_regs[10] << 8) | s->state.vdp1_regs[11]);
        if (s->state.vdp1_regs[5] & 2u) saturn_vdp1_start(s);
    }
    // the frame-change modes erase the picture just displayed once it was read: 1-cycle (FCM=0) every frame, manual with FCT=0
    if (!(fbcr & 2u) || (s->state.vdp1_manual_pending && !(fbcr & 1u))) s->state.vdp1_erase_pending = 1;
    s->state.vdp1_manual_pending = 0;
}

static void frame_end(Saturn *s)
{
    saturn_sound_settle(s);
    s->state.frame++;
    s->view.collecting = 0;
    {   // diagnostic: DEEPEEL_SAT_FRLOG=1 prints the master clock at every frame end
        static int fl = -1;
        if (fl < 0) fl = getenv("DEEPEEL_SAT_FRLOG") != NULL;
        if (fl) fprintf(stderr, "ourfr f=%llu cy=%llu\n", (unsigned long long)s->state.frame, (unsigned long long)s->state.cycles);
    }
    {   // diagnostic: DEEPEEL_SAT_PCSAMPLE=1 prints one master PC sample per frame
        static int ps = -1;
        if (ps < 0) ps = getenv("DEEPEEL_SAT_PCSAMPLE") != NULL;
        if (ps) {   // the two contexts never move: whichever SH-2 executes, both are read in place
            const unsigned mpc = s->state.sh2[0].cpu.pc, spc = s->state.sh2[1].cpu.pc;
            const SaturnCpu *mc = &s->state.sh2[0].cpu, *sc = &s->state.sh2[1].cpu;
            fprintf(stderr, "pc m %06x pr %06x gbr %06x s %06x spr %06x%s (frame %llu)\n", mpc, mc->pr, mc->gbr, spc, sc->pr,
                    s->state.in_slave ? " in-slave" : "", (unsigned long long)s->state.frame);
        }
    }
    {   // diagnostic: DEEPEEL_SAT_RAMDUMP=ADDR:HEXLEN:FRAME[:PATH] writes a physical bus range at one frame
        static const char *rd_env = NULL; static int rd_done = 0, rd_read;
        if (!rd_read) rd_env = getenv("DEEPEEL_SAT_RAMDUMP"), rd_read = 1;
        if (rd_env && !rd_done) {
            char spec[512]; snprintf(spec, sizeof spec, "%s", rd_env);
            char *a = spec, *colon = strchr(a, ':');
            if (colon) {
                *colon = 0; char *len_s = colon + 1; char *colon2 = strchr(len_s, ':');
                if (colon2) {
                    *colon2 = 0; char *fr_s = colon2 + 1; char *path = strchr(fr_s, ':');
                    if (path) *path++ = 0;
                    const unsigned long addr = strtoul(a, NULL, 16);
                    const unsigned long len = strtoul(len_s, NULL, 16);
                    const unsigned long long fr = strtoull(fr_s, NULL, 10);
                    if ((unsigned long long)s->state.frame == fr && len && len <= 0x100000u) {
                        FILE *f = fopen(path && *path ? path : "ramdump.bin", "wb");
                        if (f) {
                            for (unsigned long i = 0; i < len; ++i) fputc((int)saturn_peek(s, (uint32_t)(addr + i)), f);
                            fclose(f);
                            fprintf(stderr, "ramdump %06lx+%lx frame=%llu -> %s\n", addr, len, fr, path && *path ? path : "ramdump.bin");
                        }
                        rd_done = 1;
                    }
                }
            }
        }
    }
    {   // diagnostic: DEEPEEL_SAT_POKE=HEX_ADDR:HEX_BYTE:DEC_FRAME writes one byte on the bus at that frame
        static const char *pk_env = NULL; static uint32_t pk_addr, pk_value; static long pk_frame = -1; static int pk_done;
        static int pk_read;
        if (!pk_read) { pk_read = 1; pk_env = getenv("DEEPEEL_SAT_POKE"); if (pk_env && sscanf(pk_env, "%x:%x:%ld", &pk_addr, &pk_value, &pk_frame) != 3) pk_env = NULL; }
        if (pk_env && !pk_done && (long)s->state.frame == pk_frame) { saturn_poke(s, pk_addr, (uint8_t)pk_value); pk_done = 1; }
    }
    {   // diagnostic: DEEPEEL_SAT_FORCE_DISPLAY=FRAME sets TVMD display-on at that frame (what the game would show)
        static const char *fd_env = NULL; static long fd_frame = -1;
        static int fd_read;
        if (!fd_read) { fd_read = 1; fd_env = getenv("DEEPEEL_SAT_FORCE_DISPLAY"); if (fd_env) fd_frame = atol(fd_env); }
        if (fd_env && (long)s->state.frame == fd_frame) s->state.vdp2_regs[0] |= 0x80u;
    }
    {   // diagnostic: DEEPEEL_SAT_TVMD=1 prints every display-enable change of TVMD (bit 15)
        static int tv = -1;
        if (tv < 0) tv = getenv("DEEPEEL_SAT_TVMD") != NULL;
        if (tv) {
            const unsigned disp = s->state.vdp2_regs[0] >> 7;   // TVMD bit 15 lives in the high byte (offset 0)
            const unsigned hres = s->state.vdp2_regs[1] & 1u;    // HRESO bit 0 selects 427 or 455 dots per line
            static unsigned prev = ~0u, prev_hres = ~0u;
            if (prev != ~0u && (disp != prev || hres != prev_hres))
                fprintf(stderr, "tvmd disp %u->%u hres %u->%u line=%u (frame %llu)\n",
                        prev, disp, prev_hres, hres, saturn_line_cycles(s), (unsigned long long)s->state.frame);
            prev = disp; prev_hres = hres;
        }
    }
    {   // diagnostic: DEEPEEL_SAT_V1DUMP=frame prints TVMD and the first VDP1 commands at that frame
        static int vd = -1; static unsigned vd_frame;
        if (vd < 0) vd_frame = (unsigned)atol(getenv("DEEPEEL_SAT_V1DUMP") ? getenv("DEEPEEL_SAT_V1DUMP") : "0"), vd = 1;
        if (vd && s->state.frame == vd_frame) {
            for (unsigned r = 0; r < 0x180; r += 2) {
                const unsigned v = (s->state.vdp2_regs[r] << 8) | s->state.vdp2_regs[r + 1];
                if (v) fprintf(stderr, "r%03x %04x\n", r, v);
            }
            for (unsigned a = 0; a < 0x100; a += 0x20) {
                const uint8_t *m = s->state.vdp1;
                const unsigned ctrl = (m[a] << 8) | m[a + 1], size = (m[a + 10] << 8) | m[a + 11];
                fprintf(stderr, "cmd %03x ctrl %04x pmod %04x colr %04x src %04x size %04x A %5d %5d B %5d %5d C %5d %5d D %5d %5d\n",
                        a, ctrl, (m[a + 4] << 8) | m[a + 5], (m[a + 6] << 8) | m[a + 7], (m[a + 8] << 8) | m[a + 9], size,
                        (int16_t)((m[a + 12] << 8) | m[a + 13]), (int16_t)((m[a + 14] << 8) | m[a + 15]),
                        (int16_t)((m[a + 16] << 8) | m[a + 17]), (int16_t)((m[a + 18] << 8) | m[a + 19]),
                        (int16_t)((m[a + 20] << 8) | m[a + 21]), (int16_t)((m[a + 22] << 8) | m[a + 23]),
                        (int16_t)((m[a + 24] << 8) | m[a + 25]), (int16_t)((m[a + 26] << 8) | m[a + 27]));
            }
        }
    }
    {   // diagnostic: DEEPEEL_SAT_PCDUMP=addr dumps 64 bytes of work RAM High once at a given frame
        static int pd = -1;
        if (pd < 0) pd = getenv("DEEPEEL_SAT_PCDUMP") != NULL;
        if (pd && s->state.frame == 2200) {
            const SaturnCpu *c = &s->state.sh2[0].cpu;   // the master's registers, whichever SH-2 executes
            fprintf(stderr, "regs r0=%08x r1=%08x r2=%08x r3=%08x r4=%08x r5=%08x r6=%08x r7=%08x r14=%08x pc=%06x pr=%08x\n",
                    c->r[0], c->r[1], c->r[2], c->r[3], c->r[4], c->r[5], c->r[6], c->r[7], c->r[14], c->pc, c->pr);
            for (unsigned i = 0; i < 0x200; i += 16) {
                fprintf(stderr, "%06x:", 0x06003000 + i);
                for (unsigned j = 0; j < 16; j += 2)
                    fprintf(stderr, " %04x", (s->state.wram[SATURN_WRAM_SIZE + 0x3000 + i + j] << 8) | s->state.wram[SATURN_WRAM_SIZE + 0x3000 + i + j + 1]);
                fprintf(stderr, "\n");
            }
        }
    }
    vdp2reg_set(s, 5, s->state.vdp2_regs[5] & ~8u);
    saturn_cd_tick(s);
    if (s->hle && saturn_hle_active(s)) saturn_hle_boot_tick(s);
}

// Publish each INTBACK report when the corresponding SMPC phase completes.
static int port_enabled(const Saturn *s, unsigned port)
{
    return !(s->state.intback_ports & (0x20u << (port * 2)));
}

static void smpc_pad_bytes(unsigned b, uint8_t out[2])
{
    out[0] = (uint8_t)~((b & 8 ? 0x80 : 0) | (b & 4 ? 0x40 : 0) | (b & 2 ? 0x20 : 0) | (b & 1 ? 0x10 : 0) |
                        (b & 0x80 ? 8 : 0) | (b & 0x10 ? 4 : 0) | (b & 0x40 ? 2 : 0) | (b & 0x20 ? 1 : 0));   // R L D U Start A C B, active low
    out[1] = (uint8_t)~((b & 0x1000 ? 0x80 : 0) | (b & 0x100 ? 0x40 : 0) | (b & 0x200 ? 0x20 : 0) | (b & 0x400 ? 0x10 : 0) | (b & 0x800 ? 8 : 0));
}

// ST-169 table 3.16: SATURN mouse ID 0xE3, then 1st data (overflows, signs, buttons 1 = pushed),
// 2nd data |Xd| and 3rd data |Yd|, with values above 255 clamped and flagged.
static void smpc_mouse_bytes(const SaturnSmpcSlot *m, uint8_t out[3])
{
    const int dx = m->dx, dy = m->dy;
    const int ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;
    const unsigned xover = ax > 255, yover = ay > 255;
    out[0] = (uint8_t)((yover ? 0x80 : 0) | (xover ? 0x40 : 0) | (dy < 0 ? 0x20 : 0) | (dx < 0 ? 0x10 : 0) | (m->buttons & 0x0f));
    out[1] = (uint8_t)(ax > 255 ? 255 : ax);
    out[2] = (uint8_t)(ay > 255 ? 255 : ay);
}

static void smpc_slot_data(const SaturnSmpcSlot *sc, uint8_t *o, unsigned *n)
{
#define OREG(v) (o[2 * (*n)++] = (uint8_t)(v))
    switch (sc->kind) {
    case SATURN_SMPC_SLOT_PAD: {
        uint8_t d[2];
        smpc_pad_bytes(sc->buttons, d);
        OREG(0x02); OREG(d[0]); OREG(d[1]);
        break;
    }
    case SATURN_SMPC_SLOT_MOUSE: {
        uint8_t d[3];
        smpc_mouse_bytes(sc, d);
        OREG(0xe3); OREG(d[0]); OREG(d[1]); OREG(d[2]);
        break;
    }
    case SATURN_SMPC_SLOT_ANALOG: {
        uint8_t d[2];
        smpc_pad_bytes(sc->buttons, d);
        OREG(0x16); OREG(d[0]); OREG(d[1]);
        for (unsigned i = 0; i < 4; i++) OREG(sc->axes[i]);
        break;
    }
    default:
        OREG(0xff);   // tap connector with no peripheral (ST-169 figure 3.19)
        break;
    }
#undef OREG
}

static void smpc_peripherals(Saturn *s)
{
    uint8_t *o = &s->state.smpc[0x21];                  // OREG0.., one per odd byte
    unsigned n = 0;
#define OREG(v) (o[2 * n++] = (uint8_t)(v))
    for (unsigned port = 0; port < 2; port++) {
        if (!port_enabled(s, port)) continue;
        const SaturnSmpcPort *pc = &s->smpc_port_latch[port];
        if (pc->multitap == SATURN_SMPC_TAP_SEGA || pc->multitap == SATURN_SMPC_TAP_6P) {
            // ST-169 tables 3.7, 3.17, 3.21: port status = multitap ID << 4 | connectors, then a peripheral
            // data table per connector (0xFF when unconnected).
            const unsigned connectors = pc->multitap;
            OREG((pc->multitap == SATURN_SMPC_TAP_6P ? 0x10u : 0x00u) | connectors);
            for (unsigned slot = 0; slot < connectors; slot++) smpc_slot_data(&pc->slot[slot], o, &n);
            continue;
        }
        const SaturnSmpcSlot *sc = &pc->slot[0];
        const int analog = (!port && s->state.intback_latch3d) || (sc->kind == SATURN_SMPC_SLOT_ANALOG && (port == 0 || (s->state.intback_latch[port] & 0x8000u)));
        const unsigned b = sc->kind == SATURN_SMPC_SLOT_PAD || sc->kind == SATURN_SMPC_SLOT_ANALOG ? sc->buttons : s->state.intback_latch[port];
        if (sc->kind == SATURN_SMPC_SLOT_MOUSE) {
            uint8_t d[3];
            smpc_mouse_bytes(sc, d);
            OREG(0xf1); OREG(0xe3); OREG(d[0]); OREG(d[1]); OREG(d[2]);
        } else if (port == 0 || sc->kind == SATURN_SMPC_SLOT_PAD || sc->kind == SATURN_SMPC_SLOT_ANALOG || (b & 0x8000u)) {
            uint8_t d[2];
            smpc_pad_bytes(b, d);
            OREG(0xf1); OREG(analog ? 0x16 : 0x02); OREG(d[0]); OREG(d[1]);
            if (analog) {
                const uint8_t *axes = sc->kind == SATURN_SMPC_SLOT_ANALOG ? sc->axes : s->state.intback_latch_axes;
                for (unsigned i = 0; i < 4; i++) OREG(axes[i]);
            }
        } else OREG(0xf0);                              // port 2: nothing connected
    }
#undef OREG
    s->state.intback_next = 0;
    s->state.smpc[SMPC_SR] = 0xc0u | (s->state.intback_ports >> 4);
}

// SMPC area code. The BIOS refuses a disc whose area symbols (header +0x40: J T U B K A E L) do not include the console's code; a real console
// has a fixed one, the emulator follows the disc like Mednafen's "auto" region: the preferred symbol of the disc (U, J, K, E, ...), North America with no disc.
// DEEPEEL_SAT_AREA (hex) forces a code.
static uint8_t smpc_area_code(const Saturn *s)
{
    static int forced = -2;
    if (forced == -2) forced = getenv("DEEPEEL_SAT_AREA") ? (int)strtoul(getenv("DEEPEEL_SAT_AREA"), NULL, 16) : -1;
    if (forced >= 0) return (uint8_t)forced;
    if (!s->disc || s->disc_size < (size_t)s->disc_header + 0x50) return 0x04;
    const char *code = "JT?UBK???A?EL";   // area code = index in this string: 1 J, 2 T, 4 U, 5 B, 6 K, 0xA A, 0xC E, 0xD L
    // Multi-region discs ("JTUE"): Saturnus' DetectRegion keeps the first available of U, J, K, E, B, T, A, L (not the first symbol)
    static const char priority[] = "UJKEBTAL";
    for (const char *w = priority; *w; w++)
        for (const uint8_t *p = s->disc + s->disc_header + 0x40; p < s->disc + s->disc_header + 0x50; p++)
            if (*p == (uint8_t)*w)
                for (unsigned i = 1; i <= 13; i++) if (code[i - 1] == *w) return (uint8_t)i;
    return 0x04;
}

// INTBACK status report in OREG0-15: settings valid, the real-time clock (BCD), cartridge and area codes, system status, SMEM1-4.
static void smpc_status(Saturn *s, int peripherals_follow)
{
    uint8_t *o = &s->state.smpc[0x21];
    unsigned n = 0;
    o[2 * n++] = (s->state.smpc_time_set ? 0x80u : 0u) | (s->state.smpc_reset_disabled ? 0x40u : 0u);
    for (unsigned i = 0; i < sizeof s->state.smpc_rtc; i++) o[2 * n++] = s->state.smpc_rtc[i];
    o[2 * n++] = 0xff;                                  // no cartridge
    o[2 * n++] = smpc_area_code(s);                     // area code
    o[2 * n++] = 0x34 | (s->state.smpc_dot352 ? 0x40 : 0); o[2 * n++] = 0x00; // system status: DOTSEL, SYSRES/NMI
    for (unsigned i = 0; i < 4; i++) o[2 * n++] = s->state.smem[i];
    o[2 * n++] = 0x00;                                  // SMPC status
    s->state.intback_next = (uint8_t)peripherals_follow;
    s->state.smpc[SMPC_SR] = 0x40u | (peripherals_follow ? 0x20u : 0u);   // NPE: the peripheral data is next
}

static unsigned smpc_cycles(const Saturn *s, unsigned clocks)
{
    return (unsigned)(((uint64_t)clocks * second_cycles(s) + 3999999u) / 4000000u);
}

// Saturnus smpc.cpp, 4 MHz. Digital pads need four TH/TR samples
// and eight output nibbles. Assume TL is ready at each serial sample.
// first_scan: this is the command's first peripheral acquisition, asked by the command itself or by the CONTINUE
// that follows a status report (the one the time optimisation delays).
static void intback_schedule(Saturn *s, int status, int first_scan)
{
    unsigned clocks = 952u, wait = 0;
    if (!status) {
        // Saturnus smpc.cpp runs JR_WAIT(!vb) before the 120-clock preamble: a command issued during VBlank waits for the
        // end of VBlank, one issued during active display scans at once.
        const unsigned phase = s->state.video_phase;
        const unsigned active = vblank_line(s) * saturn_line_cycles(s);
        if (phase >= active) wait = saturn_frame_cycles(s) - phase;
        clocks = 120u + 2 * 380u;
        for (unsigned port = 0; port < 2; ++port) {
            if (!port_enabled(s, port)) continue;
            clocks += 2 * 50 + 26;
            if (!port && s->state.pad3d_enabled)
                clocks += 14 * 50 + 16 * 21;  // ID + six data bytes in, plus port header out
            else if (s->smpc_port_latch[port].multitap == SATURN_SMPC_TAP_SEGA || s->smpc_port_latch[port].multitap == SATURN_SMPC_TAP_6P)
                clocks += s->smpc_port_latch[port].multitap * (2 * 50 + 30 + 8 * 21);
            else if (!port || (s->state.pad[port] & 0x8000u) || s->smpc_port_latch[port].slot[0].kind != SATURN_SMPC_SLOT_NONE)
                clocks += 2 * 50 + 30 + 8 * 21;
        }
    }
    s->state.intback_status = (uint8_t)status;
    s->state.intback_next = 0;
    s->state.smpc[SMPC_SF] = 1;
    s->state.smpc_done = s->state.cycles + wait + smpc_cycles(s, clocks);
    // Saturnus smpc.cpp: the time-optimised read waits for the end of the frame before scanning, so the report,
    // its interrupt and the SF release all come at that point, with that frame's input.  A status request
    // releases SF when the command completes.
    if (first_scan && intback_time_optimised(s)) {
        const unsigned phase = s->state.video_phase;
        const unsigned vb_in = vblank_line(s) * saturn_line_cycles(s);
        // Saturnus ends the scan 5000 SMPC clocks (4 MHz) before the next VBlank-in; the master clock is the frame
        // length times the 59.826 Hz field rate in both dot modes.
        const unsigned margin = (unsigned)((uint64_t)5000u * saturn_frame_cycles(s) * (saturn_is_pal(s) ? 49880u : 59826u) / 4000000000u);
        const unsigned sf_phase = vb_in - margin;
        // The scan is timed from VBlank-in to end just before the next one: a command issued after that point (and
        // before VBlank-in) does not wait for another frame (Saturnus: OptEatTime = max(0, target - elapsed)).
        if (phase < sf_phase || phase >= vb_in) {
            const uint64_t at = s->state.cycles +
                (phase >= sf_phase ? saturn_frame_cycles(s) - phase + sf_phase : sf_phase - phase);
            s->state.smpc_sf_until = at;
            if (at > s->state.smpc_done) s->state.smpc_done = at;
        }
    }
}

static void smpc_command(Saturn *s, uint8_t command)
{
    {   // diagnostic: DEEPEEL_SAT_SMPCDBG=1 logs every command with its frame, video phase and scheduled delay
        static int dbg = -1; if (dbg < 0) dbg = getenv("DEEPEEL_SAT_SMPCDBG") != NULL;
        if (dbg) fprintf(stderr, "smpc cmd=%02x frame=%llu phase=%u clock=%llu ireg0=%02x ireg1=%02x pad=%04x pc=%08x\n", command,
                         (unsigned long long)s->state.frame, s->state.video_phase,
                         (unsigned long long)s->state.cycles,
                         s->state.smpc[0x01], s->state.smpc[0x03], s->state.pad[0], (unsigned)s->sh->cpu.pc);
    }
    s->state.smpc[SMPC_OREG31] = command;
    s->state.intback_next = 0;
    s->state.smpc_sf_until = 0;   // a new command supersedes the previous INTBACK's release schedule
    if (command == SMPC_INTBACK) {
        // A plain read samples the ports now and CONTINUE reuses that sample; the time-optimised read samples
        // again when it scans.
        intback_sample(s);
        s->state.intback_ports = s->state.smpc[0x03];
        s->state.smpc[SMPC_SR] &= ~0x20u;
        intback_schedule(s, s->state.smpc[0x01] & 1u, 1);
        return;
    }
    s->state.smpc[SMPC_SR] = 0;
    if (command == 0x16u) {   // SETTIME: the RTC epoch is independent of host time.
        for (unsigned i = 0; i < sizeof s->state.smpc_rtc; i++)
            s->state.smpc_rtc[i] = s->state.smpc[1 + 2 * i];
        s->state.smpc_time_set = 1;
        s->state.smpc_rtc_next = s->state.cycles + second_cycles(s);
    }
    if (command == 0x17u) memcpy(s->state.smem, &(uint8_t[4]){ s->state.smpc[0x01], s->state.smpc[0x03], s->state.smpc[0x05], s->state.smpc[0x07] }, 4);   // SETSMEM
    s->state.smpc[SMPC_SF] = 1;                         // busy: cleared by the tick after a short delay
    // Saturnus smpc.cpp: RESENAB and RESDISA only pay the 92-clock dispatch.
    const unsigned delay = command == 0x19u || command == 0x1au || command == 0x06u || command == 0x07u ? smpc_cycles(s, 92)
                         : command == 0x0du ? smpc_cycles(s, 400000u) : 300u;   // SYSRES: 100 ms +
    s->state.smpc_done = s->state.cycles + delay;
    if (saturn_smpc_clock_change(command)) {
        s->state.slave_on = 0;
        saturn_snd_command(s, 0);
        // Saturnus smpc.cpp resets the video devices and the SCU at command time (VDP2::Reset, VDP1::Reset, SCU_Reset): display off,
        // resolution and layer enables cleared, interrupt mask back to $BFFF with nothing pending.
        memset(s->state.vdp2_regs + 0x00, 0, 2);    // TVMD
        memset(s->state.vdp2_regs + 0x0e, 0, 2);    // RAMCTL
        memset(s->state.vdp2_regs + 0x20, 0, 2);    // BGON
        s->sh->irq_pending = 0;
        s->state.scu_isource = 0;
        poke32(s, SCU_IMS, 0xbfff);
        // Saturnus smpc.cpp: the command waits for three VBlank-in edges (!vb, vb, !vb, vb, !vb, vb), then the new clock divisor and the
        // NMI to the master SH-2 both land at the next SMPC_StartFrame, i.e. the first frame start after the third VBlank-in.
        // Issued during the active area: VBlank-in 1/2/3 fall in this frame and the two after it; the frame start follows the third.
        // Issued during VBlank: the wait first leaves it, so the edges fall one frame later.
        // VDP2::Reset also restarts the vertical counter (VCounter = 0, VPhase = active) while the horizontal phase runs on: the
        // frame in progress is stretched by the lines already elapsed (the reference frame of the 320 -> 352 switch is 405 lines).
#ifdef SATURN_PORT
        saturn_beam_sync(s);   // the counters as they were before the restart
#endif
        if (getenv("DEEPEEL_SAT_NOVRESET") == NULL) s->state.video_phase %= saturn_line_cycles(s);
        const unsigned phase = s->state.video_phase;
        const unsigned active = active_lines(s) * saturn_line_cycles(s);
        const unsigned frame = saturn_frame_cycles(s);
        s->state.smpc_done = s->state.cycles + (frame - phase) + (phase < active ? 2u : 3u) * frame;
    }
    if (command == 0x02u || command == 0x03u) {   // SSHON / SSHOFF
        if (command == 0x02u && !s->state.slave_on) {   // power-on reset of the slave SH-2
            SaturnSh2 *p = &s->state.sh2[1];
            // As before the dedicated contexts: the reset clears the parked context, its on-chip block, the pending
            // on-chip interrupts and the timer phases (everything up to the bus deadlines); the cache and the deadlines
            // keep their contents.
            memset(p, 0, offsetof(SaturnSh2, ma_until));
            p->cpu.sr = 0xf0;
            // SH7604 reset values as for the master, except BCR1.MASTER (bit 15) which is set on the slave: the BIOS reset code reads it
            // to tell the two CPUs apart (the master runs the cold start that clears work RAM, the slave waits for its entry)
            p->onchip[0x01] = 0xff; p->onchip[0x03] = 0xff; p->onchip[0x04] = 0x84;
            p->onchip[0x14] = 0xff; p->onchip[0x15] = 0xff; p->onchip[0x17] = 0xe0;
            p->onchip[0x1e2] = 0x83; p->onchip[0x1e3] = 0xf0;   // BCR1 $FFFFFFE0
            p->onchip[0x1e6] = 0x00; p->onchip[0x1e7] = 0xfc;   // BCR2
            p->onchip[0x1ea] = 0xaa; p->onchip[0x1eb] = 0xff;   // WCR
            p->onchip[0x80] = 0x18;   // WTCSR: bits 4-3 reserved, read as 1 (SH7604 12.2.2)
            p->onchip[0x10] = 0x81;   // TIER: ICIE and OVIE, as the BIOS leaves them
            p->onchip[0x66] = 0x64; p->onchip[0x67] = 0x65;   // VCRC: FICV $64, FOCV $65
            s->state.slave_cycles = s->state.cycles;
            if (s->bios && s->bios_size >= 8) {   // a real BIOS image: the slave runs its own reset vectors
                const uint8_t *b = s->bios;
                p->cpu.pc = (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
                p->cpu.r[15] = (uint32_t)b[4] << 24 | (uint32_t)b[5] << 16 | (uint32_t)b[6] << 8 | b[7];
                s->state.slave_wait = 0;
            } else {
                /* Slave reset announces readiness before jumping to its entry. */
                poke32(s, 0x06000244u, 0x32524453u); /* "2RDS" */
                slave_hle_start(s);
            }
        }
        s->state.slave_on = command == 0x02u;
    }
}

void saturn_mmio_write(Saturn *s, uint32_t address, unsigned width, uint32_t previous, uint32_t value)
{
    const uint32_t addr = saturn_physical(address);
    if (addr - SATURN_CD_REGS < 0x8000) {
        {   // diagnostic: DEEPEEL_SAT_CDCMD=1 logs CD register writes (commands) with phase and value
            static int cc = -1; if (cc < 0) cc = getenv("DEEPEEL_SAT_CDCMD") != NULL;
            if (cc) fprintf(stderr, "cdcmd f=%llu phase=%u reg=%x v=%04x pc=%08x cy=%llu\n",
                            (unsigned long long)s->state.frame, s->state.video_phase,
                            (unsigned)((addr - SATURN_CD_REGS) & 0x3f), (unsigned)value, (unsigned)s->sh->cpu.pc, (unsigned long long)s->state.cycles);
        }
        saturn_cd_write(s, address, width, value); return;
    }
    if (addr - SATURN_VDP1_REGS < 0x20) {   // VDP1 registers: PTMR (+$04) starts the drawing; the drawing is instantaneous here, so EDSR (+$10) reports
        const uint32_t reg = addr - SATURN_VDP1_REGS;   // the current frame end (CEF, bit 1) and the before-frame end (BEF, bit 0)
        {   // diagnostic: DEEPEEL_SAT_VDP1TRACE=1 logs the game's register writes
            static int trace = -1;
            if (trace < 0) trace = getenv("DEEPEEL_SAT_VDP1TRACE") != NULL;
            if (trace) fprintf(stderr, "vdp1 w %04x w%u = %0*x (frame %llu)\n", (unsigned)(SATURN_VDP1_REGS + reg), width, width * 2, value, (unsigned long long)s->state.frame);
        }
        if (reg < 0x10) for (unsigned i = 0; i < width && reg + i < 0x10; i++) s->state.vdp1_regs[reg + i] = (uint8_t)(value >> (8 * (width - 1 - i)));   // TVMR, FBCR, PTMR ... as written
        if (reg <= 3 && reg + width > 3 && (s->state.vdp1_regs[3] & 2u)) s->state.vdp1_manual_pending = 1;
        if (reg <= 5 && reg + width > 5 && (s->state.vdp1_regs[5] & 1u))
            saturn_vdp1_start(s);   // a manual start walks the list over the bus clock, like the auto start
        if (reg < 6) vdp1_mode_status(s);
        if (reg <= 0x0d && reg + width > 0x0d) s->state.vdp1_drawing = 0;   // ENDR aborts drawing without a Draw End interrupt.
        return;
    }
    if (addr - SATURN_SMPC < 0x80) {
        if (width == 1 && addr == SATURN_SMPC + SMPC_COMREG) smpc_command(s, (uint8_t)value);
        else if (width == 1 && addr == SATURN_SMPC + SMPC_SF) s->state.smpc[SMPC_SF] = 1;   // the SF port asserts busy (Saturnus sets SF on any write)
        else if (width == 1 && addr == SATURN_SMPC + 0x01 && (value & 0x80u) && s->state.intback_next) {   // CONTINUE: the peripheral data
            s->state.smpc_sf_until = 0;
            // Saturnus smpc.cpp: the optimisation wait follows the wait for CONTINUE; later CONTINUEs scan on.
            intback_schedule(s, 0, s->state.intback_status);
        }
        else if (width == 1 && addr == SATURN_SMPC + 0x01 && (value & 0x40u) && s->state.intback_next) {   // BREAK
            s->state.intback_next = 0;
            s->state.smpc_sf_until = 0;
            s->state.smpc[SMPC_SF] = 0;
        }
        return;
    }
    if (addr - (SATURN_SCU + 0x80) < 0x10) {   // DSP ports $180080-$18008F (the register image is already stored)
        {   // diagnostic: DEEPEEL_SAT_SCUDBG=1 logs control writes that start a program
            static int sd = -1;
            if (sd < 0) sd = getenv("DEEPEEL_SAT_SCUDBG") != NULL;
            if (sd && addr - SATURN_SCU == 0x80 && width == 4 && (value & 0x10000))
                fprintf(stderr, "scudsp start frame=%llu pc=%08x pr=%08x p=%08x\n",
                        (unsigned long long)s->state.frame, s->sh->cpu.pc, s->sh->cpu.pr, (unsigned)value);
        }
        saturn_scudsp_write(s, addr, width, value);
        return;
    }
    if (width != 4) return;
    if (addr == SCU_IMS) scu_latch_update(s);
    if (addr == SCU_IST) {
        const uint32_t retained = previous & value;
        poke32(s, SCU_IST, retained);
        const uint32_t scu_sources = ((1u << SATURN_IRQ_COUNT) - 1) |
                                     (1u << SATURN_IRQ_SPRITE) | (1u << SATURN_IRQ_EXT0);
        const uint32_t pending = (retained & ((1u << SATURN_IRQ_COUNT) - 1)) |
                                 ((retained & scu_status_bit(SATURN_IRQ_SPRITE)) ? 1u << SATURN_IRQ_SPRITE : 0) |
                                 ((retained & scu_status_bit(SATURN_IRQ_EXT0)) ? 1u << SATURN_IRQ_EXT0 : 0);
        s->sh->irq_pending &= ~scu_sources | pending;

    }
    if (addr - SATURN_SCU < 0x60 && ((addr - SATURN_SCU) & 0x1f) == 0x10 &&
        (value & 1) && (peek32(s, addr + 4) & 7) == 7) {
        dma(s, (addr - SATURN_SCU) >> 5);
        poke32(s, addr, value & ~1u);
    }
}

void saturn_irqlog_add(Saturn *s, unsigned cpu, unsigned source, unsigned vector, unsigned level, uint32_t pc)
{
    {   // diagnostic: DEEPEEL_SAT_IRQTRACE=1 prints every accepted interrupt with its frame and video phase
        static int tr = -1; if (tr < 0) tr = getenv("DEEPEEL_SAT_IRQTRACE") != NULL;
        if (tr) fprintf(stderr, "irq frame=%llu cpu=%u src=%u vec=%u lvl=%u pc=%06x phase=%u\n",
                        (unsigned long long)s->state.frame, cpu, source, vector, level, pc, s->state.video_phase);
    }
    SAT_EV(s, SAT_EV_IRQ, cpu, pc, vector, level, source);
    const unsigned ring = cpu == 2 ? 1u : 0u;
    uint8_t *e = s->state.irqlog[ring][s->state.irqlog_total[ring]++ & 255u];
    const uint32_t clock = (uint32_t)s->state.cycles;
    memset(e, 0, 16);
    for (unsigned i = 0; i < 4; i++) { e[i] = (uint8_t)(clock >> (8 * i)); e[4 + i] = (uint8_t)(pc >> (8 * i)); }
    e[8] = (uint8_t)vector; e[9] = (uint8_t)(vector >> 8); e[10] = (uint8_t)source; e[11] = (uint8_t)cpu; e[12] = (uint8_t)level;
}

void saturn_irqlog_export(const Saturn *s, unsigned ring, uint8_t *out)
{
    const uint32_t total = s->state.irqlog_total[ring], n = total < 256u ? total : 256u;
    memset(out, 0, 4112);
    for (unsigned i = 0; i < 4; i++) out[i] = (uint8_t)(total >> (8 * i));
    // oldest first, newest last, right-aligned in the ring like the CD log
    for (uint32_t k = 0; k < n; k++) memcpy(out + 16 + (256u - n + k) * 16, s->state.irqlog[ring][(total - n + k) & 255u], 16);
}
