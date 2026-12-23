#ifndef M0_SATURN_PACK_H
#define M0_SATURN_PACK_H
/* A whole disc in one compressed file, or appended to the player (docs: targets/saturn/LIVRAISON.fr.md).
 * Data tracks: chunks of 64 sectors, each sector reduced to what its mode cannot rebuild, then zstd: lossless.
 * Audio tracks: Opus packets, or the samples through zstd.
 * A chunk is decoded the first time one of its sectors is read, in place in a buffer laid out like the BIN file:
 * the readers of SaturnImage.disc only announce what they are about to read (saturn_disc_need). */
#include "saturn.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { SATURN_RAW = 2352, SATURN_PACK_CHUNK = 64, SATURN_CDDA_SAMPLES = 588 };

/* Opus runs on the 44.1 kHz samples as if they were at 48 kHz: no resampling, and every sample keeps its place.
 * A track is a sequence of packets of SATURN_OPUS_FRAME samples; the first ones after a seek only settle the decoder. */
enum { SATURN_OPUS_FRAME = 960, SATURN_OPUS_PREROLL = 4 };

/* File layout, little-endian.  Header, tracks[count], then the data; every offset counts from the header.
 * Chunk table of a track: chunks + 1 offsets (u64), the last one is the end. */
typedef struct {
    char magic[8];              /* "SATPACK1" */
    uint32_t count, lead_out;
    uint64_t size;              /* of the whole pack */
} SaturnPackHeader;
typedef enum { SATURN_PACK_DATA, SATURN_PACK_PCM, SATURN_PACK_OPUS } SaturnPackKind;
typedef struct {
    uint32_t track;             /* as SaturnToc.track: control in the high byte, FAD of INDEX 01 */
    uint32_t fad, sectors;      /* the backing file: FAD of its first sector, its length */
    uint32_t kind, chunks;      /* SaturnPackKind; sectors by SATURN_PACK_CHUNK, or Opus packets */
    uint32_t skip;              /* Opus: samples the encoder's look-ahead put before the first one */
    uint64_t table;
} SaturnPackTrack;
/* The last bytes of a file a pack was appended to. */
typedef struct { uint64_t size; char magic[8]; /* "SATPKEND" */ } SaturnPackFooter;

/* Fills toc, *disc and *disc_size from the pack in `path` (alone or appended).  NULL when there is none (*error empty)
 * or when it is damaged (*error says why). */
struct SaturnPack *saturn_pack_open(const char *path, SaturnToc *toc, const uint8_t **disc, size_t *disc_size,
                                    char *error, size_t error_size);
void saturn_pack_close(struct SaturnPack *pack);
/* 1 when `path` is a pack or ends with one. */
int saturn_pack_probe(const char *path);
/* For the tools: rebuild the error correction too (before the first read), and the description of a track. */
void saturn_pack_exact(struct SaturnPack *pack);
void saturn_pack_track(const struct SaturnPack *pack, unsigned track, SaturnPackTrack *out);
void saturn_pack_need(struct SaturnPack *pack, const uint8_t *at, size_t size);
/* Announces a read of `size` bytes at `at`, in SaturnImage.disc or SaturnToc.mode2_bin. */
static inline void saturn_disc_need(const SaturnToc *toc, const uint8_t *at, size_t size)
{
    if (toc && toc->pack) saturn_pack_need(toc->pack, at, size);
}
/* The 588 stereo samples of an audio sector; 0 (and silence) when the track is not there. */
int saturn_cdda_sector(const SaturnToc *toc, uint32_t fad, int16_t *out);

/* One sector to its reduced form and back.  The mode says what was left out: whatever does not rebuild to the same
 * bytes stays whole (SATURN_SECTOR_RAW).  `full` 0 leaves out the error correction, which no reader looks at. */
typedef enum {
    SATURN_SECTOR_RAW, SATURN_SECTOR_MODE1, SATURN_SECTOR_FORM1, SATURN_SECTOR_FORM2, SATURN_SECTOR_FORM2_NO_EDC,
    SATURN_SECTOR_MODES
} SaturnSectorMode;
unsigned saturn_sector_size(unsigned mode);
SaturnSectorMode saturn_sector_reduce(const uint8_t *raw, uint32_t fad, uint8_t *out);
void saturn_sector_rebuild(unsigned mode, const uint8_t *in, uint32_t fad, uint8_t *raw, int full);

#ifdef __cplusplus
}
#endif
#endif
