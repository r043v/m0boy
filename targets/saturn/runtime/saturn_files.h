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
    SATURN_FILE_KINDS
} SaturnFileKind;

/* Every file of the disc, in directory order; *files is malloc'd.  Returns how many, 0 without a file system. */
unsigned saturn_files(const SaturnImage *image, SaturnFile **files);
/* `size` bytes from `offset` in the file; 0 when a sector is not in the mapped data track. */
int saturn_file_read(const SaturnImage *image, const SaturnFile *file, uint32_t offset, void *out, uint32_t size);
SaturnFileKind saturn_file_kind(const uint8_t *data, size_t size);
/* An effect file is a name on 32 bytes, 0100H, the coefficients and addresses, then the 1 KiB program of the SCSP's
 * DSP.  Sound banks hold them whole: the offset of the next one from `from`, `size` when there is no other. */
#define SATURN_EFFECT_SIZE 0x540u
#define SATURN_EFFECT_PROGRAM 0x140u
size_t saturn_effect_find(const uint8_t *data, size_t size, size_t from);
const char *saturn_file_kind_name(SaturnFileKind kind);
/* Decodes PRS into `out` (NULL: only measures).  Returns the decoded size, 0 when `in` is not a whole PRS stream or
 * does not fit in `capacity`. */
size_t saturn_prs(const uint8_t *in, size_t size, uint8_t *out, size_t capacity);

#ifdef __cplusplus
}
#endif
#endif
