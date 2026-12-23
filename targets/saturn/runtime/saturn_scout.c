/* Scout states: the live machine written by the native game, read by the explorer (saturn.h). */
#include "saturn.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { char magic[8]; uint32_t bytes, wram, cart; uint32_t cart_enabled; uint64_t disc_size; } ScoutHeader;

static ScoutHeader scout_header(const Saturn *s)
{
    ScoutHeader h = { "SATSCT1", sizeof(SaturnState), offsetof(SaturnState, wram), offsetof(SaturnState, cart_ram),
                      s->cart_ram_enabled, s->disc_size };
    return h;
}

int saturn_scout_write(Saturn *s, const char *path)
{
    saturn_flush(s);
    saturn_sound_settle(s);
    saturn_vdp1_wait(s, 0); saturn_vdp1_wait(s, 1);
    const ScoutHeader h = scout_header(s);
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    const int ok = fwrite(&h, sizeof h, 1, f) == 1 && fwrite(&s->state, sizeof s->state, 1, f) == 1;
    return !fclose(f) && ok;
}

int saturn_scout_read(Saturn *s, const char *path)
{
    const ScoutHeader want = scout_header(s);
    ScoutHeader h;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    SaturnState *in = malloc(sizeof *in);
    const int ok = in && fread(&h, sizeof h, 1, f) == 1 && !memcmp(&h, &want, sizeof h) &&
                   fread(in, sizeof *in, 1, f) == 1 && fgetc(f) == EOF;
    fclose(f);
    if (ok) {
        saturn_vdp1_wait(s, 0); saturn_vdp1_wait(s, 1);
        saturn_sound_settle(s);
        memcpy(&s->state, in, sizeof *in);
        saturn_select(s, s->state.in_slave);
        s->owed = 0;
        s->trace_valid = 0;
        s->wram_stamp++;
    }
    free(in);
    return ok;
}
