// Tests of src/scale_packed.* (the 3:2 reductions and the conversions at the same size): SSSE3 against plain C, against the
// existing kernels, against a slow reference in floating point, borders (build with -fsanitize=address,undefined: every buffer
// is malloc'ed with exactly the bytes the picture needs, at an address that is not aligned), colour patches. No libobs.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "check.hpp"
#include "../src/scale_packed.hpp"

using namespace ntjc::kern;

namespace {

// A buffer of exactly n bytes at address (malloc + off): one byte too far is an ASAN error.
struct Buf {
	uint8_t *raw = nullptr, *p = nullptr;
	size_t n = 0, off = 0;
	Buf(size_t n_, size_t off_, int fill) : n(n_), off(off_)
	{
		raw = (uint8_t *)std::malloc(n + off);
		p = raw + off;
		std::memset(raw, fill, n + off);
	}
	~Buf() { std::free(raw); }
	Buf(const Buf &) = delete;
	Buf &operator=(const Buf &) = delete;
};

struct Plane {
	size_t w = 0, h = 0, ls = 0;
	std::unique_ptr<Buf> b;
	uint8_t *data() const { return b->p; }
	Plane() = default;
	Plane(size_t w_, size_t h_, size_t pad, size_t off, int fill) : w(w_), h(h_), ls(w_ + pad)
	{
		b.reset(new Buf((h - 1) * ls + w, off, fill));
	}
	void fill_random(std::mt19937 &rnd) // the padding as well: nothing may depend on it
	{
		for (size_t i = 0; i < b->n; i++)
			b->p[i] = (uint8_t)rnd();
	}
	// bytes of the padding that are not 0xAA (only meaningful for planes that were filled with 0xAA first)
	size_t bad_padding() const
	{
		size_t bad = 0;
		for (size_t y = 0; y < h; y++)
			for (size_t x = w; x < ls && y * ls + x < b->n; x++)
				bad += b->p[y * ls + x] != 0xAA;
		return bad;
	}
	bool same(const Plane &o) const
	{
		for (size_t y = 0; y < h; y++)
			if (std::memcmp(data() + y * ls, o.data() + y * o.ls, w))
				return false;
		return true;
	}
};

struct Out {
	Plane y, u, v; // NV12: u is w x h/2 interleaved, v unused
	bool nv12;
	OutPlanes planes()
	{
		OutPlanes o;
		o.y = y.data(), o.y_ls = y.ls, o.u = u.data(), o.u_ls = u.ls;
		if (!nv12)
			o.v = v.data(), o.v_ls = v.ls;
		return o;
	}
	Out(size_t ow, size_t oh, bool nv12_, size_t pad, size_t off) : nv12(nv12_)
	{
		y = Plane(ow, oh, pad, off, 0xAA);
		if (nv12) {
			u = Plane(ow, oh / 2, pad, off + 1, 0xAA);
		} else {
			u = Plane(ow / 2, oh / 2, pad, off + 3, 0xAA);
			v = Plane(ow / 2, oh / 2, pad, off + 5, 0xAA);
		}
	}
	size_t bad_padding() const { return y.bad_padding() + u.bad_padding() + (nv12 ? 0 : v.bad_padding()); }
	bool same(const Out &o) const { return y.same(o.y) && u.same(o.u) && (nv12 || v.same(o.v)); }
};

// ---- the picture content, as planes of 4:2:2: y w x h, u and v w/2 x h

struct Pic422 {
	size_t w, h;
	std::vector<uint8_t> y, u, v;
	Pic422(size_t w_, size_t h_) : w(w_), h(h_), y(w_ * h_), u(w_ / 2 * h_), v(w_ / 2 * h_) {}
};

Pic422 random_pic(size_t w, size_t h, unsigned seed)
{
	std::mt19937 rnd(seed);
	Pic422 p(w, h);
	for (auto *pl : {&p.y, &p.u, &p.v})
		for (auto &b : *pl)
			b = (uint8_t)rnd();
	return p;
}

// smooth content with a few hard edges, closer to a camera than noise is
Pic422 smooth_pic(size_t w, size_t h, unsigned seed)
{
	std::mt19937 rnd(seed);
	Pic422 p(w, h);
	for (size_t y = 0; y < h; y++)
		for (size_t x = 0; x < w; x++) {
			double v = 128 + 90 * std::sin(x * 0.05 + seed) * std::cos(y * 0.03) + (((x / 37 + y / 23) & 1) ? 25 : -25);
			p.y[y * w + x] = (uint8_t)std::clamp((int)v + (int)(rnd() % 3), 0, 255);
		}
	for (size_t y = 0; y < h; y++)
		for (size_t x = 0; x < w / 2; x++) {
			p.u[y * (w / 2) + x] = (uint8_t)std::clamp((int)(128 + 100 * std::sin(x * 0.04 + y * 0.01)) + (int)(rnd() % 3), 16, 240);
			p.v[y * (w / 2) + x] = (uint8_t)std::clamp((int)(128 + 100 * std::cos(x * 0.03 - y * 0.02)) + (int)(rnd() % 3), 16, 240);
		}
	return p;
}

// the picture as a source of the given kind; `pad` bytes of random after every line, at an address `off` bytes past a malloc
struct Src {
	Plane a, b, c; // packed: a. i422: a = y, b = u, c = v.
};

Src make_packed(const Pic422 &p, Packed422 f, size_t pad, size_t off, std::mt19937 &rnd)
{
	Src s;
	s.a = Plane(p.w * 2, p.h, pad, off, 0);
	s.a.fill_random(rnd);
	for (size_t y = 0; y < p.h; y++)
		for (size_t x = 0; x < p.w; x += 2) {
			uint8_t *d = s.a.data() + y * s.a.ls + 2 * x;
			const uint8_t y0 = p.y[y * p.w + x], y1 = p.y[y * p.w + x + 1], u = p.u[y * (p.w / 2) + x / 2],
				      v = p.v[y * (p.w / 2) + x / 2];
			if (f == Packed422::UYVY)
				d[0] = u, d[1] = y0, d[2] = v, d[3] = y1;
			else if (f == Packed422::YUY2)
				d[0] = y0, d[1] = u, d[2] = y1, d[3] = v;
			else
				d[0] = y0, d[1] = v, d[2] = y1, d[3] = u;
		}
	return s;
}

Src make_i422(const Pic422 &p, size_t pad, size_t off, std::mt19937 &rnd)
{
	Src s;
	s.a = Plane(p.w, p.h, pad, off, 0);
	s.b = Plane(p.w / 2, p.h, pad, off + 1, 0);
	s.c = Plane(p.w / 2, p.h, pad, off + 2, 0);
	for (Plane *pl : {&s.a, &s.b, &s.c})
		pl->fill_random(rnd);
	for (size_t y = 0; y < p.h; y++) {
		std::memcpy(s.a.data() + y * s.a.ls, &p.y[y * p.w], p.w);
		std::memcpy(s.b.data() + y * s.b.ls, &p.u[y * (p.w / 2)], p.w / 2);
		std::memcpy(s.c.data() + y * s.c.ls, &p.v[y * (p.w / 2)], p.w / 2);
	}
	return s;
}

// a BGRX picture from the RGB values: 3 bytes per pixel, r g b
struct PicRgb {
	size_t w, h;
	std::vector<uint8_t> rgb;
	PicRgb(size_t w_, size_t h_) : w(w_), h(h_), rgb(w_ * h_ * 3) {}
};

PicRgb random_rgb(size_t w, size_t h, unsigned seed)
{
	std::mt19937 rnd(seed);
	PicRgb p(w, h);
	for (auto &b : p.rgb)
		b = (uint8_t)rnd();
	return p;
}

PicRgb smooth_rgb(size_t w, size_t h, unsigned seed)
{
	std::mt19937 rnd(seed);
	PicRgb p(w, h);
	for (size_t y = 0; y < h; y++)
		for (size_t x = 0; x < w; x++) {
			const double r = 128 + 100 * std::sin(x * 0.05 + seed), g = 128 + 100 * std::cos(y * 0.04), b = 128 + 100 * std::sin((x + y) * 0.03);
			const int e = ((x / 29 + y / 17) & 1) ? 30 : -30;
			p.rgb[(y * w + x) * 3 + 0] = (uint8_t)std::clamp((int)r + e + (int)(rnd() % 3), 0, 255);
			p.rgb[(y * w + x) * 3 + 1] = (uint8_t)std::clamp((int)g - e + (int)(rnd() % 3), 0, 255);
			p.rgb[(y * w + x) * 3 + 2] = (uint8_t)std::clamp((int)b + (int)(rnd() % 3), 0, 255);
		}
	return p;
}

Plane make_bgrx(const PicRgb &p, size_t pad, size_t off, std::mt19937 &rnd, int alpha)
{
	Plane s(p.w * 4, p.h, pad, off, 0);
	s.fill_random(rnd);
	for (size_t y = 0; y < p.h; y++)
		for (size_t x = 0; x < p.w; x++) {
			uint8_t *d = s.data() + y * s.ls + 4 * x;
			d[0] = p.rgb[(y * p.w + x) * 3 + 2], d[1] = p.rgb[(y * p.w + x) * 3 + 1], d[2] = p.rgb[(y * p.w + x) * 3 + 0];
			d[3] = alpha >= 0 ? (uint8_t)alpha : (uint8_t)rnd();
		}
	return s;
}

// ---- slow references

// mean of the 1.5 x 1.5 input pixels that output pixel (ox, oy) covers, in floating point
double box32(const std::vector<double> &v, size_t w, size_t h, size_t ox, size_t oy)
{
	auto cover = [](size_t o, size_t i) {
		const double a = o * 1.5, b = a + 1.5;
		return std::max(0.0, std::min(b, (double)i + 1) - std::max(a, (double)i));
	};
	double sum = 0, wsum = 0;
	for (size_t y = oy * 3 / 2; y <= std::min(h - 1, oy * 3 / 2 + 2); y++)
		for (size_t x = ox * 3 / 2; x <= std::min(w - 1, ox * 3 / 2 + 2); x++) {
			const double wt = cover(ox, x) * cover(oy, y);
			sum += wt * v[y * w + x];
			wsum += wt;
		}
	return sum / wsum;
}

std::vector<double> to_double(const std::vector<uint8_t> &v)
{
	return std::vector<double>(v.begin(), v.end());
}

struct Err {
	double y = 0, c = 0;
};

// Largest |output - ideal| for a 4:2:2 picture. Ideal luma: the exact mean of the covered pixels. Ideal chroma: the two
// chroma lines of a 4:2:0 line averaged, then the same exact mean on the chroma samples (what the NV12 path means to do).
Err error_422(const Pic422 &p, const Out &o)
{
	Err e;
	const size_t ow = p.w / 3 * 2, oh = p.h / 3 * 2;
	const std::vector<double> yd = to_double(p.y);
	for (size_t y = 0; y < oh; y++)
		for (size_t x = 0; x < ow; x++)
			e.y = std::max(e.y, std::fabs(box32(yd, p.w, p.h, x, y) - o.y.data()[y * o.y.ls + x]));
	const size_t cw = p.w / 2, ch = p.h / 2;
	std::vector<double> ud(cw * ch), vd(cw * ch);
	for (size_t y = 0; y < ch; y++)
		for (size_t x = 0; x < cw; x++) {
			ud[y * cw + x] = (p.u[2 * y * cw + x] + p.u[(2 * y + 1) * cw + x]) / 2.0;
			vd[y * cw + x] = (p.v[2 * y * cw + x] + p.v[(2 * y + 1) * cw + x]) / 2.0;
		}
	for (size_t y = 0; y < ch / 3 * 2; y++)
		for (size_t x = 0; x < cw / 3 * 2; x++) {
			const double eu = box32(ud, cw, ch, x, y), ev = box32(vd, cw, ch, x, y);
			double gu, gv;
			if (o.nv12)
				gu = o.u.data()[y * o.u.ls + 2 * x], gv = o.u.data()[y * o.u.ls + 2 * x + 1];
			else
				gu = o.u.data()[y * o.u.ls + x], gv = o.v.data()[y * o.v.ls + x];
			e.c = std::max({e.c, std::fabs(eu - gu), std::fabs(ev - gv)});
		}
	return e;
}

struct Kb {
	double kr, kb;
};
Kb kb_for(YuvMatrix m) { return m == YuvMatrix::BT709 ? Kb{0.2126, 0.0722} : Kb{0.299, 0.114}; }

void rgb_to_ycc(double r, double g, double b, YuvMatrix m, double &y, double &cb, double &cr)
{
	const Kb k = kb_for(m);
	const double yy = k.kr * r + (1 - k.kr - k.kb) * g + k.kb * b;
	y = 16 + 219.0 / 255 * yy;
	cb = 128 + 224.0 / 255 * 0.5 * (b - yy) / (1 - k.kb);
	cr = 128 + 224.0 / 255 * 0.5 * (r - yy) / (1 - k.kr);
}

// Largest error of an RGB picture: luma is the exact mean of the covered pixels' Y; chroma is the exact mean of the covered
// pixels' Cb and Cr at the output pixels 2 j - 1, 2 j, 2 j + 1 (weights 1 2 1) of two lines
Err error_rgb(const PicRgb &p, YuvMatrix m, const Out &o)
{
	Err e;
	const size_t w = p.w, h = p.h, ow = w / 3 * 2, oh = h / 3 * 2;
	std::vector<double> yd(w * h), cbd(w * h), crd(w * h);
	for (size_t i = 0; i < w * h; i++)
		rgb_to_ycc(p.rgb[3 * i], p.rgb[3 * i + 1], p.rgb[3 * i + 2], m, yd[i], cbd[i], crd[i]);
	for (size_t y = 0; y < oh; y++)
		for (size_t x = 0; x < ow; x++)
			e.y = std::max(e.y, std::fabs(box32(yd, w, h, x, y) - o.y.data()[y * o.y.ls + x]));
	for (size_t t = 0; t < oh / 2; t++)
		for (size_t j = 0; j < ow / 2; j++) {
			double sb = 0, sr = 0;
			for (size_t y = 2 * t; y < 2 * t + 2; y++)
				for (int d = -1; d <= 1; d++) {
					const size_t x = 2 * j + d == (size_t)-1 ? 0 : 2 * j + d;
					const double wt = d ? 0.125 : 0.25;
					sb += wt * box32(cbd, w, h, x, y), sr += wt * box32(crd, w, h, x, y);
				}
			double gu, gv;
			if (o.nv12)
				gu = o.u.data()[t * o.u.ls + 2 * j], gv = o.u.data()[t * o.u.ls + 2 * j + 1];
			else
				gu = o.u.data()[t * o.u.ls + j], gv = o.v.data()[t * o.v.ls + j];
			e.c = std::max({e.c, std::fabs(sb - gu), std::fabs(sr - gv)});
		}
	return e;
}

// ---- running

struct Sizes {
	size_t w, h;
};
const Sizes kSizes[] = {{6, 6},     {18, 6},    {30, 12},   {36, 18},    {54, 6},    {66, 12},   {96, 36},  {102, 18},
			{198, 54},  {258, 30},  {1002, 18}, {960, 540},  {1920, 1080}};

enum class Kind { UYVY, YUY2, YVYU, I422, BGRX };
const char *name(Kind k)
{
	static const char *const n[] = {"UYVY", "YUY2", "YVYU", "I422", "BGRX"};
	return n[(int)k];
}

std::vector<uint8_t> scratch_for(size_t w)
{
	return std::vector<uint8_t>(reduce32_scratch_bytes(w), 0x5C);
}

// Runs one kind on one picture. `src_seed` changes what the padding of the source holds. conv: the conversion at the same
// size (no I422 there) instead of the 3:2 reduction.
struct Case {
	Kind k;
	const Pic422 *yuv;
	const PicRgb *rgb;
	YuvMatrix m;
	bool conv = false;
};

void run(const Case &c, size_t pad, size_t off, unsigned src_seed, bool simd, Out &o)
{
	std::mt19937 rnd(src_seed);
	const size_t w = c.k == Kind::BGRX ? c.rgb->w : c.yuv->w, h = c.k == Kind::BGRX ? c.rgb->h : c.yuv->h;
	// the scratch is a heap vector with a few spare bytes in the test (conversions: exactly what they need); the real size of
	// the reductions is checked in exact_scratch
	std::vector<uint8_t> sc(c.conv ? convert_scratch_bytes(w) : reduce32_scratch_bytes(w), 0x5C);
	OutPlanes op = o.planes();
	if (c.k == Kind::BGRX) {
		Plane s = make_bgrx(*c.rgb, pad, off, rnd, -1);
		if (c.conv)
			convert_bgrx(op, s.data(), s.ls, w, h, c.m, sc.data(), simd);
		else
			reduce32_bgrx(op, s.data(), s.ls, w, h, c.m, sc.data(), simd);
	} else if (c.k == Kind::I422) {
		Src s = make_i422(*c.yuv, pad, off, rnd);
		reduce32_i422(op, s.a.data(), s.a.ls, s.b.data(), s.b.ls, s.c.data(), s.c.ls, w, h, sc.data(), simd);
	} else {
		const Packed422 f = c.k == Kind::UYVY ? Packed422::UYVY : c.k == Kind::YUY2 ? Packed422::YUY2 : Packed422::YVYU;
		Src s = make_packed(*c.yuv, f, pad, off, rnd);
		if (c.conv)
			convert_packed422(op, s.a.data(), s.a.ls, f, w, h, sc.data(), simd);
		else
			reduce32_packed422(op, s.a.data(), s.a.ls, f, w, h, sc.data(), simd);
	}
}

// the SSSE3 rows give the plain bytes; nothing outside the lines is written; the padding of the source does not matter;
// a source and a destination at odd addresses work
void equivalence_and_borders()
{
	const bool fast = have_ssse3();
	std::printf("  SSSE3 available: %s\n", fast ? "yes" : "no (only the plain version is tested)");
	int cases = 0;
	for (const Sizes &sz : kSizes) {
		const Pic422 yuv = random_pic(sz.w, sz.h, (unsigned)(sz.w * 7 + sz.h));
		PicRgb rgb = random_rgb(sz.w, sz.h, (unsigned)(sz.w * 11 + sz.h));
		for (size_t i = 0; i < rgb.rgb.size() / 2; i++) // the upper half only 0 and 255: the largest sums
			rgb.rgb[i] = rgb.rgb[i] & 1 ? 255 : 0;
		const size_t ow = sz.w / 3 * 2, oh = sz.h / 3 * 2;
		for (Kind k : {Kind::UYVY, Kind::YUY2, Kind::YVYU, Kind::I422, Kind::BGRX})
			for (bool nv12 : {true, false}) {
				const Case c = {k, &yuv, &rgb, nv12 ? YuvMatrix::BT709 : YuvMatrix::BT601};
				for (size_t pad : {(size_t)0, (size_t)5, (size_t)64})
					for (size_t off : {(size_t)0, (size_t)1, (size_t)7}) {
						if (sz.w * sz.h > 200000 && !(pad == 64 && off == 1))
							continue; // big pictures: one padding and one address (the small ones do all)
						Out a(ow, oh, nv12, pad ? pad / 2 : 0, off), b(ow, oh, nv12, pad ? pad / 2 : 0, off + 2),
							d(ow, oh, nv12, pad ? pad / 2 : 0, off + 3);
						run(c, pad, off, 1, false, a);
						CHECK_EQ(a.bad_padding(), (size_t)0);
						run(c, pad, off + 1, 99, false, d); // other padding content, other address
						CHECK(a.same(d));
						if (fast) {
							run(c, pad, off + 4, 7, true, b);
							CHECK_EQ(b.bad_padding(), (size_t)0);
							CHECK(a.same(b));
						}
						cases++;
					}
			}
	}
	std::printf("  %d combinations of size, format, output, padding and address\n", cases);
}

// "convert to planes, chroma422to420, reduce32_plane" is what the NV12 camera path would do to a 4:2:0 picture
void same_as_existing_path()
{
	for (const Sizes &sz : {Sizes{96, 36}, Sizes{1920, 1080}, Sizes{198, 54}, Sizes{6, 6}}) {
		const Pic422 p = random_pic(sz.w, sz.h, 5);
		const size_t w = sz.w, h = sz.h, ow = w / 3 * 2, oh = h / 3 * 2, cw = w / 2, ch = h / 2;
		std::vector<uint8_t> c420u(cw * ch), c420v(cw * ch), tmp(w + 32);
		chroma422to420(c420u.data(), cw, p.u.data(), cw, cw, ch);
		chroma422to420(c420v.data(), cw, p.v.data(), cw, cw, ch);
		std::vector<uint8_t> ey(ow * oh), euv(ow * oh / 2), eu(ow / 2 * oh / 2), ev(ow / 2 * oh / 2), nv(cw * 2 * ch);
		reduce32_plane(ey.data(), ow, p.y.data(), w, w, h, 1, tmp.data(), false);
		reduce32_plane(eu.data(), ow / 2, c420u.data(), cw, cw, ch, 1, tmp.data(), false);
		reduce32_plane(ev.data(), ow / 2, c420v.data(), cw, cw, ch, 1, tmp.data(), false);
		for (size_t i = 0; i < cw * ch; i++)
			nv[2 * i] = c420u[i], nv[2 * i + 1] = c420v[i];
		reduce32_plane(euv.data(), ow, nv.data(), w, w, ch, 2, tmp.data(), false);
		for (bool simd : {false, true}) {
			if (simd && !have_ssse3())
				continue;
			for (Kind k : {Kind::UYVY, Kind::YUY2, Kind::YVYU, Kind::I422}) {
				const Case c = {k, &p, nullptr, YuvMatrix::BT709};
				Out n(ow, oh, true, 0, 0), i(ow, oh, false, 0, 0);
				run(c, 0, 0, 3, simd, n);
				run(c, 0, 0, 3, simd, i);
				bool ok = true;
				for (size_t y = 0; y < oh; y++)
					ok = ok && !std::memcmp(n.y.data() + y * n.y.ls, &ey[y * ow], ow) &&
					     !std::memcmp(i.y.data() + y * i.y.ls, &ey[y * ow], ow);
				for (size_t y = 0; y < oh / 2; y++)
					ok = ok && !std::memcmp(n.u.data() + y * n.u.ls, &euv[y * ow], ow) &&
					     !std::memcmp(i.u.data() + y * i.u.ls, &eu[y * (ow / 2)], ow / 2) &&
					     !std::memcmp(i.v.data() + y * i.v.ls, &ev[y * (ow / 2)], ow / 2);
				CHECK(ok);
				if (!ok)
					std::printf("   differs: %s %zux%zu simd=%d\n", name(k), w, h, (int)simd);
			}
		}
	}
}

void against_float_reference()
{
	std::printf("  largest error against the exact mean in floating point (levels of 255):\n");
	std::printf("    %-6s %-9s %-7s  luma  chroma\n", "format", "content", "size");
	struct Row {
		const char *what;
		bool smooth;
	};
	for (const Row &r : {Row{"noise", false}, Row{"smooth", true}})
		for (const Sizes &sz : {Sizes{96, 36}, Sizes{1920, 1080}}) {
			const Pic422 yuv = r.smooth ? smooth_pic(sz.w, sz.h, 3) : random_pic(sz.w, sz.h, 3);
			const PicRgb rgb = r.smooth ? smooth_rgb(sz.w, sz.h, 3) : random_rgb(sz.w, sz.h, 3);
			const size_t ow = sz.w / 3 * 2, oh = sz.h / 3 * 2;
			for (Kind k : {Kind::UYVY, Kind::I422, Kind::BGRX})
				for (YuvMatrix m : {YuvMatrix::BT709, YuvMatrix::BT601}) {
					if (k != Kind::BGRX && m == YuvMatrix::BT601)
						continue;
					for (bool nv12 : {true, false}) {
						Out o(ow, oh, nv12, 0, 0);
						const Case c = {k, &yuv, &rgb, m};
						run(c, 0, 0, 1, have_ssse3(), o);
						const Err e = k == Kind::BGRX ? error_rgb(rgb, m, o) : error_422(yuv, o);
						std::printf("    %-6s %-9s %zux%-4zu  %4.2f  %4.2f   %s %s\n", name(k), r.what, sz.w, sz.h, e.y, e.c,
							    k == Kind::BGRX ? (m == YuvMatrix::BT709 ? "BT.709" : "BT.601") : "", nv12 ? "NV12" : "I420");
						// the 85/128 and 43/128 weights are not 2/3 and 1/3 (existing test: 2 levels), plus two roundings
						// on the way; RGB adds the rounding of the 8 bit colour matrix
						CHECK(e.y <= (k == Kind::BGRX ? 3.01 : 2.51));
						CHECK(e.c <= (k == Kind::BGRX ? 3.01 : 2.51));
					}
				}
		}
}

// flat colours, also at the extremes, give the known YCbCr
void colour_patches()
{
	struct P {
		int r, g, b;
		int y709, cb709, cr709, y601, cb601, cr601;
	};
	// values from the standard matrices, limited range, rounded
	const P patches[] = {
		{0, 0, 0, 16, 128, 128, 16, 128, 128},       {255, 255, 255, 235, 128, 128, 235, 128, 128},
		{128, 128, 128, 126, 128, 128, 126, 128, 128}, {255, 0, 0, 63, 102, 240, 82, 90, 240},
		{0, 255, 0, 173, 42, 26, 145, 54, 34},         {0, 0, 255, 32, 240, 118, 41, 240, 110},
		{255, 255, 0, 219, 16, 138, 210, 16, 146},     {0, 255, 255, 188, 154, 16, 170, 166, 16},
		{255, 0, 255, 78, 214, 230, 106, 202, 222},    {200, 100, 50, 117, 96, 174, 123, 91, 175},
	};
	const size_t w = 36, h = 18;
	for (bool conv : {false, true})
	for (const P &p : patches)
		for (YuvMatrix m : {YuvMatrix::BT709, YuvMatrix::BT601})
			for (bool simd : {false, true}) {
				if (simd && !have_ssse3())
					continue;
				const size_t ow = conv ? w : 24, oh = conv ? h : 12;
				PicRgb pic(w, h);
				for (size_t i = 0; i < w * h; i++)
					pic.rgb[3 * i] = (uint8_t)p.r, pic.rgb[3 * i + 1] = (uint8_t)p.g, pic.rgb[3 * i + 2] = (uint8_t)p.b;
				Out o(ow, oh, true, 0, 0), i(ow, oh, false, 0, 0);
				const Case c = {Kind::BGRX, nullptr, &pic, m, conv};
				run(c, 0, 0, 1, simd, o);
				run(c, 0, 0, 1, simd, i);
				const int ey = m == YuvMatrix::BT709 ? p.y709 : p.y601, ecb = m == YuvMatrix::BT709 ? p.cb709 : p.cb601,
					  ecr = m == YuvMatrix::BT709 ? p.cr709 : p.cr601;
				// flat: every output pixel is the same; the matrix is exact to a level
				bool ok = true;
				int worst = 0;
				for (size_t y = 0; y < oh; y++)
					for (size_t x = 0; x < ow; x++) {
						const int dy = std::abs(o.y.data()[y * o.y.ls + x] - ey);
						worst = std::max(worst, dy);
						ok = ok && o.y.data()[y * o.y.ls + x] == o.y.data()[0] && i.y.data()[y * i.y.ls + x] == o.y.data()[0];
					}
				for (size_t y = 0; y < oh / 2; y++)
					for (size_t x = 0; x < ow / 2; x++) {
						const int du = std::abs(o.u.data()[y * o.u.ls + 2 * x] - ecb), dv = std::abs(o.u.data()[y * o.u.ls + 2 * x + 1] - ecr);
						worst = std::max({worst, du, dv});
						ok = ok && o.u.data()[y * o.u.ls + 2 * x] == o.u.data()[0] && o.u.data()[y * o.u.ls + 2 * x + 1] == o.u.data()[1] &&
						     i.u.data()[y * i.u.ls + x] == o.u.data()[0] && i.v.data()[y * i.v.ls + x] == o.u.data()[1];
					}
				CHECK(ok);
				CHECK(worst <= 1); // values computed independently (python, double)
				if (!ok || worst > 1)
					std::printf("   patch %d,%d,%d %s: worst %d\n", p.r, p.g, p.b, m == YuvMatrix::BT709 ? "709" : "601", worst);
				// the extremes are exact: black, white and gray stay on their codes
				if (p.r == p.g && p.g == p.b && p.r != 128) {
					CHECK_EQ((int)o.y.data()[0], ey);
					CHECK_EQ((int)o.u.data()[0], 128);
					CHECK_EQ((int)o.u.data()[1], 128);
				}
			}
	// flat 4:2:2 stays flat and each of U, V, Y lands in its own plane, for each byte order
	for (bool conv : {false, true})
	for (Kind k : {Kind::UYVY, Kind::YUY2, Kind::YVYU, Kind::I422})
		for (bool simd : {false, true}) {
			if ((simd && !have_ssse3()) || (conv && k == Kind::I422))
				continue;
			Pic422 p(36, 18);
			std::fill(p.y.begin(), p.y.end(), 100);
			std::fill(p.u.begin(), p.u.end(), 60);
			std::fill(p.v.begin(), p.v.end(), 200);
			const size_t ow = conv ? 36 : 24, oh = conv ? 18 : 12;
			Out o(ow, oh, true, 0, 0), i(ow, oh, false, 0, 0);
			const Case c = {k, &p, nullptr, YuvMatrix::BT709, conv};
			run(c, 0, 0, 1, simd, o);
			run(c, 0, 0, 1, simd, i);
			bool ok = true;
			for (size_t y = 0; y < oh; y++)
				for (size_t x = 0; x < ow; x++)
					ok = ok && o.y.data()[y * o.y.ls + x] == 100 && i.y.data()[y * i.y.ls + x] == 100;
			for (size_t y = 0; y < oh / 2; y++)
				for (size_t x = 0; x < ow / 2; x++)
					ok = ok && o.u.data()[y * o.u.ls + 2 * x] == 60 && o.u.data()[y * o.u.ls + 2 * x + 1] == 200 &&
					     i.u.data()[y * i.u.ls + x] == 60 && i.v.data()[y * i.v.ls + x] == 200;
			CHECK(ok);
		}
}

// the alpha byte is not used; a gray picture in RGB gives the luma of the same picture sent as 4:2:2 (cameras alike)
void alpha_and_alike()
{
	const size_t w = 96, h = 36;
	const PicRgb rgb = smooth_rgb(w, h, 4);
	std::mt19937 rnd(1);
	for (bool conv : {false, true}) {
		const size_t ow = conv ? w : 64, oh = conv ? h : 24;
		for (bool simd : {false, true}) {
			if (simd && !have_ssse3())
				continue;
			Plane s0 = make_bgrx(rgb, 0, 0, rnd, 255), s1 = make_bgrx(rgb, 0, 0, rnd, 0), s2 = make_bgrx(rgb, 0, 0, rnd, -1);
			Out a(ow, oh, true, 0, 0), b(ow, oh, true, 0, 0), c(ow, oh, true, 0, 0);
			auto sc = scratch_for(w);
			auto f = conv ? convert_bgrx : reduce32_bgrx;
			f(a.planes(), s0.data(), s0.ls, w, h, YuvMatrix::BT709, sc.data(), simd);
			f(b.planes(), s1.data(), s1.ls, w, h, YuvMatrix::BT709, sc.data(), simd);
			f(c.planes(), s2.data(), s2.ls, w, h, YuvMatrix::BT709, sc.data(), simd);
			CHECK(a.same(b) && a.same(c));
		}
		// gray ramp with edges: RGB and the same luma as UYVY differ by at most 2 levels in luma, and chroma is 128 in both
		PicRgb g(w, h);
		Pic422 p(w, h);
		for (size_t y = 0; y < h; y++)
			for (size_t x = 0; x < w; x++) {
				const uint8_t v = (uint8_t)(((x * 5 + y * 3) % 200) + (((x / 7) & 1) ? 40 : 0));
				g.rgb[(y * w + x) * 3] = g.rgb[(y * w + x) * 3 + 1] = g.rgb[(y * w + x) * 3 + 2] = v;
				p.y[y * w + x] = (uint8_t)std::lround(16 + 219.0 / 255 * v);
			}
		std::fill(p.u.begin(), p.u.end(), 128);
		std::fill(p.v.begin(), p.v.end(), 128);
		Out o1(ow, oh, true, 0, 0), o2(ow, oh, true, 0, 0);
		run({Kind::BGRX, nullptr, &g, YuvMatrix::BT709, conv}, 0, 0, 1, have_ssse3(), o1);
		run({Kind::UYVY, &p, nullptr, YuvMatrix::BT709, conv}, 0, 0, 1, have_ssse3(), o2);
		int worst = 0, cw = 0;
		for (size_t y = 0; y < oh; y++)
			for (size_t x = 0; x < ow; x++)
				worst = std::max(worst, std::abs((int)o1.y.data()[y * o1.y.ls + x] - (int)o2.y.data()[y * o2.y.ls + x]));
		for (size_t y = 0; y < oh / 2; y++)
			for (size_t x = 0; x < ow; x++)
				cw = std::max(cw, std::max(std::abs((int)o1.u.data()[y * o1.u.ls + x] - 128),
							   std::abs((int)o2.u.data()[y * o2.u.ls + x] - 128)));
		std::printf("  %s: gray picture, RGB against UYVY: luma differs by at most %d, chroma off 128 by at most %d\n",
			    conv ? "same size" : "reduced", worst, cw);
		CHECK(worst <= (conv ? 1 : 2));
		CHECK_EQ(cw, 0);
	}
}

// Where the chroma samples sit. The input is a ramp of colour from left to right, so the value of a sample tells the place
// that it was taken from. H.264 players (and OBS's own stream) expect sample j on the left pixel of the output pair,
// which is at 3 j + 0.25 in input pixels (at the same size: at 2 j, the same left pixel). In UYVY the sample i of the input
// sits on input pixel 2 i.
void chroma_position()
{
	const size_t w = 192, h = 36;
	PicRgb rgb(w, h);
	Pic422 yuv(w, h);
	for (size_t y = 0; y < h; y++)
		for (size_t x = 0; x < w; x++) {
			rgb.rgb[3 * (y * w + x)] = (uint8_t)(20 + x);      // r up, b down, g fixed: Cr up, Cb down
			rgb.rgb[3 * (y * w + x) + 1] = 120;
			rgb.rgb[3 * (y * w + x) + 2] = (uint8_t)(220 - x);
			yuv.y[y * w + x] = 100;
			if (!(x & 1))
				yuv.u[(y * w + x) / 2] = (uint8_t)(220 - x), yuv.v[(y * w + x) / 2] = (uint8_t)(20 + x);
		}
	for (bool conv : {false, true})
	for (bool simd : {false, true}) {
		if (simd && !have_ssse3())
			continue;
		const size_t ow = conv ? w : 128, oh = conv ? h : 24;
		Out r(ow, oh, true, 0, 0), c(ow, oh, true, 0, 0);
		run({Kind::BGRX, nullptr, &rgb, YuvMatrix::BT709, conv}, 0, 0, 1, simd, r);
		run({Kind::UYVY, &yuv, nullptr, YuvMatrix::BT709, conv}, 0, 0, 1, simd, c);
		double off_rgb = 0, off_422 = 0;
		int n = 0;
		for (size_t j = 2; j + 2 < ow / 2; j++, n++) {
			double y, cb0, cr0, cb1, cr1;
			rgb_to_ycc(20, 120, 220, YuvMatrix::BT709, y, cb0, cr0);
			rgb_to_ycc(120, 120, 120, YuvMatrix::BT709, y, cb1, cr1); // 100 pixels further
			const uint8_t *o = r.u.data() + (oh / 4) * r.u.ls + 2 * j, *q = c.u.data() + (oh / 4) * c.u.ls + 2 * j;
			const double want = conv ? 2.0 * (double)j : 3.0 * (double)j + 0.25;
			off_rgb += ((o[1] - cr0) / (cr1 - cr0) + (o[0] - cb0) / (cb1 - cb0)) * 50 - want;
			off_422 += ((q[1] - 20.0) + (220.0 - q[0])) / 2 - want;
		}
		off_rgb /= n, off_422 /= n;
		std::printf("  %s: chroma is right of its place by %.2f (RGB) and %.2f (4:2:2) input pixels on average, simd %d\n",
			    conv ? "same size" : "reduced", off_rgb, off_422, (int)simd);
		CHECK(std::fabs(off_rgb) <= 0.15);
		CHECK(std::fabs(off_422) <= (conv ? 0.01 : 0.35)); // reduced: the filter of the NV12 path, kept so that all 4:2:x cameras are alike
	}
}

// sizes that are not accepted write nothing and read nothing
void refused_sizes()
{
	CHECK(!reduce32_sizes_ok(8, 6) && !reduce32_sizes_ok(6, 8) && !reduce32_sizes_ok(0, 0) && !reduce32_sizes_ok(1280, 720) &&
	      reduce32_sizes_ok(1920, 1080) && reduce32_sizes_ok(6, 6));
	Plane out(8, 8, 0, 0, 0xAA);
	OutPlanes o;
	o.y = out.data(), o.y_ls = 8, o.u = out.data(), o.u_ls = 8;
	auto sc = scratch_for(8);
	reduce32_bgrx(o, nullptr, 0, 8, 8, YuvMatrix::BT709, sc.data(), false);
	reduce32_packed422(o, nullptr, 0, Packed422::UYVY, 8, 8, sc.data(), false);
	reduce32_i422(o, nullptr, 0, nullptr, 0, nullptr, 0, 8, 8, sc.data(), false);
	CHECK_EQ(out.bad_padding() + (size_t)std::count(out.data(), out.data() + 64, 0xAA), (size_t)64);
}

// The scratch size must be enough: the functions work on exactly reduce32_scratch_bytes(w), in a malloc of that size
void exact_scratch()
{
	for (const Sizes &sz : {Sizes{6, 6}, Sizes{96, 36}, Sizes{1920, 1080}}) {
		const Pic422 yuv = random_pic(sz.w, sz.h, 8);
		const PicRgb rgb = random_rgb(sz.w, sz.h, 8);
		const size_t ow = sz.w / 3 * 2, oh = sz.h / 3 * 2;
		for (bool nv12 : {true, false})
			for (bool simd : {false, true}) {
				if (simd && !have_ssse3())
					continue;
				for (Kind k : {Kind::UYVY, Kind::I422, Kind::BGRX}) {
					std::mt19937 rnd(1);
					Buf sc(reduce32_scratch_bytes(sz.w), 3, 0x5C);
					Out o(ow, oh, nv12, 0, 1);
					if (k == Kind::BGRX) {
						Plane s = make_bgrx(rgb, 0, 1, rnd, -1);
						reduce32_bgrx(o.planes(), s.data(), s.ls, sz.w, sz.h, YuvMatrix::BT709, sc.p, simd);
					} else if (k == Kind::UYVY) {
						Src s = make_packed(yuv, Packed422::UYVY, 0, 1, rnd);
						reduce32_packed422(o.planes(), s.a.data(), s.a.ls, Packed422::UYVY, sz.w, sz.h, sc.p, simd);
					} else {
						Src s = make_i422(yuv, 0, 1, rnd);
						reduce32_i422(o.planes(), s.a.data(), s.a.ls, s.b.data(), s.b.ls, s.c.data(), s.c.ls, sz.w, sz.h, sc.p, simd);
					}
				}
			}
	}
	CHECK(true); // reaching here under ASAN is the check
}


// ---- conversions at the same size

// even sizes, also widths that end the 16 pixel steps of the SSSE3 rows in every way, and one line pair only
const Sizes kConvSizes[] = {{2, 2},   {4, 2},    {2, 6},    {14, 4},   {16, 2},    {18, 4},    {30, 6},   {34, 8},
			    {46, 10}, {66, 6},   {98, 12},  {250, 14}, {854, 480}, {1280, 720}, {1282, 18}, {1920, 4}};

// the SSSE3 rows give the plain bytes; nothing outside the lines is written, and no more is read; the padding of the source
// does not matter; a source and a destination at odd addresses work. The scratch of every call is exactly what is declared.
void convert_equivalence_and_borders()
{
	const bool fast = have_ssse3();
	int cases = 0;
	for (const Sizes &sz : kConvSizes) {
		const Pic422 yuv = random_pic(sz.w, sz.h, (unsigned)(sz.w * 7 + sz.h));
		PicRgb rgb = random_rgb(sz.w, sz.h, (unsigned)(sz.w * 11 + sz.h));
		for (size_t i = 0; i < rgb.rgb.size() / 2; i++)
			rgb.rgb[i] = rgb.rgb[i] & 1 ? 255 : 0;
		for (Kind k : {Kind::UYVY, Kind::YUY2, Kind::YVYU, Kind::BGRX})
			for (bool nv12 : {true, false}) {
				const Case c = {k, &yuv, &rgb, nv12 ? YuvMatrix::BT709 : YuvMatrix::BT601, true};
				for (size_t pad : {(size_t)0, (size_t)5, (size_t)64})
					for (size_t off : {(size_t)0, (size_t)1, (size_t)7}) {
						if (sz.w * sz.h > 200000 && !(pad == 64 && off == 1))
							continue;
						Out a(sz.w, sz.h, nv12, pad ? pad / 2 : 0, off), b(sz.w, sz.h, nv12, pad ? pad / 2 : 0, off + 2),
							d(sz.w, sz.h, nv12, pad ? pad / 2 : 0, off + 3);
						run(c, pad, off, 1, false, a);
						CHECK_EQ(a.bad_padding(), (size_t)0);
						run(c, pad, off + 1, 99, false, d);
						CHECK(a.same(d));
						if (fast) {
							run(c, pad, off + 4, 7, true, b);
							CHECK_EQ(b.bad_padding(), (size_t)0);
							CHECK(a.same(b));
						}
						cases++;
					}
			}
	}
	std::printf("  %d combinations of size, format, output, padding and address\n", cases);
}

// 4:2:2: the luma is the luma of the source; the chroma is chroma422to420 of the planes (the I422 path that exists), whatever
// the byte order, whichever output
void convert_422_exact()
{
	for (const Sizes &sz : kConvSizes) {
		const Pic422 p = random_pic(sz.w, sz.h, 21);
		const size_t w = sz.w, h = sz.h, cw = w / 2, ch = h / 2;
		std::vector<uint8_t> eu(cw * ch), ev(cw * ch);
		chroma422to420(eu.data(), cw, p.u.data(), cw, cw, ch);
		chroma422to420(ev.data(), cw, p.v.data(), cw, cw, ch);
		for (bool simd : {false, true}) {
			if (simd && !have_ssse3())
				continue;
			for (Kind k : {Kind::UYVY, Kind::YUY2, Kind::YVYU}) {
				Out n(w, h, true, 0, 0), i(w, h, false, 0, 0);
				const Case c = {k, &p, nullptr, YuvMatrix::BT709, true};
				run(c, 0, 0, 3, simd, n);
				run(c, 0, 0, 3, simd, i);
				bool ok = true;
				for (size_t y = 0; y < h; y++)
					ok = ok && !std::memcmp(n.y.data() + y * n.y.ls, &p.y[y * w], w) &&
					     !std::memcmp(i.y.data() + y * i.y.ls, &p.y[y * w], w);
				for (size_t y = 0; y < ch; y++)
					for (size_t x = 0; x < cw; x++)
						ok = ok && n.u.data()[y * n.u.ls + 2 * x] == eu[y * cw + x] &&
						     n.u.data()[y * n.u.ls + 2 * x + 1] == ev[y * cw + x] &&
						     i.u.data()[y * i.u.ls + x] == eu[y * cw + x] && i.v.data()[y * i.v.ls + x] == ev[y * cw + x];
				CHECK(ok);
				if (!ok)
					std::printf("   differs: %s %zux%zu simd=%d\n", name(k), w, h, (int)simd);
			}
		}
	}
}

// RGB at the same size against the colour matrix in floating point: Y of every pixel; Cb and Cr from the pixels 2 j - 1,
// 2 j, 2 j + 1 (weights 1 2 1) of two lines, pixel 0 standing in for pixel -1
Err error_rgb_same(const PicRgb &p, YuvMatrix m, const Out &o)
{
	Err e;
	const size_t w = p.w, h = p.h;
	std::vector<double> yd(w * h), cbd(w * h), crd(w * h);
	for (size_t i = 0; i < w * h; i++)
		rgb_to_ycc(p.rgb[3 * i], p.rgb[3 * i + 1], p.rgb[3 * i + 2], m, yd[i], cbd[i], crd[i]);
	for (size_t y = 0; y < h; y++)
		for (size_t x = 0; x < w; x++)
			e.y = std::max(e.y, std::fabs(yd[y * w + x] - o.y.data()[y * o.y.ls + x]));
	for (size_t t = 0; t < h / 2; t++)
		for (size_t j = 0; j < w / 2; j++) {
			double sb = 0, sr = 0;
			for (size_t y = 2 * t; y < 2 * t + 2; y++)
				for (int d = -1; d <= 1; d++) {
					const size_t x = 2 * j + d == (size_t)-1 ? 0 : 2 * j + d;
					const double wt = d ? 0.125 : 0.25;
					sb += wt * cbd[y * w + x], sr += wt * crd[y * w + x];
				}
			double gu, gv;
			if (o.nv12)
				gu = o.u.data()[t * o.u.ls + 2 * j], gv = o.u.data()[t * o.u.ls + 2 * j + 1];
			else
				gu = o.u.data()[t * o.u.ls + j], gv = o.v.data()[t * o.v.ls + j];
			e.c = std::max({e.c, std::fabs(sb - gu), std::fabs(sr - gv)});
		}
	return e;
}

void convert_rgb_against_float()
{
	std::printf("  largest error against the colour matrix in floating point (levels of 255):\n");
	std::printf("    format content   size       luma  chroma\n");
	for (const bool smooth : {false, true})
		for (const Sizes &sz : {Sizes{34, 8}, Sizes{1280, 720}}) {
			const PicRgb rgb = smooth ? smooth_rgb(sz.w, sz.h, 3) : random_rgb(sz.w, sz.h, 3);
			for (YuvMatrix m : {YuvMatrix::BT709, YuvMatrix::BT601})
				for (bool nv12 : {true, false}) {
					Out o(sz.w, sz.h, nv12, 0, 0);
					run({Kind::BGRX, nullptr, &rgb, m, true}, 0, 0, 1, have_ssse3(), o);
					const Err e = error_rgb_same(rgb, m, o);
					std::printf("    BGRX   %-9s %zux%-5zu  %4.2f  %4.2f   %s %s\n", smooth ? "smooth" : "noise", sz.w, sz.h, e.y, e.c,
						    m == YuvMatrix::BT709 ? "BT.709" : "BT.601", nv12 ? "NV12" : "I420");
					// the coefficients are whole numbers over 256 (Y) and over 2^16 (chroma): under a level in luma, the rounding of the 8 bit result in chroma
					CHECK(e.y <= 1.0);
					CHECK(e.c <= 0.6);
				}
		}
}

// sizes that cannot be converted (odd, or empty) write nothing and read nothing
void convert_refused_sizes()
{
	CHECK(convert_sizes_ok(2, 2) && convert_sizes_ok(1280, 720) && convert_sizes_ok(34, 8) && !convert_sizes_ok(3, 2) &&
	      !convert_sizes_ok(2, 3) && !convert_sizes_ok(0, 0) && !convert_sizes_ok(2, 0) && !convert_sizes_ok(1281, 721));
	Plane out(9, 9, 0, 0, 0xAA);
	OutPlanes o;
	o.y = out.data(), o.y_ls = 9, o.u = out.data(), o.u_ls = 9;
	std::vector<uint8_t> sc(convert_scratch_bytes(9));
	for (size_t w : {(size_t)9, (size_t)8, (size_t)0})
		for (size_t h : {(size_t)9, (size_t)8, (size_t)0}) {
			if (convert_sizes_ok(w, h))
				continue;
			convert_bgrx(o, nullptr, 0, w, h, YuvMatrix::BT709, sc.data(), false);
			convert_packed422(o, nullptr, 0, Packed422::UYVY, w, h, sc.data(), false);
		}
	CHECK_EQ((size_t)std::count(out.data(), out.data() + 81, 0xAA), (size_t)81);
}

} // namespace

int main()
{
	std::printf("equivalence of the SSSE3 and plain versions, borders, padding, odd addresses\n");
	equivalence_and_borders();
	std::printf("same bytes as the existing NV12 path (chroma422to420 + reduce32_plane)\n");
	same_as_existing_path();
	std::printf("against floating point\n");
	against_float_reference();
	std::printf("colour patches\n");
	colour_patches();
	std::printf("alpha, cameras alike\n");
	alpha_and_alike();
	std::printf("place of the chroma samples\n");
	chroma_position();
	refused_sizes();
	exact_scratch();
	std::printf("same size (UYVY, YUY2, YVYU, BGRX to NV12 and I420): SSSE3 against plain C, borders, padding, odd addresses\n");
	convert_equivalence_and_borders();
	std::printf("same size: 4:2:2 luma copied, chroma as chroma422to420\n");
	convert_422_exact();
	std::printf("same size: RGB against floating point\n");
	convert_rgb_against_float();
	convert_refused_sizes();
	std::printf("%d checks passed, %d failed\n", check::passes(), check::failures());
	return check::failures() ? 1 : 0;
}
