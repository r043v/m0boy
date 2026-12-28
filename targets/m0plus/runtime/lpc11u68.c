/* LPC11U68 peripherals of the Pokitto, written from NXP UM10732 (the section
 * numbers below are its own).  See lpc11u68.h for what is and is not here. */
#include "lpc11u68.h"
#include <string.h>

enum {
    SYS_PLLCTRL = 0x008 / 4,     /* 4.4.3: MSEL 4:0 */
    SYS_PLLSTAT = 0x00c / 4,     /* 4.4.4: LOCK bit 0 */
    SYS_USBPLLSTAT = 0x014 / 4,  /* 4.4.6: LOCK bit 0 */
    SYS_MAINCLKSEL = 0x070 / 4,
    SYS_MAINCLKUEN = 0x074 / 4,
    SYS_AHBCLKDIV = 0x078 / 4,
    SYS_PDRUNCFG = 0x238 / 4     /* 4.4.47: SYSPLL_PD bit 7 */
};
enum { PD_SYSPLL = 1u << 7, PD_USBPLL = 1u << 8, IOCON_PIO1 = 0x060 / 4, IOCON_PIO2 = 0x0f0 / 4 };

static void lpc11u68_attach_flash(Lpc11u68 *, const uint8_t *, size_t);
static uint32_t lanes(unsigned width) { return width >= 4 ? 0xffffffffu : (1u << (8 * width)) - 1u; }
static uint32_t merge(uint32_t old, uint32_t value, uint32_t mask) { return (old & ~mask) | (value & mask); }

uint8_t *lpc11u68_ram(Lpc11u68 *b, uint32_t a, unsigned width) {
    uint32_t off = a - b->m.ram_base;
    if (off < b->m.ram_size && b->m.ram_size - off >= width) return b->m.ram + off;
    off = a - LPC11U68_SRAM1_BASE;
    if (off < LPC11U68_BANK_BYTES && LPC11U68_BANK_BYTES - off >= width) return b->sram1 + off;
    off = a - LPC11U68_USBSRAM_BASE;
    if (off < LPC11U68_BANK_BYTES && LPC11U68_BANK_BYTES - off >= width) return b->usbsram + off;
    return 0;
}

uint32_t lpc11u68_clock_hz(const Lpc11u68 *b) {
    uint32_t hz = 12000000u; /* IRC, and the crystal of the Pokitto */
    if ((b->main_sel & 3u) == 3u && !(b->syscon[SYS_PDRUNCFG] & PD_SYSPLL))
        hz *= (b->syscon[SYS_PLLCTRL] & 31u) + 1u;
    const uint32_t div = b->syscon[SYS_AHBCLKDIV] & 255u;
    return div > 1u ? hz / div : hz;
}

/* ---- the panel: ST7775 class, register index on CD low (P0_2), data
 * latched on the rising edge of WR (P1_12), RES P1_0, 16 data lines on
 * P2_3..P2_18 (wiring of targets/consoles/pokitto/pokitto_lcd.c) ----------- */
enum { LCD_CD = 1u << 2, LCD_WR = 1u << 12, LCD_RES = 1u << 0 };

static void lcd_reset(Lpc11u68 *b) {
    b->lcd_index = 0;
    b->lcd_entry = 0x1030;
    b->lcd_h = b->lcd_v = b->lcd_hs = b->lcd_vs = 0;
    b->lcd_he = LPC11U68_LCD_H - 1;
    b->lcd_ve = LPC11U68_LCD_W - 1;
}
/* one GRAM address step inside its window; 1: it wrapped */
static int lcd_step(uint16_t *at, uint16_t lo, uint16_t hi, int up) {
    if (up) {
        if (*at >= hi) { *at = lo; return 1; }
        ++*at;
    } else {
        if (*at <= lo) { *at = hi; return 1; }
        --*at;
    }
    return 0;
}
static void lcd_word(Lpc11u68 *b, int data, uint16_t v) {
    if (!data) { b->lcd_index = v & 255u; return; }
    switch (b->lcd_index) {
    case 0x03: b->lcd_entry = v; break;
    case 0x20: b->lcd_h = v & 255u; break;          /* the 176-line axis */
    case 0x21: b->lcd_v = v & 255u; break;          /* the 220-column axis */
    case 0x36: b->lcd_he = v & 255u; break;
    case 0x37: b->lcd_hs = v & 255u; break;
    case 0x38: b->lcd_ve = v & 255u; break;
    case 0x39: b->lcd_vs = v & 255u; break;
    case 0x22: {
        if (b->lcd && b->lcd_h < LPC11U68_LCD_H && b->lcd_v < LPC11U68_LCD_W)
            b->lcd[b->lcd_h * LPC11U68_LCD_W + b->lcd_v] = v;
        ++b->lcd_pixels;
        /* entry mode: AM bit 3 picks the axis that moves first, I/D bits 4
         * (horizontal) and 5 (vertical) its direction */
        const int h_up = (b->lcd_entry >> 4) & 1, v_up = (b->lcd_entry >> 5) & 1;
        if (b->lcd_entry & 8u) {
            if (lcd_step(&b->lcd_v, b->lcd_vs, b->lcd_ve, v_up))
                lcd_step(&b->lcd_h, b->lcd_hs, b->lcd_he, h_up);
        } else if (lcd_step(&b->lcd_h, b->lcd_hs, b->lcd_he, h_up))
            lcd_step(&b->lcd_v, b->lcd_vs, b->lcd_ve, v_up);
        break;
    }
    default: break;
    }
}

/* the level an output drives, 1 (pulled up) while it is an input */
static int out_level(const Lpc11u68 *b, unsigned port, uint32_t bit) {
    return !(b->dir[port] & bit) || (b->out[port] & bit);
}
/* The bus devices that follow pins: the panel's strobe and reset, the DAC
 * (bits 0..3 on P1_28..31, 4..7 on P2_20..23). */
static void pins_changed(Lpc11u68 *b, int wr_before) {
    if (!out_level(b, 1, LCD_RES)) lcd_reset(b);
    else if (!wr_before && out_level(b, 1, LCD_WR))
        lcd_word(b, out_level(b, 0, LCD_CD), (uint16_t)((b->out[2] & b->dir[2]) >> 3));
    const uint16_t dac = (uint16_t)((((b->out[1] & b->dir[1]) >> 28) & 15u) |
                                    ((((b->out[2] & b->dir[2]) >> 20) & 15u) << 4));
    if (dac != b->dac) {
        b->dac = dac;
        m0_dac_level(&b->audio, b->m.cpu.cycles, (int16_t)(((int)dac - 128) * 256));
    }
}

/* ---- GPIO (chapter 7) and IOCON pulls (table 83) ------------------------- */
static uint32_t pin_count(unsigned port) { return port == 1 ? 32u : 24u; }

static int pin_level(const Lpc11u68 *b, unsigned port, unsigned pin) {
    const uint32_t bit = 1u << pin;
    if (b->dir[port] & bit) return (b->out[port] & bit) != 0;
    /* switches to 3V3: A P1_9, B P1_4, C P1_10, up P1_13, down P1_3,
     * left P1_25, right P1_7 (pokitto_buttons.c); D on P0_1 */
    static const struct { uint8_t port, pin, button; } wiring[] = {
        {1, 9, LPC_BTN_A}, {1, 4, LPC_BTN_B}, {1, 10, LPC_BTN_C}, {1, 13, LPC_BTN_UP},
        {1, 3, LPC_BTN_DOWN}, {1, 25, LPC_BTN_LEFT}, {1, 7, LPC_BTN_RIGHT}, {0, 1, LPC_BTN_D}
    };
    for (unsigned i = 0; i < sizeof wiring / sizeof *wiring; ++i)
        if (wiring[i].port == port && wiring[i].pin == pin && (b->buttons & wiring[i].button)) return 1;
    /* nothing drives the pin: the pull resistor decides (MODE, bits 4:3) */
    const unsigned at = (port == 0 ? 0u : port == 1 ? (unsigned)IOCON_PIO1 : (unsigned)IOCON_PIO2) + pin;
    const unsigned mode = (b->iocon[at] >> 3) & 3u;
    return mode >= 2u; /* pull-up (the reset value) or repeater */
}

static uint32_t port_levels(const Lpc11u68 *b, unsigned port) {
    uint32_t value = 0;
    for (unsigned pin = 0; pin < pin_count(port); ++pin) value |= (uint32_t)pin_level(b, port, pin) << pin;
    return value;
}

static void set_pin(Lpc11u68 *b, unsigned index, int level) {
    const unsigned port = index >> 5, pin = index & 31u;
    if (port >= 3 || pin >= pin_count(port)) return;
    if (level) b->out[port] |= 1u << pin;
    else b->out[port] &= ~(1u << pin);
}

static uint32_t pin_word(const Lpc11u68 *b, unsigned index) {
    const unsigned port = index >> 5, pin = index & 31u;
    if (port >= 3 || pin >= pin_count(port)) return 0;
    return pin_level(b, port, pin) ? 0xffffffffu : 0u;
}

static uint32_t gpio_read(Lpc11u68 *b, uint32_t off, unsigned width) {
    if (off < 0x1000u) {                       /* byte pin registers B0..B87 */
        uint32_t value = 0;
        for (unsigned i = 0; i < width; ++i) value |= (pin_word(b, off + i) & 1u) << (8 * i);
        return value;
    }
    if (off < 0x2000u) return (pin_word(b, (off - 0x1000u) >> 2) >> (8 * (off & 3u))) & lanes(width);
    uint32_t value = 0;
    if (off < 0x3000u) {
        const unsigned reg = (off - 0x2000u) & ~3u, port = (reg >> 2) & 31u;
        if (port >= 3) return 0;
        switch (reg & ~0x7fu) {
        case 0x000: value = b->dir[port]; break;
        case 0x080: value = b->mask[port]; break;
        case 0x100: value = port_levels(b, port); break;
        case 0x180: value = port_levels(b, port) & ~b->mask[port]; break; /* MPIN */
        case 0x200: value = b->out[port]; break;                          /* SET reads the output bits */
        default: value = 0; break;                                        /* CLR, NOT: write only */
        }
    } else if (off >= 0x4000u && off < 0x5000u) {
        switch ((off - 0x4000u) >> 2) {
        case 0: value = b->isel; break;
        case 1: case 2: case 3: value = b->ienr; break;
        case 4: case 5: case 6: value = b->ienf; break;
        case 7: value = b->rise; break;
        case 8: value = b->fall; break;
        case 9: value = b->ist; break;
        default: break;
        }
    }
    return (value >> (8 * (off & 3u))) & lanes(width);
}

static void gpio_store(Lpc11u68 *b, uint32_t off, uint32_t value, unsigned width) {
    if (off < 0x1000u) {
        for (unsigned i = 0; i < width; ++i) set_pin(b, off + i, ((value >> (8 * i)) & 1u) != 0);
        return;
    }
    if (off < 0x2000u) { set_pin(b, (off - 0x1000u) >> 2, (value & lanes(width)) != 0); return; }
    const uint32_t shift = (off & 3u) * 8u, mask = lanes(width) << shift;
    value = (value << shift) & mask;
    if (off < 0x3000u) {
        const unsigned reg = (off - 0x2000u) & ~3u, port = (reg >> 2) & 31u;
        if (port >= 3) return;
        switch (reg & ~0x7fu) {
        case 0x000: b->dir[port] = merge(b->dir[port], value, mask); break;
        case 0x080: b->mask[port] = merge(b->mask[port], value, mask); break;
        case 0x100: b->out[port] = merge(b->out[port], value, mask); break;
        case 0x180: b->out[port] = merge(b->out[port], value, mask & ~b->mask[port]); break;
        case 0x200: b->out[port] |= value; break;
        case 0x280: b->out[port] &= ~value; break;
        case 0x300: b->out[port] ^= value; break;
        default: break;
        }
        return;
    }
    if (off >= 0x4000u && off < 0x5000u) {
        switch ((off - 0x4000u) >> 2) {
        case 0: b->isel = merge(b->isel, value, mask); break;
        case 1: b->ienr = merge(b->ienr, value, mask); break;
        case 2: b->ienr |= value; break;
        case 3: b->ienr &= ~value; break;
        case 4: b->ienf = merge(b->ienf, value, mask); break;
        case 5: b->ienf |= value; break;
        case 6: b->ienf &= ~value; break;
        case 7: b->rise &= ~value; break;
        case 8: b->fall &= ~value; break;
        case 9: b->ist &= ~value; b->rise &= ~value; b->fall &= ~value; break;
        default: break;
        }
    }
}

static void gpio_write(Lpc11u68 *b, uint32_t off, uint32_t value, unsigned width) {
    const int wr = out_level(b, 1, LCD_WR);
    gpio_store(b, off, value, width);
    pins_changed(b, wr);
}

/* ---- CT32B0/1 (chapter 20) ------------------------------------------------ */
static int timer_counting(const Lpc11u68Timer *t) { return (t->tcr & 3u) == 1u; }

/* Timer clocks until TC next takes a value some match register acts on
 * (interrupt, reset or stop); UINT64_MAX: none. */
static uint64_t timer_next_match(const Lpc11u68Timer *t) {
    uint64_t best = UINT64_MAX;
    for (unsigned k = 0; k < 4; ++k) {
        if (!(t->mcr & (7u << (3 * k))) && !(k == 0 && t->mat0_wanted)) continue;
        uint64_t distance = (uint32_t)(t->mr[k] - t->tc);
        if (!distance) distance = UINT64_C(1) << 32;
        if (distance < best) best = distance;
    }
    return best;
}

static void timer_match(Lpc11u68Timer *t) {
    if (t->mat0_wanted && t->mr[0] == t->tc) ++t->mat0;
    for (unsigned k = 0; k < 4; ++k) {
        const uint32_t control = (t->mcr >> (3 * k)) & 7u;
        if (!control || t->mr[k] != t->tc) continue;
        if (control & 1u) t->ir |= 1u << k;
        if (control & 2u) t->reset_pending = 1;
        if (control & 4u) t->tcr &= ~1u;
    }
}

static void timer_advance(Lpc11u68Timer *t, uint32_t cycles) {
    if (!timer_counting(t)) return;
    const uint64_t total = (uint64_t)t->pc + cycles, period = (uint64_t)t->pr + 1u;
    uint64_t ticks = total;
    if (t->pr) { ticks = total / period; t->pc = (uint32_t)(total % period); }
    else t->pc = 0;
    while (ticks && timer_counting(t)) {
        if (t->reset_pending) {        /* the clock after the match clears TC */
            t->reset_pending = 0;
            t->tc = 0;
            --ticks;
            timer_match(t);
            continue;
        }
        const uint64_t distance = timer_next_match(t);
        if (distance > ticks) { t->tc += (uint32_t)ticks; break; }
        t->tc += (uint32_t)distance;
        ticks -= distance;
        timer_match(t);
    }
}

static uint32_t *timer_reg(Lpc11u68Timer *t, unsigned index) {
    switch (index) {
    case 0: return &t->ir;
    case 1: return &t->tcr;
    case 2: return &t->tc;
    case 3: return &t->pr;
    case 4: return &t->pc;
    case 5: return &t->mcr;
    case 6: case 7: case 8: case 9: return &t->mr[index - 6];
    default: return 0;
    }
}

static void timer_write(Lpc11u68Timer *t, unsigned index, uint32_t value, uint32_t mask) {
    uint32_t *reg = timer_reg(t, index);
    if (!reg) return;
    if (index == 0) { t->ir &= ~(value & mask); return; } /* write one to clear */
    *reg = merge(*reg, value, mask);
    if (index == 2) t->reset_pending = 0;
    if (index == 1 && (t->tcr & 2u)) { t->tc = 0; t->pc = 0; t->reset_pending = 0; }
}

/* ---- DMA controller (chapter 10) ----------------------------------------- */
enum { DMA_CFGVALID = 1u, DMA_RELOAD = 2u, DMA_SWTRIG = 4u, DMA_CLRTRIG = 8u,
       DMA_SETINTA = 16u, DMA_SETINTB = 32u };
enum { DMA_HWTRIGEN = 2u, DMA_TRIGBURST = 64u };

static void dma_listen(Lpc11u68 *b) {
    for (unsigned i = 0; i < 2; ++i) {
        uint8_t wanted = 0;
        for (unsigned ch = 0; ch < LPC11U68_DMA_CHANNELS; ++ch)
            wanted |= (b->dma[ch].cfg & DMA_HWTRIGEN) && (b->itrig[ch] & 15u) == 4u + i;
        b->ct32[i].mat0_wanted = wanted;
    }
}
static void dma_lines(Lpc11u68 *b) {
    if (((b->dma_inta | b->dma_intb) & b->dma_inten) && b->m.cpu.exception != 16u + LPC11U68_IRQ_DMA)
        b->m.nvic_pending |= 1u << LPC11U68_IRQ_DMA;
}
static int dma_ready(const Lpc11u68 *b, unsigned ch) {
    return (b->dma_ctrl & 1u) && (b->dma_enable >> ch & 1u) &&
           ((b->dma[ch].xfercfg & DMA_CFGVALID) || (b->dma_valid >> ch & 1u));
}
/* Up to `limit` transfers of channel ch's current descriptor; the descriptor
 * table and the data are reached through the bus. */
static void dma_run(Lpc11u68 *b, unsigned ch, uint32_t limit) {
    Lpc11u68DmaChannel *c = &b->dma[ch];
    if (!dma_ready(b, ch)) return;
    if (!c->loaded) {
        const uint32_t d = (b->dma_table & ~0x1ffu) + 16u * ch;
        c->src_end = m0_machine_read(&b->m, d + 4, 4);
        c->dst_end = m0_machine_read(&b->m, d + 8, 4);
        c->link = m0_machine_read(&b->m, d + 12, 4);
        c->loaded = 1;
        c->done = 0;
    }
    static const uint8_t steps[4] = {0, 1, 2, 4};
    const uint32_t count = ((c->xfercfg >> 16) & 0x3ffu) + 1u, width = 1u << ((c->xfercfg >> 8) & 3u);
    const uint32_t si = steps[(c->xfercfg >> 12) & 3u] * width, di = steps[(c->xfercfg >> 14) & 3u] * width;
    for (; limit && c->done < count && width <= 4; --limit, ++c->done) {
        const uint32_t back = count - 1u - c->done;
        m0_machine_write(&b->m, c->dst_end - back * di,
                         m0_machine_read(&b->m, c->src_end - back * si, width), width);
    }
    if (c->done < count) return;
    if (c->xfercfg & DMA_SETINTA) b->dma_inta |= 1u << ch;
    if (c->xfercfg & DMA_SETINTB) b->dma_intb |= 1u << ch;
    if (c->xfercfg & DMA_CLRTRIG) b->dma_trig &= ~(1u << ch);
    b->dma_valid &= ~(1u << ch);
    if (c->xfercfg & DMA_RELOAD) {
        const uint32_t next = c->link;
        c->xfercfg = m0_machine_read(&b->m, next, 4);
        c->src_end = m0_machine_read(&b->m, next + 4, 4);
        c->dst_end = m0_machine_read(&b->m, next + 8, 4);
        c->link = m0_machine_read(&b->m, next + 12, 4);
        c->done = 0;
    } else {
        c->xfercfg &= ~DMA_CFGVALID;
        b->dma_trig &= ~(1u << ch);
        c->loaded = 0;
    }
    dma_lines(b);
}
/* Software-triggered channels move on their own: a descriptor at a tick. */
static int dma_free_running(const Lpc11u68 *b, unsigned ch) {
    return (b->dma_trig >> ch & 1u) && !(b->dma[ch].cfg & DMA_HWTRIGEN) && dma_ready(b, ch);
}
static void dma_tick(Lpc11u68 *b) {
    for (unsigned i = 0; i < 2; ++i) {
        uint32_t events = b->ct32[i].mat0;
        b->ct32[i].mat0 = 0;
        for (; events; --events)
            for (unsigned ch = 0; ch < LPC11U68_DMA_CHANNELS; ++ch) {
                const uint32_t cfg = b->dma[ch].cfg;
                if (!(cfg & DMA_HWTRIGEN) || (b->itrig[ch] & 15u) != 4u + i) continue;
                dma_run(b, ch, cfg & DMA_TRIGBURST ? 1u << ((cfg >> 8) & 15u) : 1u);
            }
    }
    for (unsigned ch = 0; ch < LPC11U68_DMA_CHANNELS; ++ch)
        if (dma_free_running(b, ch)) dma_run(b, ch, UINT32_MAX);
    dma_lines(b);
}
static uint32_t dma_read(Lpc11u68 *b, uint32_t off) {
    switch (off) {
    case 0x000: return b->dma_ctrl;
    case 0x004: return ((b->dma_inta | b->dma_intb) & b->dma_inten) ? 2u : 0u;
    case 0x008: return b->dma_table;
    case 0x020: return b->dma_enable;
    case 0x030: case 0x038: {
        uint32_t active = 0;
        for (unsigned ch = 0; ch < LPC11U68_DMA_CHANNELS; ++ch)
            if (b->dma[ch].loaded) active |= 1u << ch;
        return active;
    }
    case 0x048: return b->dma_inten;
    case 0x058: return b->dma_inta;
    case 0x060: return b->dma_intb;
    default: break;
    }
    if (off >= 0x400 && off < 0x500) {
        const unsigned ch = (off - 0x400) >> 4;
        switch (off & 15u) {
        case 0x0: return b->dma[ch].cfg;
        case 0x4: return (b->dma_valid >> ch & 1u) | (b->dma_trig >> ch & 1u) << 2;
        case 0x8: return b->dma[ch].xfercfg;
        }
    }
    return 0;
}
static void dma_write(Lpc11u68 *b, uint32_t off, uint32_t v) {
    switch (off) {
    case 0x000: b->dma_ctrl = v & 1u; if (!b->dma_ctrl) b->dma_trig = 0; break;
    case 0x008: b->dma_table = v & ~0x1ffu; break;
    case 0x020: b->dma_enable |= v & 0xffffu; break;
    case 0x028: b->dma_enable &= ~v; break;
    case 0x048: b->dma_inten |= v & 0xffffu; break;
    case 0x050: b->dma_inten &= ~v; break;
    case 0x058: b->dma_inta &= ~v; break;
    case 0x060: b->dma_intb &= ~v; break;
    case 0x068: for (unsigned ch = 0; ch < LPC11U68_DMA_CHANNELS; ++ch)
                    if ((v >> ch & 1u) && (b->dma[ch].xfercfg & DMA_CFGVALID)) b->dma_valid |= 1u << ch;
                break;
    case 0x070: b->dma_trig |= v & 0xffffu; break;
    case 0x078:
        for (unsigned ch = 0; ch < LPC11U68_DMA_CHANNELS; ++ch)
            if (v >> ch & 1u) { b->dma[ch].loaded = 0; b->dma[ch].xfercfg &= ~DMA_CFGVALID; }
        b->dma_trig &= ~v;
        break;
    default:
        if (off >= 0x400 && off < 0x500) {
            const unsigned ch = (off - 0x400) >> 4;
            if ((off & 15u) == 0x0) b->dma[ch].cfg = v;
            else if ((off & 15u) == 0x8) {
                b->dma[ch].xfercfg = v;
                b->dma[ch].loaded = 0;
                if (v & DMA_SWTRIG) b->dma_trig |= 1u << ch;
            }
        }
        break;
    }
    dma_listen(b);
}

/* ---- boot ROM: IAP (chapter 27) ------------------------------------------ */
/* What stands at 0x1FFF1FF0, ours and not NXP's: it posts the command and
 * result pointers to the board and returns.  Eight bytes only: the ROM driver
 * table pointer follows at 0x1FFF1FF8.  The trap, 0x7F000000, is in no real
 * memory of the part. */
static const uint8_t iap_stub[8] = {
    0x7f, 0x22,             /* movs r2, #0x7f        */
    0x12, 0x06,             /* lsls r2, r2, #24      */
    0x03, 0xc2,             /* stm r2!, {r0, r1}     */
    0x70, 0x47              /* bx lr                 */
};
const uint8_t *lpc11u68_rom(uint32_t a, unsigned width) {
    const uint32_t off = a - (uint32_t)LPC11U68_IAP;
    return off < sizeof iap_stub && sizeof iap_stub - off >= width ? iap_stub + off : 0;
}

enum { IAP_OK = 0, IAP_INVALID_COMMAND, IAP_SRC_ADDR, IAP_DST_ADDR, IAP_SRC_UNMAPPED,
       IAP_DST_UNMAPPED, IAP_COUNT, IAP_SECTOR, IAP_NOT_BLANK, IAP_NOT_PREPARED,
       IAP_COMPARE, IAP_BUSY };
/* 24 sectors of 4 KiB, then 5 of 32 KiB */
static uint32_t sector_start(uint32_t n) { return n < 24 ? n * 0x1000u : 0x18000u + (n - 24) * 0x8000u; }
static uint32_t sector_of(uint32_t a) { return a < 0x18000u ? a >> 12 : 24u + ((a - 0x18000u) >> 15); }
static int prepared(const Lpc11u68 *b, uint32_t from, uint32_t to) {
    for (uint32_t n = sector_of(from); n <= sector_of(to); ++n)
        if (!(b->iap_prepared >> n & 1u)) return 0;
    return 1;
}
static void flash_done(Lpc11u68 *b, uint32_t off, uint32_t size) {
    m0_flash_changed(&b->m, off, size);
    ++b->flash_writes;
    b->iap_prepared = 0;    /* sectors are protected again */
}
static uint32_t flash_fill(Lpc11u68 *b, uint32_t from, uint32_t end) {
    if (!b->flash_rw || end > b->m.flash_size) return IAP_BUSY;
    if (!prepared(b, from, end - 1u)) return IAP_NOT_PREPARED;
    memset(b->flash_rw + from, 0xff, end - from);
    flash_done(b, from, end - from);
    return IAP_OK;
}
static const uint8_t *readable(Lpc11u68 *b, uint32_t a, uint32_t n) {
    if (a < b->m.flash_size && b->m.flash_size - a >= n) return b->m.flash + a;
    return n <= LPC11U68_SRAM_BYTES ? lpc11u68_ram(b, a, n) : 0;
}
static uint32_t iap(Lpc11u68 *b, const uint32_t *p, uint32_t *result) {
    switch (p[0]) {
    case 50:                                            /* prepare sectors */
        if (p[1] > p[2] || p[2] > 28) return IAP_SECTOR;
        for (uint32_t n = p[1]; n <= p[2]; ++n) b->iap_prepared |= 1u << n;
        return IAP_OK;
    case 51: {                                          /* copy RAM to flash */
        const uint32_t dst = p[1], n = p[3];
        if (p[2] & 3u) return IAP_SRC_ADDR;
        if (dst & 255u) return IAP_DST_ADDR;
        if (n != 256 && n != 512 && n != 1024 && n != 4096) return IAP_COUNT;
        const uint8_t *src = lpc11u68_ram(b, p[2], n);
        if (!src) return IAP_SRC_UNMAPPED;
        if (!b->flash_rw) return IAP_BUSY;
        if (dst >= b->m.flash_size || b->m.flash_size - dst < n) return IAP_DST_UNMAPPED;
        if (!prepared(b, dst, dst + n - 1u)) return IAP_NOT_PREPARED;
        for (uint32_t i = 0; i < n; ++i) b->flash_rw[dst + i] &= src[i];
        flash_done(b, dst, n);
        return IAP_OK;
    }
    case 52:                                            /* erase sectors */
        if (p[1] > p[2] || p[2] > 28) return IAP_SECTOR;
        return flash_fill(b, sector_start(p[1]), sector_start(p[2] + 1u));
    case 59:                                            /* erase 256-byte pages */
        if (p[1] > p[2] || p[2] >= LPC11U68_FLASH_BYTES / 256) return IAP_SECTOR;
        return flash_fill(b, p[1] * 256u, (p[2] + 1u) * 256u);
    case 53:                                            /* blank check */
        if (p[1] > p[2] || p[2] > 28) return IAP_SECTOR;
        for (uint32_t a = sector_start(p[1]); a < sector_start(p[2] + 1u) && a < b->m.flash_size; a += 4) {
            uint32_t w;
            memcpy(&w, b->m.flash + a, 4);
            if (w != 0xffffffffu) {
                result[1] = a - sector_start(p[1]);
                result[2] = w;
                return IAP_NOT_BLANK;
            }
        }
        return IAP_OK;
    case 54: result[1] = 0x00007c08u; return IAP_OK;    /* part ID: LPC11U68JBD48 */
    case 55: result[1] = 0x00000901u; return IAP_OK;    /* boot code version */
    case 56: {                                          /* compare */
        if (p[3] & 3u) return IAP_COUNT;
        if ((p[1] | p[2]) & 3u) return IAP_DST_ADDR;
        const uint8_t *x = readable(b, p[1], p[3]), *y = readable(b, p[2], p[3]);
        if (!x || !y) return IAP_SRC_UNMAPPED;
        for (uint32_t i = 0; i < p[3]; ++i)
            if (x[i] != y[i]) { result[1] = i; return IAP_COMPARE; }
        return IAP_OK;
    }
    case 58:                                            /* unique id */
        result[1] = 0x4d304f42u; result[2] = 1; result[3] = 2; result[4] = 3;
        return IAP_OK;
    case 61: case 62: {                                 /* EEPROM write, read */
        const uint32_t at = p[1], n = p[3];
        uint8_t *ram = n && n <= LPC11U68_EEPROM_BYTES ? lpc11u68_ram(b, p[2], n) : 0;
        /* the top 64 bytes of the 4 KiB cannot be written */
        const uint32_t end = p[0] == 61 ? LPC11U68_EEPROM_BYTES - 64u : LPC11U68_EEPROM_BYTES;
        if (at >= end || n > end - at) return p[0] == 61 ? IAP_DST_UNMAPPED : IAP_SRC_UNMAPPED;
        if (!ram) return p[0] == 61 ? IAP_SRC_UNMAPPED : IAP_DST_UNMAPPED;
        if (p[0] == 61) { memcpy(b->eeprom + at, ram, n); ++b->eeprom_writes; }
        else memcpy(ram, b->eeprom + at, n);
        return IAP_OK;
    }
    default: return IAP_INVALID_COMMAND;
    }
}
static void iap_call(Lpc11u68 *b, uint32_t command, uint32_t result_at) {
    uint32_t p[5], result[5];
    for (unsigned i = 0; i < 5; ++i) p[i] = m0_machine_read(&b->m, command + 4 * i, 4);
    for (unsigned i = 0; i < 5; ++i) result[i] = m0_machine_read(&b->m, result_at + 4 * i, 4);
    result[0] = iap(b, p, result);
    for (unsigned i = 0; i < 5; ++i) m0_machine_write(&b->m, result_at + 4 * i, result[i], 4);
}

/* ---- SSP0/1 (chapter 17) -------------------------------------------------- */
/* one frame out, one frame back: SSP0 carries the SD card (P0_7 low) */
static void ssp_send(Lpc11u68 *b, unsigned index, uint32_t v) {
    Lpc11u68Ssp *s = &b->ssp[index];
    if (!(s->reg[1] & 2u)) return;                      /* SSE */
    const unsigned bits = (s->reg[0] & 15u) + 1u;
    uint32_t back = (1u << bits) - 1u;
    if (index == 0 && (b->dir[0] & (1u << 7)) && !(b->out[0] & (1u << 7))) {
        if (bits > 8) {
            const uint32_t high = m0_sdcard_xfer(&b->sd, (uint8_t)(v >> 8));
            back = (high << 8 | m0_sdcard_xfer(&b->sd, (uint8_t)v)) & back;
        } else back = m0_sdcard_xfer(&b->sd, (uint8_t)v) & back;
    }
    if (s->rx < 8) s->fifo[(s->head + s->rx++) & 7u] = (uint16_t)back;
}

/* ---- the APB registers --------------------------------------------------- */
/* ADC sequences (chapter 29): a sequence enabled and started, or in burst,
 * has its result at once.  Nothing analogue is connected: every conversion
 * reads mid-scale.  DATAVALID clears on read, except in burst. */
static uint32_t adc_result(Lpc11u68 *b, unsigned seq) {
    const uint32_t ctrl = b->adc[2 + seq];          /* SEQA_CTRL, SEQB_CTRL */
    if (!(b->adc_done >> seq & 1u)) return 0;
    unsigned channel = 0;
    while (channel < 11 && !(ctrl >> channel & 1u)) ++channel;
    if (!(ctrl & 1u << 27)) b->adc_done &= (uint8_t)~(1u << seq);
    return 1u << 31 | channel << 26 | 0x800u << 4;
}

static uint32_t *stored_reg(Lpc11u68 *b, uint32_t a) {
    if (a - 0x40008000u < 19 * 4) return &b->usart0[(a - 0x40008000u) >> 2];
    if (a - 0x4001c000u < 22 * 4) return &b->adc[(a - 0x4001c000u) >> 2];
    if (a - 0x40024000u < 4 * 4) return &b->rtc[(a - 0x40024000u) >> 2];
    if (a - 0x40044000u < 88 * 4) return &b->iocon[(a - 0x40044000u) >> 2];
    if (a - 0x40048000u < 256 * 4) return &b->syscon[(a - 0x40048000u) >> 2];
    if (a - 0x5000c000u < 64 * 4) return &b->sct[0][(a - 0x5000c000u) >> 2];
    if (a - 0x5000e000u < 64 * 4) return &b->sct[1][(a - 0x5000e000u) >> 2];
    return 0;
}

static Lpc11u68Ssp *ssp_at(Lpc11u68 *b, uint32_t a, unsigned *index) {
    for (unsigned i = 0; i < 2; ++i) {
        const uint32_t off = a - (i ? 0x40058000u : 0x40040000u);
        if (off < 10 * 4) { *index = off >> 2; return &b->ssp[i]; }
    }
    return 0;
}

static uint32_t periph_read(void *context, uint32_t a, unsigned width) {
    Lpc11u68 *b = context;
    const uint8_t *ram = lpc11u68_ram(b, a, width);
    if (ram) {
        uint32_t value = 0;
        for (unsigned i = 0; i < width; ++i) value |= (uint32_t)ram[i] << (8 * i);
        return value;
    }
    if (a - 0xa0000000u < 0x5000u) return gpio_read(b, a - 0xa0000000u, width);
    const uint8_t *rom = lpc11u68_rom(a, width);
    if (rom) {
        uint32_t v = 0;
        for (unsigned i = 0; i < width; ++i) v |= (uint32_t)rom[i] << (8 * i);
        return v;
    }
    const uint32_t word = a & ~3u, shift = (a & 3u) * 8u;
    uint32_t value = 0;
    if (word - 0x50004000u < 0x500u) return (dma_read(b, word - 0x50004000u) >> shift) & lanes(width);
    if (word - 0x400280e0u < 4u * LPC11U68_DMA_CHANNELS)
        return (b->itrig[(word - 0x400280e0u) >> 2] >> shift) & lanes(width);
    unsigned index;
    Lpc11u68Ssp *ssp = ssp_at(b, word, &index);
    if (word - 0x40014000u < 10 * 4 || word - 0x40018000u < 10 * 4) {
        Lpc11u68Timer *t = &b->ct32[word >= 0x40018000u];
        m0_machine_sync(&b->m);
        value = *timer_reg(t, (word & 0xffu) >> 2);
    } else if (ssp) {
        if (index == 2) { /* DR */
            if (ssp->rx) { value = ssp->fifo[ssp->head & 7u]; ssp->head = (ssp->head + 1u) & 7u; --ssp->rx; }
        } else if (index == 3) value = 3u | (ssp->rx ? 4u : 0u); /* TFE, TNF, RNE */
        else value = ssp->reg[index];
    } else if (word == 0x40048000u + 4u * SYS_PLLSTAT) {
        value = !(b->syscon[SYS_PDRUNCFG] & PD_SYSPLL); /* lock as soon as powered */
    } else if (word == 0x40048000u + 4u * SYS_USBPLLSTAT) {
        value = !(b->syscon[SYS_PDRUNCFG] & PD_USBPLL);
    } else if (word == 0x4001c000u) {
        value = b->adc[0] & ~(1u << 30); /* CALMODE: self-calibration takes no time */
    } else if (word == 0x4001c010u || word == 0x4001c014u) {
        value = adc_result(b, (word >> 2) & 1u); /* SEQA_GDAT, SEQB_GDAT */
    } else if (word == 0x4001c040u || word == 0x4001c044u) {
        value = 0x800u;                                 /* no ADC model: mid scale */
    } else {
        const uint32_t *reg = stored_reg(b, word);
        if (reg) value = *reg;
    }
    return (value >> shift) & lanes(width);
}

static void periph_write(void *context, uint32_t a, uint32_t v, unsigned width) {
    Lpc11u68 *b = context;
    uint8_t *ram = lpc11u68_ram(b, a, width);
    if (ram) {
        for (unsigned i = 0; i < width; ++i) ram[i] = (uint8_t)(v >> (8 * i));
        return;
    }
    if (a - 0xa0000000u < 0x5000u) { gpio_write(b, a - 0xa0000000u, v, width); return; }
    const uint32_t word = a & ~3u, shift = (a & 3u) * 8u, mask = lanes(width) << shift;
    const uint32_t value = (v << shift) & mask;
    if (word == LPC11U68_IAP_TRAP) { b->iap_command = v; return; }
    if (word == LPC11U68_IAP_TRAP + 4u) { iap_call(b, b->iap_command, v); return; }
    if (word - 0x50004000u < 0x500u) {
        m0_machine_sync(&b->m);
        dma_write(b, word - 0x50004000u, value);
        return;
    }
    if (word - 0x400280e0u < 4u * LPC11U68_DMA_CHANNELS) {
        b->itrig[(word - 0x400280e0u) >> 2] = value;
        dma_listen(b);
        return;
    }
    unsigned index;
    Lpc11u68Ssp *ssp = ssp_at(b, word, &index);
    if (word - 0x40014000u < 10 * 4 || word - 0x40018000u < 10 * 4) {
        m0_machine_sync(&b->m); /* the cycles before this write ran under the old registers */
        timer_write(&b->ct32[word >= 0x40018000u], (word & 0xffu) >> 2, value, mask);
    } else if (ssp) {
        if (index == 2) ssp_send(b, (unsigned)(ssp - b->ssp), value);
        else if (index != 3) ssp->reg[index] = merge(ssp->reg[index], value, mask);
    } else {
        if ((word == 0x4001c008u || word == 0x4001c00cu) && (value & 1u << 31) && (value & 3u << 26))
        b->adc_done |= (uint8_t)(1u << ((word >> 2) & 1u));
    uint32_t *reg = stored_reg(b, word);
        if (!reg) return;
        /* the clock registers change the time base: settle the clock first */
        if (word - 0x40048000u < 256 * 4) m0_machine_sync(&b->m);
        *reg = merge(*reg, value, mask);
        if (word == 0x40048000u + 4u * SYS_MAINCLKUEN && (*reg & 1u))
            b->main_sel = (uint8_t)(b->syscon[SYS_MAINCLKSEL] & 3u);
    }
}

/* ---- time ----------------------------------------------------------------- */
static void board_tick(void *context, uint32_t delta) {
    Lpc11u68 *b = context;
    const uint32_t hz = lpc11u68_clock_hz(b);
    uint64_t phase = (uint64_t)b->frame_phase + (uint64_t)delta * 60u;
    while (phase >= hz) { phase -= hz; ++b->frames; }
    b->frame_phase = (uint32_t)phase;
    for (unsigned i = 0; i < 2; ++i) {
        Lpc11u68Timer *t = &b->ct32[i];
        const unsigned irq = LPC11U68_IRQ_CT32B0 + i;
        timer_advance(t, delta);
        /* a level: pending again while a flag stays set outside the handler */
        if ((t->ir & 15u) && b->m.cpu.exception != 16u + irq) b->m.nvic_pending |= 1u << irq;
    }
    if (b->dma_ctrl) dma_tick(b);
}

/* Cycles until a timer match or the next frame (where a host changes the
 * pad): translated code may run up to there, so that both happen between the
 * same two instructions as under the interpreter. */
static uint32_t board_room(void *context) {
    const Lpc11u68 *b = context;
    const uint64_t ahead = b->m.cpu.cycles - b->m.accounted_cycles;
    const uint64_t frame = (lpc11u68_clock_hz(b) - b->frame_phase + 59u) / 60u;
    uint64_t best = frame > ahead ? frame - ahead : 0;
    if (best > 0x7fffffffu) best = 0x7fffffffu;
    for (unsigned ch = 0; b->dma_trig && ch < LPC11U68_DMA_CHANNELS; ++ch)
        if (dma_free_running(b, ch)) return 0;
    for (unsigned i = 0; i < 2; ++i) {
        const Lpc11u68Timer *t = &b->ct32[i];
        if (!timer_counting(t)) continue;
        const uint64_t ticks = t->reset_pending ? 1u : timer_next_match(t);
        if (ticks == UINT64_MAX) continue;
        const uint64_t period = (uint64_t)t->pr + 1u;
        if (ticks > 0x7fffffffu) continue;
        const uint64_t cycles = ticks * period > t->pc ? ticks * period - t->pc : 1u;
        const uint64_t left = cycles > ahead ? cycles - ahead : 0;
        if (left < best) best = left;
    }
    return (uint32_t)best;
}

static void lpc11u68_attach_flash(Lpc11u68 *b, const uint8_t *flash, size_t flash_size) {
    b->m.flash = flash;
    b->m.flash_size = flash_size;
    b->m.cpu.code = flash;
    b->m.cpu.code_size = (uint32_t)flash_size;
}
void lpc11u68_attach(Lpc11u68 *b, const uint8_t *flash, size_t flash_size) {
    lpc11u68_attach_flash(b, flash, flash_size);
    b->m.peripheral = b;
    b->m.peripheral_read = periph_read;
    b->m.peripheral_write = periph_write;
    b->m.peripheral_tick = board_tick;
    b->m.peripheral_room = board_room;
    b->m.cpu.board = &b->m;
    b->m.cpu.read = m0_machine_read;
    b->m.cpu.write = m0_machine_write;
    b->m.cpu.event = m0_machine_tick;
    b->m.cpu.code_base = b->m.flash_base;
}

void lpc11u68_detach(Lpc11u68 *b) {
    b->m.flash = 0;
    b->m.peripheral = 0;
    b->m.peripheral_read = 0;
    b->m.peripheral_write = 0;
    b->m.peripheral_tick = 0;
    b->m.peripheral_room = 0;
    b->m.cpu.board = 0;
    b->m.cpu.read = 0;
    b->m.cpu.write = 0;
    b->m.cpu.event = 0;
    b->m.cpu.code = 0;
    b->lcd = 0;
    b->flash_rw = 0;
    b->sd.read = 0;
    b->sd.write = 0;
    b->sd.context = 0;
}

int lpc11u68_init(Lpc11u68 *b, const uint8_t *flash, size_t flash_size) {
    if (!flash || flash_size < 8 || flash_size > LPC11U68_FLASH_BYTES) return -1;
    memset(b, 0, sizeof *b);
    m0_machine_init(&b->m, flash, flash_size, 0u, LPC11U68_SRAM_BASE);
    b->m.ram_size = LPC11U68_SRAM_BYTES;
    b->syscon[SYS_PDRUNCFG] = 0xedf0u;   /* PLL and crystal oscillator off */
    b->syscon[SYS_AHBCLKDIV] = 1;
    b->syscon[SYS_MAINCLKUEN] = 1;
    for (unsigned i = 0; i < sizeof b->iocon / sizeof *b->iocon; ++i)
        b->iocon[i] = 0x90u;             /* GPIO, pull-up (MODE = 2) */
    memset(b->eeprom, 0xff, sizeof b->eeprom);
    for (unsigned i = 0; i < LPC11U68_DMA_CHANNELS; ++i) b->itrig[i] = 0x1f;
    lcd_reset(b);
    lpc11u68_attach(b, flash, flash_size);
    return 0;
}
void lpc11u68_screen(Lpc11u68 *b, uint16_t *pixels) {
    b->lcd = pixels;
    if (pixels) memset(pixels, 0, (size_t)LPC11U68_LCD_W * LPC11U68_LCD_H * 2u);
}
void lpc11u68_sd(Lpc11u68 *b, M0SdRead read, M0SdWrite write, void *context, uint32_t sectors) {
    m0_sdcard_insert(&b->sd, read, write, context, sectors);
}
void lpc11u68_flash(Lpc11u68 *b, uint8_t *image, size_t size) {
    if (size > LPC11U68_FLASH_BYTES) size = LPC11U68_FLASH_BYTES;
    m0_flash_compare(&b->m, image, size);
    b->flash_rw = image;
    lpc11u68_attach_flash(b, image, size);
}
void lpc11u68_audio_frame(Lpc11u68 *b) { m0_dac_frame(&b->audio, b->m.cpu.cycles); }
void lpc11u68_audio(Lpc11u68 *b, unsigned rate, uint8_t *out, unsigned n) {
    /* the core clock may change: the step follows it */
    m0_dac_rate(&b->audio, lpc11u68_clock_hz(b), rate);
    m0_dac_read(&b->audio, out, n);
}

void lpc11u68_buttons(Lpc11u68 *b, uint8_t pressed) { b->buttons = pressed; }
