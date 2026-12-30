#include <stdio.h>
#include <stdlib.h>
#include "md_full.h"
#include "md_dbg.h"
#ifdef MD_TRACE
#include "md_trace.h"
#endif
#include <string.h>

static uint32_t rom32(uint32_t a) {
    return a + 3 < md_rom_size ? (uint32_t)md_rom[a] << 24 |
        (uint32_t)md_rom[a + 1] << 16 | (uint32_t)md_rom[a + 2] << 8 | md_rom[a + 3] : 0;
}

/* 255 * i / 7 in integer arithmetic for the 3-bit CRAM channels; the
 * palette LUTs are rebuilt on every CRAM write, never in the render path */
static const uint8_t md_scale3[8] = {0, 36, 72, 109, 145, 182, 218, 255};

static void cram_lut(MdFull *m, unsigned index) {
    const unsigned c = m->cram[index & 63u];
    const unsigned r = md_scale3[(c & 14u) >> 1], g = md_scale3[(c >> 5) & 7u], b = md_scale3[(c >> 9) & 7u];
    m->cram_argb[index & 63u] = 0xff000000u | r << 16 | g << 8 | b;
    m->cram_565[index & 63u] = (uint16_t)(r >> 3 << 11 | g >> 2 << 5 | b >> 3);
}

/* Rebuilds both palette LUTs from cram — after an external state load. */
void md_full_cram_sync(MdFull *m) {
    for (unsigned i = 0; i < 64; ++i) cram_lut(m, i);
}

static uint8_t md_version_reg(void);

void md_full_reset(MdFull *m) {
    memset(m, 0, sizeof *m);
#ifdef MD_VIDEO_CAPTURE
    memset(md_vram_dirty, 1, sizeof md_vram_dirty);
#endif
    m->mul_fixed = md_version_reg() == 0xc0u ? MD_PAL : 0;
    for (unsigned i = 0; i < 8; ++i) m->ssf_bank[i] = (uint8_t)i;
    m->a[7] = rom32(0);
    m->pc = rom32(4);
    m->sr = 0x2700;
    m->vdp_reg[15] = 2;
    m->pad_th = 0x40; m->pad2_th = 0x40;
    for (unsigned i = 0; i < 64; ++i) cram_lut(m, i);
    md_full_audio_reset(m);
    /* DP_MD_POWERON=gpgx: the 68000 leaves reset at VDP line 159 (HV counter $9F21 measured on a VA4 MD1, as Genesis Plus GX
     * models it), not at the V-int; frame slot 0 is VDP line 224, so execution starts 197 lines and 1004 master clocks in. */
    { const char *ck = getenv("DP_MD_CLOWN_CLOCK"); m->exact_clock = ck && !strcmp(ck, "exact"); m->clock_off = getenv("DP_MD_CLOCK_OFF") ? (uint8_t)(atoi(getenv("DP_MD_CLOCK_OFF")) % 7) : 0; }
    m->line_master = getenv("DP_MD_CLOWN_CLOCK") ? (uint16_t)(!strcmp(getenv("DP_MD_CLOWN_CLOCK"), "exact") ? 3419 : atoi(getenv("DP_MD_CLOWN_CLOCK")) > 1 ? atoi(getenv("DP_MD_CLOWN_CLOCK")) : 3419) : 3420u;
    const char *po = getenv("DP_MD_POWERON");
    if (po && !strcmp(po, "gpgx")) { m->frame_cycles = (197u * 3420u + 1004u) / 7u; m->no_vint0 = 1; }
    if (po && !strcmp(po, "gens")) { m->frame_cycles = 38u * 488u; m->no_vint0 = 1; }   /* Gens: frame 1 starts at active line 0, its first V-int is at line 224 */
    m->vint_drop = getenv("DP_MD_VINT_DROP") != NULL;
    m->gens_dma = getenv("DP_MD_GENS_DMA") != NULL;
}

static uint8_t pad2_read(const MdFull *m) {   /* three-button pad on port 2 */
    const uint8_t p = m->pad2;
    uint8_t v = 0x80;
    if (!(p & 1)) v |= 1;
    if (!(p & 2)) v |= 2;
    if (m->pad2_th) {
        if (!(p & 4)) v |= 4;
        if (!(p & 8)) v |= 8;
        if (!(p & 32)) v |= 16;
        if (!(p & 64)) v |= 32;
        v |= 64;
    } else {
        if (!(p & 16)) v |= 16;
        if (!(p & 128)) v |= 32;
    }
    return v;
}

static uint8_t pad_read(MdFull *m) {
    const uint8_t p = m->pad;
    uint8_t v = 0x80;
    if (!(p & 1)) v |= 1;
    if (!(p & 2)) v |= 2;
    if (m->pad_th) {
        if (m->pad_ext & 0x80u && m->pad_cnt == 3u) {
            /* sixth-button phase: Z Y X Mode in bits 0-3, B C in bits 4-5 */
            v &= (uint8_t)~3u;
            for (unsigned i = 0; i < 4; ++i) if (!(m->pad_ext & (1u << i))) v |= (uint8_t)(1u << i);
        } else {
            if (!(p & 4)) v |= 4;
            if (!(p & 8)) v |= 8;
        }
        if (!(p & 32)) v |= 16;
        if (!(p & 64)) v |= 32;
        v |= 64;
    } else {
        if (m->pad_ext & 0x80u && m->pad_cnt == 3u) v &= (uint8_t)~3u;   /* identification: bits 0-3 low */
        if (!(p & 16)) v |= 16;
        if (!(p & 128)) v |= 32;
    }
    return v;
}

/* Use the same sub-cycle phase as the GPGX line scheduler. */
static uint32_t vdp_master_time(const MdFull *m) {
    return m->frame_cycles * 7u + (md_gpgx_clock(m) ? m->clock_off : 0u);
}

static unsigned vdp_line(const MdFull *m) {
    return (vdp_master_time(m) / (m->line_master ? m->line_master : 3420u) + (m->gpgx_bus ? md_frame_lines(m) - 1 : md_active_lines(m))) % md_frame_lines(m);
}

static void fifo_update(MdFull *m, int write);

/* Optional host override for the value seen on the bus only. */
#ifdef MD_VDP_STATUS_FILTER
extern uint16_t MD_VDP_STATUS_FILTER(const MdFull *m, uint16_t status);
#endif

static uint16_t vdp_status(MdFull *m) {
    const unsigned line = vdp_line(m), active = md_active_lines(m);
    const unsigned odd = (m->vdp_reg[12] & 2u) && (m->frames & 1u); /* interlaced: the odd field */
    unsigned fifo = 0;
    if (md_gpgx_clock(m)) {
        fifo_update(m, 0);
        fifo = !m->fifo_count ? 0x0200u : m->fifo_count == 4 ? 0x0100u : 0;
    }
    uint16_t status = (uint16_t)(0x3400u | fifo | (m->gens_dma && m->gdma_rem ? 0x0002u : 0u) | (line >= active ? 0x0008u : 0u) |
                      (line >= active && m->irq_pending ? 0x0080u : 0u) | (odd ? 0x0010u : 0u) | (m->mul_fixed & MD_PAL));
#ifdef MD_VDP_STATUS_FILTER
    status = MD_VDP_STATUS_FILTER(m, status);
#endif
    return status;
}

/* The HV counter (genvdp 5, Genesis Technical Overview "HV counter").  V: the line, jumping back so that 262 (313)
 * lines end at $FF; interlaced, bit 0 is replaced by bit 8 (of the doubled line in mode 2).  H: half the pixel
 * position, 210 values a line in H40 ($00-$B6, $E5-$FF) and 171 in H32 ($00-$93, $E9-$FF).  Where in the line V
 * steps (H $A5, H32 $85) is from other emulators' descriptions, not from the documents at hand. */
static uint16_t vdp_hv(const MdFull *m) {
    const uint32_t lm = m->line_master ? m->line_master : 3420u;
    const uint32_t master = vdp_master_time(m);
    const unsigned line = (master / lm + (m->gpgx_bus ? md_frame_lines(m) - 1 : md_active_lines(m))) % md_frame_lines(m);
    const unsigned h40 = m->vdp_reg[12] & 1u, total = h40 ? 210u : 171u;
    unsigned h = (unsigned)((master % lm) * total / lm) + (h40 ? 0xa5u : 0x85u);
    if (h >= total) h -= total;
    if (h > (h40 ? 0xb6u : 0x93u)) h += h40 ? 0xe5u - 0xb7u : 0xe9u - 0x94u;
    unsigned v = line;
    if (m->mul_fixed & MD_PAL) {
        const unsigned last = md_active_lines(m) == 240u ? 0x10au : 0x102u;
        if (v > last) v -= 313u - 256u;
    } else if (v > 0xeau) v -= 262u - 256u;
    if ((m->vdp_reg[12] & 6u) == 6u) v <<= 1;
    if (m->vdp_reg[12] & 2u) v = (v & ~1u) | ((v >> 8) & 1u);
    return (uint16_t)((v & 255u) << 8 | (h & 255u));
}


/* Registre de version ($A10001) : region lue dans l'en-tete de la cartouche ($1F0).
 * bit 7 = export (hors Japon), bit 6 = PAL. Une cartouche europeenne (« E » seul)
 * affiche sinon son ecran d'avertissement PAL/SECAM et s'arrete. Le timing reste NTSC. */
static uint8_t md_version_reg(void) {
    if (md_rom_size < 0x200) return 0x80;
    int j = 0, u = 0, e = 0;
    for (unsigned k = 0x1f0; k < 0x1f3; k++) {
        uint8_t c = md_rom[k];
        if (c == 'J') j = 1; else if (c == 'U') u = 1; else if (c == 'E') e = 1;
        else if (c >= '0' && c <= '9') { unsigned v = c - '0'; j |= v & 1; u |= (v >> 2) & 1; e |= (v >> 3) & 1; }
        else if (c >= 'A' && c <= 'F') { unsigned v = c - 'A' + 10; j |= v & 1; u |= (v >> 2) & 1; e |= (v >> 3) & 1; }
    }
    if (u) return 0x80;          /* USA : NTSC export */
    if (e) return 0xc0;          /* Europe : PAL export */
    if (j) return 0x00;          /* Japon : NTSC domestique */
    return 0x80;
}
/* Unused addresses below $800000 read the next instruction's high byte with a low byte of 0, and drop writes
 * (gen-hw, 68000 memory map).  Code running there is a runaway and still stops the machine. */
static uint16_t open_bus(MdFull *m) {
    const uint32_t pc = m->pc & 0xfffffeu;
    if (pc >= 0xe00000u) return (uint16_t)(m->ram[pc & 0xffffu] << 8);
    const uint32_t at = md_rom_at(m, pc);
    if (at < md_rom_size && at + 1u < md_rom_size) return (uint16_t)(md_rom[at] << 8);
    m->fault = 1; m->fault_pc = m->pc; m->slice_limit = 0;
    return 0xffff;
}

/* The VDP answers in $C00000-$DFFFFF at 110n n000 nnnn nnnn 000m mmmm; elsewhere there the machine locks up. */
static inline uint32_t vdp_mirror(uint32_t addr) {
    return (addr & 0xe700e0u) == 0xc00000u ? 0xc00000u | (addr & 0x1fu) : addr;
}

uint8_t md_full_read8(MdFull *m, uint32_t addr) {
    addr &= 0xffffffu;
    if (addr >= 0xc00000u && addr < 0xe00000u) addr = vdp_mirror(addr);
    if (m->sram_enable && addr >= 0x200000u && addr < 0x210000u) return m->sram[addr & 0xffffu];
    { const uint32_t at = md_rom_at(m, addr); if (at < md_rom_size) return md_rom[at]; }
    if (addr >= 0xe00000u) return m->ram[addr & 0xffffu]; /* work RAM and its mirrors */
    if (addr >= 0xa00000u && addr < 0xa10000u) {
        return md_full_sound_read(m, addr & 0x7fffu);
    } /* $A08000 mirrors */
    if (addr >= 0xa10000u && addr <= 0xa1001fu) {
        switch (addr & 0x1eu) {
        case 0: return md_version_reg();
        case 2: return pad_read(m);
        case 4: return m->pad2_on ? pad2_read(m) : 0x7f;   /* port 2: no controller plugged, every button reads released (Clown: Sonic 1 $F606 = 00) */
        case 8: return m->pad_control;
        default: return 0;
        }
    }
    if (addr >= 0xa11000u && addr < 0xa12000u)
    {
        static int gb = -1; if (gb < 0) gb = getenv("DP_MD_GENS_BUSREQ") != NULL;
        if ((addr & 0xff00u) != 0x1100u) return 0;
        if (gb && m->z80_bus) return (uint8_t)((m->insn_cycles - m->busreq_cnt) > 16u ? 0u : m->busreq_st);
        return m->z80_bus ? 0 : 1;
    }
    if (addr >= 0xc00000u && addr <= 0xc0001fu) {
        uint16_t v = md_full_read16(m, addr & ~1u);
        return (addr & 1u) ? (uint8_t)v : (uint8_t)(v >> 8);
    }
    if (addr >= 0xa14000u && addr < 0xa14004u) return 0;
    if (addr < 0x800000u) { const uint16_t v = open_bus(m); return (uint8_t)(addr & 1u ? v : v >> 8); }
    m->fault = 1; m->fault_pc = m->pc; m->slice_limit = 0;
    return 0xff;
}

uint16_t md_full_read16(MdFull *m, uint32_t addr) {
    addr &= 0xffffffu;
    if (addr & 1u) { m->fault = 3; m->fault_pc = m->pc; m->slice_limit = 0; return 0xffff; }
    if (addr >= 0xc00000u && addr < 0xe00000u) addr = vdp_mirror(addr);
    if (addr >= 0xc00000u && addr <= 0xc0001fu) {
        if ((addr & 0x1cu) == 4u) { m->vdp_pending = 0; return vdp_status(m); }
        if ((addr & 0x1cu) == 0u) m->vdp_pending = 0;
        if ((addr & 0x1cu) == 8u || (addr & 0x1cu) == 12u) return vdp_hv(m);   /* HV counter, $C00008-$C0000F mirrors */
        if ((addr & 0x1cu) >= 16u) return 0;   /* PSG/unused: read8 would recurse back here */
        if ((addr & 0x1cu) == 0u) {
            uint16_t v = 0;
            if ((m->vdp_code & 15u) == 0u) v = (uint16_t)(m->vram[m->vdp_addr & 0xffffu] << 8 |
                m->vram[(m->vdp_addr + 1u) & 0xffffu]);
            else if ((m->vdp_code & 15u) == 8u) v = m->cram[(m->vdp_addr >> 1) & 63u];
            else if ((m->vdp_code & 15u) == 4u) v = (uint16_t)(m->vsram[m->vdp_addr % 80u] << 8 |
                m->vsram[(m->vdp_addr + 1u) % 80u]);
            m->vdp_addr = (m->vdp_addr + m->vdp_reg[15]) & 0xffffu;
            return v;
        }
    }
    return (uint16_t)(md_full_read8(m, addr) << 8 | md_full_read8(m, addr + 1u));
}

uint32_t md_full_read32(MdFull *m, uint32_t addr) {
    uint32_t hi = md_full_read16(m, addr);
    return hi << 16 | md_full_read16(m, addr + 2u);
}

static void vdp_store(MdFull *m, uint16_t v) {
    const unsigned addr = m->vdp_addr & 0xffffu;
    switch (m->vdp_code & 15u) {
    case 1: /* the other byte is at address ^ 1: an odd address swaps the word */
        m->vram[addr] = (uint8_t)(v >> 8);
        m->vram[addr ^ 1u] = (uint8_t)v;
#ifdef MD_VIDEO_CAPTURE
        md_vram_dirty[addr >> 8] = 1;
#endif
        break;
    case 3:
        m->cram[(addr >> 1) & 63u] = v & 0x0eeeu;
        { static MdFrameSel sel; if (((addr >> 1) & 63u) < 2u && md_frame_sel(&sel, "DP_MD_CRLOG", m->frames)) fprintf(stderr, "CR f=%u line=%u idx=%u v=%03x pc=%x\n", (unsigned)m->frames, (unsigned)m->line, (unsigned)((addr >> 1) & 63u), v & 0xeeeu, (unsigned)m->pc); }
        cram_lut(m, (addr >> 1) & 63u);
        break;
    case 5:
        if ((addr & 0x7eu) < 80u) { /* 40 words; nothing behind $50-$7F */
            m->vsram[addr & 0x7eu] = (uint8_t)(v >> 8);
            m->vsram[(addr & 0x7eu) + 1u] = (uint8_t)v;
        }
        break;
    default: break; /* a read or unknown code: the write is ignored */
    }
    m->vdp_addr = (m->vdp_addr + m->vdp_reg[15]) & 0xffffu;
}

/* A VRAM fill: the low byte at the address, then `count` times the high
 * byte at address ^ 1, the address stepping by register 15.  CRAM and VSRAM
 * targets take whole words. */
static void vdp_fill(MdFull *m, uint16_t v, uint32_t count) {
    if ((m->vdp_code & 15u) != 1u) {
        while (count--) vdp_store(m, v);
        return;
    }
    unsigned addr = m->vdp_addr & 0xffffu;
    m->vram[addr] = (uint8_t)v;
#ifdef MD_VIDEO_CAPTURE
    md_vram_dirty[addr >> 8] = 1;
#endif
    while (count--) {
        m->vram[addr ^ 1u] = (uint8_t)(v >> 8);
#ifdef MD_VIDEO_CAPTURE
        md_vram_dirty[addr >> 8] = 1;
#endif
        addr = (addr + m->vdp_reg[15]) & 0xffffu;
    }
    m->vdp_addr = addr;
}

/* Gens' Update_DMA: one call per line (and once when the DMA starts) removes that line's word budget from the counter and returns
 * the 68000 stall in cycles: a whole 488-cycle line while unfinished, the proportional part on the last line; VSRAM stalls nothing. */
static uint32_t gens_update_dma(MdFull *m) {
    static const uint16_t tab[16] = {83, 167, 166, 83, 102, 205, 204, 102, 8, 16, 15, 8, 9, 18, 17, 9};
    const int h40 = (m->vdp_reg[12] & 1u) != 0u;
    const int active = !(m->line < md_blank_lines(m) || !(m->vdp_reg[1] & 0x40u));
    const uint32_t rate = tab[(active ? 8 : 0) + h40 * 4 + m->gdma_type];
    if (getenv("DP_MD_FILLLOG") && m->frames < (unsigned)atoi(getenv("DP_MD_FILLLOG"))) fprintf(stderr, "DSTEP f=%u line=%u fc=%u type=%u rem=%u rate=%u r1=%x r12=%x\n", (unsigned)m->frames, (unsigned)m->line, (unsigned)m->frame_cycles, m->gdma_type, (unsigned)m->gdma_rem, rate, m->vdp_reg[1], m->vdp_reg[12]);   /* diagnostic */
    if (m->gdma_rem > rate) { m->gdma_rem -= rate; return (m->gdma_type & 2u) ? 0u : 488u; }
    const uint32_t rem = m->gdma_rem; m->gdma_rem = 0;
    return (m->gdma_type & 2u) ? 0u : (uint32_t)(((488ull << 16) / rate * rem) >> 16);
}
uint32_t md_full_gens_dma_line(MdFull *m) { return m->gdma_rem ? gens_update_dma(m) : 0u; }

/* Both DMA and a full FIFO release the CPU at a VDP master-clock boundary. */
static void gpgx_wait_until(MdFull *m, uint32_t end) {
    unsigned wait;
    if (md_gpgx_clock(m)) {
        wait = end / 7u - m->frame_cycles;
        m->clock_off = (uint8_t)(end % 7u);
        m->slice_limit = 0; /* Recompute the CPU deadline after the phase change. */
    } else {
        wait = (end - m->frame_cycles * 7u + 6u) / 7u;
    }
    m->cycles += wait;
    m->frame_cycles += wait;
}

/* A 68K DMA can straddle vertical blank. Count whole transfers in each
 * active line and in the remaining blank, including across frame wraps. */
static void gpgx_dma_wait(MdFull *m, unsigned words) {
    unsigned now = vdp_master_time(m);
    const unsigned lines = md_frame_lines(m);
    const int wide = m->vdp_reg[12] & 1;
    while (words) {
        unsigned line = now / 3420u % lines;
        int blank = line > md_active_lines(m);
        unsigned rate = blank || !(m->vdp_reg[1] & 0x40) ? (wide ? 204 : 166) : (wide ? 18 : 16);
        if ((m->vdp_code & 15) == 1) rate /= 2;
        unsigned span = (blank ? lines - line : 1u) * 3420u - now % 3420u;
        unsigned capacity = span * rate / 3420u;
        if (words < capacity) {
            now += words * 3420u / rate;
            break;
        }
        words -= capacity;
        now += span;
    }
    gpgx_wait_until(m, now);
}

static void vdp_dma(MdFull *m) {
    uint32_t length = (m->vdp_reg[20] << 8) | m->vdp_reg[19];
    if (!length) length = 65536;
    if (length > 65536u) length = 65536u;
    const unsigned mode = m->vdp_reg[23] >> 6;
    if (mode == 2u) { m->dma_fill = 1; return; }
    uint32_t source = ((m->vdp_reg[23] & 0x7fu) << 16) |
                      (m->vdp_reg[22] << 8) | m->vdp_reg[21];
    if (mode == 3u) {
        for (uint32_t i = 0; i < length; ++i) {
            const uint8_t v = m->vram[source++ & 0xffffu];
            const uint32_t dst = m->vdp_addr & 0xffffu;
            m->vdp_addr = (m->vdp_addr + m->vdp_reg[15]) & 0xffffu;
            m->vram[dst] = v;
#ifdef MD_VIDEO_CAPTURE
            md_vram_dirty[dst >> 8] = 1;
#endif
        }
    } else {
        for (uint32_t i = 0; i < length && !m->fault; ++i) {
            const uint32_t from = (source++ << 1) & 0xffffffu;
            uint16_t v = md_full_read16(m, from);
#ifdef MD_TRACE
            if (!m->fault) md_trace_dma(m, from);
#endif
            vdp_store(m, v);
        }
    }
    static MdFrameSel vsel;
    if (md_frame_sel(&vsel, "DP_MD_VDBG", m->frames)) fprintf(stderr, "DMA f=%u line=%u mode=%u code=%x len=%u src=%x r1=%x\n", (unsigned)m->frames, (unsigned)m->line, mode, m->vdp_code, length, source << 1, m->vdp_reg[1]);
    if (mode < 2u && m->gens_dma) {
        m->gdma_type = (uint8_t)(((m->vdp_code & 0x0fu) == 1u) ? 0u : 1u);
        m->gdma_rem = length;
        const uint32_t st = gens_update_dma(m);
        m->cycles += st; m->frame_cycles += st;
    } else if (mode < 2u && m->gpgx_bus) {
        gpgx_dma_wait(m, length);
    } else if (mode < 2u) {
        /* The VDP owns the 68000 bus for the whole transfer: the CPU is frozen for length / rate lines
         * (rate in words per line: blanking vs active display, H40 vs H32; VRAM writes move bytes, so twice the slots). */
        const int h40 = (m->vdp_reg[12] & 0x81u) == 0x81u;
        static int vb37 = -1;
        if (vb37 < 0) vb37 = getenv("DP_MD_DMA_VBLANK37") != NULL;   /* reference clears the V-blank flag on the last blank line */
        const int vb = (int)md_blank_lines(m) - vb37;
        const int blank = (int)m->line < vb || !(m->vdp_reg[1] & 0x40u);
        const uint32_t rate = blank ? (h40 ? 204u : 166u) : (h40 ? 18u : 16u);
        const uint32_t reads = length << ((m->vdp_code & 0x0fu) == 1u);
        const uint32_t lm = m->line_master ? m->line_master : 3420u;
        static int gensdma = -1;
        if (gensdma < 0) gensdma = getenv("DP_MD_GENS_DMA") != NULL;
        if (gensdma) {   /* Gens model: the rate is re-chosen per line, the freeze starts on the next line and lasts 488 cycles per full line */
            uint32_t left = reads; uint32_t stall = 0; unsigned l = m->line;
            const int dis = !(m->vdp_reg[1] & 0x40u);
            for (int guard = 0; left && guard < 4096; ++guard) {
                l = (l + 1u) % md_frame_lines(m);
                const int bl = (int)l < vb || dis;
                const uint32_t r = bl ? (h40 ? 204u : 166u) : (h40 ? 18u : 16u);
                if (left > r) { stall += 488u; left -= r; }
                else { stall += 488u * left / r; left = 0; }
            }
            m->cycles += stall; m->frame_cycles += stall;
            goto dma_done;
        }
        static int refround = -1;
        if (refround < 0) refround = getenv("DP_MD_DMA_REFROUND") != NULL;   /* reference rounding: master clocks, then ceil to 68000 cycles */
        uint32_t st = refround ? (lm * reads / rate + 6u) / 7u : (lm * reads / 7u) / rate;
        static int phase_off = -1; if (phase_off < 0) phase_off = getenv("DP_MD_DMA_NOPHASE") != NULL;
        if (!phase_off && m->exact_clock) {   /* the reference freezes the CPU for floor(master clocks); the sub-cycle remainder shifts the clock phase */
            const uint32_t tot = (uint32_t)m->clock_off + lm * reads / rate;
            st = tot / 7u; m->clock_off = (uint8_t)(tot % 7u);
        }
        m->cycles += st; m->frame_cycles += st;
    }
    dma_done:;
    m->vdp_reg[19] = m->vdp_reg[20] = 0;
    m->vdp_reg[21] = source & 255u;
    m->vdp_reg[22] = (source >> 8) & 255u;
}

static void vdp_control(MdFull *m, uint16_t v) {
    if (!m->vdp_pending && (v & 0xc000u) == 0x8000u) {
        unsigned reg = (v >> 8) & 31u;
        if (reg < 24u) m->vdp_reg[reg] = v & 255u;
        m->vdp_code = 0; /* Golden Axe II, Sonic 3D: the data port is closed until the next command */
        if (reg <= 1u) m->slice_limit = 0;   /* interrupt enables: recheck */
        return;
    }
    if (!m->vdp_pending) { m->vdp_first = v; m->vdp_pending = 1; return; }
    m->vdp_addr = (m->vdp_first & 0x3fffu) | ((v & 3u) << 14);
    m->vdp_code = (uint8_t)((m->vdp_first >> 14) | ((v >> 2) & 0x3cu));
    m->fifo_word_access = (m->vdp_code & 15u) >= 3u;
    m->vdp_pending = 0;
    if ((m->vdp_code & 0x20u) && (m->vdp_reg[1] & 0x10u)) vdp_dma(m);   /* DMA enable bit: with it clear the command only sets the address */
}

#ifdef MD_ZRAM_WRITE
/* The host can consume a ZRAM transaction before a word splits into bytes. */
extern int MD_ZRAM_WRITE(MdFull *m, uint32_t addr, uint8_t data);
#endif

void md_full_write8(MdFull *m, uint32_t addr, uint8_t v) {
    addr &= 0xffffffu;
    if (addr >= 0xc00000u && addr < 0xe00000u) addr = vdp_mirror(addr);
    if (addr >= 0xe00000u) {
        m->ram[addr & 0xffffu] = v; return;
    }
    if (addr >= 0x200000u && addr < 0x210000u) {
        if (m->sram_enable && !m->sram_protect) {
            m->sram[addr & 0xffffu] = v;
            m->sram_dirty = 1;
        }
        return;
    }
    if (addr >= 0xa13000u && addr < 0xa14000u) {
        if (addr == 0xa130f1u) { m->sram_enable = v & 1u; m->sram_protect = (v >> 1) & 1u; }
        else if (md_rom_mapped() && (addr & 1u) && addr >= 0xa130f3u && addr <= 0xa130ffu) {
            const unsigned window = (addr - 0xa130f1u) >> 1;
            const uint8_t bank = v & 0x3fu;
            /* the code behind the window changed: a compiled region leaves after this instruction */
            if (m->ssf_bank[window] != bank) { m->ssf_bank[window] = bank; m->slice_limit = 0; }
        }
        return;
    }
    if (addr >= 0xa00000u && addr < 0xa10000u) {
#ifdef MD_ZRAM_WRITE
        if (!(addr & 0x4000u) && MD_ZRAM_WRITE(m, addr, v)) return;
#endif
        md_full_sound_write(m, addr & 0x7fffu, v);
        return;
    }
    if (addr >= 0xa10000u && addr <= 0xa1001fu) {
        if ((addr & 0x1eu) == 2u) {
            const uint8_t th = v & 0x40u;
            if (th && !m->pad_th) m->pad_cnt = (uint8_t)((m->pad_cnt + 1u) & 3u);   /* TH rising edge */
            m->pad_th = th;
        }
        else if ((addr & 0x1eu) == 4u) m->pad2_th = v & 0x40u;
        else if ((addr & 0x1eu) == 8u) m->pad_control = v;
        return;
    }
    if (addr >= 0xa11000u && addr < 0xa12000u) {
        if (!(addr & 1u)) {
            if ((addr & 0xff00u) == 0x1100u) md_full_sound_control(m, 0, !!v);
            else if ((addr & 0xff00u) == 0x1200u) md_full_sound_control(m, 1, !!v);
        }
        return;
    }
    if (addr >= 0xa14000u && addr < 0xa14004u) return;
    if (addr >= 0xc00000u && addr <= 0xc0001fu) {
        if ((addr & 0x1fu) == 0x11u || (addr & 0x1fu) == 0x10u) {
            md_full_sound_write(m, 0x7f11u, v); return;
        }
        md_full_write16(m, addr & ~1u, (uint16_t)(v << 8 | v));
        return;
    }
    if (addr < 0x800000u) return;   /* ROM and unused: the write goes nowhere */
    m->fault = 1; m->fault_pc = m->pc; m->slice_limit = 0;
}

static const uint16_t fifo_narrow[] = {230,510,810,970,1130,1450,1610,1770,2090,2250,2410,2730,2890,3050,3350,3370};
static const uint16_t fifo_wide[] = {352,820,948,1076,1332,1460,1588,1844,1972,2100,2356,2484,2612,2868,2996,3124,3364,3380};

/* GPGX applies the current command width to all unconsumed slots.
 * Keep a half-finished VRAM word until a complete word can leave. */
static void fifo_update(MdFull *m, int write) {
    unsigned wide = m->vdp_reg[12] & 1u;
    const uint16_t *slots = wide ? fifo_wide : fifo_narrow;
    unsigned count = wide ? 18 : 16;
    uint32_t now = vdp_master_time(m);
    unsigned pos = 0;
    while (pos < count && slots[pos] <= now % 3420u) ++pos;
    unsigned elapsed = now / 3420u * count + pos;
    unsigned width = m->fifo_word_access ? 1 : 2;
    if (m->fifo_frame != m->frames || (write && !(m->vdp_reg[1] & 0x40))) {
        m->fifo_frame = m->frames;
        m->fifo_count = 0;
    }
    if (elapsed < m->fifo_slots) m->fifo_slots = elapsed;
    unsigned done = (elapsed - m->fifo_slots) / width;
    if (done >= m->fifo_count) {
        m->fifo_count = 0;
        m->fifo_slots = elapsed;
    } else {
        m->fifo_count -= done;
        m->fifo_slots += done * width;
    }
    if (!write || !(m->vdp_reg[1] & 0x40) || m->line > md_active_lines(m)) return;
    if (m->fifo_count < 4) {
        ++m->fifo_count;
    } else {
        m->fifo_slots += width;
        unsigned next = m->fifo_slots - 1;
        gpgx_wait_until(m, next / count * 3420u + slots[next % count]);
    }
}

/* Active display external access slots in master clocks (Genesis Plus GX
 * timing reference). VRAM uses two byte slots per word, CRAM/VSRAM one.
 * Track completion times independently of the immediate memory update. */
static void fifo_write(MdFull *m) {
#ifdef MD_VDP_FIFO_BYPASS
    extern int MD_VDP_FIFO_BYPASS(const MdFull *m);
    if (MD_VDP_FIFO_BYPASS(m)) return;
#endif
    if (md_gpgx_clock(m)) {
#ifdef MD_VDP_FIFO_LEAD
        /* A host can place a bus access before already charged CPU cycles.
         * Only shift the sampling point. Keep any wait added by the FIFO. */
        extern unsigned MD_VDP_FIFO_LEAD(const MdFull *m);
        unsigned lead = MD_VDP_FIFO_LEAD(m);
        if (lead > m->frame_cycles) lead = 0;
        m->frame_cycles -= lead;
#endif
        fifo_update(m, 1);
#ifdef MD_VDP_FIFO_LEAD
        m->frame_cycles += lead;
#endif
        return;
    }
    if (m->fifo_frame != m->frames || !(m->vdp_reg[1] & 0x40)) {
        memset(m->fifo_ready, 0, sizeof m->fifo_ready);
        m->fifo_frame = m->frames;
    }
    if (!(m->vdp_reg[1] & 0x40) || m->line > md_active_lines(m)) return;
    unsigned head = m->fifo_head;
    uint32_t now = vdp_master_time(m);
    if (now < m->fifo_ready[head]) {
        gpgx_wait_until(m, m->fifo_ready[head]);
        now = vdp_master_time(m);
    }
    uint32_t last = m->fifo_ready[(head + 3) & 3];
    if (last > now) now = last;
    int h40 = m->vdp_reg[12] & 1;
    const uint16_t *slots = h40 ? fifo_wide : fifo_narrow;
    unsigned count = h40 ? 18 : 16, pos = 0;
    unsigned period = m->line_master ? m->line_master : 3420;
    while (pos < count && slots[pos] <= now % period) ++pos;
    if (!(m->vdp_code & 6)) ++pos;
    m->fifo_ready[head] = (now / period + pos / count) * period + slots[pos % count];
    m->fifo_head = (head + 1) & 3;
}

void md_full_write16(MdFull *m, uint32_t addr, uint16_t v) {
    addr &= 0xffffffu;
    if (addr & 1u) { m->fault = 3; m->fault_pc = m->pc; m->slice_limit = 0; return; }
    if (addr >= 0xe00000u) {
        m->ram[addr & 0xffffu] = v >> 8;
        m->ram[(addr + 1u) & 0xffffu] = (uint8_t)v;
        return;
    }
    if (addr >= 0xc00000u && addr < 0xe00000u) addr = vdp_mirror(addr);
    if (addr >= 0xc00000u && addr <= 0xc0001fu) {
        if ((addr & 0x1cu) == 4u) { vdp_control(m, v); return; }
        if ((addr & 0x1cu) == 0u) {
            m->vdp_pending = 0;
            if (m->gpgx_bus) fifo_write(m);
            if (m->dma_fill) {
                uint32_t count = m->vdp_reg[19] | m->vdp_reg[20] << 8;
                if (!count) count = 65536;
                m->dma_fill = 0;
                if (m->gens_dma) { m->gdma_type = 2; m->gdma_rem = count; if (getenv("DP_MD_FILLLOG") && m->frames < (unsigned)atoi(getenv("DP_MD_FILLLOG"))) fprintf(stderr, "FILL f=%u line=%u fc=%u count=%u\n", (unsigned)m->frames, (unsigned)m->line, (unsigned)m->frame_cycles, (unsigned)count); }
                vdp_fill(m, v, count);
            } else vdp_store(m, v);
            return;
        }
        if ((addr & 0x1cu) == 0x10u) { md_full_sound_write(m, 0x7f11u, (uint8_t)v); return; }
        return;   /* $C00008-$C0000F HV counter and $C00018-$C0001F are not writable: falling through to the byte path recursed forever */
    }
#ifdef MD_ZRAM_WRITE
    if ((addr & 0xff4000u) == 0xa00000u && MD_ZRAM_WRITE(m, addr, v >> 8)) return;
#endif
    md_full_write8(m, addr, v >> 8);
    md_full_write8(m, addr + 1u, (uint8_t)v);
}

void md_full_write32(MdFull *m, uint32_t addr, uint32_t v) {
    md_full_write16(m, addr, v >> 16);
    if (!m->fault) md_full_write16(m, addr + 2u, (uint16_t)v);
}

int md_full_gens_dmaph(void) { static int v = -1; if (v < 0) v = getenv("DP_MD_GENS_DMAPH") ? atoi(getenv("DP_MD_GENS_DMAPH")) : 0; return v; }

#include "m0_state_io.h"

void md_full_state_io(MdFull *m, M0StateIo io, void *ctx, int load) {
#define H(f) M0_HOST(MdFull, f)
    static const M0HostField host[] = {
        H(sound_cpu.user), H(sound_cpu.read), H(sound_cpu.write), H(sound_cpu.in), H(sound_cpu.out),
        H(ym_log), H(ym_log_user), H(snd_log), H(snd_log_user), H(phase_hook), H(z80_native), H(z80_seen), H(coverage), H(coverage_bytes), H(coverage_locations),
        H(screen), H(line_hook), H(hook_user), H(wait_ram), H(wait_horizon), H(wait_user),
    };
#undef H
    memset(&m->wait, 0, sizeof m->wait); /* a followed wait loop is found again */
    m0_state_struct(m, sizeof *m, host, sizeof host / sizeof *host, io, ctx);
    if (load) {
        md_full_cram_sync(m);
#ifdef MD_VIDEO_CAPTURE
        memset(md_vram_dirty, 1, sizeof md_vram_dirty);
#endif
    }
}
