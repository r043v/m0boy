/* The two cartridge clocks, after fullsnes: the Sharp S-RTC ($2800/$2801,
 * Daikaijuu Monogatari II) and the Epson RTC-4513 behind the SPC7110
 * ($4840-$4842, Tengai Makyou Zero).  Both keep their time as the decimal
 * digits the software reads.  They run on the machine's own clock and start
 * from a fixed date, so a session replays identically. */
#include "snes.h"
#include <string.h>

enum { MASTER_HZ = 21477272 };

/* one step of a two-digit decimal counter; 1 when it passed `last` */
static int bcd_step(uint8_t *low, uint8_t *high, unsigned high_mask, unsigned last, unsigned first) {
    unsigned value = (*high & high_mask) * 10u + *low;
    const int wrapped = value >= last;
    value = wrapped ? first : value + 1;
    unsigned tens = 0;
    while (value >= 10) { value -= 10; ++tens; }
    *low = (uint8_t)value;
    *high = (uint8_t)((*high & ~high_mask) | tens);
    return wrapped;
}

static unsigned month_days(unsigned month, unsigned year) {
    static const uint8_t days[13] = {31, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    /* 2000 was a leap year: every fourth year, over the range both chips count */
    return month == 2 && !(year & 3u) ? 29 : days[month <= 12 ? month : 0];
}

/* --- Sharp S-RTC ------------------------------------------------------- */

enum { S_SEC, S_MIN = 2, S_HOUR = 4, S_DAY = 6, S_MONTH = 8, S_YEAR = 9, S_CENTURY = 11, S_WEEK = 12, S_DIGITS };
enum { S_IDLE, S_COMMAND, S_SET, S_READ };

static void srtc_weekday(snes_srtc_t *t) {
    /* the days since Sunday 2000-01-02 minus one, counted from 1900 */
    const unsigned year = t->digit[S_YEAR] + t->digit[S_YEAR + 1] * 10u +
                          (t->digit[S_CENTURY] >= 10 ? 100u : 0u);
    unsigned days = 1u + year * 365u + ((year + 3u) >> 2); /* 1900-01-01 was a Monday */
    if (year) --days; /* 1900 had no 29 February */
    for (unsigned m = 1; m < t->digit[S_MONTH] && m <= 12; ++m) days += month_days(m, year ? year : 1);
    days += t->digit[S_DAY] + t->digit[S_DAY + 1] * 10u + 6u;
    while (days >= 7000) days -= 7000;
    while (days >= 7) days -= 7;
    t->digit[S_WEEK] = (uint8_t)days;
}

void snes_srtc_reset(void) {
    static const uint8_t start[S_DIGITS] = {0, 0, 0, 0, 0, 0, 1, 0, 1, 6, 9, 9, 0};
    snes_srtc_t *t = &machine.srtc;
    t->state = S_IDLE;
    t->index = 0;
    if (!t->powered) { /* the battery keeps the time over a console reset */
        memcpy(t->digit, start, sizeof t->digit);
        srtc_weekday(t);
        t->powered = 1;
    }
}

uint8_t snes_srtc_read(uint32_t at) {
    snes_srtc_t *t = &machine.srtc;
    if ((at & 1) || t->state != S_READ) return 0;
    /* a marker, then the thirteen digits, and round again */
    const unsigned slot = t->index;
    t->index = (uint8_t)(slot == S_DIGITS ? 0 : slot + 1);
    return slot ? t->digit[slot - 1] : 0x0f;
}

void snes_srtc_write(uint32_t at, uint8_t v) {
    snes_srtc_t *t = &machine.srtc;
    if (!(at & 1)) return;
    v &= 15;
    if (v == 0x0d || v == 0x0e) { /* no digit takes these values */
        t->state = v == 0x0d ? S_READ : S_COMMAND;
        t->index = 0;
    } else if (t->state == S_COMMAND) {
        t->state = v == 0 ? S_SET : S_IDLE; /* 4: a configuration nibble without visible effect */
    } else if (t->state == S_SET) {
        t->digit[t->index++] = v;
        if (t->index == S_WEEK) {
            srtc_weekday(t);
            t->state = S_IDLE;
        }
    }
}

static void srtc_second(snes_srtc_t *t) {
    uint8_t *d = t->digit;
    if (!bcd_step(d + S_SEC, d + S_SEC + 1, 15, 59, 0) || !bcd_step(d + S_MIN, d + S_MIN + 1, 15, 59, 0) ||
        !bcd_step(d + S_HOUR, d + S_HOUR + 1, 15, 23, 0)) return;
    d[S_WEEK] = (uint8_t)(d[S_WEEK] >= 6 ? 0 : d[S_WEEK] + 1);
    const unsigned year = d[S_YEAR] + d[S_YEAR + 1] * 10u;
    if (!bcd_step(d + S_DAY, d + S_DAY + 1, 15, month_days(d[S_MONTH], year), 1)) return;
    if (d[S_MONTH] < 12) { ++d[S_MONTH]; return; }
    d[S_MONTH] = 1;
    if (bcd_step(d + S_YEAR, d + S_YEAR + 1, 15, 99, 0)) d[S_CENTURY] = (uint8_t)((d[S_CENTURY] + 1) & 15);
}

/* --- Epson RTC-4513 ---------------------------------------------------- */

enum { E_SEC, E_MIN = 2, E_HOUR = 4, E_DAY = 6, E_MONTH = 8, E_YEAR = 10, E_WEEK = 12, E_D, E_E, E_F };
enum { E_WRAP = 8, E_LOST = 8, E_PM = 4,
       D_HOLD = 1, D_CALENDAR = 2, D_IRQ = 4, D_ADJUST = 8,
       E_MASK = 1, E_DUTY = 2, F_RESET = 1, F_STOP = 2, F_24H = 4, F_TEST = 8 };
enum { SELECTED = 1, MODE_WRITE = 3, MODE_READ = 12 };

void snes_epsonrtc_reset(void) {
    snes_epsonrtc_t *t = &machine.epsonrtc;
    t->select = t->mode = t->index = t->phase = 0;
    if (!t->powered) {
        /* 1995-01-01, a Sunday, and the flag of a clock never set */
        static const uint8_t start[16] = {0, E_LOST, 0, 0, 0, 0, 1, 0, 1, 0, 5, 9, 6, D_CALENDAR, E_MASK, F_24H};
        memcpy(t->reg, start, sizeof t->reg);
        t->powered = 1;
    }
}

static void epson_minute(snes_epsonrtc_t *t);

static void epson_event(snes_epsonrtc_t *t, unsigned rate) {
    if ((t->reg[E_E] >> 2) == rate && !(t->reg[E_E] & E_MASK)) t->reg[E_D] |= D_IRQ;
}

static void epson_day(snes_epsonrtc_t *t) {
    uint8_t *r = t->reg;
    const unsigned week = r[E_WEEK] & 7u;
    r[E_WEEK] = (uint8_t)((r[E_WEEK] & 8u) | (week >= 6 ? 0 : week + 1));
    if (!(r[E_D] & D_CALENDAR)) return; /* the date digits are plain RAM */
    const unsigned month = (r[E_MONTH + 1] & 1u) * 10u + r[E_MONTH];
    if (bcd_step(r + E_DAY, r + E_DAY + 1, 3, month_days(month, r[E_YEAR] + r[E_YEAR + 1] * 10u), 1) &&
        bcd_step(r + E_MONTH, r + E_MONTH + 1, 1, 12, 1))
        bcd_step(r + E_YEAR, r + E_YEAR + 1, 15, 99, 0);
}

static void epson_minute(snes_epsonrtc_t *t) {
    uint8_t *r = t->reg;
    epson_event(t, 2);
    if (!bcd_step(r + E_MIN, r + E_MIN + 1, 7, 59, 0)) return;
    epson_event(t, 3);
    if (r[E_F] & F_24H) {
        if (bcd_step(r + E_HOUR, r + E_HOUR + 1, 3, 23, 0)) epson_day(t);
        return;
    }
    bcd_step(r + E_HOUR, r + E_HOUR + 1, 3, 12, 1);
    if ((r[E_HOUR + 1] & 3) == 1 && r[E_HOUR] == 2) { /* 12 o'clock turns the half-day */
        r[E_HOUR + 1] ^= E_PM;
        if (!(r[E_HOUR + 1] & E_PM)) epson_day(t);
    }
}

static void epson_second(snes_epsonrtc_t *t) {
    uint8_t *r = t->reg;
    if (t->select & SELECTED) { /* the time moved under a transfer */
        r[E_MIN + 1] |= E_WRAP; r[E_HOUR + 1] |= E_WRAP; r[E_DAY + 1] |= E_WRAP;
        r[E_MONTH + 1] |= E_WRAP; r[E_WEEK] |= E_WRAP;
    }
    epson_event(t, 1);
    if (bcd_step(r + E_SEC, r + E_SEC + 1, 7, 59, 0)) epson_minute(t);
}

static void epson_fraction(snes_epsonrtc_t *t) { /* a 1/64 second */
    uint8_t *r = t->reg;
    if (!(r[E_E] & E_DUTY)) r[E_D] &= (uint8_t)~D_IRQ; /* the 7.8 ms pulse is over */
    if (r[E_F] & (F_STOP | F_RESET)) return;
    epson_event(t, 0);
    if (++t->phase < 64) return;
    t->phase = 0;
    if (r[E_D] & D_HOLD) t->held = 1;
    else epson_second(t);
}

uint8_t snes_epsonrtc_read(uint16_t port) {
    snes_epsonrtc_t *t = &machine.epsonrtc;
    if (port == 0) return t->select;
    if (port == 2) return 0x80; /* every 4-bit transfer is over by the next access */
    if (!(t->select & SELECTED) || t->mode != MODE_READ || !t->indexed) return 0;
    const unsigned at = t->index;
    t->index = (uint8_t)((at + 1) & 15);
    const uint8_t v = t->reg[at];
    if (at == E_D) t->reg[E_D] &= (uint8_t)~D_IRQ;
    return v;
}

static void epson_store(snes_epsonrtc_t *t, unsigned at, uint8_t v) {
    uint8_t *r = t->reg;
    if (at == E_D) {
        const int released = (r[E_D] & D_HOLD) && !(v & D_HOLD);
        r[E_D] = (uint8_t)((v & (D_HOLD | D_CALENDAR)) | (r[E_D] & D_IRQ));
        if (released && t->held) { t->held = 0; epson_second(t); }
        if (v & D_ADJUST) { /* to the nearest minute */
            const int up = (r[E_SEC + 1] & 7) >= 3;
            r[E_SEC] = 0;
            r[E_SEC + 1] &= E_LOST;
            if (up) epson_minute(t);
        }
    } else if (at == E_F) {
        r[E_F] = v;
        if (v & F_RESET) { r[E_SEC] = 0; r[E_SEC + 1] &= E_LOST; t->phase = 0; }
    } else r[at] = v;
}

void snes_epsonrtc_write(uint16_t port, uint8_t v) {
    snes_epsonrtc_t *t = &machine.epsonrtc;
    if (port == 0) {
        t->select = v & SELECTED;
        t->mode = t->indexed = 0;
        if (!t->select) { /* the transfer flags and the self-clearing bits */
            t->reg[E_MIN + 1] &= 7; t->reg[E_HOUR + 1] &= 7; t->reg[E_DAY + 1] &= 7;
            t->reg[E_MONTH + 1] &= 7; t->reg[E_WEEK] &= 7;
            t->reg[E_F] &= (uint8_t)~(F_RESET | F_TEST);
        }
        return;
    }
    if (port != 1 || !(t->select & SELECTED)) return;
    v &= 15;
    if (!t->mode) t->mode = v;
    else if (!t->indexed) { t->index = v; t->indexed = 1; }
    else if (t->mode == MODE_WRITE) {
        epson_store(t, t->index, v);
        t->index = (uint8_t)((t->index + 1) & 15);
    }
}

/* Both clocks count 1/64 seconds of the machine's master clock. */
void snes_rtc_tick(uint32_t master_clocks) {
    machine.rtc_fraction += (uint64_t)master_clocks << 6;
    while (machine.rtc_fraction >= MASTER_HZ) {
        machine.rtc_fraction -= MASTER_HZ;
        if (machine.spc7110_rtc_attached) epson_fraction(&machine.epsonrtc);
        if (machine.srtc_attached && ++machine.srtc.phase >= 64) {
            machine.srtc.phase = 0;
            srtc_second(&machine.srtc);
        }
    }
}
