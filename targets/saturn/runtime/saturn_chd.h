#ifndef SATURN_CHD_H
#define SATURN_CHD_H
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
// Decode a CD-ROM CHD into a cached per-track BIN set plus CUE sheet and return the CUE path (cache reused when the CHD is unchanged).
int saturn_chd_to_cue(const char *chd_path, char *cue_path, size_t cue_size, char *error, size_t error_size);
#ifdef __cplusplus
}
#endif
#endif
