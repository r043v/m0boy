/* Neo Geo Pocket machine: the bus, the TLCS-900H's internal I/O (timers,
 * interrupt controller, micro-DMA, RTC, serial), the cartridge windows with
 * their flash-write behaviour, and the frame loop.  The register semantics
 * follow the model the NGP emulation lineage settled on (the NeoPop family,
 * cross-checked against the TMP95C061 datasheet notes the Ngpcraft project
 * collected): 515 ticks a line, 198 lines a frame, the V-INT raised when
 * line 152 is entered. */
#ifndef M0_TL
#define M0_TL
#endif
#include "ngp.h"
#include "ngp_trace.h"
#include <stdlib.h>
#include <string.h>

M0_TL ngp_t machine;
int ngp_native_off;

/* the reset values the modelled I/O page registers hold (the values the
 * BIOS's power-on code and the power-on state leave; unmodelled registers
 * read zero) */
static const uint8_t system_memory[0x100] = {
    [0x20] = 0x80, [0x22] = 0x01, [0x23] = 0x90, [0x24] = 0x03, [0x25] = 0xB0,
    [0x26] = 0x90, [0x27] = 0x62, [0x28] = 0x05, [0x29] = 0x00,
    [0x70] = 0x02, [0x71] = 0x32, [0xB8] = 0xAA, [0xB9] = 0xAA,
};

/* ---- flash saves ----------------------------------------------------------- */

static void flash_mark(uint32_t addr) {
    const uint32_t block = addr >> 13;
    if (block < NGP_FLASH_BLOCKS) machine.flash_dirty[block >> 5] |= 1u << (block & 31);
}

/* one more of a BCD byte; true when it passed `last` and restarted at `first` */
static int bcd_next(uint8_t *v, uint8_t first, uint8_t last) {
    if (*v >= last) { *v = first; return 1; }
    *v = (uint8_t)(*v + ((*v & 0x0F) == 9 ? 7 : 1));
    return 0;
}

/* The clock runs on emulated time, so that a replay reads the same dates.  rtc_latch: year, month, day, hour,
 * minute, second, weekday (0 = Sunday), all BCD. */
void ngp_rtc_sync(void) {
    static const uint8_t days[13] = { 0x31, 0x31, 0x28, 0x31, 0x30, 0x31, 0x30, 0x31, 0x31, 0x30, 0x31, 0x30, 0x31 };
    uint8_t *t = machine.rtc_latch;
    while (machine.cyc - machine.rtc_cyc >= NGP_RTC_SECOND) {
        machine.rtc_cyc += NGP_RTC_SECOND;
        if (!bcd_next(&t[5], 0, 0x59) || !bcd_next(&t[4], 0, 0x59) || !bcd_next(&t[3], 0, 0x23)) continue;
        t[6] = (uint8_t)(t[6] >= 6 ? 0 : t[6] + 1);
        const unsigned month = (t[1] >> 4) * 10u + (t[1] & 15u), year = (t[0] >> 4) * 10u + (t[0] & 15u);
        uint8_t last = days[month < 13 ? month : 0];
        if (month == 2 && !(year & 3)) last = 0x29;
        if (bcd_next(&t[2], 1, last) && bcd_next(&t[1], 1, 0x12)) bcd_next(&t[0], 0, 0x99);
    }
}

/* a cartridge-window address as the offset into the rom image */
static uint32_t flash_offset(uint32_t addr) {
    if (addr >= 0x200000 && addr < 0x400000) return addr - 0x200000;
    if (addr >= 0x800000 && addr < 0xA00000) return addr - 0x800000 + 0x200000;
    return 0xFFFFFFFFu;
}

/* A cartridge holds one flash chip of 4, 8 or 16 Mbit, or two for 32 Mbit: 64 KiB
 * blocks, the last 64 KiB split 32 + 8 + 8 + 16 (top boot). */
#define FLASH_CHIP 0x200000u
/* flash_status: any bit set sends every cartridge read the slow way */
enum { FLASH_STATUS_READ = 1, FLASH_ID_MODE = 2 /* chip 1: 4 */ };

static uint32_t flash_chip_bytes(unsigned chip) {
    const uint32_t base = chip * FLASH_CHIP;
    if (machine.rom_size <= base) return 0;
    const uint32_t left = machine.rom_size - base;
    return left <= 0x80000u ? 0x80000u : left <= 0x100000u ? 0x100000u : FLASH_CHIP;
}

int ngp_flash_erase_block(unsigned chip, unsigned number) {
    static const uint32_t top[5] = { 0, 0x8000, 0xA000, 0xC000, 0x10000 };
    const uint32_t bytes = flash_chip_bytes(chip);
    if (!bytes) return 0;
    const unsigned whole = bytes / 0x10000u - 1u;
    uint32_t off, len;
    if (number < whole) { off = number * 0x10000u; len = 0x10000u; }
    else if (number - whole < 4) {
        off = whole * 0x10000u + top[number - whole];
        len = top[number - whole + 1] - top[number - whole];
    } else return 0;
    off += chip * FLASH_CHIP;
    for (uint32_t i = 0; i < len && off + i < machine.rom_size; i++) {
        machine.rom[off + i] = 0xFF;
        flash_mark(off + i);
    }
    return 1;
}

/* the erase command names a block by any address inside it */
static void flash_erase_at(uint32_t off) {
    const unsigned chip = off / FLASH_CHIP;
    const uint32_t bytes = flash_chip_bytes(chip), at = off % FLASH_CHIP;
    if (at >= bytes) return;
    const unsigned whole = bytes / 0x10000u - 1u;
    const uint32_t top = at - whole * 0x10000u;
    ngp_flash_erase_block(chip, at < whole * 0x10000u ? at / 0x10000u
                          : whole + (top < 0x8000 ? 0 : top < 0xA000 ? 1 : top < 0xC000 ? 2 : 3));
}

uint32_t ngp_flash_bytes(void) {
    uint32_t i, bytes = sizeof machine.flash_dirty;
    for (i = 0; i < machine.flash_blocks; i++)
        if (machine.flash_dirty[i >> 5] & (1u << (i & 31))) bytes += 8 + NGP_FLASH_BLOCK;
    return bytes;
}

/* is this the size of a save ngp_flash_io wrote (any number of blocks)? */
int ngp_flash_size_ok(uint32_t bytes) {
    const uint32_t head = sizeof machine.flash_dirty, record = 8 + NGP_FLASH_BLOCK;
    return bytes >= head && !((bytes - head) % record) && (bytes - head) / record <= NGP_FLASH_BLOCKS;
}

void ngp_flash_io(void *ctx,
                   void (*put)(void *ctx, const void *data, uint32_t n),
                   int (*get)(void *ctx, void *data, uint32_t n)) {
    uint32_t i;
    if (get) {
        get(ctx, machine.flash_dirty, sizeof machine.flash_dirty);
        for (i = 0; i < NGP_FLASH_BLOCKS; i++)
            if ((machine.flash_dirty[i >> 5] & (1u << (i & 31))) && i * NGP_FLASH_BLOCK < machine.rom_size) {
                uint32_t header[2];
                uint8_t block[NGP_FLASH_BLOCK];
                if (!get(ctx, header, sizeof header) || header[1] != NGP_FLASH_BLOCK ||
                    !get(ctx, block, NGP_FLASH_BLOCK) || header[0] >= machine.rom_size)
                    return;   /* truncated or foreign: stop before writing out of the image */
                const uint32_t left = machine.rom_size - header[0];
                memcpy(machine.rom + header[0], block, left < NGP_FLASH_BLOCK ? left : NGP_FLASH_BLOCK);
            }
    } else {
        put(ctx, machine.flash_dirty, sizeof machine.flash_dirty);
        for (i = 0; i < machine.flash_blocks; i++)
            if (machine.flash_dirty[i >> 5] & (1u << (i & 31))) {
                const uint32_t header[2] = { i * NGP_FLASH_BLOCK, NGP_FLASH_BLOCK };
                put(ctx, header, sizeof header);
                put(ctx, machine.rom + i * NGP_FLASH_BLOCK, NGP_FLASH_BLOCK);
            }
    }
}

/* ---- interrupt controller -------------------------------------------------- */

uint32_t ngp_irq_count, ngp_vint_count;
static void interrupt_frame(unsigned index);
void ngp_interrupt(unsigned index, uint8_t level) {
    ngp_irq_count++;
    if (index == NGP_INT_VBLANK) ngp_vint_count++;
    /* the entry: PC pushed, SR pushed, the mask raised to the level, and
     * the vector taken from the RAM table (the BIOS chains every interrupt
     * through it); ~13 cycles per the TLCS-900H spec */
    machine.cyc += 13;
    interrupt_frame(index);
    machine.cpu.sr = (uint16_t)((machine.cpu.sr & 0x8FFF) | (((level < 7 ? level + 1 : 7) & 7) << 12));
    machine.cpu.halted = 0;
}

/* PC and SR pushed, PC taken from the RAM table */
static void interrupt_frame(unsigned index) {
    uint32_t sp = machine.cpu.gpr[3];
    sp -= 4;
    machine.ram[(sp - 0x4000) & (NGP_RAM_BYTES - 1)] = (uint8_t)machine.cpu.pc;
    machine.ram[(sp - 0x4000 + 1) & (NGP_RAM_BYTES - 1)] = (uint8_t)(machine.cpu.pc >> 8);
    machine.ram[(sp - 0x4000 + 2) & (NGP_RAM_BYTES - 1)] = (uint8_t)(machine.cpu.pc >> 16);
    machine.ram[(sp - 0x4000 + 3) & (NGP_RAM_BYTES - 1)] = 0;
    sp -= 2;
    machine.ram[(sp - 0x4000) & (NGP_RAM_BYTES - 1)] = (uint8_t)machine.cpu.sr;
    machine.ram[(sp - 0x4000 + 1) & (NGP_RAM_BYTES - 1)] = (uint8_t)(machine.cpu.sr >> 8);
    machine.cpu.gpr[3] = sp;
    {
        const uint32_t v = NGP_IRQ_TABLE - 0x4000 + index * 4;
        machine.cpu.pc = machine.ram[v] | ((uint32_t)machine.ram[v + 1] << 8) |
                         ((uint32_t)machine.ram[v + 2] << 16);
    }
}

/* SWI 3..6: not maskable, the interrupt mask is left alone */
void ngp_swi(unsigned index) {
    interrupt_frame(index);
}

void ngp_set_int(unsigned index, int set) {
    if (index < 24) machine.int_pending[index] = (uint8_t)(set != 0);
    ngp_check_pending();
}

/* the sources in the datasheet's own priority order (ties: lowest index):
 * the vector table slot, the priority register (0x70 + reg) and its nibble */
static const struct { uint8_t index, reg, nibble; } sources[] = {
    { NGP_INT_VBLANK, 0x1, 0 }, { NGP_INT_Z80, 0x1, 1 },
    { NGP_INT_TIMER0, 0x3, 0 }, { NGP_INT_TIMER1, 0x3, 1 },
    { NGP_INT_TIMER2, 0x4, 0 }, { NGP_INT_TIMER3, 0x4, 1 },
    { NGP_INT_RX0, 0x7, 0 },    { NGP_INT_TX0, 0x7, 1 },
    { NGP_INT_DMA0, 0x9, 0 },   { NGP_INT_DMA1, 0x9, 1 },
    { NGP_INT_DMA2, 0xA, 0 },   { NGP_INT_DMA3, 0xA, 1 },
};

/* A micro-DMA request is a level 6 one: the CPU grants it unless its mask is 7
 * (DI, or an interrupt routine of level 6), and keeps it until then.  The
 * latch is bit 7 of the channel's DMAxV, which holds five bits. */
#define DMA_REQUEST 0x80u

static void dma_update(unsigned channel);

static int dma_requested(void) {
    uint32_t v;
    memcpy(&v, machine.hdma_vector, sizeof v);
    return (v & 0x80808080u) != 0;
}

static void dma_service(void) {
    for (unsigned i = 0; i < 4; i++)
        if ((machine.hdma_vector[i] & DMA_REQUEST) && ((machine.cpu.sr >> 12) & 7) != 7) {
            machine.hdma_vector[i] &= (uint8_t)~DMA_REQUEST;
            dma_update(i);
        }
}

void ngp_check_pending(void) {
    static M0_TL struct { uint64_t pending[3], prio; unsigned mask; } quiet;
    _Static_assert(sizeof machine.int_prio >= sizeof quiet.prio, "int_prio");
    uint8_t mask;
    unsigned i;
    /* HALT ends on an accepted interrupt, so a halted CPU still scans; a faulted one stays stopped */
    if (machine.cpu.fault) return;
    if (dma_requested()) dma_service();
    {   /* nearly always nothing is pending: three words say so */
        uint64_t any[3];
        _Static_assert(sizeof machine.int_pending == sizeof any, "int_pending");
        memcpy(any, machine.int_pending, sizeof any);
        if (!(any[0] | any[1] | any[2])) return;
        mask = (uint8_t)((machine.cpu.sr >> 12) & 7);
        /* A source can stay pending, masked or disabled, for a whole game: when
         * the last scan found nothing to take and its inputs are unchanged,
         * neither will this one.  Compared by value, so any writer (a loaded
         * state too) is seen. */
        uint64_t prio;
        memcpy(&prio, machine.int_prio, sizeof prio);
        if (!((any[0] ^ quiet.pending[0]) | (any[1] ^ quiet.pending[1]) | (any[2] ^ quiet.pending[2]) |
              (prio ^ quiet.prio) | (uint64_t)(mask ^ quiet.mask)))
            return;
        memcpy(quiet.pending, any, sizeof any);
        quiet.prio = prio;
        quiet.mask = mask;
    }
    for (i = 0; i < sizeof sources / sizeof *sources; i++) {
        const uint8_t raw = (uint8_t)((machine.int_prio[sources[i].reg] >> (sources[i].nibble * 4)) & 7);
        /* levels 0 and 7 are disabled; a level is taken when it is at least
         * the mask (SR IFF; DI is 7), which the entry raises to level+1 */
        if (machine.int_pending[sources[i].index] && raw && raw != 7 && mask <= raw) {
            machine.int_pending[sources[i].index] = 0;
            quiet.mask = 0xff;   /* something was taken: scan again */
            ngp_interrupt(sources[i].index, raw);
            return;
        }
    }
}

/* ---- micro-DMA -------------------------------------------------------------- */

/* A transfer takes 8 states (12 for four bytes), 2 more for each address on the 8-bit cartridge bus or unaligned;
 * a state is two CPU clocks. */
static uint32_t dma_side_ticks(uint32_t addr, unsigned size) {
    addr &= 0xFFFFFF;
    const int cartridge = (addr >= 0x200000 && addr < 0x400000) || (addr >= 0x800000 && addr < 0xA00000);
    return cartridge || (size && (addr & 1)) ? 4u : 0u;
}

static void dma_update(unsigned channel) {
    const uint8_t mode = (uint8_t)((machine.dma_m[channel] & 0x1C) >> 2);
    const uint8_t size = (uint8_t)(machine.dma_m[channel] & 3);
#ifdef NGP_TRACE
    const unsigned width = size == 0 ? 1u : size == 1 ? 2u : 4u;
    if (mode == 2 || mode == 3) ngp_trace_dma(machine.dma_s[channel], width);   /* the source walks: the bytes the hardware read */
#endif
    machine.dma_stall += (size >= 2 ? 24u : 16u) +
        (mode > 4 ? 0u : dma_side_ticks(machine.dma_s[channel], size) + dma_side_ticks(machine.dma_d[channel], size));
    switch (mode) {
        case 0: /* destination INC, I/O to memory */
            if (size == 0) { ngp_write(machine.dma_d[channel], ngp_read(machine.dma_s[channel])); machine.dma_d[channel] += 1; }
            else if (size == 1) { ngp_write16(machine.dma_d[channel], ngp_read16(machine.dma_s[channel])); machine.dma_d[channel] += 2; }
            else { ngp_write32(machine.dma_d[channel], ngp_read32(machine.dma_s[channel])); machine.dma_d[channel] += 4; }
            break;
        case 1: /* destination DEC */
            if (size == 0) { ngp_write(machine.dma_d[channel], ngp_read(machine.dma_s[channel])); machine.dma_d[channel] -= 1; }
            else if (size == 1) { ngp_write16(machine.dma_d[channel], ngp_read16(machine.dma_s[channel])); machine.dma_d[channel] -= 2; }
            else { ngp_write32(machine.dma_d[channel], ngp_read32(machine.dma_s[channel])); machine.dma_d[channel] -= 4; }
            break;
        case 2: /* source INC, memory to I/O */
            if (size == 0) { ngp_write(machine.dma_d[channel], ngp_read(machine.dma_s[channel])); machine.dma_s[channel] += 1; }
            else if (size == 1) { ngp_write16(machine.dma_d[channel], ngp_read16(machine.dma_s[channel])); machine.dma_s[channel] += 2; }
            else { ngp_write32(machine.dma_d[channel], ngp_read32(machine.dma_s[channel])); machine.dma_s[channel] += 4; }
            break;
        case 3: /* source DEC */
            if (size == 0) { ngp_write(machine.dma_d[channel], ngp_read(machine.dma_s[channel])); machine.dma_s[channel] -= 1; }
            else if (size == 1) { ngp_write16(machine.dma_d[channel], ngp_read16(machine.dma_s[channel])); machine.dma_s[channel] -= 2; }
            else { ngp_write32(machine.dma_d[channel], ngp_read32(machine.dma_s[channel])); machine.dma_s[channel] -= 4; }
            break;
        case 4: /* fixed addresses */
            if (size == 0) ngp_write(machine.dma_d[channel], ngp_read(machine.dma_s[channel]));
            else if (size == 1) ngp_write16(machine.dma_d[channel], ngp_read16(machine.dma_s[channel]));
            else ngp_write32(machine.dma_d[channel], ngp_read32(machine.dma_s[channel]));
            break;
        case 5: /* count only */
            machine.dma_s[channel]++;
            break;
    }
    machine.dma_c[channel]--;
    if (!machine.dma_c[channel]) {
        machine.hdma_vector[channel] = 0;
        ngp_set_int(NGP_INT_DMA0 + channel, 1);   /* at the level INTETC gives it */
    }
}

/* a hardware IRQ source fires: it either starts a micro-DMA channel whose
 * start vector names it (the vector numbers are the hardware IRQ numbers:
 * 0x0B V-INT, 0x0C Z80, 0x10-0x13 timers, 0x18/0x19 serial), or raises the
 * software interrupt; the transfer waits for the CPU to grant it */
void ngp_test_int_hdma(unsigned index, uint8_t vector) {
    unsigned i;
    for (i = 0; i < 4; i++)
        if ((machine.hdma_vector[i] & ~DMA_REQUEST) == vector) {
            machine.hdma_vector[i] |= DMA_REQUEST;
            dma_service();
            return;
        }
    ngp_set_int(index, 1);
}

/* ---- timers ----------------------------------------------------------------- */

/* CPU clocks (6.144 MHz) per count: phi T1 is 48 kHz, T4 12 kHz, T16 3 kHz, T256 187.5 Hz */
#define TIMER_T1_RATE  128
#define TIMER_T4_RATE  (4 * TIMER_T1_RATE)
#define TIMER_T16_RATE (16 * TIMER_T1_RATE)
#define TIMER_T256_RATE (256 * TIMER_T1_RATE)

/* counts to a match: TREG=0 matches when the 8-bit counter overflows */
static inline unsigned timer_period(unsigned t) {
    return machine.timer_threshold[t] ? machine.timer_threshold[t] : 256u;
}

/* T01MOD/T23MOD bits 7-6: two 8-bit timers, one 16-bit, PPG or PWM */
enum { PAIR_8BIT, PAIR_16BIT, PAIR_PPG, PAIR_PWM };
static inline unsigned pair_mode(unsigned t) { return (unsigned)(t < 2 ? machine.t01mod : machine.t23mod) >> 6; }

static void timer_match(unsigned t) {
    if (t == 3) ngp_z80_irq();
    ngp_test_int_hdma(NGP_INT_TIMER0 + t, (uint8_t)(0x10 + t));
}

/* The pair of timer `lo` (0 or 2) in one of its joint modes: the counter is timer_tick[lo].  16-bit: TREG of the pair,
 * interrupt of the high timer.  PPG: the low timer counts to TREG high (its period), with its own interrupt at TREG
 * low on the way.  PWM: the low timer wraps at 2^n - 1 and matches TREG low; the high timer stays an 8-bit one. */
static void timer_pair(unsigned lo) {
    static const uint32_t rate[4] = { 0, TIMER_T1_RATE, TIMER_T4_RATE, TIMER_T16_RATE };
    const unsigned mod = lo ? machine.t23mod : machine.t01mod, mode = mod >> 6, source = mod & 3;
    uint32_t counts = 0;
    if (source) {
        counts = machine.timer_clock[lo] / rate[source];
        machine.timer_clock[lo] %= rate[source];
    } else if (!lo && machine.h_int) {
        counts = 1;
        machine.timer_clock[0] = 0;
        machine.h_int = 0;
    }
    if (!(machine.trun & 1u << lo) || (mode == PAIR_16BIT && !(machine.trun & 2u << lo)) || !counts) return;
    const uint32_t before = machine.timer_tick[lo];
    uint32_t now = before + counts, period;
    if (mode == PAIR_16BIT) {
        period = (uint32_t)machine.timer_threshold[lo + 1] << 8 | machine.timer_threshold[lo];
        if (!period) period = 0x10000u;
    } else if (mode == PAIR_PPG) period = timer_period(lo + 1);
    else period = (1u << ((mod >> 4 & 3) ? 5 + (mod >> 4 & 3) : 8)) - 1u;
    const unsigned duty = timer_period(lo);
    const int matched = mode != PAIR_16BIT && before < duty && now >= duty;
    const int wrapped = now >= period;
    if (wrapped) now %= period;
    machine.timer_tick[lo] = (uint16_t)now;
    if (matched) {
        if (lo) machine.timer2_tick = 1;
        else machine.timer0_tick = 1;
        timer_match(lo);
    }
    if (wrapped && mode != PAIR_PWM) timer_match(lo + 1);
}

static __attribute__((noinline)) void timers_012(uint32_t ticks) {
    /* timer 0 */
    machine.timer0_tick = 0;
    machine.timer_clock[0] += ticks;
    const unsigned mode01 = pair_mode(0);
    if (mode01) timer_pair(0);
    else if (machine.trun & 0x01) {
        switch (machine.t01mod & 3) {
            case 0: /* H-INT trigger */
                if (machine.h_int) { machine.timer_tick[0]++; machine.timer_clock[0] = 0; machine.h_int = 0; }
                break;
            case 1:
                while (machine.timer_clock[0] >= TIMER_T1_RATE) { machine.timer_tick[0]++; machine.timer_clock[0] -= TIMER_T1_RATE; }
                break;
            case 2:
                while (machine.timer_clock[0] >= TIMER_T4_RATE) { machine.timer_tick[0]++; machine.timer_clock[0] -= TIMER_T4_RATE; }
                break;
            case 3:
                while (machine.timer_clock[0] >= TIMER_T16_RATE) { machine.timer_tick[0]++; machine.timer_clock[0] -= TIMER_T16_RATE; }
                break;
        }
        if (machine.timer_tick[0] >= timer_period(0)) {
            machine.timer_tick[0] = 0;
            machine.timer0_tick = 1;
            ngp_test_int_hdma(NGP_INT_TIMER0, 0x10);
        }
    }
    /* timer 1 */
    machine.timer_clock[1] += ticks;
    if (machine.trun & 0x02 && mode01 != PAIR_16BIT && mode01 != PAIR_PPG) {
        switch ((machine.t01mod >> 2) & 3) {
            case 0:
                if (machine.timer0_tick) { machine.timer_tick[1]++; machine.timer_clock[1] = 0; }
                break;
            case 1:
                while (machine.timer_clock[1] >= TIMER_T1_RATE) { machine.timer_tick[1]++; machine.timer_clock[1] -= TIMER_T1_RATE; }
                break;
            case 2:
                while (machine.timer_clock[1] >= TIMER_T16_RATE) { machine.timer_tick[1]++; machine.timer_clock[1] -= TIMER_T16_RATE; }
                break;
            case 3:
                while (machine.timer_clock[1] >= TIMER_T256_RATE) { machine.timer_tick[1]++; machine.timer_clock[1] -= TIMER_T256_RATE; }
                break;
        }
        if (machine.timer_tick[1] >= timer_period(1)) {
            machine.timer_tick[1] = 0;
            ngp_test_int_hdma(NGP_INT_TIMER1, 0x11);
        }
    }
    /* timer 2 */
    machine.timer2_tick = 0;
    machine.timer_clock[2] += ticks;
    if (pair_mode(2)) timer_pair(2);
    else if (machine.trun & 0x04) {
        switch (machine.t23mod & 3) {
            case 0: break;
            case 1:
                while (machine.timer_clock[2] >= TIMER_T1_RATE) { machine.timer_tick[2]++; machine.timer_clock[2] -= TIMER_T1_RATE; }
                break;
            case 2:
                while (machine.timer_clock[2] >= TIMER_T4_RATE) { machine.timer_tick[2]++; machine.timer_clock[2] -= TIMER_T4_RATE; }
                break;
            case 3:
                while (machine.timer_clock[2] >= TIMER_T16_RATE) { machine.timer_tick[2]++; machine.timer_clock[2] -= TIMER_T16_RATE; }
                break;
        }
        if (machine.timer_tick[2] >= timer_period(2)) {
            machine.timer_tick[2] = 0;
            machine.timer2_tick = 1;
            ngp_test_int_hdma(NGP_INT_TIMER2, 0x12);
        }
    }
}

static inline void timer_3(uint32_t ticks) {
    /* timer 3: the threshold also IRQs the sound Z80 */
    const unsigned mode23 = pair_mode(2);
    if (mode23 != PAIR_16BIT && mode23 != PAIR_PPG) {
        switch ((machine.t23mod >> 2) & 3) {
            case 0:
                if (machine.timer2_tick) { machine.timer_tick[3]++; machine.timer_clock[3] = 0; }
                break;
            case 1:
                while (machine.timer_clock[3] >= TIMER_T1_RATE) { machine.timer_tick[3]++; machine.timer_clock[3] -= TIMER_T1_RATE; }
                break;
            case 2:
                while (machine.timer_clock[3] >= TIMER_T16_RATE) { machine.timer_tick[3]++; machine.timer_clock[3] -= TIMER_T16_RATE; }
                break;
            case 3:
                while (machine.timer_clock[3] >= TIMER_T256_RATE) { machine.timer_tick[3]++; machine.timer_clock[3] -= TIMER_T256_RATE; }
                break;
        }
        if (machine.timer_tick[3] >= timer_period(3)) {
            machine.timer_tick[3] = 0;
            ngp_z80_irq();
            ngp_test_int_hdma(NGP_INT_TIMER3, 0x13);
        }
    }
}

void ngp_tick(uint32_t ticks) {
    ticks += machine.dma_stall;
    machine.dma_stall = 0;
    machine.cyc += ticks;
    machine.timer_hint += ticks;
    while (machine.timer_hint >= NGP_LINE_TICKS) {
        machine.timer_hint -= NGP_LINE_TICKS;
        machine.h_int = (uint8_t)ngp_gfx_line();
        if (machine.v_int) return; /* the frame boundary: stop here */
    }
    if (__builtin_expect(machine.trun & 0x07, 0)) {
        timers_012(ticks);
    } else {   /* games mostly run timer 3 alone (the sound tick) or nothing */
        machine.timer0_tick = machine.timer2_tick = 0;
        machine.timer_clock[0] += ticks;
        machine.timer_clock[1] += ticks;
        machine.timer_clock[2] += ticks;
    }
    machine.timer_clock[3] += ticks;
    if (machine.trun & 0x08) timer_3(ticks);
    /* the T6W28 runs at half the CPU clock: one of its ticks per two */
    machine.psg_runtime += (int32_t)ticks;   /* run when someone looks (ngp_psg_sync) */
    ngp_z80_run(ticks);
    ngp_check_pending();
}

/* ---- the I/O page (0x00-0xFF) ------------------------------------------------ */

static uint8_t io_read(uint32_t addr) {
    switch (addr) {
        case 0x20: return machine.trun;
        case 0x21: return 0;                    /* unused: the modelled timers read zero */
        case 0x22: return machine.timer_threshold[0];
        case 0x23: return machine.timer_threshold[1];
        case 0x24: return machine.t01mod;
        case 0x25: return machine.tffcr;
        case 0x26: return machine.timer_threshold[2];
        case 0x27: return machine.timer_threshold[3];
        case 0x28: return machine.t23mod;
        case 0x29: return machine.trdc;
        case 0x50: return machine.serial_buf;
        case 0x70: case 0x72: case 0x75: case 0x76: case 0x78: case 0x79: case 0x7A:
            return machine.int_prio[addr - 0x70];
        case 0x71:
            return (uint8_t)((machine.int_pending[NGP_INT_VBLANK] ? 0x08 : 0) |
                             (machine.int_pending[NGP_INT_Z80] ? 0x80 : 0));
        case 0x73:
            return (uint8_t)((machine.int_pending[NGP_INT_TIMER0] ? 0x08 : 0) |
                             (machine.int_pending[NGP_INT_TIMER1] ? 0x80 : 0));
        case 0x74:
            return (uint8_t)((machine.int_pending[NGP_INT_TIMER2] ? 0x08 : 0) |
                             (machine.int_pending[NGP_INT_TIMER3] ? 0x80 : 0));
        case 0x77:
            return (uint8_t)((machine.int_pending[NGP_INT_RX0] ? 0x08 : 0) |
                             (machine.int_pending[NGP_INT_TX0] ? 0x80 : 0));
        case 0x7C: case 0x7D: case 0x7E: case 0x7F: return machine.hdma_vector[addr - 0x7C] & 0x1F;
        case 0x91: case 0x92: case 0x93: case 0x94:
        case 0x95: case 0x96: case 0x97: return machine.rtc_latch[addr - 0x91];
        case 0xA0: return ngp_psg_read_right();
        case 0xA1: return ngp_psg_read_left();
        case 0xBC: return machine.comm_byte;
        default: return 0;
    }
}

static void io_write(uint32_t addr, uint8_t v) {
    switch (addr) {
        case 0x20:
            machine.trun = v;
            if (!(v & 0x01)) machine.timer_tick[0] = 0;
            if (!(v & 0x02)) machine.timer_tick[1] = 0;
            if (!(v & 0x04)) machine.timer_tick[2] = 0;
            if (!(v & 0x08)) machine.timer_tick[3] = 0;
            return;
        case 0x22: machine.timer_threshold[0] = v; return;
        case 0x23: machine.timer_threshold[1] = v; return;
        case 0x24: machine.t01mod = v; return;
        case 0x25: machine.tffcr = v & 0x33; return;
        case 0x26: machine.timer_threshold[2] = v; return;
        case 0x27: machine.timer_threshold[3] = v; return;
        case 0x28: machine.t23mod = v; return;
        case 0x29: machine.trdc = v & 3; return;
        case 0x50: machine.serial_buf = v; return;
        case 0x6F: return; /* watchdog: the write is accepted, nothing happens */
        case 0x70: case 0x71: case 0x72: case 0x73: case 0x74:
        case 0x75: case 0x76: case 0x77: case 0x78: case 0x79: case 0x7A:
            machine.int_prio[addr - 0x70] = v;
            /* a cleared enable nibble clears the source's pending latch */
            if (addr == 0x71) {
                if (!(v & 0x08)) machine.int_pending[NGP_INT_VBLANK] = 0;
                if (!(v & 0x80)) machine.int_pending[NGP_INT_Z80] = 0;
            } else if (addr == 0x73) {
                if (!(v & 0x08)) machine.int_pending[NGP_INT_TIMER0] = 0;
                if (!(v & 0x80)) machine.int_pending[NGP_INT_TIMER1] = 0;
            } else if (addr == 0x74) {
                if (!(v & 0x08)) machine.int_pending[NGP_INT_TIMER2] = 0;
                if (!(v & 0x80)) machine.int_pending[NGP_INT_TIMER3] = 0;
            } else if (addr == 0x77) {
                if (!(v & 0x08)) machine.int_pending[NGP_INT_RX0] = 0;
                if (!(v & 0x80)) machine.int_pending[NGP_INT_TX0] = 0;
            }
            ngp_check_pending();
            return;
        case 0x7C: machine.hdma_vector[0] = v & 0x1F; return;
        case 0x7D: machine.hdma_vector[1] = v & 0x1F; return;
        case 0x7E: machine.hdma_vector[2] = v & 0x1F; return;
        case 0x7F: machine.hdma_vector[3] = v & 0x1F; return;
        case 0xA0: if (machine.chip_enabled) ngp_psg_write_right(v); return;
        case 0xA1: if (machine.chip_enabled) ngp_psg_write_left(v); return;
        case 0xA2: ngp_dac_write_left(v); return;
        case 0xA3: ngp_dac_write_right(v); return;
        case 0xB2: machine.comm_status = v & 1; return;
        case 0xB8:
            if (v == 0x55) machine.chip_enabled = 1;
            else if (v == 0xAA) { machine.chip_enabled = 0; ngp_psg_reset(); }
            return;
        case 0xB9:
            if (v == 0x55) machine.z80_enabled = 1;
            else if (v == 0xAA) { machine.z80_enabled = 0; ngp_z80_reset(); }
            return;
        case 0xBA: ngp_z80_nmi(); return;
        case 0xBC: machine.comm_byte = v; return;
        default: return;
    }
}

/* ---- the bus ---------------------------------------------------------------- */

/* the read without the flash status latch's side effect: the explorers and
 * the state tools peek, the CPU reads */
uint8_t ngp_peek(uint32_t addr) {
    uint32_t off;
    addr &= 0xFFFFFF;
    if (addr < 0x100) return io_read(addr);
    if (addr >= 0x4000 && addr < 0x8000) return machine.ram[addr - 0x4000];
    if (addr >= 0x8000 && addr < 0xC000) return ngp_gfx_read(addr);
    off = flash_offset(addr);
    if (off != 0xFFFFFFFFu) return off < machine.rom_size ? machine.rom[off] : 0;
    if ((addr & 0xFF0000) == 0xFF0000) return machine.bios[addr & 0xFFFF];
    return 0;
}

/* The chip in identification mode answers, instead of its contents, the maker (Toshiba) and the code of its size. */
static uint8_t flash_id_byte(uint32_t off) {
    const uint32_t bytes = flash_chip_bytes(off / FLASH_CHIP);
    switch (off & 3) {
        case 0: return 0x98;
        case 1: return bytes == 0x80000u ? 0xAB : bytes == 0x100000u ? 0x2C : 0x2F;
        default: return 0;                      /* no block is protected */
    }
}

uint8_t ngp_read(uint32_t addr) {
    uint32_t off;
    addr &= 0xFFFFFF;
    if (addr < 0x100) return io_read(addr);
    if (addr >= 0x4000 && addr < 0x8000) {
        /* the joypad latch: the CPU read of $6F82 returns the pad (up, down,
         * left, right, A, B, option, power), like the reference lineage's
         * memory map; the game's own mirror writes still land in the RAM */
        if (addr == 0x6F82) return machine.buttons;
        return machine.ram[addr - 0x4000];
    }
    if (addr >= 0x8000 && addr < 0xC000) return ngp_gfx_read(addr);
    off = flash_offset(addr);
    if (off != 0xFFFFFFFFu) {
        if ((machine.flash_status & FLASH_STATUS_READ) && (off & 0xFF0000) == 0x20000) {
            machine.flash_status &= (uint8_t)~FLASH_STATUS_READ;
            if (addr == 0x220000 || addr == 0x230000) return 0xFF;
        }
        if (off < machine.rom_size && (machine.flash_status & FLASH_ID_MODE << off / FLASH_CHIP))
            return flash_id_byte(off);
        return off < machine.rom_size ? machine.rom[off] : 0;
    }
    if ((addr & 0xFF0000) == 0xFF0000) return machine.bios[addr & 0xFFFF];
    return 0;
}

void ngp_write(uint32_t addr, uint8_t v) {
    uint32_t off;
    addr &= 0xFFFFFF;
    if (addr < 0x100) { io_write(addr, v); return; }
    if (addr >= 0x4000 && addr < 0x8000) {
        machine.ram[addr - 0x4000] = v;
#ifdef NGP_Z80_NATIVE
        if (addr >= 0x7000) z80_ram_invalidate();
#endif
        return;
    }
    if (addr >= 0x8000 && addr < 0xC000) { ngp_gfx_write(addr, v); return; }
    off = flash_offset(addr);
    if (off != 0xFFFFFFFFu) {
        if (!machine.flash_unlocked) {
            /* the cartridge's parallel flash: the unlock sequence AA@5555,
             * 55@2AAA selects a command (reset F0, identify 90, erase 80 then
             * AA/55 and 30 at the sector or 10 for the chip, program A0 then
             * one data byte).  Every other
             * write is a command cycle and must not land in the ROM image:
             * treating 0x80 or 0x30 as data corrupted the sector the game was
             * polling, so its erase loop never saw 0xFF. */
            enum { FLASH_IDLE = 0, FLASH_UNLOCK1, FLASH_UNLOCK2,
                   FLASH_ERASE_SETUP, FLASH_ERASE_UNLOCK1, FLASH_ERASE_UNLOCK2,
                   FLASH_PROGRAM };
            const uint32_t at = off % FLASH_CHIP;  /* each chip decodes its own */
            switch (machine.flash_command) {
                case FLASH_UNLOCK1:
                    machine.flash_command = (at == 0x2AAA && v == 0x55) ? FLASH_UNLOCK2 : FLASH_IDLE;
                    return;
                case FLASH_UNLOCK2:
                    if (v == 0xF0) machine.flash_status &= (uint8_t)~(FLASH_ID_MODE << off / FLASH_CHIP);
                    if (v == 0x80) machine.flash_command = FLASH_ERASE_SETUP;
                    else if (v == 0xA0) machine.flash_command = FLASH_PROGRAM;
                    else machine.flash_command = FLASH_IDLE;
                    if (v == 0x90) machine.flash_status |= FLASH_ID_MODE << off / FLASH_CHIP;
                    return;
                case FLASH_ERASE_SETUP:
                    machine.flash_command = (at == 0x5555 && v == 0xAA) ? FLASH_ERASE_UNLOCK1 : FLASH_IDLE;
                    return;
                case FLASH_ERASE_UNLOCK1:
                    machine.flash_command = (at == 0x2AAA && v == 0x55) ? FLASH_ERASE_UNLOCK2 : FLASH_IDLE;
                    return;
                case FLASH_ERASE_UNLOCK2: {
                    machine.flash_command = FLASH_IDLE;
                    if (v == 0x30) flash_erase_at(off);
                    else if (v == 0x10 && at == 0x5555)
                        for (unsigned n = 0; ngp_flash_erase_block(off / FLASH_CHIP, n); n++) {}
                    return;
                }
                case FLASH_PROGRAM:
                    machine.flash_command = FLASH_IDLE;
                    /* programming only clears bits */
                    if (off < machine.rom_size) { machine.rom[off] &= v; flash_mark(off); }
                    return;
                default:
                    /* F0, alone or after the unlock, makes the chip memory again */
                    if (v == 0xF0) { machine.flash_status &= (uint8_t)~(FLASH_ID_MODE << off / FLASH_CHIP); return; }
                    if (at == 0x5555 && v == 0xAA) { machine.flash_command = FLASH_UNLOCK1; return; }
                    if (off == 0x20000 || off == 0x30000) { machine.flash_status |= FLASH_STATUS_READ; return; }
                    return; /* protected or stray command: ignored */
            }
        }
        if (off < machine.rom_size) { machine.rom[off] = v; flash_mark(off); }
        return;
    }
    /* the BIOS is ROM */
}

uint16_t ngp_read16(uint32_t addr) {
    return (uint16_t)(ngp_read(addr) | (ngp_read(addr + 1) << 8));
}

void ngp_write16(uint32_t addr, uint16_t v) {
    ngp_write(addr, (uint8_t)v);
    ngp_write(addr + 1, (uint8_t)(v >> 8));
}

uint32_t ngp_read32(uint32_t addr) {
    return ngp_read16(addr) | ((uint32_t)ngp_read16(addr + 2) << 16);
}

void ngp_write32(uint32_t addr, uint32_t v) {
    ngp_write16(addr, (uint16_t)v);
    ngp_write16(addr + 2, (uint16_t)(v >> 16));
}

/* ---- cartridge ---------------------------------------------------------------- */

int ngp_load_rom(const uint8_t *data, uint32_t bytes) {
    if (bytes > NGP_ROM_MAX) return 0;
    machine.rom = (uint8_t *)data;
    machine.rom_size = bytes;
    machine.flash_blocks = (bytes + NGP_FLASH_BLOCK - 1) / NGP_FLASH_BLOCK;
    if (machine.flash_blocks > NGP_FLASH_BLOCKS) machine.flash_blocks = NGP_FLASH_BLOCKS;
    return 1;
}

/* ---- translated regions --------------------------------------------------------- */

#if defined(NGP_NATIVE) && !defined(NGP_TRACE)
M0_TL ngp_rt_t ngp_rt;

/* would ngp_check_pending take something now? */
static int irq_takeable(void) {
    uint64_t any[3];
    const unsigned mask = (machine.cpu.sr >> 12) & 7;
    if (mask != 7 && dma_requested()) return 1;
    memcpy(any, machine.int_pending, sizeof any);
    if (!(any[0] | any[1] | any[2])) return 0;
    for (unsigned i = 0; i < sizeof sources / sizeof *sources; i++) {
        const unsigned raw = (machine.int_prio[sources[i].reg] >> (sources[i].nibble * 4)) & 7;
        if (machine.int_pending[sources[i].index] && raw && raw != 7 && mask <= raw) return 1;
    }
    return 0;
}

/* the ticks to the next count of timer `t` */
static void count_due(unsigned t, uint32_t rate, uint32_t *due) {
    if (rate) {
        const uint32_t clock = machine.timer_clock[t];
        if (clock >= rate) *due = 0;
        else if (rate - clock < *due) *due = rate - clock;
    }
}

/* one 8-bit timer: its threshold already reached, or its next count */
static void timer_due(unsigned t, uint32_t rate, uint32_t *due) {
    if (machine.timer_tick[t] >= timer_period(t)) *due = 0;
    else count_due(t, rate, due);
}

/* ticks until ngp_tick does more than count: the next line, the next timer
 * step; 0: the next instruction must be ticked for real */
static uint32_t hard_due(void) {
    if (irq_takeable() || machine.dma_stall || machine.timer_hint >= NGP_LINE_TICKS) return 0;
    uint32_t due = NGP_LINE_TICKS - machine.timer_hint;
    const unsigned trun = machine.trun;
    const unsigned mode01 = pair_mode(0), mode23 = pair_mode(2);
    if (trun & 0x01) {
        static const uint32_t rate[4] = { 0, TIMER_T1_RATE, TIMER_T4_RATE, TIMER_T16_RATE };
        if (!(machine.t01mod & 3) && machine.h_int) return 0;
        if (mode01) count_due(0, rate[machine.t01mod & 3], &due);
        else timer_due(0, rate[machine.t01mod & 3], &due);
    }
    if (trun & 0x02 && mode01 != PAIR_16BIT && mode01 != PAIR_PPG) {
        static const uint32_t rate[4] = { 0, TIMER_T1_RATE, TIMER_T16_RATE, TIMER_T256_RATE };
        timer_due(1, rate[(machine.t01mod >> 2) & 3], &due);
    }
    if (trun & 0x04) {
        static const uint32_t rate[4] = { 0, TIMER_T1_RATE, TIMER_T4_RATE, TIMER_T16_RATE };
        if (mode23) count_due(2, rate[machine.t23mod & 3], &due);
        else timer_due(2, rate[machine.t23mod & 3], &due);
    }
    if (trun & 0x08 && mode23 != PAIR_16BIT && mode23 != PAIR_PPG) {
        static const uint32_t rate[4] = { 0, TIMER_T1_RATE, TIMER_T16_RATE, TIMER_T256_RATE };
        timer_due(3, rate[(machine.t23mod >> 2) & 3], &due);
    }
    return due;
}

/* the countdown from the machine's present state */
static void set_limit(void) {
    uint32_t lim = ngp_rt.hard;
    if (machine.z80_enabled) {   /* it runs as soon as it is owed a tick */
        const int32_t z = 1 - machine.z80_runtime;
        if (z < 0) lim = 0;
        else if ((uint32_t)z < lim) lim = (uint32_t)z;
    }
    ngp_rt.left = ngp_rt.lim = (int32_t)lim;
}

/* What the sound Z80 sees of `ticks` of machine time: its own debt and the
 * sound chip's.  The clocks and timers it cannot read are owed. */
static void sound_time(uint32_t ticks) {
    ngp_rt.owed += ticks;
    machine.psg_runtime += (int32_t)ticks;
    ngp_z80_run(ticks);
}

/* ticks on which only the counters and the sound Z80 move */
static void flush(uint32_t ticks) {
    if (ticks) sound_time(ticks);
    const uint32_t owed = ngp_rt.owed;
    if (!owed) return;
    ngp_rt.owed = 0;
    machine.cyc += owed;
    machine.timer_hint += owed;
    machine.timer0_tick = machine.timer2_tick = 0;
    for (unsigned t = 0; t < 4; t++) machine.timer_clock[t] += owed;
}

static void rebase(void) {
    ngp_rt.hard = hard_due();
    set_limit();
}

void ngp_rt_begin(void) {
    ngp_rt.steps = 0;
    ngp_rt.stop = ngp_rt.idle = 0;
    rebase();
}

void ngp_rt_end(void) {
    flush((uint32_t)(ngp_rt.lim - ngp_rt.left));
    ngp_rt.lim = ngp_rt.left;
}

int ngp_rt_event(int32_t left, uint32_t ticks, uint32_t next) {
    const uint32_t acc = (uint32_t)(ngp_rt.lim - left);
    const uint32_t sp = machine.cpu.gpr[3];
    if (acc < ngp_rt.hard) {          /* only the sound Z80 is due */
        sound_time(acc);
        ngp_check_pending();
        ngp_rt.hard -= acc;
        /* another source is left to take, or a transfer to bill: at the next instruction */
        if (irq_takeable() || machine.dma_stall) ngp_rt.hard = 0;
        set_limit();
    } else {                          /* this instruction's own tick */
        flush(acc - ticks);
        ngp_tick(ticks);
        rebase();
    }
    ngp_rt.stop |= machine.v_int | machine.cpu.halted;
    return ngp_rt.stop || machine.cpu.pc != next || machine.cpu.gpr[3] != sp;
}

int ngp_rt_slow(int32_t left) {
    flush((uint32_t)(ngp_rt.lim - left));
    ngp_tick((uint32_t)ngp_step());
    rebase();
    ngp_rt.stop |= machine.v_int | machine.cpu.halted | machine.flash_status;
    return ngp_rt.stop;
}

static int idle_candidate(uint32_t head);

int ngp_rt_idle(uint32_t head, int8_t *cache) {
    if (*cache < 0) *cache = (int8_t)idle_candidate(head);
    return *cache;
}
#endif

/* ---- idle loops ---------------------------------------------------------------- */

/* While a wait is being skipped, the CPU state the current instruction left:
 * it is only copied back when something is about to look at it. */
static M0_TL const ngp_cpu_t *idle_cpu;

void ngp_idle_wake(void) {
    if (idle_cpu) { machine.cpu = *idle_cpu; idle_cpu = 0; }
}

#ifndef NGP_TRACE   /* the tracer wants every instruction */
/* A game waits for its interrupt in a few instructions that only read RAM:
 * CP (flag),n / JR back, or LD, AND, CP, JR.  Once a lap has left the CPU as
 * it found it, the next laps do the same until something else moves, so only
 * the clocks and the sound Z80 advance, instruction by instruction, up to the
 * next line or timer step; an interrupt or a write to a polled byte (the Z80
 * or a micro-DMA) ends the wait where it happens. */
enum { IDLE_MAX = 4, IDLE_FRAME_STEPS = 4000000 };

typedef struct {
    unsigned n, watches;
    uint32_t pc[IDLE_MAX];
    struct { uint16_t at, bytes; } watch[IDLE_MAX];   /* offsets in machine.ram */
} idle_t;

/* Is the code at head a loop of read-only instructions closed by a JR? */
static int idle_scan(uint32_t head, idle_t *l) {
    uint32_t p = head;
    l->n = l->watches = 0;
    while (l->n < IDLE_MAX) {
        const uint8_t a = ngp_read(p);
        const unsigned size = (a >> 4) - 0xCu;   /* C byte, D word, E long */
        l->pc[l->n++] = p;
        if ((a & 0xF0) == 0x60)                   /* JR cc,d8 */
            return p + 2 + (uint32_t)(int8_t)ngp_read(p + 1) == head;
        if (size > 2) return 0;
        if ((a & 0x0F) == 1 || (a & 0x0F) == 2) { /* (abs16) or (abs24) source */
            const unsigned abs = (a & 0x0F) + 1u;
            const uint32_t addr = ngp_read(p + 1) | ((uint32_t)ngp_read(p + 2) << 8) |
                                  (abs == 3 ? (uint32_t)ngp_read(p + 3) << 16 : 0);
            const uint8_t op = ngp_read(p + 1 + abs);
            p += 2 + abs;
            if (op == 0x3F && size < 2) p += 1u << size;             /* CP (mem),n */
            else if (!((op >= 0x20 && op <= 0x27) ||                 /* LD R,(mem) */
                       (op >= 0xF0 && (op <= 0xF7 || size < 2))))    /* CP either way */
                return 0;
            if (addr < 0x4000 || addr + (1u << size) > 0x8000) return 0;   /* work RAM only */
            l->watch[l->watches].at = (uint16_t)(addr - 0x4000);
            l->watch[l->watches++].bytes = (uint16_t)(1u << size);
        } else if (a & 0x08) {                    /* a register operand */
            const uint8_t op = ngp_read(p + 1);
            if (op == 0xCC || op == 0xCE || op == 0xCF) p += 2 + (1u << size);   /* AND OR CP r,n */
            else if (op >= 0xD8 && op <= 0xDF && size < 2) p += 2;               /* CP r,#3 */
            else return 0;
        } else return 0;
    }
    return 0;
}

#ifdef NGP_NATIVE
static int idle_candidate(uint32_t head) {
    idle_t l;
    return head >= 0x200000 && idle_scan(head, &l);
}
#endif

static void idle_read(const idle_t *l, uint32_t *v) {
    for (unsigned i = 0; i < l->watches; i++) {
        v[i] = 0;
        memcpy(&v[i], machine.ram + l->watch[i].at, l->watch[i].bytes);
    }
}

static int idle_moved(const idle_t *l, const uint32_t *seen) {
    for (unsigned i = 0; i < l->watches; i++)
        if (memcmp(&seen[i], machine.ram + l->watch[i].at, l->watch[i].bytes)) return 1;
    return 0;
}

static __attribute__((noinline)) void idle_loop(uint32_t head, uint32_t *steps) {
    static M0_TL uint32_t rejected;
    idle_t l;
    ngp_cpu_t before, after[IDLE_MAX];
    uint32_t cy[IDLE_MAX], seen[IDLE_MAX];
    unsigned k;
    if (head == rejected || head < 0x200000) return;   /* cartridge code only */
    if (!idle_scan(head, &l)) { rejected = head; return; }
    before = machine.cpu;
    idle_read(&l, seen);
    for (k = 0; k < l.n; k++) {                        /* one lap for real */
        if (machine.cpu.pc != l.pc[k]) return;
        cy[k] = (uint32_t)ngp_step();
        after[k] = machine.cpu;
        ngp_tick(cy[k]);
        machine.executed++;
        ++*steps;
        if (machine.v_int || idle_moved(&l, seen)) return;
    }
    if (memcmp(&machine.cpu, &before, sizeof before)) return;

    const uint8_t trun = machine.trun, mod = machine.t23mod;
    if (trun & 0x07 || mod >> 6) return;               /* timers 0-2 and joint modes: not modelled here */
    uint32_t room = NGP_LINE_TICKS - machine.timer_hint;
    if (trun & 0x08) {
        static const uint32_t rate[4] = { 0, TIMER_T1_RATE, TIMER_T16_RATE, TIMER_T256_RATE };
        const uint32_t r = rate[(mod >> 2) & 3];
        if (machine.timer_threshold[3] && machine.timer_tick[3] >= machine.timer_threshold[3]) return;
        if (r) {
            if (machine.timer_clock[3] >= r) return;
            if (r - machine.timer_clock[3] < room) room = r - machine.timer_clock[3];
        }
    }
    for (k = 0; cy[k] < room && *steps < IDLE_FRAME_STEPS;) {
        const uint32_t c = cy[k];
        const unsigned at = k;
        k = k + 1 == l.n ? 0 : k + 1;
        room -= c;
        machine.cyc += c;
        machine.timer_hint += c;
        for (unsigned t = 0; t < 4; t++) machine.timer_clock[t] += c;
        machine.psg_runtime += (int32_t)c;
        machine.executed++;
        ++*steps;
        if (machine.z80_runtime + (int32_t)c <= 0) {
            machine.z80_runtime += (int32_t)c;
            continue;
        }
        idle_cpu = &after[at];                         /* the Z80 may interrupt here */
        ngp_z80_run(c);
        if (idle_cpu) {                                /* it did not: memory is all it can move */
            if (!idle_moved(&l, seen)) continue;
            ngp_idle_wake();
            return;
        }
        ngp_check_pending();
        if (machine.cpu.pc != after[at].pc || machine.trun != trun || machine.t23mod != mod ||
            idle_moved(&l, seen))
            return;
    }
    idle_cpu = 0;
    machine.cpu = after[k ? k - 1 : l.n - 1];
}
#endif

/* ---- the frame ---------------------------------------------------------------- */

unsigned ngp_run_frame(void) {
    uint32_t steps = 0;
    machine.frames++;
    machine.v_int = 0;
    while (!machine.v_int) {
        if (machine.cpu.halted) {
            /* HALT waits for the next line; the ticks raise the IRQs and an
             * accepted interrupt clears the halt */
            ngp_tick(NGP_LINE_TICKS);
            machine.executed++;
            continue;
        }
#if defined(NGP_NATIVE) && !defined(NGP_TRACE)
        /* the translated regions first: they tick themselves */
        if (!ngp_native_off && !machine.flash_status) {
            ngp_gen_run();
            if (ngp_rt.steps) {
                machine.executed += ngp_rt.steps;
                steps += ngp_rt.steps;
                if (ngp_rt.idle && !machine.v_int && !machine.cpu.halted)
                    idle_loop(machine.cpu.pc, &steps);
                if (steps > 4000000u) { machine.cpu.fault = 2; break; }
                continue;
            }
        }
#endif
        const uint32_t from = machine.cpu.pc;
        ngp_tick((uint32_t)ngp_step());
        machine.executed++;
#ifndef NGP_TRACE
        if (from - machine.cpu.pc - 1u < 16u && !machine.v_int && !machine.cpu.halted)
            idle_loop(machine.cpu.pc, &steps);
#endif
        /* a stuck frame: the interpreter never yields (a live lock the
         * model does not reach normally) — mark and bail so the harness
         * still reports */
        if (++steps > 4000000u) {
            machine.cpu.fault = 2;
            break;
        }
    }
    ngp_psg_sync();
    return machine.gfx.raster_line;
}

/* ---- reset --------------------------------------------------------------------- */

/* the BIOS workspace the power-on code would have filled: the header the
 * game is handed (startPC, catalog, name), the default vectors, the power
 * registers.  The synthesised BIOS never runs its power-on code, so the
 * machine writes the same bytes itself. */
static void bios_workspace(void) {
    const uint8_t *h = machine.rom;
    uint32_t i;
    if (machine.rom_size >= 0x30) {
        machine.ram[0x6C00 - 0x4000] = h[0x1C];
        machine.ram[0x6C01 - 0x4000] = h[0x1D];
        machine.ram[0x6C02 - 0x4000] = h[0x1E];
        machine.ram[0x6C03 - 0x4000] = h[0x1F];
        machine.ram[0x6C04 - 0x4000] = h[0x20];
        machine.ram[0x6C05 - 0x4000] = h[0x21];
        machine.ram[0x6C06 - 0x4000] = h[0x22];
        machine.ram[0x6E82 - 0x4000] = h[0x20];
        machine.ram[0x6E83 - 0x4000] = h[0x21];
        machine.ram[0x6E84 - 0x4000] = h[0x22];
        for (i = 0; i < 12; i++) machine.ram[0x6C08 - 0x4000 + i] = h[0x24 + i];
    }
    machine.ram[0x6C55 - 0x4000] = 0x01;                        /* commercial */
    /* 0x6C58 is the flash card type the BIOS learnt by probing the chip
     * (measured ladder: 1 = 4 Mbit, 2 = 8 Mbit, 3 = 16 Mbit, 0 = none).
     * The save syscalls read it first, and the colour-aware carts read it
     * too.  0x6C59 is the CS1 development slot: 0 on a production console. */
    machine.ram[0x6C58 - 0x4000] = machine.rom_size <= 0x080000 ? 1
                                 : machine.rom_size <= 0x100000 ? 2 : 3;
    machine.ram[0x6C59 - 0x4000] = 0x00;
    machine.ram[0x6F80 - 0x4000] = 0xFF;                        /* ADC/contrast full-scale */
    machine.ram[0x6F81 - 0x4000] = 0x03;
    machine.ram[0x6F83 - 0x4000] = 0x10;                        /* the BIOS's own
     * workspace stamp, cross-checked against reference memory dumps */
    machine.ram[0x6F84 - 0x4000] = 0x40;                        /* system status */
    machine.ram[0x6F86 - 0x4000] = 0x40;
    machine.ram[0x6F87 - 0x4000] = 0x01;                        /* english */
    /* 0x6F91/0x6F92 is how a cartridge knows the machine it sits in: the
     * colour pocket stamps 0x10/0x03, the mono one 0x00 and nothing at
     * 0x6F92.  A colour-aware mono game (Samurai Shodown!) tests this byte
     * and only runs its colourisation code on a colour console. */
    machine.ram[0x6F91 - 0x4000] = 0x10;
    machine.ram[0x6F92 - 0x4000] = 0x03;
    machine.ram[0x6F95 - 0x4000] = machine.rom_size >= 0x30 ? h[0x23] : 0x10;
    /* the 18-slot vector table filled with the BIOS's RETI stub, as the
     * power-on code does (0x6FB8, four bytes an entry) */
    for (i = 0; i < NGP_IRQ_SLOTS; i++) {
        const uint32_t v = NGP_IRQ_TABLE - 0x4000 + i * 4;
        machine.ram[v] = (uint8_t)NGP_IRQ_STUB;
        machine.ram[v + 1] = (uint8_t)(NGP_IRQ_STUB >> 8);
        machine.ram[v + 2] = (uint8_t)(NGP_IRQ_STUB >> 16);
        machine.ram[v + 3] = 0;
    }
}

void ngp_reset(void) {
    uint32_t i;
    uint8_t buttons = machine.buttons;
    uint8_t *rom = machine.rom, *bios = machine.bios;
    uint32_t rom_size = machine.rom_size, flash_blocks = machine.flash_blocks;
    uint32_t dirty[sizeof machine.flash_dirty / 4];
    memcpy(dirty, machine.flash_dirty, sizeof dirty);
    memset(&machine, 0, sizeof machine);
    machine.buttons = buttons;
    machine.rom = rom; machine.bios = bios; machine.rom_size = rom_size;
    machine.flash_blocks = flash_blocks;
    memcpy(machine.flash_dirty, dirty, sizeof dirty);
    /* the RTC as a fixed power-on time: 2026-01-01, monday, 00:00:00 (BCD) */
    machine.rtc_latch[0] = 0x26; machine.rtc_latch[1] = 0x01;
    machine.rtc_latch[2] = 0x01; machine.rtc_latch[3] = 0x00;
    machine.rtc_latch[4] = 0x00; machine.rtc_latch[5] = 0x00;
    machine.rtc_latch[6] = 0x04;
    machine.rtc_cyc = machine.cyc;
    /* the CPU: SR 0xF800 (mask level 7, everything masked), XSP in the BIOS
     * workspace, the global registers as the BIOS would have left them */
    machine.cpu.sr = 0xF800;
    machine.cpu.gpr[0] = 0xFF23C3;
    machine.cpu.gpr[1] = 0xFF23DF;
    machine.cpu.gpr[2] = 0x006480;
    machine.cpu.gpr[3] = 0x00006C00;
    machine.cpu.pc = machine.rom_size >= 0x20
        ? machine.rom[0x1C] | (machine.rom[0x1D] << 8) | ((uint32_t)machine.rom[0x1E] << 16)
        : 0xFFFFFE;
    /* the modelled I/O registers' power-on values */
    for (i = 0; i < sizeof system_memory; i++)
        if (system_memory[i]) io_write(i, system_memory[i]);
    /* the K2GE's power-on state */
    machine.gfx.control_int = 0xC0;
    machine.gfx.wsi_h = 0xFF; machine.gfx.wsi_v = 0xFF;
    machine.gfx.screen_period = 0xC6;
    machine.gfx.bg_col = 0x80;
    machine.gfx.palette_ram[0x1E0] = 0xFF; machine.gfx.palette_ram[0x1E1] = 0x0F;
    machine.gfx.palette_ram[0x1F0] = 0xFF; machine.gfx.palette_ram[0x1F1] = 0x0F;
    /* the K1GE-compat palette: in mono mode a 3-bit level resolves through
     * these 12-bit entries (16 per plane: sprite 0x8380, scroll1 0x83A0,
     * scroll2 0x83C0, backdrop 0x83E0).  The BIOS computes the grey ramp
     * into all four planes at boot; a colour-aware game repaints entries
     * with real colours (the tint a colour console applies to mono carts) */
    {
        static const uint16_t grey_ramp[8] = {
            0x0FFF, 0x0DDD, 0x0BBB, 0x0999, 0x0777, 0x0444, 0x0333, 0x0000
        };
        for (unsigned base = 0x180; base <= 0x1E0; base += 0x20)
            for (unsigned e = 0; e < 16; e++) {
                machine.gfx.palette_ram[base + e * 2] = (uint8_t)(grey_ramp[e & 7] & 0xFF);
                machine.gfx.palette_ram[base + e * 2 + 1] = (uint8_t)(grey_ramp[e & 7] >> 8);
            }
    }
    memset(machine.gfx.spplt, 7, sizeof machine.gfx.spplt);
    memset(machine.gfx.scrp1plt, 7, sizeof machine.gfx.scrp1plt);
    memset(machine.gfx.scrp2plt, 7, sizeof machine.gfx.scrp2plt);
    /* the boot mode follows the cartridge header's byte 0x23 (0x10 = colour),
     * which the BIOS reads at power-on — bios_workspace() below copies the
     * same byte to 0x6F95 for the game */
    machine.gfx.k2ge_mode = (machine.rom_size >= 0x30 && (machine.rom[0x23] & 0x10)) ? 0 : 0x80;
    bios_workspace();
    /* Metal Slug 2nd Mission relies on a specific character RAM pattern the
     * power-on code leaves (a boot artifact, documented by mednafen) */
    {
        static const uint8_t char_data[64] = {
            255, 63, 255, 255, 0, 252, 255, 255, 255, 63, 3, 0, 255, 255, 255, 255,
            240, 243, 252, 243, 255, 3, 255, 195, 255, 243, 243, 243, 240, 243, 240, 195,
            207, 15, 207, 15, 207, 15, 207, 207, 207, 255, 207, 255, 207, 255, 207, 63,
            255, 192, 252, 195, 240, 207, 192, 255, 192, 255, 240, 207, 252, 195, 255, 192 };
        memcpy(machine.gfx.character_ram + 0x1C0, char_data, 64);
    }
    ngp_psg_reset();
    ngp_z80_reset();
#ifdef NGP_VIDEO_CAPTURE
    memset(ngp_vram_dirty, 1, sizeof ngp_vram_dirty);
    memset(ngp_scroll_dirty, 1, sizeof ngp_scroll_dirty);
    memset(ngp_pal_dirty, 1, sizeof ngp_pal_dirty);
    memset(ngp_sprite_dirty, 1, sizeof ngp_sprite_dirty);
#endif
}

/* ---- state --------------------------------------------------------------------- */

/* everything but the pointers (rom, bios, flash_shadow) and the bookkeeping
 * the harness owns; the flash dirty bits and the rom contents travel through
 * ngp_flash_io.  A span must never cross a pointer member: offsetof maths on
 * members in struct order, or it silently wraps. */
static const struct { size_t offset, bytes; } state_fields[] = {
    { offsetof(ngp_t, cpu), sizeof(ngp_cpu_t) },
    { offsetof(ngp_t, gfx), sizeof(ngp_gfx_t) },
    { offsetof(ngp_t, trun), offsetof(ngp_t, ram) - offsetof(ngp_t, trun) },
    { offsetof(ngp_t, ram), NGP_RAM_BYTES },
    { offsetof(ngp_t, rtc_latch), offsetof(ngp_t, z80_enabled) - offsetof(ngp_t, rtc_latch) },
    { offsetof(ngp_t, z80_enabled), offsetof(ngp_t, z80_runtime) - offsetof(ngp_t, z80_enabled) },
    { offsetof(ngp_t, z80_runtime), offsetof(ngp_t, sq_period) - offsetof(ngp_t, z80_runtime) },
    { offsetof(ngp_t, sq_period), offsetof(ngp_t, flash_shadow) - offsetof(ngp_t, sq_period) },
    { offsetof(ngp_t, flash_dirty), offsetof(ngp_t, last_pc) - offsetof(ngp_t, flash_dirty) },
};

uint32_t ngp_state_bytes(void) {
    uint32_t bytes = 4 + NGP_Z80_STATE_BYTES, i;
    for (i = 0; i < sizeof state_fields / sizeof *state_fields; i++) {
        /* a span that crossed a pointer or ran off the struct: refuse
         * rather than memcpy garbage over the machine */
        if (state_fields[i].offset + state_fields[i].bytes > sizeof(ngp_t)) return 0;
        bytes += (uint32_t)state_fields[i].bytes;
    }
    return bytes;
}

void ngp_state_io(void *data, uint32_t bytes, int load) {
    uint32_t i;
    uint8_t *p = (uint8_t *)data;
    uint32_t total;
    (void)bytes;
    /* the version tag */
    if (load) {
        uint32_t tag;
        memcpy(&tag, p, 4); p += 4;
        if (tag != 0x4E475032u) return; /* "NGP2": an older layout, ignore */
    } else {
        const uint32_t tag = 0x4E475032u;
        memcpy(p, &tag, 4); p += 4;
    }
    for (i = 0; i < sizeof state_fields / sizeof *state_fields; i++) {
        total = (uint32_t)state_fields[i].bytes;
        if (load) memcpy((uint8_t *)&machine + state_fields[i].offset, p, total);
        else memcpy(p, (uint8_t *)&machine + state_fields[i].offset, total);
        p += total;
    }
    ngp_z80_state_io(p, load);   /* last: the Z80 registers, kept outside `machine` */
#ifdef NGP_Z80_NATIVE
    if (load) z80_ram_invalidate();
#endif
#ifdef NGP_VIDEO_CAPTURE
    if (load) {
        memset(ngp_vram_dirty, 1, sizeof ngp_vram_dirty);
        memset(ngp_scroll_dirty, 1, sizeof ngp_scroll_dirty);
        memset(ngp_pal_dirty, 1, sizeof ngp_pal_dirty);
        memset(ngp_sprite_dirty, 1, sizeof ngp_sprite_dirty);
    }
#endif
}
