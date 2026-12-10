/* Eight 4-bit pixels through a 16-colour RGB565 palette at once, with the
 * byte permutation of SSSE3 or NEON: about ten host instructions instead of
 * thirty.  M0_PAL16 is 1 where it exists; a function using it carries
 * M0_PAL16_FN.  Include it only under the same test as below, so that the
 * microcontroller projects need not ship it. */
#ifndef M0_PAL16_H
#define M0_PAL16_H
#include <stdint.h>

#if defined(__x86_64__)
#include <tmmintrin.h>
#define M0_PAL16 1
#define M0_PAL16_FN __attribute__((target("ssse3")))
typedef struct { __m128i low, high; } m0_pal16;   /* the colours' bytes apart */

M0_PAL16_FN static inline m0_pal16 m0_pal16_make(const uint16_t *pal) {
    const __m128i apart = _mm_setr_epi8(0, 2, 4, 6, 8, 10, 12, 14, 1, 3, 5, 7, 9, 11, 13, 15);
    const __m128i a = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(const void *)pal), apart);
    const __m128i b = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(const void *)(pal + 8)), apart);
    const m0_pal16 p = { _mm_unpacklo_epi64(a, b), _mm_unpackhi_epi64(a, b) };
    return p;
}

/* out[k] = pal[(fields >> 4k) & 15], k = 0..7 */
M0_PAL16_FN static inline void m0_pal16_put8(uint16_t *out, uint32_t fields, const m0_pal16 *p) {
    const __m128i v = _mm_cvtsi32_si128((int)fields), nibble = _mm_set1_epi8(15);
    const __m128i i = _mm_unpacklo_epi8(_mm_and_si128(v, nibble), _mm_and_si128(_mm_srli_epi16(v, 4), nibble));
    _mm_storeu_si128((__m128i *)(void *)out,
                     _mm_unpacklo_epi8(_mm_shuffle_epi8(p->low, i), _mm_shuffle_epi8(p->high, i)));
}

/* The same from a planar tile row: byte j of `planes` is bit plane j, pixel k
 * is its bit 7-k (bit k when mirrored).  No table, no per-pixel work. */
M0_PAL16_FN static inline void m0_planar4_put8(uint16_t *out, uint32_t planes, unsigned mirrored,
                                               const m0_pal16 *p) {
    const __m128i bit = mirrored
        ? _mm_setr_epi8(1, 2, 4, 8, 16, 32, 64, -128, 1, 2, 4, 8, 16, 32, 64, -128)
        : _mm_setr_epi8(-128, 64, 32, 16, 8, 4, 2, 1, -128, 64, 32, 16, 8, 4, 2, 1);
    __m128i v = _mm_cvtsi32_si128((int)planes);
    v = _mm_unpacklo_epi8(v, v);
    v = _mm_unpacklo_epi16(v, v);                       /* each plane byte four times */
    __m128i a = _mm_unpacklo_epi32(v, v), b = _mm_unpackhi_epi32(v, v);   /* then eight */
    a = _mm_and_si128(_mm_cmpeq_epi8(_mm_and_si128(a, bit), bit), _mm_setr_epi32(0x01010101, 0x01010101, 0x02020202, 0x02020202));
    b = _mm_and_si128(_mm_cmpeq_epi8(_mm_and_si128(b, bit), bit), _mm_setr_epi32(0x04040404, 0x04040404, 0x08080808, 0x08080808));
    a = _mm_or_si128(a, b);
    const __m128i i = _mm_or_si128(a, _mm_srli_si128(a, 8));
    _mm_storeu_si128((__m128i *)(void *)out,
                     _mm_unpacklo_epi8(_mm_shuffle_epi8(p->low, i), _mm_shuffle_epi8(p->high, i)));
}

#elif defined(__aarch64__)
#include <arm_neon.h>
#define M0_PAL16 1
#define M0_PAL16_FN
typedef struct { uint8x16x2_t bytes; } m0_pal16;

static inline m0_pal16 m0_pal16_make(const uint16_t *pal) {
    const m0_pal16 p = { vld2q_u8((const uint8_t *)pal) };
    return p;
}

static inline void m0_pal16_put8(uint16_t *out, uint32_t fields, const m0_pal16 *p) {
    const uint8x8_t v = vreinterpret_u8_u32(vdup_n_u32(fields));
    const uint8x8_t i = vzip1_u8(vand_u8(v, vdup_n_u8(15)), vshr_n_u8(v, 4));
    uint8x8x2_t pixels = { { vqtbl1_u8(p->bytes.val[0], i), vqtbl1_u8(p->bytes.val[1], i) } };
    vst2_u8((uint8_t *)out, pixels);
}

static inline void m0_planar4_put8(uint16_t *out, uint32_t planes, unsigned mirrored, const m0_pal16 *p) {
    const uint8x8_t bit = vcreate_u8(mirrored ? 0x8040201008040201ull : 0x0102040810204080ull);
    uint8x8_t i = vand_u8(vtst_u8(vdup_n_u8((uint8_t)planes), bit), vdup_n_u8(1));
    i = vorr_u8(i, vand_u8(vtst_u8(vdup_n_u8((uint8_t)(planes >> 8)), bit), vdup_n_u8(2)));
    i = vorr_u8(i, vand_u8(vtst_u8(vdup_n_u8((uint8_t)(planes >> 16)), bit), vdup_n_u8(4)));
    i = vorr_u8(i, vand_u8(vtst_u8(vdup_n_u8((uint8_t)(planes >> 24)), bit), vdup_n_u8(8)));
    uint8x8x2_t pixels = { { vqtbl1_u8(p->bytes.val[0], i), vqtbl1_u8(p->bytes.val[1], i) } };
    vst2_u8((uint8_t *)out, pixels);
}
#endif
#endif
