// The own sound of a source on a fixed time line. No libobs, so the unit tests run without OBS.
//
// The source delivers sound when it likes, with the time (on the clock of the plugin) at which each block began. The
// audio_t that feeds the AAC encoder asks for 1024 frames at a steady pace, and the encoder uses only the first time
// stamp and then counts samples. So every call to pull() is a slot of the time line: the slot k is at t0 + k * 1024
// frames, and it gets exactly the samples whose time lies in it, with silence where there are none. Samples that come
// too late for their slot are dropped, never played later: a late sample played in the wrong slot would move the whole
// track behind the picture for good.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace ntjc {

class SoundWindow {
public:
	static constexpr size_t kMaxChannels = 8;

	SoundWindow(uint32_t rate, uint32_t channels, size_t cap_frames)
		: rate_(rate), channels_(channels > kMaxChannels ? kMaxChannels : channels), cap_(cap_frames)
	{
		for (uint32_t c = 0; c < channels_; c++)
			buf_[c].assign(cap_, 0.0f);
	}

	uint64_t frames_to_ns(uint64_t f) const { return f * 1000000000ULL / rate_; }
	uint64_t ns_to_frames(uint64_t ns) const { return ns * rate_ / 1000000000ULL; }
	size_t fill() const { return fill_; }
	uint64_t head_ns() const { return head_ts_; }

	// A block of `frames` that began at start_ns. `silent` stores zeros (a muted source). A gap of more than 30 ms to
	// the end of what is stored is filled with silence, an overlap of more than 30 ms is skipped; smaller jumps are
	// timing noise.
	void push(const float *const *planes, size_t frames, uint64_t start_ns, bool silent)
	{
		size_t skip = 0;
		if (fill_ == 0) {
			head_ts_ = start_ns;
		} else {
			int64_t tail = (int64_t)(head_ts_ + frames_to_ns(fill_));
			int64_t gap = (int64_t)start_ns - tail;
			const int64_t tol = 30000000;
			if (gap > tol) {
				size_t pad = (size_t)(gap * (int64_t)rate_ / 1000000000LL);
				put(nullptr, 0, std::min<size_t>(pad, cap_ / 2), true);
			} else if (gap < -tol) {
				skip = std::min<size_t>((size_t)(-gap * (int64_t)rate_ / 1000000000LL), frames);
			}
		}
		if (skip >= frames)
			return;
		put(planes, skip, frames - skip, silent);
	}

	// The slot that begins at slot_ns: writes `chunk` frames to out[c][0..chunk) (zeros where there is no sound).
	// Returns how many of them are real sound.
	size_t pull(float *const *out, size_t chunk, uint64_t slot_ns)
	{
		if (fill_ && head_ts_ < slot_ns)
			drop_front(std::min<size_t>(fill_, (size_t)ns_to_frames(slot_ns - head_ts_))); // too late for its slot
		size_t lead = chunk;
		if (fill_)
			lead = head_ts_ > slot_ns ? std::min<size_t>(chunk, (size_t)ns_to_frames(head_ts_ - slot_ns)) : 0;
		size_t n = std::min(fill_, chunk - lead);
		for (uint32_t c = 0; c < channels_; c++) {
			std::fill(out[c], out[c] + lead, 0.0f);
			for (size_t i = 0; i < n; i++)
				out[c][lead + i] = buf_[c][at(i)];
			std::fill(out[c] + lead + n, out[c] + chunk, 0.0f);
		}
		drop_front(n);
		return n;
	}

private:
	size_t at(size_t i) const { return (rd_ + i) % cap_; }

	void drop_front(size_t n)
	{
		n = std::min(n, fill_);
		rd_ = (rd_ + n) % cap_;
		fill_ -= n;
		head_ts_ += frames_to_ns(n);
	}

	void put(const float *const *planes, size_t offset, size_t n, bool silent)
	{
		for (size_t i = 0; i < n; i++) {
			if (fill_ == cap_)
				drop_front(1024);
			size_t pos = at(fill_);
			for (uint32_t c = 0; c < channels_; c++)
				buf_[c][pos] = silent || !planes ? 0.0f : planes[c][offset + i];
			fill_++;
		}
	}

	uint32_t rate_, channels_;
	size_t cap_;
	std::vector<float> buf_[kMaxChannels];
	size_t rd_ = 0, fill_ = 0;
	uint64_t head_ts_ = 0;
};

} // namespace ntjc
