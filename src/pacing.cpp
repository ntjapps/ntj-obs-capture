#include "pacing.hpp"

#include <algorithm>

namespace ntjc {

namespace {
constexpr uint64_t kSec = 1000000000ULL;
constexpr uint64_t kMaxStepNs = 2 * kSec;    // a bigger jump of the camera clock starts the mapping again
constexpr uint64_t kBackSlackNs = kSec / 2;  // a picture a little older than the last one is a duplicate
constexpr uint64_t kStaleNs = kSec / 4;      // a picture this much older than "now" cannot be right
constexpr uint64_t kRemapNs = kSec / 10;     // pictures kept coming, none was used for this long (plus the window): the delay rose
constexpr uint32_t kMaxSlotsPerCall = 1u << 20;
} // namespace

Pacer::Pacer(uint32_t fps_num, uint32_t fps_den, uint64_t jitter_ns)
	: num_(fps_num ? fps_num : 30), den_(fps_den ? fps_den : 1), jitter_ns_(jitter_ns)
{
	slot_ns_ = (uint64_t)den_ * kSec / num_;
}

void Pacer::set_unit(uint32_t unit)
{
	unit_ = unit < 1 ? 1 : (unit > 2 ? 2 : unit);
}

uint64_t Pacer::slots_in(uint64_t ns) const
{
	// floor(ns * num / (den * 1e9)) without overflow: the floors can be nested.
	uint64_t sec = ns / kSec, rem = ns % kSec;
	return (sec * num_ + rem * num_ / kSec) / den_;
}

uint64_t Pacer::slot_time(uint64_t slot) const
{
	uint64_t whole = slot / num_, part = slot % num_;
	int64_t t = t0_ + (int64_t)(whole * den_ * kSec + part * den_ * kSec / num_);
	return t < 0 ? 0 : (uint64_t)t;
}

int64_t Pacer::window(int64_t local) const
{
	int64_t dt = local - t0_;
	int64_t slot = dt >= 0 ? (int64_t)slots_in((uint64_t)dt) : -(int64_t)slots_in((uint64_t)(-dt)) - 1;
	int64_t u = unit_;
	int64_t r = slot % u;
	if (r < 0)
		r += u;
	return slot - r;
}

Pacer::Slots Pacer::picture(uint64_t ts, uint64_t now)
{
	Slots none;
	int64_t n = (int64_t)now;

	if (!clock_valid_) {
		offset_ = n - (int64_t)ts;
		clock_valid_ = true;
	} else if (ts == last_ts_) {
		return none; // the same picture again (a deinterlacer hands over the previous one too)
	} else if (ts < last_ts_) {
		if (last_ts_ - ts < kBackSlackNs)
			return none; // out of order
		offset_ = n - (int64_t)ts; // the clock of the camera started again
	} else if (ts - last_ts_ > kMaxStepNs) {
		offset_ = n - (int64_t)ts;
	} else {
		int64_t cand = n - (int64_t)ts;
		if (cand < offset_)
			offset_ = cand; // the least delay seen is the true one
		else
			offset_ += (cand - offset_) >> 8; // follows a camera whose clock runs a little slow
	}
	last_ts_ = ts;

	int64_t local = (int64_t)ts + offset_;
	if (local > n || n - local > (int64_t)kStaleNs) {
		offset_ = n - (int64_t)ts;
		local = n;
	}

	if (!started_) {
		started_ = true;
		t0_ = local - (int64_t)(slot_ns_ / 4); // the picture sits a quarter into its window
		next_ = 0;
		last_window_ = -1;
		last_used_ = n;
	}

	int64_t p = window(local);
	auto rejected = [&] {
		return p <= last_window_ ||                      // this window has its picture already
		       (int64_t)next_ - p > (int64_t)unit_;      // the output is already ahead of this picture
	};
	if (rejected() && n - last_used_ > (int64_t)(kRemapNs + (uint64_t)unit_ * slot_ns_)) {
		// Pictures keep arriving but none was used for a while, although the camera is fine: its pictures come later than
		// before (a buffered source that hiccupped, a network or decoder delay that rose). The mapping only creeps up by
		// 1/256 of the difference per picture, so it is set again at once. A delay that goes away is taken at once as well.
		offset_ = n - (int64_t)ts;
		local = n;
		p = window(local);
	}
	if (rejected())
		return none;
	last_used_ = n;

	uint64_t hole = (int64_t)next_ < p ? (uint64_t)p - next_ : 0;
	uint64_t count = std::min<uint64_t>(hole + unit_, kMaxSlotsPerCall);

	Slots s;
	s.count = (uint32_t)count;
	s.timestamp_ns = slot_time(next_);
	if (last_window_ >= 0 && p > last_window_ + (int64_t)unit_)
		s.missed = (uint32_t)std::min<int64_t>((p - last_window_) / (int64_t)unit_ - 1, kMaxSlotsPerCall);
	next_ += count;
	last_window_ = p;
	return s;
}

uint64_t Pacer::next_due_ns() const
{
	if (!started_)
		return 0;
	return slot_time(next_) + (uint64_t)unit_ * slot_ns_ + jitter_ns_;
}

Pacer::Slots Pacer::repeat(uint64_t now)
{
	Slots none;
	uint64_t due = next_due_ns();
	if (!due || now < due)
		return none;

	uint64_t over = now - due;
	uint64_t count = std::min<uint64_t>(slots_in(over) + 1, 2 * (uint64_t)num_ / den_ + 1);
	Slots s;
	s.count = (uint32_t)count;
	s.timestamp_ns = slot_time(next_);
	next_ += count;
	return s;
}

void HandoverLoss::reset()
{
	have_ = have_taken_ = false;
	cur_ = prev_ = 0;
}

void HandoverLoss::received(uint64_t ts, uint64_t lagged, uint32_t behind)
{
	if (have_ && (ts < ts_ || ts - ts_ > kMaxStepNs || lagged < lagged_)) // the clock of the camera, or OBS's counter, started again
		reset();
	if (!have_) {
		have_ = true;
		ts_ = bucket_ = ts;
		lagged_ = lagged;
		return;
	}
	const uint64_t step = ts - ts_;
	if (!step) // the same picture again
		return;
	if (lagged == lagged_ && !behind && ts - bucket_ >= kSec) {
		prev_ = cur_;
		cur_ = 0;
		bucket_ = ts;
	}
	if (!cur_ || step < cur_)
		cur_ = step;
	ts_ = ts;
	lagged_ = lagged;
}

uint32_t HandoverLoss::taken(uint64_t ts, uint64_t lagged, uint32_t behind, uint32_t missed, uint32_t unit)
{
	uint64_t lost = 0;
	const uint64_t usual = cur_ && prev_ ? std::min(cur_, prev_) : std::max(cur_, prev_);
	const uint64_t late_frames = lagged >= taken_lagged_ ? lagged - taken_lagged_ + behind : 0;
	if (have_taken_ && ts > taken_ts_ && late_frames && usual) {
		const uint64_t came_not = (ts - taken_ts_ + usual / 2) / usual;
		const uint64_t window = slot_ns_ * std::max<uint32_t>(unit, 1);
		const uint64_t late = (late_frames * obs_frame_ns_ + window - 1) / window;
		lost = std::min<uint64_t>({missed, came_not ? came_not - 1 : 0, late});
	}
	have_taken_ = true;
	taken_ts_ = ts;
	taken_lagged_ = lagged;
	return (uint32_t)lost;
}

} // namespace ntjc
