/* SATURN_TEXDUMP: the textures of the VDP1 colour modes 0-5 written as PNG, once each, with and without the drawing
 * thread. */
#include "saturn.h"
#include "saturn_vdp.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DIR_NAME "saturn_texdump_files"

static Saturn machine;
static int good = 1;
static void check(int ok, const char *what) { if (!ok) { printf("%s\n", what); good = 0; } }
static void word(uint8_t *m, unsigned at, unsigned value) { m[at] = (uint8_t)(value >> 8); m[at + 1] = (uint8_t)value; }
static void vram(unsigned at, unsigned value) { word(machine.state.vdp1, at, value); }

/* One normal sprite of 8x2 texels, then END; texture at 0x1000. */
static void draw(unsigned pmod, unsigned colr)
{
    vram(0, 0); vram(4, pmod); vram(6, colr); vram(8, 0x1000 / 8); vram(10, 0x0102); vram(12, 0); vram(14, 0);
    vram(32, 0x8000);
    saturn_vdp1_execute(&machine);
}

/* The files of the directory, removed when asked; the name of the only one. */
static int files(char *path, int wipe)
{
    DIR *d = opendir(DIR_NAME);
    int n = 0;
    if (!d) return 0;
    for (struct dirent *e; (e = readdir(d)); ) {
        if (e->d_name[0] == '.') continue;
        char name[512];
        snprintf(name, sizeof name, DIR_NAME "/%s", e->d_name);
        if (path) strcpy(path, name);
        if (wipe) remove(name);
        n++;
    }
    closedir(d);
    return n;
}

/* The pixels of the one 8x2 file there is (a single stored deflate block), then removed. */
static void expect(const char *what, const uint32_t want[16])
{
    char path[512] = "";
    uint8_t png[256];
    const int n = files(path, 0);
    FILE *f = n == 1 ? fopen(path, "rb") : NULL;
    const size_t got = f ? fread(png, 1, sizeof png, f) : 0;
    if (f) fclose(f);
    files(NULL, 1);
    if (got < 48 + 66 || memcmp(png + 1, "PNG", 3) || memcmp(png + 37, "IDAT", 4) || !strstr(path, "_8x2.png")) {
        printf("%s: %d files\n", what, n); good = 0; return;
    }
    const uint8_t *raw = png + 48;   /* signature 8, IHDR 25, IDAT head 8, zlib 2, block 5 */
    for (unsigned i = 0; i < 16; i++) {
        const uint8_t *p = raw + i / 8 * 33 + 1 + i % 8 * 4;
        const uint32_t c = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];   /* RGBA */
        if (c != want[i]) { printf("%s: pixel %u is %08x, not %08x\n", what, i, (unsigned)c, (unsigned)want[i]); good = 0; return; }
    }
}

static void texture(const uint8_t *bytes, unsigned n)
{
    memset(machine.state.vdp1 + 0x1000, 0, 32);
    memcpy(machine.state.vdp1 + 0x1000, bytes, n);
}

enum { T = 0, R = 0xf80000ffu, G = 0x00f800ffu, B = 0x0000f8ffu };

static void run(void)
{
    static const uint8_t nibbles[8] = {0x01, 0x2f, 0x1f, 0x12, 0x00, 0x00, 0x00, 0x00};
    /* mode 1, look up table at 0x2000: RGB entries, and one through the colour RAM; the second end code ends the row */
    texture(nibbles, 8);
    vram(0x2000, 0x801f); vram(0x2002, 0x83e0); vram(0x2004, 0x0003); vram(0x201e, 0xfc00);
    draw(0x0008, 0x2000 / 8);
    expect("mode 1", (const uint32_t[16]){T, G, B, T, G, T, T, T});
    draw(0x0088, 0x2000 / 8);                         /* ECD: code 15 is a colour */
    expect("mode 1 ECD", (const uint32_t[16]){T, G, B, B, G, B, G, B});
    /* mode 0: colour bank 0x0100 through the colour RAM; SPD shows code 0 */
    draw(0x0000, 0x0100);
    expect("mode 0", (const uint32_t[16]){T, R, G, T, R, T, T, T});
    draw(0x0040, 0x0100);
    expect("mode 0 SPD", (const uint32_t[16]){B, R, G, T, R, T, T, T, B, B, B, B, B, B, B, B});
    static const uint8_t bytes[16] = {0x00, 0x01, 0x41, 0x81, 0xff, 0x01, 0xff, 0x01};
    texture(bytes, 16);
    draw(0x0010, 0x0100);
    expect("mode 2", (const uint32_t[16]){T, R, R, R, T, R, T, T});
    draw(0x0018, 0x0100);
    expect("mode 3", (const uint32_t[16]){T, R, G, R, T, R, T, T});
    draw(0x0020, 0x0100);
    expect("mode 4", (const uint32_t[16]){T, R, G, B, T, R, T, T});
    static const uint8_t words[12] = {0x80, 0x1f, 0x00, 0x00, 0x7f, 0xff, 0x83, 0xe0, 0x7f, 0xff, 0x80, 0x1f};
    texture(words, 12);
    draw(0x0028, 0);
    expect("mode 5", (const uint32_t[16]){R, T, T, G, T, T});
    /* once: the same texture again writes nothing, a new palette writes another one */
    draw(0x0028, 0);
    check(files(NULL, 0) == 0, "texture written twice");
    texture(bytes, 16);
    word(machine.state.cram, 0x101 * 2, 0x7fff);
    draw(0x0020, 0x0100);
    check(files(NULL, 1) == 1, "new palette not written");
    word(machine.state.cram, 0x101 * 2, 0x001f);
}

int main(void)
{
    setenv("SATURN_TEXDUMP", DIR_NAME, 1);
    files(NULL, 1);
    memset(&machine, 0, sizeof machine);
    word(machine.state.vdp2_regs, 0xe0, 0x0020);                     /* sprite type 0, RGB allowed */
    word(machine.state.cram, 0x100 * 2, 0x7c00);                     /* bank 0x100: blue, red, green, blue */
    word(machine.state.cram, 0x101 * 2, 0x001f);
    word(machine.state.cram, 0x102 * 2, 0x03e0);
    word(machine.state.cram, 0x141 * 2, 0x03e0);
    word(machine.state.cram, 0x181 * 2, 0x7c00);
    word(machine.state.cram, 0x10f * 2, 0x7c00);
    word(machine.state.cram, 3 * 2, 0x7c00);
    run();
    check(saturn_vdp1_thread(&machine, 1), "no drawing thread");
    word(machine.state.cram, 0x101 * 2, 0x1234);                     /* a palette not met yet */
    draw(0x0020, 0x0100);
    saturn_vdp1_thread(&machine, 0);
    check(files(NULL, 1) == 1, "not written with the drawing thread");
    printf("%s\n", good ? "good" : "WRONG");
    return !good;
}
