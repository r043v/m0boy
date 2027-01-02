#ifndef M0_TL
#define M0_TL   /* deepeel builds with -DM0_TL=__thread: one machine per worker thread */
#endif
#include "nes.h"
#ifdef NES_TRACE
#include "nes_trace.h"
#endif

M0_TL nes_t machine; /* the CPU's bus lands here (one machine per firmware, as
                * the Z80 runtime's own machine) */
#if defined(NES_NATIVE)
extern int nes_native;
#endif

/* Read by gm0 --record-input, which finds it by its tag in the firmware:
 * the frame counter and the buttons byte the host wrote (as in the SG-1000
 * and Game Gear runtimes), so a session played in gm0 replays on the host
 * harness (--input).  nes_reset references it: --gc-sections would drop it
 * otherwise. */
#ifndef M0_NO_INPUT_PROBE
static const struct { char tag[8]; uint32_t version; const volatile void *frame, *buttons, *extra; }
    nes_input_probe __attribute__((used, aligned(4))) = { "m0input", 1, &machine.frames, &machine.input, 0 };
#endif

uint8_t nes_bus_read(uint16_t at) {
    nes_t *nes = &machine;
    if (nes->arm_at == (uint32_t)at + 1u) { nes->arm_at = 0; return nes->arm_val; }
    if (at < 0x2000) return nes->ram[at & 0x7FF];
    if (at < 0x4000) return nes_ppu_read(&nes->ppu, at & 7);
    if (at == 0x4015) {
        const uint8_t status = nes_apu_read(&nes->apu);
        nes_apu_irq_line(nes);
        return status;
    }
    if (at == 0x4016 || at == 0x4017) {
        const unsigned pad = at & 1;
        /* only D0 is driven: the upper bits keep the address's high byte
         * the bus last carried ($40) */
        if (nes->strobe) return (uint8_t)(0x40 | ((pad ? nes->input2 : nes->input) & 1));
        const unsigned nib = pad * 4;
        /* on the official controllers the ninth read onward reports 1 (the
         * shifter is empty, the inverter holds the line high) — the SMB
         * title timers key on that signature */
        if (((nes->pad_reads >> nib) & 0xF) >= 8) return 0x41;
        nes->pad_reads += (uint8_t)(1u << nib);
        const uint8_t bit = (uint8_t)(nes->shift[pad] & 1);
        nes->shift[pad] >>= 1;
        return (uint8_t)(0x40 | bit);
    }
#if !NES_NO_PRG_RAM
    if (at >= 0x6000 && at < 0x8000) return nes->wram[at & 0x1FFF];
#endif
    if (at >= 0x8000) {
        /* the cartridge's two windows: the bank at $8000-$BFFF, the fixed
         * one at $C000-$FFFF (NROM: the PRG fills $8000-$FFFF, a 16 KiB
         * one mirrors) */
        return nes->prg[NES_PRG_AT(&nes->cpu, at)];
    }
#ifdef NES_TRACE
    if (at >= 0x5000 && at < 0x6000 && nes_trace.cart_read) {
        const int v = nes_trace.cart_read(nes_trace.user, at);
        if (v >= 0) return (uint8_t)v;
    }
#endif
    return 0; /* the APU's registers and the expander read open bus */
}

#ifndef NES_MAPPER
#define NES_MAPPER 0
#endif
M0_TL unsigned nes_mapper = NES_MAPPER;

/* AxROM: bits 0-2 pick the 32 KiB bank, bit 4 the single screen's page */
void nes_axrom_write(uint8_t value) {
    nes_t *nes = &machine;
    nes->cpu.bank = (uint8_t)(value & 7u & (nes->cpu.bank_count - 1u));
    nes->cpu.bank_base = (uint32_t)nes->cpu.bank * 32768u;
    nes->cpu.fixed_base = nes->cpu.bank_base + 16384u;
    nes_ppu_set_mirroring(&nes->ppu, 2u + ((value >> 4) & 1u));
}

/* MMC1 (SxROM to 256 KiB): a serial port, four 5-bit registers.  CHR-RAM
 * boards keep their 8 KiB in order.  Not modelled: the write ignored when it
 * follows another in the same instruction, PRG-RAM disable, SUROM. */
#if NES_MAPPER == 1
static M0_TL uint8_t mmc1_chr[8192]; /* two 4 KiB pages that are not neighbours */
#endif
static void mmc1_apply(void) {
    nes_t *nes = &machine;
    static const uint8_t mirroring[4] = {2, 3, 1, 0};
    const unsigned banks = nes->cpu.bank_count;
    const unsigned mode = (nes->mmc_ctrl >> 2) & 3u;
    const unsigned p = nes->mmc_prg & 15u & (banks - 1u);
    const unsigned low = mode < 2 ? p & ~1u : mode == 2 ? 0u : p;
    const unsigned high = mode < 2 ? low + 1u : mode == 2 ? p : banks - 1u;
    nes->cpu.bank = (uint8_t)low;
    nes->cpu.bank_base = low * 16384u;
    nes->cpu.fixed_base = high * 16384u;
    nes_ppu_set_mirroring(&nes->ppu, mirroring[nes->mmc_ctrl & 3u]);
#if NES_MAPPER == 1
    if (!nes->ppu.chr_writable) {
        const unsigned mask = nes->chr_banks * 2u - 1u;
        const unsigned a = (nes->mmc_ctrl & 0x10 ? nes->mmc_chr0 : nes->mmc_chr0 & ~1u) & mask;
        const unsigned b = (nes->mmc_ctrl & 0x10 ? nes->mmc_chr1 : a + 1u) & mask;
        if (b == a + 1u) {
            nes->chr = nes->chr_base + a * 4096u;
        } else {
            for (unsigned i = 0; i < 4096; i++) {
                mmc1_chr[i] = nes->chr_base[a * 4096u + i];
                mmc1_chr[4096 + i] = nes->chr_base[b * 4096u + i];
            }
            nes->chr = mmc1_chr;
            nes_ppu_set_chr(&nes->ppu, 0); /* same pointer, new bytes */
        }
        nes_ppu_set_chr(&nes->ppu, nes->chr);
    }
#endif
}

void nes_mmc1_write(uint16_t at, uint8_t value) {
    nes_t *nes = &machine;
    if (value & 0x80) {
        nes->mmc_shift = nes->mmc_count = 0;
        nes->mmc_ctrl |= 0x0C;
        mmc1_apply();
        return;
    }
    nes->mmc_shift |= (uint8_t)((value & 1u) << nes->mmc_count);
    if (++nes->mmc_count < 5) return;
    switch ((at >> 13) & 3u) {
    case 0: nes->mmc_ctrl = nes->mmc_shift; break;
    case 1: nes->mmc_chr0 = nes->mmc_shift; break;
    case 2: nes->mmc_chr1 = nes->mmc_shift; break;
    default: nes->mmc_prg = nes->mmc_shift; break;
    }
    nes->mmc_shift = nes->mmc_count = 0;
    mmc1_apply();
}

#if NES_MMC3_ABLE
/* MMC3 (mapper 4): 8 KiB PRG windows, 2 KiB and 1 KiB CHR pages.  The PPU
 * reads 8 contiguous KiB, so the pages are copied where they show. */
static M0_TL uint8_t mmc3_chr[8192];
static M0_TL uint32_t mmc3_chr_at[8]; /* the 1 KiB page each slot holds, +1 */

static void mmc3_apply(void) {
    nes_t *nes = &machine;
    const unsigned banks = (unsigned)(nes->prg_size / 8192u);
    const unsigned swapped = (nes->mmc3_select >> 6) & 1u;
    const uint32_t r6 = (nes->mmc3_reg[6] & (banks - 1u)) * 8192u;
    const uint32_t second_last = (banks - 2u) * 8192u;
    nes->cpu.win[0] = swapped ? second_last : r6;
    nes->cpu.win[1] = (nes->mmc3_reg[7] & (banks - 1u)) * 8192u;
    nes->cpu.win[2] = swapped ? r6 : second_last;
    nes->cpu.win[3] = (banks - 1u) * 8192u;
    if (nes->ppu.chr_writable) return;
    const unsigned mask = nes->chr_banks * 8u - 1u;
    const unsigned flip = (nes->mmc3_select >> 5) & 4u;
    int changed = 0;
    for (unsigned i = 0; i < 8; i++) {
        const unsigned page = (i < 4 ? (nes->mmc3_reg[i >> 1] & 0xFEu) | (i & 1u)
                                     : nes->mmc3_reg[i - 2u]) & mask;
        const unsigned slot = i ^ flip;
        if (mmc3_chr_at[slot] == page + 1u) continue;
        mmc3_chr_at[slot] = page + 1u;
        for (unsigned k = 0; k < 1024u; k++) mmc3_chr[slot * 1024u + k] = nes->chr_base[page * 1024u + k];
        changed = 1;
    }
    nes->chr = mmc3_chr;
    if (changed || nes->ppu.chr != mmc3_chr) {
        nes_ppu_set_chr(&nes->ppu, 0); /* same pointer, new bytes */
        nes_ppu_set_chr(&nes->ppu, mmc3_chr);
    }
}

static void mmc3_write(uint16_t at, uint8_t value) {
    nes_t *nes = &machine;
    switch (at & 0xE001u) {
    case 0x8000: nes->mmc3_select = value; mmc3_apply(); break;
    case 0x8001: nes->mmc3_reg[nes->mmc3_select & 7u] = value; mmc3_apply(); break;
    case 0xA000: nes_ppu_set_mirroring(&nes->ppu, value & 1u ? 0u : 1u); break;
    case 0xC000: nes->mmc3_latch = value; break;
    case 0xC001: nes->mmc3_count = 0; break;
    case 0xE000: nes->mmc3_irq_on = 0; nes->cpu.irq_line &= (uint8_t)~NES_IRQ_MAPPER; break;
    case 0xE001: nes->mmc3_irq_on = 1; break;
    default: break; /* $A001, the PRG-RAM protect: left open */
    }
}

/* the counter's clock: PPU A12 rises once a rendered line */
static void mmc3_line(unsigned line) {
    nes_t *nes = &machine;
    if ((line >= 240u && line != 261u) || !(nes->ppu.mask & 0x18u)) return;
    if (!nes->mmc3_count) nes->mmc3_count = nes->mmc3_latch;
    else nes->mmc3_count--;
    if (!nes->mmc3_count && nes->mmc3_irq_on) nes->cpu.irq_line |= NES_IRQ_MAPPER;
}
#endif

void nes_bus_write(uint16_t at, uint8_t value) {
    nes_t *nes = &machine;
    if (at < 0x2000) { nes->ram[at & 0x7FF] = value; return; }
#if !NES_NO_PRG_RAM
    if (at >= 0x6000 && at < 0x8000) { nes->wram[at & 0x1FFF] = value; return; }
#endif
    if (at >= 0x8000) {
        /* UxROM: the write's value is the bank the $8000 window maps (the
         * bus conflict is ignored: the games' write tables agree with the
         * ROM byte); NROM has no register */
#if NES_MMC3_ABLE
        if (nes->cpu.fine) {
            mmc3_write(at, value);
        } else
#endif
        if (nes_mapper == 1) {
            nes_mmc1_write(at, value);
        } else if (nes->cpu.wide) {
            nes_axrom_write(value);
        } else if (nes->cpu.banked) {
            nes->cpu.bank = (uint8_t)nes_uxrom_bank(value, nes->cpu.bank_count);
            nes->cpu.bank_base = (uint32_t)nes->cpu.bank * 16384u;
        } else if (nes->chr_banks > 1) {
            /* CNROM: the value picks the 8 KiB CHR bank */
            nes->chr_bank = (uint8_t)(value & (nes->chr_banks - 1));
            nes->chr = nes->chr_base + nes->chr_bank * 8192u;
            nes_ppu_set_chr(&nes->ppu, nes->chr);
        }
        return;
    }
    if (at < 0x4000) { nes_ppu_write(&nes->ppu, at & 7, value); return; }
    if (at == 0x4014) { /* OAM DMA: 256 bytes, the CPU stalls for it */
        for (unsigned i = 0; i < 256; i++)
            nes->oam[(unsigned)((nes->ppu.oam_addr + i) & 0xFF)] = nes_bus_read((uint16_t)((value << 8) | i));
        nes6502_stall(&nes->cpu, 513);
        nes->ppu.oam_dirty = 1;
        return;
    }
    if (at == 0x4016) {
        if ((value & 1) && !nes->strobe) {
            nes->shift[0] = nes->input;
            nes->shift[1] = nes->input2;
            nes->pad_reads = 0;   /* the latch restarts the serial frame */
        }
        nes->strobe = value & 1;
        return;
    }
    if (at < 0x4018) {
        nes_apu_write(&nes->apu, at - 0x4000, value);
        nes_apu_written(nes);
        return;
    }
}

#ifdef NES_PPU_REFERENCE
static void row_bridge(void *host, unsigned line) {
    nes_t *nes = (nes_t *)host;
    if (nes->row) nes->row(nes->host, line, nes->ppu.row);
}
#endif

void nes_init(const uint8_t *prg, uint32_t prg_bytes,
              const uint8_t *chr, uint32_t chr_bytes, int vertical_mirror) {
    nes_t *nes = &machine;
    for (unsigned i = 0; i < sizeof nes->ram; i++) nes->ram[i] = 0;
    for (unsigned i = 0; i < sizeof nes->oam; i++) nes->oam[i] = 0;
#if !NES_NO_PRG_RAM
    for (unsigned i = 0; i < sizeof nes->wram; i++) nes->wram[i] = 0;
#endif
    static M0_TL uint8_t nametable[2048], palette[32];
    for (unsigned i = 0; i < sizeof nametable; i++) nametable[i] = 0;
    for (unsigned i = 0; i < sizeof palette; i++) palette[i] = 0;
    nes_set_pal(0);
    nes->prg = prg;
    nes->prg_size = prg_bytes;
#ifndef NES_CHR_RAM
#define NES_CHR_RAM 0
#endif
    const int chr_is_ram = chr_bytes == 0 || NES_CHR_RAM;
    if (chr_is_ram) {
        for (unsigned i = 0; i < sizeof nes->chr_ram; i++) nes->chr_ram[i] = 0;
        nes->chr = nes->chr_ram;
    } else {
        nes->chr = chr;
    }
    nes->chr_base = nes->chr;
    nes->chr_banks = (uint8_t)(chr_is_ram ? 1u : chr_bytes / 8192u);
    nes->chr_bank = 0;
    /* the CPU's fast paths (6502.c): RAM, the two PRG windows */
    nes->cpu.ram = nes->ram;
    nes->cpu.prg = prg;
    nes->cpu.bank_base = 0;
    nes->cpu.fixed_base = prg_bytes - 16384u;
    nes->cpu.bank = 0;
    nes->cpu.banked = (uint8_t)(prg_bytes > 32768u || (nes_mapper == 2 && prg_bytes > 16384u));
    nes->cpu.bank_count = (uint8_t)(prg_bytes / 16384u);
    nes->cpu.wide = (uint8_t)(nes_mapper == 7);
    if (nes->cpu.wide) {
        nes->cpu.fixed_base = 16384u;
        nes->cpu.banked = 1;
        nes->cpu.bank_count = (uint8_t)(prg_bytes / 32768u);
    }
    nes->ppu.nametable = nametable;
    nes->ppu.palette = palette;
    nes->ppu.oam = nes->oam;
    nes->ppu.chr = nes->chr;
    nes->ppu.chr_writable = (uint8_t)chr_is_ram;
    nes->ppu.vertical_mirror = nes->cpu.wide ? 2u : vertical_mirror != 0;
#ifdef NES_PPU_REFERENCE
    nes->ppu.render_row = row_bridge;
    nes->row = 0;
#endif
    nes->ppu.panel = 0;
    nes_ppu_set_rows(&nes->ppu, 128); /* the frontend may pick another */
    nes->ppu.skip = 0;
    nes->ppu.host = nes;
    nes->host = 0;
    nes->mmc_shift = nes->mmc_count = nes->mmc_chr0 = nes->mmc_chr1 = nes->mmc_prg = 0;
    nes->mmc_ctrl = 0x0C;
#if NES_MMC3_ABLE
    nes->cpu.fine = (uint8_t)(nes_mapper == 4);
    if (nes->cpu.fine) {
        static const uint8_t pages[8] = {0, 2, 4, 5, 6, 7, 0, 1};
        for (unsigned i = 0; i < 8; i++) { nes->mmc3_reg[i] = pages[i]; mmc3_chr_at[i] = 0; }
        nes->mmc3_select = nes->mmc3_latch = nes->mmc3_count = nes->mmc3_irq_on = 0;
        nes->cpu.banked = 1;
        mmc3_apply();
    }
#endif
    if (nes_mapper == 1) {
        nes->cpu.banked = 1;
        mmc1_apply();
    }
    nes_reset();
}

void nes_set_pal(int pal) {
    machine.ppu.pal = machine.apu.pal = pal != 0;
}

void nes_reset(void) {
    nes_t *nes = &machine;
#ifndef M0_NO_INPUT_PROBE
    __asm__ volatile("" : : "r"(&nes_input_probe));
#endif
    nes6502_reset(&nes->cpu);
    nes_ppu_reset(&nes->ppu);
    nes_apu_reset(&nes->apu);
    nes->strobe = 0;
    nes->shift[0] = nes->shift[1] = 0;
    nes->pad_reads = 0;
    nes->dots = 0;
    nes->line = 0;
    nes->line_left = 0;
    nes->line_until = nes->cpu.cycles;
}

uint32_t nes_state_bytes(void) {
    return (uint32_t)(sizeof machine + 2048u + 32u);
}

void nes_state_io(void (*io)(void *data, uint32_t bytes, void *ctx), void *ctx, int load) {
    nes_t *nes = &machine;
    /* The saved pointers belong to an earlier process or invocation.  The
     * live cartridge, frontend callbacks and memory allocations own them. */
    uint8_t *ram = nes->cpu.ram, *nametable = nes->ppu.nametable;
    uint8_t *palette = nes->ppu.palette, *oam = nes->ppu.oam;
    const uint8_t *prg = nes->prg, *chr = nes->chr_base;
    uint16_t *panel_out = nes->ppu.panel_out;
    void (*panel)(void *, unsigned) = nes->ppu.panel;
#ifdef NES_PPU_REFERENCE
    void (*render_row)(void *, unsigned) = nes->ppu.render_row;
    void (*row)(void *, unsigned, const uint16_t *) = nes->row;
#endif
    void *host = nes->host;
    io(nes, (uint32_t)sizeof *nes, ctx);
    if (load) {
        nes->cpu.ram = ram;
        nes->cpu.prg = prg;
        nes->prg = prg;
        nes->chr_base = chr;
        nes->chr = chr + nes->chr_bank * 8192u;
        nes->ppu.nametable = nametable;
        nes->ppu.palette = palette;
        nes->ppu.oam = oam;
        nes->ppu.chr = nes->chr;
        nes->ppu.panel_out = panel_out;
        nes->ppu.panel = panel;
        nes->ppu.host = nes;
#ifdef NES_PPU_REFERENCE
        nes->ppu.render_row = render_row;
        nes->row = row;
#endif
        if (nes_mapper == 1) mmc1_apply();
#if NES_MMC3_ABLE
        if (nes->cpu.fine) {
            for (unsigned i = 0; i < 8; i++) mmc3_chr_at[i] = 0;
            nes->ppu.chr = 0;
            mmc3_apply();
        }
#endif
        nes->host = host;
    }
    io(nametable, 2048u, ctx);
    io(palette, 32u, ctx);
    if (load) nes_ppu_state_loaded(&nes->ppu);
}

uint32_t nes_state_frame(void) { return machine.frames; }

uint32_t nes_state_identity(void) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < machine.prg_size; i++) h = (h ^ machine.prg[i]) * 16777619u;
    if (machine.chr)
        for (uint32_t i = 0; i < 8192u; i++) h = (h ^ machine.chr[i]) * 16777619u;
    return h | 1u;
}

void nes_frame(void) {
    nes_t *nes = &machine;
    nes->frames++;
    /* the strobe takes the pads' state once, at the frame's start */
    if (nes->strobe) { nes->shift[0] = nes->input; nes->shift[1] = nes->input2; }
#if NES_PORT && defined(NES_NATIVE)
    if (nes_native) { nes_port_frame(); return; }
#endif
    nes->line = 0;
    nes->line_left = 0;
    nes_frame_rest();
}

/* The current frame's remaining lines: nes_frame runs the whole 262, an
 * observer cut mid-frame (deepeel's explorer stops the CPU slice through
 * nes_trace.stop) resumes through this — machine.line holds the next
 * un-run line, the frame's dots carry over. */
void nes_frame_rest(void) {
    nes_t *nes = &machine;
    const unsigned lines = NES_LINES(nes->ppu.pal);
    while (nes->line < lines) {
        /* 341 PPU dots = 113 CPU cycles and two thirds: the thirds add up
         * across lines, as they do on the machine (341 = 113*3 + 2, no
         * division: ARMv6-M would call __aeabi_uidiv) */
        const unsigned line = nes->line;
        if (!nes->line_left) {   /* else a cut line keeps its deadline */
            /* PAL: 341 dots at 3.2 a CPU cycle, 106 cycles and 9/16 */
            if (nes->ppu.pal) {
                nes->line_until += 106u;
                nes->dots += 9u;
                if (nes->dots >= 16u) { nes->dots -= 16u; nes->line_until++; }
            } else {
                nes->line_until += 113u;
                nes->dots += 2u;
                if (nes->dots >= 3u) { nes->dots -= 3u; nes->line_until++; }
            }
        }
        const uint32_t cpu_until = nes->line_until;
        nes6502_run(&nes->cpu, cpu_until);
#ifdef NES_TRACE
        /* the observer froze the CPU mid-line: the line stays open, its PPU
         * step runs once the remaining cycles have been spent */
        if (nes_trace.stop && (int32_t)(cpu_until - nes->cpu.cycles) > 0) {
            nes->line_left = cpu_until - nes->cpu.cycles;
            break;
        }
#endif
        nes->line_left = 0;
        nes_apu_tick_line(nes);
        const int vblank = nes_ppu_line(&nes->ppu, line);
        if (vblank) nes->cpu.nmi_edge = 1;
#if NES_MMC3_ABLE
        if (nes->cpu.fine) mmc3_line(line);
#endif
#ifdef NES_TRACE
        if (nes_trace.line) nes_trace.line(nes_trace.user, line);
#endif
        nes->line++;
#ifdef NES_TRACE
        /* also hands back on a raised NMI, still pending: the next slice would
         * serve it before the observer could see it. The frame resumes here. */
        if (nes_trace.stop || vblank) break;
#endif
    }
}

void nes_audio(uint8_t *dst, unsigned n, unsigned rate) {
    nes_apu_render(&machine.apu, dst, n, rate);
}

/* the consoles' audio drivers (meta_audio.cpp and its like) call these two
 * without knowing the machine; the samples are rendered at the rate the
 * driver plays (the META's 22049 Hz: a frame asks for 367 of them) */
static M0_TL unsigned audio_rate = 11025u;
void nes_audio_set_rate(unsigned rate) { audio_rate = rate ? rate : 11025u; }
void nes_audio_render(uint8_t *buffer, unsigned n) {
    nes_apu_render(&machine.apu, buffer, n, audio_rate);
}
