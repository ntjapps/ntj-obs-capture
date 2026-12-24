// The SSSE3 rows of src/scale_kernels.hpp. Kept out of the header because libobs headers pull in simde.
#include "scale_kernels.hpp"

#ifdef NTJ_X86
#include <immintrin.h>

namespace ntjc {
namespace kern {

__attribute__((target("ssse3"))) void vrow_ssse3(uint8_t *d, const uint8_t *a, const uint8_t *b, size_t n)
{
	const __m128i k = _mm_set1_epi16((short)((43 << 8) | 85)), r = _mm_set1_epi16(64);
	size_t i = 0;
	for (; i + 16 <= n; i += 16) {
		__m128i x = _mm_loadu_si128((const __m128i *)(a + i)), y = _mm_loadu_si128((const __m128i *)(b + i));
		__m128i lo = _mm_srli_epi16(_mm_add_epi16(_mm_maddubs_epi16(_mm_unpacklo_epi8(x, y), k), r), 7);
		__m128i hi = _mm_srli_epi16(_mm_add_epi16(_mm_maddubs_epi16(_mm_unpackhi_epi8(x, y), k), r), 7);
		_mm_storeu_si128((__m128i *)(d + i), _mm_packus_epi16(lo, hi));
	}
	for (; i < n; i++)
		d[i] = mix(a[i], b[i]);
}

__attribute__((target("ssse3"))) void hrow_ssse3(uint8_t *d, const uint8_t *s, size_t n_in, size_t px)
{
	const __m128i sh = px == 1 ? _mm_setr_epi8(0, 1, 2, 1, 3, 4, 5, 4, 6, 7, 8, 7, 9, 10, 11, 10)
				   : _mm_setr_epi8(0, 2, 1, 3, 4, 2, 5, 3, 6, 8, 7, 9, 10, 8, 11, 9);
	const __m128i k = _mm_set1_epi16((short)((43 << 8) | 85)), r = _mm_set1_epi16(64);
	size_t i = 0, o = 0;
	// 24 bytes in, 16 out; the second load reads 12 bytes further, so 28 bytes must be there
	for (; i + 28 <= n_in; i += 24, o += 16) {
		__m128i x = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(s + i)), sh);
		__m128i y = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(s + i + 12)), sh);
		x = _mm_srli_epi16(_mm_add_epi16(_mm_maddubs_epi16(x, k), r), 7);
		y = _mm_srli_epi16(_mm_add_epi16(_mm_maddubs_epi16(y, k), r), 7);
		_mm_storeu_si128((__m128i *)(d + o), _mm_packus_epi16(x, y));
	}
	hrow_c(d + o, s + i, n_in - i, px);
}

} // namespace kern
} // namespace ntjc
#endif
