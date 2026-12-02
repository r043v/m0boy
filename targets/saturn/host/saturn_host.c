#include "saturn_image.h"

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

int main(int argc, char **argv)
{
    uint32_t addr = 0, entry = 0, steps = 100000;
    if (argc < 2) goto usage;
    for (int i = 2; i < argc; i += 2) {
        if (i + 1 == argc) goto usage;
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
    while (done < steps && saturn_step(s)) done++;
    const SaturnCpu *c = &s->state.cpu;
    printf("steps=%" PRIu32 " pc=%08" PRIx32 " r0=%08" PRIx32
           " stop=%s fault_pc=%08" PRIx32 " opcode=%04x\n",
           done, c->pc, c->r[0], saturn_stop_name(c->stop), c->fault_pc, c->fault_opcode);
    const int ok = c->stop == SATURN_RUNNING || c->stop == SATURN_SLEEP;
    free(s);
    return ok ? 0 : 1;
usage:
    fprintf(stderr, "usage: saturn_host IMAGE [--load ADDR] [--entry ADDR] [--steps N]\n");
    return 2;
}
