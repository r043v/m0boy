/* Cartridge code streams, https://pico8wiki.com/index.php?title=P8PNGFileFormat */
#include "p8_png.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { IMAGE = 0x4300, CODE = 0x8000 - IMAGE };

typedef struct {
    const unsigned char *data;
    unsigned pos, end;
} Bits;

/* Out-of-range reads latch an error, checked before accepting the stream. */
static unsigned take(Bits *b, unsigned n)
{
    if (b->pos + n > b->end) {
        b->pos = b->end + 1;
        return 0;
    }
    unsigned v = 0;
    for (unsigned i = 0; i < n; ++i, ++b->pos)
        v |= ((b->data[b->pos / 8] >> (b->pos % 8)) & 1u) << i;
    return v;
}

static int pxa(const unsigned char *src, unsigned size, unsigned char *dst, unsigned len)
{
    if (size < 8 || size > CODE) return 0;
    Bits b = {src, 64, size * 8};
    unsigned char table[256];
    for (unsigned i = 0; i < 256; ++i) table[i] = (unsigned char)i;
    unsigned pos = 0;
    while (pos < len && b.pos < b.end) {
        if (take(&b, 1)) {
            unsigned width = 4;
            while (take(&b, 1))
                if (++width > 8) return 0;
            unsigned index = (1u << width) - 16 + take(&b, width);
            if (index >= 256) return 0;
            unsigned char c = table[index];
            memmove(table + 1, table, index);
            table[0] = dst[pos++] = c;
            continue;
        }
        unsigned width = !take(&b, 1) ? 15 : take(&b, 1) ? 5 : 10;
        unsigned distance = take(&b, width) + 1;
        if (width == 10 && distance == 1) {
            unsigned c;
            while ((c = take(&b, 8))) {
                if (pos == len) return 0;
                dst[pos++] = (unsigned char)c;
            }
            continue;
        }
        if (distance > pos) return 0;
        unsigned count = 3, part;
        do {
            part = take(&b, 3);
            count += part;
        } while (part == 7);
        if (count > len - pos) return 0;
        /* Overlap repeats the pattern as it is written. */
        for (unsigned i = 0; i < count; ++i)
            dst[pos + i] = dst[pos + i - distance];
        pos += count;
    }
    return pos == len && b.pos <= b.end && b.end - b.pos < 8;
}

static int classic(const unsigned char *src, unsigned char *dst, unsigned len)
{
    static const char table[] = "\n 0123456789abcdefghijklmnopqrstuvwxyz!#%(){}[]<>+=/*:;.,~_";
    unsigned pos = 0, i = 8;
    while (pos < len && i < CODE) {
        unsigned tag = src[i++];
        if (tag && tag < sizeof table) {
            dst[pos++] = table[tag - 1];
            continue;
        }
        if (i == CODE) return 0;
        unsigned next = src[i++];
        if (!tag) {
            dst[pos++] = (unsigned char)next;
            continue;
        }
        unsigned distance = (tag - 60) * 16 + (next & 15);
        unsigned count = (next >> 4) + 2;
        if (distance > pos || count > distance || count > len - pos) return 0;
        memcpy(dst + pos, dst + pos - distance, count);
        pos += count;
    }
    return pos == len;
}

static int unpack(const unsigned char *src, unsigned char *dst, size_t capacity)
{
    unsigned len = src[4] * 256u + src[5], size = src[6] * 256u + src[7];
    if (!memcmp(src, "\0pxa", 4)) {
        if (len >= capacity || !pxa(src, size, dst, len)) return 0;
    } else if (!memcmp(src, ":c:", 4)) {
        if (size || len >= capacity || !classic(src, dst, len)) return 0;
    } else {
        const unsigned char *end = memchr(src, 0, CODE);
        len = end ? (unsigned)(end - src) : CODE;
        if (len >= capacity) return 0;
        memcpy(dst, src, len);
    }
    dst[len] = 0;
    return !memchr(dst, 0, len);
}

int p8_read_png(const char *path, unsigned char image[IMAGE], char *source, size_t capacity)
{
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return 1; }
    unsigned char *buf = malloc(P8_PNG_LIMIT + 1 + P8_PNG_BYTES);
    if (!buf) { fclose(f); return 1; }
    unsigned char *payload = buf + P8_PNG_LIMIT + 1;
    size_t n = fread(buf, 1, P8_PNG_LIMIT + 1, f);
    int ok = !ferror(f) && p8_png_decode(buf, n, payload) &&
             unpack(payload + IMAGE, (unsigned char *)source, capacity);
    fclose(f);
    if (ok) memcpy(image, payload, IMAGE);
    else fprintf(stderr, "%s: invalid PICO-8 PNG or code stream\n", path);
    free(buf);
    return !ok;
}
