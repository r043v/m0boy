/* The PPU: VRAM/CGRAM/OAM ports, the counter latches, DMA/HDMA, and a line
 * renderer for the eight background modes and the objects.  The renderer
 * samples the registers once per line, at the line's start: a write inside a
 * line reaches the next one (mid-scanline change points are not modelled).
 *
 * Rendered: modes 0-7 (offset-per-tile, direct color, the hires modes 5/6,
 * mode 7 with EXBG), pseudo-hires, mosaic, the two windows and their logic,
 * the sub screen and the color math, overscan and OBJ interlace.  The output
 * stays 256 pixels wide: a hires pair is averaged.  Screen interlace shows
 * one field only (the even rows of modes 5/6). */
#include "snes.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef SNES_VIDEO_CAPTURE
uint8_t snes_vram_dirty[65536 >> 8];
uint8_t snes_cgram_dirty[512 >> 8];
uint8_t snes_oam_dirty[512 >> 8];
void (*snes_video_capture_hook)(const snes_t *m, unsigned y);
#endif

static uint16_t vword(unsigned a) {
    a &= 0xffff;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    if (__builtin_expect(a != 0xffff, 1)) { /* one load */
        uint16_t w;
        __builtin_memcpy(&w, machine.vram + a, 2);
        return w;
    }
#endif
    return (uint16_t)(machine.vram[a] | (unsigned)machine.vram[(a + 1) & 0xffff] << 8);
}

static unsigned vram_word(void) {
    unsigned a = machine.vmaddr;
    switch ((machine.ppu_regs[0x15] >> 2) & 3) {
    case 1: return (a & 0xff00) | ((a & 0x1f) << 3) | ((a >> 5) & 7);
    case 2: return (a & 0xfe00) | ((a & 0x3f) << 3) | ((a >> 6) & 7);
    case 3: return (a & 0xfc00) | ((a & 0x7f) << 3) | ((a >> 7) & 7);
    default: return a;
    }
}
static void vram_inc(unsigned high) {
    static const unsigned step[4] = {1, 32, 128, 128};
    if (((machine.ppu_regs[0x15] >> 7) & 1) == high)
        machine.vmaddr += step[machine.ppu_regs[0x15] & 3];
}
/* the word $2139/$213A read next: loaded when the address is set, then
 * before each read's increment (the first word after an address reads twice) */
static void vram_prefetch(void) { machine.vram_prefetch = vword(vram_word() << 1); }

static unsigned oam_offset(unsigned addr) {
    addr &= 0x3ff;
    return addr < 0x200 ? addr : 0x200 + (addr & 31);
}

static void oam_reload(void) {
    machine.oamaddr = ((machine.ppu_regs[2] | ((unsigned)machine.ppu_regs[3] & 1) << 8) << 1) & 0x3ff;
}

void snes_ppu_vblank(void) {
    if (!(machine.ppu_regs[0] & 0x80)) oam_reload();
}

void snes_ppu_frame_start(void) {
    if (!(machine.ppu_regs[0] & 0x80)) machine.obj_range_over = machine.obj_time_over = 0;
}

/* the H/V counters, latched by $2137 or the fall of $4201 bit 7: the dot is
 * four master clocks, the CPU cycle six */
void snes_ppu_latch_counters(int write) {
    const int64_t master = 6LL * (int64_t)(machine.cpu.cycles + machine.dma_stolen -
                                            machine.frame_start) +
                           (int64_t)machine.cpu.slow +
                           (int64_t)snes_cpu_access_ticks(write) +
                           (int64_t)snes_cpu_refresh_extra(write);
    if (!machine.s9x_idle_skip && snes_cpu_virt_hc() != -0x7fffffff) {
        const int64_t pos = (int64_t)snes_cpu_virt_line() * 1364 + (int64_t)snes_cpu_virt_hc();
        int64_t line = pos / 1364, hc = pos % 1364;
        if (hc < 0) { hc += 1364; line--; }
        const unsigned hcv = (unsigned)hc;
        const int field = (machine.video_flags & SNES_VIDEO_ODD) != 0;
        const int interlace = (machine.video_flags & SNES_VIDEO_INTERLACE) != 0;
        unsigned dot;
        if (!machine.pal && !interlace && line == 240 && field)
            dot = hcv >> 2;
        else
            dot = (hcv - ((hcv > 1292) << 1) - ((hcv > 1310) << 1)) >> 2;
        if (dot > 339) dot = 339;
        machine.ophct = (uint16_t)dot;
        machine.opvct = (uint16_t)line;
        machine.counters_latched = 1;
    } else
        snes_ppu_latch_at_master(master);
}

void snes_ppu_write(uint16_t at, uint8_t v) {
    unsigned r = at & 0xff;
    if (r >= 0x40) return;
    /* leaving forced blank on the first vblank line reloads the OAM address (as bsnes) */
    const int oam_rearm = r == 0x00 && (machine.ppu_regs[0] & 0x80) && machine.scanline == machine.vblank_line;
    machine.ppu_regs[r] = v;
    if (oam_rearm) oam_reload();
    switch (r) {
    case 0x02: case 0x03: oam_reload(); break;
    case 0x04: {
        unsigned a = machine.oamaddr;
        if (!(a & 1)) machine.oam_latch = v;
        if (a & 0x200) machine.oam[oam_offset(a)] = v;
        else if (a & 1) {
            machine.oam[oam_offset(a - 1)] = machine.oam_latch;
            machine.oam[oam_offset(a)] = v;
        }
#ifdef SNES_VIDEO_CAPTURE
        if (!(a & 0x200)) { snes_oam_dirty[oam_offset(a) >> 8] = 1; snes_oam_dirty[oam_offset(a - 1) >> 8] = 1; }
#endif
        machine.oamaddr = (a + 1) & 0x3ff;
        break;
    }
    case 0x0d: case 0x0e: case 0x0f: case 0x10:
    case 0x11: case 0x12: case 0x13: case 0x14:
        if (r <= 0x0e) { /* the same ports feed the mode 7 scroll, through its latch */
            const uint16_t m7 = (uint16_t)(v << 8 | machine.m7_latch);
            if (r == 0x0d) machine.m7_hofs = m7;
            else machine.m7_vofs = m7;
            machine.m7_latch = v;
        }
        if (r & 1) /* BGnHOFS: odd ports */
            machine.scroll[r - 0x0d] = (uint16_t)(((unsigned)v << 8 | (machine.scroll_latch & ~7u) |
                                                   (machine.scroll_latch2 & 7u)) & 0x1fff);
        else machine.scroll[r - 0x0d] = (uint16_t)(((unsigned)v << 8 | machine.scroll_latch) & 0x1fff);
        machine.scroll_latch = v;
        if (r & 1) machine.scroll_latch2 = v;
        break;
    case 0x1b: case 0x1c: case 0x1d: case 0x1e:
    case 0x1f: case 0x20: /* the mode 7 parameters share one latch */
        machine.m7[(r - 0x1b) * 2] = machine.m7_latch;
        machine.m7[(r - 0x1b) * 2 + 1] = v;
        machine.m7_latch = v;
        break;
    case 0x16: machine.vmaddr = (machine.vmaddr & 0xff00) | v; vram_prefetch(); break;
    case 0x17: machine.vmaddr = (machine.vmaddr & 0x00ff) | (unsigned)v << 8; vram_prefetch(); break;
    case 0x18: case 0x19: {
        const unsigned va_ = ((vram_word() << 1) + (r & 1)) & 0xffff;
        machine.vram[va_] = v;
#ifdef SNES_VIDEO_CAPTURE
        snes_vram_dirty[va_ >> 8] = 1;
#endif
        vram_inc(r & 1);
        break;
    }
    case 0x21: machine.cgaddr = (unsigned)v << 1; break;
    case 0x32: /* COLDATA: the fixed color, one channel per bit set */
        if (v & 0x20) machine.fixed_color = (uint16_t)((machine.fixed_color & ~31u) | (v & 31));
        if (v & 0x40) machine.fixed_color = (uint16_t)((machine.fixed_color & ~0x3e0u) | ((v & 31) << 5));
        if (v & 0x80) machine.fixed_color = (uint16_t)((machine.fixed_color & ~0x7c00u) | ((v & 31) << 10));
        break;
    case 0x22:
        if (!(machine.cgaddr & 1)) machine.cg_latch = v;
        else {
            machine.cgram[(machine.cgaddr - 1) & 511] = machine.cg_latch;
            machine.cgram[machine.cgaddr & 511] = v & 0x7f;
#ifdef SNES_VIDEO_CAPTURE
            snes_cgram_dirty[((machine.cgaddr - 1) & 511) >> 8] = 1;
            snes_cgram_dirty[(machine.cgaddr & 511) >> 8] = 1;
#endif
        }
        machine.cgaddr = (machine.cgaddr + 1) & 511;
        break;
    }
}

uint8_t snes_ppu_read(uint16_t at) {
    unsigned r = at & 0xff;
    if (r == 0x37) { /* SLHV */
        if (machine.wrio & 0x80) snes_ppu_latch_counters(0);
        return machine.cpu.mdr;
    }
    if (r == 0x38) {
        uint8_t v = machine.oam[oam_offset(machine.oamaddr)];
        machine.oamaddr = (machine.oamaddr + 1) & 0x3ff;
        machine.ppu1_mdr = v;
        return v;
    }
    if (r == 0x39 || r == 0x3a) {
        const unsigned high = r == 0x3a;
        const uint8_t v = (uint8_t)(machine.vram_prefetch >> (high * 8));
        machine.ppu1_mdr = v;
        if (((machine.ppu_regs[0x15] >> 7) & 1u) == high) {
            vram_prefetch();
            vram_inc(high);
        }
        return v;
    }
    if (r == 0x3b) {
        const uint8_t v = machine.cgram[machine.cgaddr & 511];
        if (!(machine.cgaddr & 1u)) machine.ppu2_mdr = v;
        else machine.ppu2_mdr = (uint8_t)((machine.ppu2_mdr & 0x80) | (v & 0x7f));
        machine.cgaddr = (machine.cgaddr + 1) & 511;
        return machine.ppu2_mdr;
    }
    if (r == 0x34 || r == 0x35 || r == 0x36) {
        /* MPYL/M/H: the signed product of the mode 7's A ($211B) and the
         * last byte written to its B ($211C) */
        const unsigned p = (unsigned)((int32_t)(int16_t)(machine.m7[0] | machine.m7[1] << 8) *
                                      (int32_t)(int8_t)machine.m7[3]) & 0xFFFFFFu;
        machine.ppu1_mdr = (uint8_t)(p >> ((r - 0x34) * 8));
        return machine.ppu1_mdr;
    }
    if (r == 0x3c || r == 0x3d) { /* OPHCT/OPVCT: low byte, then bit 8 */
        const unsigned which = r - 0x3c, bit = 1u << which;
        const uint16_t c = which ? machine.opvct : machine.ophct;
        if (!(machine.counter_toggle & bit)) machine.ppu2_mdr = (uint8_t)c;
        else machine.ppu2_mdr = (uint8_t)((machine.ppu2_mdr & 0xfe) | ((c >> 8) & 1));
        machine.counter_toggle ^= (uint8_t)bit;
        return machine.ppu2_mdr;
    }
    if (r == 0x3e) { /* STAT77: the sprite flags, PPU1's version */
        machine.ppu1_mdr = (uint8_t)(((machine.obj_time_over ? 0x80 : 0) |
                                      (machine.obj_range_over ? 0x40 : 0)) |
                                     (machine.ppu1_mdr & 0x10) | 1);
        return machine.ppu1_mdr;
    }
    if (r == 0x3f) { /* STAT78: field, latch flag, region, PPU2's version */
        const unsigned field = machine.s9x_idle_skip ? machine.frames & 1u :
                               (machine.video_flags & SNES_VIDEO_ODD) != 0;
        unsigned latched;
        if (!(machine.wrio & 0x80)) latched = 1;
        else { latched = machine.counters_latched; machine.counters_latched = 0; }
        machine.ppu2_mdr = (uint8_t)((field << 7) | (latched << 6) |
                                     (machine.pal ? 0x10 : 0) | (machine.ppu2_mdr & 0x20) | 3);
        machine.counter_toggle = 0;
        return machine.ppu2_mdr;
    }
    return machine.cpu.mdr;
}

/* the transfer modes' B-side register offsets and unit sizes, shared by
 * the general DMA and the HDMA */
static const uint8_t dma_offsets[8][4] = {
    {0,0,0,0}, {0,1,0,1}, {0,0,0,0}, {0,0,1,1},
    {0,1,2,3}, {0,1,0,1}, {0,0,0,0}, {0,0,1,1}
};
static const uint8_t dma_periods[8] = {1,2,2,4,4,4,2,4};

/* diagnosis only: date the DMA writes to the watched WRAM byte */
static void dma_watch_probe(uint32_t a, uint8_t v) {
    if (snes_watch_file && (((a >> 16) == 0x7e || (a >> 16) == 0x7f) ? (a & 0x1FFFF) == snes_watch_addr
                            : (a & 0x1FFF) == snes_watch_addr))
        fprintf(snes_watch_file, "DMA sl=%u f=%u a=%06x v=%02x\n",
                machine.scanline, machine.frames, a, v);
}

/* the A address of a transfer cannot name the B bus or the CPU's I/O pages */
static int dma_addr_valid(uint32_t abus) {
    if ((abus & 0x40ff00u) == 0x2100u) return 0;
    if ((abus & 0x40fe00u) == 0x4000u) return 0;
    if ((abus & 0x40ffe0u) == 0x4200u) return 0;
    if ((abus & 0x40ff80u) == 0x4300u) return 0;
    return 1;
}
void snes_dma_run(uint32_t deadline, int immediate) {
    /* snes9x runs a whole general-DMA channel at the $420B write: it
     * transfers every byte at once and charges the S-CPU a single
     * SLOW_ONE_CYCLE * (count+1) (dma.cpp S9xDoDMA).  m0boy instead paces
     * the channel byte by byte against the slice deadlines, which delays
     * the boot WRAM clear by about a frame and a half.  In the snes9x
     * compatibility profile the deadline check drops out: the transfers
     * all happen at the write and the charged time still comes off the
     * CPU's slices through its own clock. */
    const uint32_t dl = machine.mdma_bulk ? UINT32_MAX : deadline;
    /* bulk mode pays the bus time to the CPU's clock directly (snes9x's
     * CPU.Cycles += count * SLOW_ONE_CYCLE), not to dma_stolen: a whole
     * channel charged into dma_stolen would underflow the slice ends. */
    #define DMA_CHARGE(master) do { \
        if (machine.mdma_bulk) { \
            /* snes9x 1.43's S9xDoDMA (dma.cpp:485 vs 755) only bills \
             * SLOW_ONE_CYCLE * (count + 1) on A->B transfers; the B->A \
             * branch runs with CPU.InDMA = TRUE and bills zero cycles. */ \
            if (!(d[0] & 0x80)) { \
                machine.cpu.slow += (master); \
                machine.cpu.cycles += (uint32_t)snes_settle(&machine.cpu); \
            } \
        } else snes_dma_charge(master); \
    } while (0)
    while (machine.mdma_mask) {
        unsigned ch = 0;
        while (!(machine.mdma_mask & (1u << ch))) ++ch;
        uint8_t *d = machine.dma[ch];
        if (!machine.mdma_left) {
            if (!immediate && (int32_t)(dl - machine.cpu.cycles - machine.dma_stolen) <= 0)
                return;
            machine.mdma_left = d[5] | d[6] << 8;
            if (!machine.mdma_left) machine.mdma_left = 65536;
            machine.mdma_phase = 0;
            DMA_CHARGE(8);
            if (!immediate && !machine.s9x_idle_skip) machine.mdma_clocks += 8u;
            SNES_SINK(dma, ch, (uint32_t)d[4] << 16 | d[3] << 8 | d[2],
                      d[1], machine.mdma_left, d[0]);
        }
        const uint32_t byte_cycles = (8u + machine.dma_frac + 5u) / 6u;
        if (!immediate &&
            (int32_t)(dl - machine.cpu.cycles - machine.dma_stolen - byte_cycles) < 0)
            return;
        DMA_CHARGE(8);
        if (!immediate && !machine.s9x_idle_skip) machine.mdma_clocks += 8u;
        const unsigned mode = d[0] & 7;
        uint16_t addr = d[2] | d[3] << 8;
        const uint32_t a = (uint32_t)d[4] << 16 | addr;
        const uint32_t b = 0x2100u | (uint8_t)(d[1] + dma_offsets[mode][machine.mdma_phase]);
        if (d[0] & 0x80) { const uint8_t bv_ = snes_bus_read(b);
            dma_watch_probe(a, bv_); if (dma_addr_valid(a)) snes_bus_write(a, bv_); }
        else {
            SNES_ACCESS((b == 0x2118 || b == 0x2119) ? SNES_ROM_VRAM : SNES_ROM_DMA);
            snes_bus_write(b, dma_addr_valid(a) ? snes_bus_read(a) : 0);
        }
        if (!machine.s9x_idle_skip) {
            const int64_t off_ = 6LL * ((int64_t)machine.cpu.cycles + (int64_t)machine.dma_stolen -
                                        (int64_t)machine.line_start) +
                                 (int64_t)machine.cpu.slow + (int64_t)machine.dma_frac -
                                 (int64_t)(snes_ppu_line_master(machine.scanline) % 6u);
            snes_hdma_dma_edge((int32_t)off_);
            const int64_t off2_ = 6LL * ((int64_t)machine.cpu.cycles + (int64_t)machine.dma_stolen -
                                         (int64_t)machine.line_start) +
                                  (int64_t)machine.cpu.slow + (int64_t)machine.dma_frac -
                                  (int64_t)(snes_ppu_line_master(machine.scanline) % 6u);
            const uint64_t mast2_ = 6ULL * ((uint64_t)machine.cpu.cycles + (uint64_t)machine.dma_total) +
                                    (uint64_t)machine.cpu.slow + machine.dma_frac;
            snes_auto_joypad_sync(mast2_, machine.scanline, (int32_t)off2_);
        }
        if (!(d[0] & 8)) addr += (d[0] & 0x10) ? -1 : 1;
        d[2] = addr;
        d[3] = addr >> 8;
        --machine.mdma_left;
        d[5] = (uint8_t)machine.mdma_left;
        d[6] = (uint8_t)(machine.mdma_left >> 8);
        machine.mdma_phase = (machine.mdma_phase + 1u) % dma_periods[mode];
        if (!machine.mdma_left) machine.mdma_mask &= (uint8_t)~(1u << ch);
    }
    machine.mdma_phase = 0;
    if (!immediate && !machine.mdma_mask && !machine.s9x_idle_skip && machine.mdma_clocks) {
        /* bsnes dma_edge() trailing alignment against the next CPU bus
         * cycle; the following access is normally an 8-clock fetch/stack
         * cycle in the games this profile targets. */
        const unsigned sp = machine.mdma_sp ? machine.mdma_sp : 6u;
        const unsigned trail = sp - (machine.mdma_clocks % sp);
        snes_dma_charge(trail);
        machine.mdma_clocks = 0;
    }
}

void snes_dma_start(uint8_t mask, int immediate) {
    if (!mask || machine.mdma_mask) return;
    machine.mdma_mask = mask;
    if (immediate) {
        snes_dma_charge(18);
        snes_dma_run(0, 1);
    } else machine.mdma_fetch_pending = 1;
}

static unsigned hdma_line_charged;
static void hdma_charge(unsigned master) {
    hdma_line_charged += master;
    if (machine.s9x_idle_skip) {
        machine.cpu.slow += master;
        machine.cpu.cycles += (uint32_t)snes_settle(&machine.cpu);
    } else {
        snes_dma_charge(master);
    }
}

/* The HDMA: one unit per line, run at the line's H-Blank, its bus time
 * paid like the general DMA's (18 master clocks a line, 8 a channel, 8 a
 * byte, 16 more an indirect pointer).  Each enabled channel walks its table at
 * A1Bx/A2Ax: a 0 count byte ends the channel for the frame, bit 7 of the
 * count byte repeats the entry's unit every line for count lines, and
 * 01h-7Fh transfer one unit then pause count-1 lines.  Indirect mode
 * (DMAPx bit 6) loads DASx from a 16-bit table pointer per entry, the
 * data bank being DASBx; the data address always increments. */
void snes_hdma_line(void) {
    if (!machine.s9x_idle_skip) return;
    hdma_line_charged = 0;
    unsigned overhead = 8; /* hdma_run()'s 8-clock header, once a line */
    for (unsigned ch = 0; ch < 8; ch++) {
        if (!(machine.hdma_enable & (1u << ch)) || machine.hdma_done[ch]) continue;
        uint8_t *d = machine.dma[ch];
        hdma_charge(overhead + 8);
        overhead = 0;
        if (!machine.hdma_run[ch]) {
            machine.hdma_run[ch] = 1; /* started this frame, possibly mid-frame */
            machine.hdma_count[ch] = 0;
            d[8] = d[2]; d[9] = d[3]; /* the table pointer reloads */
        }
        const unsigned mode = d[0] & 7;
        const uint16_t period = dma_periods[mode];
        if (!machine.hdma_count[ch]) {
            uint16_t table = d[8] | d[9] << 8;
            const uint32_t at = (uint32_t)d[4] << 16 | table;
            SNES_ACCESS(SNES_ROM_DMA);
            const uint8_t b = snes_bus_read(at);
            /* S9xGetByte marks RAM reads even while InDMA is set. Only
             * the descriptor and indirect pointer use the mapped reads
             * in S9xDoHDMA. The payload is read through a raw pointer. */
            if (machine.s9x_idle_skip) snes_s9x_mark_data_read(at);
            table++;
            if ((d[0] & 0x40) && (b || !machine.s9x_idle_skip)) {
                const uint32_t base = (uint32_t)d[4] << 16;
                SNES_ACCESS(SNES_ROM_DMA);
                const uint8_t low = snes_bus_read(base | table);
                SNES_ACCESS(SNES_ROM_DMA);
                const uint32_t next = base | (uint16_t)(table + 1);
                const uint8_t high = snes_bus_read(next);
                if (machine.s9x_idle_skip) {
                    snes_s9x_mark_data_read(base | table);
                    snes_s9x_mark_data_read(next);
                }
                const uint16_t p = (uint16_t)(low | high << 8);
                /* snes9x 1.43 charges SLOW_ONE_CYCLE << 2 (32 master clocks) for
                 * an indirect HDMA pointer reload (dma.cpp:987); hardware is 16. */
                hdma_charge(machine.s9x_idle_skip ? 32 : 16);
                table += 2;
                d[5] = (uint8_t)p; d[6] = (uint8_t)(p >> 8); /* DASx: the data address */
            }
            d[8] = (uint8_t)table; d[9] = (uint8_t)(table >> 8);
            if (!b) {
                machine.hdma_done[ch] = 1;
                machine.hdma_run[ch] = 0;
                continue;
            }
            machine.hdma_len[ch] = b & 0x7F;
            machine.hdma_count[ch] = b & 0x7F;
            machine.hdma_rep[ch] = b >> 7;
        }
        if ((machine.hdma_rep[ch] && machine.hdma_count[ch]) ||
            (!machine.hdma_rep[ch] && machine.hdma_count[ch] == machine.hdma_len[ch])) {
            hdma_charge(8u * period);
            SNES_SINK(dma, ch, (d[0] & 0x40) ? (uint32_t)d[7] << 16 | d[5] | d[6] << 8
                                             : (uint32_t)d[4] << 16 | d[8] | d[9] << 8,
                      d[1], period, d[0] | 0x100u);
            for (unsigned j = 0; j < period; j++) {
                const uint32_t bport = 0x2100u | (uint8_t)(d[1] + dma_offsets[mode][j]);
                if (d[0] & 0x40) { /* indirect: the data at DASBx/DASx */
                    const uint32_t a = (uint32_t)d[7] << 16 | d[5] | d[6] << 8;
                    if (d[0] & 0x80) { const uint8_t bv_ = snes_bus_read(bport); dma_watch_probe(a, bv_); if (dma_addr_valid(a)) snes_bus_write(a, bv_); }
                    else { SNES_ACCESS((bport == 0x2118 || bport == 0x2119) ? SNES_ROM_VRAM : SNES_ROM_DMA); snes_bus_write(bport, dma_addr_valid(a) ? snes_bus_read(a) : 0); }
                    const uint16_t da = (uint16_t)(d[5] | d[6] << 8) + 1;
                    d[5] = (uint8_t)da; d[6] = (uint8_t)(da >> 8);
                } else { /* direct: the table itself is the data */
                    const uint32_t a = (uint32_t)d[4] << 16 | d[8] | d[9] << 8;
                    if (d[0] & 0x80) { const uint8_t bv_ = snes_bus_read(bport); dma_watch_probe(a, bv_); if (dma_addr_valid(a)) snes_bus_write(a, bv_); }
                    else { SNES_ACCESS((bport == 0x2118 || bport == 0x2119) ? SNES_ROM_VRAM : SNES_ROM_DMA); snes_bus_write(bport, dma_addr_valid(a) ? snes_bus_read(a) : 0); }
                    const uint16_t ta = (uint16_t)(d[8] | d[9] << 8) + 1;
                    d[8] = (uint8_t)ta; d[9] = (uint8_t)(ta >> 8);
                }
            }
        }
        if (machine.hdma_count[ch]) machine.hdma_count[ch]--;
    }
}


/* ---- bsnes-compatible HDMA state machine (non-s9x profiles) ---- */
static unsigned hdma_enabled_count(void) {
    unsigned n = 0;
    for (unsigned i = 0; i < 8; i++) if (machine.hdma_enable & (1u << i)) n++;
    return n;
}
static unsigned hdma_active_count(void) {
    unsigned n = 0;
    for (unsigned i = 0; i < 8; i++)
        if ((machine.hdma_enable & (1u << i)) && !machine.hdma_completed[i]) n++;
    return n;
}
static int hdma_active_after(unsigned i) {
    for (unsigned n = i + 1; n < 8; n++)
        if ((machine.hdma_enable & (1u << n)) && !machine.hdma_completed[n]) return 1;
    return 0;
}
static uint8_t hdma_dma_read(uint32_t abus) {
    if (!dma_addr_valid(abus)) return 0;
    return snes_bus_read(abus);
}
static unsigned hdma_update(unsigned i) {
    uint8_t *d = machine.dma[i];
    unsigned clocks = 8;
    uint16_t addr = (uint16_t)(d[8] | d[9] << 8);
    uint8_t b = hdma_dma_read((uint32_t)d[4] << 16 | addr);
    if ((d[10] & 0x7fu) == 0) {
        d[10] = b;
        addr++;
        machine.hdma_completed[i] = (d[10] == 0);
        machine.hdma_do_transfer[i] = !machine.hdma_completed[i];
        if (d[0] & 0x40) {
            clocks += 8;
            uint8_t lo = hdma_dma_read((uint32_t)d[4] << 16 | addr);
            addr++;
            uint16_t ia = (uint16_t)(lo << 8);
            if (!machine.hdma_completed[i] || hdma_active_after(i)) {
                clocks += 8;
                uint8_t hi = hdma_dma_read((uint32_t)d[4] << 16 | addr);
                addr++;
                ia = (uint16_t)((ia >> 8) | (hi << 8));
            }
            d[5] = (uint8_t)ia;
            d[6] = (uint8_t)(ia >> 8);
        }
        d[8] = (uint8_t)addr;
        d[9] = (uint8_t)(addr >> 8);
    }
    return clocks;
}
static unsigned hdma_init_run(void) {
    unsigned clocks = 8;
    for (unsigned i = 0; i < 8; i++) {
        if (!(machine.hdma_enable & (1u << i))) continue;
        uint8_t *d = machine.dma[i];
        d[8] = d[2];
        d[9] = d[3];
        d[10] = 0;
        clocks += hdma_update(i);
    }
    return clocks;
}
static unsigned hdma_run_line(void) {
    static const unsigned transfer_length[8] = { 1, 2, 2, 4, 4, 4, 2, 4 };
    unsigned clocks = 8;
    for (unsigned i = 0; i < 8; i++) {
        if (!(machine.hdma_enable & (1u << i)) || machine.hdma_completed[i]) continue;
        uint8_t *d = machine.dma[i];
        if (machine.hdma_do_transfer[i]) {
            const unsigned mode = d[0] & 7;
            const unsigned length = transfer_length[mode];
            for (unsigned index = 0; index < length; index++) {
                uint32_t a;
                if (d[0] & 0x40) {
                    uint16_t ia = (uint16_t)(d[5] | d[6] << 8);
                    a = (uint32_t)d[7] << 16 | ia;
                    ia++;
                    d[5] = (uint8_t)ia; d[6] = (uint8_t)(ia >> 8);
                } else {
                    uint16_t ha = (uint16_t)(d[8] | d[9] << 8);
                    a = (uint32_t)d[4] << 16 | ha;
                    ha++;
                    d[8] = (uint8_t)ha; d[9] = (uint8_t)(ha >> 8);
                }
                const uint32_t bport = 0x2100u | (uint8_t)(d[1] + dma_offsets[mode][index]);
                if (d[0] & 0x80) { const uint8_t bv_ = snes_bus_read(bport); dma_watch_probe(a, bv_); if (dma_addr_valid(a)) snes_bus_write(a, bv_); }
                else { SNES_ACCESS((bport == 0x2118 || bport == 0x2119) ? SNES_ROM_VRAM : SNES_ROM_DMA);
                       snes_bus_write(bport, dma_addr_valid(a) ? snes_bus_read(a) : 0); }
                clocks += 8;
            }
        }
    }
    for (unsigned i = 0; i < 8; i++) {
        if (!(machine.hdma_enable & (1u << i)) || machine.hdma_completed[i]) continue;
        uint8_t *d = machine.dma[i];
        d[10]--;
        machine.hdma_do_transfer[i] = (d[10] & 0x80) != 0;
        clocks += hdma_update(i);
    }
    return clocks;
}
void snes_hdma_line_start(unsigned line) {
    if (machine.s9x_idle_skip) return;
    if (line == 0) {
        machine.hdma_init_triggered = 0;
        for (unsigned i = 0; i < 8; i++) {
            machine.hdma_completed[i] = 0;
            machine.hdma_do_transfer[i] = 0;
        }
    }
    if (line < machine.vblank_line) machine.hdma_triggered = 0;
    machine.hdma_pending = 0;
}
/* One bus edge of a general DMA: pending HDMA runs first, then the line
 * trigger checks, matching bsnes dma_edge() while status.dma_active. */
void snes_hdma_dma_edge(int32_t hcounter) {
    if (machine.s9x_idle_skip) return;
    const int32_t vline = snes_cpu_virt_line();
    if (machine.hdma_pending) {
        machine.hdma_pending = 0;
        if (hdma_enabled_count()) {
            const unsigned internal = machine.hdma_mode == 0 ? hdma_init_run() : hdma_run_line();
            machine.mdma_clocks += internal;
            snes_dma_charge(internal);
        }
    }
    if (!machine.hdma_init_triggered && vline == 0 &&
        hcounter >= 12 + (int32_t)machine.dma_d) {
        machine.hdma_init_triggered = 1;
        if (hdma_enabled_count()) { machine.hdma_pending = 1; machine.hdma_mode = 0; }
    }
    if (!machine.hdma_triggered && vline < machine.vblank_line &&
        hcounter >= 1104) {
        machine.hdma_triggered = 1;
        if (hdma_active_count()) { machine.hdma_pending = 1; machine.hdma_mode = 1; }
    }
}
unsigned snes_hdma_last_clocks;
void snes_hdma_bus_op(int32_t hcounter, unsigned clock_count) {
    snes_hdma_last_clocks = 0;
    if (machine.s9x_idle_skip) return;
    const int32_t vline = snes_cpu_virt_line();
    if (machine.hdma_pending) {
        machine.hdma_pending = 0;
        if (hdma_enabled_count()) {
            const unsigned align = 8u - ((machine.dma_d + hcounter) & 7u);
            const unsigned internal = machine.hdma_mode == 0 ? hdma_init_run() : hdma_run_line();
            const unsigned dma_clocks = align + internal;
            const unsigned trail = clock_count - (dma_clocks % clock_count);
            snes_dma_charge(align + internal + trail);
            snes_hdma_last_clocks = align + internal + trail;
        }
    }
    if (!machine.hdma_init_triggered && vline == 0 &&
        hcounter >= 12 + (int32_t)machine.dma_d) {
        machine.hdma_init_triggered = 1;
        if (hdma_enabled_count()) { machine.hdma_pending = 1; machine.hdma_mode = 0; }
    }
    if (!machine.hdma_triggered && vline < machine.vblank_line &&
        hcounter >= 1104) {
        machine.hdma_triggered = 1;
        if (hdma_active_count()) { machine.hdma_pending = 1; machine.hdma_mode = 1; }
    }
}

/* ---- the line renderer ---- */

#define WIDE 512

/* the objects' sizes by OBSEL bits 5-7, small and large */
static const uint8_t obj_width[8][2] = {
    {8,16},{8,32},{8,64},{16,32},{16,64},{32,64},{16,32},{16,32}
};
static const uint8_t obj_height[8][2] = {
    {8,16},{8,32},{8,64},{16,32},{16,64},{32,64},{32,64},{32,32}
};

/* Eight pixels at once: byte i of the result is bit 7-i of `plane`, the i-th
 * pixel from the left; mirrored, byte i is bit i. */
static inline uint64_t spread(unsigned plane) {
    return ((uint64_t)(plane & 255u) * 0x8040201008040201ULL >> 7) & 0x0101010101010101ULL;
}
static inline uint64_t spread_mirrored(unsigned plane) {
    return __builtin_bswap64(spread(plane));
}

/* One line of objects: the 32 first sprites in priority order that touch the
 * line (more set the range flag), then 34 tile slivers fetched from the last
 * of them backwards, so the time-over losses fall on the highest priority
 * ones.  Sprites left or right of the screen do not count, except X=-256.
 * level[x] is 0 when empty, else the OAM priority plus one. */
static unsigned object_line(unsigned y, uint8_t color[256], uint8_t level[256]) {
    unsigned drawn = 0;
    const uint8_t obsel = machine.ppu_regs[1];
    const unsigned size_mode = obsel >> 5;
    const unsigned interlace = (machine.ppu_regs[0x33] >> 1) & 1;
    const unsigned first = (machine.ppu_regs[3] & 0x80) ? (machine.ppu_regs[2] >> 1) : 0;
    unsigned selected[32], ns = 0, slivers = 0;
    const unsigned heights[2] = { obj_height[size_mode][0] >> interlace,
                                  obj_height[size_mode][1] >> interlace };
    for (unsigned n = 0; n < 128; n++) {
        const unsigned i = (first + n) & 127;
        const uint8_t *o = machine.oam + i * 4;
        const unsigned high = (machine.oam[512 + i / 4] >> ((i & 3) * 2)) & 3;
        if (((y - o[1]) & 255) >= heights[high >> 1]) continue;
        const int w = obj_width[size_mode][high >> 1];
        const int x0 = (int)o[0] - ((high & 1) ? 256 : 0);
        if (x0 != -256 && x0 <= -w) continue;
        if (ns == 32) {
            machine.obj_range_over = 1;
            break;
        }
        selected[ns++] = i;
    }
    for (int n = (int)ns - 1; n >= 0; n--) {
        const unsigned i = selected[n];
        const uint8_t *o = machine.oam + i * 4;
        const unsigned high = (machine.oam[512 + i / 4] >> ((i & 3) * 2)) & 3;
        const unsigned w = obj_width[size_mode][high >> 1], h = obj_height[size_mode][high >> 1];
        const int x0 = (int)o[0] - ((high & 1) ? 256 : 0);
        unsigned py = ((y - o[1]) & 255) << interlace;
        if (o[3] & 0x80) /* a tall sprite flips each square half on its own */
            py = h <= w ? h - 1 - py : py < w ? w - 1 - py : w * 3 - 1 - py;
        unsigned base = (obsel & 7) * 0x4000u;
        if (o[3] & 1) base += (((obsel >> 3) & 3) + 1) * 0x2000u;
        for (unsigned column = 0; column < w; column += 8) {
            const int left = x0 + (int)column;
            if (x0 != -256 && (left <= -8 || left >= 256)) continue;
            if (slivers == 34) {
                machine.obj_time_over = 1;
                return drawn;
            }
            slivers++;
            if (!color) continue;
            const unsigned flipped = (o[3] & 0x40) ? w - 8 - column : column;
            const unsigned tile = ((o[2] + (py >> 3) * 16) & 0xf0) | ((o[2] + (flipped >> 3)) & 15);
            const unsigned row = base + tile * 32 + (py & 7) * 2;
            const unsigned lo = vword(row), hi = vword(row + 16);
            if (!(lo | hi)) continue;
            drawn = 1;
            uint64_t pixels = (o[3] & 0x40)
                ? spread_mirrored(lo) | spread_mirrored(lo >> 8) << 1 |
                  spread_mirrored(hi) << 2 | spread_mirrored(hi >> 8) << 3
                : spread(lo) | spread(lo >> 8) << 1 | spread(hi) << 2 | spread(hi >> 8) << 3;
            const uint8_t base_color = (uint8_t)(128 + ((o[3] >> 1) & 7) * 16);
            const uint8_t rank = (uint8_t)(((o[3] >> 4) & 3) + 1);
            if ((unsigned)left <= 248u) { /* wholly on screen: the eight dots at once */
                const uint64_t low7 = 0x7f7f7f7f7f7f7f7fULL, ones = 0x0101010101010101ULL;
                const uint64_t opaque = (((((pixels & low7) + low7) | pixels) >> 7) & ones) * 255u;
                uint64_t colors, ranks;
                memcpy(&colors, color + left, 8); /* little-endian: byte 0 is the leftmost dot */
                memcpy(&ranks, level + left, 8);
                colors = (colors & ~opaque) | ((pixels + base_color * ones) & opaque);
                ranks = (ranks & ~opaque) | ((rank * ones) & opaque);
                memcpy(color + left, &colors, 8);
                memcpy(level + left, &ranks, 8);
                continue;
            }
            for (int x = left; pixels; x++, pixels >>= 8) {
                const unsigned c = pixels & 255u;
                if (c && (unsigned)x < 256u) {
                    color[x] = (uint8_t)(base_color + c);
                    level[x] = rank;
                }
            }
        }
    }
    return drawn;
}

/* the tile-based modes' bits per pixel, BG1 to BG4 */
static const uint8_t mode_bpp[8][4] = {
    {2,2,2,2}, {4,4,2,0}, {4,4,0,0}, {8,4,0,0},
    {8,2,0,0}, {4,2,0,0}, {4,0,0,0}, {0,0,0,0},
};

/* The priorities, higher in front: the table's class is mode 0, mode 1,
 * modes 2-6 or mode 7; the BG values by the tile's priority bit, the
 * objects' by OAM priority. */
static const uint8_t bg_level[4][4][2] = {
    {{8,11},{7,10},{2,5},{1,4}},
    {{7,10},{6,9},{2,4},{0,0}},
    {{3,7},{1,5},{0,0},{0,0}},
    {{3,3},{1,5},{0,0},{0,0}},
};
static const uint8_t obj_level[4][4] = {{3,6,9,12}, {3,5,8,11}, {2,4,6,8}, {2,4,6,7}};

static unsigned priority_class(unsigned mode) {
    return mode == 0 ? 0 : mode == 1 ? 1 : mode == 7 ? 3 : 2;
}

static uint16_t cg_color(unsigned index) {
    return (uint16_t)(machine.cgram[(index * 2) & 511] | machine.cgram[(index * 2 + 1) & 511] << 8);
}

/* direct color: the index BBGGGRRR plus one low bit a channel from the
 * tile's palette number */
static uint16_t direct_color(unsigned index, unsigned palette) {
    const unsigned red = (index & 7) << 2 | (palette & 1) << 1;
    const unsigned green = ((index >> 3) & 7) << 2 | (palette & 2);
    const unsigned blue = ((index >> 6) & 3) << 3 | (palette & 4);
    return (uint16_t)(red | green << 5 | blue << 10);
}

/* the tilemap entry of background `bg` under the pixel (x, y); the tiles are
 * 1 << wshift pixels wide and 1 << hshift high */
static uint16_t map_entry(unsigned bg, unsigned x, unsigned y, unsigned wshift, unsigned hshift) {
    const unsigned sc = machine.ppu_regs[7 + bg];
    const unsigned tx = x >> wshift, ty = y >> hshift;
    unsigned page = 0;
    if (sc & 1) page = (tx >> 5) & 1;
    if (sc & 2) page += ((ty >> 5) & 1) << (sc & 1);
    return vword((sc & 0xfc) * 0x200u + page * 0x800u + ((ty & 31) * 32 + (tx & 31)) * 2);
}

/* One tile background's line: `width` pixels (512 in the hires modes) of
 * BGR555 color and priority level, 0 transparent.  `line` is the vertical
 * position before the scroll.  Modes 2, 4 and 6 replace a column's scroll
 * from BG3's map (offset-per-tile): the first column excepted, the entry
 * above the column gives the horizontal offset, the one below it the
 * vertical (mode 4 has a single entry, its bit 15 choosing the axis);
 * bit 13 applies it to BG1, bit 14 to BG2. */
static void bg_line(unsigned mode, unsigned bg, unsigned line, unsigned width,
                    uint16_t *color, uint8_t *level) {
    const uint8_t *r = machine.ppu_regs;
    const unsigned bpp = mode_bpp[mode][bg];
    const unsigned hires = width == WIDE;
    const unsigned big = (r[5] >> (4 + bg)) & 1;
    const unsigned wshift = 3 + (big | hires), hshift = 3 + big;
    const unsigned hscroll = machine.scroll[bg * 2] & 0x3ff, vscroll = machine.scroll[bg * 2 + 1] & 0x3ff;
    const unsigned msize = (r[6] & (1u << bg)) ? (r[6] >> 4) + 1u : 1u;
    const unsigned base = ((r[0x0b + bg / 2] >> ((bg & 1) * 4)) & 15) * 0x2000u;
    const unsigned cls = priority_class(mode);
    const unsigned opt = (mode == 2 || mode == 4 || mode == 6) && bg < 2;
    const unsigned direct = bpp == 8 && (r[0x30] & 1);
    const unsigned map_width = 1u << wshift, map_height = 1u << hshift;
    const unsigned base_level = mode == 1 && bg == 2 && (r[5] & 8) ? 12 : bg_level[cls][bg][1];
    unsigned block = 0, in_block = 0;
    for (unsigned x = 0; x < width;) {
        const unsigned column_x = x >> hires; /* in 256-dot units */
        if (msize > 1 && (!hires || !(x & 1))) {
            if (in_block == msize) { in_block = 0; block = column_x; }
            in_block++;
        }
        const unsigned sx = msize > 1 ? block : column_x;
        const unsigned fine = (hires && msize == 1) ? x & 1 : 0;
        unsigned hx = (sx << hires) + fine + (hscroll << hires);
        unsigned vy = line + vscroll;
        if (opt) {
            const unsigned pos = sx + (hscroll & 7);
            if (pos >= 8) {
                const unsigned big3 = (r[5] >> 6) & 1, shift3 = 3 + big3;
                const unsigned ox = (pos - 8) + (machine.scroll[4] & 0x3f8);
                const unsigned oy = machine.scroll[5] & 0x3ff;
                const uint16_t first = map_entry(2, ox, oy, shift3, shift3);
                uint16_t h = first, v = 0;
                if (mode == 4) {
                    if (first & 0x8000) { v = first; h = 0; }
                } else v = map_entry(2, ox, oy + 8, shift3, shift3);
                const unsigned valid = 0x2000u << bg;
                if (h & valid) hx = (sx << hires) + fine + (((h & 0x3f8u) + (hscroll & 7)) << hires);
                if (v & valid) vy = line + (v & 0x3ffu);
            }
        }
        const uint16_t entry = map_entry(bg, hx, vy, wshift, hshift);
        const unsigned flip = !!(entry & 0x4000);
        const unsigned px = (hx & (map_width - 1)) ^ (flip ? map_width - 1 : 0);
        const unsigned py = (vy & (map_height - 1)) ^ ((entry & 0x8000) ? map_height - 1 : 0);
        const unsigned tile = (entry + (px >> 3) + (py >> 3) * 16) & 0x3ff;
        const unsigned row = base + tile * (bpp * 8u) + (py & 7) * 2;
        unsigned count = 1;
        if (msize == 1 && !opt) {
            count = 8 - (hx & 7);
            if (count > width - x) count = width - x;
        }
        const unsigned palette = (entry >> 10) & 7;
        const unsigned palette_start = (mode == 0 ? bg * 32 : 0) + (palette << bpp);
        const unsigned priority = (entry & 0x2000) ? base_level : bg_level[cls][bg][0];
        const unsigned p01 = vword(row);
        const unsigned p23 = bpp >= 4 ? vword(row + 16) : 0;
        const unsigned p45 = bpp == 8 ? vword(row + 32) : 0;
        const unsigned p67 = bpp == 8 ? vword(row + 48) : 0;
        if (!(p01 | p23 | p45 | p67)) { /* an empty sliver */
            memset(level + x, 0, count);
            x += count;
            continue;
        }
        uint64_t pixels;
        if (flip) {
            pixels = spread_mirrored(p01) | spread_mirrored(p01 >> 8) << 1;
            if (bpp >= 4) pixels |= spread_mirrored(p23) << 2 | spread_mirrored(p23 >> 8) << 3;
            if (bpp == 8)
                pixels |= spread_mirrored(p45) << 4 | spread_mirrored(p45 >> 8) << 5 |
                          spread_mirrored(p67) << 6 | spread_mirrored(p67 >> 8) << 7;
        } else {
            pixels = spread(p01) | spread(p01 >> 8) << 1;
            if (bpp >= 4) pixels |= spread(p23) << 2 | spread(p23 >> 8) << 3;
            if (bpp == 8)
                pixels |= spread(p45) << 4 | spread(p45 >> 8) << 5 |
                          spread(p67) << 6 | spread(p67 >> 8) << 7;
        }
        /* the leftmost pixel on screen first: px runs backwards when flipped */
        pixels >>= 8u * ((px & 7) ^ (flip ? 7u : 0u));
        if (count == 8 && !direct) { /* a whole sliver, no branch on its dots */
            const uint64_t low7 = 0x7f7f7f7f7f7f7f7fULL;
            const uint64_t levels = (((((pixels & low7) + low7) | pixels) >> 7) & 0x0101010101010101ULL) * priority;
            memcpy(level + x, &levels, 8); /* little-endian: byte 0 is the leftmost dot */
            const uint8_t *colors = machine.cgram + (bpp == 8 ? 0 : palette_start * 2);
            /* a transparent dot gets color 0: its level hides it */
            for (unsigned k = 0; k < 8; k++, pixels >>= 8)
                memcpy(color + x + k, colors + (pixels & 255u) * 2, 2);
            x += 8;
            continue;
        }
        for (unsigned end = x + count; x < end; x++, pixels >>= 8) {
            const unsigned index = pixels & 255u;
            level[x] = index ? priority : 0;
            if (!index) continue;
            if (bpp == 8) color[x] = direct ? direct_color(index, palette) : cg_color(index);
            else color[x] = cg_color(palette_start + index);
        }
    }
}

static int sext13(unsigned v) { return (int)((v & 0x1fffu) ^ 0x1000u) - 0x1000; }
static int m7_clip(int n) { return (n & 0x2000) ? (n | ~0x3ff) : (n & 0x3ff); }

/* Mode 7's line for BG1, or EXBG's BG2 (the same samples, bit 7 the
 * priority).  The map sits in the low bytes of the first 32 KiB words, the
 * 8bpp tiles in the high bytes.  The matrix is signed 8.8, the scroll and
 * centre 13 bits, with the hardware's truncation of the products to 1/4
 * pixel; M7SEL flips the screen and chooses the outside: wrap,
 * transparent, or tile 0. */
static void mode7_line(unsigned bg, unsigned line, uint16_t *color, uint8_t *level) {
    const uint8_t *r = machine.ppu_regs;
    const unsigned sel = r[0x1a];
    const int a = (int16_t)(machine.m7[0] | machine.m7[1] << 8);
    const int b = (int16_t)(machine.m7[2] | machine.m7[3] << 8);
    const int c = (int16_t)(machine.m7[4] | machine.m7[5] << 8);
    const int d = (int16_t)(machine.m7[6] | machine.m7[7] << 8);
    const int cx = sext13(machine.m7[8] | machine.m7[9] << 8);
    const int cy = sext13(machine.m7[10] | machine.m7[11] << 8);
    const int h = m7_clip(sext13(machine.m7_hofs) - cx);
    const int v = m7_clip(sext13(machine.m7_vofs) - cy);
    const int y = (sel & 2) ? 255 - (int)line : (int)line;
    /* The hardware truncates each product to 1/4 pixel; Snes9x 1.43 keeps
     * the full 32-bit sum (gfx.cpp RENDER_BACKGROUND_MODE7), so the
     * compatibility profile must not truncate or rotated Mode 7 edges
     * shift by a pixel sliver (Star Ocean's intro ship). */
    const int ox = machine.s9x_idle_skip
        ? a * h + b * v + b * y + cx * 256
        : ((a * h) & ~63) + ((b * v) & ~63) + ((b * y) & ~63) + cx * 256;
    const int oy = machine.s9x_idle_skip
        ? c * h + d * v + d * y + cy * 256
        : ((c * h) & ~63) + ((d * v) & ~63) + ((d * y) & ~63) + cy * 256;
    const unsigned msize = (r[6] & (1u << bg)) ? (r[6] >> 4) + 1u : 1u;
    const unsigned over = sel >> 6;
    unsigned block = 0, in_block = 0;
    for (unsigned x = 0; x < 256; x++) {
        if (in_block == msize) { in_block = 0; block = x; }
        in_block++;
        const int sx = (sel & 1) ? 255 - (int)block : (int)block;
        const int u = (ox + a * sx) >> 8, w = (oy + c * sx) >> 8;
        const int outside = ((u | w) & ~0x3ff) != 0;
        level[x] = 0;
        if (outside && over == 2) continue;
        unsigned tile = 0;
        if (!(outside && over == 3))
            tile = machine.vram[(((unsigned)w >> 3) & 127) * 256 + (((unsigned)u >> 3) & 127) * 2];
        unsigned index = machine.vram[tile * 128u + (w & 7) * 16u + (u & 7) * 2u + 1];
        unsigned high = 0;
        if (bg) { high = index >> 7; index &= 127; }
        if (!index) continue;
        level[x] = bg_level[3][bg][high];
        color[x] = (!bg && (r[0x30] & 1)) ? direct_color(index, 0) : cg_color(index);
    }
}

/* Whether the pixel is inside layer's window area: layers 0-3 the BGs, 4 the
 * objects, 5 the color window.  A selector's bit 1 enables a window, bit 0
 * inverts it; the bounds are inclusive; with both enabled the layer's logic
 * combines them, with none the pixel is outside. */
static unsigned in_window(unsigned layer, unsigned x) {
    const uint8_t *r = machine.ppu_regs;
    const unsigned sel = r[0x23 + (layer >> 1)] >> ((layer & 1) * 4);
    const unsigned en1 = (sel >> 1) & 1, en2 = (sel >> 3) & 1;
    const unsigned one = (unsigned)(x >= r[0x26] && x <= r[0x27]) ^ (sel & 1);
    const unsigned two = (unsigned)(x >= r[0x28] && x <= r[0x29]) ^ ((sel >> 2) & 1);
    if (!en2) return en1 ? one : 0;
    if (!en1) return two;
    switch (((layer < 4 ? r[0x2a] : r[0x2b]) >> ((layer & 3) * 2)) & 3) {
    case 0: return one | two;
    case 1: return one & two;
    case 2: return one ^ two;
    default: return one ^ two ^ 1;
    }
}

typedef struct {
    uint16_t bg[4][WIDE];
    uint8_t level[4][WIDE];
    uint8_t obj_color[256], obj_level[256];
    uint8_t window[6][256];
} line_t;

/* One screen of the line: each dot's color and front layer (0-3 the BGs,
 * 4 the objects, 5 the backdrop, CGRAM's color 0). */
typedef struct {
    uint16_t color[256];
    uint8_t layer[256];
} screen_t;

/* One background over a screen: it takes the dots where its level is above
 * what is there and no window masks it.  `step` and `first` pick the main or
 * sub half-dots of a hires line.  Every load is unconditional and the choice
 * is a mask, so that the compiler runs it several dots at a time (a
 * conditional load of color[] kept the loop scalar). */
static inline __attribute__((always_inline)) void
compose_bg(screen_t *restrict s, uint8_t *restrict best,
           const uint16_t *restrict color, const uint8_t *restrict level,
           const uint8_t *restrict mask, unsigned bg,
           unsigned step, unsigned first) {
    for (unsigned x = 0; x < 256; x++) {
        const unsigned at = x * step + first;
        const uint8_t v = level[at], was = best[x], layer = s->layer[x];
        const uint16_t c = color[at], old = s->color[x];
        const uint8_t take = (uint8_t)-((v > was) & (mask[x] == 0));
        const uint16_t take16 = (uint16_t)(int8_t)take;
        best[x] = (uint8_t)((v & take) | (was & ~take));
        s->layer[x] = (uint8_t)((bg & take) | (layer & ~take));
        s->color[x] = (uint16_t)((c & take16) | (old & ~take16));
    }
}

/* The front layer among those TM/TS enables and the windows leave, over the
 * whole line.  `present` holds the backgrounds this line has drawn, `objects`
 * whether any sprite dot exists. */
static void compose(screen_t *s, const line_t *l, unsigned sub, unsigned present,
                    unsigned objects, unsigned step, unsigned first, unsigned cls) {
    static const uint8_t no_mask[256];
    const uint8_t *r = machine.ppu_regs;
    const unsigned enabled = r[0x2c + sub], masked = r[0x2e + sub];
    uint8_t best[256];
    const uint16_t backdrop = cg_color(0);
    for (unsigned x = 0; x < 256; x++) {
        best[x] = 0;
        s->layer[x] = 5;
        s->color[x] = backdrop;
    }
    for (unsigned bg = 0; bg < 4; bg++) {
        if (!(enabled & present & (1u << bg))) continue;
        const uint8_t *mask = (masked & (1u << bg)) ? l->window[bg] : no_mask;
        if (step == 1)
            compose_bg(s, best, l->bg[bg], l->level[bg], mask, bg, 1, 0);
        else
            compose_bg(s, best, l->bg[bg], l->level[bg], mask, bg, 2, first);
    }
    if (!objects || !(enabled & 0x10)) return;
    const uint8_t *mask = (masked & 0x10) ? l->window[4] : no_mask;
    for (unsigned x = 0; x < 256; x += 8) {
        uint64_t any; /* most of a line has no object dot: skip eight at once */
        memcpy(&any, l->obj_level + x, 8);
        if (!any) continue;
        for (unsigned k = x; k < x + 8; k++) {
            const unsigned rank = l->obj_level[k];
            if (rank && !mask[k] && obj_level[cls][rank - 1] > best[k]) {
                s->color[k] = cg_color(l->obj_color[k]);
                s->layer[k] = 4;
            }
        }
    }
}

/* CGWSEL's two-bit region choices: never, outside the color window,
 * inside it, always */
static unsigned in_region(unsigned choice, unsigned inside) {
    return choice == 3 || (choice == 1 && !inside) || (choice == 2 && inside);
}

/* The color math of a line: `inside` tells the dots in the color window,
 * `clips` and `maths` are indexed by it.  16-bit lanes and no branch on data,
 * so the compiler runs it several dots at a time. */
static inline __attribute__((always_inline)) void
math_dots(uint16_t *restrict out, const screen_t *restrict main_screen,
          const screen_t *restrict sub_screen, const uint8_t *restrict inside,
          const uint8_t *restrict obj_color, const unsigned clips[2],
          const unsigned maths[2], const unsigned subtract) {
    const uint8_t *r = machine.ppu_regs;
    const unsigned layers = r[0x31] & 0x3f;
    const uint16_t fixed = machine.fixed_color;
    const uint16_t halve = (r[0x31] & 0x40) ? 0xffff : 0, from_sub = (r[0x30] & 2) ? 0xffff : 0;
    const uint16_t clip0 = clips[0] ? 0xffff : 0, clip1 = clips[1] ? 0xffff : 0;
    const uint16_t math0 = maths[0] ? 0xffff : 0, math1 = maths[1] ? 0xffff : 0;
    const uint16_t s9x_back = machine.s9x_idle_skip && !from_sub ? 0xffff : 0;
    uint16_t on[6];
    for (unsigned k = 0; k < 6; k++) on[k] = (layers >> k & 1) ? 0xffff : 0;
    for (unsigned x = 0; x < 256; x++) {
        const uint16_t in = (uint16_t)-(uint16_t)inside[x];
        const uint16_t layer = main_screen->layer[x];
        const uint16_t clipped = (uint16_t)((in & clip1) | (~in & clip0));
        const uint16_t m = (uint16_t)(main_screen->color[x] & ~clipped & 0x7fff);
        /* the objects take part with their palettes 4-7 only */
        const uint16_t high_object = (uint16_t)-(uint16_t)(obj_color[x] >= 0xc0);
        const uint16_t selected = (uint16_t)(
            (on[0] & -(layer == 0)) | (on[1] & -(layer == 1)) | (on[2] & -(layer == 2)) |
            (on[3] & -(layer == 3)) | (on[4] & -(layer == 4) & high_object) |
            (on[5] & -(layer == 5)));
        const uint16_t apply = (uint16_t)(selected & ((in & math1) | (~in & math0)));
        const uint16_t backdrop = (uint16_t)(from_sub & -(sub_screen->layer[x] == 5));
        const uint16_t take_sub = (uint16_t)(from_sub & ~backdrop);
        const uint16_t a = (uint16_t)(((sub_screen->color[x] & take_sub) | (fixed & ~take_sub)) & 0x7fff);
        /* no half where the sub screen is in use and transparent (its
         * backdrop stands for the fixed colour).  Snes9x also adds it
         * whole on the main backdrop in fixed-colour mode
         * (S9xUpdateScreen's backdrop pass), the console halves there */
        const uint16_t full_backdrop = (uint16_t)(
            backdrop | (s9x_back & (uint16_t)-(layer == 5)));
        const uint16_t half = (uint16_t)(halve & ~clipped & ~full_backdrop);
        /* color_math() on 16 bits */
        const uint16_t differ = (uint16_t)(m ^ a);
        uint16_t full, halved;
        if (!subtract) {
            const uint16_t sum = (uint16_t)(m + a);
            const uint16_t even = (uint16_t)(sum - (differ & 0x0421));
            const uint16_t carry = (uint16_t)(even & 0x8420);
            full = (uint16_t)((uint16_t)(sum - carry) | (uint16_t)(carry - (carry >> 5)));
            halved = (uint16_t)(even >> 1);
        } else {
            const uint16_t diff = (uint16_t)(m - a + 0x8420);
            const uint16_t kept = (uint16_t)((uint16_t)(diff - (differ & 0x8420)) & 0x8420);
            full = (uint16_t)((uint16_t)(diff - kept) & (uint16_t)(kept - (kept >> 5)));
            halved = (uint16_t)((full & 0x7bde) >> 1);
        }
        const uint16_t result = (uint16_t)((halved & half) | (full & ~half));
        out[x] = (uint16_t)((result & apply) | (m & ~apply));
    }
}

static void math_line(uint16_t *out, const screen_t *main_screen, const screen_t *sub_screen,
                      const uint8_t *inside, const uint8_t *obj_color,
                      const unsigned clips[2], const unsigned maths[2]) {
    if (machine.ppu_regs[0x31] & 0x80)
        math_dots(out, main_screen, sub_screen, inside, obj_color, clips, maths, 1);
    else
        math_dots(out, main_screen, sub_screen, inside, obj_color, clips, maths, 0);
}

/* 5-bit channel to 8 bits under INIDISP's brightness, rebuilt on a change */
static const uint8_t *intensity_table(unsigned bright) {
    static uint8_t table[32];
    static unsigned built = 16;
    if (built != bright) {
        built = bright;
        for (unsigned i = 0; i < 32; i++) table[i] = (uint8_t)((i * 255u * bright + 232u) / (31u * 15u));
    }
    return table;
}

/* A line of BGR555 colors to RGB bytes through one table per brightness,
 * built on first use (a game may change INIDISP on every line). */
static void put_line(uint8_t *row, const uint16_t *color, unsigned bright) {
    static uint8_t table[16][32768][4];
    static uint16_t built;
    if (!(built & (1u << bright))) {
        const uint8_t *intensity = intensity_table(bright);
        for (unsigned c = 0; c < 32768; c++) {
            table[bright][c][0] = intensity[c & 31];
            table[bright][c][1] = intensity[(c >> 5) & 31];
            table[bright][c][2] = intensity[(c >> 10) & 31];
        }
        built |= (uint16_t)(1u << bright);
    }
    /* four bytes a dot, the fourth overwritten by the next one */
    for (unsigned x = 0; x < 255; x++, row += 3) memcpy(row, table[bright][color[x] & 0x7fff], 4);
    memcpy(row, table[bright][color[255] & 0x7fff], 3);
}

uint8_t snes_skip_render;
void snes_render_line(unsigned y, uint8_t *row) {
    const uint8_t *r = machine.ppu_regs;
    /* a new size applies once the running block ends (fullsnes, $2106) */
    /* the overscan picture starts below line 0: going back up is a new frame,
     * whose blocks count from line 0 */
    const int new_frame = !y || y < machine.mosaic_top;
    if (new_frame || y >= (unsigned)machine.mosaic_top + machine.mosaic_rows) {
        const unsigned rows = (r[6] >> 4) + 1u;
        machine.mosaic_top = (uint8_t)(new_frame ? y - y % rows : y);
        machine.mosaic_rows = (uint8_t)rows;
    }
    if (snes_skip_render) return;
    const unsigned mode = r[5] & 7, bright = r[0] & 15;
    if (r[0] & 0x80) { /* forced blank */
        if (row) memset(row, 0, 256 * 3);
        return;
    }
    if (!row) {
        if (!machine.obj_range_over || !machine.obj_time_over) object_line(y, NULL, NULL);
        return;
    }
    static line_t l; /* scratch: rebuilt for every line */
    const unsigned hires_mode = mode == 5 || mode == 6;
    const unsigned hires = hires_mode || (r[0x33] & 8);
    const unsigned width = hires_mode ? WIDE : 256;
    const unsigned used = r[0x2c] | r[0x2d];
    memset(l.obj_level, 0, sizeof l.obj_level);
    const unsigned objects = object_line(y, l.obj_color, l.obj_level);
    unsigned present = 0;
    for (unsigned bg = 0; bg < 4; bg++) {
        const unsigned exists = mode == 7 ? bg == 0 || (bg == 1 && (r[0x33] & 0x40)) : mode_bpp[mode][bg] != 0;
        if (!exists || !(used & (1u << bg))) continue;
        present |= 1u << bg;
        /* the screen's line y is the PPU's line y+1; a vertical mosaic block
         * repeats its first line */
        unsigned line = y;
        if (r[6] & (1u << (mode == 7 ? 0 : bg))) line = machine.mosaic_top;
        line++;
        if (hires_mode && (r[0x33] & 1)) line <<= 1;
        if (mode == 7) mode7_line(bg, line, l.bg[bg], l.level[bg]);
        else bg_line(mode, bg, line, width, l.bg[bg], l.level[bg]);
    }
    /* the color math ($2130 ccpp--sd): the main pixel clips to black in one
     * region, the math is prevented in another; the layers $2131 selects add
     * or subtract the sub screen or the fixed color, halved by $2131 bit 6
     * except over a clipped pixel or when the operand is the fixed color */
    const unsigned clip = r[0x30] >> 6, prevent = (r[0x30] >> 4) & 3;
    const unsigned from_sub = r[0x30] & 2;
    const unsigned math = prevent != 3 && (r[0x31] & 0x3f);
    const unsigned color_window = clip == 1 || clip == 2 || (math && (prevent == 1 || prevent == 2));
    const unsigned windows = (r[0x2c] & r[0x2e]) | (r[0x2d] & r[0x2f]) | (color_window ? 0x20u : 0);
    for (unsigned w = 0; w < 6; w++) {
        if (!(windows & (1u << w))) continue;
        if (!(r[0x23 + (w >> 1)] & (0xau << ((w & 1) * 4)))) {
            memset(l.window[w], 0, sizeof l.window[w]);
            continue;
        }
        for (unsigned x = 0; x < 256; x++)
            l.window[w][x] = (uint8_t)in_window(w, x);
    }
    const unsigned cls = priority_class(mode);
    const unsigned need_sub = hires || (math && from_sub);
    static screen_t main_screen, sub_screen;
    compose(&main_screen, &l, 0, present, objects, hires_mode ? 2 : 1, hires_mode, cls);
    if (need_sub) compose(&sub_screen, &l, 1, present, objects, hires_mode ? 2 : 1, 0, cls);
    if (!math && !clip && !hires) { /* the front colors go out as they are */
        put_line(row, main_screen.color, bright);
        return;
    }
    /* by the pixel being outside or inside the color window */
    const unsigned clips[2] = { in_region(clip, 0), in_region(clip, 1) };
    const unsigned maths[2] = { math && !in_region(prevent, 0), math && !in_region(prevent, 1) };
    static const uint8_t outside[256];
    uint16_t mixed[256];
    math_line(mixed, &main_screen, &sub_screen, color_window ? l.window[5] : outside,
              l.obj_color, clips, maths);
    if (!hires) { put_line(row, mixed, bright); return; }
    const uint8_t *intensity = intensity_table(bright);
    for (unsigned x = 0; x < 256; x++, row += 3) { /* the two half-dots averaged */
        const unsigned m = mixed[x], sub_color = need_sub ? sub_screen.color[x] : 0;
        for (unsigned k = 0; k < 3; k++)
            row[k] = (uint8_t)((intensity[(m >> 5 * k) & 31] + intensity[(sub_color >> 5 * k) & 31]) >> 1);
    }
}

void snes_render(uint8_t *rgb) {
    for (unsigned y = 0; y < 224; y++)
        snes_render_line(y, rgb + y * 256u * 3u);
}
