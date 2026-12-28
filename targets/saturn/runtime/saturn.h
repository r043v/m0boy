#ifndef M0_SATURN_H
#define M0_SATURN_H

#include <stdalign.h>
#include <stddef.h>
#include <stdint.h>
#include "saturn_scsp_dsp.h"
#include "saturn_scsp_sound.h"

#define SATURN_WRAM_L 0x00200000u
#define SATURN_WRAM_H 0x06000000u
#define SATURN_WRAM_SIZE 0x100000u
#define SATURN_CART_ROM_BASE 0x02000000u
#define SATURN_CART_ROM_SIZE 0x02000000u
#define SATURN_CART_RAM_BASE 0x02400000u
#define SATURN_CART_RAM_SIZE 0x400000u
/* cart_ram_enabled (0: no extension RAM cartridge).  ST-TECH-47 3 and 5: the 32 Mbit one fills the window, ID $5C; the
 * 8 Mbit one has 512 KiB at $22400000 (DRAM0) and 512 KiB at $22600000 (DRAM1), ID $5A. */
#define SATURN_CART_RAM_32M 1
#define SATURN_CART_RAM_8M 2
#define SATURN_CART_DUMMY_BASE 0x05000000u
#define SATURN_CART_DUMMY_SIZE 0x00800000u
#define SATURN_VDP1 0x05c00000u
#define SATURN_VDP1_FB 0x05c80000u
#define SATURN_VDP1_REGS 0x05d00000u
#define SATURN_VDP2 0x05e00000u
#define SATURN_SMPC 0x00100000u
#define SATURN_SCU 0x05fe0000u
#define SATURN_VDP2_REGS 0x05f80000u
#define SATURN_ONCHIP_BASE 0xfffffe00u   /* SH-2 on-chip registers, up to the end of the address space */
#define SATURN_CD_REGS 0x05890000u          /* CD block registers: HIRQ +08, HIRQ mask +0C, CR1..CR4 +18..+24 */
#define SATURN_CD_DATA 0x05818000u          /* CD block data transfer register (32-bit FIFO) */
#define SATURN_CD_DATA16 0x05898000u        /* the same FIFO through the 16-bit window */
#define SATURN_DISC_WINDOW 0x70000000u      /* observation-only addresses: window + user-data byte offset of the disc */
#define SATURN_CD_BUFFER 200u               /* sector buffer blocks of the CD block */
#define SATURN_BIOS_STUB 0x00000000u        /* BIOS stand-in: `rts; nop` answering a call to an unset BIOS pointer */
#define SATURN_BIOS_STUB_SIZE 4u
#define SATURN_BIOS_VECTOR_DEFAULTS 0x00000600u
#define SATURN_BIOS_VECTOR_BYTES 0x200u
#define SATURN_IP 0x06002000u
#define SATURN_IP_ENTRY 0x06002e00u

#define SATURN_HAS_DEVICE_READ 1
#define SATURN_HAS_DIVU_TIMING 1
typedef enum {
    SATURN_FETCH,
    SATURN_READ,
    SATURN_WRITE,
    SATURN_DEVICE_READ,
    SATURN_DEVICE_WRITE
} SaturnAccess;

typedef enum {
    SATURN_RUNNING,
    SATURN_SLEEP,
    SATURN_ILLEGAL,
    SATURN_SLOT_ILLEGAL,
    SATURN_BAD_FETCH,
    SATURN_ADDRESS_ERROR
} SaturnStop;

typedef struct {
    uint32_t r[16], pc, pr, sr, gbr, vbr, mach, macl;
    SaturnStop stop;
    uint32_t fault_pc;
    uint16_t fault_opcode;
    /* Misaligned data access: the bus ignores the low address bits (the access lands on the aligned address) and the
       CPU takes an address error exception (vector 9, VBR + $24) at the instruction boundary, before any interrupt. */
    uint8_t addr_err_pending;
    uint8_t pending_load; /* GPR index plus one, zero when the load pipeline is empty */
    uint32_t addr_err_pc;
} SaturnCpu;


/* SH7604 cache: 4 ways x 64 sets x 16-byte lines, 4 KiB per CPU.  The data array is real storage: the SH-2
 * direct cache windows ($60000000 tag, $80000000/$C0000000 data, $40000000/$A0000000 purge) reach it and
 * NiGHTS uses it as scratch RAM.  tag holds the address bits plus bit 0 as the valid flag. */
typedef struct {
    uint32_t tag[4];     /* (address & (0x7FFFF << 10)) | 1 when valid */
    uint8_t lru;         /* six-bit replacement state, as Saturnus sh7095.inc */
    uint8_t data[4][16]; /* big-endian bus bytes of each 16-byte line */
} SaturnCacheSet;
typedef struct {
    SaturnCacheSet set[64];
} SaturnCache;

/* The state carries one dedicated context per real SH-2 (`SaturnState.sh2`) and `Saturn.sh` points at the one
 * that executes: nothing is swapped to run the slave. */
#define SATURN_HAS_SH2_CORES 1
typedef struct {
    SaturnCpu cpu;
    uint8_t onchip[0x200];
    uint32_t irq_pending;
    uint8_t irq_hold;
    uint8_t irq_pipe;   /* an interrupt was captured by the previous instruction's pipeline for this one */
    uint32_t wdt_acc, frt_acc;
    uint64_t ma_until, mm_until, write_finish;
    SaturnCache cache;
} SaturnSh2;   /* one real SH-2: context, on-chip block, pending on-chip interrupts, timer phases, bus deadlines, cache */

/* One SH7604 DMAC channel while a transfer is running.  The transfer is cycle-steal: the CPU keeps
 * executing and the block moves as the bus clock advances, at the cost of the accesses it performs
 * (Saturnus BusRW: six cycles to read the high work RAM, five to write the VDP2, and so on). */
typedef struct {
    uint32_t sar, dar, tcr;   /* transfer address and count, mirrored to the on-chip registers */
    uint32_t acc;             /* bus cycles accumulated toward the next unit */
    unsigned cost;            /* bus cycles per unit, from the source and destination regions */
    uint16_t chcr;            /* control register, for TE, IE and the address steps */
    uint8_t unit;             /* bytes per unit: 1, 2, 4 or 16 */
    int8_t sstep, dstep;      /* address step per unit, in bytes */
    uint8_t active;
} SaturnDmaChannel;

#define SATURN_CD_SELECTORS 24u
typedef struct {
    uint32_t start, range;
    uint8_t mode, file, channel, submode, coding, submask, coding_mask;
    uint8_t yes, no;
} SaturnCdFilter;

typedef struct {
    uint16_t hirq;                          /* interrupt status; a write of 0 bits clears them */
    uint8_t status;                         /* CD status code (1 = PAUSE, 7 = NO DISC) */
    uint8_t xfer_kind;                      /* 0 idle, 1 sector data, 2 inline buffer (TOC) */
    uint32_t fad, play_end;                 /* current and last frame address played */
    uint32_t buf_fad[SATURN_CD_BUFFER];     /* frame address of each buffered sector */
    SaturnCdFilter filters[SATURN_CD_SELECTORS];
    uint8_t partition_size[SATURN_CD_SELECTORS];
    uint8_t device_filter, xfer_partition;
    uint16_t buf_count, xfer_first, xfer_count;
    uint32_t xfer_pos;                      /* byte position inside the transfer */
    uint8_t xfer_delete;                    /* Get-then-Delete: free the sectors at End Data Transfer */
    uint32_t calc_words;                    /* Calculate Actual Size: result, in words, read back by Get Actual Size */
    uint8_t inline_buf[408];
    uint32_t dir_lba, dir_size;             /* current ISO9660 directory (0 = the root, read on first use) */
    uint64_t dir_cycles;                   /* remaining master cycles for the private directory read */
    unsigned dir_seek_cycles;              /* time before the position report reflects the initial directory seek */
    uint32_t dir_seek_fad;
    uint32_t dir_end_fad;                  /* pickup position on completion */
    uint8_t root_cached;
    uint32_t commands, unhandled, last_unhandled;
    uint8_t seek_reference;                 /* 0: Sega stroke model, 1: Saturnus cdb.cpp timing (movie replay) */
    uint32_t pend_fad, pend_count;          /* sectors a play or a file read still has to put into the buffer (it is full) */
    uint8_t pend_file;                      /* the pending read is a file read: its end raises EFLS */
    uint8_t irq_line;                       /* the CD block interrupt output (HIRQ & HIRQMASK != 0) at the last evaluation */
    uint16_t cmd_words[4];                 /* latched command at the CR4 write */
    unsigned auth_cycles;                  /* reading the disc identifier for authentication */
    unsigned auth_seek_cycles;             /* returning the pickup to track 1 after authentication */
    uint8_t auth_type;
    unsigned startup_cycles;               /* drive spin-up before the TOC becomes available */
    unsigned cmd_cycles;                   /* remaining master cycles before the response */
    unsigned char options;                 /* status low byte high nibble: 8 after Read File, 0 after Play (the oracle keeps it between commands) */
    unsigned spin_wait;                    /* master cycles before the startup seek ends in the PLAY phase and the sector clock starts */
    uint8_t spin;                          /* the pickup is in Saturnus' PLAY phase (also while paused): sector clock keeps ticking, each tick restarts the short periodic report */
    unsigned pace_acc;                     /* master cycles accumulated toward the next paced sector (150 sectors/s at 2x) */
    unsigned seek_cycles;                  /* remaining master cycles before a play delivers its first sector */
    uint32_t log_total;                    /* deepeel DSY "cdlog": executed commands (polls $00/$50/$51 left out) */
    uint16_t log[256][8];                   /* the last 256: CR1..CR4 in, CR1..CR4 out, oldest first */
    uint8_t cmd_partial;                    /* the host has started writing a command (CR1-CR3) and not yet triggered it with CR4 */
    uint8_t results_read;                  /* CR4 was consumed by the host */
    unsigned report_cycles;                /* countdown to the next drive status report */
    unsigned end_detect_cycles;            /* remaining master cycles while a finished stream still reports PLAY before the end is detected */
    unsigned end_pause_cycles;             /* remaining master cycles of the busy pause a play end enters before the pause status and PEND */
    uint8_t end_efls;                      /* the ending stream is a file read: its play-end raises EFLS with PEND */
    uint16_t delayed_hirq;                 /* secondary HIRQ flags scheduled after the base command response */
    unsigned delayed_hirq_cycles;          /* master cycles until delayed_hirq is raised */
} SaturnCd;

// CD block fields added since the exchange layout (SaturnStateDump) was frozen: kept at the end of SaturnState.
typedef struct {
    uint32_t play_start;                   /* ST-162 4.2: first frame of the play range, where a repeat returns */
    uint8_t repeat_max, repeat_count;      /* play mode bits 3-0 (15: for ever) and repeats done, 14 at most */
    uint8_t get_length;                    /* Set Sector Length, fetch side: 0..3 = 2048, 2336, 2340, 2352 bytes */
    uint32_t xfer_index, xfer_base;        /* sector of the transfer under way and the position where it starts */
} SaturnCdExtra;

// The SCU's 32-bit DSP: 256 instruction words, four 64-word data RAM banks, the 48-bit accumulator
// (AC) and product (P) registers, the four ring counters, and the external address registers.  The
// executor lives in saturn_scudsp.c; the model follows Saturnus' scu.inc/scu_dsp_*.cpp.
typedef struct {
    uint32_t prog[256];        /* program RAM (one raw instruction per byte address) */
    uint32_t data[4][64];      /* data RAM: four banks of 64 words */
    uint64_t ac;               /* 48-bit accumulator */
    int64_t p;                 /* 48-bit P (product) register */
    uint32_t rx, ry;           /* X and Y bus registers */
    uint32_t rao, wao;         /* external read/write address, in 32-bit words */
    uint8_t ct[4];             /* 6-bit ring counters, one per data bank */
    uint32_t lop;              /* loop count */
    uint8_t top;               /* loop top (program address) */
    uint8_t pc, ra;            /* program counter and data RAM address port */
    uint8_t execute;           /* the execute bit of the program control port */
    uint8_t paused;            /* pause bit (control port) */
    uint8_t looped;            /* the next instruction repeats through LPS */
    uint32_t next;             /* the prefetched instruction */
    uint8_t jump_pending;      /* a delayed branch is waiting for its slot */
    uint8_t jump_target;       /* the branch destination */
    uint8_t flag_z, flag_s, flag_v, flag_c, flag_end;
    int32_t cycle_acc;         /* clock cycles owed to the DSP (one instruction every two) */
    int32_t t0_until;          /* Saturnus' timer-0 shadow, moved by data transfers */
} SaturnScuDsp;

typedef struct {
    SaturnSh2 sh2[2];           /* 0: the master, 1: the slave: each its registers, on-chip block, pending on-chip interrupts,
                                 * timer phases (wdt_acc, frt_acc), bus deadlines (ma_until, mm_until, write_finish) and cache */
    uint8_t slave_on;          /* SMPC SSHON/SSHOFF */
    uint8_t slave_wait;        /* HLE BIOS: no guest entry installed when SSHON released reset */
    uint8_t in_slave;          /* the slave is the SH-2 that executes (`Saturn.sh` is &sh2[1]) */
    uint8_t master_ici;        /* the slave wrote $01800000: delivered to the master after the slave's step */
    uint32_t scu_timer1_cycles;  /* SCU Timer 1 sub-count (four master clocks per count); placed in the layout's padding hole */
    uint64_t cycles, slave_cycles;   /* master bus clock and the clock the slave has caught up to */
    uint64_t bus_until;              /* shared SH-2 bus: master cycle at which the last access ends */
    uint64_t memory_hash, frame;
    uint32_t ev_n, ev_lost;     /* events (interrupts taken) since the host last drained them: {clock, source, vector, pc} */
    uint32_t ev[64][4];
    uint32_t video_phase;
    uint8_t scu_isource;    /* Saturnus-compat SCU interrupt latch: 1 + the source presented to the master, 0 when none */
    uint8_t sound_req;      /* SCSP Sound Request level, for the SCU DMA start factor 5 edge; in a padding hole */
    uint32_t dma_unsupported;
    SaturnCd cdb;
    uint8_t wram[2 * SATURN_WRAM_SIZE];
    uint8_t sound[0x80000], scsp[0x1000];
    uint8_t vdp1[0x80000], framebuffer[2][0x40000], vdp1_regs[0x20];
    uint8_t vdp1_draw_fb;   /* the framebuffer the VDP1 draws into; the display shows the other one until the next exchange */
    uint8_t vdp2[0x80000], cram[0x1000], vdp2_regs[0x200];
    uint8_t smpc[0x80], scu[0x100], cd[0x40];
    SaturnScuDsp scu_dsp;
    uint8_t smem[4];          /* SMPC battery-backed settings (SETSMEM): the BIOS keeps its language there */
    uint8_t smpc_rtc[7];      /* SETTIME/INTBACK fields, year through seconds */
    uint8_t smpc_time_set;    /* INTBACK OREG0 bit 7 (STE) */
    uint16_t scu_timer0_count, scu_timer1_value;   /* SCU Timer 0 line count and Timer 1 countdown; in a padding hole */
    uint64_t smpc_rtc_next;   /* master cycle of the next virtual second */
    uint8_t vdp1_manual_pending;
    uint8_t vdp1_erase_pending;      /* an automatic erase of the displayed framebuffer is due at the next exchange */
    uint8_t vdp1_erase_rot8;         /* erase window latched at the last framebuffer exchange (Saturnus EraseParams): TVMR 8bpp+rotate, */
    uint8_t vdp1_erase_tvm;          /* TVMR TVM latched for the automatic erase (0..4); in a padding hole */
    uint16_t vdp1_erase_ewlr, vdp1_erase_ewrr;   /* EWLR/EWRR; the fill word is read from EWDR when the erase runs */
    uint8_t vdp_vblank_seen;         /* a VBlank-in edge happened since the last framebuffer exchange */
    /* VDP1 command-list walk (Saturnus DrawingActive/CycleCounter/CurCommandAddr).  Each command costs
     * its 16-cycle fetch plus what its rasteriser spends; the walk advances with the bus clock and
     * raises the Draw End interrupt when it reaches an END command. */
    uint8_t vdp1_drawing;      /* the command list is being walked */
    uint8_t vdp1_gpu;          /* the video device rasterised the list itself: walk for timing only */
    uint8_t scu_timer0_line;   /* Timer 0 matched on this line (T1MD sync mode); in a padding hole */
    int32_t vdp1_credit;       /* master cycles the walk may still spend (Saturnus CycleCounter) */
    uint32_t vdp1_since, vdp1_wait;   /* VDP1 event: cycles since the last walk, cycles from it to the next one */
    uint32_t vdp1_cur;         /* current command address, in bytes */
    uint32_t vdp1_ret;         /* return address for a sublist, or 0xffffffff */
    int32_t vdp1_sys_x, vdp1_sys_y;                                  /* system clipping (inclusive) */
    int32_t vdp1_usr_x0, vdp1_usr_y0, vdp1_usr_x1, vdp1_usr_y1;      /* user clipping window */
    int32_t vdp1_loc_x, vdp1_loc_y;                                  /* local coordinate offset */
    uint64_t smpc_done;       /* master clock at which the running SMPC command publishes its report */
    uint64_t smpc_sf_until;   /* master clock at which the SMPC releases SF */
    uint64_t smpc_last_vb;    /* master clock of the last VBlank edge seen by the SMPC */
    uint64_t smpc_opt_wait;   /* Saturnus JRS.OptWaitUntilTime converted to master cycles */
    uint64_t smpc_opt_read;   /* Saturnus JRS.OptReadTime converted to master cycles */
    SaturnDmaChannel dmac[2];  /* on-chip DMAC channels in flight (the transfer advances with the bus clock) */
    uint8_t master_nmi_pending;   /* SMPC completion raises an edge on the master NMI pin */
    uint8_t smpc_reset_disabled; /* RESENAB / RESDISA, reported by INTBACK OREG0 bit 6 */
    uint8_t intback_status, intback_ports; /* latched request and port modes */
    uint8_t intback_next;     /* an INTBACK reported its status and the peripheral data follows on CONTINUE (IREG0 bit 7) */
    uint8_t intback_no_scan;  /* INTBACK aborted the peripheral scan (SR_NPE wait hit PendingVB or bit 6) */
    uint8_t smpc_dot352;      /* SMPC clock mode: 0 = 320 dots, 1 = 352 dots */
    uint8_t pad3d_enabled, pad3d_axes[4]; /* port 1, X Y R L */
    uint16_t pad[2];   /* host controller state, port 1 and 2: bit0 Up 1 Down 2 Left 3 Right 4 A 5 B 6 C 7 Start 8 X 9 Y 10 Z 11 L 12 R (1 = pressed) */
                       /* pad[1] bit 15 indicates a connected controller. */
    uint16_t intback_latch[2];  /* pad[2] as it stood when the INTBACK command ran: Saturnus samples the ports there
                                   (InputCallback/InputLagged) and publishes the report at the end of the scan */
    uint8_t intback_latch3d, intback_latch_axes[4];
    uint8_t backup[0x10000];
    uint8_t bios_default_vectors[SATURN_BIOS_VECTOR_BYTES];
    uint8_t system_reset_pending;   /* SYSRES reached its completion time; in a padding hole */
    struct {   /* the sound CPU (MC68EC000 at 11.2896 MHz) on the shared 68000 runtime; see saturn_m68k.c */
        uint32_t d[8], a[8], pc, usp;
        uint16_t sr;
        uint8_t on, stopped;       /* on: SNDON given and the CPU runs; stopped: after STOP, waits for an interrupt */
        int64_t budget;            /* 68000 cycles owed (fixed point, 1/1000000) */
        uint32_t sample_acc;       /* 68000 cycles toward the next 44.1 kHz SCSP sample (256) */
        uint32_t timer_div[3];     /* samples toward the next count of timer A, B, C */
        uint32_t slot_pos[32];     /* SCSP slot read position, 1/1024 sample (the CA monitor register) */
        uint32_t slot_on;          /* bit n: slot n is playing (key on) */
    } snd;
    SaturnScspDsp scsp_dsp;       /* SCSP 128-step DSP state and ring buffers */
    SaturnScspSound scsp_snd;     /* SCSP slot EG/FM/noise sound-source state */
    uint32_t irqlog_total[2];     /* interrupts taken since the start, every CPU (deepeel DSY "irqlog" = master, "irqlog68" = sound 68000) */
    uint8_t irqlog[2][256][16];   /* ring: clock u32, interrupted pc u32, vector u16, source u8, cpu u8 (0 master, 2 sound 68000), level u8 */
    uint32_t dmalog_total;       /* SCU DMA transfers started since the start (deepeel DSY "dmalog") */
    uint32_t dmalog[256][4];     /* ring, words LE: source u32, destination u32, byte count u32, address-increment register u32 */
    uint8_t bios[0x40];   // BIOS stand-in: the `rts; nop` stub the system vectors point at (no BIOS image is shipped)
    uint64_t divide_until[2];    /* SH-2 DIVU result availability, in each CPU's clock domain */
    alignas(uint64_t) uint8_t cart_ram[SATURN_CART_RAM_SIZE];
    SaturnCdExtra cdx;
} SaturnState;

/* The exchange layout of the state: the SaturnState of m0boy 8abee05, field for field.  State dumps on disk
 * (the host under SATURN_STATE_DUMP) are written in this layout by saturn_state_dump(), so they stay comparable
 * whatever the live arrangement of the state, and the memory hash addresses its bytes by it.  The 8abee05 layout
 * (8 497 928 bytes) grew once, at its end and in step with the live state: interrupt pipeline, SCSP DSP and sound
 * sources, DIVU deadlines: it is the layout main writes under SATURN_STATE_DUMP. */
typedef struct {
    SaturnCpu cpu;
    uint8_t onchip[0x200];
    uint32_t irq_pending;
    uint8_t irq_hold;
    uint8_t irq_pipe;
    uint32_t wdt_acc, frt_acc;
} SaturnSh2SideDump;   /* what was per SH-2 in that layout */
typedef struct {
    SaturnCpu cpu;
    SaturnSh2SideDump slave;       /* the slave SH-2's context, parked here while the master runs (swapped in to run the slave) */
    uint8_t slave_on;          /* SMPC SSHON/SSHOFF */
    uint8_t slave_wait;        /* HLE BIOS: no guest entry installed when SSHON released reset */
    uint8_t in_slave;          /* the slave's context is currently swapped in */
    uint8_t master_ici;        /* the slave wrote $01800000: delivered to the master after the slave's step */
    uint32_t scu_timer1_cycles;  /* SCU Timer 1 sub-count; in the exchange layout's padding hole */
    uint64_t cycles, slave_cycles;   /* master bus clock and the clock the slave has caught up to */
    uint64_t bus_until;              /* shared SH-2 bus: master cycle at which the last access ends */
    uint64_t ma_until[2];            /* per CPU: outstanding data-read completion seen by the next instruction fetch */
    uint64_t mm_until[2];            /* per CPU: Saturnus multiplier pipeline completion (MULS/MULU/MUL/DMUL) */
    uint64_t write_finish[2];        /* per CPU: completion time of its last bus write (Saturnus write_finish_timestamp) */
    SaturnCache cache[2];            /* master and slave cache tags (indexed by in_slave) */
    uint64_t memory_hash, frame;
    uint32_t ev_n, ev_lost;     /* events (interrupts taken) since the host last drained them: {clock, source, vector, pc} */
    uint32_t ev[64][4];
    uint32_t video_phase;
    uint32_t irq_pending;
    uint8_t scu_isource;    /* Saturnus-compat SCU interrupt latch: 1 + the source presented to the master, 0 when none */
    uint8_t irq_hold;
    uint8_t irq_pipe;       /* an interrupt was captured by the previous instruction's pipeline for this one */
    uint8_t sound_req;      /* SCSP Sound Request level for the SCU DMA start factor 5 edge; in a padding hole */
    uint32_t dma_unsupported;
    uint32_t wdt_acc;   /* cycles toward the next watchdog count */
    uint32_t frt_acc;   /* cycles toward the next free-running-timer tick (clock/8) */
    SaturnCd cdb;
    uint8_t wram[2 * SATURN_WRAM_SIZE];
    uint8_t sound[0x80000], scsp[0x1000];
    uint8_t vdp1[0x80000], framebuffer[2][0x40000], vdp1_regs[0x20];
    uint8_t vdp1_draw_fb;   /* the framebuffer the VDP1 draws into; the display shows the other one until the next exchange */
    uint8_t vdp2[0x80000], cram[0x1000], vdp2_regs[0x200];
    uint8_t smpc[0x80], scu[0x100], cd[0x40];
    SaturnScuDsp scu_dsp;
    uint8_t smem[4];          /* SMPC battery-backed settings (SETSMEM): the BIOS keeps its language there */
    uint8_t smpc_rtc[7];      /* SETTIME/INTBACK fields, year through seconds */
    uint8_t smpc_time_set;    /* INTBACK OREG0 bit 7 (STE) */
    uint16_t scu_timer0_count, scu_timer1_value;   /* SCU Timer 0 line count and Timer 1 countdown; in a padding hole */
    uint64_t smpc_rtc_next;   /* master cycle of the next virtual second */
    uint8_t vdp1_manual_pending;
    uint8_t vdp1_erase_pending;      /* an automatic erase of the displayed framebuffer is due at the next exchange */
    uint8_t vdp1_erase_rot8;         /* erase window latched at the last framebuffer exchange (Saturnus EraseParams): TVMR 8bpp+rotate, */
    uint8_t vdp1_erase_tvm;          /* TVMR TVM latched for the automatic erase (0..4); in a padding hole */
    uint16_t vdp1_erase_ewlr, vdp1_erase_ewrr;   /* EWLR/EWRR; the fill word is read from EWDR when the erase runs */
    uint8_t vdp_vblank_seen;         /* a VBlank-in edge happened since the last framebuffer exchange */
    /* VDP1 command-list walk (Saturnus DrawingActive/CycleCounter/CurCommandAddr).  Each command costs
     * its 16-cycle fetch plus what its rasteriser spends; the walk advances with the bus clock and
     * raises the Draw End interrupt when it reaches an END command. */
    uint8_t vdp1_drawing;      /* the command list is being walked */
    uint8_t vdp1_gpu;          /* the video device rasterised the list itself: walk for timing only */
    uint8_t scu_timer0_line;   /* Timer 0 matched on this line (T1MD sync mode); in a padding hole */
    int32_t vdp1_credit;       /* master cycles the walk may still spend (Saturnus CycleCounter) */
    uint32_t vdp1_since, vdp1_wait;   /* VDP1 event: cycles since the last walk, cycles from it to the next one */
    uint32_t vdp1_cur;         /* current command address, in bytes */
    uint32_t vdp1_ret;         /* return address for a sublist, or 0xffffffff */
    int32_t vdp1_sys_x, vdp1_sys_y;                                  /* system clipping (inclusive) */
    int32_t vdp1_usr_x0, vdp1_usr_y0, vdp1_usr_x1, vdp1_usr_y1;      /* user clipping window */
    int32_t vdp1_loc_x, vdp1_loc_y;                                  /* local coordinate offset */
    uint64_t smpc_done;       /* master clock at which the running SMPC command publishes its report */
    uint64_t smpc_sf_until;   /* master clock at which the SMPC releases SF */
    uint64_t smpc_last_vb;    /* master clock of the last VBlank edge seen by the SMPC */
    uint64_t smpc_opt_wait;   /* Saturnus JRS.OptWaitUntilTime converted to master cycles */
    uint64_t smpc_opt_read;   /* Saturnus JRS.OptReadTime converted to master cycles */
    SaturnDmaChannel dmac[2];  /* on-chip DMAC channels in flight (the transfer advances with the bus clock) */
    uint8_t master_nmi_pending;   /* SMPC completion raises an edge on the master NMI pin */
    uint8_t smpc_reset_disabled; /* RESENAB / RESDISA, reported by INTBACK OREG0 bit 6 */
    uint8_t intback_status, intback_ports; /* latched request and port modes */
    uint8_t intback_next;     /* an INTBACK reported its status and the peripheral data follows on CONTINUE (IREG0 bit 7) */
    uint8_t intback_no_scan;  /* INTBACK aborted the peripheral scan (SR_NPE wait hit PendingVB or bit 6) */
    uint8_t smpc_dot352;      /* SMPC clock mode: 0 = 320 dots, 1 = 352 dots */
    uint8_t pad3d_enabled, pad3d_axes[4]; /* port 1, X Y R L */
    uint16_t pad[2];   /* host controller state, port 1 and 2: bit0 Up 1 Down 2 Left 3 Right 4 A 5 B 6 C 7 Start 8 X 9 Y 10 Z 11 L 12 R (1 = pressed) */
                       /* pad[1] bit 15 indicates a connected controller. */
    uint16_t intback_latch[2];  /* pad[2] as it stood when the INTBACK command ran: Saturnus samples the ports there
                                   (InputCallback/InputLagged) and publishes the report at the end of the scan */
    uint8_t intback_latch3d, intback_latch_axes[4];
    uint8_t backup[0x10000], onchip[0x200];
    uint8_t bios_default_vectors[SATURN_BIOS_VECTOR_BYTES];
    uint8_t system_reset_pending;   /* SYSRES reached its completion time; in a padding hole */
    struct {   /* the sound CPU (MC68EC000 at 11.2896 MHz) on the shared 68000 runtime; see saturn_m68k.c */
        uint32_t d[8], a[8], pc, usp;
        uint16_t sr;
        uint8_t on, stopped;       /* on: SNDON given and the CPU runs; stopped: after STOP, waits for an interrupt */
        int64_t budget;            /* 68000 cycles owed (fixed point, 1/1000000) */
        uint32_t sample_acc;       /* 68000 cycles toward the next 44.1 kHz SCSP sample (256) */
        uint32_t timer_div[3];     /* samples toward the next count of timer A, B, C */
        uint32_t slot_pos[32];     /* SCSP slot read position, 1/1024 sample (the CA monitor register) */
        uint32_t slot_on;          /* bit n: slot n is playing (key on) */
    } snd;
    SaturnScspDsp scsp_dsp;       /* SCSP 128-step DSP state and ring buffers */
    SaturnScspSound scsp_snd;     /* SCSP slot EG/FM/noise sound-source state */
    uint32_t irqlog_total[2];     /* interrupts taken since the start, every CPU (deepeel DSY "irqlog" = master, "irqlog68" = sound 68000) */
    uint8_t irqlog[2][256][16];   /* ring: clock u32, interrupted pc u32, vector u16, source u8, cpu u8 (0 master, 2 sound 68000), level u8 */
    uint32_t dmalog_total;       /* SCU DMA transfers started since the start (deepeel DSY "dmalog") */
    uint32_t dmalog[256][4];     /* ring, words LE: source u32, destination u32, byte count u32, address-increment register u32 */
    uint8_t bios[0x40];   // BIOS stand-in: the `rts; nop` stub the system vectors point at (no BIOS image is shipped)
    uint64_t divide_until[2];    /* SH-2 DIVU result availability, in each CPU's clock domain */
    alignas(uint64_t) uint8_t cart_ram[SATURN_CART_RAM_SIZE];
} SaturnStateDump;
#ifdef __cplusplus   // the recompiler includes this header from C++, where the keyword is spelled without the underscore
static_assert(sizeof(SaturnStateDump) == 8499648, "the exchange layout is main's SaturnState of 21 December 2026: 8 499 648 bytes");
#else
_Static_assert(sizeof(SaturnStateDump) == 8499648, "the exchange layout is main's SaturnState of 21 December 2026: 8 499 648 bytes");
#endif

typedef struct {
    uint32_t track[99];    /* control/ADR in the high byte, FAD in the low 24 bits */
    unsigned count;
    uint32_t lead_out;
    // Separate BIN for MODE2 track 2, or NULL for a shared BIN.
    const uint8_t *mode2_bin;
    size_t mode2_size;
    uint32_t mode2_index;  // INDEX 01 in the backing file, in raw sectors
    struct {               // audio tracks: 2352-byte sectors from the one at `fad`, or NULL
        const uint8_t *raw;
        const uint8_t *map; // its own file (the sectors of a WAVE start after its header), or NULL inside the first BIN
        size_t mapped;     // bytes of that file
        uint32_t fad, sectors;
    } audio[99];
    struct SaturnPack *pack;   // compressed disc (saturn_pack.h), or NULL
} SaturnToc;

typedef enum {
    SATURN_VDP1_READ,
    SATURN_VDP1_WRITE,      /* the CPU array is (about to be) written and takes over */
    SATURN_VDP1_OVERWRITE,  /* bus stores reach the CPU array; the GPU slot is no longer the authority */
    SATURN_VDP1_ERASE,      /* the automatic erase window is about to be filled on the CPU array */
} SaturnVdp1Access;

// Optional processing report declared by the core: VDP command-list walks and frame composition announce
// their progress and host time so a front end can report stalls without knowing the Saturn VDPs.
typedef enum {
    SATURN_PROC_VDP1 = 1,
    SATURN_PROC_VDP2,
} SaturnProcUnit;
typedef enum {
    SATURN_PROC_START = 1,
    SATURN_PROC_BUSY,     // still running at the start of a later frame
    SATURN_PROC_DONE,
    SATURN_PROC_INVALID,
    SATURN_PROC_RESTART,  // a new walk replaced an unfinished one
} SaturnProcPhase;
typedef struct {
    SaturnProcUnit unit;
    SaturnProcPhase phase;
    uint8_t stall;        // the unit blocked across a frame boundary or was restarted/invalidated
    uint32_t command;     // last command address for VDP1
    uint64_t frame, start_frame;
    uint64_t commands, cost, pixels;
    double host_us;       // host time spent inside the unit's processing
    double span_us;       // host time since the walk/start began
} SaturnProcEvent;

typedef struct SaturnHle SaturnHle;

#ifdef SATURN_STATS
#define SATURN_COUNTING(s) ((s)->native_stats)
#else
#define SATURN_COUNTING(s) 0   // no test per instruction in a normal build
#endif

// SMPC control-mode peripheral attachments (ST-169 3.3): one direct device per port or a SEGA Tap (4)
// / SATURN 6P Multitap (6).  The layout is host configuration outside the saved state; a slot kind of 0
// on a direct port keeps the legacy state.pad/state.pad3d path.
enum {
    SATURN_SMPC_SLOT_NONE = 0,
    SATURN_SMPC_SLOT_PAD = 1,
    SATURN_SMPC_SLOT_MOUSE = 2,
    SATURN_SMPC_SLOT_ANALOG = 3,
    SATURN_SMPC_TAP_SEGA = 4,
    SATURN_SMPC_TAP_6P = 6,
};
typedef struct {
    uint8_t kind;       // SATURN_SMPC_SLOT_*
    uint16_t buttons;   // pad: state.pad layout; mouse: bit0 Left,1 Right,2 Middle,3 Start (1 = pushed)
    int16_t dx, dy;     // mouse movement in dots
    uint8_t axes[4];    // analog pad X Y R L
} SaturnSmpcSlot;
typedef struct {
    uint8_t multitap;   // 0 direct, SATURN_SMPC_TAP_SEGA (4 connectors) or SATURN_SMPC_TAP_6P (6)
    SaturnSmpcSlot slot[6];
} SaturnSmpcPort;

typedef struct {
    SaturnState state;
    /* Internal service-level BIOS HLE, owned by the runtime (not part of the saved machine state). */
    SaturnHle *hle;
    SaturnSh2 *sh;   /* the SH-2 that executes: &state.sh2[0] (master) or &state.sh2[1] (slave); state.in_slave says which.
                      Not part of a copy of the machine: saturn_select() again after one, as after a state load. */
    SaturnSmpcPort smpc_port[2], smpc_port_latch[2];   /* host attachments and their INTBACK sample (ST-169 3.3) */

    void (*observe)(void *user, SaturnAccess access, uint32_t addr, uint8_t value);
    // Optional whole-access probe (one call per CPU/DMA bus access, with the value read or written, the pc and the CPU): hardware tracing.
    void (*probe)(void *user, int write, uint32_t addr, unsigned width, uint32_t value, uint32_t pc, int slave);
    void (*copy)(void *user, uint32_t src, uint32_t dst, unsigned width);
    void *user;
    const uint8_t *bios;   /* optional 512 KiB BIOS image (not part of the state: read-only, shared) */
    size_t bios_size;
    const uint8_t *disc;   /* optional mapped disc image (read-only, shared) */
    size_t disc_size;
    const uint8_t *cart_rom;   /* optional data cartridge ROM on A-bus CS0 (read-only, shared) */
    size_t cart_rom_size;
    const SaturnToc *disc_toc;
    unsigned disc_sector, disc_header;
    uint8_t cart_ram_enabled;
    struct {   // CD audio between the pickup and the SCSP, by sector; outside the saved state
        int16_t pcm[4][588 * 2];
        uint8_t head, count, playing;
        uint16_t at;
    } cdda;
    struct { int16_t cd[SATURN_SOUND_BLOCK][2]; unsigned count; } sound_due;   // samples whose time has passed, not rendered yet
    unsigned vdp1_pace;   // percent of its cycles the VDP1 gets (an enhancement the game can see); 0: the console's
    int vdp1_blind;   // the VDP1 counts its time and writes no pixel (a scout, between the pictures it sends)
    // Double interlace drawing, outside the saved state: FBCR DIE|DIL of the last list started into each frame buffer,
    // and the count of frame buffer changes at that time.
    uint8_t vdp1_field[2];
    uint32_t vdp1_changes, vdp1_field_at[2];
    int (*draw_vdp1)(void *user, const uint8_t *vram, unsigned buffer);
    void (*access_vdp1)(void *user, unsigned buffer, SaturnVdp1Access access);
    void (*processing)(void *user, const SaturnProcEvent *event);
    void *processing_user;
    void (*audio)(void *user, int16_t left, int16_t right); // optional stereo PCM sink at the SCSP sample clock
    void (*observe_opcode)(void *user, uint32_t pc, uint16_t opcode);
    int interp_only;
    uint8_t bus_cache;
    unsigned extra_cycles;            // accumulated by the current instruction, added to its cost
    uint8_t dly_adjust;               // DLYIDIF body runs at the pre-FetchIF timestamp
    uint32_t bus_halt;                // SCU DMA holds the CPU bus: clocks still to pass before the SH-2s resume
    uint8_t irq_lag;                  // instructions that still run before the end interrupt of such a transfer reaches the master
    uint64_t native_steps;
    uint8_t native_stats;   // diagnostic counters below (SATURN_NATIVE_STATS, built with -DSATURN_STATS=ON)
    struct {
        uint64_t native_words[2];      // same count as native_steps, split by CPU
        uint64_t native_region[2];     // instructions run in recompiled regions
        uint64_t native_op[2];         // instructions run by native_sequential
        uint64_t interpreted[2];       // instructions decoded by the generic interpreter
        uint64_t region_calls[2];
        uint64_t region_restarts[2];
        uint64_t region_exits[2];
        uint64_t region_stops[2];
        uint64_t guard_misses[2];      // region guard rejected the live bytes (variant)
        uint64_t fallback_no_region[2];
        uint64_t fallback_variant[2];
        uint64_t fallback_chain[2];    // one full step outside chain()/blk_run()
    } run_stats;
    uint8_t *code_seen;   // optional host-owned table, indexed by SH-2 word
    uint8_t trace_valid;   // local to one linked WRAM loop, cleared on stores
    uint64_t wram_stamp;   // counts the work RAM stores of every writer: a recompiled run revalidates its bytes
    uint8_t no_park;      // tests: the slave's FTCSR poll is stepped, never computed
    uint8_t stop_on_fault;   // exploration: an illegal instruction or an odd fetch stops the CPU instead of taking its exception
    struct {
        uint64_t entries, candidates, potential, executed, accepted;
        uint64_t budget, timing, deadline, slave, operands, changed;
        uint64_t park_calls, park_hits, park_laps, park_event, park_shape;
    } trace_stats; /* Host diagnostics, outside the serialized state. */
    struct {
        uint64_t ticks, slices, samples, timers, commands, lists;
        uint64_t cpu_ns, slots_ns, dsp_ns, mix_ns, timer_ns;
    } device_stats;
    unsigned block_cpu;  /* 0: master block entries, 1: slave instruction candidates */
    uint64_t block_first, block_end;  /* exclusive end, zero for no limit */
    void (*block_sample)(uint32_t pc, const uint8_t *code);
    uint8_t in_dmac;   // the on-chip DMAC loop is running: a misaligned transfer halts (DMA address error) instead of raising a CPU exception
    // Deferred device time (play path: no observe/probe, slave off).  `owed` cycles have run on the master but the devices
    // have not been ticked for them; the first device event is `deadline` cycles after the last flush, so a batch never
    // straddles one.  Any access outside the work RAM synchronizes first, so the result equals a tick per instruction.
    uint32_t owed, deadline, last_cycles;   /* last_cycles: cost of the instruction that closes a batch (0 = unknown) */
    uint64_t batched_steps, flushes;
    // Displayed picture = the machine as it stood when the beam entered VBlank (the oracle presents there); the host reads
    // the state after the frame's end, so writes made in VBlank (game preparing the next frame) are undone for the render.
    struct SaturnDisplayView {
        uint8_t collecting, valid;                 // collecting: between VBlank-in and frame end; valid: log complete
        uint8_t regs[0x200];                       // VDP2 registers at VBlank-in
        uint8_t lines[256][0x120];             // active display registers before each HBlank IRQ
        uint32_t count;
        uint32_t offset[1u << 16];                 // vdp2 VRAM offset, or 0x80000 + CRAM offset
        uint8_t old[1u << 16];
    } view;
    // Optional event sink (deepeel's cycle-stamped event log, `desync evdiff`): NULL = off, one test at the rare device events below.
    void (*ev)(void *user, unsigned kind, unsigned cpu, uint32_t pc, uint32_t a, uint32_t b, uint32_t v);
    void *ev_user;
#ifdef SATURN_PORT
    struct {   // the port build (saturn_port.h): outside the serialized state
        int32_t left, quota;           // budget of the running SH-2, its value at the last account
        uint32_t owed;                 // master cycles the devices have not seen
        uint8_t idle, slave_idle, wake, kick, ready, raw;   // wake: a waiting slave was signalled; raw: the access already went through port_*_slow
        uint8_t unknown;                              // an instruction the game writes over holds a form no region has
        uint8_t beam_stale;                           // HCNT, VCNT and TVSTAT are to be computed from video_phase at the next access
        uint64_t quiet;                               // master cycle before which no device has an event; 0: to be computed
        uint32_t cd_ahead;                            // of `owed` and the running slice, what the CD block has already seen
        uintptr_t map[4096];           // by guest megabyte: host address of guest address 0, 0 when not plain memory
        uint8_t code[2u * SATURN_WRAM_SIZE >> 5];   // by 32 bytes of work RAM: translated code is there
        struct { uint64_t due; uint8_t source, live; } dma_end[8];   // SCU DMA ends programmed by NATIVE_SYNC
        uint64_t fallbacks, fb_variant, fb_noregion, fb_unknown, fb_call;
        uint32_t fallback_pc;
        uint8_t strict, strict_failed;
    } port;
#endif
    struct { uint32_t lc, start, idx; } linec;   // video line containing the last tick's phase (a cache, rebuilt by division after a state load)
} Saturn;
#ifdef SATURN_PORT
void saturn_port_sound_missed(uint32_t pc, const uint8_t *code);   // an instruction of the sound 68000 left to the interpreter
void saturn_port_dsp_missed(const uint8_t *code);   // a program of the effect DSP (1 KiB) left to the interpreter
void saturn_port_wide(int dots);   // what the game shows on each side of its screen, where it has edits for it (games/*.edits)
void saturn_port_reset(Saturn *s);   // the state was replaced as a whole
void saturn_port_coverage(const char *path);   // the profile the interpreted addresses are added to
void saturn_port_flush_misses(void);           // write the missing-instruction rows now
#ifdef SATURN_NATIVE_SYNC
void saturn_dma_end_schedule(Saturn *s, unsigned source, uint64_t cycles);
uint64_t saturn_dma_end_next(const Saturn *s);
void saturn_dma_end_process(Saturn *s, uint64_t now);
#endif
#endif

/* VDP1 drawing on a second thread (saturn_vdp.h): before touching a frame buffer, and after a store in the VDP1 memory. */
void saturn_vdp1_wait(const Saturn *s, unsigned buffer);
void saturn_vdp1_own(const Saturn *s, unsigned buffer);   /* wait, then the caller writes the frame buffer */
void saturn_vdp1_stored(const Saturn *s, uint32_t at, uint32_t count);

// event kinds reported through Saturn.ev (the declaration with the meaning of a/b/v is in deepeel's saturn_machine.c)
enum { SAT_EV_IRQ = 0, SAT_EV_DMA, SAT_EV_CDCMD, SAT_EV_EXC };
#define SAT_EV(s, kind, cpu, pc, a, b, v) do { if ((s)->ev) (s)->ev((s)->ev_user, (kind), (cpu), (pc), (a), (b), (v)); } while (0)

typedef enum {
    SATURN_SEQ, SATURN_BRANCH, SATURN_CONDITIONAL, SATURN_CALL,
    SATURN_INDIRECT, SATURN_RETURN, SATURN_TRAP, SATURN_HALT, SATURN_INVALID
} SaturnFlow;

typedef struct {
    SaturnFlow kind;
    uint8_t delay, reg, relative;
    int32_t displacement;
} SaturnInsn;

// The SH-2 keeps the original address for cache tags. Only 27 address
// lines reach the external bus (Saturnus ExtBusRead/ExtBusWrite).
static inline uint32_t saturn_bus_address(uint32_t addr)
{
    return addr < 0x40000000u ? addr & 0x07ffffffu : addr;
}


/* Select the SH-2 that executes: 0 the master, 1 the slave.  Every entry point from the host runs with the master
 * selected; the slave is selected for its catch-up only (slave_catch_up_run, sh2.c). */
static inline void saturn_select(Saturn *s, int side)
{
    s->sh = &s->state.sh2[side ? 1 : 0];
    s->state.in_slave = (uint8_t)(side ? 1 : 0);

}

uint32_t saturn_physical(uint32_t addr);
/* Bus accesses with the runtime's cycle accounting and device side effects (used by HLE services). */
uint32_t saturn_bus_read(Saturn *s, uint32_t addr, unsigned width);
void saturn_bus_write(Saturn *s, uint32_t addr, unsigned width, uint32_t value);
void saturn_reset(Saturn *s, uint32_t pc, uint32_t sp);
int saturn_load(Saturn *s, uint32_t addr, const uint8_t *image, size_t size);
uint8_t saturn_peek(const Saturn *s, uint32_t addr);
void saturn_poke(Saturn *s, uint32_t addr, uint8_t value);
/* `width` (1, 2 or 4) bytes at once, big endian, as that many saturn_peek / saturn_poke: 0 when the region (or the
 * alignment) wants them one at a time. */
int saturn_peek_wide(const Saturn *s, uint32_t addr, unsigned width, uint32_t *value);
int saturn_poke_wide(Saturn *s, uint32_t addr, unsigned width, uint32_t value);
void saturn_poke_ram(Saturn *s, uint8_t *at, unsigned width, uint32_t value);   /* aligned big-endian store into the work RAM */
void saturn_poke_chip32(Saturn *s, unsigned reg, uint32_t value);   /* the same into the current SH-2's on-chip block */
void saturn_cache_invalidate(Saturn *s, uint32_t addr, uint32_t len);
#ifdef SATURN_CODE_PROFILE
void saturn_code_profile(const char *path);   // diagnostic build: the per-instruction code profile of both SH-2
#endif   /* a DMA write reached work RAM */
/* A byte of the state given by its hash address (its offset in the exchange layout, SaturnStateDump): for device
 * registers whose address needs no decoding. */
void saturn_poke_state(Saturn *s, size_t offset, uint8_t value);
/* `out` receives the state in the exchange layout (every field copied; the padding is zero).  Only for dumps. */
void saturn_state_dump(const Saturn *s, SaturnStateDump *out);
/* A scout state: the live state as it is, between two programs of the same engine and the same disc (the native game
 * writes it, the explorer starts from it).  Take it between two saturn_run calls.  Both return 1 on success; a state of
 * another layout or another disc is refused, and the machine keeps its own. */
int saturn_scout_write(Saturn *s, const char *path);
int saturn_scout_read(Saturn *s, const char *path);
#include <stdio.h>
int saturn_scout_load(Saturn *s, FILE *f);   // a scout state, or a state of the explorer (deepeel) built on the same SaturnState
unsigned saturn_scout_head(Saturn *s, uint8_t head[64]);   // settles the machine; the header a scout state has before its SaturnState
void saturn_scout_take(Saturn *s, const SaturnState *in);   // the machine goes on from `in`
// Show the picture as it stood at VBlank-in: undo the VBlank VRAM/CRAM writes in place, render, then put them back.
void saturn_display_begin(Saturn *s);
void saturn_display_end(Saturn *s);
SaturnInsn saturn_decode(uint16_t op);
unsigned saturn_op_flags(unsigned op);   // the interpreter's folded per-opcode flags, for m0recomp
int saturn_op_uses_bus(unsigned op);     // whether a sequential opcode may reach the bus
// Per-operation timing profile (docs/cpu/SH2.md): extra states beyond the base one, and the
// states a branch step owes including its delay slot.
unsigned saturn_sh2_profile(void);
unsigned saturn_sh2_extra_cycles(uint16_t op);
unsigned saturn_sh2_branch_states(uint16_t op, int taken);
enum { SATURN_IRQ_COUNT = 13, SATURN_IRQ_WDT = 13, SATURN_IRQ_DMAC0 = 14, SATURN_IRQ_DMAC1 = 15, SATURN_IRQ_FRT_ICI = 16, SATURN_IRQ_FRT_OCI = 17, SATURN_IRQ_FRT_OVI = 18, SATURN_IRQ_EXT0 = 19, SATURN_IRQ_SPRITE = 20, SATURN_IRQ_NMI = 21, SATURN_IRQ_SLAVE_VBLANK = 22, SATURN_IRQ_SLAVE_HBLANK = 23, SATURN_IRQ_DIVU = 24 };   /* 22, 23: IRL6 and IRL2 of the slave SH-2 */   /* 20: SCU sprite draw end (IST bit 13, vector $4D, level 2) */   /* 13: SH-2 watchdog interval interrupt (on-chip, not an SCU source) */
int saturn_irq_ready(const Saturn *s);
int saturn_step(Saturn *s);
/* Up to `max_steps` instructions, or until the frame counter reaches
 * `until_frame`: the same state as that many saturn_step calls, with the wait
 * loops that poll work RAM spent at once.  Returns the instructions run; fewer
 * than asked with the frame not reached means the CPU stopped. */
uint32_t saturn_run(Saturn *s, uint32_t max_steps, uint64_t until_frame);
#ifdef SATURN_PORT
int saturn_copy_block(Saturn *s, uint32_t dst, uint32_t src, uint32_t count);
void saturn_port_ram_changed(Saturn *s, uint32_t offset, uint32_t bytes);   /* a device wrote the work RAM */
#endif
uint32_t saturn_next_event(const Saturn *s);   /* cycles to the next device event */
/* Render the sound samples due.  Before changing what they read (SCSP registers, sound RAM), before reading what they
 * write, and before the state is copied. */
void saturn_sound_render(Saturn *s);
static inline void saturn_sound_settle(Saturn *s) { if (s->sound_due.count) saturn_sound_render(s); }
void saturn_flush(Saturn *s);   /* tick the devices for the cycles still owed (call before reading device time or the state) */
void saturn_ici(Saturn *s, int to_slave);   /* FRT input capture of the master (0, written at $01800000) / slave (1, written at $01000000) */
int saturn_step_branch(Saturn *s, int alternate);
const char *saturn_stop_name(SaturnStop stop);

#endif
