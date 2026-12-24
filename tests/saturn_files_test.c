/* What saturn_file_kind and saturn_loads make of files written here. */
#include "saturn_files.h"
#include <stdio.h>
#include <string.h>

static unsigned bad;
static void check(int ok, const char *what) { if (!ok) { printf("FAILED: %s\n", what); bad++; } }
static void put(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

int main(void)
{
    static uint8_t file[2048 * 5];
    SaturnLoad loads[SATURN_LOADS_MAX];
    put(file, 0x25e00000u); put(file + 4, 2049); put(file + 8, 0x00020000u);
    put(file + 16, 0x06048000u); put(file + 20, 16);
    put(file + 32, 0x25a0b000u); put(file + 36, 2048);
    check(saturn_loads(file, sizeof file, loads) == 3, "three loads");
    check(loads[0].place == SATURN_PLACE_VDP2 && loads[0].packing == 2 && loads[0].offset == 2048, "the first, packed");
    check(loads[1].place == SATURN_PLACE_WORK && loads[1].offset == 6144 && !loads[1].packing, "the second, on its sector");
    check(loads[2].place == SATURN_PLACE_SOUND && loads[2].offset == 8192, "the third");
    check(saturn_file_kind(file, sizeof file) == SATURN_FILE_LOADS, "a load list");
    check(!saturn_loads(file, sizeof file - 1, loads) && !saturn_loads(file, 2048, loads), "sizes that do not give that of the file");
    put(file + 32, 0x25d00000u);
    check(!saturn_loads(file, sizeof file, loads), "an address with no memory");
    put(file + 32, 0x25a7ff00u);
    check(!saturn_loads(file, sizeof file, loads), "past the end of the memory");

    static uint8_t colors[64];
    for (unsigned k = 0; k < 64; k += 2) { colors[k] = 0x80; colors[k + 1] = (uint8_t)k; }
    check(saturn_file_kind(colors, 64) == SATURN_FILE_PALETTE, "a palette");
    colors[40] = 0x7f;
    check(saturn_file_kind(colors, 64) != SATURN_FILE_PALETTE, "a color without its high bit");

    static uint8_t sound[256];
    put(sound, 0x0000b000u); put(sound + 4, 0x80000100u);      /* tones, a sequence, an effect program */
    put(sound + 8, 0x1000b100u); put(sound + 12, 0x80000080u);
    put(sound + 16, 0x2000b200u); put(sound + 20, 0x80000540u);
    put(sound + 24, 0xffff0000u);
    check(saturn_file_kind(sound, sizeof sound) == SATURN_FILE_SOUND, "a sound area map");
    put(sound + 16, 0x2000b100u);
    check(saturn_file_kind(sound, sizeof sound) != SATURN_FILE_SOUND, "two zones at one place");
    put(sound + 16, 0x2007ff00u);
    check(saturn_file_kind(sound, sizeof sound) != SATURN_FILE_SOUND, "a zone past the sound RAM");
    put(sound + 16, 0x2000b200u); put(sound + 24, 0);
    check(saturn_file_kind(sound, sizeof sound) != SATURN_FILE_SOUND, "a map with no end");

    static uint8_t code[2048];
    memset(code, 0xe0, sizeof code);
    for (unsigned k = 0; k < 8; k++) { memcpy(code + 32 * k, "\x4f\x22", 2); memcpy(code + 32 * k + 8, "\x4f\x26\x00\x0b", 4); }
    check(saturn_file_kind(code, sizeof code) == SATURN_FILE_SH2, "SH-2 functions");
    code[32 * 7] = 0;
    check(saturn_file_kind(code, sizeof code) != SATURN_FILE_SH2, "too few of them");

    check(saturn_file_kind((const uint8_t *)"GIF89a\1\0\1\0\0\0\0\0\0\0", 16) == SATURN_FILE_GIF, "GIF");
    check(saturn_file_kind((const uint8_t *)"\xff\xd8\xff\xe0\0\x10JFIF\0\1\1\0\0", 16) == SATURN_FILE_JPEG, "JPEG");
    static uint8_t bitmap[64] = { 'B', 'M', 0xff, 0xff, 0, 0, 0, 0, 0, 0, 54, 0, 0, 0, 40 };
    bitmap[26] = 1;
    check(saturn_file_kind(bitmap, 64) == SATURN_FILE_BMP, "a bitmap with a wrong size");
    bitmap[26] = 0;
    check(saturn_file_kind(bitmap, 64) != SATURN_FILE_BMP, "no plane");
    for (unsigned k = 0; k < SATURN_FILE_KINDS; k++) check(saturn_file_kind_name((SaturnFileKind)k) != NULL, "a name per kind");
    check(!strcmp(saturn_file_kind_name(SATURN_FILE_PART), "part"), "the name of a part");
    check(!strcmp(saturn_file_kind_name(SATURN_FILE_SOUND), "sound"), "the last name");

    /* audio tracks: of three tracks the third */
    SaturnImage image = { 0 };
    memset(image.toc.track, 0xff, sizeof image.toc.track);
    image.toc.track[0] = 0x41000096u; image.toc.track[1] = 0x41000400u; image.toc.track[2] = 0x01000800u;
    check(!saturn_file_is_cdda(&image, &(SaturnFile){ .lba = 0x7ff - 150 }), "a data track");
    check(saturn_file_is_cdda(&image, &(SaturnFile){ .lba = 0x800 - 150 }), "an audio track");

    /* a MODE2 track after the first: 24 bytes before the data */
    static uint8_t second[2352 * 4], got[2048];
    memset(second + 2352 * 3 + 24, 0x5a, 2048);
    image.disc = second; image.disc_size = 2048; image.sector_size = 2048;
    image.toc.mode2_bin = second; image.toc.mode2_size = sizeof second; image.toc.mode2_index = 2;
    check(saturn_file_read(&image, &(SaturnFile){ .lba = 0x401 - 150, .size = 2048 }, 0, got, 2048) && got[0] == 0x5a && got[2047] == 0x5a, "a MODE2 sector");
    check(!saturn_file_read(&image, &(SaturnFile){ .lba = 0x402 - 150, .size = 2048 }, 0, got, 2048), "past the MODE2 track");
    printf("saturn files: %u failures\n", bad);
    return bad != 0;
}
