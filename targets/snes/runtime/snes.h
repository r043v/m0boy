/* The 5A22 (WDC 65C816): the 6502's registers widened (C as B:A, X and Y
 * with hidden high bytes), the direct page, the two bank registers and the
 * emulation flag.  The interpreter runs the documented opcode set — every
 * byte is a defined opcode, $42 WDM is a two-byte NOP.  The bus lands on
 * snes_bus_read/snes_bus_write: the LoROM or HiROM windows of the
 * cartridge, 128 KiB of WRAM with its mirrors, and a partial I/O page
 * (PPU ports, DMA, NMI and WRAM port). The zero page
 * is D's window in bank $00 and the stack is bank $00, S — never banked.
 *
 * Phase 1 facts, to be cross-checked like the PCE's mednafen pass:
 * the cycle counts follow the WDC manual's matrix (the D-page, width and
 * page-cross penalties included), BRK/COP push PC+2 in both modes, the
 * WAI/STP sleep spends the rest of the slice, and the frame is 59562 CPU
 * cycles (the slow-ROM divide is not modelled). */
#ifndef SNES_CPU_H
#define SNES_CPU_H

#ifdef __cplusplus
extern "C" {
#endif
/* Host measurement: skip scanline rendering (device timing stays). */
extern unsigned char snes_skip_render;

#include "m0_idle.h"
#include <stdint.h>
#include <stdio.h>

#define SNES_P_C 0x01
#define SNES_P_Z 0x02
#define SNES_P_I 0x04
#define SNES_P_D 0x08
#define SNES_P_X 0x10   /* 1: index registers 8-bit (pushed as B) */
#define SNES_P_M 0x20   /* 1: accumulator 8-bit */
#define SNES_P_V 0x40
#define SNES_P_N 0x80

/* the frame: 262 lines of 1364 master clocks, the CPU at master/6 (the
 * phase-1 runtime runs the same rate whatever MEMSEL says) */
#define SNES_FRAME_CYCLES 59561u
/* PAL: 312 lines of the same 1364 clocks, from a 21.281370 MHz crystal */
#define SNES_PAL_FRAME_CYCLES 70928u

typedef struct {
    uint16_t a;      /* C: B in the high byte, A in the low */
    uint16_t x, y;   /* the high bytes stay zero while the X flag is set */
    uint16_t s;
    uint16_t d;      /* the direct page */
    uint8_t k;       /* the program bank */
    uint8_t dbr;     /* the data bank */
    uint8_t p;       /* N V M X D I Z C; B exists only on the stack */
    uint8_t e;       /* the emulation flag (not part of P) */
    uint16_t pc;
    uint32_t cycles;
    union {
        uint32_t until;      /* the recompiled slice's end */
        uint32_t s9x_op_pc;  /* last dispatched opcode in the interpreted Snes9x profile */
    };
    uint8_t mdr;     /* the open bus's last value */
    /* the bus */
    uint8_t *wram;   /* 128 KiB at $7E0000 */
    const uint8_t *rom;
    uint32_t rom_bytes;
    int hirom;
    int exhirom; /* the ExHiROM map: banks $80-$FF at the file's start */
    /* the phase-1 I/O state */
    int nmi_enable;
    int vblank_flag;
    int nmi_pending; /* the frame's edge, latched */
    /* snes9x's NMICycleCount (NMITriggerPoint=4): ops left before the
     * dispatch, checked in the compat profile only */
    int nmi_delay;
    /* native $4200 NMI enable is sampled at the next instruction's last_cycle */
    int nmi_write_delay;
    /* the frame's first $4210 read that saw the flag re-anchored the count */
    int reserved_nmi_anchor; /* saved-state slot from the old Snes9x NMI heuristic */
    int irq_line;    /* the level of $4211's TIMEUP: set by the H/V timers */
    uint8_t s9x_cur_op; /* compat: opcode being executed (read clock) */
    int32_t s9x_rest_clock; /* compat: cycles the current instruction still bills after its bus access */
    int irq_pending; /* compat: Snes9x IRQ_PENDING_FLAG */
    int irq_count;   /* compat: Snes9x IRQCycleCount (3 instructions before dispatch) */
    int halted;      /* STP: the CPU stopped until the next reset */
    int waiting;     /* WAI: waits for an interrupt request */
    uint32_t wram_addr; /* the $2181-$2183 port */
    /* a CPU whose interrupt vectors live in registers (the SA-1): when
     * vec_custom, the interpreter takes these instead of the bus table */
    uint8_t vec_custom;
    uint16_t vec_reset, vec_nmi, vec_irq;
    /* master clocks of the slow accesses not yet worth a CPU cycle */
    uint32_t slow;
} snes_cpu_t;

/* the S-SMP (SPC700): the interpreter's state, the 64 KiB A-RAM and the
 * four comm ports the CPU sees at $2140-$217F.  The boot's IPL ROM is
 * simulated by a state machine (no ROM bytes), the timers tick at 8 kHz
 * (T0/T1) and 64 kHz (T2), their outputs at source/(target+1). */
typedef struct {
    uint16_t pc;
    uint8_t a, x, y, sp, psw;
    uint8_t ram[65536];
    uint8_t ports_in[4], ports_out[4];
    uint8_t control;    /* $F1: the timer run bits */
    uint8_t dsp_addr;   /* $F2 */
    uint8_t halted;     /* SLEEP/STOP */
    uint16_t timer_phase[3];
    uint8_t timer_out[3];
    /* $F0 TEST ^ $0A: zero is the reset value.  In what was padding, so the
     * saved states keep their layout. */
    uint8_t test_xor;
    uint16_t wip_phase[3];      /* compat: the WIP per-scanline timer stages */
    uint8_t tick8k, tick64k;
    uint32_t compat_clock;      /* biased Snes9x SPC master-clock offset */
    int16_t credit;     /* SPC cycles granted and not yet spent (negative: owed) */
    uint64_t acc, dsp_acc;
    uint64_t spc_cycles; /* total SPC cycles executed (the APU trace only) */
    uint8_t pout_pending_mask, pout_pending[4]; /* bsnes port-write preemption */
    uint16_t pause2;    /* half-cycles already consumed by a yielded instruction */
    int64_t debt;       /* exact bsnes SMP clock debt numerator (non-s9x) */
} snes_smp_t;

uint32_t snes_ppu_line_master(unsigned line);
void snes_hdma_line(void);
void snes_hdma_bus_op(int32_t hcounter, unsigned clock_count);
void snes_hdma_dma_edge(int32_t hcounter);
void snes_hdma_line_start(unsigned line);
void snes_ppu_latch_at_master(int64_t frame_master);
/* the S-DSP: the register file the SMP sees at $F2/$F3, the eight BRR
 * voices and the sample ring the host drains (32000 Hz stereo). */
typedef struct {
    int16_t sample[12];    /* the last twelve BRR samples, doubled */
    uint16_t position;     /* the pitch counter: 4096 per sample */
    uint16_t block;        /* the BRR block being played */
    int16_t level;         /* the envelope, 0-$7FF */
    int16_t unclipped;     /* its last computed value (GAIN bent increase) */
    uint8_t oldest;        /* the group the next four samples replace: 0, 4, 8 */
    uint8_t offset;        /* the next data byte in the block, 1-7 */
    uint8_t key_on;        /* silent samples left after a KON */
    uint8_t phase;         /* release, attack, decay, sustain */
    uint8_t envx;
    uint8_t spare[3];
} snes_dsp_voice_t;

typedef struct {
    uint8_t regs[0x80];
    snes_dsp_voice_t voice[8];
    uint32_t due;                  /* the rates that step on this sample */
    uint16_t count1, count3, count5; /* the three rate counters */
    uint16_t noise;                /* the 15-bit noise generator */
    int16_t history[2][8];         /* the FIR's delayed samples, per side */
    uint16_t echo_at, echo_size;   /* the echo ring, in bytes */
    uint16_t echo_address;
    int16_t mix[2], echo_mix[2], fir[2], out[2];
    /* latched for the voice being processed */
    uint16_t pitch, step, entry, next_block;
    int16_t output;
    uint8_t adsr1, header, data, srcn, ended;
    /* values computed but not published yet */
    uint8_t endx, envx, outx;
    /* registers the chip samples once per sample */
    uint8_t pmon, non, eon, dir, esa, echo_off;
    uint8_t kon, koff, kon_written, key_poll;
    uint8_t history_at;
    uint8_t clock;                 /* the next clock, T0-T31 */
    /* the host drains this stereo ring at 32000 Hz */
    int16_t ring[8192];
    uint16_t ring_r, ring_w;
} snes_dsp_t;

/* The SA-1: a second 65816 (the interpreter's instance, no regions) with
 * its own bus — I-RAM 2 KiB, BW-RAM 256 Kio, the cartridge ROM through the
 * Super MMC banks — the S-CPU talking to it through $2200-$23FF: the
 * control/message nibbles, the interrupt flags both ways, the vectors
 * (CRV/CNV/CIV, and SNV/SIV overriding the S-CPU's own), the arithmetic
 * unit (signed multiply, unsigned divide, 40-bit sigma) and the H/V
 * latches, DMA and bitmap memory. */
typedef struct {
    snes_cpu_t cpu;
    uint8_t iram[2048];
    uint8_t bwram[0x40000];
    int active;         /* the interpreter's bus reads go to the SA-1 */
    int last_cpu;       /* the credit model: three cycles per S-CPU cycle */
    /* $2200 CCNT / $2209 SCNT sides */
    uint8_t smeg, cmeg;             /* the 4-bit messages */
    uint8_t sa1_irq, sa1_rdyb, sa1_resb, sa1_nmi;    /* CPU -> SA-1 */
    uint8_t cpu_irq, cpu_ivsw, cpu_nvsw;             /* SA-1 -> CPU */
    uint16_t crv, cnv, civ;         /* the SA-1's own vectors */
    uint16_t snv, siv;              /* the S-CPU's overridden vectors */
    /* the interrupt flags and their enables/clears (bit=flag naming) */
    uint8_t sa1_irqfl, sa1_irqen, sa1_irqcl;
    uint8_t cpu_irqfl, cpu_irqen, cpu_irqcl;
    uint8_t timer_irqfl, timer_irqen, timer_irqcl;
    uint8_t dma_irqfl, dma_irqen, dma_irqcl;
    uint8_t sa1_nmifl, sa1_nmien, sa1_nmicl;
    uint8_t nmi_latched;
    /* the memories' write protection and windows */
    uint8_t swen, cwen, siwp, ciwp, bwp, sbm, cbm, sw46;
    uint8_t cbmode, dbmode, ebmode, fbmode, cb, db, eb, fb;
    /* DMA and character conversion */
    uint32_t dma_source, dma_target;
    uint16_t dma_count;
    uint8_t dma_control, char_depth, char_width, char_active, char_line;
    uint8_t char_irqfl, char_irqen, bitmap_2bpp;
    uint8_t bitmap_registers[16];
    /* the arithmetic unit */
    uint16_t ma, mb;
    uint64_t mr;
    uint8_t md, acm, overflow;
    /* the H/V latches and the variable-length decoder */
    uint16_t hcnt, vcnt, hcr, vcr;
    uint32_t va;
    uint8_t vbit, vb, hl;
    /* the SA-1's own H/V timer, in SA-1 cycles: TMC, the counters' origin
     * and the last match already raised (HCNT/VCNT are hcnt/vcnt) */
    uint8_t tmc;
    uint32_t timer_base, timer_seen;
} snes_sa1_t;

/* The DSP-1 coprocessor's protocol state (the FSM and the projection
 * state the parameter command leaves behind; the core itself is
 * snes_dsp1.c) */
typedef struct {
    uint8_t sr;          /* DRC / DRS / RQM */
    uint8_t low_byte;    /* unused, kept for the state's layout */
    uint16_t dr;         /* the data register's internal half-word */
    uint8_t major;       /* wait command / read data / write data */
    uint8_t command;
    uint16_t counter;
    uint8_t freeze;      /* a 0x1a/0x2a/0x3a command froze the chip */
    int16_t in_buf[7], out_buf[1024];
    int16_t matrix[3][3][3]; /* the attitude matrices A, B, C */
    int16_t centre_x, centre_y, centre_z, centre_z_c, centre_z_e, v_offset;
    int16_t les, c_les, e_les;
    int16_t sin_aas, cos_aas, sin_azs, cos_azs, sin_azsc, cos_azsc;
    int16_t sec_azs_c1, sec_azs_e1, sec_azs_c2, sec_azs_e2;
    int16_t nx, ny, nz, gx, gy, gz, hx, hy, vx, vy, vz;
} snes_dsp1_t;


/* The SuperFX (GSU) coprocessor's state; the core is snes_fx.c.  The
 * clock is a deterministic budget: the CPU credits six GSU ticks per
 * cycle at the line slices and on each register access. */
typedef struct {
    uint16_t r[16];
    uint16_t r_mod;      /* the instruction wrote r[n] (bit 15 = R15, bit 14 reloads the ROM buffer) */
    uint16_t sfr;
    uint8_t pbr, rombr, rambr, scbr, cfgr, scmr;
    uint16_t cbr;
    uint8_t colr, por, bramr, clsr;
    uint8_t pipeline;
    uint16_t ramaddr;
    uint8_t sreg, dreg;
    uint8_t cache[512];
    uint8_t cache_valid[32];
    uint8_t pix_data[2][8];
    uint16_t pix_offset[2];
    uint8_t pix_pend[2];
    uint32_t romcl;
    uint8_t romdr;
    uint32_t ramcl;
    uint16_t ramar;
    uint8_t ramdr;
    int32_t bank;        /* GSU ticks left of the credited budget */
    uint64_t last_master; /* the master-clock time already credited */
    uint8_t irq;         /* the GSU stopped itself: the CPU's IRQ line */
    uint8_t pending;     /* prefetched opcode waiting for the next sync */
    uint8_t pending_op;
} snes_fx_t;

/* The S-DD1: its registers, the MMC's four 1 MiB banks for $C0-$FF and the
 * streaming decompressor (snes_sdd1.c). */
typedef struct {
    uint8_t state, likely;
} snes_sdd1_ctx_t;

typedef struct {
    uint8_t r4800, r4801;
    uint8_t bank[4];     /* $4804-$4807: low 3 bits select a 1 MiB bank */
    uint32_t source;     /* the compressed stream's cursor */
    uint16_t window;
    int8_t ready;
    uint8_t planes;
    uint16_t above, before;
    uint8_t plane, row;
    uint8_t run[8];
    uint16_t past[8];
    snes_sdd1_ctx_t context[32];
    uint8_t active;      /* a DMA channel is being served */
} snes_sdd1_t;

enum { SNES_VIDEO_STARTED = 1, SNES_VIDEO_ODD = 2, SNES_VIDEO_INTERLACE = 4,
       SNES_VIDEO_RDNMI_ACK = 8 };

/* SPC7110: the registers $4800-$483F and the decompressor's model. */
typedef struct {
    uint8_t reg[0x40];
    uint32_t source, pixels;
    uint16_t value;
    uint8_t top, bits, mode, count, corner;
    uint8_t state[32], invert[32];
    uint8_t order[16], planes[16], plane1;
    uint8_t reading, offset_seen;
} snes_spc7110_t;

/* Epson RTC-4513, on the SPC7110 board with a clock (snes_rtc.c). */
typedef struct {
    uint8_t select, mode, index, indexed, phase, powered, held;
    uint8_t reg[16];
} snes_epsonrtc_t;

/* Sharp S-RTC (Daikaijuu Monogatari II, snes_rtc.c). */
typedef struct {
    uint8_t state, index, phase, powered;
    uint8_t digit[13];
} snes_srtc_t;

/* OBC1: the window over the cartridge RAM's object table. */
typedef struct {
    uint8_t base, index, mode;
} snes_obc1_t;

/* NEC uPD77C25 (DSP-2/3/4) and uPD96050 (ST010/ST011), running the chip's
 * own firmware (snes_upd.c). */
enum { SNES_UPD_DSP2 = 1, SNES_UPD_DSP3, SNES_UPD_DSP4, SNES_UPD_ST010, SNES_UPD_ST011 };
typedef struct {
    uint64_t at;         /* the master clock already run to */
    uint16_t pc, stack[8];
    uint16_t acc[2], tr, trb, dp, rp, dr, sr, so, credit;
    int16_t k, l;
    uint8_t flag[2], sp;
    uint16_t ram[256];   /* the 77C25's; the 96050's is the cartridge's SRAM */
} snes_upd_t;

/* Cx4 (Hitachi HG51B169, snes_cx4.c). */
typedef struct {
    uint64_t at;
    uint8_t ram[0xc00], reg[0x40];
    uint32_t r[16], a, mh, ml, ext_data, rom_data, ram_data, ext_at, ram_at;
    uint32_t pc, stack[16];
    uint16_t page, credit;
    uint8_t sp, carry, zero, negative, running;
} snes_cx4_t;

/* One machine: CPU, WRAM, the cartridge's SRAM, PPU memories, the APU and
 * general DMA state. */
typedef struct {
    uint32_t frame_start, slice_end;
    uint16_t scanline, vblank_line;
    uint8_t frame_phase, h_match;
    uint32_t wip_pending; /* compat: hblank-end WIP tick deferred past a movie boundary capture */
    uint16_t wip_pending_vc;
    uint8_t video_fraction; /* master clocks beyond frame_start */
    uint8_t video_flags;
    snes_cpu_t cpu;
    uint8_t wram[131072];
    uint8_t sram[131072]; /* the cartridge's battery RAM */
    uint32_t sram_bytes; /* what the header declared, a power of two or 0 */
    uint8_t sram_dirty;
    uint8_t vram[65536], cgram[512], oam[544];
    uint8_t ppu_regs[0x40], dma[8][16];
    uint8_t mosaic_top, mosaic_rows; /* the vertical block running: first screen line, height */
    uint8_t hdma_enable;  /* $420C, write only */
    uint8_t hdma_run[8], hdma_done[8];  /* started / ended this frame */
    uint8_t hdma_count[8], hdma_len[8], hdma_rep[8]; /* the current table entry */
    uint8_t hdma_completed[8], hdma_do_transfer[8];
    uint16_t hdma_addr[8], hdma_indirect_addr[8];
    uint8_t hdma_line_counter[8];
    uint8_t hdma_pending, hdma_mode, hdma_init_triggered, hdma_triggered;
    uint16_t vmaddr, cgaddr, oamaddr, scroll[8];
    uint8_t cg_latch, oam_latch, scroll_latch, scroll_latch2;
    uint8_t m7[12];      /* the mode 7 matrix A-D, then the center X and Y */
    uint8_t m7_latch;    /* the write-twice latch of $210D/E and $211B-$2120 */
    uint16_t m7_hofs, m7_vofs; /* M7HOFS/M7VOFS */
    uint16_t vram_prefetch; /* the word $2139/$213A return next */
    uint16_t ophct, opvct;  /* the latched H/V counters */
    uint8_t counters_latched, counter_toggle; /* $213F bit 6; $213C/D's byte */
    uint8_t ppu1_mdr, ppu2_mdr; /* the PPU's two internal open-bus latches */
    uint8_t wrio;           /* $4201: bit 7 gates the counter latch */
    uint16_t vline;         /* the line the frame loop is on, and its start */
    uint32_t line_start;
    uint16_t fixed_color; /* $2132's latched fixed color, BGR555 */
    uint32_t spc_clock_hz; /* optional SPC700 clock override, zero for nominal */
    /* general DMA runs whole channels at the $420B write like snes9x 1.43
     * (0: paced byte by byte against the slice deadlines) */
    uint8_t mdma_bulk;
    /* the SPC700's writes to $F4-$F7 also land in the A-RAM (bsnes/lsnes
     * keep the ports in RAM there; snes9x routes them to OutPorts only,
     * apumem.h S9xAPUSetByte) — the S-CPU's own writes always mirror */
    uint8_t spc_ports_in_ram;
    /* snes9x 1.43's idle detection (CPU_SHUTDOWN / SPC700_SHUTDOWN, the
     * harness runs Settings.Shutdown): a RAM read marks the opcode's PC and
     * a taken branch back to it fast-forwards both clocks to the slice's
     * end once the spin counter, fed by every scanline event and the INC/
     * DEC idiom, has run out. */
    uint8_t s9x_idle_skip;
    uint8_t s9x_apu_onecycle;  /* snes9x 1.43's APU timing hack: 21, or 13
                                * for the ROMId "JG" games (memmap.cpp) */
    uint32_t cpu_wait_addr;     /* the 65816's marked opcode address, 0: none */
    uint32_t cpu_wait_counter;  /* fed per scanline event, spent by branches */
    uint16_t smp_wait_addr1, smp_wait_addr2; /* the SPC700's last two port/timer readers */
    uint32_t smp_wait_counter;
    uint8_t smp_idle;      /* the SPC700 asked for the fast-forward: it stops
                            * granting instructions until the next sync, the
                            * S-CPU ends its slice at the next check */
    uint8_t smp_frozen;    /* snes9x's APUShutdown: the S-SMP stays suspended
                            * (APUExecuting = FALSE) until the next timer
                            * target hit re-arms it */
    uint8_t smp_skip_sync; /* the current smp_run_ticks call stops granting */
    uint8_t pal; /* the header's destination code is a PAL region: 312 lines, $213F bit 4 */
    uint8_t obj_range_over, obj_time_over; /* the $213F flags of the last evaluated line */
    uint8_t mpy_a, div_l, div_h; /* the multiply/divide unit's operands */
    /* its two result registers: RDDIV ($4214/5) and RDMPY ($4216/7, the
     * product, or the division's remainder) */
    uint16_t rd_div, rd_mpy;
    /* hardware profile: the 5A22's multiplier and divider work one bit a
     * CPU cycle, a read before the end sees the intermediate registers */
    uint32_t alu_start;   /* cpu.cycles at the $4203/$4206 write */
    uint16_t alu_dividend;
    uint8_t alu_operand, alu_multiplicand, alu_mode; /* 0 idle, 1 mul, 2 div */
    uint16_t joy_next, joy2_next; /* the auto-read in progress */
    uint16_t htime, vtime; /* $4207-$420A, the H/V compare values */
    uint8_t timeup;        /* $4211 bit 7, cleared by the read */
    uint8_t h_irq_en, v_irq_en; /* $4200 bits 4-5 */
    uint8_t mdma_prefetch; /* S-CPU opcode fetched at the DMA start edge */
    uint8_t mdma_prefetched;
    uint8_t mdma_fetch_pending;
    uint8_t mdma_mask;     /* channels queued by MDMAEN */
    uint8_t mdma_phase;    /* position in the current channel's B-bus pattern */
    uint32_t mdma_left;    /* bytes remaining in the current channel */
    uint32_t mdma_clocks;  /* bsnes status.dma_clocks for the active DMA (master clocks) */
    uint8_t mdma_sp;       /* bsnes status.clock_count of the fetch after the DMA */
    uint8_t dma_frac;      /* master clocks not yet worth a CPU cycle */
    uint8_t memsel;        /* $420D bit 0: banks $80-$FF's ROM at 6 clocks */
    uint8_t dma_d;         /* bsnes status.dma_counter: sum of line clocks mod 8, kept across resets */
    uint8_t dram_done;     /* the 40-clock DRAM refresh of this line was already charged */
    uint8_t virt_line_pending; /* a crossing instruction already applied the next line start */
    uint32_t dma_stolen;   /* DMA/HDMA bus time charged to CPU slices in this frame,
                            * including any transfer time carried from the previous frame */
    uint32_t dma_total;    /* monotonic DMA/HDMA time across frames: the wall clock
                            * coprocessors are synchronised on (never rebased) */
    uint8_t vblank, hblank;
    uint8_t screen[224 * 256 * 3]; /* the frame as the lines displayed it */
    uint16_t joypad, joy_auto, joy_shift;
    /* the second port's pad, absent until the host plugs it in */
    uint16_t joypad2, joy2_auto, joy2_shift;
    uint8_t joy2_present, joy2_count;
    uint8_t joy_strobe, joy_count, joy_auto_enable, joy_busy;
    uint8_t alt_poll_timings;
    uint8_t auto_joypad_active, auto_joypad_latch, auto_joypad_init;
    uint16_t auto_joypad_counter;
    uint8_t auto_joypad_last_clock, auto_joypad_offset;
    snes_smp_t smp;
    snes_dsp_t dsp;
    uint8_t dsp_idle;     /* no DSP register write since reset: the clock
                           * updates only the state its idle chart touches */
    uint32_t dsp_idle_pending; /* idle DSP clocks deferred to a frame edge */
    uint32_t dsp_block_owed; /* DSP clocks owed to the block renderer
                              * (SNES_DSP_BLOCK, the portage builds: the
                              * samples render in one pass at the next
                              * boundary, cf. snes_dsp.c) */
    snes_dsp1_t dsp1;
    uint8_t dsp1_attached; /* the header declared a DSP-1 */
    snes_fx_t fx;
    uint8_t fx_attached;   /* the header declared a SuperFX */
    uint8_t fx_irq;        /* the GSU's request on the CPU's IRQ line */
    uint8_t fx_ram[65536]; /* the GSU's RAM (32 or 64 KiB), the CPU's window at $70-$7F */
    snes_sa1_t sa1;
    uint8_t sa1_attached;  /* the header declared an SA-1 */
    uint8_t sa1_cpu_irq;   /* the SA-1's request on the S-CPU's IRQ line */
    snes_sdd1_t sdd1;
    uint8_t sdd1_attached; /* the header declared an S-DD1 */
    snes_spc7110_t spc7110;
    uint8_t spc7110_attached, spc7110_rtc_attached;
    snes_epsonrtc_t epsonrtc;
    snes_srtc_t srtc;
    uint8_t srtc_attached;
    snes_obc1_t obc1;
    uint8_t obc1_attached;
    snes_upd_t upd;
    uint8_t upd_attached;  /* 0, or the NEC chip the header declared */
    snes_cx4_t cx4;
    uint8_t cx4_attached;
    uint8_t st018_attached;
    uint32_t frames;
    uint64_t irq_arm_master; /* absolute master clock where the H-IRQ line transition lands */
    uint64_t nmi_arm_master; /* absolute master clock where the NMI transition lands */
    uint32_t apu_at;       /* the video clock the S-SMP has been run to */
    uint32_t rtc_at;       /* the clock the cartridge's calendar has been run to */
    uint64_t rtc_fraction; /* its master clocks short of a second */
} snes_t;
/* The state as blocks through io (m0_state_io.h); host pointers stay. */
void snes_state_io(void (*io)(void *data, uint32_t bytes, void *ctx), void *ctx, int load);

/* rom must live as long as the machine; map is 0 LoROM, 1 HiROM,
 * 2 ExHiROM; sram_bytes is the cartridge's declared battery size (0: the
 * SRAM window stays open bus); dsp1 says the header declared a DSP-1 and
 * its window answers the protocol; fx says it declared a SuperFX */
extern snes_t machine;
#ifdef SNES_VIDEO_CAPTURE
/* A GPU compositor (../video/snes_capture.h): every PPU memory writer marks
 * its 256-byte block; the capture clears the marks. */
extern uint8_t snes_vram_dirty[65536 >> 8];
extern uint8_t snes_cgram_dirty[512 >> 8];
extern uint8_t snes_oam_dirty[512 >> 8];
extern void (*snes_video_capture_hook)(const snes_t *m, unsigned y);
#endif
extern int snes_quiet; /* a boundary trial run: no observer or trace side effects */

/* DMA bus time is counted in master clocks and paid in CPU cycles of six,
 * the remainder carried over. */
static inline void snes_dma_charge(uint32_t master) {
    master += machine.dma_frac;
    machine.dma_stolen += master / 6u;
    machine.dma_total += master / 6u;
    machine.dma_frac = (uint8_t)(master % 6u);
}

/* The memory's speed.  A CPU cycle is counted as 6 master clocks; the
 * cartridge's ROM and RAM and the WRAM take 8 (the ROM of banks $80-$FF 6
 * once $420D asks), the old joypad ports $4000-$41FF take 12.  The excess
 * gathers in cpu->slow and snes_settle turns it into whole cycles, at the
 * start of every instruction, in both executions.  The SA-1 (vec_custom)
 * keeps its own flat clock. */
static inline uint32_t snes_speed_extra(uint32_t at) {
    const unsigned bank = at >> 16, off = at & 0xFFFF;
    if (bank & 0x40) return (bank & 0x80) && machine.memsel ? 0u : 2u;
    if (off & 0x8000) return (bank & 0x80) && machine.memsel ? 0u : 2u;
    if (off < 0x2000 || off >= 0x6000) return 2u;
    return off - 0x4000u < 0x200u ? 6u : 0u;
}
/* the cycles now owed, taken out of cpu->slow */
static inline int32_t snes_settle(snes_cpu_t *cpu) {
    const uint32_t owed = cpu->slow / 6u;
    cpu->slow -= owed * 6u;
    return (int32_t)owed;
}
/* a jump to itself (3 cycles a lap, `extra` master clocks of fetch beyond
 * them): the rest of the slice at once (m0_idle.h), the same laps the
 * interpreter would run one by one, at least one */
static inline int32_t snes_spin(snes_cpu_t *cpu, int32_t budget, uint32_t extra) {
    const int64_t left = (int64_t)budget * 6 - cpu->slow;
    const uint32_t laps = left > 0 ? m0_idle_loops((uint32_t)left, 18u + extra) : 1u;
    cpu->slow += laps * extra;
    const int32_t owed = snes_settle(cpu);
    return budget - (int32_t)(3u * laps) - owed;
}
void snes_init(const uint8_t *rom, uint32_t rom_bytes, int map, uint32_t sram_bytes, int dsp1, int sa1,
               int fx, int sdd1);
/* the S-DD1 (snes_sdd1.c) */
void snes_sdd1_reset(void);
uint32_t snes_sdd1_rom_index(uint32_t at);
uint8_t snes_sdd1_io_read(uint16_t off);
void snes_sdd1_io_write(uint16_t off, uint8_t v);
int snes_sdd1_dma_read(uint32_t at, uint8_t *out);
/* SPC7110 + Epson RTC (snes_spc7110.c) */
void snes_spc7110_reset(void);
uint8_t snes_spc7110_io_read(uint16_t off);
void snes_spc7110_io_write(uint16_t off, uint8_t v);
int snes_spc7110_window(uint32_t at);
int32_t snes_spc7110_rom_index(uint32_t at);
uint8_t snes_spc7110_rom_read(uint32_t at);
uint8_t snes_spc7110_sram_read(uint32_t at);
void snes_spc7110_sram_write(uint32_t at, uint8_t v);
/* the calendars: Epson RTC-4513 (ports 0-2) and Sharp S-RTC (snes_rtc.c) */
void snes_epsonrtc_reset(void);
uint8_t snes_epsonrtc_read(uint16_t port);
void snes_epsonrtc_write(uint16_t port, uint8_t v);
void snes_srtc_reset(void);
uint8_t snes_srtc_read(uint32_t at);
void snes_srtc_write(uint32_t at, uint8_t v);
void snes_rtc_tick(uint32_t master_clocks);
/* OBC-1 */
void snes_obc1_reset(void);
int snes_obc1_window(uint32_t at);
int32_t snes_obc1_offset(uint32_t at);
uint8_t snes_obc1_read(uint32_t at);
void snes_obc1_write(uint32_t at, uint8_t v);
/* the NEC chips (snes_upd.c): the firmware is the user's, never shipped;
 * 1 a DSP-n image, 2 an ST01n one, 0 refused */
int snes_upd_firmware(const uint8_t *image, uint32_t bytes);
int snes_upd_ready(void);
void snes_upd_reset(void);
void snes_upd_run(uint64_t master);
int snes_upd_window(uint32_t at);
uint8_t snes_upd_read(uint32_t at);
void snes_upd_write(uint32_t at, uint8_t v);
/* Cx4 */
void snes_cx4_reset(void);
int snes_cx4_window(uint32_t at);
void snes_cx4_run(uint64_t master);
uint8_t snes_cx4_read(uint32_t at);
void snes_cx4_write(uint32_t at, uint8_t v);
/* the DSP-1's registers on the bus (snes_dsp1.c) */
void snes_dsp1_reset(void);
uint8_t snes_dsp1_dr_read(void);
uint8_t snes_dsp1_sr_read(void);
void snes_dsp1_dr_write(uint8_t v);
/* the SuperFX (snes_fx.c) */
void snes_fx_reset(void);
/* SA-1 coverage uses physical offsets for ROM and RAM, and MMIO addresses
 * for registers. Transfer addresses are the programmed offsets before wrapping. */
typedef enum {
    SNES_SA1_ROM, SNES_SA1_IRAM, SNES_SA1_BWRAM, SNES_SA1_REG
} snes_sa1_space_t;
typedef enum {
    SNES_SA1_READ, SNES_SA1_FETCH, SNES_SA1_WRITE
} snes_sa1_access_t;
typedef enum {
    SNES_SA1_DMA, SNES_SA1_CHAR1, SNES_SA1_CHAR2
} snes_sa1_transfer_t;
#ifdef SNES_TRACE
typedef struct {
    void *ctx;
    void (*step)(void *ctx, uint32_t pc, uint64_t cpu_context);
    void (*access)(void *ctx, snes_sa1_space_t space, uint32_t address,
                   snes_sa1_access_t access, uint8_t value);
    void (*transfer)(void *ctx, snes_sa1_transfer_t kind,
                     snes_sa1_space_t source, uint32_t from,
                     snes_sa1_space_t target, uint32_t to,
                     unsigned bytes, unsigned bpp);
} snes_sa1_sinks_t;
extern snes_sa1_sinks_t snes_sa1_sinks;
extern snes_sa1_access_t snes_sa1_next_read;
#define SNES_SA1_SINK(name, ...) do { if (snes_sa1_sinks.name) snes_sa1_sinks.name(snes_sa1_sinks.ctx, __VA_ARGS__); } while (0)
#define SNES_SA1_MARK_FETCH() (snes_sa1_next_read = SNES_SA1_FETCH)
#else
#define SNES_SA1_SINK(name, ...) ((void)0)
#define SNES_SA1_MARK_FETCH() ((void)0)
#endif

void snes_sa1_reset(void);
void snes_sa1_run(uint32_t target_cpu);
int snes_sa1_window(const snes_cpu_t *c, uint32_t at);
uint8_t snes_sa1_cpu_read(uint32_t at);
void snes_sa1_cpu_write(uint32_t at, uint8_t v);
uint8_t snes_sa1_bus_read(uint32_t at);
int snes_sa1_vector_override(uint32_t at);
void snes_sa1_bus_write(uint32_t at, uint8_t v);
void snes_interp_run(snes_cpu_t *cpu, uint32_t until);
void snes_fx_run(uint64_t target_master); /* credit the master-clock time and drain it */
uint32_t snes_cpu_access_ticks(int write); /* CPU data-cycle offset for the current instruction */
/* the S-DSP (snes_dsp.c) */
void snes_dsp_reset(void);
void snes_dsp_soft_reset(void);
uint8_t snes_dsp_read(uint8_t at);
void snes_dsp_write(uint8_t at, uint8_t v);
void snes_dsp_clock(void);
void snes_dsp_flush_idle(void);
/* One SPC-cycle DSP clock: while the DSP is untouched since reset the
 * cycle is only counted and the idle chart catches up at the next access
 * or frame edge. */
static inline void snes_dsp_tick(void) {
    if (machine.dsp_idle && machine.dsp.regs[0x6C] == 0xE0 && !machine.s9x_idle_skip)
        machine.dsp_idle_pending++;
    else snes_dsp_clock();
}
void snes_dsp_sample(void);
void snes_dsp_snapshot(void);
void snes_dsp_restore(void);
int snes_dsp_echo_hit(uint16_t at); /* the addresses the echo writes; an
                                     * S-SMP access there flushes the block
                                     * first (SNES_DSP_BLOCK, cf. snes_dsp.c) */

int32_t snes_cpu_virt_hc(void);
extern unsigned snes_hdma_last_clocks;
int32_t snes_cpu_virt_line(void);
int snes_irq_compare_pending(void);
uint64_t snes_cpu_virt_master(void);
unsigned snes_scanline_count(void);
unsigned snes_scanline_length(unsigned line); /* virtual H counter at the current CPU bus operation */
extern uint32_t snes_slice_phys_limit;
extern int snes_slice_done;
uint32_t snes_cpu_refresh_extra(int write); /* 40-clock refresh stall before the data cycle, or 0 */
uint8_t snes_fx_reg_read(uint16_t off);
void snes_fx_reg_write(uint16_t off, uint8_t v);
void snes_power_ram_bsnes087(void);
void snes_reset(void);
/* run until the cycle count reaches `until` (past the last instruction
 * that spends it, as the budget goes negative) */
void snes_run(snes_cpu_t *cpu, uint32_t until);
int snes_run_counted(snes_cpu_t *cpu, uint32_t until, int limit);
/* `--sync-log` hook (desync syncpoints): pc24, CPU cycles and the sub-cycle
 * master-clock residue at each observable instruction or region boundary */
extern void (*snes_sync_trace)(uint32_t pc24, uint32_t cycles, uint32_t slow);
extern void (*snes_io_trace)(uint32_t access);
/* where each scheduler slice ended */
extern void (*snes_sync_stop_trace)(uint32_t pc24, uint32_t cycles, uint32_t slow);
/* one frame of emulation (the harness calls it once per frame) */
void snes_frame(void);
void snes_step(void);
/* Also yield at entry to the requested scanline, before its line events. */
void snes_step_to_scanline(unsigned line);
void snes_step_to_scanline_render(unsigned line, int draw);
void snes_run_to_scanline(unsigned line, int draw);
unsigned snes_instruction_length(uint8_t op, uint8_t p);
int32_t snes_rom_index(uint32_t addr);

/* an offset past the end of a smaller ROM, folded back as the address
 * lines do it: the image splits into power-of-two pieces and the last
 * ones repeat (3 MiB = 2 MiB, then 1 MiB twice) */
static inline uint32_t snes_rom_mirror(uint32_t at, uint32_t size) {
    uint32_t base = 0, mask = 1u << 23;
    if (!size) return 0;
    while (at >= size) {
        while (!(at & mask)) mask >>= 1;
        at -= mask;
        if (size > mask) { size -= mask; base += mask; }
        mask >>= 1;
    }
    return base + at;
}

/* LoROM leaves A23 unconnected: 32 KiB per bank, $40 starting at 2 MiB,
 * the lower half of $40-$7D/$C0-$FF repeating the upper one */
static inline uint32_t snes_lorom_offset(uint32_t at, uint32_t size) {
    const uint32_t fo = ((at & 0x7F0000u) >> 1) | (at & 0x7FFFu);
    return (at & 0x400000u) && fo >= size ? snes_rom_mirror(fo, size) : fo;
}
uint8_t snes_peek(uint32_t addr);
/* Standard controller report: BYsS UDLR AXLR 0000, pressed bits set. */
void snes_set_joypad(uint16_t buttons);
/* plugs a pad in the second port and sets its buttons */
void snes_set_joypad2(uint16_t buttons);
void snes_auto_joypad_sync(uint64_t master, unsigned vcounter, int32_t hcounter);
/* Render one line from the current registers as 256 RGB888 pixels. */
void snes_render_line(unsigned y, uint8_t *row);
/* the frame loop's PPU events: the end of VBlank (clears the sprite flags),
 * its start (reloads the OAM address); the H/V counter latch */
void snes_ppu_frame_start(void);
void snes_ppu_vblank(void);
void snes_ppu_latch_counters(int write);
/* The whole 224-line frame from the current registers (the reference the
 * tests render; the frame loop fills machine.screen itself). */
void snes_render(uint8_t *rgb);

/* the bus: everything but the ROM/WRAM windows */
uint8_t snes_bus_read(uint32_t at);
uint8_t snes_read_rdnmi_timed(uint32_t ticks_after_fetch);
uint8_t snes_read_4212_timed(uint32_t ticks_after_fetch);
void snes_bus_write(uint32_t at, uint8_t v);
/* the size of the inserted cartridge's GSU RAM, minus one */
extern uint32_t snes_fx_ram_mask;
/* the interrupt sequence on the machine's fields (the dispatcher's;
 * the B bit clear on the stack, D cleared) */
void snes_take_interrupt(snes_cpu_t *c, uint16_t vector);

/* the entry key the dispatcher and the recompiler share: K, DBR, the
 * direct page and the M/X/E flags packed, K lowest */
uint64_t snes_ctx_key(const snes_cpu_t *cpu);
/* the same key from the register values, for the interpreter's locals */
static inline uint64_t snes_ctx_pack(uint8_t k, uint8_t dbr, uint16_t d, uint8_t p, uint8_t e) {
    return (uint64_t)k | (uint64_t)dbr << 8 | (uint64_t)d << 16 |
           (uint64_t)((p & SNES_P_M ? 1u : 0u) | (p & SNES_P_X ? 2u : 0u) | (e ? 4u : 0u)) << 32;
}

/* what a ROM byte was read for */
enum {
    SNES_ROM_DATA,  /* the S-CPU's data and vectors */
    SNES_ROM_OPCODE, /* the first byte of an instruction */
    SNES_ROM_FETCH, /* the interpreter's instruction bytes */
    SNES_ROM_DMA,   /* general DMA and HDMA, tables included */
    SNES_ROM_GSU,   /* the SuperFX, code and data */
    SNES_ROM_SA1,   /* the SA-1, code and data */
    SNES_ROM_VRAM   /* the ROM source of a DMA write to the VRAM data port */
};
#ifdef SNES_TRACE
/* Observation sinks, set by a host: every member may stay null.  They live
 * outside the machine, so a restored snapshot keeps them. */
typedef struct {
    void *ctx;
    void (*rom)(void *ctx, uint32_t offset, unsigned kind);
    void (*wram)(void *ctx, uint32_t address, uint8_t value, int write);
    /* cartridge RAM: SRAM, the SuperFX's RAM or the SA-1's BW-RAM, as the
     * S-CPU's bus reaches it */
    void (*cart)(void *ctx, uint32_t offset, unsigned write);
    /* a register in the I/O page or a coprocessor's window */
    void (*io)(void *ctx, uint16_t address, uint8_t value, int write);
    void (*cpu_timing)(void *ctx, uint32_t pc, uint8_t op, int32_t clock,
                       uint16_t a, uint16_t x, uint16_t y, uint16_t sp);
    void (*smp_timing)(void *ctx, int op, int32_t credit);
    /* a transfer about to run: the channel, the A-bus address, the B-bus
     * register ($21xx), the bytes, DMAPx with bit 8 set for an HDMA unit */
    void (*dma)(void *ctx, unsigned channel, uint32_t abus, uint8_t bbus, uint32_t bytes, unsigned mode);
    /* a sound register written by the S-SMP ($F2/$F3): the dated series the
     * sound captures compare */
    void (*dsp_write)(void *ctx, uint8_t reg, uint8_t value);
    /* the display frame boundary, at the wrap to line 0: the frame the DSP
     * rendered is complete in the ring, a host collects it here */
    void (*frame_flip)(void *ctx);
    /* the S-SMP's own execution and A-RAM stores, for the sound-driver
     * discovery: smp_exec forces instruction-at-a-tick stepping */
    void (*smp_exec)(void *ctx, uint16_t pc, uint8_t op);
    void (*smp_store)(void *ctx, uint16_t addr, uint8_t value);
    /* a taken JMP (abs+X): the table's base and the target it chose */
    void (*smp_ind)(void *ctx, uint16_t table, uint16_t target);
} snes_sinks_t;
extern snes_sinks_t snes_sinks;
extern uint8_t snes_access_kind; /* the purpose of the next bus read */
#define SNES_SINK(name, ...) do { if (!snes_quiet && snes_sinks.name) snes_sinks.name(snes_sinks.ctx, __VA_ARGS__); } while (0)
#define SNES_FRAME_FLIP() do { if (!snes_quiet && snes_sinks.frame_flip) snes_sinks.frame_flip(snes_sinks.ctx); } while (0)
#define SNES_ACCESS(kind) (snes_access_kind = (kind))
#else
#define SNES_SINK(name, ...) ((void)0)
#define SNES_ACCESS(kind) ((void)0)
#define SNES_FRAME_FLIP() ((void)0)
#endif

/* Inline cartridge-ROM read for the common plain-map fast path; falls back
 * to the bus for traces, coprocessor overlays and other windows. */
static inline uint8_t snes_bus_read_fast(uint32_t at) {
    const snes_cpu_t *c = &machine.cpu;
    if (__builtin_expect((at & 0x408000u) == 0x8000u, 1) &&
        __builtin_expect(!(machine.sa1.active | machine.sa1_attached | machine.fx_attached |
                           machine.dsp1_attached | machine.sdd1_attached |
                           machine.spc7110_attached | machine.srtc_attached |
                           machine.obc1_attached | machine.cx4_attached |
                           machine.upd_attached | machine.st018_attached), 1)
#ifdef SNES_TRACE
        && (snes_quiet || snes_sinks.rom == NULL)
#endif
        ) {
        const unsigned bank = at >> 16, off = at & 0xFFFF;
        uint32_t fo;
        if (c->exhirom)
            fo = bank >= 0x80 ? (uint32_t)(bank & 0x3F) * 0x10000u + off
                              : 0x400000u + (uint32_t)(bank & 0x3F) * 0x10000u + off;
        else if (c->hirom) fo = (uint32_t)(bank & 0x3F) * 0x10000u + off;
        else fo = (uint32_t)(bank & 0x3F) * 0x8000u + (off & 0x7FFFu);
        if (__builtin_expect(fo < c->rom_bytes, 1))
            return machine.cpu.mdr = c->rom[fo];
    }
    return snes_bus_read(at);
}

/* the harness's trace hooks, for a build with -DSNES_TRACE */
void snes_trace_step(const snes_cpu_t *cpu, uint32_t pc24, uint64_t ctx);
extern FILE *snes_apu_trace_fp;
/* input ports the CPU wrote and the S-SMP has not read yet, one bit each */
extern uint8_t snes_apu_port_unread;
static inline FILE *snes_apu_trace_file(void) {
    if (__builtin_expect(snes_apu_trace_fp == NULL || snes_quiet, 1)) return NULL;
    return snes_apu_trace_fp;
}
FILE *snes_cpu_trace_file(void);
void snes_trace_dyn(const snes_cpu_t *cpu, uint32_t pc24);

/* diagnosis only (snes.c): the log of writes to one WRAM byte, NULL when off */
extern FILE *snes_watch_file;
extern unsigned snes_watch_addr;

/* cumulative cycles actually billed to the S-CPU under compat billing */
extern unsigned long long snes_billed_total;

/* the S-SMP: advance by `cpu_cycles` of the 65816's clock (the fixed
 * master ratio), interpret the SPC700 and tick the timers; the DSP
 * renders into the ring at 32000 Hz.  The IPL boot runs on the CPU's
 * writes through snes_smp_port_write. */
void snes_apu_run(uint32_t cpu_cycles);
void snes_apu_run_master(uint32_t master_clocks);
void snes_apu_compat_run(int32_t clock, int cpu_idle);
unsigned snes_s9x_c6_cycles(uint8_t op);
void snes_s9x_mark_data_read(uint32_t address);
unsigned snes_s9x_slice_fraction(void);
/* run the S-SMP up to the CPU's present cycle: before every port access and
 * at the slice boundaries */
void snes_apu_sync(void);
extern const uint8_t snes_smp_ipl_rom[64];
void snes_smp_ipl_start(void);
void snes_smp_port_write(unsigned n, uint8_t v);
uint8_t snes_sound_exchange(unsigned port, int send, uint8_t value);
extern unsigned snes_sound_sends, snes_sound_polls, snes_sound_matches;
/* the sound API's send side (étape 6): the port dialogue flows through it —
 * the interpreter's io handler today, the translated 65816's direct calls
 * tomorrow — and its decode names the sessions (upload/cmd/poke) without
 * touching machine state.  `snes_smp_sound_stats` reports the session
 * counts (the host's `sound:` summary line).  Defined in the port mode
 * only (SNES_SMP_NATIVE); the faithful never runs it. */
void snes_sound_command(unsigned n, uint8_t v);
void snes_smp_sound_stats(unsigned *upload, unsigned *cmd, unsigned *poke, unsigned *other,
                          unsigned *api_reads);
/* compat: the WIP scanline timers (call at each line's end event, with the
 * post-increment V_Counter as snes9x's .hblank_end sees it) */
void snes_smp_wip_line(unsigned master_clocks, unsigned vc);
/* diagnosis only: per-frame S-SMP throttle counters to stderr when
 * DEEPEEL_SNES_SPC_STATS is set (call at the frame's start) */
void snes_smp_frame_stats(unsigned frame);
/* drain n stereo samples the host (16-bit interleaved), for --wav and
 * audio_hash */
unsigned snes_apu_read(int16_t *dst, unsigned n);

#ifdef __cplusplus
}
#endif
#endif
