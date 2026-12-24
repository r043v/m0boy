/* A file found in the memories where the game put it, at any offset, whole or in part. */
#include "saturn_uses.h"
#include <stdio.h>
#include <string.h>

static unsigned bad;
static void check(int ok, const char *what) { if (!ok) { printf("FAILED: %s\n", what); bad++; } }

int main(void)
{
    static uint8_t file[4096], vdp1[16384], color[4096];
    uint32_t seed = 1, found[SATURN_PLACES], video, plain;
    for (unsigned k = 0; k < sizeof file; k++) { seed = seed * 1103515245u + 12345u; file[k] = (uint8_t)(seed >> 16); }
    memset(file + 1024, 0, 512);
    SaturnUses *u = saturn_uses_new();
    check(u && saturn_uses_look(u, SATURN_PLACE_VDP1, vdp1, sizeof vdp1), "an empty memory");
    check(saturn_uses_find(u, file, sizeof file, found, &video, &plain) && !found[SATURN_PLACE_VDP1] && plain - 512 < 8, "nothing yet, 512 plain bytes and a few around");
    memcpy(vdp1 + 8192, file + 2005, 1024);      /* from an odd offset of the file */
    memcpy(color + 64, file, 256);
    check(saturn_uses_look(u, SATURN_PLACE_VDP1, vdp1, sizeof vdp1) && saturn_uses_look(u, SATURN_PLACE_COLOR, color, sizeof color), "two samples");
    memset(vdp1, 0, sizeof vdp1);
    check(saturn_uses_look(u, SATURN_PLACE_VDP1, vdp1, sizeof vdp1), "gone from the memory, not from the record");
    check(saturn_uses_find(u, file, sizeof file, found, &video, &plain), "the search");
    check(found[SATURN_PLACE_VDP1] == 1024 && found[SATURN_PLACE_COLOR] == 256 && !found[SATURN_PLACE_VDP2] && video == 1024 && plain - 512 < 8, "what went where");
    file[2005 + 40] ^= 1;
    check(saturn_uses_find(u, file, sizeof file, found, &video, &plain) && found[SATURN_PLACE_VDP1] == 1024 - 32, "one changed byte loses its block");
    saturn_uses_free(u);
    if (!bad) puts("saturn_uses: ok");
    return bad != 0;
}
