/* Load a gambatte "newstate" serialization into the gbl machine (gbl.h):
 * the Core.bin member of a savestate-anchored BizHawk BK2, after zstd and
 * the int32 length prefix.  The stream is the unframed concatenation of the
 * recording library's SyncState writes; the layout below is the one the
 * state was written with — a revision mismatch must be a clean refusal
 * (the sanity anchors), never a silent corruption.
 *
 * Layout: BizHawk 2.9.1 gambatte.dll, MSVC/LLP64 (unsigned long = 4) build
 * of gambatte e35e24de, total 231545 bytes for the SML recording (fork
 * offsets; the parse order is exactly the SyncState order: CPU[Memory[
 * Cartridge[memptrs, time, rtc, ir, huc3, camera, mbc], sgb, ioamhram,
 * eventTimes, tima, lcd, psg, dma, cpu tail], loadflags).
 *
 * Copy rule for the MemPtrs chunk: BizHawk keeps the cartridge RAM outside
 * the core state (its SaveRam), so the chunk is vram (2 x 8 KiB, the
 * recording ran with CGB_MODE) then wram (8 x 4 KiB): savelen 0xC000 at
 * offset 8, data at 12.  A DMG gbl takes vram bank 0 and wram bank 0; the
 * cartridge RAM is not in the state (0xFF as at power-on).
 *
 * Skipped by design (no gbl counterpart): Sgb block (frameBuf, palettes,
 * tiles, the 68608-byte SNES-SPC blob), camera, HuC3, infrared, MBC
 * bank-window pointers (rebuilt by map_pages/map_rom_bank), the PPU mode-3
 * fetch pipeline and sprite mapper (scanline renderer rebuilds), all APU
 * cycle counters (phase restarts at 0, one frame of pitch at most). */

#include "gbl.h"
#include "gbl_internal.h"
#include <string.h>

#ifndef GBL_PPU_REF
#define GBL_PPU_REF 0
#endif

/* fork offsets of the fields this importer consumes */
enum {
    F_CHUNK_SAVEOFFS = 4, F_CHUNK_SAVELEN = 8, F_CHUNK = 12,
    F_MBC = 107249,         /* rombank0_ rombank_ rambank_ enableRam_
                               rambankMode_ bankReg1_ bankReg2_ (7 bytes) */
    F_IOAMHRAM = 228322,    /* 512: 000-0FF OAM, 100-17F FF00-FF7F, 180-1FF HRAM */
    F_TIMA_DIVLAST = 228947, F_TIMA_TIMA = 228955, F_TIMA_TMA = 228956,
    F_TIMA_TAC = 228957,
    F_LY_TIME = 231022, F_LY_LINETIME = 231026, F_LY_LY = 231028,
    F_LY_DS = 231029, F_LCDC = 231030, F_WINDRAWSTATE = 231036,
    F_BGPDATA = 231072, F_OBJPDATA = 231136,
    F_STATREG = 231295,     /* LCD statReg_ (nextM0Time_'s copy) */
    F_DMASRC = 231496, F_DMADST = 231498, F_OAMDMAPOS = 231500,
    F_SW_SHADOW = 231330,
    F_CH1_LEN = 231301, F_CH1_VOL = 231323, F_CH1_MASTER = 231348,
    F_CH2_LEN = 231353, F_CH2_VOL = 231375, F_CH2_MASTER = 231391,
    F_CH3_LEN = 231412, F_CH3_MASTER = 231436,
    F_CH4_LEN = 231443, F_CH4_VOL = 231450, F_CH4_MASTER = 231478,
    F_LFSR = 231461,
    F_CC = 231508, F_PC = 231512, F_SP = 231514,
    F_HF1 = 231516, F_HF2 = 231520, F_ZF = 231524, F_CF = 231528,
    F_A = 231532,           /* b c d e h l follow at +1..+6 */
    F_OPCODE = 231539,
    F_LOADFLAGS = 231541,
    F_TOTAL = 231545
};

#define LOADFLAGS_CGB_MODE  1u
#define LOADFLAGS_RO_SAV    16u   /* the SML recording is 17 = CGB|READONLY_SAV */

static uint32_t rd32(const uint8_t *st, unsigned off) {
    return st[off] | st[off + 1] << 8 | st[off + 2] << 16 | (uint32_t)st[off + 3] << 24;
}
static unsigned rd16(const uint8_t *st, unsigned off) {
    return st[off] | st[off + 1] << 8;
}

uint32_t gbl_bizstate_load(const uint8_t *st, uint32_t n) {
    uint8_t ioamhram[0x200];
    uint32_t cyc, cc, chunk_len, saveoffs, savelen;
    uint16_t ly_time, line_time, dmasrc, dmadst;
    uint8_t ly, ds, lcdc, statreg, lyc, oampos;
    uint32_t ret;

    if (n < F_TOTAL) return 1;
    /* --- parse everything into locals first (clean refusal contract) --- */
    saveoffs = rd32(st, F_CHUNK_SAVEOFFS);
    savelen = rd32(st, F_CHUNK_SAVELEN);
    memcpy(ioamhram, st + F_IOAMHRAM, 0x200);
    cc = rd32(st, F_CC);
    cyc = cc;
    ly_time = rd16(st, F_LY_TIME);
    line_time = rd16(st, F_LY_LINETIME);
    ly = st[F_LY_LY];
    ds = st[F_LY_DS];
    lcdc = st[F_LCDC];
    statreg = st[F_STATREG];
    lyc = ioamhram[0x145];
    dmasrc = rd16(st, F_DMASRC);
    dmadst = rd16(st, F_DMADST);
    oampos = st[F_OAMDMAPOS];

    /* --- sanity anchors: a revision/layout mismatch must refuse cleanly --- */
    if (rd32(st, F_LOADFLAGS) != (LOADFLAGS_CGB_MODE | LOADFLAGS_RO_SAV))
        return 3;
#if !GBL_CGB
    if (ds) return 4;
#endif
    if (line_time != (456u << ds)) return 5;        /* single-speed DMG timing */
    if (ly > 153) return 6;
    if ((ioamhram[0x10F] & 0xE0u) != 0xE0u) return 7; /* IF reads 0xE0 | flags */
    if (cc == 0) return 8;
    if (rd16(st, F_SP) < 0xC000u || rd16(st, F_SP) > 0xFFFEu) return 9;
    if (rd16(st, F_PC) == 0) return 10;
    if (savelen != 0xC000u) return 11;   /* chunk not vram-2-banks + wram-8-banks */

    /* --- apply: the writes gbl_state_io's load path would do --- */
    /* gbr: flags per gambatte cpu.cpp toF/updateHf2FromHf1; cyc imported,
     * next_evt recomputed. */
    {
        unsigned hf1 = rd32(st, F_HF1), hf2 = rd32(st, F_HF2);
        unsigned zf = rd32(st, F_ZF), cf = rd32(st, F_CF);
        unsigned lhs = hf1 & 0xF, rhs = (hf2 & 0xF) + (hf2 >> 8 & 1), res, f;
        if (hf2 & 0x800) { lhs = rhs; rhs = 1; }
        res = hf2 & 0x400 ? lhs - rhs : (lhs + rhs) << 5;
        hf2 |= res & 0x200;                          /* updateHf2FromHf1 */
        f = ((hf2 & 0x600u) | (cf & 0x100u)) >> 4 | (zf & 0xFF ? 0 : 0x80u);
        gbr.c = st[F_A + 1]; gbr.b = st[F_A + 2];
        gbr.e = st[F_A + 3]; gbr.d = st[F_A + 4];
        gbr.l = st[F_A + 5]; gbr.h = st[F_A + 6];
        gbr.sp = rd16(st, F_SP); gbr.pc = rd16(st, F_PC);
        gbr.a = st[F_A];
        gbr.zr = (uint8_t)(zf & 0xFF);
        gbr.cf = (f >> 4) & 1; gbr.hf = (f >> 5) & 1; gbr.nf = (f >> 6) & 1;
        gbr.ime = st[228942] & 1;
        gbr.rom_bank = rd16(st, 49496 + 4);          /* banks_[ROMX_BANK] */
        gbr.cyc = cyc;
        gbr.next_evt = cyc;                          /* gbl_update_evt fixes it */
    }

    /* memories: the public arrays */
    memcpy(gbl_wram, st + F_CHUNK + 0x4000u, GBL_WRAM_SIZE);   /* wram bank 0 */
    memcpy(gbl_vram, st + F_CHUNK, GBL_VRAM_SIZE);
    memcpy(gbl_oam, ioamhram, 0xA0);
    memcpy(gbl_hram, ioamhram + 0x180, 0x80);
    memcpy(gbl_io, ioamhram + 0x100, 0x80);
    gbl_ie = ioamhram[0x1FF];
    gbl_io[0x05] = st[F_TIMA_TIMA];  /* ioamhram mirror can be stale */
    gbl_io[0x07] = st[F_TIMA_TAC];
    gbl_io[0x06] = st[F_TIMA_TMA];

    /* cartridge RAM */
#if GBL_ERAM_SIZE > 0 && GBL_ERAM_ON_SD
    {   /* the cartridge RAM is BizHawk's SaveRam, not in the core state:
         * power-on pattern */
        uint8_t *buf = gbl_save_scratch();
        memset(buf, 0xFF, 512);
        for (uint32_t sec = 0; sec * 512u < GBL_ERAM_SIZE; sec++)
            gbl_platform_save_write(sec, buf);
    }
#elif GBL_ERAM_SIZE > 0
    memset(gbl_eram, 0xFF, GBL_ERAM_SIZE);
#endif

    /* MBC1 latches: lo/hi/mode are the raw bank registers, exactly what the
     * game writes; the mapper hook re-maps banks (state_mem does not). */
    gbl_bizstate_core_apply(
        st[F_MBC + 3] != 0,           /* ram_enable */
        st[F_MBC + 5],                /* lo = bankReg1_ */
        st[F_MBC + 6],                /* hi = bankReg2_ */
        st[F_MBC + 4],                /* mode = rambankMode_ */
        /* div_base: gambatte's 16-bit divider ticks every 4 cycles; at
         * divLastUpdate_ it read (DIV << 8).  gbl DIV = (cyc-div_base)>>8,
         * so div_base = divLastUpdate_ - (DIV << 8) reproduces the phase. */
        (uint32_t)((int32_t)rd32(st, F_TIMA_DIVLAST)
                   - ((int32_t)ioamhram[0x104] << 8)),
        cyc,                          /* tima_sync: TIMA is current here */
        dmasrc, dmadst,
        gbl_io[0x55] & 0x7F,
        (gbl_io[0x55] & 0x80) != 0);  /* haltHdmaState_ is not saved: trust FF55 */

#if GBL_RTC && GBL_MBC == 3
    gbl_bizstate_rtc_apply(st[49536], st[49535], st[49534],   /* S M H */
        (uint16_t)(st[49533] | st[49532] << 8),               /* days: DL|DH */
        st[49532] >> 7, (st[49532] >> 6) & 1,                 /* halted carry */
        st + 49541);                                          /* latchDh..S */
#endif

#if GBL_CGB
    gbl_dshift = ds;
    gbl_cgb = st[231045];         /* p_.cgb: 0 for a DMG-mode recording */
    gbl_vbk = gbl_io[0x4F]; gbl_svbk = gbl_io[0x70]; gbl_key1 = gbl_io[0x4D];
    memcpy(gbl_cgb_pal[0], st + F_BGPDATA, 64);
    memcpy(gbl_cgb_pal[1], st + F_OBJPDATA, 64);
    gbl_cgb_ps[0] = gbl_cgb_ps[1] = 0;   /* write indices are not recoverable */
    gbl_hdma_active = (gbl_io[0x55] & 0x80) != 0;
#endif

    /* PPU: lyCounter.time_ is the next line boundary, so the elapsed part
     * of the line is e = cyc - (time_ - lineTime_).  Stage boundaries as in
     * gbl_ppu.c (MODE3_START / MODE0_START, shifted in double speed). */
    {
        uint32_t mode3 = (80u << ds) + (GBL_PPU_REF + 0u);
        uint32_t m0 = (252u << ds) + (GBL_PPU_REF + 0u);
        int32_t e = (int32_t)(cyc - ((uint32_t)ly_time - line_time));
        uint8_t lcd_on = lcdc >> 7, stage;
        uint32_t next;
        if (e < 0) e = 0;
        if ((uint32_t)e >= line_time) e = line_time - 1;
        stage = (uint32_t)e < mode3 ? 0 : (uint32_t)e < m0 ? 1 : 2;
        if (!lcd_on) next = 70224u << ds;
        else if (ly >= 144 || stage == 2)
            next = line_time - (uint32_t)e
                 - (ly == 153 && GBL_PPU_REF ? 452u : 0u);   /* line 153 short */
        else next = (stage == 0 ? mode3 : m0) - (uint32_t)e;
        gbl_ppu_state_load(cyc - (uint32_t)e, next, ly, stage,
                           stage == 0 ? 2 : stage == 1 ? 3 : ly >= 144 ? 1 : 0,
                           st[F_WINDRAWSTATE] ? ly : 0,      /* win_line (approx) */
                           lcd_on, (statreg >> 3) & 7,
                           (uint8_t)((statreg & 0x40) && ly == lyc));
    }

    /* APU: lengths and volumes exact, envelope timer from NRx2, phases and
     * the frame sequencer reset (gambatte has no explicit step counter). */
    {
        uint8_t on[4], dac[4], vol[4], env[4];
        uint16_t len[4];
        uint8_t swt;
        on[0] = st[F_CH1_MASTER] != 0; dac[0] = (gbl_io[0x12] & 0xF8) != 0;
        on[1] = st[F_CH2_MASTER] != 0; dac[1] = (gbl_io[0x17] & 0xF8) != 0;
        on[2] = st[F_CH3_MASTER] != 0; dac[2] = (gbl_io[0x1A] & 0x80) != 0;
        on[3] = st[F_CH4_MASTER] != 0; dac[3] = (gbl_io[0x21] & 0xF8) != 0;
        len[0] = rd16(st, F_CH1_LEN); len[1] = rd16(st, F_CH2_LEN);
        len[2] = rd16(st, F_CH3_LEN); len[3] = rd16(st, F_CH4_LEN);
        vol[0] = st[F_CH1_VOL]; vol[1] = st[F_CH2_VOL];
        vol[2] = 0;               /* ch3 has fixed levels from NR32, no envelope */
        vol[3] = st[F_CH4_VOL];
        env[0] = gbl_io[0x12] & 7; env[1] = gbl_io[0x17] & 7;
        env[2] = 0; env[3] = gbl_io[0x21] & 7;
        swt = (gbl_io[0x10] >> 4) & 7;
        gbl_apu_state_load(on, dac, len, vol, env,
                           rd16(st, F_SW_SHADOW),
                           swt ? swt : 8,
                           (gbl_io[0x10] & 0x70) || (gbl_io[0x10] & 7),
                           rd16(st, F_LFSR));
    }
    (void)st[F_OPCODE];              /* mid-instruction pipeline: dropped */

    /* an OAM DMA in flight is completed immediately (gbl's is synchronous) */
    if (oampos && oampos < 0xA0)
        for (unsigned i = oampos; i < 0xA0; i++)
            gbl_oam[i] = gbl_rd((uint16_t)(dmasrc + i - oampos));
    (void)dmadst; (void)saveoffs; (void)ret;

    /* the fixups gbl_state_io's load path does, outside that path */
    gbl_bizstate_post(0);            /* buttons: re-polled at next vblank */
    gbl_update_evt();
    return 0;
}
