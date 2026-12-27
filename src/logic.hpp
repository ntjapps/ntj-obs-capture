// Everything that needs no libobs: file names, sizes, encoder settings, texts, the guard.
#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "dock/ntj_panel_api.h"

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
// The size of a camera picture inside a file of the size `out`, centred, with bars when the shape is another. A
// difference that is only the rounding of the file to even numbers (1366x768 in 1280x720: 2 pixels) makes no bar: the picture
// is stretched by it, so that no black line shows at one edge.
Size fit_inside(uint32_t w, uint32_t h, Size out);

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
	// A file was just ended for another reason: what lagged until now does not count for the next end.
	void relieve() { bad_ = heavy_run_ = 0; }
	bool half() const { return half_; }
	bool sticky() const { return sticky_; } // half rate stays until the session ends

private:
	Params p_;
	int bad_ = 0, good_ = 0, heavy_run_ = 0, ends_in_row_ = 0;
	int since_full_ = 0;
	bool half_ = false, full_seen_ = false, sticky_ = false, gave_up_ = false;
};

// Frames that found no room in the encoders of the live streams (OBS's own and those of other plugins), read once a second. The
// key names the video that a stream's encoder reads. Only a video that was there at the last look counts: the figure of a new one
// is from before we looked. A figure that went back was reset and counts from zero.
using SkippedOf = std::map<const void *, uint32_t>;
uint32_t skipped_since(const SkippedOf &last, const SkippedOf &now);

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

// The multiview gives way when the files lose pictures, also when nothing streams: it is on by default, and a PC without a
// graphics card can be too slow to draw it beside the others. First it is redrawn half as often; when another file still loses
// pictures, it is ended. That takes some seconds of the OTHER files, so that neither a short stutter nor pictures that only the
// multiview loses cost the rest of it.
class GiveWay {
public:
	static constexpr int kBadSecondsToEnd = 5;   // at half rate, and a good second takes one off
	static constexpr int kHeavySecondsToEnd = 3; // in a row
	// Once a second while the multiview records: the largest share of pictures (percent) that a file lost in that second, of
	// all files and of those beside the multiview. Returns Half, Full, End or None.
	Guard::Action update(double worst, double others);
	bool half() const { return rate_.half(); }

private:
	Guard rate_; // only for the half rate
	int bad_ = 0, heavy_run_ = 0;
};
Guard::Load loss_load(double percent); // what a second is like in which this share of a file's pictures was lost

// Pictures of a canvas file for which OBS drew nothing new, because its thread lagged. Told at every draw of the canvas with OBS's
// frame counter, which moves on by more than one after a lag. Not the lagged frames themselves: a file of 30 pictures from an OBS
// at 60 takes every second frame, so OBS can lag every second frame and the file still has all its pictures.
class LateDraws {
public:
	void drawn(uint64_t obs_frame, uint32_t divisor)
	{
		const uint64_t picture = obs_frame / (divisor ? divisor : 1);
		if (have_ && picture > last_ + 1)
			late_ += picture - last_ - 1;
		have_ = true;
		last_ = picture;
	}
	uint64_t late() const { return late_; }

private:
	bool have_ = false;
	uint64_t last_ = 0, late_ = 0;
};

// What a second of a file lost. Two kinds of files, two ways to know it, and each picture is counted once.
//
// A camera file (update_camera): the tap knows it exactly. It counts the camera's pictures that the file needed (`used`, on
// OBS's video thread, so an encoder that falls behind does not make this number smaller) and the ones of them that are not in
// the file (`lost`), at the moment they are lost. The counters of the video_t are not used here: they count the repeats that
// find no room as well, which cost no picture, and they count a loss again, seconds later, when the encoder gets through it.
//
// A canvas file (update_canvas): OBS writes the pictures, so only the counters of the video_t are there (`total`: slots
// handled, `skipped`: slots that found no room, counted when the encoder gets to them) and `late`, the pictures of the file
// that OBS's drawing thread drew no new picture for because it lagged (LateDraws). The pictures due come from the clock and not
// from what the encoder got through (the worst overload would look like "nothing was due"). A backlog (due and not handled yet)
// that is longer than the queue of the video_t holds slots that found no room and will be counted as skipped later: it is
// counted now, and not again then. A backlog that fits into the queue is only late, not lost.
// The video_t runs at the rate of OBS (`fps`), the file takes every `divisor`-th slot. Slots without room are counted as one
// picture for each `divisor` of them; that is a little too many when the encoder is just barely too slow (a single slot without
// room between two others costs a file of half the rate no picture).
class LossMeter {
public:
	static constexpr double kQueueFrames = 6.0 + 2.0; // cache_size of the video_t of a canvas (obs.c of libobs), and the phase of the clocks
	static constexpr uint64_t kMinPictures = 10;      // LossWatch::kMinSlots: a slow camera is looked at over several seconds
	struct Second {
		bool valid = false; // false on the first look, when a counter went back (it is read again from here), and too few pictures
		uint64_t lost = 0, due = 0;
	};
	// The counters when the file starts. Without it the first look only notes them, and what it lost before that is not counted.
	void start_camera(uint64_t used, uint64_t lost);
	void start_canvas(uint64_t now_ns, uint64_t total, uint64_t skipped, uint64_t late);
	// A canvas file whose first picture came after start_canvas: the pictures due are counted from its time.
	void start_at(uint64_t first_picture_ns);
	// `last`: the file stops, so a few pictures that are not enough for a look of their own are counted too.
	Second update_camera(uint64_t used, uint64_t lost, bool last = false);
	Second update_canvas(uint64_t now_ns, uint64_t total, uint64_t skipped, uint64_t late, double fps, uint32_t divisor);

private:
	bool primed_ = false;
	uint64_t used_ = 0, lost_ = 0; // camera
	uint64_t t0_ = 0, total0_ = 0, skipped0_ = 0, late0_ = 0, total_ = 0, skipped_ = 0, late_ = 0, due_ = 0; // canvas
	double late_seen_ = 0;   // late pictures up to the last look at which the backlog fitted into the queue
	double counted_ = 0;     // lost since the first look, as far as it was reported
};

// Why pictures are lost, for the status and the messages.
inline const char *loss_cause(bool cannot_convert)
{
	return cannot_convert ? "OBS cannot convert the pictures of this camera" : "the processor is too slow";
}

// What to untick when the PC is too slow. The multiview goes first: OBS has to draw every scene once more for it.
// `multiview`: it is one of the files; `others`: there are other files too.
inline const char *what_to_untick(bool multiview, bool others)
{
	return !multiview ? "untick some cameras" : others ? "untick 'Record the multiview' first, then some cameras" : "untick 'Record the multiview'";
}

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

// What the side panel needs to know of one file.
struct PanelItem {
	std::string name, reason, encoder, silent_since; // encoder: only while it records
	std::string codec; // of that encoder, as OBS names it; only while it records
	ItemState state = ItemState::Waiting;
	bool silent = false, losing = false, ever_lost = false, cannot_convert = false;
	double percent = 0;                      // of the pictures of the file that were lost
	uint64_t lost = 0, slots = 0, bytes = 0; // pictures lost and due, size of the file
};
// What the side panel needs to know of the recorder. No folder and no path.
struct PanelFacts {
	bool active = false;    // files are recorded and not being stopped
	bool preparing = false; // ... and their folder is not made yet
	bool stuck = false;     // a file is not finished although its time is over: the disk does not answer
	int finishing = 0;      // stopped recordings whose files are not closed yet
	uint64_t session = 0;   // tells one recording from the next
	double seconds = 0;     // since that recording began
	int64_t free_bytes = -1; // on the disk of the files; -1: not looked yet
	bool save_failed = false; // the settings cannot be written
	std::string note;         // what the recording has to say about itself (a missing source, another codec)
	std::string message;      // why the last recording ended early, or did not start
	std::vector<PanelItem> items; // of the recording that runs, else of the one whose files are being finished
};

// How long the free disk space lasts, from the growth of the files over the last 10 to 60 seconds. One call for each
// look at the files.
class DiskTime {
public:
	// Seconds until only kDiskReserve is free, where the plugin ends the recording; -1 while it cannot be told.
	double update(uint64_t session, double seconds, uint64_t bytes, int64_t free_bytes);

private:
	std::deque<std::pair<double, uint64_t>> samples_; // seconds since the start, bytes of all files
	uint64_t session_ = 0;
};
constexpr double kDiskWarnSeconds = 30 * 60, kDiskBadSeconds = 10 * 60;

// What the side panel shows.
ntj_panel_state panel_state(const PanelFacts &facts, DiskTime &disk);

} // namespace ntjc
