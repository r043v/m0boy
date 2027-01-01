#include "p8_png.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

enum { WIDTH = 160, HEIGHT = 205, STRIDE = WIDTH * 4 + 1 };

static uint32_t be32(const unsigned char *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | p[2] << 8 | p[3];
}

static int paeth(int left, int up, int corner)
{
    int a = abs(up - corner), b = abs(left - corner);
    int c = abs(left + up - 2 * corner);
    return a <= b && a <= c ? left : b <= c ? up : corner;
}

static int pixels(unsigned char *raw, unsigned char *out)
{
    for (int y = 0; y < HEIGHT; ++y, raw += STRIDE) {
        unsigned char *row = raw + 1;
        if (*raw > 4) return 0;
        for (int x = 0; *raw && x < WIDTH * 4; ++x) {
            int left = x >= 4 ? row[x - 4] : 0;
            int up = y ? row[x - STRIDE] : 0;
            int corner = y && x >= 4 ? row[x - STRIDE - 4] : 0;
            switch (*raw) {
            case 1: row[x] += left; break;
            case 2: row[x] += up; break;
            case 3: row[x] += (left + up) / 2; break;
            case 4: row[x] += paeth(left, up, corner); break;
            }
        }
        for (int x = 0; x < WIDTH; ++x, row += 4)
            *out++ = (row[3] & 3) << 6 | (row[0] & 3) << 4 |
                     (row[1] & 3) << 2 | (row[2] & 3);
    }
    return 1;
}

int p8_png_decode(const unsigned char *png, size_t size, unsigned char out[P8_PNG_BYTES])
{
    static const unsigned char header[] = {0,0,0,WIDTH, 0,0,0,HEIGHT, 8,6,0,0,0};
    if (size < 33 || size > P8_PNG_LIMIT || memcmp(png, "\211PNG\r\n\032\n", 8))
        return 0;
    unsigned char *data = malloc(size + HEIGHT * STRIDE);
    if (!data) return 0;
    unsigned char *raw = data + size;
    uLong used = 0, length = HEIGHT * STRIDE;
    int ok = 0, palette = 0;
    enum { BEFORE, DURING, AFTER } state = BEFORE;
    for (size_t pos = 8; size - pos >= 12; ) {
        const unsigned char *type = png + pos + 4, *body = type + 4;
        uint32_t n = be32(type - 4);
        if (n > size - pos - 12 || crc32(0, type, n + 4) != be32(body + n)) break;
        if (pos == 8) {
            if (memcmp(type, "IHDR", 4) || n != sizeof header || memcmp(body, header, n)) break;
        } else if (!memcmp(type, "IDAT", 4)) {
            if (state == AFTER) break;
            state = DURING;
            memcpy(data + used, body, n);
            used += n;
        } else if (!memcmp(type, "IEND", 4)) {
            uLong consumed = used;
            ok = !n && pos + 12 == size && used &&
                 uncompress2(raw, &length, data, &consumed) == Z_OK &&
                 consumed == used && length == HEIGHT * STRIDE && pixels(raw, out);
            break;
        } else if (!memcmp(type, "PLTE", 4)) {
            if (palette || state != BEFORE || !n || n > 768 || n % 3) break;
            palette = 1;
        } else {
            /* Ignore ancillary metadata, never unknown critical chunks. */
            if (!(type[0] & 32) || (type[2] & 32)) break;
            for (int i = 0; i < 4; ++i)
                if ((unsigned)((type[i] | 32) - 'a') >= 26) goto done;
            if (state == DURING) state = AFTER;
        }
        pos += n + 12;
    }
done:
    free(data);
    return ok;
}
