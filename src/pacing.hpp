// Constant frame rate from the timestamps of a camera. No libobs, so the unit tests run without OBS.
//
// The output has slots at a fixed rate. The first picture decides where they start. Every
// picture falls into the slot window that its own time lies in; a window takes one picture
// (or one pair of windows in half-rate mode), so a 60 fps camera into a 30 fps file loses
// every second picture and a 25 fps camera into 30 fps repeats one in five. The same
// functions say when the last picture must be repeated because the camera is silent.
//
// Times are nanoseconds on one clock (os_gettime_ns in the plugin). The timestamp of the
// camera may be on another clock; it is mapped to the local clock with a lower envelope, so
// the delay of OBS (it hands the pictures over once per video frame) does not add jitter.
#pragma once

#include <cstdint>

namespace ntjc {

class Pacer {
public:
	struct Slots {
		uint32_t count = 0;        // how many output frames this covers; 0 = not needed
		uint64_t timestamp_ns = 0; // start of the first of them
	};

	// `jitter_ns` is how late a picture may arrive after its own time (one video frame of OBS).
	Pacer(uint32_t fps_num, uint32_t fps_den, uint64_t jitter_ns = 0);

	// 1 = every slot gets its own picture, 2 = a picture covers two slots (half rate).
	void set_unit(uint32_t unit);

	// A picture of the camera has arrived. Call it BEFORE copying anything: count 0 means
	// that the picture is not needed. Otherwise the slots are used up for good, so a picture
	// that is lost afterwards still keeps the timeline.
	Slots picture(uint64_t ts_ns, uint64_t now_ns);

	// The camera is silent: the slots that are overdue at `now_ns`, to be filled with the
	// last picture. count 0 = nothing is due. At most 2 seconds worth per call.
	Slots repeat(uint64_t now_ns);

	// When the next call of repeat() will find a slot due; 0 before the first picture.
	uint64_t next_due_ns() const;

	// The camera changed (another source, timestamps from another clock). The timeline goes on.
	void rebase() { clock_valid_ = false; }

	bool started() const { return started_; }
	uint64_t slot_ns() const { return slot_ns_; }
	uint64_t next_slot() const { return next_; } // first slot that has no picture yet
	uint64_t slot_time(uint64_t slot) const;

private:
	int64_t window(int64_t local) const; // slot index at a local time, rounded down to the unit
	uint64_t slots_in(uint64_t ns) const;

	uint32_t num_, den_;
	uint64_t slot_ns_;
	uint64_t jitter_ns_;
	uint32_t unit_ = 1;

	bool started_ = false;
	int64_t t0_ = 0;         // start of slot 0
	uint64_t next_ = 0;      // first slot that has no picture yet
	int64_t last_window_ = -1; // window of the last accepted picture
	int64_t last_used_ = 0;    // local time of the last accepted picture

	bool clock_valid_ = false;
	int64_t offset_ = 0; // local time = camera time + offset
	uint64_t last_ts_ = 0;
};

} // namespace ntjc
