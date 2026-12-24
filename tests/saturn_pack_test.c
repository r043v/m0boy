/* A made-up disc through saturn_pack and back: usage saturn_pack_test TOOL DIRECTORY
 * 1. every kind of sector, and damaged ones, reads the same from the CUE, from the lossless pack, from the pack inside
 *    an executable and from the unpacked BIN files;
 * 2. the audio track comes out of the CD block and the SCSP, at the right pitch and place, also from Opus;
 * 3. a truncated or altered pack is refused or read as zero, without a crash. */
#include "saturn_devices.h"
#include "saturn_image.h"
#include "saturn_pack.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { DATA = 200, XA = 150, MUSIC = 300, GAP = 150, INDEX = 60 };
#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "failed line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

static uint32_t seed = 1;
static uint8_t noise(void) { seed = seed * 1103515245u + 12345u; return (uint8_t)(seed >> 16); }
static uint8_t data[DATA][SATURN_RAW], xa[XA][SATURN_RAW], music[MUSIC][SATURN_RAW];
static Saturn s;
static int16_t heard[400000][2];
static unsigned heard_count;
static void hear(void *user, int16_t l, int16_t r)
{
    (void)user;
    if (heard_count < 400000) { heard[heard_count][0] = l; heard[heard_count++][1] = r; }
}

static int16_t tone(unsigned n, unsigned channel)   /* starts 100 sectors into the track */
{
    return n < 100 * SATURN_CDDA_SAMPLES ? 0 : (int16_t)(9000 * sin(n * (channel ? 0.05 : 0.031)));
}

static void make(void)
{
    static uint8_t user[4 + 2324];
    for (unsigned i = 0; i < DATA; i++) {
        for (unsigned k = 0; k < 2048; k++) user[k] = i & 1 ? noise() : (uint8_t)(k + i);
        if (!i) {
            memset(user, 0, 256);
            memcpy(user, "SEGA SEGASATURN ", 16);
            user[0xe2] = 0x10;   /* a system area of $1000 bytes and no first file */
        }
        saturn_sector_rebuild(SATURN_SECTOR_MODE1, user, 150 + i, data[i], 1);
    }
    for (unsigned i = 0; i < XA; i++) {
        for (unsigned k = 0; k < sizeof user; k++) user[k] = noise();
        const unsigned mode = SATURN_SECTOR_FORM1 + i % 3;
        user[2] = mode == SATURN_SECTOR_FORM1 ? 0x08 : 0x28;
        saturn_sector_rebuild(mode, user, 150 + DATA + GAP + i, xa[i], 1);
    }
    data[7][100] ^= 1;      /* wrong check codes, a wrong address, no sector at all */
    xa[9][2300] ^= 1;
    data[70][13] ^= 1;
    memset(xa[20], 0, SATURN_RAW);
    for (unsigned n = 0; n < MUSIC * SATURN_CDDA_SAMPLES; n++)
        for (unsigned c = 0; c < 2; c++) {
            const int16_t v = tone(n, c);
            uint8_t *at = music[n / SATURN_CDDA_SAMPLES] + n % SATURN_CDDA_SAMPLES * 4 + c * 2;
            at[0] = (uint8_t)v;
            at[1] = (uint8_t)((uint16_t)v >> 8);
        }
}

static int save(const char *path, const void *bytes, size_t size, const char *how)
{
    FILE *f = fopen(path, how);
    const int good = f && fwrite(bytes, 1, size, f) == size;
    return f && !fclose(f) && good;
}

/* exact 0: what the readers of the game see, 1: every byte.  The unpacked CUE holds plain files. */
static int same(const char *path, int exact)
{
    SaturnImage image;
    char error[256] = "";
    if (!saturn_image_open(&image, path, 0, 0, error, sizeof error)) { fprintf(stderr, "%s\n", error); return 0; }
    const SaturnToc *toc = &image.toc;
    if (exact && toc->pack) saturn_pack_exact(toc->pack);
    int good = toc->count == 3 && toc->track[0] == 0x41000096u && toc->track[1] == (0x41000000u | (150 + DATA + GAP + INDEX)) &&
               toc->track[2] == (0x01000000u | (150 + DATA + GAP + XA + INDEX)) && toc->lead_out == 150 + DATA + GAP + XA + MUSIC &&
               toc->mode2_index == INDEX && image.disc_size == sizeof data && toc->mode2_size == sizeof xa;
    for (unsigned k = DATA + XA; good && k--;) {   /* backwards: any order must do */
        const uint8_t *want = k < DATA ? data[k] : xa[k - DATA];
        const uint8_t *got = k < DATA ? image.disc + k * SATURN_RAW : toc->mode2_bin + (k - DATA) * SATURN_RAW;
        saturn_disc_need(toc, got, SATURN_RAW);
        good = !memcmp(got, want, exact ? SATURN_RAW : want[15] == 2 ? 2072 : 2064);
        if (!good) fprintf(stderr, "%s: sector %u differs\n", path, k);
    }
    for (unsigned k = 0; good && k < MUSIC; k++) {
        int16_t pcm[SATURN_CDDA_SAMPLES * 2];
        good = saturn_cdda_sector(toc, 150 + DATA + GAP + XA + k, pcm);
        for (unsigned n = 0; good && n < SATURN_CDDA_SAMPLES * 2; n++) good = pcm[n] == tone(k * SATURN_CDDA_SAMPLES + n / 2, n & 1);
        if (!good) fprintf(stderr, "%s: audio sector %u differs\n", path, k);
    }
    saturn_image_close(&image);
    return good;
}

/* Plays the audio track: Play Disc, then the sound clock. */
static unsigned lossless_start;   /* where the tone begins: a lossy track spreads its first samples, so it is held to that place */
static int listen(const char *path, double worst)
{
    SaturnImage image;
    char error[256];
    if (!saturn_image_open(&image, path, 0, 0, error, sizeof error)) { fprintf(stderr, "%s\n", error); return 0; }
    memset(&s, 0, sizeof s);
    if (!saturn_boot(&s, &image)) return 0;
    s.audio = hear;
    heard_count = 0;
    s.state.snd.on = 1;
    s.state.sound[3] = s.state.sound[6] = 0;
    s.state.sound[0x100] = 0x60; s.state.sound[0x101] = 0xfe;   /* the 68000 loops on the spot */
    s.state.sound[1] = 0x01; s.state.sound[6] = 0x01;
    s.state.scsp[0x401] = 15;
    s.state.scsp[16 * 0x20 + 0x17] = 0xff;    /* EXTS0 full left, EXTS1 full right */
    s.state.scsp[17 * 0x20 + 0x17] = 0xef;
    s.state.cdb.pend_fad = image.toc.track[2] & 0xffffffu;
    s.state.cdb.pend_count = MUSIC - INDEX;
    s.state.cdb.status = 3;
    for (unsigned k = 0; k < 60000000u / 64; k++) { saturn_cd_advance(&s, 64); saturn_snd_tick(&s, 64); }
    /* the tone starts 40 sectors in, whatever the wait before the first sector */
    unsigned start = 0;
    while (start < heard_count && abs(heard[start][0]) < 200 && abs(heard[start][1]) < 200) start++;
    if (lossless_start && start < heard_count) start = lossless_start;
    double best = 1e9;
    for (int shift = -16; shift <= 16; shift++) {
        double off = 0, all = 0;
        for (unsigned n = 2000; n < 60000 && start + n < heard_count; n++)
            for (unsigned c = 0; c < 2; c++) {
                const double want = tone(100 * SATURN_CDDA_SAMPLES + n + (unsigned)(shift + 16) - 16u, c), got = heard[start + n][c];
                off += (want - got) * (want - got);
                all += want * want;
            }
        if (all && off / all < best) best = off / all;
    }
    saturn_image_close(&image);
    if (start == heard_count)
        fprintf(stderr, "silence: next sector %u, %u left, status %x, %u waiting, EXTS %d %d, routes %02x %02x, volume %02x\n",
                s.state.cdb.pend_fad, s.state.cdb.pend_count, s.state.cdb.status, s.cdda.count, s.state.scsp_dsp.exts[0],
                s.state.scsp_dsp.exts[1], s.state.scsp[0x217], s.state.scsp[0x237], s.state.scsp[0x401]);
    printf("%s: %u samples, tone from %u, error %.6f\n", path, heard_count, start, best);
    return start > 39 * SATURN_CDDA_SAMPLES && start < 45 * SATURN_CDDA_SAMPLES && best < worst;
}

static int run(const char *tool, const char *args)
{
    char line[4096];
    snprintf(line, sizeof line, "\"%s\" %s > pack.log 2>&1", tool, args);
    return !system(line);
}

/* The usual form of a home-made disc: an ISO and WAVE files, here with a chunk before the samples and half a sector too many. */
static int home_made(const char *tool)
{
    static uint8_t iso[DATA][2048], wav[12 + 24 + 8 + 6 + 8 + sizeof music + 1000];
    static const uint8_t head[] = {
        'R','I','F','F', 0,0,0,0, 'W','A','V','E', 'f','m','t',' ', 16,0,0,0, 1,0, 2,0, 0x44,0xac,0,0, 0x10,0xb1,2,0, 4,0, 16,0,
        'L','I','S','T', 5,0,0,0, 1,2,3,4,5,0, 'd','a','t','a' };
    for (unsigned i = 0; i < DATA; i++) memcpy(iso[i], data[i] + 16, 2048);
    const uint32_t bytes = sizeof music + 1000;
    memset(wav, 0x55, sizeof wav);
    memcpy(wav, head, sizeof head);
    for (unsigned i = 0; i < 4; i++) wav[sizeof head + i] = (uint8_t)(bytes >> 8 * i);
    memcpy(wav + sizeof head + 4, music, sizeof music);
    static const char cue[] =
        "FILE \"home.iso\" BINARY\n  TRACK 01 MODE1/2048\n    INDEX 01 00:00:00\n    POSTGAP 00:02:00\n"
        "FILE \"home.wav\" WAVE\n  TRACK 02 AUDIO\n    PREGAP 00:02:00\n    INDEX 01 00:00:00\n"
        "FILE \"home.wav\" WAVE\n  TRACK 03 AUDIO\n    INDEX 01 00:00:00\n";
    if (sizeof head + 4 + bytes != sizeof wav) return 0;
    if (!save("home.iso", iso, sizeof iso, "wb") || !save("home.wav", wav, sizeof wav, "wb") ||
        !save("home.cue", cue, sizeof cue - 1, "wb") || !run(tool, "home.cue home.satpack --audio pcm")) return 0;
    for (unsigned form = 0; form < 2; form++) {
        SaturnImage image;
        char error[256] = "";
        if (!saturn_image_open(&image, form ? "home.satpack" : "home.cue", 0, 0, error, sizeof error)) { fprintf(stderr, "%s\n", error); return 0; }
        const SaturnToc *toc = &image.toc;
        const uint32_t second = 150 + DATA + GAP, third = second + MUSIC;
        int good = toc->count == 3 && toc->track[1] == (0x01000000u | second) && toc->track[2] == (0x01000000u | third) &&
                   toc->lead_out == third + MUSIC && image.disc_size == (size_t)DATA * image.sector_size;
        for (unsigned k = 0; good && k < DATA; k++) {
            const uint8_t *got = image.disc + (size_t)k * image.sector_size + image.sector_header;
            saturn_disc_need(toc, got, 2048);
            good = !memcmp(got, iso[k], 2048);
        }
        for (unsigned k = 0; good && k < 2 * MUSIC; k++) {
            int16_t pcm[SATURN_CDDA_SAMPLES * 2];
            good = saturn_cdda_sector(toc, second + k, pcm);
            for (unsigned n = 0; good && n < SATURN_CDDA_SAMPLES * 2; n++)
                good = pcm[n] == tone(k % MUSIC * SATURN_CDDA_SAMPLES + n / 2, n & 1);
        }
        saturn_image_close(&image);
        if (!good) { fprintf(stderr, "home-made disc, form %u\n", form); return 0; }
    }
    wav[24] = 0x22; wav[25] = 0x56;   /* 22 050 Hz is no CD audio: refused, not played at the wrong pitch */
    SaturnImage image;
    char error[256];
    return save("home.wav", wav, sizeof wav, "wb") && !saturn_image_open(&image, "home.cue", 0, 0, error, sizeof error);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    make();
    CHECK(save("track1.raw", data, sizeof data, "wb") && save("track2.raw", xa, sizeof xa, "wb") && save("track3.raw", music, sizeof music, "wb"));
    static const char cue[] =
        "FILE \"track1.raw\" BINARY\n  TRACK 01 MODE1/2352\n    INDEX 01 00:00:00\n"
        "FILE \"track2.raw\" BINARY\n  TRACK 02 MODE2/2352\n    PREGAP 00:02:00\n    INDEX 00 00:00:00\n    INDEX 01 00:00:60\n"
        "FILE \"track3.raw\" BINARY\n  TRACK 03 AUDIO\n    INDEX 00 00:00:00\n    INDEX 01 00:00:60\n";
    CHECK(save("synthetic.cue", cue, sizeof cue - 1, "wb"));
    CHECK(same("synthetic.cue", 1));
    CHECK(run(argv[1], "synthetic.cue lossless.satpack --audio pcm"));
    CHECK(saturn_pack_probe("lossless.satpack") && !saturn_pack_probe("synthetic.cue"));
    CHECK(same("lossless.satpack", 0) && same("lossless.satpack", 1));
    CHECK(run(argv[1], "--unpack lossless.satpack ."));
    CHECK(same("disc.cue", 1));

    CHECK(home_made(argv[1]));

    /* inside an executable, and again in place of the disc it holds */
    char args[4200];
    snprintf(args, sizeof args, "synthetic.cue one.bin --audio pcm --exe \"%s\"", argv[1]);
    CHECK(run(argv[1], args) && same("one.bin", 1));
    CHECK(run(argv[1], "synthetic.cue two.bin --audio pcm --exe one.bin"));
    FILE *a = fopen("one.bin", "rb"), *b = fopen("two.bin", "rb");
    CHECK(a && b);
    int x, y;
    do { x = getc(a); y = getc(b); } while (x == y && x != EOF);
    fclose(a); fclose(b);
    CHECK(x == y);
    /* a finished pack goes into a player, and out of it, without the disc */
    snprintf(args, sizeof args, "lossless.satpack three.bin --exe \"%s\"", argv[1]);
    CHECK(run(argv[1], args) && same("three.bin", 1));
    CHECK(run(argv[1], "three.bin out.satpack") && same("out.satpack", 1) && !run(argv[1], "out.satpack bad.satpack --level 3"));
    CHECK(run("./one.bin", "--unpack lossless.satpack ."));   /* the executable still runs */

    CHECK(listen("synthetic.cue", 1e-9));
    while (abs(heard[lossless_start][0]) < 200 && abs(heard[lossless_start][1]) < 200) lossless_start++;
    CHECK(listen("lossless.satpack", 1e-9));
#ifdef SATURN_OPUS
    CHECK(run(argv[1], "synthetic.cue opus.satpack --audio opus"));
    CHECK(listen("opus.satpack", 0.01));
#endif

    /* damage: every outcome but a crash or a wrong table is fine */
    FILE *f = fopen("lossless.satpack", "rb");
    CHECK(f && !fseek(f, 0, SEEK_END));
    const size_t size = (size_t)ftell(f);
    uint8_t *pack = malloc(size), *hurt = malloc(size);
    rewind(f);
    CHECK(pack && hurt && fread(pack, 1, size, f) == size);
    fclose(f);
    CHECK(save("hurt.satpack", pack, size / 2, "wb"));
    SaturnImage image;
    char error[256];
    CHECK(!saturn_image_open(&image, "hurt.satpack", 0, 0, error, sizeof error));
    for (unsigned round = 0; round < 300; round++) {
        memcpy(hurt, pack, size);
        const size_t span = round & 1 ? 400 : size;
        for (unsigned k = 0; k < 4; k++) hurt[(noise() | noise() << 8 | noise() << 16) % span] = noise();
        CHECK(save("hurt.satpack", hurt, size, "wb"));
        if (!saturn_image_open(&image, "hurt.satpack", 0, 0, error, sizeof error)) continue;
        int16_t pcm[SATURN_CDDA_SAMPLES * 2];
        saturn_disc_need(&image.toc, image.disc, image.disc_size);
        saturn_disc_need(&image.toc, image.toc.mode2_bin, image.toc.mode2_size);
        for (unsigned k = 0; k < 1200; k += 7) saturn_cdda_sector(&image.toc, k, pcm);
        saturn_image_close(&image);
    }
    puts("saturn_pack: ok");
    return 0;
}
