// Two exact cases that cost far less than libobs's swscale (fast bilinear skips pixels and copies every plane twice):
//
//  * reduce32: 3 input pixels become 2, in both directions (1920x1080 to 1280x720). Every output pixel is the mean of the
//    1.5 x 1.5 input pixels it covers, with weights 2/3 and 1/3 (85/128 and 43/128), so a flat area stays exactly flat.
//    SSSE3, and a plain C version that gives the same bytes (the tests compare them).
//  * chroma422to420: 4:2:2 planes (what MJPEG cameras decode to) to 4:2:0: the mean of two chroma lines.
//
// No libobs, so the unit tests run without OBS.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#if defined(__x86_64__) || defined(__i386__)
#define NTJ_X86 1
#endif

namespace ntjc {
namespace kern {

inline bool have_ssse3()
{
#ifdef NTJ_X86
	static const bool ok = __builtin_cpu_supports("ssse3");
	return ok;
#else
	return false;
#endif
}

// (2a + b) / 3 with weights 85/128 and 43/128, rounded
inline uint8_t mix(uint8_t a, uint8_t b)
{
	return (uint8_t)((85 * a + 43 * b + 64) >> 7);
}

// d[i] = (2 a[i] + b[i]) / 3 for n bytes
inline void vrow_c(uint8_t *d, const uint8_t *a, const uint8_t *b, size_t n)
{
	for (size_t i = 0; i < n; i++)
		d[i] = mix(a[i], b[i]);
}

// 3 pixels of `px` bytes each become 2: [p0 p1 p2] -> [(2 p0 + p1)/3, (2 p2 + p1)/3]. n_in is a multiple of 3 * px.
inline void hrow_c(uint8_t *d, const uint8_t *s, size_t n_in, size_t px)
{
	for (size_t i = 0, o = 0; i + 3 * px <= n_in; i += 3 * px, o += 2 * px) {
		for (size_t c = 0; c < px; c++) {
			d[o + c] = mix(s[i + c], s[i + px + c]);
			d[o + px + c] = mix(s[i + 2 * px + c], s[i + px + c]);
		}
	}
}

#ifdef NTJ_X86
// in scale_kernels.cpp: libobs headers bring simde, which does not go together with <immintrin.h> in one file
void vrow_ssse3(uint8_t *d, const uint8_t *a, const uint8_t *b, size_t n);
void hrow_ssse3(uint8_t *d, const uint8_t *s, size_t n_in, size_t px);
#endif

// One plane: `rows` (a multiple of 3) rows of `row_bytes` (a multiple of 3 * px) become 2/3 of them. px is 1 for a
// plane of single bytes and 2 for interleaved chroma (NV12). `tmp` has room for row_bytes bytes plus 16.
inline void reduce32_plane(uint8_t *d, size_t dls, const uint8_t *s, size_t sls, size_t row_bytes, size_t rows, size_t px,
			   uint8_t *tmp, bool simd)
{
	for (size_t y = 0; y + 3 <= rows; y += 3, s += 3 * sls, d += 2 * dls) {
#ifdef NTJ_X86
		if (simd) {
			vrow_ssse3(tmp, s, s + sls, row_bytes);
			hrow_ssse3(d, tmp, row_bytes, px);
			vrow_ssse3(tmp, s + 2 * sls, s + sls, row_bytes);
			hrow_ssse3(d + dls, tmp, row_bytes, px);
			continue;
		}
#endif
		(void)simd;
		vrow_c(tmp, s, s + sls, row_bytes);
		hrow_c(d, tmp, row_bytes, px);
		vrow_c(tmp, s + 2 * sls, s + sls, row_bytes);
		hrow_c(d + dls, tmp, row_bytes, px);
	}
}

// d[r] = mean of s[2r] and s[2r + 1], rounded up, for `out_rows` rows (the planes of 4:2:2 to 4:2:0).
inline void chroma422to420(uint8_t *d, size_t dls, const uint8_t *s, size_t sls, size_t row_bytes, size_t out_rows)
{
	for (size_t r = 0; r < out_rows; r++) {
		const uint8_t *a = s + 2 * r * sls, *b = a + sls;
		uint8_t *o = d + r * dls;
		for (size_t i = 0; i < row_bytes; i++)
			o[i] = (uint8_t)((a[i] + b[i] + 1) >> 1);
	}
}

} // namespace kern
} // namespace ntjc
