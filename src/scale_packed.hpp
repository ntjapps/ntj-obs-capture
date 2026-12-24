// 3:2 reductions (1920x1080 to 1280x720, and every size of that ratio) and conversions at the same size (1280x720 to
// 1280x720) for the formats that src/scale_kernels.hpp does not cover: packed 4:2:2 (UYVY, YUY2, YVYU), planar I422 (only
// the reduction), and BGRX/BGRA. Output is I420 or NV12.
//
//  * Luma: exactly the filter of reduce32_plane (two lines mixed 85/128 + 43/128, then three pixels to two, each step
//    rounded to 8 bits), so a camera of any kind gets the same picture position and sharpness as the NV12 path.
//  * Chroma of 4:2:2 (UYVY, YUY2, YVYU, I422): two chroma lines are averaged (chroma422to420), then reduce32_plane runs on
//    the chroma samples. The bytes are exactly those of "convert to I422 planes, chroma422to420, reduce32_plane", so a
//    4:2:2 camera and a 4:2:0 camera that show the same picture give the same file.
//  * BGRX/BGRA (alpha is ignored; full range RGB in, limited range YCbCr out, BT.709 or BT.601): the colours are reduced
//    with the same two filters first (4 bytes per pixel), then Y is computed for every output pixel, and Cb/Cr from the
//    output pixels 2 j - 1, 2 j, 2 j + 1 (weights 1 2 1) of two lines. The chroma sits on the left pixel of its pair, half way
//    between the two lines: where H.264 players expect it when a file says nothing, and where OBS puts it in the stream.
//
// Same size (convert_*): the same luma, the same chroma samples (4:2:2: the mean of two lines, on the left pixel of each pair
// as in the source; RGB: the weights 1 2 1 on the source pixels) and the same colour constants, without the reduction. So a
// camera gives a file with the same colours and the same chroma places whether it is reduced or not.
//
// Sizes: reductions need w and h multiples of 6 (the gate the NV12 path has), so every output is exactly 2/3; conversions need
// even w and h, any width (the rows end with the plain C code). No libobs, so the unit tests run without OBS. The plain C
// version gives the same bytes as the SSSE3 one (the tests compare them).
#pragma once

#include <cstddef>
#include <cstdint>

#include "scale_kernels.hpp"

namespace ntjc {
namespace kern {

enum class Packed422 { UYVY, YUY2, YVYU };
enum class YuvMatrix { BT709, BT601 };

// Output planes. v == nullptr: NV12 (u is the plane of interleaved U, V pairs); otherwise I420.
struct OutPlanes {
	uint8_t *y = nullptr;
	size_t y_ls = 0;
	uint8_t *u = nullptr;
	size_t u_ls = 0;
	uint8_t *v = nullptr;
	size_t v_ls = 0;
};

// Bytes of scratch (no particular alignment) that the functions below need for a picture w pixels wide.
inline size_t reduce32_scratch_bytes(size_t w) { return 16 * w + 256; }

// True when the sizes can be reduced: both multiples of 6 and at least 6.
inline bool reduce32_sizes_ok(size_t w, size_t h) { return w >= 6 && h >= 6 && w % 6 == 0 && h % 6 == 0; }

// `simd` selects the SSSE3 version and may only be true when have_ssse3() is.
// Packed 4:2:2: s has h lines of w * 2 bytes at sls.
void reduce32_packed422(const OutPlanes &o, const uint8_t *s, size_t sls, Packed422 f, size_t w, size_t h, uint8_t *scratch,
			bool simd);
// Planar 4:2:2: y is w x h, u and v are w/2 x h.
void reduce32_i422(const OutPlanes &o, const uint8_t *y, size_t yls, const uint8_t *u, size_t uls, const uint8_t *v,
		   size_t vls, size_t w, size_t h, uint8_t *scratch, bool simd);
// BGRX or BGRA: s has h lines of w * 4 bytes.
void reduce32_bgrx(const OutPlanes &o, const uint8_t *s, size_t sls, size_t w, size_t h, YuvMatrix m, uint8_t *scratch,
		   bool simd);

// ---- same size

// True when the sizes can be converted: both even and at least 2.
inline bool convert_sizes_ok(size_t w, size_t h) { return w >= 2 && h >= 2 && w % 2 == 0 && h % 2 == 0; }
// Bytes of scratch for a picture w pixels wide (no particular alignment); BGRX/BGRA need none.
inline size_t convert_scratch_bytes(size_t w) { return 3 * w; }

// Packed 4:2:2 to I420/NV12 at the same size: s has h lines of w * 2 bytes at sls; o is w x h.
void convert_packed422(const OutPlanes &o, const uint8_t *s, size_t sls, Packed422 f, size_t w, size_t h, uint8_t *scratch,
		       bool simd);
// BGRX or BGRA to I420/NV12 at the same size: s has h lines of w * 4 bytes.
void convert_bgrx(const OutPlanes &o, const uint8_t *s, size_t sls, size_t w, size_t h, YuvMatrix m, uint8_t *scratch,
		  bool simd);

} // namespace kern
} // namespace ntjc
