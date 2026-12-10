/* Which sprites of a table of 4-byte entries, Y first, cover a line: four
 * entries per compare instead of one (Game Boy and NES OAM have this shape).
 * Bit i of the result is set when 0 <= top - y[i] < height.  count is a
 * multiple of 4, at most 64.  x86 only: include it under __SSE2__, so that
 * the microcontroller projects need not ship it. */
#ifndef M0_OAM_H
#define M0_OAM_H
#include <stdint.h>
#include <emmintrin.h>

static inline uint64_t m0_sprites_on_line(const void *oam, unsigned count, int top, unsigned height) {
    const __m128i *entries = (const __m128i *)oam;
    const __m128i low = _mm_set1_epi32(255), t = _mm_set1_epi32(top);
    const __m128i h = _mm_set1_epi32((int)height), minus1 = _mm_set1_epi32(-1);
    uint64_t hits = 0;
    for (unsigned i = 0; i < count; i += 4) {
        const __m128i d = _mm_sub_epi32(t, _mm_and_si128(_mm_loadu_si128(entries++), low));
        const __m128i in = _mm_and_si128(_mm_cmpgt_epi32(d, minus1), _mm_cmplt_epi32(d, h));
        hits |= (uint64_t)(unsigned)_mm_movemask_ps(_mm_castsi128_ps(in)) << i;
    }
    return hits;
}
#endif
