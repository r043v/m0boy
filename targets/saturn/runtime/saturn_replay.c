#include "saturn_replay.h"

#include <string.h>

static unsigned decimal(const char *p, unsigned n)
{
    unsigned v = 0;
    for (unsigned i = 0; i < n; ++i) {
        if (p[i] < '0' || p[i] > '9') return 10000;
        v = v * 10 + (unsigned)(p[i] - '0');
    }
    return v;
}

static uint8_t bcd(unsigned v)
{
    return (uint8_t)((v / 10) * 16 + v % 10);
}

int saturn_replay_saturnus_rtc(Saturn *s, const char *initial_time, unsigned language)
{
    if (strlen(initial_time) != 19 || initial_time[4] != '-' || initial_time[7] != '-' ||
        initial_time[10] != 'T' || initial_time[13] != ':' || initial_time[16] != ':' ||
        language > 5) return 0;
    const unsigned year = decimal(initial_time, 4), month = decimal(initial_time + 5, 2);
    const unsigned day = decimal(initial_time + 8, 2), hour = decimal(initial_time + 11, 2);
    const unsigned minute = decimal(initial_time + 14, 2), second = decimal(initial_time + 17, 2);
    if (!year || year > 9999 || !month || month > 12 || !day ||
        hour > 23 || minute > 59 || second > 59) return 0;

    static const unsigned month_days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const unsigned leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    if (day > month_days[month - 1] + (month == 2 ? leap : 0)) return 0;
    const unsigned preceding_years = year - 1;
    unsigned days = preceding_years * 365 + preceding_years / 4 - preceding_years / 100 +
                    preceding_years / 400 + day;
    for (unsigned m = 1; m < month; ++m)
        days += month_days[m - 1] + (m == 2 ? leap : 0);

    const uint8_t rtc[] = { bcd(year / 100), bcd(year % 100),
        (uint8_t)((days % 7) * 16 + month), bcd(day), bcd(hour), bcd(minute), bcd(second) };
    memcpy(s->state.smpc_rtc, rtc, sizeof rtc);
    s->state.smpc_time_set = 1;
    s->state.smem[3] = (uint8_t)((s->state.smem[3] & 0xf0) | language);
    return 1;
}
