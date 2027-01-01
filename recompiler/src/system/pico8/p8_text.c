/* Host-only .p8 decoder. Format and character assignments:
 * https://pico8wiki.com/index.php?title=P8FileFormat
 * https://pico8wiki.com/index.php?title=P8SCII */
#include "p8_text.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { LUA, GFX, GFF, LABEL, MAP, SFX, MUSIC, SECTIONS };
static const char *const markers[] = {
    "__lua__", "__gfx__", "__gff__", "__label__", "__map__", "__sfx__", "__music__"
};

typedef struct {
    char *dst;
    size_t left;
    size_t budget;
} Source;

static int append(Source *s, const char *p, size_t n) {
    static const char *const glyphs[] = {
        "█","▒","🐱","⬇️","░","✽","●","♥","☉","웃","⌂","⬅️","😐","♪","🅾️","◆",
        "…","➡️","★","⧗","⬆️","ˇ","∧","❎","▤","▥",
        "あ","い","う","え","お","か","き","く","け","こ","さ","し","す","せ","そ",
        "た","ち","つ","て","と","な","に","ぬ","ね","の","は","ひ","ふ","へ","ほ",
        "ま","み","む","め","も","や","ゆ","よ","ら","り","る","れ","ろ","わ","を","ん","っ","ゃ","ゅ","ょ",
        "ア","イ","ウ","エ","オ","カ","キ","ク","ケ","コ","サ","シ","ス","セ","ソ",
        "タ","チ","ツ","テ","ト","ナ","ニ","ヌ","ネ","ノ","ハ","ヒ","フ","ヘ","ホ",
        "マ","ミ","ム","メ","モ","ヤ","ユ","ヨ","ラ","リ","ル","レ","ロ","ワ","ヲ","ン","ッ","ャ","ュ","ョ",
        "◜","◝"
    };
    while (n) {
        unsigned char c = (unsigned char)*p;
        size_t take = 1;
        if (c >= 0xc0) {
            for (size_t i = 0; i < sizeof glyphs / sizeof *glyphs; i++) {
                size_t len = strlen(glyphs[i]);
                if (len <= n && !memcmp(p, glyphs[i], len)) {
                    c = (unsigned char)(128 + i);
                    take = len;
                    break;
                }
            }
        }
        size_t count = c ? 1 : 4;
        if (count >= s->left) return 0;
        if (c) *s->dst = (char)c;
        else memcpy(s->dst, "\\000", 4);
        s->dst += count;
        s->left -= count;
        p += take;
        n -= take;
    }
    return 1;
}

static int hex(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int data_row(uint8_t *image, unsigned section, unsigned row, const char *p, size_t n) {
    static const unsigned rows[] = {0, 128, 2, 128, 32, 64, 64};
    static const unsigned widths[] = {0, 128, 256, 128, 256, 168, 11};
    if (row >= rows[section] || n != widths[section]) return 0;
    unsigned d[256];
    for (size_t i = 0; i < n; i++) {
        if (section == LABEL && p[i] >= 'g' && p[i] <= 'v') continue;
        if (section == MUSIC && i == 2 && p[i] == ' ') continue;
        int v = hex((unsigned char)p[i]);
        if (v < 0 || (section == MUSIC && i == 2)) return 0;
        d[i] = (unsigned)v;
    }
    if (section == LABEL) return 1;
    if (section == SFX) {
        uint8_t *out = image + 0x3200 + 68 * row;
        for (unsigned i = 0; i < 4; i++) out[64+i] = 16*d[2*i] + d[2*i+1];
        for (unsigned i = 0; i < 32; i++) {
            const unsigned *a = d + 8 + 5*i;
            unsigned pitch = 16*a[0] + a[1], wave = a[2];
            if (pitch > 63 || a[3] > 7 || a[4] > 7) return 0;
            out[2*i] = pitch | ((wave & 3) << 6);
            out[2*i+1] = ((wave >> 2) & 1) | (a[3] << 1) | (a[4] << 4) | ((wave & 8) << 4);
        }
    } else if (section == MUSIC) {
        unsigned flags = 16*d[0] + d[1];
        if (flags > 15) return 0;
        for (unsigned i = 0; i < 4; i++) {
            unsigned id = 16*d[3+2*i] + d[4+2*i];
            if (id > 127) return 0;
            image[0x3100 + row*4+i] = id | (((flags >> i) & 1) << 7);
        }
    } else {
        unsigned base = section == GFX ? 0 : section == GFF ? 0x3000 : 0x2000;
        uint8_t *out = image + base + row*(n/2);
        for (size_t i = 0; i < n; i += 2)
            out[i/2] = section == GFX ? d[i] + 16*d[i+1] : 16*d[i] + d[i+1];
    }
    return 1;
}

static int read_file(const char *path, uint8_t *image, Source *s, unsigned depth);

static int include_file(const char *path, const char *name, size_t n, Source *s, unsigned depth) {
    while (n && (*name == ' ' || *name == '\t')) name++, n--;
    while (n && (name[n-1] == ' ' || name[n-1] == '\t')) n--;
    if (!n || n > 4096 || memchr(name, 0, n) || depth >= 16) return 0;
    const char *slash = strrchr(path, '/');
    size_t prefix = slash ? (size_t)(slash - path + 1) : 0;
    char *child = malloc(prefix + n + 1);
    if (!child) return 0;
    memcpy(child, path, prefix);
    memcpy(child + prefix, name, n);
    child[prefix+n] = 0;
    char *before = s->dst;
    int ok = read_file(child, NULL, s, depth + 1);
    free(child);
    return ok && ((s->dst != before && s->dst[-1] == '\n') || append(s, "\n", 1));
}

static int read_file(const char *path, uint8_t *image, Source *s, unsigned depth) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return 0; }
    size_t len = strlen(path);
    int raw = depth && !(len >= 3 && !strcmp(path + len - 3, ".p8"));
    int section = raw ? LUA : -1;
    unsigned seen = raw ? 1 : 0, row = 0, line = 0;
    char *p = NULL;
    size_t cap = 0;
    int ok = 0;
    while (1) {
        size_t size = 0;
        int c;
        while ((c = fgetc(f)) != EOF) {
            if (!s->budget) goto done;
            s->budget--;
            if (size == cap) {
                size_t next = cap ? cap*2 : 256;
                char *buf = realloc(p, next);
                if (!buf) goto done;
                p = buf;
                cap = next;
            }
            p[size++] = (char)c;
            if (c == '\n') break;
        }
        if (!size) break;
        line++;
        size_t n = size;
        if (n && p[n-1] == '\n') n--;
        if (n && p[n-1] == '\r') n--;
        if (!raw && line == 1) {
            if (n < 16 || memcmp(p, "pico-8 cartridge", 16) ||
                (n > 16 && (n < 19 || memcmp(p+16, " //", 3)))) goto done;
            continue;
        }
        if (!raw && line == 2) {
            if (n <= 8 || memcmp(p, "version ", 8)) goto done;
            unsigned version = 0;
            for (size_t i = 8; i < n; i++) {
                if (p[i] < '0' || p[i] > '9') goto done;
                version = 10*version + (p[i]-'0');
                if (version > 255) goto done;
            }
            continue;
        }
        if (!raw && n >= 4 && !memcmp(p, "__", 2) && !memcmp(p+n-2, "__", 2)) {
            int k = 0;
            while (k < SECTIONS && (strlen(markers[k]) != n || memcmp(p, markers[k], n))) k++;
            if (k == SECTIONS || (seen & (1u << k))) goto done;
            seen |= 1u << k;
            section = k;
            row = 0;
        } else if (section == LUA) {
            if (n >= 9 && !memcmp(p, "#include", 8) && (p[8] == ' ' || p[8] == '\t')) {
                if (!include_file(path, p+9, n-9, s, depth)) goto done;
            } else if (!append(s, p, size)) goto done;
        } else if (n && (section < 0 || (image && !data_row(image, section, row++, p, n)))) goto done;
    }
    ok = !ferror(f) && (seen & 1);
done:
    if (!ok) fprintf(stderr, "%s:%u: invalid or oversized PICO-8 text\n", path, line);
    free(p);
    fclose(f);
    return ok;
}

int p8_read_text(const char *path, uint8_t image[0x4300], char *source, size_t capacity) {
    Source s = {source, capacity, 1024*1024};
    memset(image, 0, 0x4300);
    if (!capacity || !read_file(path, image, &s, 0)) return 1;
    *s.dst = 0;
    return 0;
}
