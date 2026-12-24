#ifndef M0_SATURN_USES_H
#define M0_SATURN_USES_H
/* Where the files of a disc end up while a game plays.  The memories are sampled now and then; at the end, the files
 * (unpacked when they are PRS) are searched for what was seen there.  Says what a file is for when nothing in its
 * bytes does.  What the game rewrites before the memory it reads, or keeps for less than a sample, is not found. */
#include <stdio.h>
#include "saturn_files.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct SaturnUses SaturnUses;

SaturnUses *saturn_uses_new(void);
void saturn_uses_free(SaturnUses *uses);
/* One memory, `size` bytes that start on a multiple of 32: only the pages that changed since the last call are read. */
int saturn_uses_look(SaturnUses *uses, SaturnPlace place, const uint8_t *memory, size_t size);
/* Every memory of the machine, whose threads are waited for.  0: out of memory. */
int saturn_uses_sample(SaturnUses *uses, Saturn *s);
/* The bytes of `data` seen in each place, and in `plain` those of runs too uniform to tell (not counted elsewhere).
 * `video` is what either video memory got. */
int saturn_uses_find(const SaturnUses *uses, const uint8_t *data, size_t size, uint32_t found[SATURN_PLACES], uint32_t *video, uint32_t *plain);
/* A line per file: path, unpacked size, plain bytes, the bytes found in each place, then in either video memory. */
int saturn_uses_report(const SaturnUses *uses, const SaturnImage *image, FILE *out);

#ifdef __cplusplus
}
#endif
#endif
