#include "session.hpp"

#include <atomic>
#include <chrono>
#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <graphics/graphics.h>
#include <obs.h>
#include <util/platform.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <obs-frontend-api.h>
#elif defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#endif

#include "frame_tap.hpp"
#include "multiview.hpp"
#include "own_sound.hpp"
#include "platform/threads.hpp"
#include "safe_file.hpp"
#include "switch_log_obs.hpp"
#include "version.hpp"

#define LOG(level, fmt, ...) blog(level, "[ntj-obs-capture] " fmt, ##__VA_ARGS__)

namespace ntjc {
namespace session {

namespace {

using Clock = std::chrono::steady_clock;

// Does OBS stream or record now? Set from OBS's events (and from its state at the start), under a mutex that the guard
// holds while it reads OBS's main video: OBS cannot change its video settings while it streams or records, and
// obs_get_video() has no main video to give while it does that. The guard therefore only looks while this says yes.
std::mutex g_state_mx;
bool g_obs_streaming = false, g_obs_recording = false;

bool other_stream_active()
{
	bool active = false;
	obs_enum_outputs(
		[](void *p, obs_output_t *o) {
			if ((obs_output_get_flags(o) & OBS_OUTPUT_SERVICE) && obs_output_active(o))
				*(bool *)p = true;
			return true;
		},
		&active);
	return active;
}

// OBS is closing (its EXIT event). The threads of this file that outlive the event (the box threads, a session that was given
// up) must not touch libobs any more: obs_shutdown frees its core while the process still runs for a moment. Every use of
// libobs by those threads goes through ObsUse, and begin_shutdown waits for the ones that are inside.
std::mutex g_use_mx;
std::condition_variable g_use_cv;
bool g_closing = false;
int g_in_obs = 0;
std::string g_unshown_path, g_unshown_text; // texts that never got a box before OBS closed; under g_box_mx

struct ObsUse {
	bool ok = false;
	ObsUse()
	{
		std::lock_guard<std::mutex> lk(g_use_mx);
		if (!g_closing) {
			g_in_obs++;
			ok = true;
		}
	}
	~ObsUse()
	{
		if (!ok)
			return;
		std::lock_guard<std::mutex> lk(g_use_mx);
		if (--g_in_obs == 0)
			g_use_cv.notify_all();
	}
};

bool closing()
{
	std::lock_guard<std::mutex> lk(g_use_mx);
	return g_closing;
}

bool streaming_now()
{
	{
		std::lock_guard<std::mutex> lk(g_state_mx);
		if (g_obs_streaming)
			return true;
	}
	ObsUse use; // another plugin's stream: asked of OBS, which must still be there
	return use.ok && other_stream_active();
}

// Windows shows one box at a time; a text that arrives while one is open waits for the next (BoxQueue). While OBS streams
// a held text is not shown at all, because a box over a live program can take the keyboard (a key meant for OBS would go to
// the box): it waits until no stream runs any more, OBS's own or one of another plugin. Only the taskbar entry of OBS
// flashes meanwhile. On Linux there is no box: the text goes to the debug log at the moment when the box would open.
std::mutex g_box_mx;
BoxQueue g_boxes;

// The watch: a thread that exists only while a held text waits. It looks every 2 s whether a stream still runs. OBS's own
// events would not do: a stream of another plugin (ntj-obs-vertical) ends without one, and OBS's own output is still
// "active" for a moment after its event. All under g_box_mx.
std::thread g_watch;
std::condition_variable g_watch_cv;
bool g_watching = false, g_watch_quit = false;

void open_box(std::string text); // without g_box_mx

void watch_held()
{
	std::unique_lock<std::mutex> lk(g_box_mx);
	while (!g_watch_quit && g_boxes.waiting() && !g_boxes.open()) { // an open box takes what waits, or starts a new watch
		if (g_watch_cv.wait_for(lk, std::chrono::seconds(2), [] { return g_watch_quit; }))
			break;
		lk.unlock();
		const bool live = streaming_now();
		lk.lock();
		if (live || g_watch_quit)
			continue;
		const std::string text = g_boxes.take(false);
		if (text.empty())
			continue;
		lk.unlock();
		open_box(text);
		lk.lock();
	}
	g_watching = false;
}

// Something waits and no box is open: somebody must look when the stream ends. Call with g_box_mx held.
void watch_if_waiting()
{
	if (g_watching || !g_boxes.waiting() || g_boxes.open() || closing())
		return;
	if (g_watch.joinable())
		g_watch.join(); // an earlier one, which has let go of g_box_mx for good
	g_watching = true;
	g_watch_quit = false;
	g_watch = std::thread(watch_held);
}

void open_box(std::string text)
{
	auto show_all = [text] {
		std::string t = text;
		while (!t.empty()) {
#ifdef _WIN32
			int n = MultiByteToWideChar(CP_UTF8, 0, t.c_str(), -1, nullptr, 0);
			std::wstring w(n > 0 ? n : 1, L'\0');
			MultiByteToWideChar(CP_UTF8, 0, t.c_str(), -1, &w[0], n);
			MessageBoxW(nullptr, w.c_str(), L"NTJ Capture", MB_OK | MB_ICONWARNING);
#elif defined(__APPLE__)
			// macOS shows it outside OBS and keeps this thread waiting for the click
			if (CFStringRef message = CFStringCreateWithCString(nullptr, t.c_str(), kCFStringEncodingUTF8)) {
				CFOptionFlags button = 0;
				CFUserNotificationDisplayAlert(0, kCFUserNotificationCautionAlertLevel, nullptr, nullptr, nullptr,
							       CFSTR("NTJ Capture"), message, nullptr, nullptr, nullptr, &button);
				CFRelease(message);
			}
#else
			// Linux has no box without Qt. The text is in the log as a warning, and the side panel shows it.
			LOG(LOG_DEBUG, "box: %s", t.c_str());
#endif
			if (closing()) // OBS is closing: what waits is kept for the next start (begin_shutdown)
				return;
			const bool live = streaming_now();
			std::lock_guard<std::mutex> lk(g_box_mx);
			g_boxes.closed();
			t = g_boxes.take(live);
			if (t.empty())
				watch_if_waiting();
		}
	};
#if defined(_WIN32) || defined(__APPLE__)
	// OBS has no message box for plugins without Qt. A short-lived thread, so that nothing waits for the click.
	std::thread(show_all).detach();
#else
	show_all();
#endif
}

void show_boxes()
{
	if (closing())
		return;
	const bool live = streaming_now();
	std::string text;
	{
		std::lock_guard<std::mutex> lk(g_box_mx);
		text = g_boxes.take(live);
		if (text.empty())
			watch_if_waiting();
	}
	if (!text.empty())
		open_box(text);
}

// Texts that cannot be shown any more because OBS is closing are written to a file and shown at the next start of OBS.
void keep_for_next_start(const std::string &text)
{
	std::lock_guard<std::mutex> lk(g_box_mx);
	if (g_unshown_text.find(text) != std::string::npos)
		return;
	g_unshown_text += (g_unshown_text.empty() ? "" : "\n\n") + text;
	if (!g_unshown_path.empty())
		replace_file(g_unshown_path, g_unshown_text, false); // no log here: OBS may be gone. The caller has logged the text
}

// Tells the owner: the log and, on Windows and macOS, a box and, on Windows, the taskbar entry of OBS, which flashes at once. `hold`: while OBS
// streams the box waits for the end of the stream; which text is held is decided by hold_on_air(Msg) in logic.hpp.
// `log` is false when the caller has the same text in the log already: each warning is there once.
void notify_user(const std::string &text, bool hold, bool log = true)
{
	if (log)
		LOG(LOG_WARNING, "%s", text.c_str());
	if (closing()) {
		keep_for_next_start(text);
		return;
	}
#ifdef _WIN32
	{
		ObsUse use;
		HWND h = use.ok ? (HWND)obs_frontend_get_main_window_handle() : nullptr;
		if (h) {
			FLASHWINFO fi = {};
			fi.cbSize = sizeof(fi);
			fi.hwnd = h;
			fi.dwFlags = FLASHW_TRAY | FLASHW_TIMERNOFG;
			fi.uCount = 3;
			FlashWindowEx(&fi);
		}
	}
#endif
	{
		std::lock_guard<std::mutex> lk(g_box_mx);
		g_boxes.add(text, hold);
	}
	show_boxes();
}

// A raw listener on a video_t that runs on the thread that encodes (x264 is called on it). It lowers
// the priority of that thread once, so that the stream, which OBS renders and encodes, goes first.
struct Priority {
	std::atomic<bool> done{false};
	video_t *video = nullptr;
	static void cb(void *param, video_data *)
	{
		auto *p = (Priority *)param;
		if (p->done.exchange(true))
			return;
		ntj::platform::set_this_thread_low(true);
	}
	void attach(video_t *v)
	{
		video = v;
		video_output_connect(v, nullptr, cb, this);
	}
	void detach()
	{
		if (video)
			video_output_disconnect(video, cb, this);
		video = nullptr;
	}
};

// The canvas of a recorded scene or source does not get the user's source on its channel. A source on a channel of a
// canvas is walked by OBS's audio thread a second time (its sound would be doubled in the stream) and, with ACTIVATE,
// counted as active (a clip would start off air and not restart when the scene goes on air). This private source has no
// children and no sound; it only draws the target, scaled to the size of the file. The target is held with
// obs_source_inc_showing, which starts cameras and browsers without any of that.
struct View {
	obs_source_t *target = nullptr;
	uint32_t out_w = 0, out_h = 0;
	uint32_t divisor = 1;              // the file takes every divisor-th frame of OBS
	LateDraws draws;                   // OBS's drawing thread only
	std::atomic<uint64_t> late{0};     // draws.late(), for the session's thread
};
const char *kViewId = "ntj_capture_view";

const char *view_name(void *) { return "NTJ Capture view"; }
void *view_create(obs_data_t *settings, obs_source_t *)
{
	auto *v = new View;
	v->target = (obs_source_t *)(uintptr_t)obs_data_get_int(settings, "target");
	v->out_w = (uint32_t)obs_data_get_int(settings, "w");
	v->out_h = (uint32_t)obs_data_get_int(settings, "h");
	v->divisor = (uint32_t)obs_data_get_int(settings, "divisor");
	return v;
}
void view_destroy(void *data) { delete (View *)data; }
uint32_t view_w(void *data) { return ((View *)data)->out_w; }
uint32_t view_h(void *data) { return ((View *)data)->out_h; }
void view_render(void *data, gs_effect_t *)
{
	auto *v = (View *)data;
	v->draws.drawn(obs_get_total_frames(), v->divisor); // OBS draws a canvas once for each of its frames, on the thread that counts them
	v->late = v->draws.late();
	uint32_t sw = obs_source_get_width(v->target), sh = obs_source_get_height(v->target);
	if (!sw || !sh)
		return;
	float sx = (float)v->out_w / sw, sy = (float)v->out_h / sh;
	float sc = sx < sy ? sx : sy;
	gs_matrix_push();
	gs_matrix_translate3f((v->out_w - sw * sc) * 0.5f, (v->out_h - sh * sc) * 0.5f, 0.0f);
	gs_matrix_scale3f(sc, sc, 1.0f);
	obs_source_video_render(v->target);
	gs_matrix_pop();
}

obs_data_t *data_from(const EncoderSpec &spec)
{
	obs_data_t *d = obs_data_create();
	for (const Setting &s : spec.settings) {
		if (s.type == Setting::Str)
			obs_data_set_string(d, s.key.c_str(), s.s.c_str());
		else if (s.type == Setting::Int)
			obs_data_set_int(d, s.key.c_str(), s.i);
		else
			obs_data_set_bool(d, s.key.c_str(), s.b);
	}
	return d;
}

bool encoder_registered(const std::string &id)
{
	const char *cur = nullptr;
	for (size_t i = 0; obs_enum_encoder_types(i, &cur); i++) {
		if (id == cur)
			return true;
	}
	return false;
}

struct Item {
	std::string uuid, name, stem, path;
	obs_source_t *src = nullptr;
	bool want_sound = false;
	bool canvas_path = false;
	bool multiview = false; // `src` is our own source that draws the multiview

	std::vector<EncoderSpec> chain; // first choice first; the next one is used when one does not start
	size_t chain_idx = 0;
	std::string encoder;            // the one that records
	std::string codec;              // ... and what it makes ("h264", "hevc")

	ItemState state = ItemState::Waiting;
	std::string reason;
	bool stopping = false;
	bool released = false;
	bool dropped = false;         // nothing of the source is held any more (the file may still be closing)
	bool leaked = false;          // given up: the Item must outlive the program, OBS's threads still point into it
	bool path_checked = false;
	bool waiting_reported = false;
	bool silent = false, silent_boxed = false; // the camera sends no pictures
	std::string silent_since;
	double lost_now = 0;               // percent of the pictures lost in the last second (session thread)
	LossWatch loss;                    // pictures the encoder had no room for (session thread writes, under Session::mx)
	LossMeter meter;                   // what each second of the file lost (session thread)
	bool meter_settled = false;        // the meter counts from the first picture of the file (start_meter, check_loss)
	uint64_t unconverted0 = 0;         // TapStats::unconverted when the file started
	bool cannot_convert = false;       // pictures are lost because OBS cannot convert them, not because the PC is slow (under Session::mx)
	std::atomic<bool> counted_given_up{false}; // raised in g_given_up while the output of a given-up file is still active
	Clock::time_point stop_time;
	uint64_t bytes = 0;
	std::atomic<bool> removed{false};
	bool signal_connected = false;
	std::atomic<int64_t> first_usec{-1}; // OBS's clock (microseconds) at the first picture of the file
	bool packet_cb = false;
	bool slog_started = false, slog_ended = false; // told to the switching log

	std::unique_ptr<FrameTap> tap;
	obs_canvas_t *canvas = nullptr;
	obs_source_t *view = nullptr;
	bool showing = false;
	obs_encoder_t *venc = nullptr;
	obs_encoder_t *aenc = nullptr;
	obs_output_t *out = nullptr;
	std::unique_ptr<OwnSound> sound;
	obs_encoder_t *aenc2 = nullptr;
	Priority prio;
};

void on_removed(void *param, calldata_t *)
{
	((Item *)param)->removed = true;
}

// Outputs that were given up (the disk did not answer) and have not ended yet. While there is one, no new recording
// starts: its folder and probe file would be made on the same disk, on OBS's window thread, which would freeze OBS.
std::atomic<int> g_given_up{0};

void lower_given_up(Item *it)
{
	if (it->counted_given_up.exchange(false))
		g_given_up--;
}

// "deactivate" is the last signal of an output: it comes when the encoders are disconnected and the file is closed (OBS's
// "stop" comes at once, before the work is done).
void on_output_deactivate(void *param, calldata_t *)
{
	lower_given_up((Item *)param);
}

// Called by OBS for every packet of the file, on the encoder's thread: only the first picture is noted.
void first_packet(obs_output_t *, struct encoder_packet *pkt, struct encoder_packet_time *, void *param)
{
	if (!pkt || pkt->type != OBS_ENCODER_VIDEO)
		return;
	int64_t none = -1;
	((Item *)param)->first_usec.compare_exchange_strong(none, pkt->sys_dts_usec);
}

class Session {
public:
	std::mutex mx;
	std::condition_variable cv;
	std::atomic<bool> stop_flag{false};   // somebody asked for the stop
	std::atomic<bool> ending{false};      // teardown has begun (the stop, or the session ended by itself)
	std::atomic<bool> finished{false};
	std::atomic<int64_t> stop_at_ns{0};   // when the stop began, on the steady clock; 0 = not yet
	std::thread thread;
	uint64_t serial = 0; // tells one recording from the next (the side panel's estimate of the disk time)

	static int64_t now_ns()
	{
		return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
	}
	void mark_stop()
	{
		int64_t zero = 0;
		stop_at_ns.compare_exchange_strong(zero, now_ns());
	}
	void request_stop()
	{
		if (slog)
			slog->stop_listening(); // before a new recording can start: the signals are connected for one log at a time
		mark_stop();
		stop_flag = true;
		cv.notify_all();
	}
	bool stopping() const { return stop_flag || ending; }

	// The switching log (src/switch_log_obs.hpp): listens to OBS while the session runs, written by this session's thread.
	std::unique_ptr<switchlog_obs::Log> slog;

	void log_begin()
	{
		if (!cfg.switch_log)
			return;
		switchlog_obs::Params p;
		for (auto &it : items)
			if (it->state != ItemState::Failed && !it->multiview) // the multiview is never on air itself
				p.items.push_back({it->uuid, it->name, obs_source_is_scene(it->src) || obs_source_is_group(it->src)});
		p.plugin_version = NTJ_PLUGIN_VERSION;
		get_obs_outputs(p.streaming, p.recording);
		slog = switchlog_obs::Log::begin(p);
	}
	// The first picture of a file is known (the time that start-times.txt uses).
	void log_started()
	{
		if (!slog)
			return;
		for (auto &it : items) {
			const int64_t f = it->first_usec;
			if (it->slog_started || it->multiview || f < 0)
				continue;
			it->slog_started = true;
			switchlog::File file;
			file.uuid = it->uuid;
			file.file = file_name_of(it->path);
			file.first_ns = (uint64_t)f * 1000ULL;
			file.fps_num = rate.num;
			file.fps_den = rate.den;
			if (it->venc) {
				file.cx = obs_encoder_get_width(it->venc);
				file.cy = obs_encoder_get_height(it->venc);
			}
			slog->file_started(file);
		}
	}
	void log_file_end(Item &it, bool abandon)
	{
		if (!slog || it.slog_ended || it.multiview)
			return;
		if (!it.slog_started)
			log_started(); // a file that ended right after its first picture
		if (!it.slog_started)
			return;
		it.slog_ended = true;
		const uint64_t pictures = it.out ? obs_output_get_total_frames(it.out) : 0;
		const std::string why = abandon ? "the disk did not finish the file" : it.reason.empty() ? "stopped" : it.reason;
		uint64_t ago = 0;
		if (it.stopping) // the file ended when the stop was asked; this is only noticed now
			ago = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - it.stop_time).count();
		slog->file_ended(it.uuid, why, pictures, it.loss.lost(), ago);
	}

	// An Item that was given up must stay in memory: OBS's threads that finish its file still call into it.
	~Session()
	{
		for (auto &it : items)
			if (it->leaked)
				(void)it.release();
	}

	Config cfg;
	std::string dir;
	std::string end_message;
	std::vector<std::unique_ptr<Item>> items;
	Rate rate;
	Codec codec = Codec::H264;
	Quality quality = Quality::Normal;
	std::unique_ptr<MainFeed> feed;
	Guard guard;
	bool guard_base = false;          // `last` is valid (something streamed, or OBS recorded, when it was read)
	double lag_base_per_s = -1;       // lagged frames per second that OBS had before the recording; -1: not known
	double main_fps = 60;
	std::string note; // codec fallback, items over the limit
	std::string info; // for the status only: nothing is wrong, so the side panel does not warn of it
	bool sound_lost = false;
	bool loss_reported = false;       // the one message about lost pictures has been given
	bool loss_waits = false;          // that message is due at `loss_at`, if a file still loses pictures then
	Clock::time_point loss_at;
	GiveWay give_way;                 // the multiview makes room for the other files
	Clock::time_point t_start = Clock::now();
	std::vector<std::pair<std::string, bool>> pending; // texts of files that were lost, shown together; held on air or not
	Clock::time_point pending_since;
	std::string base_dir;                  // OBS's recording folder; the session's own folder is made on the session's thread
	std::atomic<int64_t> free_bytes{-1};   // from the session thread's looks at the disk; the status never asks the disk itself

	// ---------------------------------------------------------------- setup

	// What a scene or a drawn source holds that behaves differently when it is held as "showing" for the whole recording:
	// a browser that shuts down when it is not shown, and a scroll filter. Both restart when the source is shown, and the
	// recording shows it, off air.
	struct Hazard {
		bool browser = false, scroll = false;
	};
	static void hazard_of(obs_source_t *src, Hazard &h)
	{
		const char *id = obs_source_get_id(src);
		if (id && !strcmp(id, "browser_source")) {
			obs_data_t *d = obs_source_get_settings(src);
			if (d && obs_data_get_bool(d, "shutdown"))
				h.browser = true;
			obs_data_release(d);
		}
		obs_source_enum_filters(
			src,
			[](obs_source_t *, obs_source_t *f, void *p) {
				const char *fid = obs_source_get_id(f);
				if (fid && !strcmp(fid, "scroll_filter"))
					((Hazard *)p)->scroll = true;
			},
			&h);
	}
	static void hazard_walk(obs_source_t *, obs_source_t *child, void *p)
	{
		hazard_of(child, *(Hazard *)p);
	}
	static std::string hazard_note(obs_source_t *src, const std::string &name, bool multiview)
	{
		Hazard h;
		auto look = [](obs_source_t *s, void *p) {
			hazard_of(s, *(Hazard *)p);
			obs_source_enum_active_tree(s, hazard_walk, p);
		};
		if (multiview)
			multiview::each_scene(src, look, &h);
		else
			look(src, &h);
		if (!h.browser && !h.scroll)
			return "";
		return "'" + name + "' holds " + (h.browser ? "a browser that shuts down when it is hidden" : "") +
		       (h.browser && h.scroll ? " and " : "") + (h.scroll ? "a scrolling text" : "") +
		       ": while it is recorded it keeps running off air, so on air it may not start from the beginning." +
		       (h.browser ? " In the browser's settings use 'Refresh browser when scene becomes active' instead." : "");
	}

	std::string setup(const Config &c, const std::string &base)
	{
		cfg = c;
		obs_video_info ovi = {};
		if (!obs_get_video_info(&ovi))
			return "OBS has no video yet.";
		rate = record_rate(ovi.fps_num, ovi.fps_den, cfg.fps);
		main_fps = ovi.fps_den ? (double)ovi.fps_num / ovi.fps_den : 60.0;

		codec = codec_from(cfg.codec);
		quality = quality_from(cfg.quality);
		LOG(LOG_INFO, "%u/%u fps (OBS %u/%u), size limit %u, encoder choice '%s'", rate.num, rate.den, ovi.fps_num, ovi.fps_den,
		    cfg.limit, cfg.encoder.c_str());
		if (base.empty())
			return "OBS has no recording folder. Set one in Settings, Output.";

		// What is ticked comes first: nothing is made on the disk for a recording that has nothing to record.
		std::vector<std::string> stems;
		for (const ItemDef &d : cfg.items) {
			obs_source_t *src = obs_get_source_by_uuid(d.uuid.c_str());
			if (!src)
				continue; // belongs to another scene collection
			if (items.size() >= kMaxItems) {
				obs_source_release(src);
				note += (note.empty() ? "" : " ") + std::string("More than 8 items ticked; the rest is not recorded.");
				break;
			}
			auto it = std::make_unique<Item>();
			it->uuid = d.uuid;
			it->src = src;
			it->name = obs_source_get_name(src);
			it->want_sound = d.sound;
			stems.push_back(safe_file_stem(it->name));
			items.push_back(std::move(it));
		}
		// The last one, so that the stream guard ends it before any camera.
		if (cfg.multiview) {
			if (items.size() >= kMaxItems) {
				info = "8 sources are ticked, so the multiview is not recorded.";
				LOG(LOG_INFO, "%s", info.c_str());
			} else if (obs_source_t *src = multiview::create()) {
				auto it = std::make_unique<Item>();
				it->multiview = true;
				multiview::draw_every(src, rate.divisor);
				it->uuid = "multiview";
				it->src = src;
				it->name = multiview::kName;
				stems.push_back(it->name);
				items.push_back(std::move(it));
			} else {
				const std::string m = "The multiview cannot be drawn and is not recorded.";
				if (items.empty() && cfg.items.empty() && cfg.missing.empty() && !cfg.foreign)
					return m;
				LOG(LOG_WARNING, "%s", m.c_str());
				note += (note.empty() ? "" : " ") + m;
			}
			if (cfg.items.empty() && cfg.foreign > 0 && !items.empty())
				note += (note.empty() ? "" : " ") + std::string("Only the multiview is recorded: the ticked sources belong to another scene collection.");
		}
		if (!cfg.missing.empty()) {
			std::string m = "Not found in this scene collection:";
			for (size_t i = 0; i < cfg.missing.size(); i++)
				m += (i ? ", " : " ") + cfg.missing[i];
			m += ". Untick them in the NTJ Capture settings.";
			note += (note.empty() ? "" : " ") + m; // the settings log it
		}
		if (items.empty()) {
			if (!cfg.items.empty() || !cfg.missing.empty())
				return "None of the ticked sources is in this scene collection.";
			if (cfg.foreign > 0)
				return "Nothing is ticked for this scene collection: the sources ticked in the NTJ Capture settings belong to another scene collection (OBS gives every source a new id when a collection is copied). Open the NTJ Capture settings and tick the cameras here. Nothing is recorded.";
			return "No source or scene is ticked in the NTJ Capture settings.";
		}

		// The folder and the probe file are made later, on the session's own thread (prepare_disk): a disk that hangs must not
		// freeze OBS's window, which is the thread that calls this.
		base_dir = base;
		stems = unique_stems(stems);
		for (size_t i = 0; i < items.size(); i++) {
			Item &it = *items[i];
			it.stem = stems[i];
			signal_handler_connect(obs_source_get_signal_handler(it.src), "remove", on_removed, &it);
			it.signal_connected = true;
			// A scene always takes the canvas path (crop, position and every visible item belong to its picture); only a single
			// source is read from memory.
			it.canvas_path = it.multiview || obs_source_is_scene(it.src) || obs_source_is_group(it.src) || !FrameTap::can_tap(it.src);
			Chain ch = encoder_chain(codec, quality, cfg.encoder == "software", !it.canvas_path, encoder_registered);
			it.chain = ch.specs;
			if (!ch.note.empty() && note.find(ch.note) == std::string::npos)
				note += (note.empty() ? "" : " ") + ch.note;
			if (it.canvas_path) {
				std::string h = hazard_note(it.src, it.name, it.multiview);
				if (!h.empty()) {
					LOG(LOG_WARNING, "%s", h.c_str());
					note += (note.empty() ? "" : " ") + h;
				}
			} else {
				TapConfig tc;
				tc.limit = cfg.limit;
				tc.fps_num = rate.num;
				tc.fps_den = rate.den;
				// x264 reads I420 as it is; hardware encoders take NV12, and the first one that starts decides
				tc.prefer_i420 = !it.chain.empty() && it.chain.front().id == "obs_x264";
				std::string err;
				it.tap = FrameTap::create(it.src, tc, err);
				if (!it.tap) {
					it.state = ItemState::Failed;
					it.reason = err.empty() ? "cannot read the pictures of the source" : err;
				}
			}
		}
		return "";
	}

	// Everything that touches the disk before the first file: the folder, the probe file, the free space, the names of the
	// files. Runs on the session's thread, so that a disk that does not answer blocks only that thread. Returns "" or the reason.
	std::string prepare_disk()
	{
		time_t t = time(nullptr);
		tm lt = {};
#ifdef _WIN32
		localtime_s(&lt, &t);
#else
		localtime_r(&t, &lt);
#endif
		std::string name = session_folder_name(lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday, lt.tm_hour, lt.tm_min, lt.tm_sec);
		std::string d = join_path(base_dir, name);
		for (int n = 2; os_file_exists(d.c_str()); n++)
			d = join_path(base_dir, name + " (" + std::to_string(n) + ")");
		if (os_mkdirs(d.c_str()) == MKDIR_ERROR)
			return "Cannot create the folder " + d;
		std::string probe = join_path(d, ".ntj-probe");
		if (!replace_file(probe, "x", false)) {
			os_rmdir(d.c_str());
			return "Cannot write in the folder " + d;
		}
		os_unlink(probe.c_str());
		int64_t free_now = os_get_free_space(d.c_str());
		if (free_now >= 0 && disk_state((uint64_t)free_now) == DiskState::Stop) {
			os_rmdir(d.c_str());
			return "Less than 2 GB of disk space is left (" + format_bytes((uint64_t)free_now) + "). Nothing was started.";
		}

		free_bytes = free_now;
		{
			std::lock_guard<std::mutex> lk(mx);
			dir = d;
		}
		for (auto &itp : items) {
			Item &it = *itp;
			it.path = join_path(dir, it.stem + ".mp4");
			for (int n = 2; os_file_exists(it.path.c_str()); n++) // never overwrite
				it.path = join_path(dir, it.stem + " (" + std::to_string(n) + ").mp4");
		}
		return "";
	}

	// ---------------------------------------------------------------- items

	void set_state(Item &it, ItemState s, const std::string &reason)
	{
		std::lock_guard<std::mutex> lk(mx);
		it.state = s;
		it.reason = reason;
	}

	bool ensure_audio(std::string &err)
	{
		if (feed)
			return true;
		feed = MainFeed::create();
		if (!feed) {
			err = "OBS has no sound output to record from";
			return false;
		}
		return true;
	}

	// Creates what the item needs for video, with the encoder at chain_idx. Returns "" or the reason; a reason
	// that begins with "waiting" is not a failure.
	std::string make_video(Item &it)
	{
		const EncoderSpec &spec = it.chain[it.chain_idx];
		video_t *video = nullptr;
		if (it.canvas_path) {
			if (!it.canvas) {
				uint32_t sw = obs_source_get_width(it.src), sh = obs_source_get_height(it.src);
				Size out = fit_size(sw, sh, cfg.limit);
				if (!out.ok())
					return "waiting for a picture size";
				obs_video_info ovi = {};
				obs_get_video_info(&ovi);
				// the canvas has the size of the file: nothing is drawn bigger than it is written
				ovi.base_width = out.w;
				ovi.base_height = out.h;
				ovi.output_width = out.w;
				ovi.output_height = out.h;
				ovi.output_format = VIDEO_FORMAT_NV12;
				ovi.scale_type = OBS_SCALE_BILINEAR;
				// Neither ACTIVATE nor MIX_AUDIO: a recording changes nothing in the live stream.
				it.canvas = obs_canvas_create_private(("ntj-capture " + it.name).c_str(), &ovi, EPHEMERAL);
				if (!it.canvas || !obs_canvas_get_video(it.canvas))
					return "OBS could not make a canvas for this item";
				obs_data_t *vd = obs_data_create();
				obs_data_set_int(vd, "target", (long long)(uintptr_t)it.src);
				obs_data_set_int(vd, "w", out.w);
				obs_data_set_int(vd, "h", out.h);
				obs_data_set_int(vd, "divisor", rate.divisor);
				it.view = obs_source_create_private(kViewId, "ntj-capture view", vd);
				obs_data_release(vd);
				if (!it.view)
					return "OBS could not make a view for this item";
				obs_source_inc_showing(it.src);
				it.showing = true;
				obs_canvas_set_channel(it.canvas, 0, it.view);
			}
			video = obs_canvas_get_video(it.canvas);
		} else {
			video = it.tap->video();
			if (!video)
				return "waiting for a picture";
		}
		obs_data_t *d = data_from(spec);
		const bool fail_here = !cfg.debug_fail_item.empty() && cfg.debug_fail_item == it.name;
		const char *id = fail_here ? "ntj_no_such_encoder" : spec.id.c_str();
		it.venc = obs_video_encoder_create(id, ("ntj-capture video " + it.name).c_str(), d, nullptr);
		obs_data_release(d);
		if (!it.venc)
			return "the encoder " + std::string(id) + " is not available";
		obs_encoder_set_video(it.venc, video);
		if (it.canvas_path) {
			if (rate.divisor > 1)
				obs_encoder_set_frame_rate_divisor(it.venc, rate.divisor);
		}
		// Only x264 with one thread on an own video_t: that thread does nothing else. Never Quick Sync (one lock shared
		// with the stream's encoder) and never the encode thread of a canvas (it shares a lock with OBS's drawing).
		if (spec.id == "obs_x264" && !it.canvas_path)
			it.prio.attach(video);
		it.encoder = spec.id;
		const char *codec = obs_encoder_get_codec(it.venc);
		it.codec = codec ? codec : "";
		return "";
	}

	// What one try with one encoder made, so that the next encoder can start clean.
	void release_output(Item &it)
	{
		if (!it.out)
			return;
		if (it.packet_cb) {
			obs_output_remove_packet_callback(it.out, first_packet, &it);
			it.packet_cb = false;
		}
		obs_output_release(it.out);
		it.out = nullptr;
	}

	void drop_attempt(Item &it)
	{
		it.prio.detach();
		release_output(it);
		release_encoders(it);
		it.sound.reset();
	}

	void release_encoders(Item &it)
	{
		if (it.venc) {
			obs_encoder_release(it.venc);
			it.venc = nullptr;
		}
		if (it.aenc) {
			obs_encoder_release(it.aenc);
			it.aenc = nullptr;
		}
		if (it.aenc2) {
			obs_encoder_release(it.aenc2);
			it.aenc2 = nullptr;
		}
	}

	// Lets go of everything that belongs to the SOURCE, while the file may still be closing: the tap's filter (and with it
	// the "showing" reference), the own-sound callback, channel 0 of the canvas, the view, the "showing" reference of a
	// canvas item, the remove signal and the source itself. The tap's video_t keeps repeating the last picture, the
	// canvas keeps its video_t (it draws nothing), the sound track gives silence: what the encoder reads stays valid. This
	// is what lets OBS change its scene collection while a file takes long to finish. Safe to call again.
	void drop_source(Item &it)
	{
		if (it.dropped)
			return;
		it.dropped = true;
		if (it.tap)
			it.tap->release_source();
		if (it.sound)
			it.sound->release_source();
		// waits for a draw that is running (OBS holds the channels while it draws), so no draw uses the source afterwards
		if (it.canvas)
			obs_canvas_set_channel(it.canvas, 0, nullptr);
		if (it.view) {
			obs_source_release(it.view);
			it.view = nullptr;
		}
		if (it.multiview && it.src)
			multiview::close(it.src); // its scenes, now and not when OBS destroys the source
		if (it.showing && it.src) {
			obs_source_dec_showing(it.src);
			it.showing = false;
		}
		if (it.signal_connected && it.src) {
			signal_handler_disconnect(obs_source_get_signal_handler(it.src), "remove", on_removed, &it);
			it.signal_connected = false;
		}
		if (it.src) {
			obs_source_release(it.src);
			it.src = nullptr;
		}
	}

	// abandon: the output never finished (it waits for a packet that does not come, or for the disk). Releasing it would wait
	// for ever, so it, its encoders, the Item and what feeds them stay until OBS ends. Only the source is let go of.
	void release_item(Item &it, bool abandon = false)
	{
		if (it.released)
			return;
		it.released = true;
		log_file_end(it, abandon);
		drop_source(it);
		if (abandon && it.out) {
			LOG(LOG_WARNING, "'%s': the file did not finish; its parts stay until OBS closes", it.name.c_str());
			// The output ends by itself when the disk answers again. Until then no new recording starts (see g_given_up).
			it.counted_given_up = true;
			g_given_up++;
			signal_handler_connect(obs_output_get_signal_handler(it.out), "deactivate", on_output_deactivate, &it);
			if (!obs_output_active(it.out))
				lower_given_up(&it); // it ended between the check of the caller and the connect
			{
				const std::string why = "the disk did not finish the file in time, so the end of it may be missing. Leave OBS open and the disk connected until it has finished";
				if (it.state != ItemState::Failed)
					set_state(it, ItemState::Ended, why);
				report("The file of '" + it.name + "' did not finish: " + why + ".");
			}
			// No prio.detach(): it needs the lock of the video_t that the stuck encoder thread holds, and the callback points
			// into this Item.
			(void)it.tap.release();
			(void)it.sound.release();
			it.out = nullptr;
			it.venc = it.aenc = it.aenc2 = nullptr;
			it.canvas = nullptr; // its video_t is still read by the encoder
			it.leaked = true;
			return;
		}
		it.prio.detach();
		release_output(it);
		release_encoders(it);
		it.sound.reset();
		it.tap.reset();
		if (it.canvas) {
			obs_canvas_remove(it.canvas);
			obs_canvas_release(it.canvas);
			it.canvas = nullptr;
		}
	}

	void fail(Item &it, const std::string &why)
	{
		set_state(it, ItemState::Failed, why);
		report("The file of '" + it.name + "' could not be started: " + why, Msg::FileNotStarted);
		release_output(it);
		release_item(it); // a failed item costs nothing from now on
	}

	// Starts the output of one item whose video exists. An encoder that does not start gives way to the next one.
	void start_item(Item &it)
	{
		std::string err;
		if (!ensure_audio(err)) {
			fail(it, err);
			return;
		}
		for (;;) {
			if (stop_flag) { // no more encoders are tried for a recording that is being stopped
				drop_attempt(it);
				return;
			}
			std::string why = make_video(it);
			if (why.empty())
				why = start_output(it);
			if (why.empty()) {
				start_meter(it);
				it.bytes = 0;
				set_state(it, ItemState::Recording, "");
				LOG(LOG_INFO, "'%s' -> %s (%s, %s, %s)", it.name.c_str(), it.path.c_str(),
				    it.canvas_path ? "canvas" : "direct", it.encoder.c_str(),
				    it.aenc2 ? "2 sound tracks" : "1 sound track");
				return;
			}
			if (why.find("waiting") == 0) {
				drop_attempt(it);
				set_state(it, ItemState::Waiting, why);
				return;
			}
			bool next = it.chain_idx + 1 < it.chain.size();
			if (!next) {
				fail(it, why);
				return;
			}
			LOG(LOG_WARNING, "'%s': %s; the next encoder is tried", it.name.c_str(), why.c_str());
			drop_attempt(it);
			it.chain_idx++;
		}
	}

	// The sound and the file of one item. Returns "" or the reason.
	std::string start_output(Item &it)
	{
		if (it.want_sound) {
			it.sound = OwnSound::create(it.src);
			if (it.sound) {
				obs_data_t *d = obs_data_create();
				obs_data_set_int(d, "bitrate", 128);
				it.aenc2 = obs_audio_encoder_create(kAudioEncoderId, ("ntj-capture sound " + it.name).c_str(), d, 0, nullptr);
				obs_data_release(d);
				if (it.aenc2)
					obs_encoder_set_audio(it.aenc2, it.sound->audio());
				else
					it.sound.reset();
			} else {
				LOG(LOG_INFO, "'%s' has no sound of its own; track 1 only", it.name.c_str());
			}
		}
		// Track 1: an AAC encoder of this file alone, so that one file that never gets a picture cannot hold back the others.
		{
			obs_data_t *ad = obs_data_create();
			obs_data_set_int(ad, "bitrate", 160);
			it.aenc = obs_audio_encoder_create(kAudioEncoderId, ("ntj-capture sound 1 " + it.name).c_str(), ad, 0, nullptr);
			obs_data_release(ad);
			if (!it.aenc)
				return "no AAC encoder in this OBS";
			obs_encoder_set_audio(it.aenc, feed->audio());
		}
		// Windows treats names that differ only in the case of a letter like the capital and small E with an acute accent as one file, which unique_stems does not.
		// The files of the items before this one exist by now, so ask again right before this one is made.
		if (!it.path_checked) {
			it.path_checked = true;
			for (int n = 2; os_file_exists(it.path.c_str()); n++)
				it.path = join_path(dir, it.stem + " (" + std::to_string(n) + ").mp4");
		}
		obs_data_t *od = obs_data_create();
		obs_data_set_string(od, "path", it.path.c_str());
		// 32 MB of buffer per file instead of 256: a disk that hangs costs less memory
		obs_data_set_string(od, "muxer_settings", "buffer_size=32");
		const char *out_id = cfg.debug_output_id.empty() ? "mp4_output" : cfg.debug_output_id.c_str();
		it.out = obs_output_create(out_id, ("ntj-capture file " + it.name).c_str(), od, nullptr);
		obs_data_release(od);
		if (!it.out)
			return "OBS has no MP4 output";
		it.first_usec = -1;
		obs_output_add_packet_callback(it.out, first_packet, &it);
		it.packet_cb = true;
		obs_output_set_video_encoder(it.out, it.venc);
		obs_output_set_audio_encoder(it.out, it.aenc, 0);
		if (it.aenc2)
			obs_output_set_audio_encoder(it.out, it.aenc2, 1);
		if (!obs_output_start(it.out)) {
			const char *e = obs_output_get_last_error(it.out);
			return e && *e ? std::string("the file did not start: ") + e : "the file did not start";
		}
		return "";
	}

	void begin_stop(Item &it, const std::string &reason)
	{
		if (it.stopping)
			return;
		check_loss(it, true); // what was lost since the last look, up to this moment
		it.stopping = true;
		it.stop_time = Clock::now();
		if (it.state == ItemState::Recording || it.state == ItemState::Waiting)
			set_state(it, ItemState::Ended, reason);
		else
			set_state(it, it.state, it.reason);
		if (it.out && obs_output_active(it.out))
			obs_output_stop(it.out);
	}

	// start-times.txt: when each file began, for the editor. Taken from the first picture of each file on OBS's clock, so it
	// holds for every encoder and also when no sound is there to line the files up by.
	int times_known = -1;
	bool times_failed = false; // said in the log

	static std::string file_name_of(const std::string &path)
	{
		size_t cut = path.find_last_of("/\\");
		return cut == std::string::npos ? path : path.substr(cut + 1);
	}

	void write_times(bool final)
	{
		int64_t earliest = -1;
		int known = 0;
		for (auto &it : items) {
			int64_t f = it->first_usec;
			if (f >= 0) {
				known++;
				earliest = earliest < 0 ? f : std::min(earliest, f);
			}
		}
		if (!final && known == times_known)
			return;
		times_known = known;
		if (earliest < 0 && !final)
			return;
		const double fps = rate.den ? (double)rate.num / rate.den : 30.0;
		std::string t = "NTJ Capture: when each file begins (the first picture in it). The earliest file is 0.\n"
				"To line the files up in the editor, move each one later by its time.\n\n";
		for (auto &it : items) {
			t += file_name_of(it->path) + ": ";
			int64_t f = it->first_usec;
			if (f >= 0) {
				char buf[96];
				double ms = (double)(f - earliest) / 1000.0;
				std::snprintf(buf, sizeof(buf), "begins %.0f ms (%.1f pictures at %.0f per second) after the first file", ms,
					      ms * fps / 1000.0, fps);
				t += buf;
			} else {
				t += it->state == ItemState::Failed ? "was never started" : "no picture was recorded yet";
			}
			if (final)
				t += it->reason.empty() || it->reason == "stopped" ? "; recorded until the stop" : "; ended: " + it->reason;
			t += "\n";
		}
		// A write that fails (a full disk) leaves the version before it, which has the files that began earlier.
		const bool ok = replace_file(join_path(dir, "start-times.txt"), t, false);
		if (!ok && !times_failed)
			LOG(LOG_WARNING, "start-times.txt cannot be written (disk full?); the times of the files may be missing in it");
		times_failed = !ok;
	}

	// Lost files are collected for two seconds and shown in one box, so that eight files that stop together are one message.
	// The log has the line at once, and only here.
	void report(const std::string &line, Msg kind = Msg::FileLost)
	{
		LOG(LOG_WARNING, "%s", line.c_str());
		if (pending.empty())
			pending_since = Clock::now();
		pending.push_back({line, hold_on_air(kind)});
	}

	void flush_report(bool force)
	{
		if (pending.empty() || (!force && Clock::now() - pending_since < std::chrono::seconds(2)))
			return;
		std::string held, now;
		for (const auto &l : pending) {
			std::string &m = l.second ? held : now;
			m += (m.empty() ? "" : "\n") + l.first;
		}
		pending.clear();
		if (!now.empty())
			notify_user(now, false, false); // a file that could not be started: shown at once, also while OBS streams
		if (!held.empty())
			notify_user(held, true, false);
	}

	static bool is_local_file(obs_source_t *src)
	{
		const char *id = obs_source_get_id(src);
		if (!id || strcmp(id, "ffmpeg_source") != 0)
			return false;
		obs_data_t *d = obs_source_get_settings(src);
		bool local = d && obs_data_get_bool(d, "is_local_file");
		obs_data_release(d);
		return local;
	}

	// A camera that sends nothing is recorded as its last picture. The file is not ended: it can be repaired, and the
	// camera may come back. The status says since when, and a box tells once per outage.
	void check_pictures(Item &it)
	{
		if (!it.tap || it.state != ItemState::Recording || is_local_file(it.src))
			return;
		const uint64_t last = it.tap->stats().last_ns, now = os_gettime_ns();
		if (!last)
			return;
		const uint64_t quiet = now > last ? now - last : 0;
		if (quiet > 5000000000ULL) {
			if (!it.silent) {
				time_t t = time(nullptr) - (time_t)(quiet / 1000000000ULL);
				tm lt = {};
#ifdef _WIN32
				localtime_s(&lt, &t);
#else
				localtime_r(&t, &lt);
#endif
				char buf[16];
				std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", lt.tm_hour, lt.tm_min, lt.tm_sec);
				LOG(LOG_WARNING, "'%s' sends no picture since %s; its file shows the last picture", it.name.c_str(), buf);
				std::lock_guard<std::mutex> lk(mx);
				it.silent = true;
				it.silent_since = buf;
			} else if (!it.silent_boxed && quiet > 10000000000ULL) {
				it.silent_boxed = true;
				report("'" + it.name + "' sends no picture since " + it.silent_since + ". Its file shows the last picture; it goes on when the camera is back.", Msg::CameraQuiet);
			}
		} else if (it.silent && quiet < 1000000000ULL) {
			LOG(LOG_INFO, "'%s' sends pictures again", it.name.c_str());
			std::lock_guard<std::mutex> lk(mx);
			it.silent = it.silent_boxed = false;
		}
	}

	struct CanvasCounters {
		uint64_t now = 0, total = 0, skipped = 0, late = 0;
		double fps = 0;
	};
	bool canvas_counters(const Item &it, CanvasCounters &c)
	{
		video_t *v = it.canvas ? obs_canvas_get_video(it.canvas) : nullptr;
		if (!v || !it.view)
			return false;
		c.late = ((View *)obs_obj_get_data(it.view))->late;
		c.total = video_output_get_total_frames(v);
		c.skipped = video_output_get_skipped_frames(v);
		c.fps = video_output_get_frame_rate(v);
		c.now = os_gettime_ns();
		return true;
	}

	// The file has just been started: the loss meter counts from here, so that the first second, when all the encoders open, is in
	// it. A camera file is counted by events, so this moment is good enough. A canvas file is counted from the clock, and OBS may
	// need a moment to draw the new canvas for the first time: check_loss moves its beginning to the first picture of the file, or
	// that time would look like lost pictures.
	void start_meter(Item &it)
	{
		it.meter = LossMeter();
		it.meter_settled = !it.canvas_path;
		if (!it.canvas_path) {
			const TapStats st = it.tap->stats();
			it.unconverted0 = st.unconverted;
			it.meter.start_camera(st.used, st.lost);
			return;
		}
		CanvasCounters c;
		if (canvas_counters(it, c))
			it.meter.start_canvas(c.now, c.total, c.skipped, c.late);
	}

	// Pictures that the encoder had no room for. x264 that falls behind makes the file repeat the old picture; OBS's main
	// output and the stream notice nothing, so this is the only place that does. Once a second for every file that records, and
	// once more when it stops (`last`: only counted, the end message and the log name it).
	void check_loss(Item &it, bool last = false)
	{
		it.lost_now = 0;
		if (it.state != ItemState::Recording || it.stopping || it.released)
			return;
		LossMeter::Second sec;
		bool cannot_convert = false;
		if (it.canvas_path) {
			if (!it.meter_settled) {
				const int64_t first = it.first_usec;
				if (first < 0)
					return; // the file has no picture yet
				it.meter.start_at((uint64_t)first * 1000ULL);
				it.meter_settled = true;
			}
			CanvasCounters c;
			if (!canvas_counters(it, c))
				return;
			sec = it.meter.update_canvas(c.now, c.total, c.skipped, c.late, c.fps, rate.divisor);
		} else {
			if (!it.tap || !it.tap->video())
				return;
			const TapStats st = it.tap->stats();
			sec = it.meter.update_camera(st.used, st.lost, last);
			cannot_convert = st.unconverted > it.unconverted0;
		}
		if (!sec.valid)
			return;
		if (!cannot_convert && sec.due >= LossWatch::kMinSlots)
			it.lost_now = 100.0 * (double)sec.lost / (double)sec.due;
		bool now_losing;
		{
			std::lock_guard<std::mutex> lk(mx);
			now_losing = it.loss.update(sec.lost, sec.due);
			it.cannot_convert = cannot_convert;
		}
		if (!now_losing || last)
			return;
		char pct[16];
		std::snprintf(pct, sizeof(pct), "%.0f", it.loss.percent());
		LOG(LOG_WARNING, "'%s' loses pictures: %s%% of the pictures of its file were not encoded so far; %s", it.name.c_str(), pct, loss_cause(cannot_convert));
		if (cannot_convert) { // another cause with another cure: said for each camera
			report("PICTURES ARE LOST in the file of '" + it.name + "': " + loss_cause(true) + ", so its file repeats an old picture. Choose another video format (for example NV12 or YUY2) or another size in the properties of the camera, then press Stop now and Start now in the NTJ Capture settings.", Msg::LostPictures);
			return;
		}
		if (loss_reported || loss_waits)
			return; // one message for the whole recording; the status names every file
		loss_waits = true;
		loss_at = Clock::now() + std::chrono::seconds(multiview_can_go() ? 8 : 0); // giving way can be the cure
	}

	static bool records(const Item &it) { return it.state == ItemState::Recording && !it.stopping; }

	// The multiview records, and another file does too.
	bool multiview_can_go() const
	{
		bool multiview = false, others = false;
		for (const auto &it : items)
			if (records(*it))
				(it->multiview ? multiview : others) = true;
		return multiview && others;
	}

	void redraw_multiview(Item &it)
	{
		if (it.multiview && it.src)
			multiview::draw_every(it.src, rate.divisor * (guard.half() ? 2 : 1) * (give_way.half() ? 2 : 1));
	}

	// Once a second, after check_loss of every file.
	void give_way_step()
	{
		Item *mv = nullptr;
		double worst = 0, others = 0;
		std::string names;
		for (auto &it : items) {
			if (!records(*it))
				continue;
			if (it->multiview)
				mv = it.get();
			worst = std::max(worst, it->lost_now);
			if (it->multiview)
				continue;
			others = std::max(others, it->lost_now);
			if (it->lost_now >= LossWatch::kLossyPercent) {
				names += (names.empty() ? "'" : ", '") + it->name + "'";
			}
		}
		if (!mv)
			return;
		switch (give_way.update(worst, others)) {
		case Guard::Action::Half:
			LOG(LOG_WARNING, "pictures are lost: the multiview is redrawn half as often");
			redraw_multiview(*mv);
			break;
		case Guard::Action::Full:
			LOG(LOG_INFO, "no pictures are lost now: the multiview is redrawn at its full rate");
			redraw_multiview(*mv);
			break;
		case Guard::Action::End:
			begin_stop(*mv, "the PC was too slow for all the files");
			notify_user("The file of the multiview was ended: the processor is too slow for all the files, and pictures were lost in the file of " + names +
					    ". The other files go on. If this comes again, untick 'Record the multiview' in the NTJ Capture settings.",
				    hold_on_air(Msg::LostPictures));
			guard.relieve(); // first see whether this helps the stream too, before the guard ends a camera
			// If it does not help, the owner is told that too. "Losing" takes about 10 good seconds to clear.
			loss_waits = !loss_reported;
			loss_at = Clock::now() + std::chrono::seconds(15);
			break;
		default:
			break;
		}
	}

	void report_loss()
	{
		if (!loss_waits || Clock::now() < loss_at)
			return;
		loss_waits = false;
		std::string names;
		for (auto &o : items)
			if (o->loss.losing() && !o->cannot_convert && records(*o))
				names += (names.empty() ? "'" : ", '") + o->name + "'";
		if (names.empty())
			return;
		loss_reported = true;
		report("PICTURES ARE LOST in the file of " + names + ": the processor is too slow for all the files. These files will jerk, and the picture that is missing cannot be brought back. To record fewer: " + untick_advice() + " in the NTJ Capture settings, then press Stop now and Start now (a changed tick counts from the next start).", Msg::LostPictures);
	}

	std::string untick_advice() const
	{
		bool multiview = false, others = false;
		for (const auto &it : items)
			(it->multiview ? multiview : others) = true;
		return what_to_untick(multiview, others);
	}

	void poll_item(Item &it)
	{
		if (it.released)
			return;
		if (it.out) {
			uint64_t b = obs_output_get_total_bytes(it.out);
			std::lock_guard<std::mutex> lk(mx);
			it.bytes = b;
		}
		if (it.stopping)
			return;
		if (it.removed) {
			LOG(LOG_INFO, "'%s' was deleted; its file ends", it.name.c_str());
			begin_stop(it, "the source was deleted");
			return;
		}
		if (it.state == ItemState::Recording) {
			if (it.out && !obs_output_active(it.out)) {
				const char *e = obs_output_get_last_error(it.out);
				std::string why = e && *e ? e : "the file stopped";
				int64_t fr = os_get_free_space(dir.c_str());
				if (!(e && *e) && fr >= 0 && fr < 200 * 1024 * 1024)
					why = "the disk is full";
				else if (!(e && *e) && it.bytes >= 4000000000ULL)
					why = "the file reached 4 GB, which a disk formatted as FAT32 cannot hold (use NTFS or exFAT)";
				check_loss(it, true);
				it.stopping = true;
				it.stop_time = Clock::now();
				set_state(it, ItemState::Ended, why);
				report("The file of '" + it.name + "' stopped: " + why);
			} else {
				const char *n = obs_source_get_name(it.src);
				if (n && it.name != n) {
					LOG(LOG_INFO, "'%s' was renamed to '%s'; the file keeps its name", it.name.c_str(), n);
					std::lock_guard<std::mutex> lk(mx);
					it.name = n;
				}
				check_pictures(it);
			}
		}
	}

	// ---------------------------------------------------------------- the thread

	size_t recording_count()
	{
		size_t n = 0;
		for (auto &it : items)
			if (it->state == ItemState::Recording && !it->stopping)
				n++;
		return n;
	}

	// The counters that the guard counts from: the frames that OBS's drawing thread lagged (every stream needs them, also one of
	// another plugin), and the frames that found no room in the encoder of each live stream. Returns false when nothing streams
	// or records.
	struct Counters {
		uint32_t lagged = 0, total = 0;
		SkippedOf skipped;
	};
	bool read_counters(Counters &c)
	{
		bool live = false;
		{
			// OBS's main video exists only while OBS streams or records; the mutex keeps OBS from resetting it under our hands
			// (see g_state_mx).
			std::lock_guard<std::mutex> lk(g_state_mx);
			if (g_obs_streaming || g_obs_recording) {
				live = true;
				if (video_t *v = obs_get_video())
					c.skipped[v] = video_output_get_skipped_frames(v);
			}
		}
		// The streams of other plugins (ntj-obs-vertical), which have a video of their own. OBS holds its list of outputs
		// locked during the walk, so an output cannot be destroyed under our hands; it holds its encoder, and the owner frees the
		// video only after the output.
		struct Walk {
			SkippedOf *skipped;
			bool found = false;
		} w{&c.skipped};
		obs_enum_outputs(
			[](void *p, obs_output_t *o) {
				auto *w = (Walk *)p;
				if (!(obs_output_get_flags(o) & OBS_OUTPUT_SERVICE) || !obs_output_active(o))
					return true;
				w->found = true;
				obs_encoder_t *e = (obs_output_get_flags(o) & OBS_OUTPUT_ENCODED) ? obs_output_get_video_encoder(o) : nullptr;
				if (video_t *v = e && obs_encoder_active(e) ? obs_encoder_video(e) : nullptr)
					(*w->skipped)[v] = video_output_get_skipped_frames(v);
				return true;
			},
			&w);
		c.lagged = obs_get_lagged_frames();
		c.total = obs_get_total_frames();
		return live || w.found;
	}

	// Counts from now on, and notes the lag that OBS had on its own: a PC that draws in software lags a little without
	// us, and the guard must not take that for something that the files caused.
	void reset_guard_base()
	{
		last = Counters();
		guard_base = read_counters(last);
		if (guard_base && last.total >= 600) // at least ten seconds of frames
			lag_base_per_s = (double)last.lagged / (double)last.total * main_fps;
	}

	Counters last; // at the last look

	void guard_step()
	{
		Counters c;
		if (!read_counters(c)) {
			guard_base = false; // nothing to protect now; counts from the moment a stream or OBS's recording starts again
			return;
		}
		if (!guard_base) {
			guard_base = true;
			last = c;
			return;
		}
		// a counter that went back (OBS resets them) counts from zero
		const uint32_t dl = c.lagged < last.lagged ? c.lagged : c.lagged - last.lagged;
		const uint32_t ds = skipped_since(last.skipped, c.skipped);
		last = c;
		Guard::Load load = guard.classify(dl, ds, lag_base_per_s, main_fps);
		if (cfg.debug_lag)
			load = Guard::Load::Heavy == load ? load : Guard::Load::Bad;
		bool can_half = false;
		for (auto &it : items)
			if ((it->tap || it->multiview) && it->state == ItemState::Recording && !it->stopping)
				can_half = true;
		switch (guard.update(load, can_half, streaming_now())) {
		case Guard::Action::Half:
			LOG(LOG_WARNING, "the stream lags: pictures of the files are updated every second frame%s",
			    guard.sticky() ? " (it lagged again soon after full rate: half rate stays until the recording ends)" : "");
			for (auto &it : items)
				if (it->tap)
					it->tap->set_half_rate(true);
				else // here it saves the drawing, which is what holds OBS up
					redraw_multiview(*it);
			break;
		case Guard::Action::Full:
			LOG(LOG_INFO, "the stream is fine again: full rate");
			for (auto &it : items)
				if (it->tap)
					it->tap->set_half_rate(false);
				else
					redraw_multiview(*it);
			break;
		case Guard::Action::End:
			for (size_t i = items.size(); i > 0; i--) {
				Item &it = *items[i - 1];
				if (it.state == ItemState::Recording && !it.stopping) {
					std::string m = "The stream lags. The file of '" + it.name + "' was ended to protect the stream.";
					begin_stop(it, "ended to protect the stream");
					notify_user(m, hold_on_air(Msg::Guard));
					break;
				}
			}
			break;
		case Guard::Action::GiveUp: {
			std::string m = "The stream still lags although files were ended. The other files go on: the lag does not seem to come from them.";
			notify_user(m, hold_on_air(Msg::Guard));
			std::lock_guard<std::mutex> lk(mx);
			note += (note.empty() ? "" : " ") + m;
			break;
		}
		default:
			break;
		}
	}

	void run()
	{
		const std::string disk_err = prepare_disk();
		if (!disk_err.empty()) {
			// Nothing was started: the sources are let go of, and the owner is told (he pressed the start, or OBS did).
			LOG(LOG_WARNING, "not started: %s", disk_err.c_str());
			end_message = disk_err;
			if (slog)
				slog->stop_listening();
			for (auto &it : items) {
				it->stopping = true;
				release_item(*it);
			}
			notify_user(disk_err, hold_on_air(Msg::NothingRecorded), false);
			ending = true;
			finished = true;
			return;
		}
		LOG(LOG_INFO, "recording into %s", dir.c_str());
		if (slog)
			slog->set_folder(dir);
		const auto t_begin = Clock::now();
		bool batch_done = false;
		// OBS keeps the PC awake only for its own outputs. On this thread, which lives as long as the session.
		os_inhibit_t *inhibit = os_inhibit_sleep_create("NTJ Capture is recording");
		if (inhibit)
			os_inhibit_sleep_set_active(inhibit, true);
		auto next_second = t_begin + std::chrono::seconds(1);
		auto next_disk = t_begin + std::chrono::seconds(5);
		reset_guard_base();
		// ending files does not help when the lag has another cause: after half of them it stops and says so
		guard.set_give_up_after(std::max<int>(2, (int)items.size() / 2));
		for (auto &it : items)
			if (it->state == ItemState::Failed)
				report("The file of '" + it->name + "' could not be started: " + it->reason, Msg::FileNotStarted);

		while (!stop_flag) {
			auto now = Clock::now();
			// the first start: together, when every picture is there, or after 1.5 s
			if (!batch_done) {
				bool ready = true;
				for (auto &it : items) {
					if (it->state != ItemState::Waiting || it->released)
						continue;
					if (it->tap ? !it->tap->video() : (obs_source_get_width(it->src) == 0))
						ready = false;
				}
				if (ready || now - t_begin > std::chrono::milliseconds(1500)) {
					batch_done = true;
					start_batch();
					reset_guard_base(); // the start of our own encoders is not the stream's lag
				}
			} else {
				for (auto &it : items) {
					if (stop_flag)
						break;
					if (it->state == ItemState::Waiting && !it->released && !it->stopping)
						start_item(*it);
				}
			}
			if (feed && feed->overflowed() && !sound_lost) {
				sound_lost = true;
				end_message = "The sound could not be written fast enough; the files were ended so that sound and picture stay in step.";
				notify_user(end_message, hold_on_air(Msg::SoundOverflow));
				break;
			}
			for (auto &it : items)
				poll_item(*it);
			for (auto &it : items)
				finish_if_stopped(*it);
			if (batch_done && now - t_begin > std::chrono::seconds(10)) {
				for (auto &it : items)
					if (it->state == ItemState::Waiting && !it->released && !it->stopping && !it->waiting_reported) {
						it->waiting_reported = true;
						report("'" + it->name + "' has sent no picture for 10 seconds. Its file starts when the first one arrives.", Msg::FileNotStarted);
					}
			}
			flush_report(false);
			if (batch_done) {
				write_times(false);
				log_started();
			}

			if (now >= next_second) {
				next_second = now + std::chrono::seconds(1);
				if (slog)
					slog->tick();
				if (batch_done) {
					for (auto &it : items)
						check_loss(*it);
					give_way_step();
					report_loss();
				}
				if (cfg.guard && batch_done)
					guard_step();
			}
			if (now >= next_disk) {
				next_disk = now + std::chrono::seconds(5);
				if (check_disk())
					break;
			}
			if (batch_done && recording_count() == 0 && all_settled())
				break; // nothing left to record
			std::unique_lock<std::mutex> lk(mx);
			cv.wait_for(lk, std::chrono::milliseconds(100), [&] { return stop_flag.load(); });
		}
		teardown();
		if (inhibit) {
			os_inhibit_sleep_set_active(inhibit, false);
			os_inhibit_sleep_destroy(inhibit);
		}
		finished = true;
	}

	bool all_settled()
	{
		for (auto &it : items)
			if (it->state == ItemState::Waiting && !it->stopping)
				return false;
		return true;
	}

	void start_batch()
	{
		// One after the other: every file has its own sound encoder and starts on its own first picture.
		for (auto &it : items) {
			if (stop_flag) // a stop during the start: no more encoders and files are opened
				return;
			if (it->state == ItemState::Waiting && !it->released) {
				bool ready = it->canvas_path ? obs_source_get_width(it->src) != 0 : (it->tap && it->tap->video());
				if (ready)
					start_item(*it);
			}
		}
		for (auto &it : items)
			if (it->state == ItemState::Waiting)
				LOG(LOG_INFO, "'%s' waits for a picture", it->name.c_str());
	}

	bool check_disk()
	{
		const int64_t now_free = os_get_free_space(dir.c_str());
		if (now_free < 0)
			return false;
		free_bytes = now_free;
		const uint64_t free_bytes_now = (uint64_t)now_free;
		DiskState d = disk_state(free_bytes_now);
		if (d == DiskState::Stop) {
			std::string m = "Recording stopped: less than 2 GB of disk space is left (" + format_bytes(free_bytes_now) + ").";
			end_message = m;
			notify_user(m, hold_on_air(Msg::DiskFull));
			return true;
		}
		if (d == DiskState::Low)
			LOG(LOG_WARNING, "disk space is getting low: %s left", format_bytes(free_bytes_now).c_str());
		return false;
	}

	void finish_if_stopped(Item &it)
	{
		if (!it.stopping || it.released)
			return;
		if (it.out && obs_output_active(it.out)) {
			// The file is not closed yet (a slow disk). It must not keep the source: OBS cannot change its scene collection
			// while a plugin holds one, and it would close itself with its stream.
			if (!it.dropped && Clock::now() - it.stop_time > std::chrono::seconds(1)) {
				LOG(LOG_INFO, "'%s': the file is still closing; the source is let go of", it.name.c_str());
				drop_source(it);
			}
			return;
		}
		uint64_t b = it.out ? obs_output_get_total_bytes(it.out) : it.bytes;
		release_item(it);
		std::lock_guard<std::mutex> lk(mx);
		it.bytes = b;
	}

	void teardown()
	{
		ending = true;
		if (slog) {
			slog->stop_listening();
			log_started(); // a file whose first picture came after the last look is still in the log
		}
		mark_stop();
		for (auto &it : items)
			begin_stop(*it, "stopped");
		// Outputs finish in their own threads. The time is counted from the request to stop, because the handlers of OBS that
		// wait for us count from there (8 s), and it is never shorter than a second.
		const Clock::time_point from(std::chrono::nanoseconds(stop_at_ns.load()));
		const auto deadline = std::max(from + std::chrono::seconds(cfg.stop_wait_s), Clock::now() + std::chrono::seconds(1));
		for (;;) {
			bool busy = false;
			for (auto &it : items) {
				finish_if_stopped(*it);
				if (!it->released)
					busy = true;
			}
			if (!busy)
				break;
			if (Clock::now() > deadline) {
				for (auto &it : items)
					if (!it->released)
						LOG(LOG_WARNING, "'%s' did not finish in time", it->name.c_str());
				LOG(LOG_WARNING, "some files did not finish in %d s; they are ended by force", cfg.stop_wait_s);
				// mp4_output stops only when a packet arrives. signal_stop does not wait for one.
				// The files that are still open are cut where they are: mp4_output's own stop code does not run, so the backlog
				// of their last seconds is missing and the file is not finalised by it. They are named, not "stopped".
				std::vector<Item *> forced;
				for (auto &it : items)
					if (it->out && !it->released && obs_output_active(it->out))
						forced.push_back(it.get());
				for (auto &it : items)
					if (it->out && !it->released)
						obs_output_signal_stop(it->out, OBS_OUTPUT_ERROR);
				auto end2 = Clock::now() + std::chrono::seconds(1);
				while (Clock::now() < end2) {
					bool any = false;
					for (auto &it : items)
						if (it->out && !it->released && obs_output_active(it->out))
							any = true;
					if (!any)
						break;
					std::this_thread::sleep_for(std::chrono::milliseconds(20));
				}
				for (auto &it : items) {
					if (it->released)
						continue;
					it->stopping = true;
					const bool still_open = it->out && obs_output_active(it->out);
					// still open: release_item gives the reason (the disk). Closed by the force: the file is short.
					if (!still_open && std::find(forced.begin(), forced.end(), it.get()) != forced.end()) {
						const std::string why = "the PC was too slow to finish the file in time; the last seconds are missing";
						if (it->state != ItemState::Failed)
							set_state(*it, ItemState::Ended, why);
						report("The file of '" + it->name + "' was cut short: " + why + ".");
					}
					release_item(*it, still_open);
				}
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
		bool abandoned = false;
		for (auto &it : items)
			abandoned = abandoned || it->leaked;
		if (abandoned && feed) {
			// An AAC encoder of a file that did not finish is still connected to the feed, and OBS's threads that finish that
			// file will disconnect it from its audio_t when the disk is back. Closing the audio_t now would free it under them.
			LOG(LOG_WARNING, "the sound feed stays until OBS closes: a file did not finish");
			feed->detach();
			(void)feed.release();
		} else {
			feed.reset(); // after the encoders that read from it
		}
		flush_report(true);
		if (!abandoned) // a disk that hangs would hang this thread too
			write_times(true);
		if (slog)
			slog->end(!abandoned);
		std::string lost;
		for (auto &it : items)
			if ((it->state == ItemState::Failed || it->state == ItemState::Ended) && !it->reason.empty() && it->reason != "stopped")
				lost += "- " + it->name + ": " + it->reason + "\n";
		if (!lost.empty())
			end_message += (end_message.empty() ? "" : "\n") + std::string("Not everything was recorded to the end:\n") + lost;
		std::string pics;
		bool slow = false;
		for (auto &it : items) {
			if (it->loss.ever() || it->loss.percent() >= 1.0) {
				char pct[16];
				std::snprintf(pct, sizeof(pct), "%.0f", it->loss.percent());
				pics += "- " + it->name + ": " + pct + "% of the pictures were not encoded; the file repeats the picture before" +
					(it->cannot_convert ? std::string(" (") + loss_cause(true) + ")" : "") + "\n";
				slow = slow || !it->cannot_convert;
			}
		}
		if (!pics.empty())
			end_message += (end_message.empty() ? "" : "\n") + std::string(slow ? "PICTURES WERE LOST (the processor was too slow):\n" : "PICTURES WERE LOST:\n") + pics;
		for (auto &it : items) {
			LOG(LOG_INFO, "'%s': %s", it->name.c_str(), state_text(it->state, it->bytes, it->reason).c_str());
			if (it->loss.slots()) // always, also 0: a file that jerks can then be told from a camera that sends unevenly
				LOG(LOG_INFO, "'%s': pictures lost: %llu of %llu", it->name.c_str(), (unsigned long long)it->loss.lost(),
				    (unsigned long long)it->loss.slots());
		}
		LOG(LOG_INFO, "session ended");
	}
};

std::mutex g_mx;
std::unique_ptr<Session> g_session;
// Sessions that were stopped and are still finishing their files when the next one starts. Each ends on its own thread.
std::vector<std::unique_ptr<Session>> g_old;
std::string g_last_message;
uint64_t g_serial = 0; // of the last session made
// Sessions that stop_and_wait gave up on (OBS went on without them). Never freed: their threads may still run.
std::vector<Session *> g_lost;

// Joins and removes the sessions that have finished.
void reap_locked()
{
	auto reap = [](std::unique_ptr<Session> &s) {
		if (s->thread.joinable())
			s->thread.join();
		if (!s->end_message.empty())
			g_last_message = s->end_message;
		s.reset();
	};
	for (auto it = g_old.begin(); it != g_old.end();) {
		if ((*it)->finished) {
			reap(*it);
			it = g_old.erase(it);
		} else {
			++it;
		}
	}
	if (g_session && g_session->finished)
		reap(g_session);
}

// A session that has been finishing for longer than its own limit plus a margin is stuck (a disk that hangs).
bool stuck(const Session &s)
{
	const int64_t at = s.stop_at_ns.load();
	return at && Session::now_ns() - at > (int64_t)(s.cfg.stop_wait_s + 2) * 1000000000LL;
}

} // namespace

void register_view_source()
{
	obs_source_info info = {};
	info.id = kViewId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_DO_NOT_DUPLICATE;
	info.get_name = view_name;
	info.create = view_create;
	info.destroy = view_destroy;
	info.get_width = view_w;
	info.get_height = view_h;
	info.video_render = view_render;
	obs_register_source(&info);
}

std::string start(const Config &config, const std::string &base_dir)
{
	std::lock_guard<std::mutex> lk(g_mx);
	{
		std::lock_guard<std::mutex> ul(g_use_mx);
		g_closing = false; // only a test starts after OBS's exit event
	}
	reap_locked();
	if (g_session && !g_session->stopping())
		return "Already recording.";
	// The files of the last recording are still being finished. A new recording does not wait for them: it starts next to
	// them, on its own thread. Not when they are stuck (a disk that hangs would freeze OBS's window while this thread
	// makes the folder), and not with several already finishing.
	size_t finishing = g_old.size() + (g_session ? 1 : 0);
	bool is_stuck = g_session && stuck(*g_session);
	for (auto &o : g_old)
		is_stuck = is_stuck || stuck(*o);
	if (g_given_up.load() > 0) {
		return "The files of the last recording are still being finished: the disk does not answer. Nothing was started, because OBS could freeze while it makes the new folder. Try again when the disk is back.";
	}
	// A session that stop_and_wait gave up on and whose thread has not ended: it hangs (on the disk), and a new folder would hang too.
	for (Session *l : g_lost)
		is_stuck = is_stuck || !l->finished;
	if (is_stuck || finishing >= 3) {
		return "The files of the last recording are still being finished. Try again in a moment.";
	}
	g_last_message.clear();
	auto s = std::make_unique<Session>();
	std::string err = s->setup(config, base_dir); // no disk access in here: the folder is made on the session's thread
	if (!err.empty()) {
		for (auto &it : s->items)
			s->release_item(*it);
		return err;
	}
	s->log_begin();
	s->serial = ++g_serial;
	if (g_session)
		g_old.push_back(std::move(g_session));
	Session *raw = s.get();
	g_session = std::move(s);
	LOG(LOG_INFO, "recording %u item(s) into a new folder in %s", (unsigned)raw->items.size(), base_dir.c_str());
	raw->thread = std::thread([raw] { raw->run(); });
	return "";
}

void stop()
{
	std::lock_guard<std::mutex> lk(g_mx);
	if (g_session)
		g_session->request_stop();
}

void stop_and_wait(int timeout_ms)
{
	{
		std::lock_guard<std::mutex> lk(g_mx);
		if (!g_session && g_old.empty())
			return;
		if (g_session)
			g_session->request_stop();
		for (auto &o : g_old)
			o->request_stop();
	}
	auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
	while (Clock::now() < deadline) {
		{
			std::lock_guard<std::mutex> lk(g_mx);
			reap_locked();
			if (!g_session && g_old.empty())
				return;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	// Do not wait longer: OBS goes on. The objects stay on purpose (their threads still run; a destructor would terminate).
	std::lock_guard<std::mutex> lk(g_mx);
	reap_locked();
	if (g_session || !g_old.empty()) {
		LOG(LOG_WARNING, "the files did not finish in time");
		multiview::close_all(); // it would go on to hold the scenes of the next collection
	}
	if (g_session)
		g_lost.push_back(g_session.get());
	for (auto &o : g_old)
		g_lost.push_back(o.get());
	(void)g_session.release();
	for (auto &o : g_old)
		(void)o.release();
	g_old.clear();
}

// After this the watch does not touch libobs any more, which OBS frees next.
void stop_box_watch()
{
	std::thread t;
	{
		std::lock_guard<std::mutex> lk(g_box_mx);
		g_watch_quit = true;
		t = std::move(g_watch);
	}
	g_watch_cv.notify_all();
	if (t.joinable())
		t.join();
}

void begin_shutdown(const std::string &unshown_path)
{
	{
		std::unique_lock<std::mutex> lk(g_use_mx);
		g_closing = true;
		g_use_cv.wait_for(lk, std::chrono::seconds(3), [] { return g_in_obs == 0; });
	}
	stop_box_watch();
	std::lock_guard<std::mutex> lk(g_box_mx);
	g_unshown_path = unshown_path;
	const std::string waiting = g_boxes.drain();
	if (!waiting.empty() && g_unshown_text.find(waiting) == std::string::npos)
		g_unshown_text += (g_unshown_text.empty() ? "" : "\n\n") + waiting;
	if (g_unshown_text.empty() || unshown_path.empty())
		return;
	const size_t cut = unshown_path.find_last_of("/\\");
	if (cut != std::string::npos)
		os_mkdirs(unshown_path.substr(0, cut).c_str());
	if (!replace_file(unshown_path, g_unshown_text, false))
		LOG(LOG_WARNING, "the messages that were not shown yet cannot be kept for the next start (disk full?): %s", g_unshown_text.c_str());
}

bool active()
{
	std::lock_guard<std::mutex> lk(g_mx);
	reap_locked();
	return g_session && !g_session->stopping();
}

void set_obs_outputs(bool streaming, bool recording)
{
	std::lock_guard<std::mutex> lk(g_state_mx);
	g_obs_streaming = streaming;
	g_obs_recording = recording;
}

void get_obs_outputs(bool &streaming, bool &recording)
{
	std::lock_guard<std::mutex> lk(g_state_mx);
	streaming = g_obs_streaming;
	recording = g_obs_recording;
}

void set_message(const std::string &text)
{
	std::lock_guard<std::mutex> lk(g_mx);
	g_last_message = text;
}

void notify(const std::string &text, bool answers_owner, bool in_log)
{
	notify_user(text, !answers_owner, !in_log);
}

// Losing pictures now: only while the file records. A file that ended (the guard, a full disk) keeps its flag, and must not
// make the headline say "PICTURES ARE LOST" for the rest of the recording.
static bool losing_now(const Item &it)
{
	return it.loss.losing() && it.state == ItemState::Recording && !it.stopping;
}

Health health()
{
	std::lock_guard<std::mutex> lk(g_mx);
	reap_locked();
	Health h;
	Session *sp = g_session ? g_session.get() : nullptr;
	if (!sp)
		return h;
	Session &s = *sp;
	h.active = !s.stopping();
	h.seconds = std::chrono::duration<double>(Clock::now() - s.t_start).count();
	std::lock_guard<std::mutex> lk2(s.mx);
	for (auto &it : s.items) {
		FileHealth f;
		f.name = it->name;
		f.recording = it->state == ItemState::Recording && !it->stopping;
		f.canvas = it->canvas_path;
		f.multiview = it->multiview;
		f.bytes = it->bytes;
		f.lost = it->loss.lost();
		f.slots = it->loss.slots();
		f.losing = losing_now(*it);
		f.ever_lost = it->loss.ever();
		h.files.push_back(f);
	}
	return h;
}

bool panel_facts(PanelFacts &f)
{
	std::unique_lock<std::mutex> lk(g_mx, std::try_to_lock);
	if (!lk.owns_lock())
		return false;
	// No reap_locked: it joins threads. A session that has finished is over, and its end message is the last one.
	f = PanelFacts();
	f.message = g_last_message;
	f.stuck = g_given_up.load() > 0;
	Session *shown = nullptr;
	auto look = [&](Session &s) {
		if (s.finished) { // only now may its end message be read
			if (!s.end_message.empty())
				f.message = s.end_message;
			return;
		}
		shown = &s;
		if (s.stopping()) {
			f.finishing++;
			f.stuck = f.stuck || stuck(s);
		} else {
			f.active = true;
		}
	};
	for (Session *l : g_lost) // given up by stop_and_wait, and still not at their end
		if (!l->finished) {
			f.finishing++;
			f.stuck = true;
		}
	for (auto &o : g_old)
		look(*o);
	if (g_session)
		look(*g_session); // last: its files are the ones shown
	if (!shown)
		return true;
	Session &s = *shown;
	std::unique_lock<std::mutex> lk2(s.mx, std::try_to_lock);
	if (!lk2.owns_lock())
		return false;
	f.session = s.serial;
	f.seconds = std::chrono::duration<double>(Clock::now() - s.t_start).count();
	f.free_bytes = s.free_bytes.load();
	f.preparing = s.dir.empty();
	f.note = s.note;
	for (auto &it : s.items) {
		PanelItem p;
		p.name = it->name;
		p.state = it->state;
		p.reason = it->reason;
		if (it->state == ItemState::Recording) { // written before the state said so
			p.encoder = it->encoder;
			p.codec = it->codec;
		}
		p.silent = it->silent;
		if (p.silent)
			p.silent_since = it->silent_since;
		p.losing = it->loss.losing() && it->state == ItemState::Recording;
		p.ever_lost = it->loss.ever();
		p.cannot_convert = it->cannot_convert;
		p.percent = it->loss.percent();
		p.lost = it->loss.lost();
		p.slots = it->loss.slots();
		p.bytes = it->bytes;
		f.items.push_back(std::move(p));
	}
	return true;
}

std::string last_message()
{
	std::lock_guard<std::mutex> lk(g_mx);
	reap_locked();
	return g_last_message;
}

std::string status()
{
	std::lock_guard<std::mutex> lk(g_mx);
	reap_locked();
	Session *sp = g_session ? g_session.get() : (g_old.empty() ? nullptr : g_old.front().get());
	if (!sp)
		return g_last_message.empty() ? "Not recording." : "Not recording. " + g_last_message;
	Session &s = *sp;
	std::string t;
	if (g_session && !g_old.empty())
		t += "The files of the last recording are still being finished.\n";
	{
		std::lock_guard<std::mutex> lk2(s.mx);
		t += s.stopping() ? "Finishing the files.\n"
				  : s.dir.empty() ? "Preparing the folder.\n"
						  : "Recording into " + s.dir + "\nA changed tick counts from the next start (Stop now, then Start now).\n";
		if (!s.note.empty())
			t += s.note + "\n";
		if (!s.info.empty())
			t += s.info + "\n";
		for (auto &it : s.items)
			if (losing_now(*it) && !it->cannot_convert) {
				t += "PICTURES ARE LOST: the processor is too slow for all these files. In the settings, " + s.untick_advice() + ", then Stop now and Start now.\n";
				break;
			}
		for (auto &it : s.items) {
			char pct[16];
			std::snprintf(pct, sizeof(pct), "%.0f", it->loss.percent());
			t += it->name + ": " + state_text(it->state, it->bytes, it->reason) +
			     (it->state == ItemState::Recording && !it->encoder.empty() ? " [" + it->encoder + "]" : "") +
			     (it->silent ? " - NO PICTURE from the camera since " + it->silent_since : "") +
			     (losing_now(*it) ? std::string(" - PICTURES ARE LOST (") + pct + "% so far): " + loss_cause(it->cannot_convert)
				: it->loss.ever() ? std::string(" - pictures were lost earlier (") + pct + "% in all)" : "") + "\n";
		}
	}
	const int64_t f = s.free_bytes.load(); // from the session's thread: a disk that hangs must not hang the status
	if (f >= 0)
		t += "Free space: " + format_bytes((uint64_t)f) + "\n";
	return t;
}

} // namespace session
} // namespace ntjc

#ifndef _WIN32
// Only for the tests: holds (on) or lets go of a lock of the recorder, to show that the side panel does not wait for it.
// 0: the lock of the sessions (held by a start), 1: the lock of the running session.
extern "C" __attribute__((visibility("default"))) void ntj_capture_test_lock(int which, int on)
{
	using namespace ntjc::session;
	static Session *held = nullptr;
	if (which == 0) {
		if (on)
			g_mx.lock();
		else
			g_mx.unlock();
	} else if (on) {
		std::lock_guard<std::mutex> lk(g_mx);
		held = g_session.get();
		if (held)
			held->mx.lock();
	} else if (held) {
		held->mx.unlock();
		held = nullptr;
	}
}
#endif
