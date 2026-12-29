#include "neogeo.h"
#include "ng_wake_image.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "failed: %s\n", #x); return 1; } } while (0)
static uint32_t events[8][4], count, samples;
static int16_t pcm[4096][2];

/* Capture at vector entry without enabling the single-step observer. */
void ng_test_irq(NgMachine *m, unsigned level)
{
    NgMainState cpu;
    ng_main_state(m, &cpu);
    if (count < 8) {
        events[count][0] = level;
        events[count][1] = cpu.cycles;
        events[count][2] = cpu.instructions;
        events[count][3] = cpu.pc;
    }
    ++count;
}

static void sample(void *user, int16_t left, int16_t right)
{
    (void)user;
    if (samples < 4096) {
        pcm[samples][0] = left;
        pcm[samples][1] = right;
    }
    ++samples;
}

int main(void)
{
    static uint8_t p[0x20000];
    static const uint8_t z[0x20000] = {
        0xf3, 0x3e, 8, 0xd3, 4, 0x06, 0x40, 0x10, 0xfe,
        0x3e, 15, 0xd3, 5, 0x76 /* SSG channel A */
    };
    ng_wake_image(p);
    NgRom program = {p, sizeof p};
    NgRoms roms = {.p = program, .bios = program, .m = {z, sizeof z}};
    NgMachine *m = ng_create(&roms);
    CHECK(m);
    ng_pcm(m, sample, NULL);
    ng_bios_hle_set_sr(m, 0x2000);
    NgState *s = ng_state(m);
    s->irq = 0;
    s->vmode = 0x10;
    const char *path = getenv("NG_WAKE_TRACE");
    FILE *f = path ? fopen(path, "wb") : NULL;
    CHECK(!path || f);
    for (unsigned i = 0; i < 4; ++i) {
        samples = count = 0;
        memset(events, 0, sizeof events);
        s->raster_at = s->cycle + 12345 + i;
        CHECK(ng_frame(m));
        CHECK(count == (i ? 2 : 1));
        CHECK(events[count - 1][0] == 2 && events[count - 1][3] == 0x110);
        CHECK(!i || events[0][0] == 1);
        CHECK(samples && samples <= 4096);
        unsigned audible = 0;
        for (unsigned j = 0; j < samples; ++j) audible |= pcm[j][0] || pcm[j][1];
        CHECK(audible);
        if (f) {
            uint64_t hash = ng_state_hash(m);
            CHECK(fwrite(events, sizeof events, 1, f) == 1);
            CHECK(fwrite(&hash, sizeof hash, 1, f) == 1);
            CHECK(fwrite(&samples, sizeof samples, 1, f) == 1);
            CHECK(fwrite(pcm, 4, samples, f) == samples);
        }
    }
    uint64_t stats[4];
    ng_code_stats(m, stats);
    CHECK(stats[0] && !stats[1]);
    CHECK((ng_wait_skipped(m) != 0) == !getenv("NG_M68K_COUNTED"));
    if (f) CHECK(!fclose(f));
    ng_destroy(m);
    return 0;
}
