// Tests of the frame tap: the constant frame rate (no OBS) and the tap itself in a real libobs.
//
// usage (the second part needs a display, for example xvfb-run):
//   tap_test --pacing                  only the pacer, no OBS
//   tap_test                           both
//   tap_test --bench                   both, then the timings of one picture and of 8 taps at once
//
// The test camera here is not the one of obs_bench: the tests need other formats, sizes that change,
// timestamps that jump, and exact copies of what was sent.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <media-io/video-io.h>
#include <media-io/video-scaler.h>
#include <obs.h>
#include <util/platform.h>

#include "../src/frame_tap.hpp"
#include "../src/logic.hpp"
#include "../src/pacing.hpp"
#include "../src/scale_kernels.hpp"
#include "check.hpp"
#include "obs_bench.hpp"

namespace ntjc {
struct TapTiming {
	uint64_t calls = 0, calls_used = 0;
	uint64_t callback_ns = 0, callback_used_ns = 0, callback_max_ns = 0;
	uint64_t jobs = 0, job_ns = 0, job_max_ns = 0;
	uint64_t callback_cpu_ns = 0, job_cpu_ns = 0;
};
TapTiming tap_timing(const FrameTap &tap);
} // namespace ntjc

using ntjc::Pacer;

extern std::atomic<bool> g_scaler_fails; // tests/scaler_stub.cpp
extern std::atomic<int> g_scaler_failed;
static std::atomic<int> g_convert_errors{0}; // lines of the log about pictures that cannot be converted

static void step(const char *s)
{
	static const auto start = std::chrono::steady_clock::now(); // the log shows how long each part takes
	std::printf("--- [%.0f s] %s\n", std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), s);
	std::fflush(stdout);
}

// =========================================================================================== pacing

namespace {

constexpr uint64_t MS = 1000000ULL;
constexpr uint64_t SEC = 1000000000ULL;

struct Lcg {
	uint64_t s = 12345;
	double next() // 0..1
	{
		s = s * 6364136223846793005ULL + 1442695040888963407ULL;
		return (double)(s >> 33) / (double)(1ULL << 31);
	}
};

// Plays a camera into a Pacer the way the tap does: pictures come at the next video frame of OBS after
// they were taken, the timer of the worker wakes exactly when the pacer says a slot is due.
struct Sim {
	Pacer p;
	uint64_t slots = 0, accepted = 0, repeated_slots = 0, hole_slots = 0, pictures = 0;
	bool contiguous = true;
	uint64_t first_now = 0, last_time = 0;
	uint64_t last_accept_now = 0, max_gap = 0; // longest time without a new picture, on the clock of "now"

	Sim(uint32_t num, uint32_t den, uint64_t jitter) : p(num, den, jitter) {}

	void take(const Pacer::Slots &s, bool repeat)
	{
		if (!s.count)
			return;
		if (s.timestamp_ns != p.slot_time(slots))
			contiguous = false;
		slots += s.count;
		if (repeat) {
			repeated_slots += s.count;
		} else {
			accepted++;
			hole_slots += s.count - 1;
		}
	}
	void timers_until(uint64_t t)
	{
		for (;;) {
			uint64_t due = p.next_due_ns();
			if (!due || due > t)
				break;
			take(p.repeat(due), true);
		}
		last_time = std::max(last_time, t);
	}
	void picture(uint64_t ts, uint64_t now)
	{
		if (!first_now)
			first_now = now;
		timers_until(now);
		pictures++;
		uint64_t before = accepted;
		take(p.picture(ts, now), false);
		if (accepted > before) {
			if (last_accept_now)
				max_gap = std::max(max_gap, now - last_accept_now);
			last_accept_now = now;
		}
	}
};

struct CamSpec {
	uint32_t fps_num = 30, fps_den = 1;
	double seconds = 10;
	double jitter_ms = 2;    // the camera's own timing noise
	double tick_ms = 1000.0 / 60; // OBS hands pictures over once per video frame
	uint64_t ts_base = 0;    // camera clock minus local clock
	double ts_scale = 1.0;   // camera clock runs this much faster
	uint64_t start = 5000 * SEC;
};

// Sends the pictures of one stretch of time; `skip` can drop pictures (a stall), `ts_of` change the clock.
template <class Skip, class TsOf>
void play(Sim &sim, const CamSpec &c, uint64_t from, uint64_t to, Skip skip, TsOf ts_of)
{
	Lcg rnd;
	double interval = (double)c.fps_den * 1e9 / c.fps_num;
	for (uint64_t i = 0;; i++) {
		double t = (double)from + (double)i * interval + (rnd.next() - 0.5) * 2 * c.jitter_ms * 1e6;
		if (t >= (double)to)
			break;
		if (skip((uint64_t)t))
			continue;
		uint64_t cap = (uint64_t)t;
		double tick = c.tick_ms * 1e6;
		uint64_t now = (uint64_t)(std::ceil((double)cap / tick) * tick);
		sim.picture(ts_of(cap), now);
	}
}

auto no_skip = [](uint64_t) { return false; };

// Like play(), but the pictures reach OBS `delay_of(capture time)` later than they were taken (a buffered source, a
// network or decoder delay). The time stamp of a picture stays the time it was taken.
template <class Delay>
void play_delayed(Sim &sim, const CamSpec &c, uint64_t from, uint64_t to, Delay delay_of)
{
	Lcg rnd;
	double interval = (double)c.fps_den * 1e9 / c.fps_num;
	for (uint64_t i = 0;; i++) {
		double t = (double)from + (double)i * interval + (rnd.next() - 0.5) * 2 * c.jitter_ms * 1e6;
		if (t >= (double)to)
			break;
		uint64_t cap = (uint64_t)t;
		double tick = c.tick_ms * 1e6;
		uint64_t now = (uint64_t)(std::ceil((double)(cap + delay_of(cap)) / tick) * tick);
		sim.picture(cap, now);
	}
}

void check_rate(const char *what, Sim &sim, const CamSpec &c, uint64_t end, double slot_fps)
{
	sim.timers_until(end);
	double elapsed = (double)(end - sim.first_now) / 1e9;
	double expect = elapsed * slot_fps;
	std::printf("    %-34s slots %9llu (expect %.0f)  new %9llu  repeated %8llu  extra from holes %8llu\n", what,
		    (unsigned long long)sim.slots, expect, (unsigned long long)sim.accepted,
		    (unsigned long long)sim.repeated_slots, (unsigned long long)sim.hole_slots);
	CHECK(sim.contiguous);
	// The output may lag the clock by the guard (one slot plus the jitter) and the phase of the first slot.
	CHECK(std::fabs((double)sim.slots - expect) <= 3.5 + slot_fps * 0.1);
	(void)c;
}

void pacing_tests()
{
	const uint64_t tick = SEC / 60;

	step("pacing: 30 fps camera into a 30 fps file, nothing is repeated or lost");
	{
		CamSpec c;
		Sim s(30, 1, tick);
		play(s, c, c.start, c.start + (uint64_t)(c.seconds * SEC), no_skip, [&](uint64_t t) { return t + 7777; });
		check_rate("30 -> 30", s, c, c.start + (uint64_t)(c.seconds * SEC), 30);
		CHECK(s.repeated_slots <= 1);
		CHECK(s.accepted >= 298 && s.accepted <= 302);
	}

	step("pacing: 60 fps camera into a 30 fps file takes every second picture");
	{
		CamSpec c;
		c.fps_num = 60;
		Sim s(30, 1, tick);
		play(s, c, c.start, c.start + (uint64_t)(c.seconds * SEC), no_skip, [](uint64_t t) { return t; });
		check_rate("60 -> 30", s, c, c.start + (uint64_t)(c.seconds * SEC), 30);
		CHECK(s.pictures >= 598);
		CHECK(s.accepted >= 296 && s.accepted <= 302);
		CHECK(s.repeated_slots <= 2);
	}

	step("pacing: 25 fps camera into 30 fps repeats one picture in five");
	{
		CamSpec c;
		c.fps_num = 25;
		Sim s(30, 1, tick);
		play(s, c, c.start, c.start + (uint64_t)(c.seconds * SEC), no_skip, [](uint64_t t) { return t; });
		check_rate("25 -> 30", s, c, c.start + (uint64_t)(c.seconds * SEC), 30);
		CHECK(s.accepted >= 245 && s.accepted <= 255);
		CHECK(s.repeated_slots + s.hole_slots >= 45 && s.repeated_slots + s.hole_slots <= 56);
	}

	step("pacing: 30 fps camera into 60 fps, 59.94 camera into 30000/1001");
	{
		CamSpec c;
		Sim s(60, 1, tick);
		play(s, c, c.start, c.start + (uint64_t)(c.seconds * SEC), no_skip, [](uint64_t t) { return t; });
		check_rate("30 -> 60", s, c, c.start + (uint64_t)(c.seconds * SEC), 60);
		CHECK(s.accepted >= 298 && s.accepted <= 302);

		CamSpec d;
		d.fps_num = 60000;
		d.fps_den = 1001;
		Sim s2(30000, 1001, tick);
		play(s2, d, d.start, d.start + (uint64_t)(d.seconds * SEC), no_skip, [](uint64_t t) { return t; });
		check_rate("59.94 -> 29.97", s2, d, d.start + (uint64_t)(d.seconds * SEC), 30000.0 / 1001);
	}

	step("pacing: irregular timestamps (jitter of 12 ms, bursts) keep the rate");
	{
		CamSpec c;
		c.jitter_ms = 12;
		Sim s(30, 1, tick);
		play(s, c, c.start, c.start + (uint64_t)(c.seconds * SEC), no_skip, [](uint64_t t) { return t; });
		check_rate("30 -> 30 with 12 ms jitter", s, c, c.start + (uint64_t)(c.seconds * SEC), 30);
		CHECK(s.accepted >= 265); // pictures that fall into a used window are not needed, their neighbours repeat
	}

	step("pacing: a stall of 5 seconds is filled in real time, and the camera resumes");
	{
		CamSpec c;
		Sim s(30, 1, tick);
		uint64_t stall_from = c.start + 3 * SEC, stall_to = c.start + 8 * SEC;
		uint64_t end = c.start + 15 * SEC;
		play(s, c, c.start, end, [&](uint64_t t) { return t >= stall_from && t < stall_to; },
		     [](uint64_t t) { return t; });
		check_rate("stall 3..8 s", s, c, end, 30);
		CHECK(s.repeated_slots >= 140 && s.repeated_slots <= 165);
		CHECK(s.accepted >= 10 * 30 - 6);
	}

	step("pacing: the filling happens while the camera is silent, not at the end");
	{
		Sim s(30, 1, tick);
		s.picture(1000 * SEC, 1000 * SEC);
		s.timers_until(1000 * SEC + 3 * SEC);
		// 3 s later: 90 slots minus the guard of about two slots
		CHECK(s.repeated_slots >= 86 && s.repeated_slots <= 90);
		CHECK(s.contiguous);
	}

	step("pacing: the clock of the camera starts again from zero");
	{
		CamSpec c;
		Sim s(30, 1, tick);
		uint64_t mid = c.start + 5 * SEC, end = c.start + 10 * SEC;
		uint64_t big = 900000 * SEC; // camera clock far away from ours
		play(s, c, c.start, mid, no_skip, [&](uint64_t t) { return t + big; });
		play(s, c, mid, end, no_skip, [&](uint64_t t) { return t - mid; }); // restarted at 0
		check_rate("clock restart", s, c, end, 30);
		CHECK(s.accepted >= 290);
	}

	step("pacing: the clock of the camera jumps an hour ahead, and back");
	{
		CamSpec c;
		Sim s(30, 1, tick);
		uint64_t a = c.start + 4 * SEC, b = c.start + 8 * SEC, end = c.start + 12 * SEC;
		play(s, c, c.start, a, no_skip, [](uint64_t t) { return t; });
		play(s, c, a, b, no_skip, [](uint64_t t) { return t + 3600 * SEC; });
		play(s, c, b, end, no_skip, [](uint64_t t) { return t; });
		check_rate("clock jumps", s, c, end, 30);
		CHECK(s.accepted >= 340);
	}

	step("pacing: a camera clock that runs 0.1 percent slow does not make the output drift");
	{
		CamSpec c;
		Sim s(30, 1, tick);
		uint64_t end = c.start + 600 * SEC;
		play(s, c, c.start, end, no_skip, [&](uint64_t t) {
			return (uint64_t)((double)(t - c.start) * 0.999) + 77 * SEC;
		});
		check_rate("slow clock, 10 minutes", s, c, end, 30);
		CHECK(s.accepted >= 17900);
	}

	step("pacing: ten hours without drift (29.97 into 29.97, camera at exactly 30.000)");
	{
		CamSpec c;
		c.jitter_ms = 4;
		Sim s(30000, 1001, tick);
		uint64_t end = c.start + 36000 * SEC;
		play(s, c, c.start, end, no_skip, [](uint64_t t) { return t; });
		check_rate("30.000 -> 29.97, 10 h", s, c, end, 30000.0 / 1001);
		// The camera is a little faster than the file: the extra pictures are dropped, not queued. About one
		// in 33 s the phase crosses a window edge and a few pictures near it change places.
		CHECK(s.accepted <= s.slots);
		CHECK(s.accepted >= s.slots * 94 / 100);
	}

	step("pacing: half rate takes every second picture and covers two slots");
	{
		CamSpec c;
		Sim s(30, 1, tick);
		s.p.set_unit(2);
		play(s, c, c.start, c.start + (uint64_t)(c.seconds * SEC), no_skip, [](uint64_t t) { return t; });
		check_rate("30 -> 30 at half rate", s, c, c.start + (uint64_t)(c.seconds * SEC), 30);
		CHECK(s.accepted >= 148 && s.accepted <= 152);
		CHECK(s.hole_slots >= 146 && s.hole_slots <= 154);
	}

	step("pacing: switching to half rate and back during a run");
	{
		CamSpec c;
		Sim s(30, 1, tick);
		uint64_t a = c.start + 3 * SEC, b = c.start + 6 * SEC, end = c.start + 9 * SEC;
		play(s, c, c.start, a, no_skip, [](uint64_t t) { return t; });
		s.p.set_unit(2);
		play(s, c, a, b, no_skip, [](uint64_t t) { return t; });
		s.p.set_unit(1);
		play(s, c, b, end, no_skip, [](uint64_t t) { return t; });
		check_rate("half rate in the middle", s, c, end, 30);
		CHECK(s.accepted >= 220 && s.accepted <= 230);
	}

	step("pacing: a burst of old pictures after a stall does not run the output ahead of the clock");
	{
		Sim s(30, 1, tick);
		uint64_t t0 = 2000 * SEC;
		for (int i = 0; i < 30; i++)
			s.picture(t0 + i * (SEC / 30), t0 + i * (SEC / 30));
		uint64_t resume = t0 + 5 * SEC;
		for (int i = 0; i < 20; i++) // the camera delivers what it held back, all at once
			s.picture(t0 + SEC + i * (SEC / 30), resume);
		s.timers_until(resume + SEC);
		CHECK(s.contiguous);
		double ahead = (double)s.p.slot_time(s.slots) - (double)(resume + SEC);
		CHECK(ahead <= 40e6); // at most about one slot beyond the clock
	}

	step("pacing: the same picture twice (a deinterlacer) and older pictures are ignored");
	{
		Sim s(30, 1, tick);
		uint64_t t0 = 3000 * SEC;
		s.picture(t0, t0);
		uint64_t before = s.accepted;
		s.picture(t0, t0 + 5 * MS);                 // same timestamp
		s.picture(t0 - 10 * MS, t0 + 6 * MS);       // older
		CHECK_EQ(s.accepted, before);
		s.picture(t0 + 33 * MS, t0 + 34 * MS);
		CHECK_EQ(s.accepted, before + 1);
	}

	step("pacing: the pictures arrive 80 to 300 ms later than before, for good: no long freeze");
	for (double rise_ms : {80.0, 130.0, 150.0, 200.0, 240.0, 300.0}) {
		for (uint32_t fps : {30u, 25u}) {
			CamSpec c;
			c.fps_num = fps;
			c.seconds = 14;
			Sim s(30, 1, tick);
			uint64_t t_rise = c.start + 4 * SEC, end = c.start + 14 * SEC;
			uint64_t d = (uint64_t)(rise_ms * 1e6);
			play_delayed(s, c, c.start, end, [&](uint64_t t) { return t >= t_rise ? d : 0; });
			s.timers_until(end);
			// the pictures of the 10 s after the rise are used (a frozen picture used 3 to 60 of 300), the file stays whole
			double expect = 10.0 * fps;
			std::printf("    rise %3.0f ms at %u fps: pictures %llu, longest time without a new picture %.0f ms\n", rise_ms, fps,
				    (unsigned long long)s.accepted, (double)s.max_gap / 1e6);
			CHECK(s.accepted >= 4.0 * fps + expect * 0.9);
			CHECK(s.max_gap <= d + 300 * MS);
			CHECK(s.contiguous);
		}
	}

	step("pacing: a delay that rises and goes away again (a hiccup of a buffered source, then a smaller delay)");
	{
		CamSpec c;
		Sim s(30, 1, tick);
		uint64_t a = c.start + 3 * SEC, b = c.start + 5 * SEC, end = c.start + 12 * SEC;
		play_delayed(s, c, c.start, end, [&](uint64_t t) { return t >= a && t < b ? 200 * MS : 0; });
		s.timers_until(end);
		CHECK(s.accepted >= 11 * 30 - 25);
		CHECK(s.max_gap <= 500 * MS);
		CHECK(s.contiguous);
	}

	step("pacing: a 60 fps camera at half rate does not re-map all the time");
	{
		CamSpec c;
		c.fps_num = 60;
		c.jitter_ms = 8;
		Sim s(30, 1, tick);
		s.p.set_unit(2);
		play(s, c, c.start, c.start + 10 * SEC, no_skip, [](uint64_t t) { return t; });
		check_rate("60 -> 30 at half rate", s, c, c.start + 10 * SEC, 30);
		CHECK(s.accepted >= 148 && s.accepted <= 152);
		CHECK(s.max_gap <= 90 * MS);
	}

	step("pacing: the output keeps its time when the source changes (rebase)");
	{
		CamSpec c;
		Sim s(30, 1, tick);
		uint64_t mid = c.start + 4 * SEC, end = c.start + 8 * SEC;
		play(s, c, c.start, mid, no_skip, [](uint64_t t) { return t + 5 * SEC; });
		s.p.rebase();
		play(s, c, mid, end, no_skip, [](uint64_t t) { return t * 3; });
		check_rate("rebase", s, c, end, 30);
		CHECK(s.accepted >= 230);
	}

	step("pacing: a very long gap is filled in pieces of at most two seconds");
	{
		Sim s(30, 1, tick);
		s.picture(100 * SEC, 100 * SEC);
		uint64_t due = s.p.next_due_ns();
		Pacer::Slots r = s.p.repeat(due + 3600 * SEC);
		CHECK(r.count > 0 && r.count <= 61);
	}
}

// ========================================================================================= with OBS

constexpr int kBlocks = 24;

struct Plane {
	uint32_t row_bytes, rows;
};

// plane layout of the formats that the test camera sends
int planes_of(video_format f, uint32_t w, uint32_t h, Plane out[4])
{
	switch (f) {
	case VIDEO_FORMAT_NV12:
		out[0] = {w, h};
		out[1] = {w, h / 2};
		return 2;
	case VIDEO_FORMAT_I420:
		out[0] = {w, h};
		out[1] = {w / 2, h / 2};
		out[2] = {w / 2, h / 2};
		return 3;
	case VIDEO_FORMAT_I422:
		out[0] = {w, h};
		out[1] = {w / 2, h};
		out[2] = {w / 2, h};
		return 3;
	case VIDEO_FORMAT_YUY2:
	case VIDEO_FORMAT_UYVY:
	case VIDEO_FORMAT_YVYU:
		out[0] = {w * 2, h};
		return 1;
	default: // BGRA
		out[0] = {w * 4, h};
		return 1;
	}
}

struct RawFrame {
	std::vector<uint8_t> mem;
	uint8_t *data[4] = {};
	uint32_t linesize[4] = {};
	video_format format = VIDEO_FORMAT_NV12;
	uint32_t w = 0, h = 0;
	int planes = 0;
};

uint32_t block_of(uint32_t w, uint32_t h)
{
	uint32_t b = std::min(h / 18, w / kBlocks) & ~1u;
	return b < 2 ? 2 : b;
}

// Flat colours: left half `luma`, right half 180. The counter is in 24 blocks along the top.
RawFrame make_base(video_format f, uint32_t w, uint32_t h, uint8_t luma)
{
	RawFrame r;
	r.format = f;
	r.w = w;
	r.h = h;
	Plane pl[4];
	r.planes = planes_of(f, w, h, pl);
	size_t total = 0;
	for (int i = 0; i < r.planes; i++)
		total += (size_t)pl[i].row_bytes * pl[i].rows;
	r.mem.assign(total, 0);
	size_t off = 0;
	for (int i = 0; i < r.planes; i++) {
		r.data[i] = r.mem.data() + off;
		r.linesize[i] = pl[i].row_bytes;
		off += (size_t)pl[i].row_bytes * pl[i].rows;
	}
	for (uint32_t y = 0; y < h; y++) {
		for (uint32_t x = 0; x < w; x++) {
			uint8_t yy = x < w / 2 ? luma : 180;
			switch (f) {
			case VIDEO_FORMAT_NV12:
			case VIDEO_FORMAT_I420:
			case VIDEO_FORMAT_I422:
				r.data[0][(size_t)y * w + x] = yy;
				break;
			case VIDEO_FORMAT_YUY2:
				r.data[0][(size_t)y * w * 2 + x * 2] = yy;
				r.data[0][(size_t)y * w * 2 + x * 2 + 1] = (x & 1) ? 170 : 90;
				break;
			case VIDEO_FORMAT_UYVY:
				r.data[0][(size_t)y * w * 2 + x * 2 + 1] = yy;
				r.data[0][(size_t)y * w * 2 + x * 2] = (x & 1) ? 170 : 90;
				break;
			case VIDEO_FORMAT_YVYU: // like YUY2, with V on the even pixels
				r.data[0][(size_t)y * w * 2 + x * 2] = yy;
				r.data[0][(size_t)y * w * 2 + x * 2 + 1] = (x & 1) ? 90 : 170;
				break;
			default: {
				uint8_t *px = r.data[0] + (size_t)y * w * 4 + x * 4;
				uint8_t v = x < w / 2 ? (uint8_t)(luma + 20) : 190;
				px[0] = v;
				px[1] = v;
				px[2] = v;
				px[3] = 255;
			}
			}
		}
	}
	if (f == VIDEO_FORMAT_NV12) {
		for (size_t i = 0; i < (size_t)w * h / 4; i++) {
			r.data[1][2 * i] = 90;
			r.data[1][2 * i + 1] = 170;
		}
	} else if (f == VIDEO_FORMAT_I420) {
		std::memset(r.data[1], 90, (size_t)w * h / 4);
		std::memset(r.data[2], 170, (size_t)w * h / 4);
	} else if (f == VIDEO_FORMAT_I422) {
		std::memset(r.data[1], 90, (size_t)w * h / 2);
		std::memset(r.data[2], 170, (size_t)w * h / 2);
	}
	return r;
}

// After a copy the plane pointers still point into the original.
void repoint(RawFrame &r)
{
	Plane pl[4];
	planes_of(r.format, r.w, r.h, pl);
	size_t off = 0;
	for (int i = 0; i < r.planes; i++) {
		r.data[i] = r.mem.data() + off;
		off += (size_t)pl[i].row_bytes * pl[i].rows;
	}
}

void stamp(RawFrame &r, uint32_t n)
{
	uint32_t B = block_of(r.w, r.h);
	for (int bit = 0; bit < kBlocks; bit++) {
		bool one = (n >> (kBlocks - 1 - bit)) & 1;
		for (uint32_t y = 0; y < B; y++) {
			for (uint32_t x = bit * B; x < (uint32_t)(bit + 1) * B; x++) {
				switch (r.format) {
				case VIDEO_FORMAT_NV12:
				case VIDEO_FORMAT_I420:
				case VIDEO_FORMAT_I422:
					r.data[0][(size_t)y * r.w + x] = one ? 235 : 16;
					break;
				case VIDEO_FORMAT_YUY2:
				case VIDEO_FORMAT_YVYU:
					r.data[0][(size_t)y * r.w * 2 + x * 2] = one ? 235 : 16;
					break;
				case VIDEO_FORMAT_UYVY:
					r.data[0][(size_t)y * r.w * 2 + x * 2 + 1] = one ? 235 : 16;
					break;
				default:
					std::memset(r.data[0] + (size_t)y * r.w * 4 + x * 4, one ? 255 : 0, 3);
				}
			}
		}
	}
}

// Rows in the other order, plane by plane; what a camera with flip = true sends.
RawFrame flipped(const RawFrame &in)
{
	RawFrame o = in;
	repoint(o);
	Plane pl[4];
	planes_of(in.format, in.w, in.h, pl);
	size_t off = 0;
	for (int i = 0; i < in.planes; i++) {
		for (uint32_t r = 0; r < pl[i].rows; r++)
			std::memcpy(o.mem.data() + off + (size_t)r * pl[i].row_bytes,
				    in.mem.data() + off + (size_t)(pl[i].rows - 1 - r) * pl[i].row_bytes, pl[i].row_bytes);
		off += (size_t)pl[i].row_bytes * pl[i].rows;
	}
	off = 0;
	for (int i = 0; i < in.planes; i++) {
		o.data[i] = o.mem.data() + off;
		off += (size_t)pl[i].row_bytes * pl[i].rows;
	}
	return o;
}

struct Cam {
	obs_source_t *src = nullptr;
	std::atomic<uint32_t> fps{30}, w{1280}, h{720};
	std::atomic<int> format{VIDEO_FORMAT_NV12};
	std::atomic<int> luma{100};
	std::atomic<bool> paused{false}, flip{false}, full_range{false}, keep_history{false};
	std::atomic<int64_t> ts_shift{0}; // added to the timestamp
	std::atomic<uint64_t> interval{0}; // ns between two pictures; 0 = from fps
	std::atomic<uint32_t> burst{1};    // that many pictures are handed over at once, each with the time it was taken
	std::atomic<uint32_t> counter{0};
	std::atomic<bool> run{true};
	std::atomic<uint32_t> config_gen{1};
	std::mutex hist_mx;
	std::map<uint32_t, std::vector<uint8_t>> history; // counter -> planes without padding
	std::thread th;

	void loop()
	{
		uint32_t gen = 0;
		RawFrame base;
		uint64_t next = os_gettime_ns();
		while (run) {
			uint32_t f = std::max<uint32_t>(fps, 1);
			const uint64_t step = interval ? interval.load() : SEC / f;
			const uint32_t left = burst - 1 - counter % burst; // pictures of this burst that are still to come after this one
			next += step;
			uint64_t now = os_gettime_ns();
			if (now > next + 100 * MS + left * step)
				next = now;
			else
				os_sleepto_ns(next + left * step);
			if (!run)
				break;
			if (paused)
				continue;
			if (gen != config_gen) {
				gen = config_gen;
				base = make_base((video_format)format.load(), w, h, (uint8_t)luma.load());
			}
			uint32_t n = counter++;
			RawFrame r = base; // one memcpy, like a driver
			repoint(r);
			stamp(r, n);
			if (keep_history) {
				std::lock_guard<std::mutex> lk(hist_mx);
				history[n] = r.mem;
				if (history.size() > 200)
					history.erase(history.begin());
			}
			if (flip)
				r = flipped(r);
			obs_source_frame fr = {};
			fr.width = r.w;
			fr.height = r.h;
			fr.format = r.format;
			fr.flip = flip;
			bool full = full_range;
			fr.full_range = full;
			float m[16], lo[3], hi[3];
			video_format_get_parameters_for_format(VIDEO_CS_709, full ? VIDEO_RANGE_FULL : VIDEO_RANGE_PARTIAL,
							       r.format, m, lo, hi);
			std::memcpy(fr.color_matrix, m, sizeof(m));
			std::memcpy(fr.color_range_min, lo, sizeof(lo));
			std::memcpy(fr.color_range_max, hi, sizeof(hi));
			for (int i = 0; i < r.planes; i++) {
				fr.data[i] = r.data[i];
				fr.linesize[i] = r.linesize[i];
			}
			fr.timestamp = (uint64_t)((int64_t)(burst > 1 ? next : os_gettime_ns()) + ts_shift.load());
			obs_source_output_video(src, &fr);
		}
	}
	void reconfigure() { config_gen++; }
};

std::mutex g_cams_mx;
std::map<obs_source_t *, Cam *> g_cams;

const char *cam_name(void *) { return "tap test camera"; }
void *cam_create(obs_data_t *, obs_source_t *source)
{
	auto *c = new Cam;
	c->src = source;
	obs_source_set_async_unbuffered(source, true);
	{
		std::lock_guard<std::mutex> lk(g_cams_mx);
		g_cams[source] = c;
	}
	return c;
}
void cam_destroy(void *d)
{
	auto *c = (Cam *)d;
	{
		std::lock_guard<std::mutex> lk(g_cams_mx);
		g_cams.erase(c->src);
	}
	c->run = false;
	if (c->th.joinable())
		c->th.join();
	delete c;
}

Cam *cam_of(obs_source_t *s)
{
	std::lock_guard<std::mutex> lk(g_cams_mx);
	return g_cams.at(s);
}

obs_source_t *make_cam(const char *name, uint32_t w, uint32_t h, uint32_t fps, video_format f = VIDEO_FORMAT_NV12,
		       int luma = 100)
{
	obs_source_t *s = obs_source_create("ntj_tap_test_cam", name, nullptr, nullptr);
	Cam *c = cam_of(s);
	c->w = w;
	c->h = h;
	c->fps = fps;
	c->format = f;
	c->luma = luma;
	c->th = std::thread([c] { c->loop(); });
	return s;
}

// A source that is not async itself and shows one of two cameras, like a wrapper around NDI or a media source.
struct Wrapper {
	obs_source_t *self = nullptr;
	obs_source_t *child[2] = {};
	std::atomic<int> cur{0};
	std::atomic<bool> none{false};
	std::atomic<bool> both{false}; // like the phone source during a switch: old and new child
};
std::mutex g_wrap_mx;
std::map<obs_source_t *, Wrapper *> g_wraps;

const char *wrap_name(void *) { return "tap test wrapper"; }
void *wrap_create(obs_data_t *, obs_source_t *source)
{
	auto *w = new Wrapper;
	w->self = source;
	w->child[0] = make_cam("wrapped A", 640, 360, 30, VIDEO_FORMAT_NV12, 100);
	w->child[1] = make_cam("wrapped B", 640, 360, 30, VIDEO_FORMAT_NV12, 140);
	std::lock_guard<std::mutex> lk(g_wrap_mx);
	g_wraps[source] = w;
	return w;
}
void wrap_destroy(void *d)
{
	auto *w = (Wrapper *)d;
	{
		std::lock_guard<std::mutex> lk(g_wrap_mx);
		g_wraps.erase(w->self);
	}
	for (auto *c : w->child)
		obs_source_release(c);
	delete w;
}
void wrap_enum(void *d, obs_source_enum_proc_t cb, void *param)
{
	auto *w = (Wrapper *)d;
	if (w->none)
		return;
	cb(w->self, w->child[w->cur], param);
	if (w->both)
		cb(w->self, w->child[1 - w->cur], param);
}
uint32_t wrap_size(void *) { return 640; }
uint32_t wrap_height(void *) { return 360; }

void register_test_types()
{
	obs_source_info cam = {};
	cam.id = "ntj_tap_test_cam";
	cam.type = OBS_SOURCE_TYPE_INPUT;
	cam.output_flags = OBS_SOURCE_ASYNC_VIDEO;
	cam.get_name = cam_name;
	cam.create = cam_create;
	cam.destroy = cam_destroy;
	obs_register_source(&cam);

	obs_source_info w = {};
	w.id = "ntj_tap_test_wrapper";
	w.type = OBS_SOURCE_TYPE_INPUT;
	w.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_COMPOSITE;
	w.get_name = wrap_name;
	w.create = wrap_create;
	w.destroy = wrap_destroy;
	w.enum_active_sources = wrap_enum;
	w.audio_render = [](void *, uint64_t *, obs_source_audio_mix *, uint32_t, size_t, size_t) { return false; };
	w.get_width = wrap_size;
	w.get_height = wrap_height;
	w.video_render = [](void *, gs_effect_t *) {};
	obs_register_source(&w);
}

Wrapper *wrapper_of(obs_source_t *s)
{
	std::lock_guard<std::mutex> lk(g_wrap_mx);
	return g_wraps.at(s);
}

// What comes out of the tap's video_t.
struct Rec {
	uint64_t ts;
	uint64_t now;
	int64_t counter;
	int luma_left;  // Y at the middle of the left half
	int luma_bar;   // Y at the left edge, middle row
};

struct Sink {
	video_t *video = nullptr;
	std::mutex mx;
	std::vector<Rec> recs;
	std::atomic<uint64_t> frames{0};
	std::atomic<int> slow_ms{0};   // every picture takes this long, like an encoder that is too slow
	uint32_t src_w = 0, src_h = 0; // size of the camera, for reading the counter
	bool keep_planes = false;
	std::map<int64_t, std::vector<uint8_t>> planes;

	static void cb(void *param, video_data *f) { ((Sink *)param)->take(f); }

	void take(video_data *f)
	{
		const video_output_info *info = video_output_get_info(video);
		uint32_t ow = info->width, oh = info->height;
		uint32_t sw = src_w ? src_w : ow, sh = src_h ? src_h : oh;
		// The same fit as the tap: the camera picture inside the output, centred.
		ntjc::Size file;
		file.w = ow, file.h = oh;
		const uint32_t iw = ntjc::fit_inside(sw, sh, file).w, ih = ntjc::fit_inside(sw, sh, file).h;
		uint32_t x0 = ((ow - iw) / 2) & ~1u, y0 = ((oh - ih) / 2) & ~1u;
		uint32_t B = block_of(sw, sh);
		int64_t n = 0;
		for (int bit = 0; bit < kBlocks; bit++) {
			uint32_t sx = bit * B + B / 2, sy = B / 2;
			uint32_t x = x0 + (uint64_t)sx * iw / sw, y = y0 + (uint64_t)sy * ih / sh;
			int v = f->data[0][(size_t)y * f->linesize[0] + x];
			n = (n << 1) | (v > 125 ? 1 : 0);
		}
		Rec r;
		r.ts = f->timestamp;
		r.now = os_gettime_ns();
		r.counter = n;
		r.luma_left = f->data[0][(size_t)(oh / 2) * f->linesize[0] + x0 + iw / 4];
		r.luma_bar = f->data[0][(size_t)(oh / 2) * f->linesize[0] + 2];
		{
			std::lock_guard<std::mutex> lk(mx);
			recs.push_back(r);
			if (keep_planes) {
				std::vector<uint8_t> p;
				p.reserve((size_t)ow * oh * 3 / 2);
				for (uint32_t y = 0; y < oh; y++)
					p.insert(p.end(), f->data[0] + (size_t)y * f->linesize[0],
						 f->data[0] + (size_t)y * f->linesize[0] + ow);
				if (info->format == VIDEO_FORMAT_NV12) {
					for (uint32_t y = 0; y < oh / 2; y++)
						p.insert(p.end(), f->data[1] + (size_t)y * f->linesize[1],
							 f->data[1] + (size_t)y * f->linesize[1] + ow);
				} else {
					for (int pl = 1; pl <= 2; pl++)
						for (uint32_t y = 0; y < oh / 2; y++)
							p.insert(p.end(), f->data[pl] + (size_t)y * f->linesize[pl],
								 f->data[pl] + (size_t)y * f->linesize[pl] + ow / 2);
				}
				planes[n] = std::move(p);
			}
		}
		frames++;
		if (slow_ms)
			std::this_thread::sleep_for(std::chrono::milliseconds(slow_ms.load()));
	}
	void attach(video_t *v, uint32_t sw, uint32_t sh)
	{
		video = v;
		src_w = sw;
		src_h = sh;
		video_output_connect(v, nullptr, cb, this);
	}
	void detach()
	{
		if (video)
			video_output_disconnect(video, cb, this);
		video = nullptr;
	}
	size_t mark()
	{
		std::lock_guard<std::mutex> lk(mx);
		return recs.size();
	}
	bool has_planes()
	{
		std::lock_guard<std::mutex> lk(mx);
		return !planes.empty();
	}
	std::vector<Rec> since(size_t from)
	{
		std::lock_guard<std::mutex> lk(mx);
		return std::vector<Rec>(recs.begin() + std::min(from, recs.size()), recs.end());
	}
	std::vector<Rec> fair_since(int ms); // the frames of the next `ms`, in a fair window (see fair())
};

// The tap says once, in the OBS log, which way it makes the picture of a camera ("a camera picture of 1920x1080 (format 2) into
// 1280x720: reduced 3:2 by hand (fast)"). The test keeps those lines, so that it can tell OBS's general scaler from the hand
// made ways, which give almost the same picture.
std::mutex g_path_mx;
std::vector<std::string> g_path_lines;
log_handler_t g_prev_log = nullptr;
std::atomic<int> g_block_worker_ms{0}; // the next of those lines takes this long to write
void *g_prev_log_param = nullptr;

void capture_path_log(int level, const char *fmt, va_list args, void *)
{
	va_list copy;
	va_copy(copy, args);
	char line[512];
	std::vsnprintf(line, sizeof(line), fmt, copy);
	va_end(copy);
	if (std::strstr(line, "a camera picture of")) {
		if (const int ms = g_block_worker_ms.exchange(0)) // this is the tap's worker thread: it is held up here
			std::this_thread::sleep_for(std::chrono::milliseconds(ms));
		std::lock_guard<std::mutex> lk(g_path_mx);
		g_path_lines.push_back(line);
	}
	if (std::strstr(line, "cannot convert"))
		g_convert_errors++;
	if (g_prev_log)
		g_prev_log(level, fmt, args, g_prev_log_param);
}

void capture_paths()
{
	base_get_log_handler(&g_prev_log, &g_prev_log_param);
	base_set_log_handler(capture_path_log, nullptr);
}

size_t path_mark()
{
	std::lock_guard<std::mutex> lk(g_path_mx);
	return g_path_lines.size();
}

// The way the tap took for pictures of w x h in `format` into ow x oh, from the lines after `from` ("" if it said nothing).
std::string path_of(size_t from, uint32_t w, uint32_t h, int format, uint32_t ow, uint32_t oh)
{
	char key[96];
	std::snprintf(key, sizeof(key), "a camera picture of %ux%u (format %d) into %ux%u: ", w, h, format, ow, oh);
	std::lock_guard<std::mutex> lk(g_path_mx);
	for (size_t i = from; i < g_path_lines.size(); i++) {
		const char *at = std::strstr(g_path_lines[i].c_str(), key);
		if (at)
			return at + std::strlen(key);
	}
	return "";
}

void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// A shared machine (a CI runner, a container at its processor cap) stops the whole process for a moment now and then. Such a
// stop moves frames out of a window of the test and makes the tap drop pictures, whatever the plugin does. This thread only
// sleeps, so it sees every stop: a stop is a wake-up that comes 20 ms late (a frame of the file is 33 ms).
struct StallWatch {
	std::atomic<uint64_t> stalls{0}, worst{0};
	std::atomic<bool> run{true};
	std::thread th{[this] {
		uint64_t next = os_gettime_ns();
		while (run) {
			next += 5 * MS;
			os_sleepto_ns(next);
			const uint64_t now = os_gettime_ns();
			if (now > next + 20 * MS) {
				worst = std::max<uint64_t>(worst, now - next);
				stalls++;
				next = now;
			}
		}
	}};
	~StallWatch()
	{
		run = false;
		th.join();
	}
};
std::unique_ptr<StallWatch> g_watch; // lives as long as OBS runs in this test
int g_repeats_left = 20;             // for the whole test, so that it stays within the time of docker/build-linux.sh

// Runs `measure` until the machine did not stop the process during it. The checks come after it and keep their limits, so a
// fault of the plugin still fails; when the machine never gives a fair window, the last one is judged as it is.
template <class F> void fair(F measure)
{
	for (;;) {
		const uint64_t before = g_watch->stalls;
		g_watch->worst = 0;
		measure();
		if (g_watch->stalls == before)
			return;
		std::printf("    the machine stopped this process for %llu ms during the measurement%s\n",
			    (unsigned long long)(g_watch->worst / MS), g_repeats_left > 0 ? ": measured again" : "");
		if (g_repeats_left-- <= 0)
			return;
	}
}

size_t unique_counters(const std::vector<Rec> &v)
{
	size_t n = 0;
	int64_t last = -1;
	for (auto &r : v) {
		if (r.counter != last)
			n++;
		last = r.counter;
	}
	return n;
}

bool counters_never_go_back(const std::vector<Rec> &v)
{
	for (size_t i = 1; i < v.size(); i++)
		if (v[i].counter < v[i - 1].counter)
			return false;
	return true;
}

// Timestamps follow each other by one frame time, and lie on the clock that OBS audio uses.
bool timeline_ok(const std::vector<Rec> &v, uint64_t frame_ns, int64_t *worst_ahead_ms = nullptr)
{
	bool ok = true;
	int64_t worst = -1000000;
	for (size_t i = 1; i < v.size(); i++) {
		int64_t d = (int64_t)v[i].ts - (int64_t)v[i - 1].ts - (int64_t)frame_ns;
		if (d > 1000 || d < -1000) // ns: the frame time is rounded, a long repeat adds a third of a ns per frame
			ok = false;
	}
	for (auto &r : v)
		worst = std::max<int64_t>(worst, ((int64_t)r.ts - (int64_t)r.now) / (int64_t)MS);
	if (worst_ahead_ms)
		*worst_ahead_ms = worst;
	return ok;
}

std::vector<Rec> Sink::fair_since(int ms)
{
	std::vector<Rec> r;
	fair([&] {
		const size_t from = mark();
		sleep_ms(ms);
		r = since(from);
	});
	return r;
}

// How far the file is behind the clock at the start and at the end of a window, in frames. The smallest value of 30 frames is
// taken: a thread that is woken late makes single frames late, a file that loses or gains time moves all of them.
double drift_frames(const std::vector<Rec> &v, uint64_t frame_ns)
{
	if (v.size() < 60)
		return 1e9;
	auto behind = [](const Rec &r) { return (double)((int64_t)r.now - (int64_t)r.ts); };
	double first = 1e18, last = 1e18;
	for (size_t i = 0; i < 30; i++) {
		first = std::min(first, behind(v[i]));
		last = std::min(last, behind(v[v.size() - 1 - i]));
	}
	return (last - first) / (double)frame_ns;
}

struct Rig {
	obs_source_t *cam;
	std::unique_ptr<ntjc::FrameTap> tap;
	Sink sink;
	~Rig()
	{
		sink.detach();
		tap.reset();
		if (cam)
			obs_source_release(cam);
	}
	bool wait_video(int ms = 3000)
	{
		for (int i = 0; i < ms / 10 && tap && !tap->video(); i++)
			sleep_ms(10);
		return tap && tap->video();
	}
};

std::unique_ptr<Rig> make_rig(obs_source_t *cam, const ntjc::TapConfig &cfg, uint32_t sw, uint32_t sh)
{
	auto r = std::make_unique<Rig>();
	r->cam = cam;
	std::string err;
	r->tap = ntjc::FrameTap::create(cam, cfg, err);
	if (!r->tap) {
		std::printf("    create failed: %s\n", err.c_str());
		return r;
	}
	if (r->wait_video())
		r->sink.attach(r->tap->video(), sw, sh);
	return r;
}

int filters_of(obs_source_t *s)
{
	int n = 0;
	obs_source_enum_filters(
		s, [](obs_source_t *, obs_source_t *, void *p) { (*(int *)p)++; }, &n);
	return n;
}

double fps_between(Sink &s, int ms)
{
	uint64_t a = s.frames;
	sleep_ms(ms);
	return (double)(s.frames - a) * 1000.0 / ms;
}

// The figure of the lost pictures against the pictures themselves. Two taps sit on one camera: `ref` writes to a sink that is
// always fast enough, `rig` to the one that the case slows down. What the first one shows and the second one does not is lost;
// a picture that OBS itself never handed over is missing in both. The meter is fed as the session does it, every second.
struct LossRig {
	obs_source_t *cam;
	std::unique_ptr<Rig> ref, rig;
	ntjc::LossMeter meter;
	ntjc::LossWatch watch;
	size_t ref_mark = 0, rig_mark = 0;
	uint64_t lost = 0, due = 0, video_skipped = 0;

	LossRig(double fps, uint32_t burst, uint32_t w = 320, uint32_t h = 180)
	{
		cam = obs_source_create("ntj_tap_test_cam", "loss cam", nullptr, nullptr);
		Cam *c = cam_of(cam);
		c->w = w;
		c->h = h;
		c->interval = (uint64_t)(1e9 / fps);
		c->burst = burst;
		if (burst > 1)
			obs_source_set_async_unbuffered(cam, false); // as OBS does by default: the pictures of a burst are played one by one
		c->th = std::thread([c] { c->loop(); });
		ref = make_rig(obs_source_get_ref(cam), ntjc::TapConfig(), w, h);
		rig = make_rig(obs_source_get_ref(cam), ntjc::TapConfig(), w, h);
		sleep_ms(1000);
	}
	~LossRig() { obs_source_release(cam); }
	bool ok() const { return ref->tap && ref->tap->video() && rig->tap && rig->tap->video(); }
	void look()
	{
		const ntjc::TapStats st = rig->tap->stats();
		const ntjc::LossMeter::Second s = meter.update_camera(st.used, st.lost);
		if (!s.valid)
			return;
		lost += s.lost;
		due += s.due;
		watch.update(s.lost, s.due);
	}
	void begin()
	{
		ref_mark = ref->sink.mark();
		rig_mark = rig->sink.mark();
		meter = ntjc::LossMeter();
		watch = ntjc::LossWatch();
		lost = due = 0;
		video_skipped = video_output_get_skipped_frames(rig->tap->video());
		look();
	}
	void run(int seconds)
	{
		for (int i = 0; i < seconds; i++) {
			sleep_ms(1000);
			look();
		}
	}
	// Pictures of `ref` that `rig` does not show, and how many `ref` shows.
	void truth(size_t &missing, size_t &shown)
	{
		const std::vector<Rec> a = ref->sink.since(ref_mark), b = rig->sink.since(rig_mark);
		shown = unique_counters(a);
		const size_t got = unique_counters(b); // not picture by picture: of a 60 fps camera the two may take the other halves
		missing = shown > got ? shown - got : 0;
	}
	void judge(const char *what, size_t tolerance)
	{
		size_t missing = 0, shown = 0;
		truth(missing, shown);
		std::printf("    %s: %zu of %zu pictures are not in the output, the meter says %llu of %llu (the video_t skipped %llu slots)\n", what,
			    missing, shown, (unsigned long long)lost, (unsigned long long)due,
			    (unsigned long long)(video_output_get_skipped_frames(rig->tap->video()) - video_skipped));
		CHECK(lost + tolerance >= missing && missing + tolerance >= lost);
		CHECK(due + 4 >= shown && shown + 4 >= due);
		CHECK_EQ(ref->tap->stats().lost, 0u);
	}
};

void loss_tests()
{
	step("lost pictures: nothing is lost, and the meter says so, at every rate of the camera");
	struct Rate {
		const char *what;
		double fps;
		uint32_t burst;
	};
	for (const Rate &r : {Rate{"30 into 30", 30, 1}, Rate{"30.3 into 30", 30.3, 1}, Rate{"29.7 into 30", 29.7, 1}, Rate{"25 into 30", 25, 1},
			      Rate{"60 into 30", 60, 1}, Rate{"bursts of 3 at 30", 30, 3}}) {
		LossRig l(r.fps, r.burst);
		CHECK(l.ok());
		if (!l.ok())
			continue;
		fair([&] {
			l.begin();
			l.run(4);
		});
		l.judge(r.what, 2);
		CHECK_EQ(l.lost, 0u);
		CHECK(l.due >= 90); // OBS hands over fewer in a burst, never this few
		CHECK(!l.watch.ever());
	}

	step("lost pictures: an encoder that is late for a moment loses nothing (the queue holds 6 pictures)");
	{
		LossRig l(30, 1);
		CHECK(l.ok());
		if (l.ok()) {
			fair([&] {
				l.begin();
				for (int i = 0; i < 4; i++) {
					sleep_ms(1000);
					l.rig->sink.slow_ms = 150;
					sleep_ms(120);
					l.look(); // in the middle of it, when the backlog is there
					l.rig->sink.slow_ms = 0;
				}
				sleep_ms(1000);
				l.look();
			});
			l.judge("4 times late for 0.15 s", 1);
			CHECK_EQ(l.lost, 0u);
		}
	}

	step("lost pictures: an encoder that stands still for 2 s: what is lost is counted, once");
	{
		LossRig l(30, 1);
		CHECK(l.ok());
		if (l.ok()) {
			l.begin();
			l.rig->sink.slow_ms = 2000;
			sleep_ms(100);
			l.rig->sink.slow_ms = 0;
			l.run(5);
			l.judge("a stop of 2 s", 3);
			CHECK(l.lost >= 45 && l.lost <= 65);
		}
	}

	step("lost pictures: an encoder that is too slow all the time is found, at every rate of the camera");
	for (const Rate &r : {Rate{"30 into 30, 45 ms a picture", 30, 1}, Rate{"60 into 30, 45 ms a picture", 60, 1}, Rate{"15 into 30, 45 ms a picture", 15, 1}}) {
		LossRig l(r.fps, r.burst);
		CHECK(l.ok());
		if (!l.ok())
			continue;
		l.rig->sink.slow_ms = 45; // 22 a second where 30 are due
		sleep_ms(1500);
		l.begin();
		l.run(8);
		l.judge(r.what, (size_t)(l.due / 10 + 8)); // some pictures wait in the queue at the begin and at the end
		CHECK(l.watch.losing());
		CHECK(l.lost * 100 >= l.due * 15);
		l.rig->sink.slow_ms = 0;
	}

	step("lost pictures: a camera that sends nothing loses nothing, also when its repeats find no room");
	{
		LossRig l(30, 1);
		CHECK(l.ok());
		if (l.ok()) {
			cam_of(l.cam)->paused = true;
			sleep_ms(300);
			l.rig->sink.slow_ms = 100;
			sleep_ms(300);
			l.begin();
			l.run(6);
			const uint64_t skipped = video_output_get_skipped_frames(l.rig->tap->video()) - l.video_skipped;
			const ntjc::TapStats st = l.rig->tap->stats();
			std::printf("    the video_t skipped %llu slots, the tap lost %llu pictures\n", (unsigned long long)skipped, (unsigned long long)st.lost);
			CHECK(skipped >= 20); // the case is there: repeats without room
			CHECK_EQ(st.lost, 0u);
			CHECK_EQ(l.lost, 0u);
			l.rig->sink.slow_ms = 0;
		}
	}

	step("lost pictures: the tap's own worker is held up: the pictures that are replaced are counted");
	{
		LossRig l(30, 1);
		CHECK(l.ok());
		if (l.ok()) {
			l.begin();
			g_block_worker_ms = 1000; // the first of the two workers that writes a line about the new size waits
			Cam *c = cam_of(l.cam);
			c->format = VIDEO_FORMAT_I420;
			c->reconfigure();
			l.run(4);
			const ntjc::TapStats a = l.ref->tap->stats(), b = l.rig->tap->stats();
			size_t missing = 0, shown = 0;
			l.truth(missing, shown);
			const size_t other = unique_counters(l.rig->sink.since(l.rig_mark));
			std::printf("    held up for 1 s: replaced %llu and %llu, lost %llu and %llu; shown %zu and %zu\n", (unsigned long long)a.replaced,
				    (unsigned long long)b.replaced, (unsigned long long)a.lost, (unsigned long long)b.lost, shown, other);
			CHECK(a.lost + b.lost >= 24 && a.lost + b.lost <= 34);
			CHECK_EQ(a.replaced + b.replaced, a.lost + b.lost);
			const long diff = (long)shown - (long)other, want = (long)b.lost - (long)a.lost;
			CHECK(std::labs(diff - want) <= 2);
		}
	}
}

int g_step_limit = 0, g_steps = 0;
#define STEP(name)                                                                                    \
	step(name);                                                                                   \
	if (g_step_limit && ++g_steps > g_step_limit)                                                 \
		goto shutdown;

void obs_tests(bool bench_mode);
void scene_step();
void scaler_failure_step();

// What one picture costs without anything else running: the copy that filter_video makes, and the scaling.
void scaler_bench()
{
	std::printf("cpu: %s\n", bench::cpu_name().c_str());
	const uint32_t W = 1920, H = 1080;
	RawFrame src = make_base(VIDEO_FORMAT_NV12, W, H, 100);
	RawFrame dst_copy = src;
	auto ms_of = [](uint64_t ns, int n) { return ns / 1e6 / n; };
	const int N = 200;

	// the copy on the video thread: a picture that was just written by another core
	std::vector<uint8_t> other(src.mem.size());
	uint64_t total = 0;
	for (int i = 0; i < N; i++) {
		std::memset(other.data(), i, other.size()); // pretend the camera thread wrote it
		uint64_t t = os_gettime_ns();
		std::memcpy(dst_copy.mem.data(), src.mem.data(), src.mem.size());
		total += os_gettime_ns() - t;
		other[i] = dst_copy.mem[i * 7];
	}
	std::printf("memcpy of a 1920x1080 NV12 picture (3.1 MB), caches cold: %.3f ms\n", ms_of(total, N));

	struct Case {
		const char *name;
		video_scale_type type;
	} cases[] = {{"fast bilinear", VIDEO_SCALE_FAST_BILINEAR}, {"point", VIDEO_SCALE_POINT}, {"bicubic", VIDEO_SCALE_BICUBIC}};
	for (auto &c : cases) {
		for (uint32_t ow : {1280u, 1920u}) {
			uint32_t oh = ow * 9 / 16;
			video_scale_info si = {}, di = {};
			si.format = di.format = VIDEO_FORMAT_NV12;
			si.width = W;
			si.height = H;
			di.width = ow;
			di.height = oh;
			si.range = di.range = VIDEO_RANGE_PARTIAL;
			si.colorspace = di.colorspace = VIDEO_CS_709;
			video_scaler_t *sc = nullptr;
			if (video_scaler_create(&sc, &di, &si, c.type) != VIDEO_SCALER_SUCCESS) {
				std::printf("%-14s %ux%u: cannot create\n", c.name, ow, oh);
				continue;
			}
			std::vector<uint8_t> out((size_t)ow * oh * 3 / 2);
			uint8_t *dp[4] = {out.data(), out.data() + (size_t)ow * oh, nullptr, nullptr};
			uint32_t dl[4] = {ow, ow, 0, 0};
			const uint8_t *sp[4] = {src.data[0], src.data[1], nullptr, nullptr};
			uint32_t sl[4] = {W, W, 0, 0};
			video_scaler_scale(sc, dp, dl, sp, sl); // warm up
			uint64_t t_total = 0;
			for (int i = 0; i < 100; i++) {
				uint64_t t = os_gettime_ns();
				video_scaler_scale(sc, dp, dl, sp, sl);
				t_total += os_gettime_ns() - t;
			}
			std::printf("%-14s NV12 1920x1080 -> %ux%u: %.2f ms per picture\n", c.name, ow, oh, ms_of(t_total, 100));
			video_scaler_destroy(sc);
		}
	}
	// YUY2 to NV12, same size
	{
		RawFrame yuy = make_base(VIDEO_FORMAT_YUY2, W, H, 100);
		video_scale_info si = {}, di = {};
		si.format = VIDEO_FORMAT_YUY2;
		di.format = VIDEO_FORMAT_NV12;
		si.width = di.width = 1280;
		si.height = di.height = 720;
		si.range = di.range = VIDEO_RANGE_PARTIAL;
		si.colorspace = di.colorspace = VIDEO_CS_709;
		video_scaler_t *sc = nullptr;
		if (video_scaler_create(&sc, &di, &si, VIDEO_SCALE_FAST_BILINEAR) == VIDEO_SCALER_SUCCESS) {
			std::vector<uint8_t> out(1280 * 720 * 3 / 2);
			uint8_t *dp[4] = {out.data(), out.data() + 1280 * 720, nullptr, nullptr};
			uint32_t dl[4] = {1280, 1280, 0, 0};
			const uint8_t *sp[4] = {yuy.data[0], nullptr, nullptr, nullptr};
			uint32_t sl[4] = {1280 * 2, 0, 0, 0};
			uint64_t t_total = 0;
			for (int i = 0; i < 100; i++) {
				uint64_t t = os_gettime_ns();
				video_scaler_scale(sc, dp, dl, sp, sl);
				t_total += os_gettime_ns() - t;
			}
			std::printf("YUY2 -> NV12 conversion only, 1280x720: %.2f ms per picture\n", ms_of(t_total, 100));
			video_scaler_destroy(sc);
		}
	}
}

} // namespace

// ================================================================================================ main

int main(int argc, char **argv)
{
	bool only_pacing = false, bench_mode = false;
	for (int i = 1; i < argc; i++) {
		if (!std::strcmp(argv[i], "--pacing"))
			only_pacing = true;
		if (!std::strcmp(argv[i], "--bench"))
			bench_mode = true;
	}

	if (const char *lim = std::getenv("NTJ_TAP_STEPS"))
		g_step_limit = std::atoi(lim); // for finding which step does something: stop after N OBS steps
	for (int i = 1; i < argc; i++)
		if (!std::strcmp(argv[i], "--scaler")) {
			scaler_bench();
			return 0;
		}
	for (int i = 1; i < argc; i++)
		if (!std::strcmp(argv[i], "--scene")) {
			bench::start_obs(1920, 1080, 60);
			register_test_types();
			ntjc::FrameTap::register_filter();
			scene_step();
			bench::stop_obs();
			return check::failures() ? 1 : 0;
		}
	for (int i = 1; i < argc; i++)
		if (!std::strcmp(argv[i], "--convert")) { // only the scaler that fails
			bench::start_obs(1280, 720, 60);
			register_test_types();
			ntjc::FrameTap::register_filter();
			capture_paths();
			g_watch = std::make_unique<StallWatch>();
			scaler_failure_step();
			g_watch.reset();
			bench::stop_obs();
			std::printf("\n%d checks passed, %d failed\n", check::passes(), check::failures());
			return check::failures() ? 1 : 0;
		}
	for (int i = 1; i < argc; i++)
		if (!std::strcmp(argv[i], "--loss")) { // only the figure of the lost pictures
			bench::start_obs(1280, 720, 60);
			register_test_types();
			ntjc::FrameTap::register_filter();
			capture_paths();
			g_watch = std::make_unique<StallWatch>();
			loss_tests();
			g_watch.reset();
			bench::stop_obs();
			std::printf("\n%d checks passed, %d failed\n", check::passes(), check::failures());
			return check::failures() ? 1 : 0;
		}
	pacing_tests();
	if (!only_pacing)
		obs_tests(bench_mode);

	std::printf("\n%d checks passed, %d failed\n", check::passes(), check::failures());
	return check::failures() ? 1 : 0;
}

namespace {

void tap_down(Rig &rig)
{
	rig.sink.detach();
	rig.tap.reset();
}

void scene_step()
{
	obs_scene_t *scene = obs_scene_create("scene2");
	obs_source_t *ss = obs_scene_get_source(scene);
	obs_source_t *a = make_cam("sa", 640, 360, 30), *b = make_cam("sb", 640, 360, 30);
	obs_scene_add(scene, a);
	obs_sceneitem_t *ib = obs_scene_add(scene, b);
	sleep_ms(300);
	CHECK(!ntjc::FrameTap::can_tap(ss));
	obs_sceneitem_remove(ib);
	sleep_ms(100);
	CHECK(!ntjc::FrameTap::can_tap(ss)); // one visible camera: still a scene
	CHECK(ntjc::FrameTap::can_tap(a));
	std::string e;
	auto none = ntjc::FrameTap::create(ss, ntjc::TapConfig(), e);
	CHECK(none == nullptr);
	CHECK(!e.empty());
	// like the user interface when a scene is deleted (without it libobs reports a double destroy at shutdown)
	obs_source_remove(ss);
	obs_source_remove(a);
	obs_source_remove(b);
	obs_source_release(a);
	obs_source_release(b);
	obs_scene_release(scene);
}

void scaler_failure_step()
{
	obs_source_t *cam = make_cam("cam scaler", 1600, 900, 30); // not 3:2, so it needs OBS's scaler
	const size_t log0 = (size_t)g_convert_errors.load();
	g_scaler_fails = true;
	auto rig = make_rig(cam, ntjc::TapConfig(), 1600, 900);
	CHECK(rig->tap != nullptr && rig->tap->video() != nullptr);
	sleep_ms(1000);
	{ // no picture yet to repeat: black (16 in a file of limited range), not what was in the memory
		std::vector<Rec> r = rig->sink.since(0);
		CHECK(!r.empty());
		bool black = true;
		for (const Rec &x : r)
			black = black && x.luma_left == 16 && x.luma_bar == 16;
		CHECK(black);
	}
	ntjc::TapStats st = rig->tap->stats();
	std::printf("    from the start: %llu pictures needed, %llu lost, %llu not converted, asked %d times\n", (unsigned long long)st.used,
		    (unsigned long long)st.lost, (unsigned long long)st.unconverted, g_scaler_failed.load());
	CHECK(st.used >= 20 && st.unconverted >= 20 && st.lost >= st.unconverted && st.used - st.lost <= 2 && st.written == 0);
	g_scaler_fails = false; // it works from now on
	sleep_ms(1000);
	const ntjc::TapStats ok = rig->tap->stats();
	CHECK(ok.written >= 20);
	sleep_ms(200);
	CHECK_EQ(rig->tap->stats().unconverted, ok.unconverted);
	CHECK_EQ((size_t)g_convert_errors.load() - log0, (size_t)1); // not 30 lines a second
}

void obs_tests(bool bench_mode)
{
	step("start OBS (1920x1080 at 60 fps, software OpenGL)");
	std::string err = bench::start_obs(1920, 1080, 60);
	if (!err.empty()) {
		std::printf("FAIL cannot start OBS: %s\n", err.c_str());
		check::failures()++;
		return;
	}
	register_test_types();
	ntjc::FrameTap::register_filter();
	capture_paths();
	g_watch = std::make_unique<StallWatch>();
	const uint64_t frame30 = 33333333;
	loss_tests();

	STEP("the filter is hidden from OBS's filter list");
	{
		uint32_t flags = obs_get_source_output_flags("ntj_capture_tap");
		CHECK(flags != 0);
		CHECK((flags & OBS_SOURCE_CAP_DISABLED) != 0);
		CHECK((flags & OBS_SOURCE_ASYNC_VIDEO) == OBS_SOURCE_ASYNC_VIDEO);
	}

	STEP("1080p NV12 camera at 30 fps on no scene: 1280x720 at 30 fps, times, no drops");
	{
		obs_source_t *cam = nullptr;
		std::unique_ptr<Rig> rig;
		std::vector<Rec> recs;
		fair([&] { // with a new tap every time: no picture may be dropped from the first one on
			rig.reset();
			cam = make_cam("cam1", 1920, 1080, 30);
			rig = make_rig(cam, ntjc::TapConfig(), 1920, 1080);
			if (!rig->tap || !rig->tap->video())
				return;
			sleep_ms(1000);
			size_t m = rig->sink.mark();
			sleep_ms(4000);
			recs = rig->sink.since(m);
		});
		CHECK(rig->tap != nullptr);
		if (rig->tap && rig->tap->video()) {
			video_t *v = rig->tap->video();
			CHECK_EQ(video_output_get_width(v), 1280u);
			CHECK_EQ(video_output_get_height(v), 720u);
			CHECK(video_output_get_format(v) == VIDEO_FORMAT_NV12);
			CHECK_EQ(filters_of(cam), 1);
			std::printf("    frames in 4 s: %zu, new pictures: %zu\n", recs.size(), unique_counters(recs));
			CHECK(recs.size() >= 118 && recs.size() <= 122);
			CHECK(unique_counters(recs) >= 112);
			CHECK(counters_never_go_back(recs));
			int64_t ahead;
			CHECK(timeline_ok(recs, frame30, &ahead));
			std::printf("    timestamp ahead of the clock by at most %lld ms\n", (long long)ahead);
			CHECK(ahead <= 120);
			ntjc::TapStats st = rig->tap->stats();
			CHECK(st.received >= 130);
			CHECK_EQ(st.dropped, 0u);
			ntjc::TapTiming t = ntjc::tap_timing(*rig->tap);
			std::printf("    video thread: %.0f us per used picture (max %.0f us), worker: %.2f ms per picture (wall time)\n",
				    t.calls_used ? t.callback_used_ns / 1e3 / t.calls_used : 0.0, t.callback_max_ns / 1e3,
				    t.jobs ? t.job_ns / 1e6 / t.jobs : 0.0);
			std::printf("    processor time: video thread %.0f us per used picture, worker %.2f ms per picture\n",
				    t.calls_used ? t.callback_cpu_ns / 1e3 / t.calls_used : 0.0,
				    t.jobs ? t.job_cpu_ns / 1e6 / t.jobs : 0.0);
		}
		tap_down(*rig);
		CHECK_EQ(filters_of(cam), 0); // the destructor of the tap removed the filter
	}

	STEP("OBS's scaler cannot be made: the pictures are counted as lost, the file repeats the old one, and the log says it once");
	scaler_failure_step();

	STEP("a camera that is on the program (drawn) is tapped as well");
	{
		obs_source_t *cam = make_cam("cam shown", 1280, 720, 30);
		obs_set_output_source(0, cam);
		auto rig = make_rig(cam, ntjc::TapConfig(), 1280, 720);
		CHECK(rig->tap != nullptr);
		sleep_ms(1500);
		CHECK(rig->sink.frames >= 30);
		double fps = 0;
		fair([&] { fps = fps_between(rig->sink, 2000); });
		CHECK(fps >= 28);
		obs_set_output_source(0, nullptr);
	}

	STEP("NV12 and I420 pass through without conversion, pixel for pixel");
	for (video_format f : {VIDEO_FORMAT_NV12, VIDEO_FORMAT_I420}) {
		obs_source_t *cam = make_cam("cam raw", 640, 360, 30, f);
		cam_of(cam)->keep_history = true;
		ntjc::TapConfig cfg;
		cfg.prefer_i420 = true; // x264 first: I420 stays I420
		auto rig = make_rig(cam, cfg, 640, 360);
		CHECK(rig->tap != nullptr);
		rig->sink.keep_planes = true;
		if (rig->tap && rig->tap->video()) {
			CHECK_EQ(video_output_get_width(rig->tap->video()), 640u);
			CHECK_EQ(video_output_get_height(rig->tap->video()), 360u);
			CHECK(video_output_get_format(rig->tap->video()) == f);
			sleep_ms(2500);
			Cam *c = cam_of(cam);
			int compared = 0, same = 0;
			std::lock_guard<std::mutex> lk(rig->sink.mx);
			std::lock_guard<std::mutex> lk2(c->hist_mx);
			for (auto &kv : rig->sink.planes) {
				auto it = c->history.find((uint32_t)kv.first);
				if (it == c->history.end())
					continue;
				compared++;
				if (it->second == kv.second) {
					same++;
				} else if (compared <= 2) {
					size_t diff = 0, first = (size_t)-1;
					for (size_t i = 0; i < kv.second.size() && i < it->second.size(); i++)
						if (kv.second[i] != it->second[i]) {
							diff++;
							if (first == (size_t)-1)
								first = i;
						}
					std::printf("    mismatch: sizes %zu/%zu, %zu bytes differ, first at %zu (%d vs %d)\n",
						    kv.second.size(), it->second.size(), diff, first, kv.second[first],
						    it->second[first]);
				}
			}
			std::printf("    format %d: %d pictures compared, %d identical\n", (int)f, compared, same);
			CHECK(compared >= 30);
			CHECK_EQ(compared, same);
		}
		rig->sink.keep_planes = false;
	}

	STEP("formats of USB cameras, the 3:2 reduction, the same size and the short side: I420 for x264, NV12 for hardware encoders");
	{
		struct Case {
			const char *what;
			video_format f;
			uint32_t w, h;
			bool prefer_i420;
			video_format expect;
			uint32_t out_w, out_h;
			const char *path = nullptr; // what the tap logs for this camera (when the CPU has SSSE3: the hand made ways need it)
			uint32_t limit = 720;
		};
		const char *const kSlow = "general scaler";
		const Case cases[] = {
			{"I422 (MJPEG) 720p, x264", VIDEO_FORMAT_I422, 1280, 720, true, VIDEO_FORMAT_I420, 1280, 720, "4:2:2 to 4:2:0"},
			{"I422 (MJPEG) 720p, hardware encoder", VIDEO_FORMAT_I422, 1280, 720, false, VIDEO_FORMAT_NV12, 1280, 720, kSlow},
			{"YUY2 720p, x264", VIDEO_FORMAT_YUY2, 1280, 720, true, VIDEO_FORMAT_I420, 1280, 720, "4:2:2 converted"},
			{"YUY2 720p, hardware encoder", VIDEO_FORMAT_YUY2, 1280, 720, false, VIDEO_FORMAT_NV12, 1280, 720, "4:2:2 converted"},
			{"YVYU 720p, x264", VIDEO_FORMAT_YVYU, 1280, 720, true, VIDEO_FORMAT_I420, 1280, 720, "4:2:2 converted"},
			{"YVYU 720p, hardware encoder", VIDEO_FORMAT_YVYU, 1280, 720, false, VIDEO_FORMAT_NV12, 1280, 720, "4:2:2 converted"},
			{"UYVY 720p, x264, NDI", VIDEO_FORMAT_UYVY, 1280, 720, true, VIDEO_FORMAT_I420, 1280, 720, "4:2:2 converted"},
			{"UYVY 720p, hardware encoder, NDI", VIDEO_FORMAT_UYVY, 1280, 720, false, VIDEO_FORMAT_NV12, 1280, 720, "4:2:2 converted"},
			{"BGRX 720p, x264, NDI drawn in software", VIDEO_FORMAT_BGRX, 1280, 720, true, VIDEO_FORMAT_NV12, 1280, 720, "RGB converted"},
			{"BGRA 720p, hardware encoder", VIDEO_FORMAT_BGRA, 1280, 720, false, VIDEO_FORMAT_NV12, 1280, 720, "RGB converted"},
			{"I420 720p, hardware encoder", VIDEO_FORMAT_I420, 1280, 720, false, VIDEO_FORMAT_NV12, 1280, 720, kSlow},
			{"NV12 720p, x264 (stays NV12)", VIDEO_FORMAT_NV12, 1280, 720, true, VIDEO_FORMAT_NV12, 1280, 720, "copied as it is"},
			{"I420 1080p to 720p, x264 (3:2)", VIDEO_FORMAT_I420, 1920, 1080, true, VIDEO_FORMAT_I420, 1280, 720, "reduced 3:2"},
			{"NV12 1080p to 720p (3:2)", VIDEO_FORMAT_NV12, 1920, 1080, false, VIDEO_FORMAT_NV12, 1280, 720, "reduced 3:2"},
			{"I422 1080p to 720p, x264 (3:2)", VIDEO_FORMAT_I422, 1920, 1080, true, VIDEO_FORMAT_I420, 1280, 720, "4:2:2 reduced"},
			{"I422 1080p to 720p, hardware (3:2)", VIDEO_FORMAT_I422, 1920, 1080, false, VIDEO_FORMAT_NV12, 1280, 720, "4:2:2 reduced"},
			{"UYVY 1080p to 720p, x264 (3:2), NDI", VIDEO_FORMAT_UYVY, 1920, 1080, true, VIDEO_FORMAT_I420, 1280, 720, "4:2:2 reduced"},
			{"UYVY 1080p to 720p, hardware (3:2), NDI", VIDEO_FORMAT_UYVY, 1920, 1080, false, VIDEO_FORMAT_NV12, 1280, 720, "4:2:2 reduced"},
			{"YUY2 1080p to 720p, x264 (3:2)", VIDEO_FORMAT_YUY2, 1920, 1080, true, VIDEO_FORMAT_I420, 1280, 720, "4:2:2 reduced"},
			{"BGRX 1080p to 720p (3:2), NDI", VIDEO_FORMAT_BGRX, 1920, 1080, true, VIDEO_FORMAT_NV12, 1280, 720, "RGB reduced"},
			{"BGRA 1080p to 720p (3:2)", VIDEO_FORMAT_BGRA, 1920, 1080, false, VIDEO_FORMAT_NV12, 1280, 720, "RGB reduced"},
			{"UYVY 1440x1080 to 960x720 (3:2)", VIDEO_FORMAT_UYVY, 1440, 1080, true, VIDEO_FORMAT_I420, 960, 720, "4:2:2 reduced"},
			// the limit is the short side: an upright phone (1080x1920) is 720x1280, the same cost as 1280x720 and the exact 3:2
			{"NV12 upright 1080x1920 (phone)", VIDEO_FORMAT_NV12, 1080, 1920, false, VIDEO_FORMAT_NV12, 720, 1280, "reduced 3:2"},
			{"I420 upright 1080x1920, x264", VIDEO_FORMAT_I420, 1080, 1920, true, VIDEO_FORMAT_I420, 720, 1280, "reduced 3:2"},
			{"UYVY upright 1080x1920, x264, NDI", VIDEO_FORMAT_UYVY, 1080, 1920, true, VIDEO_FORMAT_I420, 720, 1280, "4:2:2 reduced"},
			{"BGRX upright 1080x1920, NDI", VIDEO_FORMAT_BGRX, 1080, 1920, true, VIDEO_FORMAT_NV12, 720, 1280, "RGB reduced"},
			{"UYVY upright 720x1280, x264 (not scaled up)", VIDEO_FORMAT_UYVY, 720, 1280, true, VIDEO_FORMAT_I420, 720, 1280, "4:2:2 converted"},
			{"UYVY upright 1080x1440 (4:3), x264", VIDEO_FORMAT_UYVY, 1080, 1440, true, VIDEO_FORMAT_I420, 720, 960, "4:2:2 reduced"},
			{"I420 square 1080x1080, x264", VIDEO_FORMAT_I420, 1080, 1080, true, VIDEO_FORMAT_I420, 720, 720, "reduced 3:2"},
			{"I420 21:9 2560x1080, x264 (long side limited)", VIDEO_FORMAT_I420, 2560, 1080, true, VIDEO_FORMAT_I420, 1280, 540, kSlow},
			{"NV12 upright 1080x1920, limit 1080 (as it is)", VIDEO_FORMAT_NV12, 1080, 1920, false, VIDEO_FORMAT_NV12, 1080, 1920, "copied as it is", 1080},
		};
		for (const Case &c : cases) {
			ntjc::TapConfig cfg;
			cfg.prefer_i420 = c.prefer_i420;
			cfg.limit = c.limit;
			size_t paths_before = 0;
			std::unique_ptr<Rig> rig;
			std::vector<Rec> recs;
			fair([&] { // with a new tap every time: no picture may be dropped from the first one on
				rig.reset();
				paths_before = path_mark();
				rig = make_rig(make_cam("cam fmt", c.w, c.h, 30, c.f, 100), cfg, c.w, c.h);
				if (!rig->tap || !rig->tap->video())
					return;
				sleep_ms(1500);
				size_t m = rig->sink.mark();
				sleep_ms(1500);
				recs = rig->sink.since(m);
			});
			CHECK(rig->tap != nullptr);
			if (rig->tap && rig->tap->video()) {
				video_t *v = rig->tap->video();
				std::printf("    %-40s -> format %d %ux%u\n", c.what, (int)video_output_get_format(v),
					    video_output_get_width(v), video_output_get_height(v));
				CHECK(video_output_get_format(v) == c.expect);
				CHECK_EQ(video_output_get_width(v), c.out_w);
				CHECK_EQ(video_output_get_height(v), c.out_h);
				if (c.path && ntjc::kern::have_ssse3()) {
					const std::string way = path_of(paths_before, c.w, c.h, (int)c.f, c.out_w, c.out_h);
					std::printf("    %-40s    %s\n", "", way.c_str());
					CHECK(way.find(c.path) != std::string::npos);
				}
				CHECK(recs.size() >= 40);
				CHECK(unique_counters(recs) >= 38);
				CHECK(counters_never_go_back(recs));
				// the colour of the left half, and the counter (read from the luma) survive every path
				const bool rgb = c.f == VIDEO_FORMAT_BGRX || c.f == VIDEO_FORMAT_BGRA;
				const int want = rgb ? 119 : 100; // the RGB camera sends a gray of 120
				int bad = 0;
				for (auto &r : recs)
					bad += std::abs(r.luma_left - want) > 3;
				CHECK_EQ(bad, 0);
				CHECK_EQ(rig->tap->stats().dropped, 0u);
				// the chroma, in the middle of the picture, away from the counter: U and V in their own places
				rig->sink.keep_planes = true;
				for (int i = 0; i < 100 && !rig->sink.has_planes(); i++) // one picture is enough, however late it comes
					sleep_ms(20);
				std::lock_guard<std::mutex> lk(rig->sink.mx);
				rig->sink.keep_planes = false;
				CHECK(!rig->sink.planes.empty());
				if (!rig->sink.planes.empty()) {
					const std::vector<uint8_t> &p = rig->sink.planes.rbegin()->second;
					const size_t ow = c.out_w, oh = c.out_h, q = ow * oh / 4;
					const bool nv12 = c.expect == VIDEO_FORMAT_NV12;
					const size_t at = (oh / 4) * (ow / 2) + ow / 8; // chroma sample in the left half
					const int u = nv12 ? p[ow * oh + 2 * at] : p[ow * oh + at];
					const int v2 = nv12 ? p[ow * oh + 2 * at + 1] : p[ow * oh + q + at];
					CHECK(std::abs(u - (rgb ? 128 : 90)) <= 1);
					CHECK(std::abs(v2 - (rgb ? 128 : 170)) <= 1);
				}
			}
			tap_down(*rig);
		}
	}

	STEP("60 fps camera into a 30 fps file: half of the pictures are not even copied");
	{
		obs_source_t *cam = make_cam("cam60", 1280, 720, 60);
		auto rig = make_rig(cam, ntjc::TapConfig(), 1280, 720);
		CHECK(rig->tap != nullptr);
		sleep_ms(1000);
		std::vector<Rec> recs;
		ntjc::TapStats a, b;
		ntjc::TapTiming ta, tb;
		fair([&] {
			size_t m = rig->sink.mark();
			a = rig->tap->stats();
			ta = ntjc::tap_timing(*rig->tap);
			sleep_ms(4000);
			recs = rig->sink.since(m);
			b = rig->tap->stats();
			tb = ntjc::tap_timing(*rig->tap);
		});
		double calls = (double)(tb.calls - ta.calls), used = (double)(tb.calls_used - ta.calls_used);
		std::printf("    frames %zu in 4 s, camera pictures seen %llu, copied %.0f of %.0f calls\n", recs.size(),
			    (unsigned long long)(b.received - a.received), used, calls);
		CHECK(recs.size() >= 118 && recs.size() <= 122);
		// OBS draws in software here and does not always reach 60 frames a second, so it may show fewer than the 240 pictures
		// of the camera; a third more than the file needs is enough to see that the rest is not copied.
		CHECK(calls >= 160);
		// one copy for every frame of the file and not one more (3: the edges of the window), however many pictures OBS shows
		CHECK(used <= (double)recs.size() + 3);
		CHECK(used >= 110);
	}

	STEP("25 fps camera into a 30 fps file repeats pictures, 30 frames a second");
	{
		obs_source_t *cam = make_cam("cam25", 1280, 720, 25);
		auto rig = make_rig(cam, ntjc::TapConfig(), 1280, 720);
		sleep_ms(1000);
		auto recs = rig->sink.fair_since(4000);
		std::printf("    frames %zu in 4 s, new pictures %zu\n", recs.size(), unique_counters(recs));
		CHECK(recs.size() >= 118 && recs.size() <= 122);
		CHECK(unique_counters(recs) >= 96 && unique_counters(recs) <= 102);
		CHECK(counters_never_go_back(recs));
	}

	STEP("half rate: every second new picture, the others repeated, the frame rate stays");
	{
		obs_source_t *cam = make_cam("cam half", 1280, 720, 30);
		auto rig = make_rig(cam, ntjc::TapConfig(), 1280, 720);
		sleep_ms(1000);
		rig->tap->set_half_rate(true);
		sleep_ms(500);
		auto recs = rig->sink.fair_since(4000);
		std::printf("    half: frames %zu, new pictures %zu\n", recs.size(), unique_counters(recs));
		CHECK(recs.size() >= 118 && recs.size() <= 122);
		CHECK(unique_counters(recs) >= 56 && unique_counters(recs) <= 64);
		rig->tap->set_half_rate(false);
		sleep_ms(500);
		recs = rig->sink.fair_since(3000);
		std::printf("    full again: frames %zu, new pictures %zu\n", recs.size(), unique_counters(recs));
		CHECK(recs.size() >= 88 && recs.size() <= 92);
		CHECK(unique_counters(recs) >= 84);
	}

	STEP("the camera stalls: the last picture is repeated in real time, the file keeps its length");
	{
		obs_source_t *cam = make_cam("cam stall", 1280, 720, 30);
		auto rig = make_rig(cam, ntjc::TapConfig(), 1280, 720);
		size_t m = 0;
		uint64_t rep0 = 0, rep1 = 0;
		std::vector<Rec> during;
		fair([&] {
			cam_of(cam)->paused = false;
			sleep_ms(1500);
			m = rig->sink.mark();
			rep0 = rig->tap->stats().repeated;
			cam_of(cam)->paused = true;
			sleep_ms(3000);
			during = rig->sink.since(m);
			rep1 = rig->tap->stats().repeated;
		});
		std::printf("    3 s of silence: %zu frames, repeated %llu, new pictures %zu\n", during.size(),
			    (unsigned long long)(rep1 - rep0), unique_counters(during));
		CHECK(during.size() >= 84 && during.size() <= 92);
		CHECK(rep1 - rep0 >= 80);
		CHECK(unique_counters(during) <= 3);
		CHECK(timeline_ok(during, frame30));
		cam_of(cam)->paused = false;
		sleep_ms(1000);
		auto after = rig->sink.fair_since(2000);
		std::printf("    resumed: frames %zu in 2 s, new pictures %zu\n", after.size(), unique_counters(after));
		CHECK(after.size() >= 58 && after.size() <= 62);
		CHECK(unique_counters(after) >= 54);
		CHECK(timeline_ok(rig->sink.since(m), frame30));
	}

	STEP("timestamps of the camera restart from zero: the picture goes on");
	{
		obs_source_t *cam = make_cam("cam restart", 1280, 720, 30);
		auto rig = make_rig(cam, ntjc::TapConfig(), 1280, 720);
		sleep_ms(1500);
		std::vector<Rec> recs;
		fair([&] {
			size_t m = rig->sink.mark();
			cam_of(cam)->ts_shift = -(int64_t)os_gettime_ns(); // from now on the camera's clock starts at zero
			sleep_ms(3000);
			recs = rig->sink.since(m);
		});
		std::printf("    frames %zu in 3 s, new pictures %zu\n", recs.size(), unique_counters(recs));
		CHECK(recs.size() >= 86 && recs.size() <= 94);
		CHECK(unique_counters(recs) >= 70);
		CHECK(timeline_ok(recs, frame30));
	}

	STEP("size and format change during recording are scaled into the same video_t, letterboxed");
	{
		obs_source_t *cam = make_cam("cam change", 1280, 720, 30);
		auto rig = make_rig(cam, ntjc::TapConfig(), 1280, 720);
		video_t *v = rig->tap->video();
		sleep_ms(1000);
		Cam *c = cam_of(cam);
		// 4:3 as YUY2: bars left and right
		c->w = 960;
		c->h = 720;
		c->format = VIDEO_FORMAT_YUY2;
		c->reconfigure();
		rig->sink.src_w = 960;
		rig->sink.src_h = 720;
		sleep_ms(1500);
		auto recs = rig->sink.fair_since(1500);
		CHECK_EQ(video_output_get_width(v), 1280u);
		CHECK_EQ(video_output_get_height(v), 720u);
		CHECK(recs.size() >= 40);
		int bar_ok = 0, flat_ok = 0, counter_ok = 0;
		for (auto &r : recs) {
			bar_ok += std::abs(r.luma_bar - 16) <= 4;
			flat_ok += std::abs(r.luma_left - 100) <= 8;
			counter_ok += r.counter >= 0;
		}
		std::printf("    YUY2 4:3: %zu frames, bars black %d, flat area %d\n", recs.size(), bar_ok, flat_ok);
		CHECK_EQ(bar_ok, (int)recs.size());
		CHECK_EQ(flat_ok, (int)recs.size());
		CHECK(counters_never_go_back(recs));

		// 16:9 again, but big, as BGRA: no bars, converted
		c->w = 1920;
		c->h = 1080;
		c->format = VIDEO_FORMAT_BGRA;
		c->reconfigure();
		rig->sink.src_w = 1920;
		rig->sink.src_h = 1080;
		sleep_ms(1500);
		recs = rig->sink.fair_since(1500);
		int pic_ok = 0;
		int64_t last = -1;
		bool mono = true;
		for (auto &r : recs) {
			pic_ok += std::abs(r.luma_bar - 16) > 8; // no bar at the left edge any more
			if (r.counter < last)
				mono = false;
			last = r.counter;
		}
		std::printf("    BGRA 1080p: %zu frames, no bar %d\n", recs.size(), pic_ok);
		CHECK(recs.size() >= 40);
		CHECK_EQ(pic_ok, (int)recs.size());
		CHECK(mono);
		CHECK(timeline_ok(rig->sink.since(0), frame30));

		// I420 at a lower size than the output: enlarged to fit, never smaller than the first size
		c->w = 640;
		c->h = 360;
		c->format = VIDEO_FORMAT_I420;
		c->reconfigure();
		rig->sink.src_w = 640;
		rig->sink.src_h = 360;
		sleep_ms(1500);
		recs = rig->sink.fair_since(1000);
		CHECK(recs.size() >= 25);
		CHECK_EQ(video_output_get_width(v), 1280u);
	}

	STEP("a phone is turned, changes its size, its format or its range while it is recorded: the file keeps its size and colours");
	{
		struct Stage { // what the camera sends from now on, and where it must be in the file
			const char *what;
			video_format f;
			uint32_t w, h;
			bool full;
			uint32_t iw, ih;  // size of the picture inside the file, centred
			const char *path; // the way that the log names, "" when this file has used that way before
		};
		struct Run {
			const char *what;
			video_format expect;
			uint32_t out_w, out_h;
			std::vector<Stage> stages; // the first one decides the size, the format and the range of the file
		};
		const char *const kSlow = "general scaler";
		const Run runs[] = {
			{"starts lying", VIDEO_FORMAT_I420, 1280, 720,
			 {{"UYVY 1920x1080", VIDEO_FORMAT_UYVY, 1920, 1080, false, 1280, 720, "4:2:2 reduced"},
			  {"turned upright", VIDEO_FORMAT_UYVY, 1080, 1920, false, 404, 720, kSlow},
			  {"BGRX 1280x720", VIDEO_FORMAT_BGRX, 1280, 720, false, 1280, 720, "RGB converted"},
			  {"UYVY 1280x720", VIDEO_FORMAT_UYVY, 1280, 720, false, 1280, 720, "4:2:2 converted"},
			  {"BGRA 1920x1080", VIDEO_FORMAT_BGRA, 1920, 1080, false, 1280, 720, "RGB reduced"},
			  {"UYVY 1920x1080 again", VIDEO_FORMAT_UYVY, 1920, 1080, false, 1280, 720, ""}}},
			{"starts upright", VIDEO_FORMAT_I420, 720, 1280,
			 {{"UYVY 1080x1920", VIDEO_FORMAT_UYVY, 1080, 1920, false, 720, 1280, "4:2:2 reduced"},
			  {"turned lying", VIDEO_FORMAT_UYVY, 1920, 1080, false, 720, 404, kSlow},
			  {"YUY2 720x1280", VIDEO_FORMAT_YUY2, 720, 1280, false, 720, 1280, "4:2:2 converted"}}},
			{"NV12 file", VIDEO_FORMAT_NV12, 1280, 720, // a BGRX camera gives NV12
			 {{"BGRX 1920x1080", VIDEO_FORMAT_BGRX, 1920, 1080, false, 1280, 720, "RGB reduced"},
			  {"turned upright, UYVY", VIDEO_FORMAT_UYVY, 720, 1280, false, 404, 720, kSlow}}},
			{"full range", VIDEO_FORMAT_I420, 1280, 720,
			 {{"UYVY full range", VIDEO_FORMAT_UYVY, 1280, 720, true, 1280, 720, "4:2:2 converted"},
			  {"UYVY limited range", VIDEO_FORMAT_UYVY, 1280, 720, false, 1280, 720, kSlow},
			  {"BGRX", VIDEO_FORMAT_BGRX, 1280, 720, false, 1280, 720, ""}}},
			// sizes whose shape does not come out even: the picture fills the file, no line of 2 black pixels
			{"laptop screen", VIDEO_FORMAT_I420, 1280, 720, {{"UYVY 1366x768", VIDEO_FORMAT_UYVY, 1366, 768, false, 1280, 720, kSlow}}},
			{"long phone", VIDEO_FORMAT_I420, 1280, 590, {{"UYVY 2340x1080", VIDEO_FORMAT_UYVY, 2340, 1080, false, 1280, 590, kSlow}}},
		};
		for (const Run &run : runs) {
			const Stage &first = run.stages[0];
			const bool out_full = first.full;
			obs_source_t *cam = obs_source_create("ntj_tap_test_cam", "cam turn", nullptr, nullptr);
			Cam *c = cam_of(cam);
			c->w = first.w, c->h = first.h, c->fps = 30, c->format = first.f, c->luma = 100, c->full_range = first.full;
			c->th = std::thread([c] { c->loop(); });
			ntjc::TapConfig cfg;
			cfg.prefer_i420 = true;
			size_t paths = path_mark();
			auto rig = make_rig(cam, cfg, first.w, first.h);
			CHECK(rig->tap && rig->tap->video());
			if (!rig->tap || !rig->tap->video()) {
				tap_down(*rig);
				continue;
			}
			uint64_t dropped_before = 0; // the first stage counts from the first picture of the tap on
			for (const Stage &st : run.stages) {
				if (&st != &first) {
					paths = path_mark();
					c->w = st.w, c->h = st.h, c->format = st.f, c->full_range = st.full;
					c->reconfigure();
				}
				std::vector<uint8_t> p;
				std::vector<Rec> recs;
				uint64_t dropped = 0;
				bool again = false;
				fair([&] {
					if (again) // the stop of the machine may have dropped pictures: only this window counts
						dropped_before = rig->tap->stats().dropped;
					again = true;
					sleep_ms(1000);
					{
						std::lock_guard<std::mutex> lk(rig->sink.mx);
						rig->sink.src_w = st.w, rig->sink.src_h = st.h;
						rig->sink.planes.clear();
						rig->sink.keep_planes = true;
					}
					const size_t m = rig->sink.mark();
					sleep_ms(700);
					recs = rig->sink.since(m);
					dropped = rig->tap->stats().dropped;
					std::lock_guard<std::mutex> lk(rig->sink.mx);
					rig->sink.keep_planes = false;
					p.clear();
					if (!rig->sink.planes.empty())
						p = rig->sink.planes.rbegin()->second;
				});
				const video_output_info *vi = video_output_get_info(rig->tap->video());
				CHECK(vi->format == run.expect && vi->width == run.out_w && vi->height == run.out_h);
				CHECK(vi->range == (out_full ? VIDEO_RANGE_FULL : VIDEO_RANGE_PARTIAL));
				CHECK(recs.size() >= 17 && unique_counters(recs) >= 15);
				CHECK(counters_never_go_back(recs));
				CHECK_EQ(dropped - dropped_before, 0u);
				dropped_before = dropped;
				CHECK(!p.empty());
				if (p.empty())
					continue;
				if (ntjc::kern::have_ssse3()) {
					const std::string way = path_of(paths, st.w, st.h, (int)st.f, run.out_w, run.out_h);
					CHECK(*st.path ? way.find(st.path) != std::string::npos : way.empty());
				}
				const size_t ow = run.out_w, oh = run.out_h, q = ow * oh / 4;
				const size_t x0 = ((ow - st.iw) / 2) & ~(size_t)1, y0 = ((oh - st.ih) / 2) & ~(size_t)1;
				const bool nv12 = run.expect == VIDEO_FORMAT_NV12;
				auto at = [&](size_t x, size_t y, int plane) {
					return (int)(plane == 0 ? p[y * ow + x]
						     : nv12     ? p[ow * oh + (y / 2) * ow + (x & ~(size_t)1) + (size_t)plane - 1]
								: p[ow * oh + (plane - 1) * q + (y / 2) * (ow / 2) + x / 2]);
				};
				const bool rgb = st.f == VIDEO_FORMAT_BGRX || st.f == VIDEO_FORMAT_BGRA, src_full = st.full || rgb;
				const auto map = [&](double v, double lim, double off) { // between the ranges
					return src_full == out_full ? v : out_full ? (v - off) * 255 / lim : v * lim / 255 + off;
				};
				const double want_y = map(rgb ? 120 : 100, 219, 16);
				const double want_u = rgb ? 128 : 128 + map(90 - 128.0, 224, 0), want_v = rgb ? 128 : 128 + map(170 - 128.0, 224, 0);
				// in the left half of the picture, below the counter: two places near its left border and one in the middle
				for (size_t dy : {(size_t)st.ih / 3, (size_t)st.ih / 2, (size_t)st.ih - 4})
					for (size_t dx : {(size_t)4, (size_t)st.iw / 4}) {
						CHECK(std::fabs(at(x0 + dx, y0 + dy, 0) - want_y) <= 2);
						CHECK(std::fabs(at(x0 + dx, y0 + dy, 1) - want_u) <= 1.6);
						CHECK(std::fabs(at(x0 + dx, y0 + dy, 2) - want_v) <= 1.6);
					}
				bool black = true; // the bars, right up to the picture
				for (size_t y = 0; y < oh; y += 2)
					for (size_t x = 0; x < ow; x++)
						if (x < x0 || x >= x0 + st.iw || y < y0 || y >= y0 + st.ih)
							black = black && at(x, y, 0) == (out_full ? 0 : 16) && at(x, y, 1) == 128 && at(x, y, 2) == 128;
				CHECK(black);
				// the edges of the picture hold the picture: the lowest line, and the first pixels of a line in the middle
				CHECK(std::fabs(at(x0 + 6, y0 + st.ih - 1, 0) - want_y) <= 3 && std::fabs(at(x0, y0 + st.ih / 2, 0) - want_y) <= 3);
				std::printf("    %-14s %-22s Y %d (%.1f) U %d (%.1f) V %d (%.1f), %zu frames\n", run.what, st.what,
					    at(x0 + st.iw / 4, y0 + st.ih / 2, 0), want_y, at(x0 + st.iw / 4, y0 + st.ih / 2, 1), want_u,
					    at(x0 + st.iw / 4, y0 + st.ih / 2, 2), want_v, recs.size());
			}
			CHECK(timeline_ok(rig->sink.since(0), frame30));
			tap_down(*rig);
		}
	}

	STEP("flipped pictures, full range, and a camera smaller than the limit (never scaled up)");
	{
		obs_source_t *cam = make_cam("cam flip", 640, 360, 30, VIDEO_FORMAT_NV12);
		Cam *c = cam_of(cam);
		c->flip = true;
		c->full_range = true;
		auto rig = make_rig(cam, ntjc::TapConfig(), 640, 360);
		sleep_ms(1500);
		video_t *v = rig->tap->video();
		CHECK_EQ(video_output_get_width(v), 640u);
		CHECK_EQ(video_output_get_height(v), 360u);
		CHECK(video_output_get_info(v)->range == VIDEO_RANGE_FULL);
		auto recs = rig->sink.since(0);
		CHECK(recs.size() >= 30);
		// the counter is read from the top blocks: only right when the picture was turned upright
		int64_t prev = -1;
		bool sane = true;
		for (auto &r : recs) {
			if (r.counter < prev || r.counter > 100000)
				sane = false;
			prev = r.counter;
		}
		CHECK(sane);
		CHECK(counters_never_go_back(recs));
	}

	STEP("a camera of 1920x1080 and a limit of 0 keeps its size; other limits are the short side and keep the shape");
	{
		obs_source_t *cam = make_cam("cam big", 1920, 1080, 30);
		ntjc::TapConfig cfg;
		cfg.limit = 0;
		auto rig = make_rig(cam, cfg, 1920, 1080);
		CHECK(rig->tap && rig->tap->video());
		if (rig->tap && rig->tap->video()) {
			CHECK_EQ(video_output_get_width(rig->tap->video()), 1920u);
			CHECK_EQ(video_output_get_height(rig->tap->video()), 1080u);
		}
		tap_down(*rig);
		obs_source_t *cam2 = make_cam("cam big2", 1920, 1080, 30);
		cfg.limit = 1000;
		auto rig2 = make_rig(cam2, cfg, 1920, 1080);
		CHECK(rig2->tap && rig2->tap->video());
		if (rig2->tap && rig2->tap->video()) {
			CHECK_EQ(video_output_get_width(rig2->tap->video()), 1778u);
			CHECK_EQ(video_output_get_height(rig2->tap->video()), 1000u);
		}
	}

	STEP("a wrapper with one active async child is tapped, and the tap follows a change of child");
	{
		obs_source_t *wrap = obs_source_create("ntj_tap_test_wrapper", "wrapper", nullptr, nullptr);
		CHECK(ntjc::FrameTap::can_tap(wrap));
		Wrapper *w = wrapper_of(wrap);
		auto rig = make_rig(wrap, ntjc::TapConfig(), 640, 360);
		CHECK(rig->tap != nullptr);
		sleep_ms(1500);
		auto a = rig->sink.fair_since(1000);
		int on_a = 0;
		for (auto &r : a)
			on_a += std::abs(r.luma_left - 100) <= 6;
		CHECK(a.size() >= 28);
		CHECK_EQ(on_a, (int)a.size());
		CHECK_EQ(filters_of(w->child[0]), 1);
		CHECK_EQ(filters_of(w->child[1]), 0);

		// a switch in progress: both children are reported, the tap stays where it is
		w->both = true;
		sleep_ms(800);
		CHECK_EQ(filters_of(w->child[0]), 1);
		CHECK_EQ(filters_of(w->child[1]), 0);
		w->both = false;

		std::vector<Rec> b;
		fair([&] {
			if (w->cur == 1) { // measured again: back to the first child
				w->cur = 0;
				sleep_ms(1500);
			}
			size_t before = rig->sink.mark();
			w->cur = 1;
			sleep_ms(1500);
			b = rig->sink.since(before);
		});
		CHECK_EQ(filters_of(w->child[0]), 0);
		CHECK_EQ(filters_of(w->child[1]), 1);
		int on_b = 0;
		for (auto &r : b)
			on_b += std::abs(r.luma_left - 140) <= 6;
		std::printf("    after the change: %zu frames, %d show the new child\n", b.size(), on_b);
		CHECK(b.size() >= 42 && b.size() <= 50);
		CHECK(on_b >= 30);
		CHECK(timeline_ok(rig->sink.since(0), frame30));

		// no child for a while: the picture is repeated and the recording goes on
		std::vector<Rec> c;
		fair([&] {
			if (w->none) { // measured again: the child is back first
				w->none = false;
				sleep_ms(1500);
			}
			size_t before = rig->sink.mark();
			w->none = true;
			sleep_ms(1500);
			c = rig->sink.since(before);
		});
		CHECK_EQ(filters_of(w->child[1]), 0);
		CHECK(c.size() >= 38 && c.size() <= 46);
		w->none = false;
		sleep_ms(1500);
		CHECK_EQ(filters_of(w->child[1]), 1);

		tap_down(*rig);
		CHECK_EQ(filters_of(w->child[0]) + filters_of(w->child[1]), 0);
		obs_source_release(wrap);
	}

	STEP("scenes are never tapped, also with one camera; the camera itself is");
	scene_step();

	STEP("a source that is saved while tapped comes back from the file without the filter");
	{
		obs_source_t *cam = make_cam("cam save", 640, 360, 30);
		auto rig = make_rig(cam, ntjc::TapConfig(), 640, 360);
		sleep_ms(500);
		obs_data_t *saved = obs_save_source(cam);
		obs_data_array_t *arr = obs_data_get_array(saved, "filters");
		size_t in_file = arr ? obs_data_array_count(arr) : 0;
		std::printf("    OBS wrote %zu filter(s) into the saved source\n", in_file);
		CHECK_EQ(in_file, 1u);
		obs_data_array_release(arr);
		obs_source_t *loaded = obs_load_source(saved);
		obs_data_release(saved);
		CHECK(loaded != nullptr);
		if (loaded) {
			CHECK_EQ(filters_of(loaded), 0);
			sleep_ms(300);
			CHECK_EQ(filters_of(loaded), 0);
			obs_source_remove(loaded);
			obs_source_release(loaded);
		}
		// "duplicate source" copies the filters too
		obs_source_t *dup = obs_source_duplicate(cam, "cam save copy", false);
		if (dup) {
			CHECK_EQ(filters_of(dup), 0);
			obs_source_remove(dup);
			obs_source_release(dup);
		}
		// the real tap is not harmed by any of that
		CHECK_EQ(filters_of(cam), 1);
		CHECK(rig->sink.fair_since(1000).size() >= 28);
	}

	STEP("the source is deleted while it is tapped: no crash, the picture is repeated, the tap ends cleanly");
	{
		std::unique_ptr<Rig> rig;
		std::vector<Rec> recs;
		fair([&] {
			rig.reset();
			obs_source_t *cam = make_cam("cam gone", 640, 360, 30);
			rig = make_rig(cam, ntjc::TapConfig(), 640, 360);
			sleep_ms(1000);
			obs_source_remove(cam);
			obs_source_release(cam); // the last reference: the source is destroyed
			rig->cam = nullptr;
			size_t m = rig->sink.mark();
			sleep_ms(2500);
			recs = rig->sink.since(m);
		});
		std::printf("    after the delete: %zu frames in 2.5 s, new pictures %zu\n", recs.size(), unique_counters(recs));
		CHECK(recs.size() >= 70 && recs.size() <= 78);
		CHECK(unique_counters(recs) <= 3);
		CHECK(timeline_ok(recs, frame30));
		tap_down(*rig); // must not crash or hang
	}

	STEP("the filter is taken off, restored away, or switched off by someone else: it comes back");
	{
		obs_source_t *cam = make_cam("cam stolen", 640, 360, 30);
		auto rig = make_rig(cam, ntjc::TapConfig(), 640, 360);
		sleep_ms(800);
		auto the_filter = [&]() {
			obs_source_t *f = nullptr;
			obs_source_enum_filters(
				cam, [](obs_source_t *, obs_source_t *flt, void *p) { *(obs_source_t **)p = flt; }, &f);
			return f;
		};
		obs_source_t *f = nullptr;
		size_t m = 0;
		std::vector<Rec> recs;
		fair([&] {
			f = the_filter();
			CHECK(f != nullptr);
			if (f) { // 1. deleted in the Filters window
				obs_source_t *keep = obs_source_get_ref(f);
				obs_source_filter_remove(cam, keep);
				obs_source_release(keep);
			}
			CHECK_EQ(filters_of(cam), 0);
			m = rig->sink.mark();
			sleep_ms(1500);
			recs = rig->sink.since(m);
		});
		CHECK_EQ(filters_of(cam), 1);
		std::printf("    after delete: %zu frames, %zu new\n", recs.size(), unique_counters(recs));
		CHECK(recs.size() >= 42 && recs.size() <= 48);
		CHECK(unique_counters(recs) >= 25);
		CHECK(timeline_ok(recs, frame30));

		// 2. undo / redo of pasted filters: the list is replaced and nobody is told
		obs_data_array_t *empty = obs_data_array_create();
		obs_source_restore_filters(cam, empty);
		obs_data_array_release(empty);
		CHECK_EQ(filters_of(cam), 0);
		m = rig->sink.mark();
		sleep_ms(1500);
		CHECK_EQ(filters_of(cam), 1);
		CHECK(unique_counters(rig->sink.since(m)) >= 25);

		// 3. the eye icon
		f = the_filter();
		if (f)
			obs_source_set_enabled(f, false);
		sleep_ms(1000);
		f = the_filter();
		CHECK(f && obs_source_enabled(f));
		m = rig->sink.mark();
		sleep_ms(1000);
		CHECK(unique_counters(rig->sink.since(m)) >= 25);

		tap_down(*rig);
		CHECK_EQ(filters_of(cam), 0);
	}

	STEP("a tap can be made again on the same source, and two taps on one source are refused or work");
	{
		obs_source_t *cam = make_cam("cam again", 640, 360, 30);
		for (int i = 0; i < 3; i++) {
			std::string e;
			auto t = ntjc::FrameTap::create(cam, ntjc::TapConfig(), e);
			CHECK(t != nullptr);
			sleep_ms(300);
			t.reset();
			CHECK_EQ(filters_of(cam), 0);
		}
		obs_source_release(cam);
	}

	STEP("the OBS source goes away while a tap lives, and the tap is destroyed after OBS's sources are cleared");
	{
		obs_source_t *cam = make_cam("cam clear", 640, 360, 30);
		auto rig = make_rig(cam, ntjc::TapConfig(), 640, 360);
		sleep_ms(500);
		obs_source_remove(cam);
		rig->cam = nullptr;
		obs_source_release(cam);
		sleep_ms(300);
		tap_down(*rig);
	}

	STEP("8 taps at once: 8 cameras of 1080p at 30 fps into 8 files of 720p at 30 fps");
	{
		std::vector<std::unique_ptr<Rig>> rigs;
		for (int i = 0; i < 8; i++) {
			obs_source_t *cam = make_cam(("eight " + std::to_string(i)).c_str(), 1920, 1080, 30);
			rigs.push_back(make_rig(cam, ntjc::TapConfig(), 1920, 1080));
		}
		sleep_ms(2000);
		std::vector<size_t> marks;
		std::vector<uint64_t> received;
		for (auto &r : rigs) {
			marks.push_back(r->sink.mark());
			received.push_back(r->tap ? r->tap->stats().received : 0);
		}
		sleep_ms(5000);
		int good = 0;
		for (size_t i = 0; i < rigs.size(); i++) {
			const uint64_t t_end = os_gettime_ns();
			auto recs = rigs[i]->sink.since(marks[i]);
			// The box of this test has 2 cores for OBS's software OpenGL, 8 cameras and 8 workers, so
			// the pictures themselves may be thinned out; the file must still be whole: frame follows frame, and the
			// file keeps step with the clock (10 frames, as before). Not the number of frames in the window: a worker that
			// is late at the start of the window and catches up in it gives more than 160 on a machine that is full.
			// New pictures: 60 of the 150, or two in three of those that OBS handed to the tap when these are fewer than 90.
			// (With one processor OBS hands over about 50 in 5 s. They come unevenly, and of two pictures for the same thirtieth
			// of a second the file takes one: 39 of 52 were measured, with none dropped by the tap.)
			const uint64_t got = rigs[i]->tap->stats().received - received[i];
			const double drift = drift_frames(recs, frame30);
			const double behind_ms = recs.empty() ? 1e9 : (double)(int64_t)(t_end - recs.back().ts) / 1e6;
			bool ok = std::fabs(drift) <= 10 && behind_ms <= 1000 && got >= 20 &&
				  unique_counters(recs) >= std::min<double>(60, (double)got * 2 / 3) && timeline_ok(recs, frame30) &&
				  counters_never_go_back(recs);
			good += ok;
			if (!ok)
				std::printf("    tap %zu not ok: frames %zu, new %zu, timeline %d, monotonic %d, drift %.1f frames, %.0f ms behind, "
					    "OBS handed over %llu\n", i, recs.size(), unique_counters(recs), (int)timeline_ok(recs, frame30),
					    (int)counters_never_go_back(recs), drift, behind_ms, (unsigned long long)got);
			ntjc::TapTiming t = ntjc::tap_timing(*rigs[i]->tap);
			std::printf("    tap %zu: %zu frames, %zu new, dropped %llu, video thread %.0f us (cpu %.0f), worker %.2f ms (cpu %.2f)\n", i,
				    recs.size(), unique_counters(recs), (unsigned long long)rigs[i]->tap->stats().dropped,
				    t.calls_used ? t.callback_used_ns / 1e3 / t.calls_used : 0.0,
				    t.calls_used ? t.callback_cpu_ns / 1e3 / t.calls_used : 0.0,
				    t.jobs ? t.job_ns / 1e6 / t.jobs : 0.0, t.jobs ? t.job_cpu_ns / 1e6 / t.jobs : 0.0);
		}
		CHECK_EQ(good, 8);
		rigs.clear();
	}

	if (bench_mode) {
		STEP("bench: cost of one picture, and 8 taps next to a stream");
		std::printf("    cpu: %s\n", bench::cpu_name().c_str());
		std::string e;
		auto stream = bench::MainStream::start("veryfast", 6000, e);
		if (!stream) {
			std::printf("    no stream: %s\n", e.c_str());
		} else {
			bench::Usage base = bench::measure(8);
			std::printf("    stream only:             cpu %.2f  lagged %u  skipped %u / %u\n", base.cpu, base.lagged,
				    base.skipped, base.total);
			std::vector<std::unique_ptr<Rig>> rigs;
			for (int i = 0; i < 8; i++) {
				obs_source_t *cam = make_cam(("b " + std::to_string(i)).c_str(), 1920, 1080, 30);
				rigs.push_back(std::make_unique<Rig>());
				rigs.back()->cam = cam;
			}
			bench::Usage cams = bench::measure(8);
			std::printf("    + 8 cameras, no taps:    cpu %.2f  lagged %u  skipped %u / %u\n", cams.cpu, cams.lagged,
				    cams.skipped, cams.total);
			for (auto &r : rigs) {
				std::string e2;
				r->tap = ntjc::FrameTap::create(r->cam, ntjc::TapConfig(), e2);
				r->wait_video();
				if (r->tap && r->tap->video())
					r->sink.attach(r->tap->video(), 1920, 1080);
			}
			bench::Usage taps = bench::measure(8);
			std::printf("    + 8 taps (1080p->720p):  cpu %.2f  lagged %u  skipped %u / %u  (taps cost %.2f cores)\n",
				    taps.cpu, taps.lagged, taps.skipped, taps.total, taps.cpu - cams.cpu);
			rigs.clear();
		}
	}

shutdown:
	step("shut OBS down");
	g_watch.reset();
	bench::stop_obs();
}

} // namespace
