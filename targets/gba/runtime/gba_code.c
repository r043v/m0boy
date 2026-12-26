/* Coverage map of the instructions met. One that follows a sleep runs in the
   step that wakes, hence is noted while the processor still sleeps. */
#include "gba_core.h"
#include <stdio.h>
#include <stdlib.h>

void gba_code_clear_word(GbaCode *code, uint32_t at, unsigned thumb)
{
    GbaVariant *v = code->variants[at][thumb];
    while (v) {
        GbaVariant *next = v->next;
        free(v);
        v = next;
    }
    code->variants[at][thumb] = NULL;
    code->seen[GBA_CODE_ROM + at] &= (uint8_t)~(1u << thumb);
}

void gba_code_free(GbaCode *code)
{
    if (!code) return;
    for (unsigned i = 0; i < GBA_CODE_RAM + GBA_CODE_BIOS; ++i)
        for (unsigned mode = 0; mode < 2; ++mode)
            if (code->variants[i][mode]) gba_code_clear_word(code, i, mode);
    free(code);
}

void gba_code_record_word(GbaCode *code, uint32_t at, unsigned thumb, uint32_t word)
{
    if (code->seen[GBA_CODE_ROM + at] & (1u << thumb)) {
        if (code->word[at][thumb] == word) return;
        GbaVariant **head = &code->variants[at][thumb];
        for (GbaVariant *v = *head; v; v = v->next)
            if (v->word == word) return;
        GbaVariant *v = malloc(sizeof *v);
        if (!v) { perror("GBA instruction coverage"); exit(EXIT_FAILURE); }
        *v = (GbaVariant){code->word[at][thumb], *head};
        *head = v;
    }
    code->word[at][thumb] = word;
    code->seen[GBA_CODE_ROM + at] |= (uint8_t)(1u << thumb);
    if (code->found) code->found(code, GBA_CODE_ROM + at, thumb);
}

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
        gba_code_record_word(code, at, thumb, gba_load(p, thumb ? 2 : 4));
        return;
    }
    if (code->seen[at] & (1 + thumb)) return;
    code->seen[at] |= (uint8_t)(1 + thumb);
    if (code->found) code->found(code, at, thumb);
}

static void format_line(uint32_t word, uint32_t i, unsigned thumb, char *line, size_t room)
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
             (unsigned)word);
}

void gba_code_line(const GbaCode *code, uint32_t i, unsigned thumb, char *line, size_t room)
{
    format_line(i < GBA_CODE_ROM ? 0 : code->word[i - GBA_CODE_ROM][thumb], i, thumb, line, room);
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
            if (i < GBA_CODE_ROM) continue;
            for (GbaVariant *v = code->variants[i - GBA_CODE_ROM][thumb]; v; v = v->next) {
                format_line(v->word, i, thumb, line, sizeof line);
                fprintf(f, "%s\n", line);
            }
        }
    return !fclose(f);
}
