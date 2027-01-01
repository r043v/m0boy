/* The SA-1: a second 65816 core (the shared interpreter's second
 * instance — no recompiled regions) with its own bus, talking to the
 * S-CPU through $2200-$23FF.  The register semantics follow the
 * published SA-1 documentation (Anomie's regs.txt, fullsnes) with the
 * bsnes core as reading reference; the implementation is our own C.
 * Not modelled: DMA bus contention, arithmetic carry-in. */
#include <stdint.h>
#include <string.h>
#include "snes.h"

void snes_interp_run(snes_cpu_t *cpu, uint32_t until);

static snes_sa1_t *const s = &machine.sa1;
#ifdef SNES_TRACE
snes_sa1_sinks_t snes_sa1_sinks;
snes_sa1_access_t snes_sa1_next_read;
#endif

static uint8_t observed_read(snes_sa1_space_t space, unsigned address,
                             snes_sa1_access_t access, uint8_t value) {
    (void)space; (void)address; (void)access;
    SNES_SA1_SINK(access, space, address, access, value);
    return value;
}

static uint8_t sa1_reg_read(uint32_t at);
static void sa1_reg_write(uint32_t at, uint8_t v);

/* ---- the SA-1's own bus ---- */

static int sa1_iram_window(uint32_t at) {
    const unsigned bank = at >> 16, off = at & 0xFFFF;
    if (!(bank <= 0x3F || (bank >= 0x80 && bank <= 0xBF))) return 0;
    return (off < 0x0800) || (off >= 0x3000 && off < 0x3800);
}

static unsigned sa1_iram_offset(uint32_t at) {
    const unsigned off = at & 0xFFFF;
    return off < 0x0800 ? off : off - 0x3000;
}

/* Each Super MMC register controls a 1 MiB ROM segment. The mode bits
 * select whether to remap the half-bank windows as well as $C0-$FF. */
static uint8_t sa1_rom_read(uint32_t at, snes_sa1_access_t access) {
    const unsigned bank = at >> 16, off = at & 0xFFFF;
    const uint8_t segment[] = {s->cb, s->db, s->eb, s->fb};
    const uint8_t remap[] = {s->cbmode, s->dbmode, s->ebmode, s->fbmode};
    uint32_t offset;
    if (bank >= 0xC0) {
        offset = (uint32_t)segment[(bank - 0xC0) >> 4] * 0x100000u +
                 ((bank & 15) << 16) + off;
    } else if (!(bank & 0x40) && off >= 0x8000) {
        const unsigned slot = ((bank >> 6) & 2) | ((bank >> 5) & 1);
        offset = ((bank & 31) << 15) | (off & 0x7FFF);
        offset += (uint32_t)(remap[slot] ? segment[slot] : slot) * 0x100000u;
    } else {
        return machine.cpu.mdr;
    }
    if (offset >= machine.cpu.rom_bytes) return machine.cpu.mdr;
    SNES_SINK(rom, offset, SNES_ROM_SA1);
    return observed_read(SNES_SA1_ROM, offset, access, machine.cpu.rom[offset]);
}

#define BWRAM_MASK 0x3FFFFu
#define IRAM_MASK 0x7FFu

static uint8_t iram_read(unsigned address, snes_sa1_access_t access) {
    address &= IRAM_MASK;
    return observed_read(SNES_SA1_IRAM, address, access, s->iram[address]);
}

static void iram_write(unsigned address, uint8_t value) {
    address &= IRAM_MASK;
    s->iram[address] = value;
    SNES_SA1_SINK(access, SNES_SA1_IRAM, address, SNES_SA1_WRITE, value);
}

static uint8_t bwram_read(unsigned address, snes_sa1_access_t access) {
    address &= BWRAM_MASK;
    SNES_SINK(cart, address, 0);
    return observed_read(SNES_SA1_BWRAM, address, access, s->bwram[address]);
}

static void bwram_store(unsigned address, uint8_t value) {
    address &= BWRAM_MASK;
    s->bwram[address] = value;
    SNES_SINK(cart, address, 1);
    SNES_SA1_SINK(access, SNES_SA1_BWRAM, address, SNES_SA1_WRITE, value);
}

static void bwram_write(unsigned address, uint8_t value) {
    address &= BWRAM_MASK;
    if (s->swen || s->cwen || address >= (0x100u << s->bwp))
        bwram_store(address, value);
}

static unsigned bitmap_shift(unsigned pixel) {
    return s->bitmap_2bpp ? (pixel & 3) * 2 : (pixel & 1) * 4;
}

static unsigned bitmap_byte(unsigned pixel) {
    return (pixel >> (s->bitmap_2bpp ? 2 : 1)) & BWRAM_MASK;
}

static uint8_t bitmap_read(unsigned pixel, snes_sa1_access_t access) {
    return (bwram_read(bitmap_byte(pixel), access) >> bitmap_shift(pixel)) &
           (s->bitmap_2bpp ? 3 : 15);
}

static void bitmap_write(unsigned pixel, uint8_t value) {
    const unsigned address = bitmap_byte(pixel);
    const unsigned shift = bitmap_shift(pixel);
    const unsigned mask = (s->bitmap_2bpp ? 3u : 15u) << shift;
    if (s->swen || s->cwen || address >= (0x100u << s->bwp)) {
        const uint8_t previous = bwram_read(address, SNES_SA1_READ);
        bwram_store(address, (previous & ~mask) | ((value << shift) & mask));
    }
}

static unsigned sa1_bwram_window_offset(unsigned off) {
    const unsigned bank = s->sw46 ? s->cbm : s->cbm & 31;
    return bank * 0x2000u + (off & 0x1FFF);
}

/* the S-CPU can point its own NMI/IRQ vectors at the SA-1's: the reads
 * of $00:FFEA-B and $00:FFEE-F answer SNV/SIV when the switches stand */
int snes_sa1_vector_override(uint32_t at) {
    const unsigned off = at & 0xFFFF;
    if ((at >> 16) != 0x00 || off < 0xFFE0 || off > 0xFFEF) return -1;
    if (off == 0xFFEA && s->cpu_nvsw) return s->snv & 0xFF;
    if (off == 0xFFEB && s->cpu_nvsw) return s->snv >> 8;
    if (off == 0xFFEE && s->cpu_ivsw) return s->siv & 0xFF;
    if (off == 0xFFEF && s->cpu_ivsw) return s->siv >> 8;
    return -1;
}

uint8_t snes_sa1_bus_read(uint32_t at) {
    const unsigned bank = at >> 16, off = at & 0xFFFF;
    snes_sa1_access_t access = SNES_SA1_READ;
#ifdef SNES_TRACE
    access = snes_sa1_next_read;
    snes_sa1_next_read = SNES_SA1_READ;
#endif
    uint8_t v;
    if ((bank <= 0x3F || (bank >= 0x80 && bank <= 0xBF)) && off >= 0x2200 && off < 0x2400)
        v = observed_read(SNES_SA1_REG, off, access, sa1_reg_read(at));
    else if (sa1_iram_window(at)) {
        v = iram_read(sa1_iram_offset(at), access);
    } else if ((bank <= 0x3F || (bank >= 0x80 && bank <= 0xBF)) && off >= 0x6000 && off < 0x8000) {
        const unsigned window = sa1_bwram_window_offset(off);
        v = s->sw46 ? bitmap_read(window, access) : bwram_read(window, access);
    } else if (bank >= 0x40 && bank <= 0x4F) {
        v = bwram_read(at, access); /* linear */
    } else if (bank >= 0x60 && bank <= 0x6F) {
        v = bitmap_read(at & 0xFFFFFu, access);
    } else if ((bank <= 0x3F || (bank >= 0x80 && bank <= 0xBF) || bank >= 0xC0) && (off >= 0x8000 || bank >= 0xC0)) {
        v = sa1_rom_read(at, access);
    } else {
        v = machine.cpu.mdr;
    }
    machine.cpu.mdr = v;
    return v;
}

void snes_sa1_bus_write(uint32_t at, uint8_t v) {
    const unsigned bank = at >> 16, off = at & 0xFFFF;
    machine.cpu.mdr = v;
    if ((bank <= 0x3F || (bank >= 0x80 && bank <= 0xBF)) && off >= 0x2200 && off < 0x2400) {
        SNES_SA1_SINK(access, SNES_SA1_REG, off, SNES_SA1_WRITE, v);
        sa1_reg_write(at, v);
        return;
    }
    if (sa1_iram_window(at)) {
        const unsigned o = sa1_iram_offset(at);
        if (!(s->ciwp & (1u << (o >> 8)))) iram_write(o, v);
        return;
    }
    if ((bank <= 0x3F || (bank >= 0x80 && bank <= 0xBF)) && off >= 0x6000 && off < 0x8000) {
        const unsigned window = sa1_bwram_window_offset(off);
        if (s->sw46) bitmap_write(window, v);
        else bwram_write(window, v);
        return;
    }
    if (bank >= 0x40 && bank <= 0x4F) {
        bwram_write(at, v);
        return;
    }
    if (bank >= 0x60 && bank <= 0x6F) bitmap_write(at & 0xFFFFFu, v);
    /* ROM and unmapped: ignored */
}

/* ---- S-CPU bus, DMA and shared registers ---- */

int snes_sa1_window(const snes_cpu_t *c, uint32_t at) {
    (void)c;
    const unsigned bank = at >> 16, off = at & 0xFFFF;
    if (bank >= 0x40 && bank <= 0x4F) return 1;
    if (!(bank <= 0x3F || (bank >= 0x80 && bank <= 0xBF))) return 0;
    return (off >= 0x2200 && off < 0x2400) || (off >= 0x3000 && off < 0x3800) ||
           (off >= 0x6000 && off < 0x8000); /* the BW-RAM's 8 KiB window */
}

static void sa1_message_to_cpu(void) {
    machine.sa1_cpu_irq = (s->cpu_irqfl && s->cpu_irqen) ||
                          (s->char_irqfl && s->char_irqen);
    machine.cpu.irq_line = machine.timeup || machine.fx_irq || machine.sa1_cpu_irq;
}

static void sa1_update_irq(void) {
    s->cpu.irq_line = (s->sa1_irqfl && s->sa1_irqen) ||
                      (s->timer_irqfl && s->timer_irqen) ||
                      (s->dma_irqfl && s->dma_irqen);
}

/* Normal DMA addresses the selected memory devices directly. */
static void sa1_dma_transfer(void) {
    const unsigned source = s->dma_control & 3;
    const int to_bwram = s->dma_control & 4;
#ifdef SNES_TRACE
    if (source < 3 && (source == 0 || (source == 2) == !!to_bwram)) {
        const snes_sa1_space_t spaces[] = {SNES_SA1_ROM, SNES_SA1_BWRAM, SNES_SA1_IRAM};
        SNES_SA1_SINK(transfer, SNES_SA1_DMA, spaces[source], s->dma_source,
                      to_bwram ? SNES_SA1_BWRAM : SNES_SA1_IRAM, s->dma_target,
                      s->dma_count, 0);
    }
#endif
    for (unsigned i = 0; i < s->dma_count; ++i) {
        const unsigned from = s->dma_source;
        const unsigned to = s->dma_target;
        s->dma_source = (from + 1) & 0xFFFFFFu;
        s->dma_target = (to + 1) & 0xFFFFFFu;
        if (source == 0) {
            const uint8_t value = sa1_rom_read(from, SNES_SA1_READ);
            if (to_bwram) bwram_store(to, value);
            else iram_write(to, value);
        } else if (source == 1 && !to_bwram) {
            iram_write(to, bwram_read(from, SNES_SA1_READ));
        } else if (source == 2 && to_bwram) {
            bwram_store(to, iram_read(from, SNES_SA1_READ));
        }
    }
    s->dma_count = 0;
    s->dma_irqfl = 1;
    sa1_update_irq();
}

static unsigned char_bpp(void) {
    return 8u >> s->char_depth;
}

static void char_write_row(unsigned target, const uint8_t pixels[8], unsigned bpp) {
    for (unsigned plane = 0; plane < bpp; ++plane) {
        uint8_t bits = 0;
        for (unsigned x = 0; x < 8; ++x)
            bits |= ((pixels[x] >> plane) & 1u) << (7 - x);
        /* Consecutive plane pairs occupy consecutive 16-byte blocks. */
        iram_write(target + (plane / 2) * 16 + (plane & 1), bits);
    }
}

static uint8_t char_read(unsigned address) {
    const unsigned bpp = char_bpp();
    const unsigned tile_bytes = 8 * bpp;
    const unsigned byte = address & (tile_bytes - 1);
    if (byte == 0) {
        const unsigned tile = ((address - s->dma_source) & BWRAM_MASK) / tile_bytes;
        const unsigned width = 1u << s->char_width;
        const unsigned stride = width * bpp;
        unsigned row = s->dma_source + (tile / width) * 8 * stride + (tile % width) * bpp;
        SNES_SA1_SINK(transfer, SNES_SA1_CHAR1, SNES_SA1_BWRAM, row & BWRAM_MASK,
                      SNES_SA1_IRAM, s->dma_target & IRAM_MASK, tile_bytes, bpp);
        for (unsigned y = 0; y < 8; ++y, row += stride) {
            uint8_t pixels[8];
            const unsigned pixels_per_byte = 8 / bpp;
            for (unsigned byte = 0; byte < bpp; ++byte) {
                const uint8_t packed = bwram_read(row + byte, SNES_SA1_READ);
                for (unsigned x = 0; x < pixels_per_byte; ++x)
                    pixels[byte * pixels_per_byte + x] = packed >> (x * bpp);
            }
            char_write_row(s->dma_target + 2 * y, pixels, bpp);
        }
    }
    return iram_read(s->dma_target + byte, SNES_SA1_READ);
}

static void char_write_register(unsigned index, uint8_t v) {
    s->bitmap_registers[index] = v;
    if ((index & 7) != 7 || (s->dma_control & 0xB0) != 0xA0) return;
    const unsigned bpp = char_bpp();
    const unsigned line = s->char_line;
    const unsigned base = s->dma_target & ~(16 * bpp - 1);
    const unsigned target = base + (line / 8) * 8 * bpp + (line & 7) * 2;
    const unsigned first = (line & 1) * 8;
    SNES_SA1_SINK(transfer, SNES_SA1_CHAR2, SNES_SA1_REG, 0x2240 + first,
                  SNES_SA1_IRAM, target & IRAM_MASK, bpp, bpp);
    char_write_row(target, &s->bitmap_registers[first], bpp);
    s->char_line = (line + 1) & 15;
}

static void sa1_dma_write(unsigned off, uint8_t v) {
    if (off == 0x2231) {
        const unsigned depth = v & 3;
        const unsigned width = (v >> 2) & 7;
        s->char_depth = depth > 2 ? 2 : depth;
        s->char_width = width > 5 ? 5 : width;
        if (v & 0x80) s->char_active = 0;
        return;
    }
    const int source = off < 0x2235;
    uint32_t *const address = source ? &s->dma_source : &s->dma_target;
    const unsigned shift = 8 * (off - (source ? 0x2232 : 0x2235));
    *address = (*address & ~(0xFFu << shift)) | ((uint32_t)v << shift);
    if (off == 0x2236 && (s->dma_control & 0xB0) == 0xB0) {
        s->char_active = 1;
        s->char_irqfl = 1;
        sa1_message_to_cpu();
    } else if ((s->dma_control & 0xA0) == 0x80 &&
               off == ((s->dma_control & 4) ? 0x2237u : 0x2236u)) {
        sa1_dma_transfer();
    }
}

static uint8_t cpu_reg_read(unsigned off);

uint8_t snes_sa1_cpu_read(uint32_t at) {
    const unsigned bank = at >> 16, off = at & 0xFFFF;
    const int linear_bwram = bank >= 0x40 && bank <= 0x4F;
    if (linear_bwram || off >= 0x6000) {
        const unsigned address = linear_bwram ? at & BWRAM_MASK
                                             : s->sbm * 0x2000u + (off & 0x1FFF);
        return s->char_active ? char_read(address) : bwram_read(address, SNES_SA1_READ);
    }
    if (off >= 0x3000 && off < 0x3800) return iram_read(off - 0x3000, SNES_SA1_READ);
    return observed_read(SNES_SA1_REG, off, SNES_SA1_READ, cpu_reg_read(off));
}

static uint8_t cpu_reg_read(unsigned off) {
    switch (0x2200u | (off & 0x1FF)) {
    case 0x2300: /* SFR: the S-CPU's flag read */
        return (uint8_t)((s->cpu_irqfl << 7) | (s->cpu_ivsw ? 0x40 : 0) |
                         (s->char_irqfl << 5) | (s->cpu_nvsw ? 0x10 : 0) | s->cmeg);
    default: return machine.cpu.mdr; /* open bus */
    }
}

void snes_sa1_cpu_write(uint32_t at, uint8_t v) {
    const unsigned bank = at >> 16, off = at & 0xFFFF;
    if (bank >= 0x40 && bank <= 0x4F) {
        bwram_write(at, v);
        return;
    }
    if (off >= 0x3000 && off < 0x3800) { /* the I-RAM, page-protected by SIWP */
        const unsigned o = off - 0x3000;
        if (!(s->siwp & (1u << (o >> 8)))) iram_write(o, v);
        return;
    }
    if (off >= 0x6000) {
        bwram_write(s->sbm * 0x2000u + (off & 0x1FFF), v);
        return;
    }
    SNES_SA1_SINK(access, SNES_SA1_REG, off, SNES_SA1_WRITE, v);
    switch (0x2200u | (off & 0x1FF)) {
    case 0x2200: { /* CCNT: the CPU's control of the SA-1 */
        const uint8_t resb = s->sa1_resb;
        s->sa1_irq = (uint8_t)(v & 0x80);
        s->sa1_rdyb = (uint8_t)(v & 0x40);
        s->sa1_resb = (uint8_t)(v & 0x20);
        s->sa1_nmi = (uint8_t)(v & 0x10);
        s->smeg = (uint8_t)(v & 0x0F);
        if (resb && !s->sa1_resb) { /* the reset released: PC bank 0 */
            s->cpu.pc = s->crv;
            s->cpu.k = 0;
            s->cpu.halted = 0;
        }
        if (s->sa1_irq) s->sa1_irqfl = 1;
        if (s->sa1_nmi) s->sa1_nmifl = 1;
        return;
    }
    case 0x2201: /* SIE: the S-CPU's interrupt enable */
        s->cpu_irqen = (uint8_t)(v & 0x80);
        s->char_irqen = (uint8_t)(v & 0x20);
        sa1_message_to_cpu();
        return;
    case 0x2202: /* SIC: the S-CPU's interrupt clear */
        if (v & 0x80) s->cpu_irqfl = 0;
        if (v & 0x20) s->char_irqfl = 0;
        sa1_message_to_cpu();
        return;
    case 0x2203: s->crv = (uint16_t)((s->crv & 0xFF00) | v); return;
    case 0x2204: s->crv = (uint16_t)((v << 8) | (s->crv & 0xFF)); return;
    case 0x2205: s->cnv = (uint16_t)((s->cnv & 0xFF00) | v); return;
    case 0x2206: s->cnv = (uint16_t)((v << 8) | (s->cnv & 0xFF)); return;
    case 0x2207: s->civ = (uint16_t)((s->civ & 0xFF00) | v); return;
    case 0x2208: s->civ = (uint16_t)((v << 8) | (s->civ & 0xFF)); return;
    case 0x2220: s->cbmode = (uint8_t)(v & 0x80); s->cb = (uint8_t)(v & 7); return;
    case 0x2221: s->dbmode = (uint8_t)(v & 0x80); s->db = (uint8_t)(v & 7); return;
    case 0x2222: s->ebmode = (uint8_t)(v & 0x80); s->eb = (uint8_t)(v & 7); return;
    case 0x2223: s->fbmode = (uint8_t)(v & 0x80); s->fb = (uint8_t)(v & 7); return;
    case 0x2224: s->sbm = (uint8_t)(v & 0x1F); return;
    case 0x2226: s->swen = (uint8_t)(v & 0x80); return;
    case 0x2228: s->bwp = (uint8_t)(v & 0x0F); return;
    case 0x2229: s->siwp = v; return;
    case 0x2231: case 0x2232: case 0x2233: case 0x2234:
    case 0x2235: case 0x2236: case 0x2237:
        sa1_dma_write(off, v);
        return;
    default: return;
    }
}

/* ---- the SA-1's side of the register file ---- */

/* The timer counts on its own, restarted by $2211: 682 cycles (341 dots) a
 * line and the console's line count, or 512 dots by 512 lines in linear
 * mode (TMC bit 7).  One dot is two SA-1 cycles. */
static uint32_t timer_line(void) { return s->tmc & 0x80 ? 1024u : 682u; }
static uint32_t timer_lines(void) { return s->tmc & 0x80 ? 512u : machine.pal ? 312u : 262u; }
static uint32_t timer_frame(void) { return timer_line() * timer_lines(); }

/* the first match after timer_seen; 0: none can occur */
static int timer_next(uint32_t *at) {
    const unsigned mode = s->tmc & 3u;
    const uint32_t line = timer_line(), h = mode & 1 ? s->hcnt * 2u : 0, v = mode & 2 ? s->vcnt : 0;
    if (!mode || h >= line || v >= timer_lines()) return 0;
    const uint32_t period = mode == 1 ? line : timer_frame();
    const uint32_t pos = (s->timer_seen - s->timer_base) % period;
    const uint32_t wait = (v * line + h + period - pos) % period;
    *at = s->timer_seen + (wait ? wait : period);
    return 1;
}

static void sa1_vbit_step(void) {
    s->vbit = (uint8_t)(s->vbit + s->vb);
    s->va += s->vbit >> 3;
    s->vbit &= 7;
}

static uint8_t sa1_reg_read(uint32_t at) {
    const unsigned off = at & 0xFFFF;
    switch (0x2200u | (off & 0x1FF)) {
    case 0x2302: /* HCR: the counters latch on the read */
        {
            const uint32_t pos = (s->cpu.cycles - s->timer_base) % timer_frame();
            s->hcr = (uint16_t)(pos % timer_line() / 2u);
            s->vcr = (uint16_t)(pos / timer_line());
        }
        return (uint8_t)s->hcr;
    case 0x2303: return (uint8_t)(s->hcr >> 8);
    case 0x2304: return (uint8_t)s->vcr;
    case 0x2305: return (uint8_t)(s->vcr >> 8);
    case 0x2306: return (uint8_t)s->mr;
    case 0x2307: return (uint8_t)(s->mr >> 8);
    case 0x2308: return (uint8_t)(s->mr >> 16);
    case 0x2309: return (uint8_t)(s->mr >> 24);
    case 0x230A: return (uint8_t)(s->mr >> 32);
    case 0x230B: return (uint8_t)(s->overflow << 7);
    case 0x230C: case 0x230D: { /* VDP: 16 bits at the decoder's bit position */
        const uint32_t w = (uint32_t)snes_sa1_bus_read(s->va) |
                           (uint32_t)snes_sa1_bus_read((s->va + 1) & 0xFFFFFFu) << 8 |
                           (uint32_t)snes_sa1_bus_read((s->va + 2) & 0xFFFFFFu) << 16;
        const uint16_t data = (uint16_t)(w >> s->vbit);
        if (!(off & 1)) return (uint8_t)data;
        if (s->hl) sa1_vbit_step(); /* auto mode: the high byte advances */
        return (uint8_t)(data >> 8);
    }
    case 0x2301: /* CFR: the SA-1's flag read */
        return (uint8_t)((s->sa1_irqfl << 7) | (s->timer_irqfl << 6) |
                         (s->dma_irqfl << 5) | (s->sa1_nmifl << 4) | s->smeg);
    case 0x2200: return (uint8_t)((s->sa1_irq << 7) | (s->sa1_rdyb << 6) |
                                  (s->sa1_resb << 5) | (s->sa1_nmi << 4) | s->smeg);
    case 0x2209: return (uint8_t)((s->cpu_irq << 7) | (s->cpu_ivsw << 6) |
                                  (s->cpu_nvsw << 4) | s->cmeg);
    default: return machine.cpu.mdr;
    }
}

static void sa1_reg_write(uint32_t at, uint8_t v) {
    const unsigned off = at & 0xFFFF;
    switch (0x2200u | (off & 0x1FF)) {
    /* the arithmetic unit: the multiply/divide latches on the MBH write
     * like the S-CPU's own unit latches on its B write */
    case 0x2250:
        s->acm = (uint8_t)(v & 0x02);
        s->md = (uint8_t)(v & 0x01);
        if (s->acm) s->mr = 0;
        return;
    case 0x2251: s->ma = (uint16_t)((s->ma & 0xFF00) | v); return;
    case 0x2252: s->ma = (uint16_t)((v << 8) | (s->ma & 0xFF)); return;
    case 0x2253: s->mb = (uint16_t)((s->mb & 0xFF00) | v); return;
    case 0x2254: {
        s->mb = (uint16_t)((v << 8) | (s->mb & 0xFF));
        if (!s->acm) {
            if (!s->md) { /* signed multiply */
                s->mr = (uint32_t)((int16_t)s->ma * (int16_t)s->mb);
                s->mb = 0;
            } else { /* unsigned divide: remainder high, quotient low */
                if (s->mb == 0) s->mr = 0;
                else {
                    const int16_t dividend = (int16_t)s->ma;
                    const uint16_t divisor = s->mb;
                    uint16_t rem = dividend >= 0 ? (uint16_t)(dividend % divisor)
                                                 : (uint16_t)((dividend % divisor + divisor) % divisor);
                    const uint16_t quot = (uint16_t)((dividend - rem) / divisor);
                    s->mr = (uint32_t)(rem << 16 | quot);
                }
                s->ma = 0;
                s->mb = 0;
            }
        } else { /* the 40-bit sigma */
            s->mr += (uint64_t)(int32_t)((int16_t)s->ma * (int16_t)s->mb);
            s->overflow = (uint8_t)(s->mr >> 40);
            s->mr &= (1ULL << 40) - 1;
            s->mb = 0;
        }
        return;
    }
    case 0x2210: s->tmc = (uint8_t)(v & 0x83); s->timer_seen = s->cpu.cycles; return;
    case 0x2211: s->timer_base = s->timer_seen = s->cpu.cycles; return; /* CTR: restart */
    case 0x2212: s->hcnt = (uint16_t)((s->hcnt & 0x100) | v); s->timer_seen = s->cpu.cycles; return;
    case 0x2213: s->hcnt = (uint16_t)((s->hcnt & 0xFF) | (v & 1) << 8); s->timer_seen = s->cpu.cycles; return;
    case 0x2214: s->vcnt = (uint16_t)((s->vcnt & 0x100) | v); s->timer_seen = s->cpu.cycles; return;
    case 0x2215: s->vcnt = (uint16_t)((s->vcnt & 0xFF) | (v & 1) << 8); s->timer_seen = s->cpu.cycles; return;
    case 0x2258: /* VBD: the variable-length decoder's step */
        s->hl = (uint8_t)(v & 0x80);
        s->vb = (uint8_t)((v & 0x0F) ? (v & 0x0F) : 16);
        if (!s->hl) sa1_vbit_step();
        return;
    case 0x2259: s->va = (s->va & 0xFFFF00u) | (uint32_t)v << 0; return;
    case 0x225A: s->va = (s->va & 0xFF00FFu) | (uint32_t)v << 8; return;
    case 0x225B: s->va = (s->va & 0x00FFFFu) | (uint32_t)v << 16; return;
    case 0x2209: { /* SCNT: the SA-1's control of the S-CPU */
        s->cpu_irq = (uint8_t)(v & 0x80);
        s->cpu_ivsw = (uint8_t)(v & 0x40);
        s->cpu_nvsw = (uint8_t)(v & 0x10);
        s->cmeg = (uint8_t)(v & 0x0F);
        if (s->cpu_irq) s->cpu_irqfl = 1;
        sa1_message_to_cpu();
        return;
    }
    case 0x220A: /* CIE */
        s->sa1_irqen = (uint8_t)(v & 0x80);
        s->timer_irqen = (uint8_t)(v & 0x40);
        s->dma_irqen = (uint8_t)(v & 0x20);
        s->sa1_nmien = (uint8_t)(v & 0x10);
        sa1_update_irq();
        return;
    case 0x220B: /* CIC */
        if (v & 0x80) s->sa1_irqfl = 0;
        if (v & 0x40) s->timer_irqfl = 0;
        if (v & 0x20) s->dma_irqfl = 0;
        if (v & 0x10) s->sa1_nmifl = 0;
        sa1_update_irq();
        return;
    case 0x220C: s->snv = (uint16_t)((s->snv & 0xFF00) | v); return;
    case 0x220D: s->snv = (uint16_t)((v << 8) | (s->snv & 0xFF)); return;
    case 0x220E: s->siv = (uint16_t)((s->siv & 0xFF00) | v); return;
    case 0x220F: s->siv = (uint16_t)((v << 8) | (s->siv & 0xFF)); return;
    case 0x2225: s->sw46 = (uint8_t)(v & 0x80); s->cbm = (uint8_t)(v & 0x7F); return;
    case 0x2227: s->cwen = (uint8_t)(v & 0x80); return;
    case 0x222A: s->ciwp = v; return;
    case 0x2230:
        s->dma_control = v;
        if (!(v & 0x80)) s->char_line = 0;
        return;
    case 0x2231: case 0x2232: case 0x2233: case 0x2234:
    case 0x2235: case 0x2236: case 0x2237:
        sa1_dma_write(off, v);
        return;
    case 0x2238: s->dma_count = (s->dma_count & 0xFF00) | v; return;
    case 0x2239: s->dma_count = (s->dma_count & 0x00FF) | ((uint16_t)v << 8); return;
    case 0x223F: s->bitmap_2bpp = v & 0x80; return;
    case 0x2240: case 0x2241: case 0x2242: case 0x2243:
    case 0x2244: case 0x2245: case 0x2246: case 0x2247:
    case 0x2248: case 0x2249: case 0x224A: case 0x224B:
    case 0x224C: case 0x224D: case 0x224E: case 0x224F:
        char_write_register(off & 15, v);
        return;
    default: return;
    }
}

/* ---- the clock ---- */

void snes_sa1_run(uint32_t target_cpu) {
    if (!machine.sa1_attached) return;
    s->last_cpu = target_cpu;
    if (s->cpu.halted) return;
    const uint32_t target = target_cpu * 3; /* the SA-1 runs at three times */
    if ((int32_t)(target - s->cpu.cycles) <= 0) return;
    sa1_update_irq();
    if ((s->sa1_nmifl && s->sa1_nmien) && !s->nmi_latched) {
        s->nmi_latched = 1;
        s->cpu.nmi_pending = 1;
    }
    s->active = 1;
    for (;;) { /* the slice stops at each timer match */
        uint32_t next;
        const int timed = timer_next(&next) && (int32_t)(target - next) >= 0;
        if (timed && (int32_t)(s->cpu.cycles - next) >= 0) {
            s->timer_seen = next;
            s->timer_irqfl = 1;
            sa1_update_irq();
            continue;
        }
        const uint32_t stop = timed ? next : target, before = s->cpu.cycles;
        if ((int32_t)(stop - before) <= 0) break;
        snes_interp_run(&s->cpu, stop);
        if (s->cpu.cycles == before) break;
    }
    s->active = 0;
    /* keep the origin near: the 32-bit cycle count wraps */
    const uint32_t elapsed = s->cpu.cycles - s->timer_base, frame = timer_frame();
    if (elapsed >= 2 * frame) s->timer_base += (elapsed / frame - 1) * frame;
}

void snes_sa1_reset(void) {
    snes_sa1_t *n = &machine.sa1;
    memset(n, 0, sizeof *n);
    n->sa1_resb = 1; /* the SA-1 waits in reset for CCNT */
    n->bwp = 0x0F;
    n->db = 1; n->eb = 2; n->fb = 3;
    n->cpu.halted = 1;
    n->cpu.vec_custom = 1;
    n->cpu.vec_reset = 0;
    n->cpu.vec_nmi = 0;
    n->cpu.vec_irq = 0;
    machine.sa1_cpu_irq = 0;
}
