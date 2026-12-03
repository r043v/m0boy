#include "saturn_image.h"
#include "saturn_vdp.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int read_number(const char *arg, uint32_t *value)
{
    char *end;
    errno = 0;
    const unsigned long v = strtoul(arg, &end, 0);
    if (errno || *end || end == arg || v > UINT32_MAX) return 0;
    *value = (uint32_t)v;
    return 1;
}

// Optional HLE BIOS work-area seed (deepeel's bios_hle.c); linked in by the developer build only.
extern void dp_saturn_hle_seed(void *context, void (*write32)(void *context, uint32_t address, uint32_t value)) __attribute__((weak));
static void hle_write32(void *context, uint32_t address, uint32_t value)
{
    for (unsigned i = 0; i < 4; i++) saturn_poke(context, address + i, (uint8_t)(value >> (24 - i * 8)));
}

static unsigned g_watch_addr;
static void watch_access(void *user, SaturnAccess access, uint32_t addr, uint8_t value)
{
    const Saturn *s = user;
    if (access == SATURN_WRITE && g_watch_addr && saturn_physical(addr) - g_watch_addr < 2)
        printf("write %08x <- %02x at pc=%08x\n", (unsigned)addr, value, (unsigned)s->state.cpu.pc);
}

int main(int argc, char **argv)
{
    uint32_t addr = 0, entry = 0, steps = 100000;
    const char *ppm = NULL, *dump = NULL;
    if (argc < 2) goto usage;
    for (int i = 2; i < argc; i += 2) {
        if (i + 1 == argc) goto usage;
        if (!strcmp(argv[i], "--dump")) { dump = argv[i + 1]; continue; }
        if (!strcmp(argv[i], "--ppm")) { ppm = argv[i + 1]; continue; }
        uint32_t *value = NULL;
        if (!strcmp(argv[i], "--load")) value = &addr;
        else if (!strcmp(argv[i], "--entry")) value = &entry;
        else if (!strcmp(argv[i], "--steps")) value = &steps;
        if (!value || !read_number(argv[i + 1], value)) goto usage;
    }

    SaturnImage image;
    char error[256];
    if (!saturn_image_open(&image, argv[1], addr, entry, error, sizeof error)) {
        fprintf(stderr, "%s\n", error);
        return 2;
    }
    Saturn *s = malloc(sizeof *s);
    if (!s || !saturn_boot(s, &image)) {
        fprintf(stderr, "cannot initialize Saturn\n");
        saturn_image_close(&image);
        free(s);
        return 2;
    }
    saturn_image_close(&image);
    uint32_t done = 0;
    if (getenv("SATURN_WATCH_ADDR")) { g_watch_addr = (unsigned)strtoul(getenv("SATURN_WATCH_ADDR"), NULL, 16); s->observe = watch_access; s->user = s; }
    if (getenv("SATURN_BOOT_SR")) s->state.cpu.sr = (uint32_t)strtoul(getenv("SATURN_BOOT_SR"), NULL, 16);
    if (getenv("SATURN_BOOT_IMS")) { const uint32_t v = (uint32_t)strtoul(getenv("SATURN_BOOT_IMS"), NULL, 16); for (int i = 0; i < 4; i++) saturn_poke(s, 0x25fe00a0u + i, v >> (24 - 8 * i)); }
    if (dp_saturn_hle_seed) { dp_saturn_hle_seed(s, hle_write32); s->state.cpu.vbr = 0x06000000u; s->state.cpu.sr = 0; }
    const int watch_sr = getenv("SATURN_WATCH_SR") != NULL;
    uint32_t last_sr = 0, shown = 0;
    while (done < steps) {
        if (watch_sr && shown < 40 && s->state.cpu.sr != last_sr) {
            printf("step %u pc=%08x sr %08x -> %08x\n", done, (unsigned)s->state.cpu.pc, (unsigned)last_sr, (unsigned)s->state.cpu.sr);
            last_sr = s->state.cpu.sr; shown++;
        }
        if (!saturn_step(s)) break;
        done++;
    }
    const SaturnCpu *c = &s->state.cpu;
    printf("steps=%" PRIu32 " pc=%08" PRIx32 " r0=%08" PRIx32
           " stop=%s fault_pc=%08" PRIx32 " opcode=%04x\n",
           done, c->pc, c->r[0], saturn_stop_name(c->stop), c->fault_pc, c->fault_opcode);
    printf("sr=%08x vbr=%08x irq_pending=%x hold=%d scu_ims=%08x scu_ist=%08x\n", (unsigned)c->sr, (unsigned)c->vbr, (unsigned)s->state.irq_pending, s->state.irq_hold,
           (unsigned)((saturn_peek(s, 0x25fe00a0) << 24) | (saturn_peek(s, 0x25fe00a1) << 16) | (saturn_peek(s, 0x25fe00a2) << 8) | saturn_peek(s, 0x25fe00a3)),
           (unsigned)((saturn_peek(s, 0x25fe00a4) << 24) | (saturn_peek(s, 0x25fe00a5) << 16) | (saturn_peek(s, 0x25fe00a6) << 8) | saturn_peek(s, 0x25fe00a7)));
    printf("r1=%08x r5=%08x\n", (unsigned)c->r[1], (unsigned)c->r[5]);
    printf("slave_on=%d slave_wait=%d slave_pc=%08x slave_sr=%08x\n", s->state.slave_on, s->state.slave_wait, (unsigned)s->state.slave.cpu.pc, (unsigned)s->state.slave.cpu.sr);
    if (dump) {   // --dump FILE: work RAM $06000000.. as raw bytes (for disassembly)
        FILE *o = fopen(dump, "wb");
        if (o) { for (uint32_t a = 0; a < 0x100000; a++) fputc(saturn_peek(s, 0x06000000u + a), o); fclose(o); }
    }
    if (ppm) {   // the current frame as drawn by the on-demand VDP renderer
        uint32_t *px = malloc(SATURN_VDP_MAX_W * SATURN_VDP_MAX_H * sizeof *px);
        unsigned w, h;
        const int off = px ? saturn_render((Saturn *)s, px, &w, &h) : 0;
        FILE *o = px ? fopen(ppm, "wb") : NULL;
        if (o) {
            fprintf(o, "P6\n%u %u\n255\n", w, h);
            for (unsigned i = 0; i < w * h; i++) { const uint8_t rgb[3] = { px[i] >> 16, px[i] >> 8, px[i] }; fwrite(rgb, 1, 3, o); }
            fclose(o);
        }
        printf("frame %llu display %s\n", (unsigned long long)s->state.frame, off < 0 ? "off" : "on");
        free(px);
    }
    const int ok = c->stop == SATURN_RUNNING || c->stop == SATURN_SLEEP;
    free(s);
    return ok ? 0 : 1;
usage:
    fprintf(stderr, "usage: saturn_host IMAGE [--load ADDR] [--entry ADDR] [--steps N]\n");
    return 2;
}
