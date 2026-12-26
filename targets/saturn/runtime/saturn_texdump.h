/* SATURN_TEXDUMP=<directory>: every distinct VDP1 texture the game draws, written once, inside saturn_vdp.c.
 *
 * The walk calls saturn_texdump() for each command it executes, whoever rasterises the list (software, drawing
 * thread or video device), so the memory read here is the machine's own, on the machine's thread.
 *
 * The file is <hash>_<width>x<height>.png, 8 bit RGBA, unflipped.  The hash is FNV-1a 64 of: colour mode (one byte),
 * width and height (two bytes each, little endian), the texture bytes as in VDP1 memory, then the RGBA pixels, that
 * is the colour table or bank as resolved when the command is drawn (CLUT, sprite type, VDP2 colour RAM, SPD, end
 * codes).  A loader computes the same name with texdump_decode() and texdump_hash(). */
#include <pthread.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#define texdump_mkdir(path) _mkdir(path)
#else
#define texdump_mkdir(path) mkdir(path, 0777)
#endif

static struct {
    const char *dir;            /* NULL: off */
    pthread_once_t once;
    pthread_mutex_t lock;       /* several machines may walk at once */
    uint64_t *seen;             /* open addressing, 0 = free */
    size_t count, size;
} texdump = { .once = PTHREAD_ONCE_INIT, .lock = PTHREAD_MUTEX_INITIALIZER };

static void texdump_init(void)
{
    const char *dir = getenv("SATURN_TEXDUMP");
    if (!dir || !*dir) return;
    texdump_mkdir(dir);
    struct stat st;
    if (stat(dir, &st) || !(st.st_mode & S_IFDIR)) { fprintf(stderr, "SATURN_TEXDUMP: %s is not a directory\n", dir); return; }
    texdump.dir = dir;
}

/* The colour the display shows for a dot of the frame buffer, as the VDP2 sprite layer reads it; 0 = transparent. */
static uint32_t texdump_color(const Saturn *s, unsigned dot)
{
    const unsigned spctl = reg(s, 0xe0), type = spctl & 15;
    if ((s->state.vdp1_regs[1] & 3u) == 1u) { dot &= 0xff; if (dot && type < 8) dot |= 0xff00; }   /* 8 bit buffer */
    if (!dot) return 0;
    if ((spctl & 0x20) && (dot & 0x8000)) return rgb555(dot);
    const unsigned data = dot & (type >= 8 ? 0xffu : type == 7 ? 0x1ffu : type == 4 || type == 6 ? 0x3ffu : 0x7ffu);
    return data ? cram_color(s, data + (((reg(s, 0xe6) >> 4) & 7) << 8)) : 0;
}

/* One texture as RGBA bytes.  Unless ECD is set, end codes are transparent and the second one ends its row. */
static void texdump_decode(const Saturn *s, unsigned pmod, unsigned colr, unsigned src, unsigned w, unsigned h, uint8_t *rgba)
{
    for (unsigned y = 0; y < h; y++)
        for (unsigned x = 0, ends = 0; x < w; x++, rgba += 4) {
            int opaque, end;
            const unsigned dot = v1_texel(s->state.vdp1, pmod, colr, src, w, x, y, &opaque, &end);
            ends += (unsigned)end;
            const uint32_t c = opaque && !end && ends < 2 ? texdump_color(s, dot) : 0;
            rgba[0] = (uint8_t)(c >> 16); rgba[1] = (uint8_t)(c >> 8); rgba[2] = (uint8_t)c; rgba[3] = (uint8_t)(c >> 24);
        }
}

static uint64_t texdump_fnv(uint64_t hash, const uint8_t *p, size_t n)
{
    while (n--) hash = (hash ^ *p++) * UINT64_C(0x100000001b3);
    return hash;
}

static uint64_t texdump_hash(const Saturn *s, unsigned mode, unsigned src, unsigned w, unsigned h, const uint8_t *rgba)
{
    const uint8_t head[5] = { (uint8_t)mode, (uint8_t)w, (uint8_t)(w >> 8), (uint8_t)h, (uint8_t)(h >> 8) };
    uint64_t hash = texdump_fnv(UINT64_C(0xcbf29ce484222325), head, sizeof head);
    const unsigned bytes = mode <= 1 ? (w >> 1) * h : mode <= 4 ? w * h : w * h * 2;
    for (unsigned i = 0; i < bytes; i++) hash = texdump_fnv(hash, &s->state.vdp1[(src + i) & VRAM_MASK], 1);
    return texdump_fnv(hash, rgba, (size_t)w * h * 4);
}

/* 1: not met before in this run */
static int texdump_new(uint64_t hash)
{
    if (!hash) hash = 1;
    if (texdump.count * 2 >= texdump.size) {
        const size_t size = texdump.size ? texdump.size * 2 : 1024;
        uint64_t *to = calloc(size, sizeof *to);
        if (!to) return 0;
        for (size_t i = 0; i < texdump.size; i++) if (texdump.seen[i]) {
            size_t at = texdump.seen[i] & (size - 1);
            while (to[at]) at = (at + 1) & (size - 1);
            to[at] = texdump.seen[i];
        }
        free(texdump.seen);
        texdump.seen = to; texdump.size = size;
    }
    size_t at = hash & (texdump.size - 1);
    for (; texdump.seen[at]; at = (at + 1) & (texdump.size - 1)) if (texdump.seen[at] == hash) return 0;
    texdump.seen[at] = hash; texdump.count++;
    return 1;
}

static void texdump_be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

static int texdump_chunk(FILE *f, const char *type, const uint8_t *data, size_t n)
{
    uint8_t head[8], tail[4];
    texdump_be32(head, (uint32_t)n); memcpy(head + 4, type, 4);
    uint32_t crc = ~0u;
    for (size_t i = 0; i < n + 4; i++) {
        crc ^= i < 4 ? head[4 + i] : data[i - 4];
        for (int k = 0; k < 8; k++) crc = crc >> 1 ^ (0xedb88320u & (0u - (crc & 1)));
    }
    texdump_be32(tail, ~crc);
    return fwrite(head, 1, 8, f) == 8 && (!n || fwrite(data, 1, n, f) == n) && fwrite(tail, 1, 4, f) == 4;
}

/* A PNG with stored (uncompressed) deflate blocks: textures are small, and no library is needed. */
static int texdump_png(FILE *f, const uint8_t *rgba, unsigned w, unsigned h)
{
    const size_t row = 1 + (size_t)w * 4, raw = row * h;
    uint8_t *z = malloc(2 + raw + 5 * (raw / 0xffff + 1) + 4);
    if (!z) return 0;
    size_t n = 0;
    z[n++] = 0x78; z[n++] = 0x01;
    uint32_t a = 1, b = 0;
    for (size_t at = 0; at < raw; ) {
        const unsigned len = raw - at > 0xffff ? 0xffffu : (unsigned)(raw - at);
        z[n++] = at + len == raw;
        z[n++] = (uint8_t)len; z[n++] = (uint8_t)(len >> 8); z[n++] = (uint8_t)~len; z[n++] = (uint8_t)(~len >> 8);
        for (unsigned i = 0; i < len; i++, at++) {
            const uint8_t c = at % row ? rgba[at / row * (row - 1) + at % row - 1] : 0;   /* filter byte 0 */
            z[n++] = c;
            a = (a + c) % 65521u; b = (b + a) % 65521u;
        }
    }
    texdump_be32(z + n, b << 16 | a); n += 4;
    uint8_t ihdr[13] = {0};
    texdump_be32(ihdr, w); texdump_be32(ihdr + 4, h); ihdr[8] = 8; ihdr[9] = 6;   /* 8 bit RGBA */
    const int good = fwrite("\x89PNG\r\n\x1a\n", 1, 8, f) == 8 && texdump_chunk(f, "IHDR", ihdr, sizeof ihdr) &&
                     texdump_chunk(f, "IDAT", z, n) && texdump_chunk(f, "IEND", NULL, 0);
    free(z);
    return good;
}

/* The command at `addr`, before it is drawn: a sprite (normal, scaled, distorted) has a texture. */
static void saturn_texdump(const Saturn *s, unsigned addr)
{
    const uint8_t *m = s->state.vdp1;
    const unsigned ctrl = r16(m, addr), pmod = r16(m, addr + 4), size = r16(m, addr + 10);
    const unsigned mode = (pmod >> 3) & 7, w = ((size >> 8) & 0x3f) * 8, h = size & 0xff;
    if ((ctrl & 0xc000) || (ctrl & 0xf) > 3 || mode > 5 || !w || !h) return;   /* END, skipped, no texture */
    const unsigned colr = r16(m, addr + 6), src = r16(m, addr + 8) * 8u;
    uint8_t *rgba = malloc((size_t)w * h * 4);
    if (!rgba) return;
    texdump_decode(s, pmod, colr, src, w, h, rgba);
    const uint64_t hash = texdump_hash(s, mode, src, w, h, rgba);
    pthread_mutex_lock(&texdump.lock);
    if (texdump_new(hash)) {
        char path[4096], part[4096 + 8];
        snprintf(path, sizeof path, "%s/%016llx_%ux%u.png", texdump.dir, (unsigned long long)hash, w, h);
        snprintf(part, sizeof part, "%s.part", path);
        struct stat st;
        if (stat(path, &st)) {                       /* not written by an earlier run */
            FILE *f = fopen(part, "wb");
            int good = f && texdump_png(f, rgba, w, h);
            if (f && fclose(f)) good = 0;
            if (!good || rename(part, path)) { fprintf(stderr, "SATURN_TEXDUMP: cannot write %s\n", path); remove(part); }
        }
    }
    pthread_mutex_unlock(&texdump.lock);
    free(rgba);
}
