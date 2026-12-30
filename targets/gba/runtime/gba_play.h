#ifndef M0_GBA_PLAY_H
#define M0_GBA_PLAY_H
#include "gba_bus.h"
/* Play in a window until it is closed, or for `frames` frames if not zero.
   With `lagless` the movie has one entry per frame that read the keys.
   The backup goes to `save`; states sit beside it. */
int gba_play(GbaBus *, const char *title, const char *save, unsigned long frames,
             const uint8_t *movie, size_t movie_size, int lagless,
             const char *video, const char *ppm);
int gba_write_file(const char *path, const void *data, size_t size);
#endif
