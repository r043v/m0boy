/* Coverage map of the instructions met. One that follows a sleep runs in the
   step that wakes, hence is noted while the processor still sleeps. */
#include "gba_core.h"
#include <stdio.h>

void gba_code_add(GbaCode *code, const GbaBus *g)
{
    uint32_t pc = g->cpu.r[15], at;
    unsigned thumb = g->cpu.cpsr & A4_T ? 1 : 0;
    if (gba_in_cart(pc)) at = (pc & 0x1ffffff) >> 1;
    else if (pc >> 24 == 3) at = (pc & 0x7fff) >> 1;
    else if (pc >> 24 == 2) at = 0x4000 + ((pc & 0x3ffff) >> 1);
    else if (pc < 0x4000 && g->bios) at = GBA_CODE_RAM + (pc >> 1);
    else return;
    if (!gba_in_cart(pc)) {
        const uint8_t *p = pc < 0x4000 ? g->bios + pc
                         : pc >> 24 == 3 ? g->iwram + (pc & 0x7fff) : g->ewram + (pc & 0x3ffff);
        code->word[at][thumb] = gba_load(p, thumb ? 2 : 4);
        at += GBA_CODE_ROM;
    }
    if (code->seen[at] & (1 + thumb)) return;
    code->seen[at] |= (uint8_t)(1 + thumb);
    if (code->found) code->found(code, at, thumb);
}

void gba_code_line(const GbaCode *code, uint32_t i, unsigned thumb, char *line, size_t room)
{
    unsigned size = thumb ? 2 : 4;
    const char *mode = thumb ? "thumb" : "arm";
    if (i < GBA_CODE_ROM) {
        snprintf(line, room, "%x %u natural %s", (unsigned)(2 * i), size, mode);
        return;
    }
    /* Offsets from the base wrap to 32 bits. */
    uint32_t at = i - GBA_CODE_ROM;
    uint32_t offset = at >= GBA_CODE_RAM ? 0xf8000000u + 2 * (at - GBA_CODE_RAM) :
                      at < 0x4000 ? 0xfb000000u + 2 * at : 0xfa000000u + 2 * (at - 0x4000);
    snprintf(line, room, "%x %u natural %s %x", (unsigned)offset, size, mode,
             (unsigned)code->word[at][thumb]);
}

int gba_code_save(const GbaCode *code, const char *path)
{
    FILE *f = fopen(path, "w");
    if (!f) return 0;
    fprintf(f, "base 08000000\n");
    for (uint32_t i = 0; i < GBA_CODE_ROM + GBA_CODE_RAM + GBA_CODE_BIOS; ++i)
        for (unsigned thumb = 0; thumb < 2; ++thumb) {
            if (!(code->seen[i] & (1 + thumb))) continue;
            char line[64];
            gba_code_line(code, i, thumb, line, sizeof line);
            fprintf(f, "%s\n", line);
        }
    return !fclose(f);
}
