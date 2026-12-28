/* Saturn R4: known device accesses and a direct SCU DMA under SATURN_NATIVE_SYNC.
 *
 * The pilot probes SCU, SMPC, CD, sound and VDP registers, starts a 4 KiB DMA from
 * work RAM to VDP2 VRAM, and records the state before, during and after it.  The
 * test checks the generated direct device calls, the data re-read, flags and IRQ,
 * and the rendered picture before and after the transfer. */
#include "saturn_port.h"
#include "saturn_vdp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAIN_PC 0x06030000u
#define HANDLER_PC 0x06030400u
#define STOP_PC 0x06030800u
#define OBS 0x06050000u
#define FLAG_RUN 0x06050200u
#define FLAG_DONE 0x06050204u
#define SRC 0x06060000u
#define DST 0x05E40000u
#define SIZE 0x1000u
#define OBS_WORDS 16u

enum {
    O_BEFORE_DATA, O_BEFORE_IST, O_BEFORE_IMS, O_SMPC, O_CD, O_SOUND, O_VDP,
    O_DURING_DATA, O_DURING_IST, O_DURING_COUNT,
    O_HANDLER_RUN, O_HANDLER_DATA, O_IRQ_COUNT,
    O_AFTER_DATA, O_AFTER_IST, O_DONE
};

static uint8_t rom[0x80000];
static uint32_t render[2048u * 512u];

static uint8_t *wram(Saturn *s, uint32_t addr) {
    return s->state.wram + SATURN_WRAM_SIZE + (addr - SATURN_WRAM_H);
}
static void put16(Saturn *s, uint32_t addr, uint16_t value) {
    wram(s, addr)[0] = (uint8_t)(value >> 8);
    wram(s, addr)[1] = (uint8_t)value;
}
static void put32(Saturn *s, uint32_t addr, uint32_t value) {
    put16(s, addr, (uint16_t)(value >> 16));
    put16(s, addr + 2, (uint16_t)value);
}
static uint32_t get32(Saturn *s, uint32_t addr) {
    const uint8_t *p = wram(s, addr);
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static void obs(Saturn *s, unsigned index, uint32_t value) {
    put32(s, OBS + 4u * index, value);
}

static int check_file(const char *path, const char *needle) {
    FILE *f = fopen(path, "r");
    if (!f) { perror(path); return 1; }
    char line[4096];
    int found = 0;
    while (fgets(line, sizeof line, f)) if (strstr(line, needle)) { found = 1; break; }
    fclose(f);
    if (!found) fprintf(stderr, "%s: missing %s\n", path, needle);
    return !found;
}

static int check_code(const char *path) {
    static const char *const need[] = {
        "0x5fe0050u",   /* SCU DMA enable */
        "0x100063u",    /* SMPC SF */
        "0x589000cu",   /* CD HIRQMASK */
        "0x5a04000u",   /* sound RAM */
        "0x5f80000u",   /* VDP2 register */
        "0x5e40000u",   /* VDP2 VRAM */
        "_DEV(",        /* direct device path */
    };
    int fail = 0;
    for (unsigned i = 0; i < sizeof need / sizeof need[0]; i++) fail |= check_file(path, need[i]);
    return fail;
}

static int load_pilot(Saturn *s, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return 1; }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || size > 0x4000) { fprintf(stderr, "%s: bad size %ld\n", path, size); fclose(f); return 1; }
    uint8_t *bytes = malloc((size_t)size);
    if (!bytes || fread(bytes, 1, (size_t)size, f) != (size_t)size) { fclose(f); free(bytes); return 1; }
    fclose(f);
    memcpy(wram(s, MAIN_PC), bytes, (size_t)size);
    free(bytes);
    return 0;
}

static uint32_t pixel(const Saturn *s, unsigned x, unsigned y, unsigned *w, unsigned *h, int *ok) {
    *ok = saturn_render(s, render, w, h) == 0;
    return *ok ? render[y * *w + x] & 0xffffffu : 0;
}

int main(int argc, char **argv) {
    if (argc != 4) return 2;
    int fail = check_code(argv[1]);
    fail |= check_file(argv[2], "kind=shared");

    Saturn *s = calloc(1, sizeof *s);
    if (!s) return 2;
    s->bios = rom; s->bios_size = sizeof rom;
    saturn_reset(s, MAIN_PC, 0x06080000u);
    if (load_pilot(s, argv[3])) { free(s); return 1; }
    // IMS keeps source 9 (channel 2 end) enabled and masks the others; vector 0x49 points at the handler.
    s->state.scu[0xa0] = 0xff; s->state.scu[0xa1] = 0xff; s->state.scu[0xa2] = 0xfd; s->state.scu[0xa3] = 0xff;
    put32(s, 0x06000000u + 0x49u * 4u, HANDLER_PC);
    // VDP2 picture: display on, back screen at VRAM 0x40000.  The pre-transfer colour is red (0x001f).
    s->state.vdp2_regs[0x00] = 0x80; s->state.vdp2_regs[0x01] = 0x00;
    s->state.vdp2_regs[0xac] = 0x00; s->state.vdp2_regs[0xad] = 0x02;
    s->state.vdp2_regs[0xae] = 0x00; s->state.vdp2_regs[0xaf] = 0x00;
    for (uint32_t i = 0; i < SIZE; i += 2) {
        s->state.vdp2[0x40000u + i] = 0x00;
        s->state.vdp2[0x40000u + i + 1] = 0x1f;
    }
    // Source pattern: the first word is the blue colour (31 << 10) the transferred picture shows.
    uint8_t *source = wram(s, SRC);
    for (uint32_t i = 0; i < SIZE; i++) source[i] = (uint8_t)((i * 37u + 11u) & 0xffu);
    source[0] = 0x7c; source[1] = 0x00;
    const uint32_t first = (uint32_t)source[0] << 24 | (uint32_t)source[1] << 16 | (uint32_t)source[2] << 8 | source[3];
    uint8_t reference[SIZE];
    memcpy(reference, source, SIZE);

    unsigned w = 0, h = 0;
    int ok = 0;
    const uint32_t before_pixel = pixel(s, 10, 10, &w, &h, &ok);
    if (!ok || before_pixel != 0xf80000u) {
        fprintf(stderr, "before image: ok=%d at %u,%u pixel %06x, expected f80000\n", ok, w, h, before_pixel);
        fail = 1;
    }

    saturn_port_test_reset(s);
    saturn_select(s, 0);
    SaturnCpu *c = &s->sh->cpu;
    c->pc = MAIN_PC; c->vbr = 0x06000000u; c->sr = 0; c->r[15] = 0x06080000u;
    const uint32_t ran = saturn_run(s, 0xffffffffu, 1);
    const uint32_t after_pixel = pixel(s, 10, 10, &w, &h, &ok);
    if (!ok || after_pixel != 0x0000f8u) {
        fprintf(stderr, "after image: ok=%d at %u,%u pixel %06x, expected 0000f8\n", ok, w, h, after_pixel);
        fail = 1;
    }

    const uint32_t o[OBS_WORDS] = {
        get32(s, OBS + 4 * O_BEFORE_DATA), get32(s, OBS + 4 * O_BEFORE_IST), get32(s, OBS + 4 * O_BEFORE_IMS),
        get32(s, OBS + 4 * O_SMPC), get32(s, OBS + 4 * O_CD), get32(s, OBS + 4 * O_SOUND), get32(s, OBS + 4 * O_VDP),
        get32(s, OBS + 4 * O_DURING_DATA), get32(s, OBS + 4 * O_DURING_IST), get32(s, OBS + 4 * O_DURING_COUNT),
        get32(s, OBS + 4 * O_HANDLER_RUN), get32(s, OBS + 4 * O_HANDLER_DATA), get32(s, OBS + 4 * O_IRQ_COUNT),
        get32(s, OBS + 4 * O_AFTER_DATA), get32(s, OBS + 4 * O_AFTER_IST), get32(s, OBS + 4 * O_DONE),
    };
    const uint32_t total = s->state.irqlog_total[0];
    unsigned irq_source = 99, irq_vector = 0, irq_level = 0, irq_clock = 0;
    if (total) {
        const uint8_t *e = s->state.irqlog[0][(total - 1u) & 255u];
        irq_clock = (uint32_t)e[0] | (uint32_t)e[1] << 8 | (uint32_t)e[2] << 16 | (uint32_t)e[3] << 24;
        irq_vector = (unsigned)e[8] | (unsigned)e[9] << 8;
        irq_source = e[10]; irq_level = e[12];
    }
    printf("dev probe: before=%08x ist=%08x ims=%08x smpc=%u cd=%04x sound=%04x vdp=%04x\n",
           o[O_BEFORE_DATA], o[O_BEFORE_IST], o[O_BEFORE_IMS], o[O_SMPC], o[O_CD], o[O_SOUND], o[O_VDP]);
    printf("dev transfer: during=%08x ist=%08x count=%u bar_after=%08x handler=%u/%08x irqs=%u\n",
           o[O_DURING_DATA], o[O_DURING_IST], o[O_DURING_COUNT], o[O_AFTER_DATA],
           o[O_HANDLER_RUN], o[O_HANDLER_DATA], o[O_IRQ_COUNT]);
    printf("dev irq: total=%u source=%u vector=%02x level=%u clock=%u; image %06x -> %06x; steps=%u\n",
           total, irq_source, irq_vector, irq_level, irq_clock, before_pixel, after_pixel, ran);
    if (o[O_BEFORE_DATA] != 0x001f001fu) { fprintf(stderr, "before data %08x\n", o[O_BEFORE_DATA]); fail = 1; }
    if (o[O_BEFORE_IST] & 0x200u) { fprintf(stderr, "IST end bit set before transfer: %08x\n", o[O_BEFORE_IST]); fail = 1; }
    if (o[O_BEFORE_IMS] != 0xfffffdffu) { fprintf(stderr, "IMS %08x\n", o[O_BEFORE_IMS]); fail = 1; }
    if (o[O_SMPC] != 1u) { fprintf(stderr, "SMPC SF read %u\n", o[O_SMPC]); fail = 1; }
    if (o[O_CD] != 0x10u) { fprintf(stderr, "CD mask read %04x\n", o[O_CD]); fail = 1; }
    if (o[O_SOUND] != 0x1234u) { fprintf(stderr, "sound RAM read %04x\n", o[O_SOUND]); fail = 1; }
    if (o[O_VDP] != 0x4321u) { fprintf(stderr, "VDP2 VRAM read %04x\n", o[O_VDP]); fail = 1; }
    if (o[O_DURING_DATA] != first) { fprintf(stderr, "during data %08x, expected %08x\n", o[O_DURING_DATA], first); fail = 1; }
    if (o[O_DURING_IST] & 0x200u) { fprintf(stderr, "IST end bit set during transfer: %08x\n", o[O_DURING_IST]); fail = 1; }
    if (o[O_DURING_COUNT] != 0u) { fprintf(stderr, "IRQ count during transfer %u\n", o[O_DURING_COUNT]); fail = 1; }
    if (o[O_HANDLER_RUN] != 1u) { fprintf(stderr, "handler did not see running flag: %u\n", o[O_HANDLER_RUN]); fail = 1; }
    if (o[O_HANDLER_DATA] != first) { fprintf(stderr, "handler data %08x, expected %08x\n", o[O_HANDLER_DATA], first); fail = 1; }
    if (o[O_IRQ_COUNT] != 1u) { fprintf(stderr, "end IRQ count %u\n", o[O_IRQ_COUNT]); fail = 1; }
    if (o[O_AFTER_DATA] != first) { fprintf(stderr, "after data %08x, expected %08x\n", o[O_AFTER_DATA], first); fail = 1; }
    if (o[O_AFTER_IST] & 0x200u) { fprintf(stderr, "IST end bit set after ack: %08x\n", o[O_AFTER_IST]); fail = 1; }
    if (o[O_DONE] != 0x600du) { fprintf(stderr, "done marker %08x\n", o[O_DONE]); fail = 1; }
    if (total != 1u || irq_source != 9u || irq_vector != 0x49u || irq_level != 6u || irq_clock <= 2048u) {
        fprintf(stderr, "end IRQ: total=%u source=%u vector=%02x level=%u clock=%u\n",
                total, irq_source, irq_vector, irq_level, irq_clock);
        fail = 1;
    }
    if (memcmp(s->state.vdp2 + 0x40000u, reference, SIZE) || memcmp(source, reference, SIZE)) {
        fprintf(stderr, "VDP2 VRAM copy or source differs\n");
        fail = 1;
    }
    if (get32(s, FLAG_RUN) != 1u || get32(s, FLAG_DONE) != 1u) {
        fprintf(stderr, "flags run=%u done=%u\n", get32(s, FLAG_RUN), get32(s, FLAG_DONE));
        fail = 1;
    }
    free(s);
    if (fail) return 1;
    puts("saturn dev: ok");
    return 0;
}
