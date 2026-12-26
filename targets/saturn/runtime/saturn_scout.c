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

static int scout_put(Saturn *s, FILE *f);
int saturn_scout_write(Saturn *s, const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    const int ok = scout_put(s, f);
    return !fclose(f) && ok;
}

static int scout_put(Saturn *s, FILE *f)
{
    saturn_flush(s);
    saturn_sound_settle(s);
    saturn_vdp1_wait(s, 0); saturn_vdp1_wait(s, 1);
    const ScoutHeader h = scout_header(s);
    return fwrite(&h, sizeof h, 1, f) == 1 && fwrite(&s->state, sizeof s->state, 1, f) == 1;
}

void saturn_scout_take(Saturn *s, const SaturnState *in)
{
    saturn_vdp1_own(s, 0); saturn_vdp1_own(s, 1);   // the restored pixels are the CPU's, not a device's
    saturn_sound_settle(s);
    if (in != &s->state) memcpy(&s->state, in, s->cart_ram_enabled ? sizeof *in : offsetof(SaturnState, cart_ram));
    saturn_select(s, s->state.in_slave);
    saturn_vdp1_stored(s, 0, sizeof s->state.vdp1);
    s->vdp1_field[0] = s->vdp1_field[1] = 0;   // of the lists before: nothing to weave until the next one
    s->owed = 0;
    s->trace_valid = 0;
    s->wram_stamp++;
#ifdef SATURN_PORT
    saturn_port_reset(s);
#endif
}

int saturn_scout_load(Saturn *s, FILE *f)
{
    static const char explorer[8] = "DPSATST";   /* deepeel: 16 bytes of tag, the state (without the cartridge RAM the game does not have), then its own */
    const ScoutHeader want = scout_header(s);
    ScoutHeader h;
    SaturnState *in = malloc(sizeof *in);
    int ok = in && fread(&h, 16, 1, f) == 1;
    if (ok && !memcmp(&h, explorer, sizeof explorer)) {
        ok = fread(in, s->cart_ram_enabled ? sizeof *in : offsetof(SaturnState, cart_ram), 1, f) == 1;
    } else
        ok = ok && fread((uint8_t *)&h + 16, sizeof h - 16, 1, f) == 1 && !memcmp(&h, &want, sizeof h) &&
             fread(in, sizeof *in, 1, f) == 1 && fgetc(f) == EOF;
    if (ok) saturn_scout_take(s, in);
    free(in);
    return ok;
}

int saturn_scout_read(Saturn *s, const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    const int ok = saturn_scout_load(s, f);
    fclose(f);
    return ok;
}

unsigned saturn_scout_head(Saturn *s, uint8_t head[64])
{
    saturn_flush(s);
    saturn_sound_settle(s);
    saturn_vdp1_wait(s, 0); saturn_vdp1_wait(s, 1);
    const ScoutHeader h = scout_header(s);
    memcpy(head, &h, sizeof h);
    return sizeof h;
}
