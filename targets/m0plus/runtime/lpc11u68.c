/* LPC11U68 peripherals of the Pokitto, written from NXP UM10732 (the section
 * numbers below are its own).  See lpc11u68.h for what is and is not here. */
#include "lpc11u68.h"
#include <string.h>

enum {
    SYS_PLLCTRL = 0x008 / 4,     /* 4.4.3: MSEL 4:0 */
    SYS_PLLSTAT = 0x00c / 4,     /* 4.4.4: LOCK bit 0 */
    SYS_MAINCLKSEL = 0x070 / 4,
    SYS_MAINCLKUEN = 0x074 / 4,
    SYS_AHBCLKDIV = 0x078 / 4,
    SYS_PDRUNCFG = 0x238 / 4     /* 4.4.47: SYSPLL_PD bit 7 */
};
enum { PD_SYSPLL = 1u << 7, IOCON_PIO1 = 0x060 / 4, IOCON_PIO2 = 0x0f0 / 4 };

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

static void gpio_write(Lpc11u68 *b, uint32_t off, uint32_t value, unsigned width) {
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

/* ---- CT32B0/1 (chapter 20) ------------------------------------------------ */
static int timer_counting(const Lpc11u68Timer *t) { return (t->tcr & 3u) == 1u; }

/* Timer clocks until TC next takes a value some match register acts on
 * (interrupt, reset or stop); UINT64_MAX: none. */
static uint64_t timer_next_match(const Lpc11u68Timer *t) {
    uint64_t best = UINT64_MAX;
    for (unsigned k = 0; k < 4; ++k) {
        if (!(t->mcr & (7u << (3 * k)))) continue;
        uint64_t distance = (uint32_t)(t->mr[k] - t->tc);
        if (!distance) distance = UINT64_C(1) << 32;
        if (distance < best) best = distance;
    }
    return best;
}

static void timer_match(Lpc11u68Timer *t) {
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

/* ---- the APB registers --------------------------------------------------- */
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
    const uint32_t word = a & ~3u, shift = (a & 3u) * 8u;
    uint32_t value = 0;
    unsigned index;
    Lpc11u68Ssp *ssp = ssp_at(b, word, &index);
    if (word - 0x40014000u < 10 * 4 || word - 0x40018000u < 10 * 4) {
        Lpc11u68Timer *t = &b->ct32[word >= 0x40018000u];
        m0_machine_sync(&b->m);
        value = *timer_reg(t, (word & 0xffu) >> 2);
    } else if (ssp) {
        if (index == 2) { /* DR: no device on the bus, MISO reads high */
            if (ssp->rx) { --ssp->rx; value = (2u << (ssp->reg[0] & 15u)) - 1u; }
        } else if (index == 3) value = 3u | (ssp->rx ? 4u : 0u); /* TFE, TNF, RNE */
        else value = ssp->reg[index];
    } else if (word == 0x40048000u + 4u * SYS_PLLSTAT) {
        value = !(b->syscon[SYS_PDRUNCFG] & PD_SYSPLL); /* lock as soon as powered */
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
    unsigned index;
    Lpc11u68Ssp *ssp = ssp_at(b, word, &index);
    if (word - 0x40014000u < 10 * 4 || word - 0x40018000u < 10 * 4) {
        m0_machine_sync(&b->m); /* the cycles before this write ran under the old registers */
        timer_write(&b->ct32[word >= 0x40018000u], (word & 0xffu) >> 2, value, mask);
    } else if (ssp) {
        if (index == 2) { if ((ssp->reg[1] & 2u) && ssp->rx < 8) ++ssp->rx; }
        else if (index != 3) ssp->reg[index] = merge(ssp->reg[index], value, mask);
    } else {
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

void lpc11u68_attach(Lpc11u68 *b, const uint8_t *flash, size_t flash_size) {
    b->m.flash = flash;
    b->m.flash_size = flash_size;
    b->m.peripheral = b;
    b->m.peripheral_read = periph_read;
    b->m.peripheral_write = periph_write;
    b->m.peripheral_tick = board_tick;
    b->m.peripheral_room = board_room;
    b->m.cpu.board = &b->m;
    b->m.cpu.read = m0_machine_read;
    b->m.cpu.write = m0_machine_write;
    b->m.cpu.event = m0_machine_tick;
    b->m.cpu.code = flash;
    b->m.cpu.code_base = b->m.flash_base;
    b->m.cpu.code_size = (uint32_t)flash_size;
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
    lpc11u68_attach(b, flash, flash_size);
    return 0;
}

void lpc11u68_buttons(Lpc11u68 *b, uint8_t pressed) { b->buttons = pressed; }
