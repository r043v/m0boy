#ifndef M0_SATURN_FILES_H
#define M0_SATURN_FILES_H
/* The files of a Saturn disc: its ISO9660 tree, what each file is, and the PRS compression many games use. */
#include "saturn_image.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char path[120];
    uint32_t lba, size;
} SaturnFile;

typedef enum {
    SATURN_FILE_UNKNOWN,
    SATURN_FILE_EMPTY,      /* no data, or in a track that is not the data track */
    SATURN_FILE_PROGRAM,    /* the first file: what the disc boots */
    SATURN_FILE_PRS,        /* compressed: ask again with what it holds */
    SATURN_FILE_CINEPAK,    /* FILM container (.CPK) */
    SATURN_FILE_MPEG,       /* MPEG program stream, Sofdec included (.SFD) */
    SATURN_FILE_AIFF,
    SATURN_FILE_WAVE,
    SATURN_FILE_ADX,
    SATURN_FILE_BMP,
    SATURN_FILE_TEXT,
    SATURN_FILE_M68K,       /* sound program: 68000 vectors (.TSK, SDDRVS) */
    SATURN_FILE_TONE,       /* tone bank of the Sega sound driver (.TON) */
    SATURN_FILE_EFFECT,     /* effect program of the Sega sound driver (.EXB) */
    SATURN_FILE_GIF,
    SATURN_FILE_JPEG,
    SATURN_FILE_PALETTE,    /* RGB555 colors, all with their high bit */
    SATURN_FILE_CDDA,       /* the name of an audio track: no file data (saturn_file_is_cdda, not seen in the bytes) */
    SATURN_FILE_SH2,        /* a program or an overlay of the main CPUs, which can hold data too */
    SATURN_FILE_LOADS,      /* a list of loads: addresses and sizes, then what goes there (saturn_load) */
    SATURN_FILE_PART,       /* what a load list of the same disc also holds, alone (found by comparing files) */
    SATURN_FILE_SOUND,      /* a set for the Sega sound driver: its area map, then the banks, sequences and effects */
    SATURN_FILE_KINDS
} SaturnFileKind;
#define SATURN_FILES_SOUND 1    /* for the projects that also build with an older m0boy */

/* Every file of the disc, in directory order; *files is malloc'd.  Returns how many, 0 without a file system. */
unsigned saturn_files(const SaturnImage *image, SaturnFile **files);
/* `size` bytes from `offset` in the file; 0 when a sector is not in the mapped data track. */
int saturn_file_read(const SaturnImage *image, const SaturnFile *file, uint32_t offset, void *out, uint32_t size);
/* Whether the file is in an audio track. */
int saturn_file_is_cdda(const SaturnImage *image, const SaturnFile *file);
SaturnFileKind saturn_file_kind(const uint8_t *data, size_t size);
/* An effect file is a name on 32 bytes, 0100H, the coefficients and addresses, then the 1 KiB program of the SCSP's
 * DSP.  Sound banks hold them whole: the offset of the next one from `from`, `size` when there is no other. */
#define SATURN_EFFECT_SIZE 0x540u
#define SATURN_EFFECT_PROGRAM 0x140u
size_t saturn_effect_find(const uint8_t *data, size_t size, size_t from);
/* A load list is one sector of entries (address, size, how the bytes are packed: 0 and 1 as they are), up to address 0,
 * then the bytes of each entry on whole sectors. */
typedef enum { SATURN_PLACE_WORK, SATURN_PLACE_SOUND, SATURN_PLACE_VDP1, SATURN_PLACE_VDP2, SATURN_PLACE_COLOR, SATURN_PLACES } SaturnPlace;
typedef struct { uint32_t address, offset, size, packing; SaturnPlace place; } SaturnLoad;
#define SATURN_LOADS_MAX 128u
/* The entries of the list that starts a file of `size` bytes; `head` is its first sector.  0: not a load list. */
unsigned saturn_loads(const uint8_t head[2048], size_t size, SaturnLoad loads[SATURN_LOADS_MAX]);
const char *saturn_place_name(SaturnPlace place);
const char *saturn_file_kind_name(SaturnFileKind kind);
/* Decodes PRS into `out` (NULL: only measures).  Returns the decoded size, 0 when `in` is not a whole PRS stream or
 * does not fit in `capacity`. */
size_t saturn_prs(const uint8_t *in, size_t size, uint8_t *out, size_t capacity);

#ifdef __cplusplus
}
#endif
#endif
