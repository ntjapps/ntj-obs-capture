// Takes the pictures of a camera in RAM, before OBS uploads them to the graphics card.
//
// How it works, and what was checked in libobs (obs-source.c) for it:
//
// * The tap is a hidden async video filter. OBS calls its filter_video from obs_source_video_tick
//   (async_tick) on the VIDEO THREAD of OBS, once per new picture, with the source's async_mutex and
//   filter_mutex held. A tick runs for every source that is not removed, drawn or not, so a camera
//   that is on no scene is tapped just the same. The picture belongs to OBS's frame cache and is
//   reused a frame or two later, so nothing may be kept past the call: it is copied.
// * Whether a camera delivers pictures while it is not shown is up to its plugin (some close the
//   device when hidden). The tap therefore holds a "showing" reference on the tapped source
//   (obs_source_inc_showing), not an "active" one: active would restart media files.
// * Because that thread is the one that draws the program, the call does as little as it can: it asks
//   the pacer whether the picture is needed at all (a 60 fps camera into a 30 fps file skips every
//   second one before any copy), then makes ONE memcpy of the raw picture into a private buffer.
//   Scaling, colour conversion, the letterbox, the repeats and every write to the own video_t happen
//   on one worker thread per tap, at a lower priority.
// * The filter is saved with the source by obs_save_source, so a copy of it can come back from a scene
//   file or from "duplicate source". Only the instance that FrameTap::create makes is bound to a tap;
//   any other instance removes itself in filter_add and does nothing before that.
// * What is NOT in the tapped picture, because it is made on the graphics card after the frame left RAM:
//   crop, colour correction, LUT, chroma key, sharpen and other video filters on the camera, the
//   rotation that a camera reports (obs_source_set_async_rotation is applied only when drawing, and
//   libobs offers no way to read it, so an upright-mounted camera is recorded lying on its side), the
//   transform of a scene item, and "Render Delay". Filters with filter_video (Video Delay (Async))
//   run before ours and are part of the picture. The render delay does not move the picture in
//   the file against the sound: the pacer cancels any constant added to the camera's time, so the owner of
//   the recording would have to add it to the time stamps of the output, which this class does not do.
// * Scenes and groups are never tapped, also with one visible camera: their items have a position,
//   crop and size that is not in any frame, and a second visible item would end the tap. Only an async
//   source, or a wrapper (type input with OBS_SOURCE_COMPOSITE, like the phone source) is.
// * Every picture that the pacer lets through is owed to the timeline. A picture that is replaced
//   before the worker took it hands its count to the newer one, a full encoder queue is counted by
//   video-io (video_output_lock_frame returns false and adds the count to its last frame), and
//   pictures that are not needed are covered by the count of their neighbours or by repeats. The
//   file therefore keeps its length against the sound.
// * filter add and remove are never called from a video callback; the worker thread and the owner do
//   it. The owner's thread waits for a running filter_video through OBS's own filter_mutex, so no
//   callback runs once remove has returned.
#include "frame_tap.hpp"

#include <obs.h>
#include <media-io/video-frame.h>
#include <media-io/video-scaler.h>
#include <util/platform.h>
#include <util/bmem.h>
#ifdef _WIN32
// util/threading.h uses MSVC intrinsics that mingw does not have; only this one function is needed from it
extern "C" void os_set_thread_name(const char *name);
#else
#include <util/threading.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "logic.hpp"
#include "pacing.hpp"
#include "scale_kernels.hpp"
#include "scale_packed.hpp"

#ifdef _WIN32
#include <windows.h>
#endif

#ifdef NTJ_TAP_CPU_TIMING // the tests: processor time of the calling thread, free of waiting and preemption
#include <time.h>
static inline uint64_t thread_cpu_ns()
{
	timespec ts;
	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
#else
static inline uint64_t thread_cpu_ns() { return 0; }
#endif

namespace ntjc {

// Used by the tests: time spent in filter_video (the video thread of OBS) and on the worker.
struct TapTiming {
	uint64_t calls = 0, calls_used = 0;
	uint64_t callback_ns = 0, callback_used_ns = 0, callback_max_ns = 0;
	uint64_t jobs = 0, job_ns = 0, job_max_ns = 0;
	uint64_t callback_cpu_ns = 0, job_cpu_ns = 0; // processor time, only when built with NTJ_TAP_CPU_TIMING
};
TapTiming tap_timing(const FrameTap &tap);

namespace {

constexpr const char *kFilterId = "ntj_capture_tap";
constexpr uint64_t kPollNs = 200ULL * 1000000ULL;
constexpr uint64_t kStallWakeNs = 40ULL * 1000000ULL;
constexpr size_t kCacheFrames = 6;
constexpr size_t kPics = 3; // pending, in work, one free

// ------------------------------------------------------------------ plane layout

struct Geom {
	int planes = 0;
	uint32_t row_bytes[4] = {};
	uint32_t rows[4] = {};
};

inline uint32_t half(uint32_t v) { return (v + 1) / 2; }

// Formats that video_scaler can read, which are all that can be tapped.
bool geometry(video_format f, uint32_t w, uint32_t h, Geom &g)
{
	auto set = [&](int n, std::initializer_list<uint32_t> rb, std::initializer_list<uint32_t> rows) {
		g.planes = n;
		int i = 0;
		for (uint32_t v : rb)
			g.row_bytes[i++] = v;
		i = 0;
		for (uint32_t v : rows)
			g.rows[i++] = v;
	};
	switch (f) {
	case VIDEO_FORMAT_I420:
		set(3, {w, half(w), half(w)}, {h, half(h), half(h)});
		return true;
	case VIDEO_FORMAT_NV12:
		set(2, {w, w}, {h, half(h)});
		return true;
	case VIDEO_FORMAT_YVYU:
	case VIDEO_FORMAT_YUY2:
	case VIDEO_FORMAT_UYVY:
		set(1, {w * 2}, {h});
		return true;
	case VIDEO_FORMAT_RGBA:
	case VIDEO_FORMAT_BGRA:
	case VIDEO_FORMAT_BGRX:
		set(1, {w * 4}, {h});
		return true;
	case VIDEO_FORMAT_Y800:
		set(1, {w}, {h});
		return true;
	case VIDEO_FORMAT_BGR3:
		set(1, {w * 3}, {h});
		return true;
	case VIDEO_FORMAT_I444:
		set(3, {w, w, w}, {h, h, h});
		return true;
	case VIDEO_FORMAT_I422:
		set(3, {w, half(w), half(w)}, {h, h, h});
		return true;
	case VIDEO_FORMAT_I210:
		set(3, {w * 2, w, w}, {h, h, h});
		return true;
	case VIDEO_FORMAT_I010:
		set(3, {w * 2, w, w}, {h, half(h), half(h)});
		return true;
	case VIDEO_FORMAT_P010:
		set(2, {w * 2, w * 2}, {h, half(h)});
		return true;
	case VIDEO_FORMAT_I412:
		set(3, {w * 2, w * 2, w * 2}, {h, h, h});
		return true;
	case VIDEO_FORMAT_P216:
		set(2, {w * 2, w * 2}, {h, h});
		return true;
	case VIDEO_FORMAT_P416:
		set(2, {w * 2, w * 4}, {h, h});
		return true;
	case VIDEO_FORMAT_I40A:
		set(4, {w, half(w), half(w), w}, {h, half(h), half(h), h});
		return true;
	case VIDEO_FORMAT_I42A:
		set(4, {w, half(w), half(w), w}, {h, h, h, h});
		return true;
	case VIDEO_FORMAT_YUVA:
		set(4, {w, w, w, w}, {h, h, h, h});
		return true;
	case VIDEO_FORMAT_YA2L:
		set(4, {w * 2, w * 2, w * 2, w * 2}, {h, h, h, h});
		return true;
	default:
		return false;
	}
}


// A set of planes that something else owns.
struct FrameRef {
	const uint8_t *data[4] = {};
	uint32_t linesize[4] = {};
};

// Memory that the tap owns: a picture of the camera, or the scaled picture.
class Buffer {
public:
	// Planes in `g`, each with at least `ls[i]` bytes per row.
	void layout(const Geom &g, const uint32_t ls[4])
	{
		size_t total = 0, off[4] = {};
		for (int i = 0; i < g.planes; i++) {
			off[i] = total;
			total += (((size_t)ls[i] * g.rows[i]) + 63) & ~(size_t)63;
		}
		if (total > cap_) {
			mem_.reset(new uint8_t[total]);
			cap_ = total;
		}
		for (int i = 0; i < 4; i++) {
			ref_.data[i] = i < g.planes ? mem_.get() + off[i] : nullptr;
			ref_.linesize[i] = i < g.planes ? ls[i] : 0;
		}
	}
	uint8_t *plane(int i) { return const_cast<uint8_t *>(ref_.data[i]); }
	const FrameRef &ref() const { return ref_; }
	size_t capacity() const { return cap_; }

private:
	std::unique_ptr<uint8_t[]> mem_;
	size_t cap_ = 0;
	FrameRef ref_;
};

// What the worker needs to know about a picture besides its pixels.
struct Pic {
	Buffer buf;
	video_format format = VIDEO_FORMAT_NONE;
	uint32_t w = 0, h = 0;
	bool full_range = false;
	uint8_t trc = 0;
	float matrix[12] = {};
	uint32_t count = 0;   // output frames this picture covers
	uint64_t ts_ns = 0;   // start of the first of them
};

// Copies one row-by-row plane set; `flip` reads the rows from the bottom.
void copy_plane(uint8_t *dst, uint32_t dst_ls, const uint8_t *src, uint32_t src_ls, uint32_t row_bytes,
		uint32_t rows, bool flip)
{
	if (!flip && dst_ls == src_ls) {
		std::memcpy(dst, src, (size_t)dst_ls * rows);
		return;
	}
	for (uint32_t r = 0; r < rows; r++) {
		const uint8_t *s = src + (size_t)src_ls * (flip ? rows - 1 - r : r);
		std::memcpy(dst + (size_t)dst_ls * r, s, std::min(row_bytes, std::min(src_ls, dst_ls)));
	}
}

void copy_frame(video_frame *dst, const FrameRef &src, const Geom &g)
{
	for (int i = 0; i < g.planes; i++)
		copy_plane(dst->data[i], dst->linesize[i], src.data[i], src.linesize[i], g.row_bytes[i], g.rows[i], false);
}

video_colorspace detect_colorspace(video_format format, bool full_range, uint8_t trc, const float matrix[12])
{
	if (trc == VIDEO_TRC_PQ)
		return VIDEO_CS_2100_PQ;
	if (trc == VIDEO_TRC_HLG)
		return VIDEO_CS_2100_HLG;
	if (!format_is_yuv(format))
		return VIDEO_CS_709;
	static const video_colorspace candidates[] = {VIDEO_CS_709, VIDEO_CS_601, VIDEO_CS_2100_PQ};
	float m[16], lo[3], hi[3];
	for (video_colorspace cs : candidates) {
		if (!video_format_get_parameters_for_format(cs, full_range ? VIDEO_RANGE_FULL : VIDEO_RANGE_PARTIAL,
							    format, m, lo, hi))
			continue;
		float worst = 0;
		for (int i = 0; i < 12; i++)
			worst = std::max(worst, std::abs(m[i] - matrix[i]));
		if (worst < 0.05f)
			return cs;
	}
	return VIDEO_CS_709;
}

// The worker takes mx_, which OBS's video thread takes too, so it must never run at a low priority while
// it can hold that lock (a thread that is waiting does not lend its priority to the holder). The priority
// is therefore lowered only around the copy and the scaling, where no lock of ours is held. On Windows
// that is reversible. On Linux a thread cannot raise its priority again without privileges, and the
// scheduler gives a nice 0 thread its share anyway, so nothing is lowered there.
class LowPriority {
public:
	LowPriority()
	{
#ifdef _WIN32
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
	}
	~LowPriority()
	{
#ifdef _WIN32
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
#endif
	}
};

// ------------------------------------------------------------------ finding what to tap

struct Tree {
	std::vector<obs_source_t *> children, parents;
};

void collect(obs_source_t *parent, obs_source_t *child, void *param)
{
	auto *t = static_cast<Tree *>(param);
	t->parents.push_back(parent);
	t->children.push_back(obs_source_get_ref(child));
}

bool is_async_video(obs_source_t *s)
{
	return (obs_source_get_output_flags(s) & OBS_SOURCE_ASYNC_VIDEO) == OBS_SOURCE_ASYNC_VIDEO;
}

// The pictures that `top` is made of when it is a wrapper: its active async leaves (with references),
// and how many other leaves that have a picture there are (a still, a browser, a second layer).
struct Leaves {
	std::vector<obs_source_t *> async;
	int other = 0;
	~Leaves()
	{
		for (obs_source_t *l : async)
			obs_source_release(l);
	}
	bool has(obs_source_t *s) const { return std::find(async.begin(), async.end(), s) != async.end(); }
};

// What may be tapped by looking inside: a source of type input that says it is a composite (the phone
// wrapper). Scenes and groups are composites too, but their pictures are made of items with their own
// position, crop and size, which are not in any frame: they are recorded through a canvas, also when
// they show only one camera now.
bool wrapper_may_be_tapped(obs_source_t *s)
{
	return obs_source_get_type(s) == OBS_SOURCE_TYPE_INPUT &&
	       (obs_source_get_output_flags(s) & OBS_SOURCE_COMPOSITE) != 0 && !obs_source_is_scene(s) &&
	       !obs_source_is_group(s);
}

void gather(obs_source_t *top, Leaves &out)
{
	Tree t;
	obs_source_enum_active_tree(top, collect, &t);
	for (obs_source_t *c : t.children) {
		if (!c)
			continue;
		bool is_parent = std::find(t.parents.begin(), t.parents.end(), c) != t.parents.end();
		bool has_picture = (obs_source_get_output_flags(c) & OBS_SOURCE_VIDEO) != 0;
		if (!is_parent && has_picture) {
			if (is_async_video(c) && !out.has(c)) {
				out.async.push_back(c); // keeps the reference
				continue;
			}
			if (!is_async_video(c))
				out.other++;
		}
		obs_source_release(c);
	}
}

// The one picture that `top` is made of: itself, or the only active async child of a wrapper.
// Returns a new reference, or nullptr. A wrapper with anything else that has a picture is not tappable.
obs_source_t *find_leaf(obs_source_t *top)
{
	if (!top)
		return nullptr;
	if (is_async_video(top))
		return obs_source_get_ref(top);
	if (!wrapper_may_be_tapped(top))
		return nullptr;
	Leaves l;
	gather(top, l);
	if (l.async.size() != 1 || l.other != 0)
		return nullptr;
	return obs_source_get_ref(l.async[0]);
}

// ------------------------------------------------------------------ the shared core

class Core;
thread_local Core *g_creating = nullptr; // set while FrameTap::create makes its filter

class Core : public std::enable_shared_from_this<Core> {
public:
	explicit Core(const TapConfig &c)
		: cfg_(c), pacer_(c.fps_num, c.fps_den, 0), handover_(pacer_.slot_ns(), pacer_.slot_ns())
	{
		for (size_t i = 0; i < kPics; i++) {
			pics_.emplace_back(new Pic);
			free_.push_back(pics_.back().get());
		}
	}
	~Core() { close_video(); }

	// ---- called by OBS on its video thread
	void on_frame(const obs_source_frame *f);
	void on_filter_removed() { attached_ = false; }

	// ---- called by FrameTapImpl
	bool start(obs_source_t *top, obs_source_t *leaf, std::string &error);
	void stop();
	// Takes the filter off the source and lets go of it for good; the worker goes on repeating the last picture.
	void release_source()
	{
		std::lock_guard<std::mutex> lk(src_mx_);
		source_released_ = true;
		if (filter_)
			detach();
		if (top_) {
			obs_weak_source_release(top_);
			top_ = nullptr;
		}
	}
	video_t *video() const { return video_.load(); }
	void set_half(bool on)
	{
		std::lock_guard<std::mutex> lk(mx_);
		unit_ = on ? 2 : 1;
		pacer_.set_unit(unit_);
		cv_.notify_one();
	}
	TapStats stats() const
	{
		TapStats s;
		s.received = received_;
		s.written = written_;
		s.repeated = repeated_;
		s.dropped = dropped_;
		s.replaced = replaced_;
		s.unconverted = unconverted_; // before `lost`, for the same reason
		s.lost = lost_; // before `used`: a picture is counted there first, so lost is never more than used
		s.used = used_;
		s.last_ns = last_ns_;
		return s;
	}
	TapTiming timing() const
	{
		TapTiming t;
		t.calls = t_calls_;
		t.calls_used = t_used_;
		t.callback_ns = t_cb_ns_;
		t.callback_used_ns = t_used_ns_;
		t.callback_max_ns = t_cb_max_;
		t.jobs = t_jobs_;
		t.job_ns = t_job_ns_;
		t.job_max_ns = t_job_max_;
		t.callback_cpu_ns = t_cb_cpu_;
		t.job_cpu_ns = t_job_cpu_;
		return t;
	}

	std::atomic<bool> closing_{false};

private:
	struct OutCfg {
		video_format format = VIDEO_FORMAT_NONE;
		uint32_t w = 0, h = 0;
		video_range_type range = VIDEO_RANGE_PARTIAL;
		video_colorspace cs = VIDEO_CS_709;
	};

	bool handle_frame(const obs_source_frame *f, uint64_t now);
	void run();
	void process(Pic *p);
	void do_repeat(const Pacer::Slots &s);
	bool init_output(const Pic &p);
	bool scale_to_out(const Pic &p, video_colorspace src_cs, video_frame *frame);
	void paint_bars(video_frame *frame, uint32_t x0, uint32_t y0, uint32_t iw, uint32_t ih) const;
	void reduce_to_out(const Pic &p, video_frame *frame);
	void packed_to_out(const Pic &p, video_frame *frame, kern::YuvMatrix rgb_matrix);
	void chroma_to_out(const Pic &p, video_frame *frame);
	void close_video();
	void poll();
	bool attach(obs_source_t *leaf);
	void detach();

	TapConfig cfg_;

	// state shared by the video thread and the worker, under mx_
	std::mutex mx_;
	std::condition_variable cv_;
	Pacer pacer_;
	uint64_t obs_frame_ns_ = 1000000000ULL / 60;
	HandoverLoss handover_;
	uint32_t unit_ = 1;
	std::vector<std::unique_ptr<Pic>> pics_;
	std::vector<Pic *> free_;
	Pic *pending_ = nullptr;
	bool copying_ = false; // a picture is being copied on the source thread (under mx_)
	std::atomic<bool> format_warned_{false};

	// worker only
	std::thread worker_;
	std::atomic<video_t *> video_{nullptr};
	OutCfg out_;
	Geom out_geom_;
	FrameRef last_; // what a repeat shows: the frame of the video_t that was written last
	bool have_last_ = false;
	video_scaler_t *scaler_ = nullptr;
	struct ScalerKey {
		video_format format = VIDEO_FORMAT_NONE;
		uint32_t w = 0, h = 0;
		bool full = false;
		video_colorspace cs = VIDEO_CS_DEFAULT;
	} scaler_key_;
	uint32_t inner_w_ = 0, inner_h_ = 0;
	float cs_matrix_[12] = {};
	video_colorspace cs_cache_ = VIDEO_CS_709;
	video_format cs_cache_format_ = VIDEO_FORMAT_NONE;
	bool cs_cache_full_ = false;
	uint8_t cs_cache_trc_ = 0;
	bool cs_cache_valid_ = false;
	uint32_t stall_ = 0;
	uint64_t next_poll_ = 0;
	std::vector<uint8_t> scratch_;

	// OBS objects; only the owner, create() and the worker touch them, and never at the same time
	obs_source_t *filter_ = nullptr;
	obs_weak_source_t *top_ = nullptr;
	obs_weak_source_t *leaf_ = nullptr;
	bool showing_ = false;
	bool composite_ = false;
	std::atomic<bool> attached_{false};
	std::atomic<bool> warned_removed_{false};
	std::mutex src_mx_;                 // poll() and release_source() never run together
	bool source_released_ = false;      // under src_mx_

	std::atomic<uint64_t> received_{0}, written_{0}, repeated_{0}, dropped_{0}, replaced_{0}, last_ns_{0};
	std::atomic<uint64_t> used_{0}, lost_{0}, unconverted_{0};
	std::atomic<uint64_t> t_calls_{0}, t_used_{0}, t_cb_ns_{0}, t_used_ns_{0}, t_cb_max_{0};
	std::atomic<uint64_t> t_jobs_{0}, t_job_ns_{0}, t_job_max_{0}, t_cb_cpu_{0}, t_job_cpu_{0};
	unsigned paths_logged_ = 0; // worker thread only: which ways of making the picture have been logged
	uint64_t unconverted_logged_ = 0; // worker thread only: the picture formats (one bit each) whose failed conversion has been logged
	bool open_failed_logged_ = false; // worker thread only

};

struct FilterData {
	std::shared_ptr<Core> core; // empty for an instance that came from a saved scene or a copy
	obs_source_t *self = nullptr;
};

// ------------------------------------------------------------------ the filter

const char *filter_name(void *) { return "NTJ capture tap (internal)"; }

void *filter_create(obs_data_t *, obs_source_t *source)
{
	auto *d = new FilterData;
	d->self = source;
	if (g_creating) {
		d->core = g_creating->shared_from_this();
		g_creating = nullptr;
	}
	return d;
}

void filter_destroy(void *data) { delete static_cast<FilterData *>(data); }

struct obs_source_frame *filter_video(void *data, struct obs_source_frame *frame)
{
	auto *d = static_cast<FilterData *>(data);
	if (d->core && !d->core->closing_.load(std::memory_order_relaxed) && frame)
		d->core->on_frame(frame);
	return frame;
}

// An instance that was loaded or copied is not part of a tap. It is removed as soon as it is added;
// filter_add is not called from a video callback and OBS holds no filter lock at that point.
void filter_add(void *data, obs_source_t *parent)
{
	auto *d = static_cast<FilterData *>(data);
	if (d->core)
		return;
	blog(LOG_INFO, "[ntj-obs-capture] a tap filter that came from a saved scene was removed");
	obs_source_filter_remove(parent, d->self);
}

void filter_remove(void *data, obs_source_t *)
{
	auto *d = static_cast<FilterData *>(data);
	if (d->core)
		d->core->on_filter_removed();
}

// ------------------------------------------------------------------ Core: video thread

void Core::on_frame(const obs_source_frame *f)
{
	const uint64_t t_start = os_gettime_ns();
	const uint64_t c_start = thread_cpu_ns();
	t_calls_++;
	bool used = handle_frame(f, t_start);
	const uint64_t total = os_gettime_ns() - t_start;
	if (used)
		t_cb_cpu_ += thread_cpu_ns() - c_start;
	t_cb_ns_ += total;
	if (used) {
		t_used_++;
		t_used_ns_ += total;
	}
	uint64_t m = t_cb_max_.load();
	while (total > m && !t_cb_max_.compare_exchange_weak(m, total)) {
	}
}

// Returns true when the picture was copied.
bool Core::handle_frame(const obs_source_frame *f, uint64_t now)
{
	Geom g;
	if (!f->data[0] || !f->width || !f->height || !geometry(f->format, f->width, f->height, g)) {
		if (!format_warned_.exchange(true))
			blog(LOG_WARNING, "[ntj-obs-capture] a picture format of the camera (%d) cannot be recorded",
			     (int)f->format);
		return false;
	}
	received_++;
	last_ns_ = now;

	// 1. Is the picture needed at all? Nothing is copied before this is known.
	Pacer::Slots slots;
	Pic *p = nullptr;
	{
		std::lock_guard<std::mutex> lk(mx_);
		slots = pacer_.picture(f->timestamp, now);
		// OBS counts its lagged frames on this same thread; a camera that was handed over late has lost pictures before this one.
		const uint64_t lagged = obs_get_lagged_frames();
		// It does so at the end of a frame, so a frame that began late (the thread was woken late) is not in the counter yet.
		const uint64_t due = obs_get_video_frame_time();
		const uint32_t behind = now > due ? (uint32_t)std::min<uint64_t>((now - due) / obs_frame_ns_, 1000) : 0;
		handover_.received(f->timestamp, lagged, behind);
		if (slots.count) {
			const uint32_t never_came = handover_.taken(f->timestamp, lagged, behind, slots.missed, unit_);
			used_ += 1 + never_came;
			lost_ += never_came;
		}
		if (slots.count && !free_.empty()) {
			p = free_.back();
			free_.pop_back();
			copying_ = true; // the worker must not write later slots (repeats) before this picture
		}
		if (slots.count && !p) { // cannot happen with the pool; keep the timeline anyway
			if (pending_)
				pending_->count += slots.count;
			dropped_++;
			replaced_++;
			lost_++;
		}
	}
	if (!p)
		return false;

	// 2. One copy, upright. Everything else is done by the worker.
	uint32_t ls[4] = {};
	for (int i = 0; i < g.planes; i++)
		ls[i] = std::max(f->linesize[i], g.row_bytes[i]);
	p->buf.layout(g, ls);
	for (int i = 0; i < g.planes; i++)
		copy_plane(p->buf.plane(i), ls[i], f->data[i], f->linesize[i], g.row_bytes[i], g.rows[i], f->flip);
	p->format = f->format;
	p->w = f->width;
	p->h = f->height;
	p->full_range = f->full_range;
	p->trc = f->trc;
	std::memcpy(p->matrix, f->color_matrix, sizeof(p->matrix));
	p->count = slots.count;
	p->ts_ns = slots.timestamp_ns;

	// 3. Hand it over. A picture that the worker did not take yet is replaced by this one, which
	//    takes over its slots, so that the timeline stays whole.
	{
		std::lock_guard<std::mutex> lk(mx_);
		if (pending_) {
			p->count += pending_->count;
			p->ts_ns = pending_->ts_ns;
			free_.push_back(pending_);
			dropped_++;
			lost_++;
			replaced_++; // the worker was too slow: a picture of the camera is not in the file, its slots are given to the next
		}
		pending_ = p;
		copying_ = false;
	}
	cv_.notify_one();
	return true;
}

// ------------------------------------------------------------------ Core: worker

bool Core::init_output(const Pic &p)
{
	if (p.w < 2 || p.h < 2)
		return false;
	// The short side is limited, not a box of 16:9: an upright phone (1080x1920) gives 720x1280, as a canvas does (fit_size).
	const Size size = fit_size_any(p.w, p.h, cfg_.limit);
	out_.w = size.w;
	out_.h = size.h;
	// x264 takes I420 as it is, and the formats of USB cameras (MJPEG decodes to I422, raw is YUY2) cost far less to
	// convert to I420 than to NV12. Hardware encoders take NV12 only; libobs would convert for them on the encoder thread.
	const bool to_i420 = cfg_.prefer_i420 && (p.format == VIDEO_FORMAT_I420 || p.format == VIDEO_FORMAT_I422 ||
						   p.format == VIDEO_FORMAT_YUY2 || p.format == VIDEO_FORMAT_YVYU ||
						   p.format == VIDEO_FORMAT_UYVY);
	out_.format = to_i420 ? VIDEO_FORMAT_I420 : VIDEO_FORMAT_NV12;
	out_.range = (format_is_yuv(p.format) && p.full_range) ? VIDEO_RANGE_FULL : VIDEO_RANGE_PARTIAL;
	out_.cs = detect_colorspace(p.format, p.full_range, p.trc, p.matrix);
	if (out_.cs == VIDEO_CS_2100_HLG || out_.cs == VIDEO_CS_2100_PQ)
		out_.cs = VIDEO_CS_709; // no tone mapping here; the colours are converted to Rec. 709

	geometry(out_.format, out_.w, out_.h, out_geom_);

	video_output_info info = {};
	info.name = "ntj capture tap";
	info.format = out_.format;
	info.fps_num = cfg_.fps_num;
	info.fps_den = cfg_.fps_den;
	info.width = out_.w;
	info.height = out_.h;
	info.cache_size = kCacheFrames;
	info.colorspace = out_.cs;
	info.range = out_.range;
	video_t *v = nullptr;
	if (video_output_open(&v, &info) != VIDEO_OUTPUT_SUCCESS) {
		if (!open_failed_logged_) // tried again with every picture
			blog(LOG_ERROR, "[ntj-obs-capture] cannot open the video output of the tap");
		open_failed_logged_ = true;
		return false;
	}
	video_.store(v);
	blog(LOG_INFO, "[ntj-obs-capture] tap output %ux%u from a %ux%u picture of format %d", out_.w, out_.h, p.w,
	     p.h, (int)p.format);
	return true;
}

// Converts, scales and letterboxes a picture straight into the locked frame of the video_t.
bool Core::scale_to_out(const Pic &p, video_colorspace src_cs, video_frame *frame)
{
	Size file;
	file.w = out_.w;
	file.h = out_.h;
	const Size inner = fit_inside(p.w, p.h, file);
	const uint32_t iw = inner.w, ih = inner.h;

	ScalerKey key;
	key.format = p.format;
	key.w = p.w;
	key.h = p.h;
	key.full = p.full_range || !format_is_yuv(p.format);
	key.cs = src_cs;
	if (!scaler_ || std::memcmp(&key, &scaler_key_, sizeof(key)) != 0 || iw != inner_w_ || ih != inner_h_) {
		video_scaler_destroy(scaler_);
		scaler_ = nullptr;
		video_scale_info src = {}, dst = {};
		src.format = p.format;
		src.width = p.w;
		src.height = p.h;
		src.range = key.full ? VIDEO_RANGE_FULL : VIDEO_RANGE_PARTIAL;
		src.colorspace = src_cs;
		dst.format = out_.format;
		dst.width = iw;
		dst.height = ih;
		dst.range = out_.range;
		dst.colorspace = out_.cs;
		// libobs's VIDEO_SCALE_BILINEAR gives swscale two algorithms at once and fails with current FFmpeg.
		if (video_scaler_create(&scaler_, &dst, &src, VIDEO_SCALE_FAST_BILINEAR) != VIDEO_SCALER_SUCCESS) {
			scaler_ = nullptr;
			return false; // process() logs it
		}
		scaler_key_ = key;
		inner_w_ = iw;
		inner_h_ = ih;
	}

	// Offsets of the inner picture inside the output; both even so that the chroma lines up.
	uint32_t x0 = (out_.w - iw) / 2 & ~1u, y0 = (out_.h - ih) / 2 & ~1u;

	uint8_t *dst[4] = {};
	uint32_t dst_ls[4] = {};
	for (int i = 0; i < out_geom_.planes; i++) {
		uint32_t sx = x0, sy = y0;
		if (i > 0) {
			sy /= 2;
			if (out_.format == VIDEO_FORMAT_I420)
				sx /= 2; // NV12: interleaved pairs, so the byte offset is x0
		}
		dst[i] = frame->data[i] + (size_t)sy * frame->linesize[i] + sx;
		dst_ls[i] = frame->linesize[i];
	}
	const uint8_t *src_planes[4] = {};
	uint32_t src_ls[4] = {};
	for (int i = 0; i < 4; i++) {
		src_planes[i] = p.buf.ref().data[i];
		src_ls[i] = p.buf.ref().linesize[i];
	}
	const bool ok = video_scaler_scale(scaler_, dst, dst_ls, src_planes, src_ls);
	if (iw != out_.w || ih != out_.h)
		paint_bars(frame, x0, y0, iw, ih);
	return ok;
}

// Black around the picture of iw x ih at x0, y0 (all even). To be done after the scaling, not before: swscale writes its lines
// in blocks of 8 or 16 pixels, so a picture that is 404 wide spills into the bar on its right.
void Core::paint_bars(video_frame *frame, uint32_t x0, uint32_t y0, uint32_t iw, uint32_t ih) const
{
	for (int i = 0; i < out_geom_.planes; i++) {
		const uint32_t half_h = i > 0 ? 2 : 1, half_w = i > 0 && out_.format == VIDEO_FORMAT_I420 ? 2 : 1; // NV12: pairs, as wide as the luma
		const size_t ls = frame->linesize[i], left = x0 / half_w, right = left + iw / half_w;
		const uint32_t top = y0 / half_h, bottom = top + ih / half_h;
		const int black = i > 0 ? 128 : out_.range == VIDEO_RANGE_FULL ? 0 : 16;
		for (uint32_t row = 0; row < out_geom_.rows[i]; row++) {
			uint8_t *p = frame->data[i] + row * ls;
			if (row < top || row >= bottom) {
				std::memset(p, black, ls);
			} else {
				std::memset(p, black, left);
				std::memset(p + right, black, ls - right);
			}
		}
	}
}

// 3 pixels become 2 in both directions; the planes of the picture are exactly 3:2 of the planes of the output.
void Core::reduce_to_out(const Pic &p, video_frame *frame)
{
	scratch_.resize((size_t)p.w + 32);
	const FrameRef &r = p.buf.ref();
	kern::reduce32_plane(frame->data[0], frame->linesize[0], r.data[0], r.linesize[0], p.w, p.h, 1, scratch_.data(), true);
	if (p.format == VIDEO_FORMAT_NV12) {
		kern::reduce32_plane(frame->data[1], frame->linesize[1], r.data[1], r.linesize[1], p.w, p.h / 2, 2, scratch_.data(), true);
	} else {
		for (int i = 1; i <= 2; i++)
			kern::reduce32_plane(frame->data[i], frame->linesize[i], r.data[i], r.linesize[i], p.w / 2, p.h / 2, 1,
					     scratch_.data(), true);
	}
}

// From 4:2:2 (UYVY, YUY2, YVYU; I422 only reduced) or BGRX/BGRA into NV12 or I420 (src/scale_packed.hpp): 3 pixels become 2 in
// both directions, or the picture has the size of the output and only the format changes.
void Core::packed_to_out(const Pic &p, video_frame *frame, kern::YuvMatrix rgb_matrix)
{
	const bool same = p.w == out_.w && p.h == out_.h;
	scratch_.resize(same ? kern::convert_scratch_bytes(p.w) : kern::reduce32_scratch_bytes(p.w));
	kern::OutPlanes o;
	o.y = frame->data[0];
	o.y_ls = frame->linesize[0];
	o.u = frame->data[1];
	o.u_ls = frame->linesize[1];
	if (out_.format == VIDEO_FORMAT_I420) {
		o.v = frame->data[2];
		o.v_ls = frame->linesize[2];
	}
	const FrameRef &r = p.buf.ref();
	auto packed422 = [&](kern::Packed422 f) {
		(same ? kern::convert_packed422 : kern::reduce32_packed422)(o, r.data[0], r.linesize[0], f, p.w, p.h, scratch_.data(),
									    true);
	};
	switch (p.format) {
	case VIDEO_FORMAT_UYVY:
		packed422(kern::Packed422::UYVY);
		break;
	case VIDEO_FORMAT_YUY2:
		packed422(kern::Packed422::YUY2);
		break;
	case VIDEO_FORMAT_YVYU:
		packed422(kern::Packed422::YVYU);
		break;
	case VIDEO_FORMAT_I422: // only reduced: the same size is chroma_to_out
		kern::reduce32_i422(o, r.data[0], r.linesize[0], r.data[1], r.linesize[1], r.data[2], r.linesize[2], p.w, p.h,
				    scratch_.data(), true);
		break;
	default: // BGRX, BGRA
		(same ? kern::convert_bgrx : kern::reduce32_bgrx)(o, r.data[0], r.linesize[0], p.w, p.h, rgb_matrix, scratch_.data(),
								  true);
		break;
	}
}

// I422 to I420 at the same size: the luma is copied, two chroma lines become one.
void Core::chroma_to_out(const Pic &p, video_frame *frame)
{
	const FrameRef &r = p.buf.ref();
	copy_plane(frame->data[0], frame->linesize[0], r.data[0], r.linesize[0], p.w, p.h, false);
	for (int i = 1; i <= 2; i++)
		kern::chroma422to420(frame->data[i], frame->linesize[i], r.data[i], r.linesize[i], half(p.w), p.h / 2);
}

void Core::process(Pic *p)
{
	const uint64_t t0 = os_gettime_ns();
	const uint64_t c0 = thread_cpu_ns();

	if (!video_.load() && !init_output(*p)) {
		dropped_++;
		std::lock_guard<std::mutex> lk(mx_);
		free_.push_back(p);
		return;
	}
	video_t *v = video_.load();

	video_frame frame;
	if (!video_output_lock_frame(v, &frame, (int)p->count, p->ts_ns)) {
		// The encoder has no room. video-io adds the count to its last frame: the timeline stays whole.
		dropped_++;
		lost_++;
		std::lock_guard<std::mutex> lk(mx_);
		free_.push_back(p);
		return;
	}

	const video_colorspace cs = [&] {
		if (!cs_cache_valid_ || cs_cache_format_ != p->format || cs_cache_full_ != p->full_range ||
		    cs_cache_trc_ != p->trc || std::memcmp(cs_matrix_, p->matrix, sizeof(cs_matrix_)) != 0) {
			cs_cache_ = detect_colorspace(p->format, p->full_range, p->trc, p->matrix);
			cs_cache_format_ = p->format;
			cs_cache_full_ = p->full_range;
			cs_cache_trc_ = p->trc;
			std::memcpy(cs_matrix_, p->matrix, sizeof(cs_matrix_));
			cs_cache_valid_ = true;
		}
		return cs_cache_;
	}();

	const bool full = p->full_range || !format_is_yuv(p->format);
	const bool same_color = (full == (out_.range == VIDEO_RANGE_FULL)) && (cs == out_.cs || !format_is_yuv(p->format));
	const bool direct = p->format == out_.format && p->w == out_.w && p->h == out_.h && same_color;
	// The cases that are done by hand (src/scale_kernels.hpp, src/scale_packed.hpp): 3:2 reductions (1920x1080 to 1280x720)
	// of NV12 and I420, of 4:2:2 (UYVY, YUY2, YVYU, I422) and of BGRX/BGRA into NV12 or I420; 4:2:2 to 4:2:0 and UYVY, YUY2,
	// YVYU and BGRX/BGRA to NV12 or I420 at the same size. Every other size and format goes through swscale.
	const bool fast = kern::have_ssse3();
	const bool dims32 = (uint64_t)p->w * 2 == (uint64_t)out_.w * 3 && (uint64_t)p->h * 2 == (uint64_t)out_.h * 3 &&
			    kern::reduce32_sizes_ok(p->w, p->h) && fast;
	const bool same_size = p->w == out_.w && p->h == out_.h && kern::convert_sizes_ok(p->w, p->h) && fast;
	const bool reduce32 = !direct && same_color && p->format == out_.format &&
			      (p->format == VIDEO_FORMAT_NV12 || p->format == VIDEO_FORMAT_I420) && dims32;
	const bool out420 = out_.format == VIDEO_FORMAT_NV12 || out_.format == VIDEO_FORMAT_I420;
	const bool yuv422 = p->format == VIDEO_FORMAT_UYVY || p->format == VIDEO_FORMAT_YUY2 || p->format == VIDEO_FORMAT_YVYU;
	const bool packed = !direct && same_color && out420 &&
			    ((dims32 && (yuv422 || p->format == VIDEO_FORMAT_I422)) || (same_size && yuv422));
	// RGB is full range 8 bit; the output is limited range YCbCr in the matrix of the output (OBS converts the same way)
	const bool rgb = !direct && out420 && (dims32 || same_size) &&
			 (p->format == VIDEO_FORMAT_BGRX || p->format == VIDEO_FORMAT_BGRA) && out_.range == VIDEO_RANGE_PARTIAL &&
			 (out_.cs == VIDEO_CS_709 || out_.cs == VIDEO_CS_601);
	const bool chroma = !direct && same_color && p->format == VIDEO_FORMAT_I422 && out_.format == VIDEO_FORMAT_I420 &&
			    p->w == out_.w && p->h == out_.h;

	{
		// Once for each way that this camera takes, so that the log says which camera is on OBS's slow scaler.
		const int path = direct ? 1 : reduce32 ? 2 : chroma ? 3 : packed ? (same_size ? 7 : 5) : rgb ? (same_size ? 8 : 6) : 4;
		if (!(paths_logged_ & (1u << path))) {
			paths_logged_ |= 1u << path;
			static const char *const names[] = {"", "copied as it is", "reduced 3:2 by hand (fast)",
							    "4:2:2 to 4:2:0 by hand (fast)", "scaled by OBS's general scaler (slower)",
							    "4:2:2 reduced 3:2 by hand (fast)", "RGB reduced 3:2 by hand (fast)",
							    "4:2:2 converted by hand (fast)", "RGB converted by hand (fast)"};
			blog(LOG_INFO, "[ntj-obs-capture] a camera picture of %ux%u (format %d) into %ux%u: %s", p->w, p->h, (int)p->format,
			     out_.w, out_.h, names[path]);
		}
	}

	bool ok = true;
	{
		LowPriority low; // no lock of ours is held in here
		if (direct)
			copy_frame(&frame, p->buf.ref(), out_geom_);
		else if (reduce32)
			reduce_to_out(*p, &frame);
		else if (chroma)
			chroma_to_out(*p, &frame);
		else if (packed || rgb)
			packed_to_out(*p, &frame, out_.cs == VIDEO_CS_601 ? kern::YuvMatrix::BT601 : kern::YuvMatrix::BT709);
		else
			ok = scale_to_out(*p, cs, &frame);
		if (!ok && have_last_)
			copy_frame(&frame, last_, out_geom_);
		else if (!ok)
			paint_bars(&frame, 0, 0, 0, 0); // no picture yet to repeat: black, not what was in the memory before
	}
	video_output_unlock_frame(v);

	if (ok) {
		// The frame stays in the cache of the video_t, untouched until we lock it again, which is not before
		// kCacheFrames - 1 other locks: a repeat can copy from it.
		for (int i = 0; i < 4; i++) {
			last_.data[i] = frame.data[i];
			last_.linesize[i] = frame.linesize[i];
		}
		have_last_ = true;
		written_++;
		repeated_ += p->count - 1;
	} else {
		dropped_++;
		lost_++; // the file repeats the picture before: the owner must hear of it like of any other lost picture
		unconverted_++;
		const uint64_t bit = 1ULL << ((unsigned)p->format & 63);
		if (!(unconverted_logged_ & bit)) { // once for each format, not with every picture
			unconverted_logged_ |= bit;
			blog(LOG_ERROR, "[ntj-obs-capture] OBS cannot convert the pictures of a camera (%ux%u, format %d, into %ux%u); its file repeats the picture before",
			     p->w, p->h, (int)p->format, out_.w, out_.h);
		}
	}

	{
		std::lock_guard<std::mutex> lk(mx_);
		free_.push_back(p);
	}

	uint64_t used = os_gettime_ns() - t0;
	t_job_cpu_ += thread_cpu_ns() - c0;
	t_jobs_++;
	t_job_ns_ += used;
	uint64_t m = t_job_max_.load();
	while (used > m && !t_job_max_.compare_exchange_weak(m, used)) {
	}
}

void Core::do_repeat(const Pacer::Slots &s)
{
	video_t *v = video_.load();
	if (!v || !have_last_)
		return;
	video_frame frame;
	if (!video_output_lock_frame(v, &frame, (int)s.count, s.timestamp_ns)) {
		dropped_++;
		return;
	}
	{
		LowPriority low;
		copy_frame(&frame, last_, out_geom_);
	}
	video_output_unlock_frame(v);
	repeated_ += s.count;
}

void Core::run()
{
	os_set_thread_name("ntj tap worker");

	std::unique_lock<std::mutex> lk(mx_);
	while (!closing_) {
		if (pending_) {
			Pic *p = pending_;
			pending_ = nullptr;
			stall_ = 0;
			lk.unlock();
			process(p);
			lk.lock();
			continue;
		}

		const uint64_t now = os_gettime_ns();
		Pacer::Slots r;
		if (!copying_)
			r = pacer_.repeat(now);
		if (r.count) {
			stall_++;
			lk.unlock();
			do_repeat(r);
			lk.lock();
			continue;
		}

		if (now >= next_poll_) {
			next_poll_ = now + kPollNs;
			lk.unlock();
			poll();
			lk.lock();
			continue;
		}

		uint64_t wake = now + 500ULL * 1000000ULL;
		uint64_t due = pacer_.next_due_ns();
		if (due) {
			// While the camera is silent, work in batches instead of once per frame.
			if (stall_ >= 2)
				due = std::max(due, now + kStallWakeNs);
			wake = std::min(wake, due);
		}
		wake = std::min(wake, next_poll_);
		if (copying_) // woken when the picture is handed over; no busy wait meanwhile
			wake = now + 5ULL * 1000000ULL;
		if (wake > now)
			cv_.wait_for(lk, std::chrono::nanoseconds(wake - now));
	}
}

// ------------------------------------------------------------------ Core: owner and worker side

bool Core::attach(obs_source_t *leaf)
{
	obs_source_filter_add(leaf, filter_);
	if (obs_filter_get_parent(filter_) != leaf)
		return false;
	obs_source_inc_showing(leaf);
	showing_ = true;
	attached_ = true;
	if (leaf_)
		obs_weak_source_release(leaf_);
	leaf_ = obs_source_get_weak_source(leaf);
	return true;
}

void Core::detach()
{
	obs_source_t *leaf = leaf_ ? obs_weak_source_get_source(leaf_) : nullptr;
	obs_source_t *parent = obs_filter_get_parent(filter_);
	if (leaf && parent == leaf) {
		obs_source_filter_remove(leaf, filter_);
	} else if (parent) {
		// someone moved it; it is still in a source's list, and that list would call into us
		obs_source_t *p = obs_source_get_ref(parent);
		if (p) {
			obs_source_filter_remove(p, filter_);
			obs_source_release(p);
		}
	}
	if (leaf && showing_)
		obs_source_dec_showing(leaf);
	showing_ = false;
	attached_ = false;
	obs_source_release(leaf);
	if (leaf_) {
		obs_weak_source_release(leaf_);
		leaf_ = nullptr;
	}
}

// Every 200 ms, at normal priority, never in a video callback. It
//  * follows a wrapper to its new child (libobs has no signal for that),
//  * keeps the current child while a wrapper shows two for a while (the phone source reports the old and
//    the new connection during a switch),
//  * puts the filter back when somebody took it off (Filters window, undo; obs_source_restore_filters
//    sends no callback) and switches it on again when somebody turned its eye off, because
//    filter_async_video skips filters that are not enabled.
void Core::poll()
{
	std::lock_guard<std::mutex> src_lock(src_mx_);
	if (source_released_)
		return; // the session let go of the source; nothing is put back
	obs_source_t *top = top_ ? obs_weak_source_get_source(top_) : nullptr;
	if (!top)
		return; // the source is gone; the last picture goes on being repeated
	if (obs_source_removed(top)) {
		obs_source_release(top);
		return; // a removed source is not ticked any more, nothing to attach to
	}

	obs_source_t *cur = leaf_ ? obs_weak_source_get_source(leaf_) : nullptr;
	obs_source_t *target = nullptr; // new reference
	if (!composite_) {
		target = obs_source_get_ref(top);
	} else {
		Leaves l;
		gather(top, l);
		if (cur && l.has(cur))
			target = obs_source_get_ref(cur);
		else if (l.async.size() == 1 && l.other == 0)
			target = obs_source_get_ref(l.async[0]);
	}

	const bool still_on = cur && obs_filter_get_parent(filter_) == cur;
	if (target != cur || (target && !still_on)) {
		if (!target || cur)
			detach();
		if (target && attach(target)) {
			if (target != cur) {
				std::lock_guard<std::mutex> lk(mx_);
				pacer_.rebase(); // other clock, other size or format
				handover_.reset();
				blog(LOG_INFO, "[ntj-obs-capture] the tap follows another child");
			} else {
				blog(LOG_INFO, "[ntj-obs-capture] the tap filter was taken off and is attached again");
			}
		}
	} else if (target && !obs_source_enabled(filter_)) {
		obs_source_set_enabled(filter_, true);
	}
	obs_source_release(target);
	obs_source_release(cur);
	obs_source_release(top);
}

bool Core::start(obs_source_t *top, obs_source_t *leaf, std::string &error)
{
	{
		obs_video_info ovi;
		uint64_t frame_ns = 1000000000ULL / 60;
		if (obs_get_video_info(&ovi) && ovi.fps_num)
			frame_ns = (uint64_t)ovi.fps_den * 1000000000ULL / ovi.fps_num;
		pacer_ = Pacer(cfg_.fps_num, cfg_.fps_den, frame_ns);
		obs_frame_ns_ = frame_ns;
		handover_ = HandoverLoss(pacer_.slot_ns(), frame_ns);
	}

	g_creating = this;
	filter_ = obs_source_create_private(kFilterId, "ntj capture tap", nullptr);
	g_creating = nullptr;
	if (!filter_) {
		error = "The capture filter is not registered.";
		return false;
	}
	top_ = obs_source_get_weak_source(top);
	composite_ = leaf != top;
	if (!attach(leaf)) {
		error = "The source does not take the capture filter.";
		detach();
		return false;
	}
	worker_ = std::thread([this] { run(); });
	return true;
}

void Core::close_video()
{
	if (scaler_) {
		video_scaler_destroy(scaler_);
		scaler_ = nullptr;
	}
	if (video_t *v = video_.exchange(nullptr))
		video_output_close(v);
}

void Core::stop()
{
	closing_ = true; // filter_video returns at once from now on
	cv_.notify_all();
	if (worker_.joinable())
		worker_.join();
	if (filter_)
		detach(); // waits for a filter_video that is running right now
	close_video();
	if (filter_) {
		obs_source_release(filter_);
		filter_ = nullptr;
	}
	if (leaf_) {
		obs_weak_source_release(leaf_);
		leaf_ = nullptr;
	}
	if (top_) {
		obs_weak_source_release(top_);
		top_ = nullptr;
	}
}

class FrameTapImpl : public FrameTap {
public:
	explicit FrameTapImpl(std::shared_ptr<Core> c) : core_(std::move(c)) {}
	~FrameTapImpl() override { core_->stop(); }
	video_t *video() override { return core_->video(); }
	void set_half_rate(bool on) override { core_->set_half(on); }
	void release_source() override { core_->release_source(); }
	TapStats stats() const override { return core_->stats(); }
	const Core &core() const { return *core_; }

private:
	std::shared_ptr<Core> core_;
};

} // namespace

TapTiming tap_timing(const FrameTap &tap)
{
	return static_cast<const FrameTapImpl &>(tap).core().timing();
}

void FrameTap::register_filter()
{
	static obs_source_info info = {};
	info.id = kFilterId;
	info.type = OBS_SOURCE_TYPE_FILTER;
	// CAP_DISABLED (alias CAP_OBSOLETE) keeps it out of the filter list of OBS and of obs-websocket.
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_ASYNC | OBS_SOURCE_CAP_DISABLED;
	info.get_name = filter_name;
	info.create = filter_create;
	info.destroy = filter_destroy;
	info.filter_video = filter_video;
	info.filter_add = filter_add;
	info.filter_remove = filter_remove;
	obs_register_source(&info);
}

bool FrameTap::can_tap(obs_source_t *source)
{
	obs_source_t *leaf = find_leaf(source);
	obs_source_release(leaf);
	return leaf != nullptr;
}

std::unique_ptr<FrameTap> FrameTap::create(obs_source_t *source, const TapConfig &config, std::string &error)
{
	if (!source) {
		error = "No source.";
		return nullptr;
	}
	TapConfig c = config;
	if (!c.fps_num || !c.fps_den) {
		c.fps_num = 30;
		c.fps_den = 1;
	}
	obs_source_t *leaf = find_leaf(source);
	if (!leaf) {
		error = "The source is not one camera picture, and has no single active one inside.";
		return nullptr;
	}
	auto core = std::make_shared<Core>(c);
	bool ok = core->start(source, leaf, error);
	obs_source_release(leaf);
	if (!ok) {
		core->stop();
		return nullptr;
	}
	return std::unique_ptr<FrameTap>(new FrameTapImpl(std::move(core)));
}

} // namespace ntjc
