#include "measure.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <media-io/video-frame.h>
#include <util/platform.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#include "encoders.hpp"
#include "sysinfo.hpp"
#include "text.hpp"

// util/threading.h does not compile with mingw, and this is the only thing that is used from it.
extern "C" void os_set_thread_name(const char *name);

namespace ntj::doctor {

namespace {

// ------------------------------------------------------------ the output that throws everything away

struct NullCount {
	std::atomic<uint64_t> packets{0};
	std::atomic<uint64_t> bytes{0};
};

struct NullOutput {
	obs_output_t *output = nullptr;
	NullCount *count = nullptr;
};


const char *null_name(void *)
{
	return "NTJ Doctor (throws the packets away)";
}

void *null_create(obs_data_t *settings, obs_output_t *output)
{
	auto *d = new NullOutput;
	d->output = output;
	d->count = reinterpret_cast<NullCount *>(static_cast<uintptr_t>(obs_data_get_int(settings, "count")));
	return d;
}

void null_destroy(void *data)
{
	delete static_cast<NullOutput *>(data);
}

bool null_start(void *data)
{
	auto *d = static_cast<NullOutput *>(data);
	if (!obs_output_can_begin_data_capture(d->output, 0))
		return false;
	if (!obs_output_initialize_encoders(d->output, 0))
		return false;
	return obs_output_begin_data_capture(d->output, 0);
}

void null_stop(void *data, uint64_t)
{
	obs_output_end_data_capture(static_cast<NullOutput *>(data)->output);
}

void null_packet(void *data, encoder_packet *packet)
{
	auto *d = static_cast<NullOutput *>(data);
	if (packet && packet->type == OBS_ENCODER_VIDEO && d->count) {
		d->count->packets++;
		d->count->bytes += packet->size;
	}
}

std::once_flag g_registered;

// Every plugin carries its own copy of this module, and OBS knows an output only once by its id. So the id carries
// the address of something in this copy.
const char *null_output_id()
{
	static const std::string id = "ntj_doctor_null_output_" + std::to_string(reinterpret_cast<uintptr_t>(&g_registered));
	return id.c_str();
}

void register_null_output_once()
{
	std::call_once(g_registered, [] {
		obs_output_info info = {};
		info.id = null_output_id();
		info.flags = OBS_OUTPUT_VIDEO | OBS_OUTPUT_ENCODED;
		info.get_name = null_name;
		info.create = null_create;
		info.destroy = null_destroy;
		info.start = null_start;
		info.stop = null_stop;
		info.encoded_packet = null_packet;
		obs_register_output(&info);
	});
}

// ------------------------------------------------------------ moving pictures

// A few pictures in NV12 that differ from each other the way a camera's do: a moving gradient, bars that slide, and
// a slight noise that changes every time. They are made once, so that the feeding costs only a copy. The noise is
// slight: a camera's grain is much weaker than random noise, which no encoder can predict and which costs far more.
class Pictures {
public:
	Pictures(int width, int height, int count, const std::atomic<bool> &cancel) : w_(width), h_(height)
	{
		uint32_t seed = 2463534242u;
		for (int k = 0; k < count; k++) {
			std::vector<uint8_t> f(static_cast<size_t>(w_) * h_ * 3 / 2);
			for (int y = 0; y < h_; y++) {
				if ((y & 63) == 0 && cancel)
					return; // the caller sees that it was cancelled
				uint8_t *row = &f[static_cast<size_t>(y) * w_];
				for (int x = 0; x < w_; x++) {
					seed ^= seed << 13;
					seed ^= seed >> 17;
					seed ^= seed << 5;
					int base = (x * 3 + y * 2 + k * 11) & 0xFF;
					int bars = (((x + k * 9) / 48) & 1) ? 24 : 0;
					int noise = static_cast<int>(seed & 0x3);
					row[x] = static_cast<uint8_t>(std::min(235, 16 + base * 200 / 255 + bars + noise));
				}
			}
			uint8_t *uv = &f[static_cast<size_t>(w_) * h_];
			for (int y = 0; y < h_ / 2; y++) {
				for (int x = 0; x < w_; x += 2) {
					uv[static_cast<size_t>(y) * w_ + x] = static_cast<uint8_t>(64 + ((x / 2 + k * 5) & 0x3F));
					uv[static_cast<size_t>(y) * w_ + x + 1] = static_cast<uint8_t>(96 + ((y + k * 3) & 0x3F));
				}
			}
			frames_.push_back(std::move(f));
		}
	}

	size_t count() const { return frames_.size(); }

	void copy_to(size_t index, const video_frame &out) const
	{
		const std::vector<uint8_t> &f = frames_[index % frames_.size()];
		const uint8_t *y = f.data();
		const uint8_t *uv = y + static_cast<size_t>(w_) * h_;
		for (int row = 0; row < h_; row++)
			std::memcpy(out.data[0] + static_cast<size_t>(row) * out.linesize[0], y + static_cast<size_t>(row) * w_,
				    static_cast<size_t>(w_));
		for (int row = 0; row < h_ / 2; row++)
			std::memcpy(out.data[1] + static_cast<size_t>(row) * out.linesize[1], uv + static_cast<size_t>(row) * w_,
				    static_cast<size_t>(w_));
	}

private:
	int w_, h_;
	std::vector<std::vector<uint8_t>> frames_;
};

bool sleep_checking(int ms, const std::atomic<bool> &cancel)
{
	int64_t end = static_cast<int64_t>(os_gettime_ns() / 1000000) + ms;
	while (static_cast<int64_t>(os_gettime_ns() / 1000000) < end) {
		if (cancel)
			return false;
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
	return !cancel;
}

// True while OBS streams or records. Both only read a flag.
bool obs_is_busy()
{
	return obs_frontend_streaming_active() || obs_frontend_recording_active();
}

} // namespace

void prepare_measuring()
{
	register_null_output_once();
}

double idle_core_ns_per_s(int ms, const std::atomic<bool> &cancel)
{
	uint64_t cpu0 = process_cpu_ns();
	uint64_t t0 = os_gettime_ns();
	sleep_checking(ms, cancel);
	uint64_t cpu1 = process_cpu_ns();
	uint64_t t1 = os_gettime_ns();
	if (t1 <= t0 || cpu1 < cpu0)
		return 0;
	return static_cast<double>(cpu1 - cpu0) / (static_cast<double>(t1 - t0) / 1e9);
}

Measurement measure_one(const MeasureConfig &cfg, int duration_ms, double idle_ns_per_s, const std::atomic<bool> &cancel)
{
	Measurement m;
	m.encoder = cfg.encoder;
	m.preset = cfg.preset.empty() ? trial_preset(cfg.encoder) : cfg.preset;
	m.width = cfg.width;
	m.height = cfg.height;
	m.fps = cfg.fps;
	const EncodeSetup setup = setup_of(cfg);
	m.rate_control = setup.rate_control;
	m.quality = setup.quality;
	m.bframes = setup.bframes;
	m.profile = setup.profile;
	m.threads = setup.threads;
	m.bitrate_kbps = setup.bitrate_kbps;

	// An encoder needs even sizes in NV12.
	int width = cfg.width & ~1, height = cfg.height & ~1;
	const char *id = obs_encoder_id(cfg.encoder);
	if (!can_measure(cfg.encoder)) {
		m.reason = "not tried: this encoder cannot be tried from here without risk to OBS";
		return m;
	}
	if (width < 16 || height < 16 || cfg.fps < 1 || cfg.fps > 240 || !*id ||
	    static_cast<double>(width) * height > kMaxMeasuredPixels) {
		m.reason = "the setting is not one that can be tried";
		return m;
	}
	bool known = false;
	const char *type;
	for (size_t i = 0; obs_enum_encoder_types(i, &type); i++) {
		if (std::strcmp(type, id) == 0)
			known = true;
	}
	if (!known) {
		m.reason = "this OBS does not have the encoder";
		return m;
	}
	register_null_output_once();

	std::unique_ptr<Pictures> pictures;
	try {
		pictures = std::make_unique<Pictures>(width, height, 6, cancel);
	} catch (const std::bad_alloc &) {
		m.reason = "not enough memory for the test pictures";
		return m;
	}
	if (cancel) {
		m.reason = "cancelled";
		return m;
	}

	// Before anything is opened: the threads that OBS starts for the test (its video thread, the encoder's) must
	// be found by the scope to lower them.
	LowPriorityScope low;

	video_output_info voi = {};
	voi.name = "ntj-doctor";
	voi.format = VIDEO_FORMAT_NV12;
	voi.fps_num = static_cast<uint32_t>(cfg.fps);
	voi.fps_den = 1;
	voi.width = static_cast<uint32_t>(width);
	voi.height = static_cast<uint32_t>(height);
	voi.cache_size = 6;
	voi.colorspace = VIDEO_CS_709;
	voi.range = VIDEO_RANGE_PARTIAL;
	video_t *video = nullptr;
	if (video_output_open(&video, &voi) != VIDEO_OUTPUT_SUCCESS || !video) {
		m.reason = "OBS could not open a video output for the test";
		return m;
	}

	NullCount count;
	obs_encoder_t *encoder = nullptr;
	obs_output_t *output = nullptr;
	bool started = false;

	obs_data_t *es = obs_data_create();
	EncoderSettings settings = encoder_settings(cfg.encoder, m.preset, setup);
	for (auto &kv : settings.strings)
		obs_data_set_string(es, kv.first.c_str(), kv.second.c_str());
	for (auto &kv : settings.ints)
		obs_data_set_int(es, kv.first.c_str(), kv.second);
	encoder = obs_video_encoder_create(id, "ntj-doctor-encoder", es, nullptr);
	obs_data_release(es);

	if (!encoder) {
		m.reason = "OBS could not create the encoder (no usable device or driver)";
	} else {
		obs_encoder_set_video(encoder, video);
		obs_data_t *os = obs_data_create();
		obs_data_set_int(os, "count", static_cast<long long>(reinterpret_cast<uintptr_t>(&count)));
		output = obs_output_create(null_output_id(), "ntj-doctor-output", os, nullptr);
		obs_data_release(os);
		if (!output) {
			m.reason = "OBS could not create the test output";
		} else {
			obs_output_set_video_encoder(output, encoder);
			started = obs_output_start(output);
			if (!started) {
				const char *e = obs_output_get_last_error(output);
				if (!e || !*e)
					e = obs_encoder_get_last_error(encoder);
				m.reason = e && *e ? redact(clean_text(e, 160)) : "the encoder did not start";
			}
		}
	}

	if (started) {
		low.lower_new_threads();
		const uint64_t interval = 1000000000ull / static_cast<uint64_t>(cfg.fps);
		const uint64_t start_ns = os_gettime_ns();
		const uint64_t deadline = start_ns + static_cast<uint64_t>(duration_ms) * 1000000ull;
		uint64_t next = start_ns;
		uint64_t fed = 0;
		bool lowered_again = false;
		bool stopped_for_obs = false;

		bool first_seen = false;
		uint64_t first_cpu = 0, first_feeder = 0, first_ns = 0, first_packets = 0;

		for (;;) {
			uint64_t now = os_gettime_ns();
			if (cancel || now >= deadline)
				break;
			if ((fed & 7) == 0 && obs_is_busy()) {
				stopped_for_obs = true;
				break;
			}
			if (!lowered_again && now - start_ns > 150000000ull) {
				low.lower_new_threads();
				lowered_again = true;
			}
			if (!first_seen && count.packets.load() >= 1) {
				first_seen = true;
				first_cpu = process_cpu_ns();
				first_feeder = thread_cpu_ns();
				first_ns = now;
				first_packets = count.packets.load();
			}
			if (!first_seen && now - start_ns > 1500000000ull)
				break; // nothing comes out
			if (now < next) {
				uint64_t wait = std::min<uint64_t>(next - now, 5000000ull);
				std::this_thread::sleep_for(std::chrono::nanoseconds(wait));
				continue;
			}
			video_frame frame = {};
			if (video_output_lock_frame(video, &frame, 1, start_ns + fed * interval)) {
				pictures->copy_to(static_cast<size_t>(fed), frame);
				video_output_unlock_frame(video);
			}
			fed++;
			next += interval;
			if (next + 5 * interval < now)
				next = now; // the PC is far behind; do not try to catch up
		}

		const uint64_t end_ns = os_gettime_ns();
		const uint64_t end_cpu = process_cpu_ns();
		const uint64_t end_feeder = thread_cpu_ns();
		const uint64_t packets = count.packets.load();

		if (cancel || stopped_for_obs) {
			m.reason = stopped_for_obs ? "OBS started streaming or recording" : "cancelled";
		} else if (packets == 0) {
			m.reason = "no picture came out of the encoder in " + std::to_string((end_ns - start_ns) / 1000000) + " ms";
		} else {
			m.works = true;
			uint64_t counted = packets - first_packets;
			// The idle load holds whatever else OBS does all the time, cameras that are received among it.
			if (first_seen && counted >= 1 && end_ns > first_ns && end_cpu >= first_cpu) {
				double wall_s = static_cast<double>(end_ns - first_ns) / 1e9;
				double used_ns = static_cast<double>(end_cpu - first_cpu) - static_cast<double>(end_feeder - first_feeder) -
						 idle_ns_per_s * wall_s;
				m.core_ms_per_frame = std::max(0.0, used_ns) / static_cast<double>(counted) / 1e6;
			}
		}
	}

	// Put everything away, in the order that libobs needs.
	if (output) {
		if (started)
			obs_output_stop(output);
		for (int i = 0; i < 100 && obs_output_active(output); i++)
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		obs_output_release(output);
	}
	if (encoder)
		obs_encoder_release(encoder);
	video_output_stop(video);
	video_output_close(video);
	return m;
}

// ------------------------------------------------------------ the thread

struct Measurer::Impl {
	mutable std::mutex mx;
	std::condition_variable cv;
	Progress progress;
	bool thread_done = true;
	std::atomic<bool> cancel{false};
	std::string cancel_why; // guarded by mx

	std::mutex thread_mx;
	std::thread thread;
	OnChange on_change;
	OnResults on_results;
	std::chrono::steady_clock::time_point last_notify;
};

namespace {

std::mutex g_registry_mx;
std::vector<std::weak_ptr<Measurer::Impl>> g_live;
std::vector<std::thread> g_retired;

void retire(std::thread &t)
{
	if (!t.joinable())
		return;
	std::lock_guard<std::mutex> lk(g_registry_mx);
	g_retired.push_back(std::move(t));
}

void notify(Measurer::Impl &impl, bool force)
{
	auto now = std::chrono::steady_clock::now();
	if (!force && now - impl.last_notify < std::chrono::milliseconds(300))
		return;
	impl.last_notify = now;
	if (impl.on_change)
		impl.on_change();
}

void set_progress(Measurer::Impl &impl, const std::function<void(Measurer::Progress &)> &edit)
{
	std::lock_guard<std::mutex> lk(impl.mx);
	edit(impl.progress);
}

void run(const std::shared_ptr<Measurer::Impl> &implp, MeasurePlan plan)
{
	Measurer::Impl &impl = *implp;
	using State = Measurer::Progress::State;
	LowPriorityScope low;
	const auto begin = std::chrono::steady_clock::now();
	auto elapsed_ms = [&] {
		return static_cast<int>(
			std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count());
	};

	std::vector<Measurement> results;
	std::string end_text;
	State end_state = State::Finished;

	set_progress(impl, [&](Measurer::Progress &p) { p.text = "Listening to the PC while it is idle"; });
	notify(impl, true);
	double idle = idle_core_ns_per_s(plan.timing.baseline_ms, impl.cancel);

	for (size_t i = 0; i < plan.configs.size(); i++) {
		if (impl.cancel) {
			end_state = State::Cancelled;
			break;
		}
		if (elapsed_ms() + plan.timing.overhead_ms >= plan.timing.hard_limit_ms) {
			end_text = "Stopped at the time limit; " + std::to_string(plan.configs.size() - i) + " steps were left out.";
			break;
		}
		const MeasureConfig &c = plan.configs[i];
		set_progress(impl, [&](Measurer::Progress &p) {
			p.step = static_cast<int>(i) + 1;
			p.steps = static_cast<int>(plan.configs.size());
			p.text = (c.trial ? "Trying " : "Measuring ") + c.label;
		});
		notify(impl, true);
		int ms = c.trial ? plan.timing.trial_ms : plan.timing.config_ms;
		ms = std::min(ms, std::max(200, plan.timing.hard_limit_ms - elapsed_ms() - plan.timing.overhead_ms));
		Measurement m = measure_one(c, ms, idle, impl.cancel);
		if (impl.cancel) {
			end_state = State::Cancelled;
			break;
		}
		if (!m.works && m.reason == "OBS started streaming or recording") {
			end_state = State::Cancelled;
			end_text = "Stopped because OBS started streaming or recording. Nothing was kept.";
			break;
		}
		blog(LOG_INFO, "[ntj-doctor] %s: %s%s%s", c.label.c_str(), m.works ? "works" : "does not work",
		     m.works ? "" : ", ", m.works ? "" : m.reason.c_str());
		results.push_back(m);
		set_progress(impl, [&](Measurer::Progress &p) { p.results = results; });
		notify(impl, false);
	}

	if (end_state == State::Cancelled) {
		if (end_text.empty()) {
			std::lock_guard<std::mutex> lk(impl.mx);
			end_text = impl.cancel_why.empty() ? "Cancelled. Nothing was kept." : impl.cancel_why;
		}
	} else {
		if (impl.on_results)
			impl.on_results(results);
		if (end_text.empty())
			end_text = "Done in " + fmt_number(elapsed_ms() / 1000.0, 1) + " seconds.";
		const std::string note = receiving_note(plan.receiving);
		if (!note.empty())
			end_text += " " + note;
	}
	// The window must see "done" together with the last picture of it: running() is asked when it draws.
	{
		std::lock_guard<std::mutex> lk(impl.mx);
		impl.progress.state = end_state;
		impl.progress.text = end_text;
		impl.progress.results = end_state == State::Cancelled ? std::vector<Measurement>() : results;
		impl.thread_done = true;
	}
	impl.cv.notify_all();
	notify(impl, true);
}

} // namespace

Measurer::Measurer() : impl_(std::make_shared<Impl>())
{
	std::lock_guard<std::mutex> lk(g_registry_mx);
	g_live.erase(std::remove_if(g_live.begin(), g_live.end(), [](const std::weak_ptr<Impl> &w) { return w.expired(); }),
		     g_live.end());
	g_live.push_back(impl_);
}

Measurer::~Measurer()
{
	Impl &impl = *impl_;
	// After this nobody is told anything any more.
	impl.cancel = true;
	std::lock_guard<std::mutex> tl(impl.thread_mx);
	if (!impl.thread.joinable())
		return;
	if (impl.thread.get_id() == std::this_thread::get_id()) {
		// The last reference to the window went away on the measuring thread itself.
		retire(impl.thread);
		return;
	}
	bool done;
	{
		std::unique_lock<std::mutex> lk(impl.mx);
		done = impl.cv.wait_for(lk, std::chrono::seconds(2), [&] { return impl.thread_done; });
	}
	if (done)
		impl.thread.join();
	else
		retire(impl.thread);
}

bool Measurer::start(const MeasurePlan &plan, OnChange on_change, OnResults on_results, std::string &why)
{
	Impl &impl = *impl_;
	if (plan.configs.empty()) {
		why = "There is nothing to measure.";
		return false;
	}
	{
		std::lock_guard<std::mutex> lk(impl.mx);
		if (!impl.thread_done) {
			why = "A measurement is already running.";
			return false;
		}
	}
	std::lock_guard<std::mutex> tl(impl.thread_mx);
	if (impl.thread.joinable())
		impl.thread.join(); // the last run has ended
	impl.cancel = false;
	{
		std::lock_guard<std::mutex> lk(impl.mx);
		impl.cancel_why.clear();
	}
	impl.on_change = std::move(on_change);
	impl.on_results = std::move(on_results);
	impl.last_notify = std::chrono::steady_clock::time_point();
	{
		std::lock_guard<std::mutex> lk(impl.mx);
		impl.progress = Progress();
		impl.progress.state = Progress::State::Running;
		impl.progress.steps = static_cast<int>(plan.configs.size());
		impl.thread_done = false;
	}
	auto self = impl_;
	impl.thread = std::thread([self, plan] {
		os_set_thread_name("ntj-doctor-meas"); // Linux keeps 15 characters
		run(self, plan);
	});
	return true;
}

void Measurer::cancel(const std::string &why)
{
	if (!why.empty()) {
		std::lock_guard<std::mutex> lk(impl_->mx);
		if (impl_->cancel_why.empty())
			impl_->cancel_why = why;
	}
	impl_->cancel = true;
}

bool Measurer::running() const
{
	std::lock_guard<std::mutex> lk(impl_->mx);
	return !impl_->thread_done;
}

Measurer::Progress Measurer::progress() const
{
	std::lock_guard<std::mutex> lk(impl_->mx);
	return impl_->progress;
}

void Measurer::shutdown()
{
	std::vector<std::shared_ptr<Impl>> live;
	{
		std::lock_guard<std::mutex> lk(g_registry_mx);
		for (auto &w : g_live) {
			if (auto s = w.lock())
				live.push_back(s);
		}
	}
	for (auto &s : live)
		s->cancel = true;
	for (auto &s : live) {
		std::lock_guard<std::mutex> tl(s->thread_mx);
		if (s->thread.joinable() && s->thread.get_id() != std::this_thread::get_id())
			s->thread.join();
	}
	std::vector<std::thread> retired;
	{
		std::lock_guard<std::mutex> lk(g_registry_mx);
		retired.swap(g_retired);
		g_live.clear();
	}
	for (auto &t : retired) {
		if (t.joinable())
			t.join();
	}
}

} // namespace ntj::doctor
