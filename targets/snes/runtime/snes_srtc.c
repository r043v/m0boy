/* Sharp S-RTC (Daikaijuu Monogatari II): the 13 nibbles at $2800-$2801. */
#include "snes.h"
#include <string.h>

static snes_srtc_t *const r = &machine.srtc;
static const uint8_t days_in_month[12] = {31,28,31,30,31,30,31,31,30,31,30,31};

void snes_srtc_reset(void) {
    memset(r, 0, sizeof *r);
    r->state = 0;      /* Ready */
    r->index = 0xff;   /* -1 */
}

static uint8_t srtc_read(uint8_t idx) {
    switch (idx & 15) {
    case 0: return (uint8_t)(r->second % 10);
    case 1: return (uint8_t)(r->second / 10);
    case 2: return (uint8_t)(r->minute % 10);
    case 3: return (uint8_t)(r->minute / 10);
    case 4: return (uint8_t)(r->hour % 10);
    case 5: return (uint8_t)(r->hour / 10);
    case 6: return (uint8_t)(r->day % 10);
    case 7: return (uint8_t)(r->day / 10);
    case 8: return (uint8_t)(r->month);
    case 9: return (uint8_t)(r->year % 10);
    case 10: return (uint8_t)((r->year / 10) % 10);
    case 11: return (uint8_t)(r->year / 100);
    case 12: return (uint8_t)r->weekday;
    default: return 0;
    }
}
static void srtc_write_reg(uint8_t idx, uint8_t d) {
    switch (idx & 15) {
    case 0: r->second = (uint16_t)(r->second / 10 * 10 + d); break;
    case 1: r->second = (uint16_t)(d * 10 + r->second % 10); break;
    case 2: r->minute = (uint16_t)(r->minute / 10 * 10 + d); break;
    case 3: r->minute = (uint16_t)(d * 10 + r->minute % 10); break;
    case 4: r->hour = (uint16_t)(r->hour / 10 * 10 + d); break;
    case 5: r->hour = (uint16_t)(d * 10 + r->hour % 10); break;
    case 6: r->day = (uint16_t)(r->day / 10 * 10 + d); break;
    case 7: r->day = (uint16_t)(d * 10 + r->day % 10); break;
    case 8: r->month = d; break;
    case 9: r->year = (uint16_t)(r->year / 10 * 10 + d); break;
    case 10: r->year = (uint16_t)(r->year / 100 * 100 + d * 10 + r->year % 10); break;
    case 11: r->year = (uint16_t)(d * 100 + r->year % 100); break;
    case 12: r->weekday = d; break;
    }
}
static uint16_t srtc_weekday(uint16_t y, uint16_t m, uint16_t d) {
    if (y < 1000) y = 1000;
    if (m < 1) m = 1; else if (m > 12) m = 12;
    if (d < 1) d = 1; else if (d > 31) d = 31;
    uint32_t sum = 0;
    for (uint16_t yy = 1000; yy < y; yy++) {
        int leap = (yy % 4 == 0) && !(yy % 100 == 0 && yy % 400 != 0);
        sum += 365u + (uint32_t)leap;
    }
    for (uint16_t mm = 1; mm < m; mm++) {
        uint32_t days = days_in_month[mm - 1];
        if (mm == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) days++;
        sum += days;
    }
    sum += d - 1;
    return (uint16_t)((sum + 3) % 7); /* 1000-01-01 was a Wednesday */
}

uint8_t snes_srtc_read(uint32_t at) {
    if ((at & 1u) == 0) {
        if (r->state != 2) return 0; /* Read */
        if (r->index == 0xff) { r->index = 0; return 15; }
        if (r->index > 12) { r->index = 0xff; return 15; }
        return srtc_read(r->index++);
    }
    return machine.cpu.mdr;
}

void snes_srtc_write(uint32_t at, uint8_t v) {
    if ((at & 1u) == 0) return;
    v &= 15;
    if (v == 0x0d) { r->state = 2; r->index = 0xff; return; } /* Read */
    if (v == 0x0e) { r->state = 1; return; }                   /* Command */
    if (v == 0x0f) return;
    if (r->state == 1) { /* Command */
        if (v == 0) { r->state = 3; r->index = 0; }            /* Write */
        else if (v == 4) {                                      /* reset time */
            r->state = 0; r->index = 0xff;
            r->second = r->minute = r->hour = r->day = r->month = r->year = r->weekday = 0;
        } else r->state = 0;
        return;
    }
    if (r->state == 3) { /* Write */
        if (r->index < 12) {
            srtc_write_reg(r->index++, v);
            if (r->index == 12) r->weekday = srtc_weekday((uint16_t)(1000 + r->year), r->month, r->day);
        }
        return;
    }
}
