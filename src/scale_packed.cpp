// The 3:2 reductions and same size conversions of src/scale_packed.hpp. Plain C rows first, then the SSSE3 rows that give the
// same bytes. This file does not include libobs headers (they bring simde, which does not go together with <immintrin.h>).
#include "scale_packed.hpp"

#include <algorithm>
#include <cmath>

#ifdef NTJ_X86
#include <immintrin.h>
#endif

namespace ntjc {
namespace kern {
namespace {

// ------------------------------------------------------------------------------------------------ colour constants

// Y = (yb B + yg G + yr R + 16 * 256 + 128) >> 8, on full range 8 bit RGB, scales so that white is 235 and black is 16.
// Cb = (ub B + ug G + ur R + ...) >> 16 on a sum of pixels with weights that add up to 8 (13 bit coefficients, 3 more bits
// for the sum); same for Cr.
// Both sets add up to the exact gray (Y 220 / 256, chroma 0), so gray stays gray.
struct RgbCoef {
	int yb, yg, yr;
	int yg1, yg2; // yg split in two, for _mm_maddubs_epi16, which takes signed bytes (pairs that add up to at most 128)
	int ub, ug, ur;
	int vb, vg, vr;
};

RgbCoef make_coef(YuvMatrix m)
{
	const double kr = m == YuvMatrix::BT709 ? 0.2126 : 0.299, kb = m == YuvMatrix::BT709 ? 0.0722 : 0.114;
	RgbCoef c = {};
	c.yr = (int)std::lround(256.0 * 219.0 / 255.0 * kr);
	c.yb = (int)std::lround(256.0 * 219.0 / 255.0 * kb);
	c.yg = 220 - c.yr - c.yb;
	c.yg2 = std::min(c.yg, 128 - c.yr);
	c.yg1 = c.yg - c.yg2;
	const double s = 8192.0 * 224.0 / 255.0 * 0.5;
	c.ub = (int)std::lround(s);
	c.ur = -(int)std::lround(s * kr / (1 - kb));
	c.ug = -(c.ub + c.ur);
	c.vr = (int)std::lround(s);
	c.vb = -(int)std::lround(s * kb / (1 - kr));
	c.vg = -(c.vr + c.vb);
	return c;
}

constexpr int kYBias = 16 * 256 + 128;
constexpr int kCShift = 16;
constexpr int kCBias = (128 << kCShift) + (1 << (kCShift - 1));

// ------------------------------------------------------------------------------------------------ plain rows

// s: w pixels of 2 bytes. y: w bytes. c: w bytes, U and V alternating, U first (that is the NV12 order).
void unpack_c(uint8_t *y, uint8_t *c, const uint8_t *s, size_t w, Packed422 f)
{
	for (size_t i = 0; i + 2 <= w; i += 2, s += 4) {
		uint8_t y0, y1, u, v;
		switch (f) {
		case Packed422::UYVY:
			u = s[0], y0 = s[1], v = s[2], y1 = s[3];
			break;
		case Packed422::YUY2:
			y0 = s[0], u = s[1], y1 = s[2], v = s[3];
			break;
		default: // YVYU
			y0 = s[0], v = s[1], y1 = s[2], u = s[3];
			break;
		}
		y[i] = y0, y[i + 1] = y1, c[i] = u, c[i + 1] = v;
	}
}

// d = (a + b + 1) / 2, as chroma422to420 does
void avg_c(uint8_t *d, const uint8_t *a, const uint8_t *b, size_t n)
{
	for (size_t i = 0; i < n; i++)
		d[i] = (uint8_t)((a[i] + b[i] + 1) >> 1);
}

void interleave_c(uint8_t *uv, const uint8_t *u, const uint8_t *v, size_t n)
{
	for (size_t i = 0; i < n; i++)
		uv[2 * i] = u[i], uv[2 * i + 1] = v[i];
}

void deinterleave_c(uint8_t *u, uint8_t *v, const uint8_t *uv, size_t n)
{
	for (size_t i = 0; i < n; i++)
		u[i] = uv[2 * i], v[i] = uv[2 * i + 1];
}

void bgrx_y_c(uint8_t *y, const uint8_t *s, size_t n, const RgbCoef &k)
{
	for (size_t i = 0; i < n; i++, s += 4)
		y[i] = (uint8_t)((unsigned)(k.yb * s[0] + k.yg * s[1] + k.yr * s[2] + kYBias) >> 8);
}

// n output pixels per row (even), n / 2 chroma samples; this makes the samples of the pixels from `from` (even) on. A sample
// sits on its left pixel (2 j), so it is made of the pixels 2 j - 1, 2 j, 2 j + 1 with weights 1 2 1, of both rows. The
// picture has no pixel -1: pixel 0 stands in for it. v == nullptr: u gets U and V interleaved.
void bgrx_c_c(uint8_t *u, uint8_t *v, const uint8_t *r0, const uint8_t *r1, size_t from, size_t n, const RgbCoef &k)
{
	for (size_t x = from; x + 2 <= n; x += 2) {
		const size_t l = x ? x - 1 : 0;
		int sum[3];
		for (size_t c = 0; c < 3; c++)
			sum[c] = r0[4 * l + c] + 2 * r0[4 * x + c] + r0[4 * x + 4 + c] + r1[4 * l + c] + 2 * r1[4 * x + c] +
				 r1[4 * x + 4 + c];
		const uint8_t cb = (uint8_t)((k.ub * sum[0] + k.ug * sum[1] + k.ur * sum[2] + kCBias) >> kCShift);
		const uint8_t cr = (uint8_t)((k.vb * sum[0] + k.vg * sum[1] + k.vr * sum[2] + kCBias) >> kCShift);
		if (v)
			u[x / 2] = cb, v[x / 2] = cr;
		else
			u[x] = cb, u[x + 1] = cr;
	}
}

// ------------------------------------------------------------------------------------------------ SSSE3 rows

#ifdef NTJ_X86

__attribute__((target("ssse3"))) void unpack_ssse3(uint8_t *y, uint8_t *c, const uint8_t *s, size_t w, Packed422 f)
{
	// low 8 bytes of a shuffled load: the luma of 8 pixels, high 8 bytes: the chroma of the same 8 pixels (U V U V ...)
	__m128i m;
	switch (f) {
	case Packed422::UYVY:
		m = _mm_setr_epi8(1, 3, 5, 7, 9, 11, 13, 15, 0, 2, 4, 6, 8, 10, 12, 14);
		break;
	case Packed422::YUY2:
		m = _mm_setr_epi8(0, 2, 4, 6, 8, 10, 12, 14, 1, 3, 5, 7, 9, 11, 13, 15);
		break;
	default: // YVYU
		m = _mm_setr_epi8(0, 2, 4, 6, 8, 10, 12, 14, 3, 1, 7, 5, 11, 9, 15, 13);
		break;
	}
	size_t i = 0;
	for (; i + 16 <= w; i += 16) {
		const __m128i a = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(s + 2 * i)), m);
		const __m128i b = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(s + 2 * i + 16)), m);
		_mm_storeu_si128((__m128i *)(y + i), _mm_unpacklo_epi64(a, b));
		_mm_storeu_si128((__m128i *)(c + i), _mm_unpackhi_epi64(a, b));
	}
	unpack_c(y + i, c + i, s + 2 * i, w - i, f);
}

__attribute__((target("ssse3"))) void avg_ssse3(uint8_t *d, const uint8_t *a, const uint8_t *b, size_t n)
{
	size_t i = 0;
	for (; i + 16 <= n; i += 16)
		_mm_storeu_si128((__m128i *)(d + i), _mm_avg_epu8(_mm_loadu_si128((const __m128i *)(a + i)),
								    _mm_loadu_si128((const __m128i *)(b + i))));
	avg_c(d + i, a + i, b + i, n - i);
}

__attribute__((target("ssse3"))) void interleave_ssse3(uint8_t *uv, const uint8_t *u, const uint8_t *v, size_t n)
{
	size_t i = 0;
	for (; i + 16 <= n; i += 16) {
		const __m128i a = _mm_loadu_si128((const __m128i *)(u + i)), b = _mm_loadu_si128((const __m128i *)(v + i));
		_mm_storeu_si128((__m128i *)(uv + 2 * i), _mm_unpacklo_epi8(a, b));
		_mm_storeu_si128((__m128i *)(uv + 2 * i + 16), _mm_unpackhi_epi8(a, b));
	}
	interleave_c(uv + 2 * i, u + i, v + i, n - i);
}

__attribute__((target("ssse3"))) void deinterleave_ssse3(uint8_t *u, uint8_t *v, const uint8_t *uv, size_t n)
{
	const __m128i m = _mm_setr_epi8(0, 2, 4, 6, 8, 10, 12, 14, 1, 3, 5, 7, 9, 11, 13, 15);
	size_t i = 0;
	for (; i + 16 <= n; i += 16) {
		const __m128i a = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(uv + 2 * i)), m);
		const __m128i b = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(uv + 2 * i + 16)), m);
		_mm_storeu_si128((__m128i *)(u + i), _mm_unpacklo_epi64(a, b));
		_mm_storeu_si128((__m128i *)(v + i), _mm_unpackhi_epi64(a, b));
	}
	deinterleave_c(u + i, v + i, uv + 2 * i, n - i);
}

// hrow_ssse3 of scale_kernels.cpp for pixels of 4 bytes: [p0 p1 p2] -> [(2 p0 + p1)/3, (2 p2 + p1)/3] on each channel
__attribute__((target("ssse3"))) void hrow4_ssse3(uint8_t *d, const uint8_t *s, size_t n_in)
{
	const __m128i sh = _mm_setr_epi8(0, 4, 1, 5, 2, 6, 3, 7, 8, 4, 9, 5, 10, 6, 11, 7);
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
	hrow_c(d + o, s + i, n_in - i, 4);
}

void hrow_any_ssse3(uint8_t *d, const uint8_t *s, size_t n_in, size_t px)
{
	if (px == 4)
		hrow4_ssse3(d, s, n_in);
	else
		hrow_ssse3(d, s, n_in, px);
}

// Y of 16 pixels per step: [B G R G] bytes against [yb yg1 yr yg2]; both sums of a pair stay below 32768, and the sum of the
// two halves plus the bias below 65536, so the 16 bit wrap around of the adds does no harm and the shift is a logical one.
__attribute__((target("ssse3"))) void bgrx_y_ssse3(uint8_t *y, const uint8_t *s, size_t n, const RgbCoef &c)
{
	const __m128i m = _mm_setr_epi8(0, 1, 2, 1, 4, 5, 6, 5, 8, 9, 10, 9, 12, 13, 14, 13);
	const __m128i k = _mm_setr_epi8((char)c.yb, (char)c.yg1, (char)c.yr, (char)c.yg2, (char)c.yb, (char)c.yg1, (char)c.yr,
				       (char)c.yg2, (char)c.yb, (char)c.yg1, (char)c.yr, (char)c.yg2, (char)c.yb, (char)c.yg1,
				       (char)c.yr, (char)c.yg2);
	const __m128i bias = _mm_set1_epi16((short)kYBias);
	size_t i = 0;
	for (; i + 16 <= n; i += 16) {
		const uint8_t *p = s + 4 * i;
		const __m128i a = _mm_maddubs_epi16(_mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)p), m), k);
		const __m128i b = _mm_maddubs_epi16(_mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(p + 16)), m), k);
		const __m128i c2 = _mm_maddubs_epi16(_mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(p + 32)), m), k);
		const __m128i d2 = _mm_maddubs_epi16(_mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(p + 48)), m), k);
		const __m128i lo = _mm_srli_epi16(_mm_add_epi16(_mm_hadd_epi16(a, b), bias), 8);
		const __m128i hi = _mm_srli_epi16(_mm_add_epi16(_mm_hadd_epi16(c2, d2), bias), 8);
		_mm_storeu_si128((__m128i *)(y + i), _mm_packus_epi16(lo, hi));
	}
	bgrx_y_c(y + i, s + 4 * i, n - i, c);
}

// Two chroma samples as words B G R X (sums with weights 1 2 1 and two rows, at most 2040) from the pixels 0..3 at a and b.
// `odd` holds the sums of the odd pixels of the step before (its upper half is pixel -1) and gets those of this step.
static inline __attribute__((target("ssse3"), always_inline)) __m128i sum121(const uint8_t *a, const uint8_t *b, __m128i &odd)
{
	const __m128i one = _mm_set1_epi8(1);
	const __m128i xa = _mm_loadu_si128((const __m128i *)a), xb = _mm_loadu_si128((const __m128i *)b);
	const __m128i lo = _mm_maddubs_epi16(_mm_unpacklo_epi8(xa, xb), one); // pixels 0 and 1, both rows added
	const __m128i hi = _mm_maddubs_epi16(_mm_unpackhi_epi8(xa, xb), one); // 2 and 3
	const __m128i even = _mm_unpacklo_epi64(lo, hi), right = _mm_unpackhi_epi64(lo, hi);
	const __m128i left = _mm_alignr_epi8(right, odd, 8); // pixels -1 and 1
	odd = right;
	return _mm_add_epi16(_mm_add_epi16(even, even), _mm_add_epi16(left, right));
}

__attribute__((target("ssse3"))) void bgrx_c_ssse3(uint8_t *u, uint8_t *v, const uint8_t *r0, const uint8_t *r1, size_t from,
						   size_t n, const RgbCoef &c)
{
	// words are B G R X; the X word has coefficient 0
	const __m128i kcb = _mm_setr_epi16((short)c.ub, (short)c.ug, (short)c.ur, 0, (short)c.ub, (short)c.ug, (short)c.ur, 0);
	const __m128i kcr = _mm_setr_epi16((short)c.vb, (short)c.vg, (short)c.vr, 0, (short)c.vb, (short)c.vg, (short)c.vr, 0);
	const __m128i bias = _mm_set1_epi32(kCBias);
	size_t i = from; // pixels of one row; 16 give 8 chroma samples
	if (i + 16 <= n) {
		// pixel -1 (pixel 0 again at the left border), both rows added, in the upper half
		const size_t l = i ? i - 1 : 0;
		uint8_t px[16] = {};
		for (size_t k = 0; k < 4; k++)
			px[8 + 2 * k] = r0[4 * l + k], px[9 + 2 * k] = r1[4 * l + k];
		__m128i odd = _mm_maddubs_epi16(_mm_loadu_si128((const __m128i *)px), _mm_set1_epi8(1));
		for (; i + 16 <= n; i += 16) {
			const uint8_t *a = r0 + 4 * i, *b = r1 + 4 * i;
			const __m128i s0 = sum121(a, b, odd), s1 = sum121(a + 16, b + 16, odd);
			const __m128i s2 = sum121(a + 32, b + 32, odd), s3 = sum121(a + 48, b + 48, odd);
			auto conv = [&](__m128i k) __attribute__((target("ssse3"), always_inline)) {
				const __m128i x = _mm_hadd_epi32(_mm_madd_epi16(s0, k), _mm_madd_epi16(s1, k));
				const __m128i y = _mm_hadd_epi32(_mm_madd_epi16(s2, k), _mm_madd_epi16(s3, k));
				const __m128i w = _mm_packs_epi32(_mm_srai_epi32(_mm_add_epi32(x, bias), kCShift),
								  _mm_srai_epi32(_mm_add_epi32(y, bias), kCShift));
				return _mm_packus_epi16(w, w);
			};
			const __m128i cb = conv(kcb), cr = conv(kcr);
			if (v) {
				_mm_storel_epi64((__m128i *)(u + i / 2), cb);
				_mm_storel_epi64((__m128i *)(v + i / 2), cr);
			} else {
				_mm_storeu_si128((__m128i *)(u + i), _mm_unpacklo_epi8(cb, cr));
			}
		}
	}
	bgrx_c_c(u, v, r0, r1, i, n, c);
}

#endif // NTJ_X86

// ------------------------------------------------------------------------------------------------ row tables

struct Ops {
	void (*unpack)(uint8_t *y, uint8_t *c, const uint8_t *s, size_t w, Packed422 f);
	void (*avg)(uint8_t *d, const uint8_t *a, const uint8_t *b, size_t n);
	void (*interleave)(uint8_t *uv, const uint8_t *u, const uint8_t *v, size_t n);
	void (*deinterleave)(uint8_t *u, uint8_t *v, const uint8_t *uv, size_t n);
	void (*vrow)(uint8_t *d, const uint8_t *a, const uint8_t *b, size_t n);
	void (*hrow)(uint8_t *d, const uint8_t *s, size_t n_in, size_t px);
	void (*bgrx_y)(uint8_t *y, const uint8_t *s, size_t n, const RgbCoef &k);
	void (*bgrx_c)(uint8_t *u, uint8_t *v, const uint8_t *r0, const uint8_t *r1, size_t from, size_t n, const RgbCoef &k);
};

const Ops &ops_for(bool simd)
{
	static const Ops plain = {unpack_c, avg_c, interleave_c, deinterleave_c, vrow_c, hrow_c, bgrx_y_c, bgrx_c_c};
#ifdef NTJ_X86
	static const Ops fast = {unpack_ssse3,   avg_ssse3,  interleave_ssse3, deinterleave_ssse3,
				 vrow_ssse3,     hrow_any_ssse3, bgrx_y_ssse3,  bgrx_c_ssse3};
	if (simd)
		return fast;
#else
	(void)simd;
#endif
	return plain;
}

// ------------------------------------------------------------------------------------------------ drivers

// One output chroma row (UV interleaved, `tmp` holds the reduced-in-height row) into the planes.
void put_chroma_row(const OutPlanes &o, size_t row, const uint8_t *tmp, size_t w, uint8_t *uvo, const Ops &ops)
{
	if (!o.v) {
		ops.hrow(o.u + row * o.u_ls, tmp, w, 2);
		return;
	}
	ops.hrow(uvo, tmp, w, 2);
	ops.deinterleave(o.u + row * o.u_ls, o.v + row * o.v_ls, uvo, w / 3);
}

// Fetch(row, ybuf, cdst) returns the luma row (ybuf, or a row of the source) and writes the chroma row of that line as
// U V pairs into cdst (w bytes).
template <class Fetch>
void reduce_422(const OutPlanes &o, size_t w, size_t h, uint8_t *scratch, const Ops &ops, Fetch fetch)
{
	uint8_t *p = scratch;
	uint8_t *ybuf[3], *m[3];
	for (uint8_t *&b : ybuf)
		b = p, p += w;
	uint8_t *const cp = p; // chroma line of the even line of a pair
	p += w;
	uint8_t *const cc = p; // of the odd line
	p += w;
	for (uint8_t *&b : m)
		b = p, p += w; // the three chroma lines of 4:2:0 that a group of six lines makes
	uint8_t *const tmp = p;
	p += w + 32;
	uint8_t *const uvo = p;

	const uint8_t *yrow[3] = {};
	for (size_t g = 0; g < h / 6; g++) {
		for (int k = 0; k < 6; k++) {
			yrow[k % 3] = fetch(g * 6 + k, ybuf[k % 3], (k & 1) ? cc : cp);
			if (k & 1)
				ops.avg(m[k / 2], cp, cc, w);
			if (k % 3 == 2) { // three luma lines become two
				const size_t orow = g * 4 + (size_t)(k / 3) * 2;
				ops.vrow(tmp, yrow[0], yrow[1], w);
				ops.hrow(o.y + orow * o.y_ls, tmp, w, 1);
				ops.vrow(tmp, yrow[2], yrow[1], w);
				ops.hrow(o.y + (orow + 1) * o.y_ls, tmp, w, 1);
			}
		}
		ops.vrow(tmp, m[0], m[1], w);
		put_chroma_row(o, g * 2, tmp, w, uvo, ops);
		ops.vrow(tmp, m[2], m[1], w);
		put_chroma_row(o, g * 2 + 1, tmp, w, uvo, ops);
	}
}

} // namespace

void reduce32_packed422(const OutPlanes &o, const uint8_t *s, size_t sls, Packed422 f, size_t w, size_t h, uint8_t *scratch,
			bool simd)
{
	if (!reduce32_sizes_ok(w, h))
		return;
	const Ops &ops = ops_for(simd);
	reduce_422(o, w, h, scratch, ops, [&](size_t row, uint8_t *ybuf, uint8_t *cdst) -> const uint8_t * {
		ops.unpack(ybuf, cdst, s + row * sls, w, f);
		return ybuf;
	});
}

void reduce32_i422(const OutPlanes &o, const uint8_t *y, size_t yls, const uint8_t *u, size_t uls, const uint8_t *v,
		   size_t vls, size_t w, size_t h, uint8_t *scratch, bool simd)
{
	if (!reduce32_sizes_ok(w, h))
		return;
	const Ops &ops = ops_for(simd);
	reduce_422(o, w, h, scratch, ops, [&](size_t row, uint8_t *, uint8_t *cdst) -> const uint8_t * {
		ops.interleave(cdst, u + row * uls, v + row * vls, w / 2);
		return y + row * yls;
	});
}

void reduce32_bgrx(const OutPlanes &o, const uint8_t *s, size_t sls, size_t w, size_t h, YuvMatrix m, uint8_t *scratch,
		   bool simd)
{
	if (!reduce32_sizes_ok(w, h))
		return;
	const Ops &ops = ops_for(simd);
	const RgbCoef k = make_coef(m);
	const size_t ow = w / 3 * 2;
	uint8_t *const tmp = scratch; // 4 w + 32
	uint8_t *const r0 = tmp + 4 * w + 32;
	uint8_t *const r1 = r0 + 4 * ow;
	for (size_t t = 0; t < h / 3; t++) { // three lines become two, and two lines make one chroma line
		const uint8_t *a = s + 3 * t * sls;
		ops.vrow(tmp, a, a + sls, 4 * w);
		ops.hrow(r0, tmp, 4 * w, 4);
		ops.vrow(tmp, a + 2 * sls, a + sls, 4 * w);
		ops.hrow(r1, tmp, 4 * w, 4);
		ops.bgrx_y(o.y + 2 * t * o.y_ls, r0, ow, k);
		ops.bgrx_y(o.y + (2 * t + 1) * o.y_ls, r1, ow, k);
		ops.bgrx_c(o.u + t * o.u_ls, o.v ? o.v + t * o.v_ls : nullptr, r0, r1, 0, ow, k);
	}
}

void convert_packed422(const OutPlanes &o, const uint8_t *s, size_t sls, Packed422 f, size_t w, size_t h, uint8_t *scratch,
		       bool simd)
{
	if (!convert_sizes_ok(w, h))
		return;
	const Ops &ops = ops_for(simd);
	uint8_t *const cp = scratch; // chroma line (U V pairs) of the even line of a pair
	uint8_t *const cc = cp + w;  // of the odd line
	uint8_t *const uvo = cc + w; // the mean of both
	for (size_t t = 0; t < h / 2; t++) {
		const uint8_t *a = s + 2 * t * sls;
		ops.unpack(o.y + 2 * t * o.y_ls, cp, a, w, f);
		ops.unpack(o.y + (2 * t + 1) * o.y_ls, cc, a + sls, w, f);
		if (!o.v) {
			ops.avg(o.u + t * o.u_ls, cp, cc, w);
		} else {
			ops.avg(uvo, cp, cc, w);
			ops.deinterleave(o.u + t * o.u_ls, o.v + t * o.v_ls, uvo, w / 2);
		}
	}
}

void convert_bgrx(const OutPlanes &o, const uint8_t *s, size_t sls, size_t w, size_t h, YuvMatrix m, uint8_t *, bool simd)
{
	if (!convert_sizes_ok(w, h))
		return;
	const Ops &ops = ops_for(simd);
	const RgbCoef k = make_coef(m);
	for (size_t t = 0; t < h / 2; t++) { // two lines make one chroma line
		const uint8_t *r0 = s + 2 * t * sls, *r1 = r0 + sls;
		ops.bgrx_y(o.y + 2 * t * o.y_ls, r0, w, k);
		ops.bgrx_y(o.y + (2 * t + 1) * o.y_ls, r1, w, k);
		ops.bgrx_c(o.u + t * o.u_ls, o.v ? o.v + t * o.v_ls : nullptr, r0, r1, 0, w, k);
	}
}

} // namespace kern
} // namespace ntjc
