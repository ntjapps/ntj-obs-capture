// Everything that needs no libobs: file names, sizes, encoder settings, texts, the guard.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace ntjc {

constexpr size_t kMaxItems = 8;
constexpr uint64_t kDiskReserve = 2ULL * 1024 * 1024 * 1024;

// A name of a source becomes a file name. Names are untrusted: no path, no characters or names that
// Windows forbids, no dots or spaces at the end, not too long. Never empty.
std::string safe_file_stem(const std::string &name);
// Same stems become "name", "name (2)", ... Compared without regard to case, as Windows does.
std::vector<std::string> unique_stems(const std::vector<std::string> &stems);

struct Size {
	uint32_t w = 0, h = 0;
	bool ok() const { return w && h; }
	bool operator==(const Size &o) const { return w == o.w && h == o.h; }
};
// Size of the file: never larger than the source, the short side at most `limit` (0 = the size of the
// source), the long side at most 16:9 of it (limit * 16 / 9), both even, the shape of the source kept. So 1920x1080 and
// 1080x1920 give 1280x720 and 720x1280 (the same cost), 1440x1080 gives 960x720, 2560x1080 gives 1280x540: no file has more
// pixels than 16:9 at the limit. Not ok when the source is too small or large.
Size fit_size(uint32_t w, uint32_t h, uint32_t limit);
// The same rule without the gate on the size of the source (w and h at least 2; at least 2 x 2 comes out). For the camera tap,
// which has to take every picture a camera sends.
Size fit_size_any(uint32_t w, uint32_t h, uint32_t limit);

struct Rate {
	uint32_t num = 30, den = 1;
	uint32_t divisor = 1; // of OBS's own rate
};
// 30 or 60 wanted; never faster than OBS itself.
Rate record_rate(uint32_t main_num, uint32_t main_den, uint32_t wanted_fps);

enum class Codec { H264, HEVC };
enum class Quality { Small, Normal, High };
Codec codec_from(const std::string &s);
Quality quality_from(const std::string &s);

struct Setting {
	enum Type { Str, Int, Bool } type = Int;
	std::string key, s;
	int64_t i = 0;
	bool b = false;
};
struct EncoderSpec {
	std::string id;
	std::vector<Setting> settings;
	bool texture = false; // takes pictures from the GPU
};
// obs_x264: ultrafast, constant quality, no B-frames, a key frame every 2 s, one thread.
EncoderSpec software_spec(Quality q);
// Hardware encoders in the order Quick Sync, NVENC, AMF. For pictures in RAM (the direct path) the ids that
// take RAM; for pictures on the GPU (a canvas) the texture ids. Quick Sync is first because it sits in the
// processor and costs nothing on a PC that has no graphics card.
std::vector<std::string> hardware_ids(Codec c, bool ram_frames);
// Cheap settings for one of them; an empty id for one that is not known.
EncoderSpec hardware_spec(const std::string &id, Quality q);
// What an item may use, first choice first. `registered` says whether OBS has an encoder with that id. The
// software encoder is last (H.264 only). "software_only" leaves just that one. H.265 is followed by the whole H.264
// chain, so that an H.265 encoder that does not start (or is not there) still gives a file.
struct Chain {
	std::vector<EncoderSpec> specs;
	std::string note;
};
Chain encoder_chain(Codec c, Quality q, bool software_only, bool ram_frames,
		    const std::function<bool(const std::string &)> &registered);
inline const char *kAudioEncoderId = "ffmpeg_aac";

enum class DiskState { Ok, Low, Stop };
DiskState disk_state(uint64_t free_bytes, uint64_t reserve = kDiskReserve);

enum class ItemState { Waiting, Recording, Ended, Failed };
std::string format_bytes(uint64_t bytes);
std::string state_text(ItemState s, uint64_t bytes, const std::string &reason);

// The folder OBS records into: "Simple" or "Advanced" output mode.
std::string recording_dir(const std::string &mode, const std::string &simple_path, const std::string &adv_path);
std::string session_folder_name(int year, int month, int day, int hour, int minute, int second);
std::string join_path(const std::string &dir, const std::string &name);

// The "Size" choice of the settings: "720" and "1080" as numbers, "0" for the size of the source. Only an empty or
// non-numeric text gives the default of 720.
uint32_t parse_limit(const std::string &text);

// Puts the stream first. One call per second while recording.
class Guard {
public:
	enum class Action { None, Half, End, Full, GiveUp };
	enum class Load { Ok, Bad, Heavy };
	struct Params {
		int frames_per_second_bad = 3; // lagged plus skipped frames in a second (above what OBS lagged before) that count as lagging
		int heavy_percent = 20;        // this share of the frames lost in a second is a heavy second
		int seconds_to_half = 2;       // score (bad second +1, good second -1) before the pictures are updated every second frame
		int seconds_to_end = 5;        // the same with half rate on, before the last file ends
		int seconds_to_end_alone = 3;  // the same when nothing can go at half rate
		int heavy_seconds_to_end = 2;  // heavy seconds in a row (after half rate) before a file ends, also the pause to the next one
		int seconds_to_full = 30;      // good seconds in a row before full rate again
		int relapse_seconds = 300;     // lagging again within this time of full rate: stay at half rate for good
		int give_up_after_ends = 4;    // files ended with not one good second in between: say so and stop ending files
	};
	// The lag that OBS had on its own is only allowed up to this many frames per second. The figure is an average since OBS
	// started, so it also holds the stutter while OBS loaded and the lag of earlier recordings; without a cap a rough start
	// would blind the guard for the rest of the day (a base of 5 would let 12 lost frames a second pass).
	static constexpr double kMaxBase = 2.0;
	Guard() {}
	explicit Guard(const Params &p) : p_(p) {}
	// What one second was like. `base_per_second` is the lag OBS had on its own before the recording (lagged frames
	// per second; negative: not known, which is treated like the largest allowance), `fps` the frame rate of OBS.
	Load classify(uint32_t lagged_delta, uint32_t skipped_delta, double base_per_second = 0, double fps = 60) const;
	// can_half: some item can update its picture at half rate. can_end: OBS streams; without a stream nothing is ended.
	Action update(Load load, bool can_half, bool can_end = true);
	void set_give_up_after(int ends) { p_.give_up_after_ends = ends < 1 ? 1 : ends; }
	bool half() const { return half_; }
	bool sticky() const { return sticky_; } // half rate stays until the session ends

private:
	Params p_;
	int bad_ = 0, good_ = 0, heavy_run_ = 0, ends_in_row_ = 0;
	int since_full_ = 0;
	bool half_ = false, full_seen_ = false, sticky_ = false, gave_up_ = false;
};

// Pictures that an encoder had no room for. x264 that cannot keep up makes the file repeat the old picture instead; OBS and
// the stream notice nothing. One call per second for each file with the pictures lost and the pictures due in that second.
// A second is lossy when 5 percent or more were lost; three net lossy seconds make the file "losing", and it stays so until
// the seconds are good again. The totals since the start of the file are kept for the end message.
class LossWatch {
public:
	static constexpr double kLossyPercent = 5.0;
	static constexpr uint64_t kMinSlots = 10; // fewer pictures than this in a second say nothing
	static constexpr int kSecondsToFlag = 3;
	static constexpr int kScoreCap = 10;      // after a long bad phase the flag clears about this many good seconds later
	// True when the file has just become "losing".
	bool update(uint64_t lost_delta, uint64_t slots_delta);
	bool losing() const { return losing_; }
	bool ever() const { return ever_; }
	uint64_t lost() const { return lost_; }
	uint64_t slots() const { return slots_; }
	double percent() const { return slots_ ? 100.0 * (double)lost_ / (double)slots_ : 0.0; }

private:
	uint64_t lost_ = 0, slots_ = 0;
	int score_ = 0;
	bool losing_ = false, ever_ = false;
};

// What one second of a file lost, measured against the clock and not against what the encoder got through (an encoder that
// falls behind gets through fewer and fewer pictures, which would make the worst overload look like "nothing was due").
// Fed once a second with the clock, the counters of the file's video_t (`total`: slots handled, `skipped`: slots that the
// encoder had no room for) and `extra`, a counter of pictures lost somewhere else that never reach the video_t: the tap's
// replaced pictures for a camera, OBS's lagged frames for a canvas (a canvas is drawn by the thread that lags, and OBS
// writes the old picture again). Lost in a second = max(skipped, growth of the backlog) + extra, where the backlog is the
// pictures due by the clock that the video_t has not handled yet (a small slack is allowed, the phase of the two clocks).
class LossMeter {
public:
	static constexpr double kSlackFrames = 2.0;
	struct Second {
		bool valid = false; // false on the first look, and when a counter went back (it is read again from here)
		uint64_t lost = 0, due = 0;
	};
	Second update(uint64_t now_ns, uint64_t total, uint64_t skipped, uint64_t extra, double fps);

private:
	bool primed_ = false;
	uint64_t t0_ = 0, total0_ = 0, skipped_ = 0, extra_ = 0, total_ = 0, due_ = 0;
	double deficit_ = 0;
};

// Which texts wait while OBS streams. A text that says that a camera file is not being written at all (a start that failed)
// is never held: the owner must see it while he can still do something. What is lost later (a file that ended, lost
// pictures, the guard) is held, because a box over a live program can take the keyboard.
enum class Msg {
	NothingRecorded, // a start that was refused or failed, no restart after a scene collection change, missing sources
	FileNotStarted,  // one file could not be started, or its source sends no picture
	FileLost,        // a file ended or was cut short
	LostPictures,
	Guard,           // the stream guard ended a file, or gave up
	DiskFull,
	CameraQuiet,     // a camera stopped sending, its file goes on
	SoundOverflow,
};
inline bool hold_on_air(Msg m)
{
	return m != Msg::NothingRecorded && m != Msg::FileNotStarted;
}

// Whether the lost pictures of a measurement make a row of the CPU table "does not fit".
constexpr double kDoesNotFitPercent = 5.0;
inline bool does_not_fit(uint64_t lost, uint64_t slots)
{
	return slots > 0 && (double)lost * 100.0 > kDoesNotFitPercent * (double)slots;
}

// Windows shows one message box at a time. A text that arrives while a box is open waits and goes into the next box with
// the others, instead of being thrown away. A text that is marked "hold" is only shown when OBS does not stream (a box over
// a live program can take the keyboard); it waits until then. Not thread safe: the caller locks.
class BoxQueue {
public:
	void add(const std::string &text, bool hold);
	// The text of the box to open now, or "" (a box is open, nothing waits, or what waits is held). Marks a box as open.
	std::string take(bool on_air);
	// Everything that waits, held or not, and nothing waits afterwards (OBS closes: the texts are kept for the next start).
	std::string drain();
	// The open box was closed.
	void closed() { open_ = false; }
	bool open() const { return open_; }
	size_t waiting() const { return waiting_.size(); }

private:
	struct Entry {
		std::string text;
		bool hold;
	};
	std::vector<Entry> waiting_;
	bool open_ = false;
};

// One message for all the ticked sources that are not in this scene collection (one box, not one for each).
std::string missing_message(const std::vector<std::string> &names);

} // namespace ntjc
