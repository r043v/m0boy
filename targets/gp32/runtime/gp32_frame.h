#ifndef M0BOY_GP32_FRAME_H
#define M0BOY_GP32_FRAME_H
/* A Gp32LcdFrame as the player sees it: 320 x 240 XRGB8888, through the panel's response curve.  The rules of the
 * software scanout (s3c2400.c); the panel is fetched in columns, bottom to top. */
#include <math.h>
#include "s3c2400.h"

static inline void gp32_frame_turned(const Gp32LcdFrame *frame, uint32_t out[GP32_LCD_HEIGHT * GP32_LCD_WIDTH])
{
    static uint8_t curve[64];
    if (!curve[63])
        for (unsigned c = 0; c < 64; ++c)
            curve[c] = (uint8_t)(235.0 * pow(((c << 2 | c >> 4) & 255u) / 255.0, 1.22) + 0.5);
    for (unsigned x = 0; x < GP32_LCD_HEIGHT; ++x) { /* a panel line is a screen column */
        const uint32_t *line = frame->lines[x];
        const unsigned bits = line[GP32_LCD_FORMAT] & 255u, lanes = line[GP32_LCD_FORMAT] >> 8 & 3u;
        const uint16_t *palette = frame->palettes[line[GP32_LCD_PALETTE_ROW]];
        uint32_t data = 0;
        for (unsigned y = 0; y < GP32_LCD_WIDTH; ++y) {
            uint32_t value = 0;
            if (y < line[GP32_LCD_COUNT]) {
                if (line[GP32_LCD_FORMAT] & GP32_LCD_SOLID) {
                    value = line[GP32_LCD_COLOR];
                } else {
                    const unsigned offset = y * bits;
                    if (!(offset & 31u)) {
                        const uint32_t word = line[GP32_LCD_HEADER + offset / 32];
                        data = 0;
                        for (unsigned i = 0; i < 4; ++i)
                            data |= (word >> ((i ^ lanes) * 8) & 255u) << (i * 8);
                    }
                    value = data >> (32 - bits - (offset & 31u)) & ((1u << bits) - 1);
                    if (bits != 16)
                        value = palette[value];
                }
            }
            const unsigned one = value & 1u;
            out[(GP32_LCD_WIDTH - 1 - y) * GP32_LCD_HEIGHT + x] =
                (uint32_t)curve[(value >> 10 & 62u) | one] << 16 |
                (uint32_t)curve[(value >> 5 & 62u) | one] << 8 | curve[(value & 62u) | one];
        }
    }
}
#endif
