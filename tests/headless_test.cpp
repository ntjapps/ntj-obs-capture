// Loads the built plugin into a real libobs (no window) and records with it.
//
// The frontend API of OBS is the fake one in tests/fake_frontend.cpp (same soname, loaded first). The sources are the
// test camera of obs_bench (an async source like a real camera, so it takes the direct path) and an own source
// that draws (not async, so it takes the canvas path) and plays a tone. The files are checked with ffprobe and
// ffmpeg through tests/verify_media.py.
//
// usage: headless_test <plugin.so> <plugin data dir> <work dir> <verify_media.py>
//        headless_test --child <same>        records until it is killed (used by the kill test)
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <dirent.h>
#include <execinfo.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <graphics/graphics.h>
#include <graphics/vec2.h>
#include <obs-frontend-api.h>
#include <obs.h>
#include <util/base.h>
#include <util/bmem.h>
#include <util/platform.h>

#include "doctor/doctor.hpp"
#include "doctor/section.hpp"
#include "logic.hpp"
#include "obs_bench.hpp"

namespace fs = std::filesystem;

extern "C" {
void fake_set_profile(const char *profile_dir, const char *config_file, const char *mode, const char *simple_dir,
		      const char *adv_dir);
void fake_fire_event(int event);
bool fake_menu(const char *name);
int fake_menu_count(void);
int fake_event_callbacks(void);
int fake_save_callbacks(void);
void fake_save(obs_data_t *data, bool saving);
obs_source_t *fake_properties_source(void);
int fake_properties_opened(void);
void fake_reset(void);
void fake_set_active(bool streaming, bool recording);
void fake_set_collection(const char *name);
}

// ----------------------------------------------------------------------------------------- checks

static int g_pass = 0, g_fail = 0;
static void note(const char *fmt, ...)
{
	if (!*fmt)
		return;
	va_list args;
	va_start(args, fmt);
	std::vprintf(fmt, args);
	va_end(args);
}
#define CHECK(cond, ...)                                                                   \
	do {                                                                               \
		if (cond) {                                                                \
			g_pass++;                                                          \
		} else {                                                                   \
			g_fail++;                                                          \
			std::printf("FAIL line %d: %s  ", __LINE__, #cond);                \
			note("" __VA_ARGS__);                                              \
			std::printf("\n");                                                 \
			std::fflush(stdout);                                               \
		}                                                                          \
	} while (0)

static void step(const char *s)
{
	static const auto start = std::chrono::steady_clock::now(); // the log shows how long each part takes
	std::printf("--- [%.0f s] %s\n", std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), s);
	std::fflush(stdout);
}

static bool wait_until(const std::function<bool()> &f, int timeout_ms)
{
	auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
	while (std::chrono::steady_clock::now() < end) {
		if (f())
			return true;
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
	return f();
}
static void sleep_s(double s)
{
	std::this_thread::sleep_for(std::chrono::milliseconds((int)(s * 1000)));
}

// ------------------------------------------------------------------------------------------- log

static std::mutex g_log_mx;
static std::vector<std::string> g_log;
static int g_canvas_created = 0, g_canvas_destroyed = 0;

static void log_handler(int level, const char *fmt, va_list args, void *)
{
	char buf[2048];
	vsnprintf(buf, sizeof(buf), fmt, args);
	std::string s = buf;
	std::lock_guard<std::mutex> lk(g_log_mx);
	if (s.find("private canvas") != std::string::npos) {
		if (s.find(" created") != std::string::npos)
			g_canvas_created++;
		if (s.find(" destroyed") != std::string::npos)
			g_canvas_destroyed++;
	}
	if (s.find("[ntj-obs-capture]") != std::string::npos || level <= LOG_WARNING) {
		g_log.push_back(s);
		if (g_log.size() < 4000)
			std::printf("    [obs] %s\n", s.c_str());
	}
}

static bool log_has(const std::string &needle, size_t from = 0)
{
	std::lock_guard<std::mutex> lk(g_log_mx);
	for (size_t i = from; i < g_log.size(); i++)
		if (g_log[i].find(needle) != std::string::npos)
			return true;
	return false;
}
static int log_count(const std::string &needle, size_t from = 0)
{
	std::lock_guard<std::mutex> lk(g_log_mx);
	int n = 0;
	for (size_t i = from; i < g_log.size(); i++)
		if (g_log[i].find(needle) != std::string::npos)
			n++;
	return n;
}
static size_t log_mark()
{
	std::lock_guard<std::mutex> lk(g_log_mx);
	return g_log.size();
}

// ----------------------------------------------------------------------------- the drawing source

static std::atomic<int> g_gfx_alive{0};
struct Gfx;
static std::mutex g_gfx_mx;
static std::vector<Gfx *> g_gfx_all;
static std::atomic<int> g_activations_660{0}; // how often the source with the 660 Hz tone was activated by OBS

static int block_of(uint32_t w, uint32_t h)
{
	int b = (int)std::min(h / 18, w / 24) & ~1;
	return b < 2 ? 2 : b;
}

struct Gfx {
	obs_source_t *src = nullptr;
	uint32_t w = 640, h = 360, color = 0xFF0000FF; // ABGR: red
	double hz = 0;
	std::atomic<bool> run{true};
	std::thread tone;
};

static const char *gfx_name(void *) { return "NTJ test drawing"; }

static void *gfx_create(obs_data_t *settings, obs_source_t *source)
{
	auto *g = new Gfx;
	g->src = source;
	g->w = (uint32_t)obs_data_get_int(settings, "width");
	g->h = (uint32_t)obs_data_get_int(settings, "height");
	g->color = (uint32_t)obs_data_get_int(settings, "color");
	g->hz = obs_data_get_double(settings, "tone");
	g_gfx_alive++;
	{
		std::lock_guard<std::mutex> lk(g_gfx_mx);
		g_gfx_all.push_back(g);
	}
	if (g->hz > 0) {
		g->tone = std::thread([g] {
			std::vector<float> l(480), r(480);
			double phase = 0;
			uint64_t ts = os_gettime_ns();
			auto next = std::chrono::steady_clock::now(); // paced by the clock, not by sleeps that add up
			while (g->run) {
				for (int i = 0; i < 480; i++) {
					l[i] = r[i] = (float)(0.3 * std::sin(phase));
					phase += 2 * 3.14159265358979 * g->hz / 48000.0;
				}
				obs_source_audio a = {};
				a.data[0] = (const uint8_t *)l.data();
				a.data[1] = (const uint8_t *)r.data();
				a.frames = 480;
				a.speakers = SPEAKERS_STEREO;
				a.format = AUDIO_FORMAT_FLOAT_PLANAR;
				a.samples_per_sec = 48000;
				a.timestamp = ts;
				obs_source_output_audio(g->src, &a);
				ts += 10000000;
				next += std::chrono::milliseconds(10);
				std::this_thread::sleep_until(next);
			}
		});
	}
	return g;
}

static void gfx_activate(void *data)
{
	auto *g = (Gfx *)data;
	if (g->hz > 650 && g->hz < 670)
		g_activations_660++;
}

static void gfx_destroy(void *data)
{
	auto *g = (Gfx *)data;
	{
		std::lock_guard<std::mutex> lk(g_gfx_mx);
		g_gfx_all.erase(std::remove(g_gfx_all.begin(), g_gfx_all.end(), g), g_gfx_all.end());
	}
	g->run = false;
	if (g->tone.joinable())
		g->tone.join();
	g_gfx_alive--;
	delete g;
}

static uint32_t gfx_w(void *d) { return ((Gfx *)d)->w; }
static uint32_t gfx_h(void *d) { return ((Gfx *)d)->h; }

static std::atomic<int> g_gfx_render_ms{0}; // every draw of a test source takes this long: OBS's own thread lags
static void gfx_render(void *data, gs_effect_t *)
{
	auto *g = (Gfx *)data;
	if (g_gfx_render_ms > 0)
		std::this_thread::sleep_for(std::chrono::milliseconds(g_gfx_render_ms.load()));
	gs_effect_t *solid = obs_get_base_effect(OBS_EFFECT_SOLID);
	gs_eparam_t *color = gs_effect_get_param_by_name(solid, "color");
	gs_technique_t *tech = gs_effect_get_technique(solid, "Solid");
	auto rect = [&](float x, float y, uint32_t w, uint32_t h, uint32_t abgr) {
		gs_effect_set_color(color, abgr);
		gs_matrix_push();
		gs_matrix_translate3f(x, y, 0);
		gs_draw_sprite(nullptr, 0, w, h);
		gs_matrix_pop();
	};
	gs_technique_begin(tech);
	gs_technique_begin_pass(tech, 0);
	// the test colours are written as ABGR (0xFF0000FF is red); gs_effect_set_color wants ARGB
	uint32_t argb = (g->color & 0xFF00FF00u) | ((g->color & 0xFFu) << 16) | ((g->color >> 16) & 0xFFu);
	rect(0, 0, g->w, g->h, argb);
	// the number of OBS's frame, 24 bits, most significant first, white is 1
	uint32_t n = obs_get_total_frames();
	int b = block_of(g->w, g->h);
	for (int bit = 0; bit < 24; bit++)
		rect((float)(bit * b), 0, (uint32_t)b, (uint32_t)b, (n >> (23 - bit)) & 1 ? 0xFFFFFFFF : 0xFF000000);
	gs_technique_end_pass(tech);
	gs_technique_end(tech);
}

static void register_gfx()
{
	obs_source_info info = {};
	info.id = "ntj_test_gfx";
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_CUSTOM_DRAW;
	info.get_name = gfx_name;
	info.create = gfx_create;
	info.destroy = gfx_destroy;
	info.activate = gfx_activate;
	info.get_width = gfx_w;
	info.get_height = gfx_h;
	info.video_render = gfx_render;
	obs_register_source(&info);
}

static obs_source_t *make_gfx(const char *name, uint32_t w, uint32_t h, uint32_t abgr, double tone_hz)
{
	obs_data_t *d = obs_data_create();
	obs_data_set_int(d, "width", w);
	obs_data_set_int(d, "height", h);
	obs_data_set_int(d, "color", abgr);
	obs_data_set_double(d, "tone", tone_hz);
	obs_source_t *s = obs_source_create("ntj_test_gfx", name, d, nullptr);
	obs_data_release(d);
	return s;
}

// ------------------------------------------------------------------- a camera with a busy picture and sound

// What the bench camera does not show: a picture that is hard for x264 (the noise of a dark room, a moving crowd) and a
// microphone. 8 different pictures are made once, so the camera costs little itself; the noise is not the same in two of
// them, so every picture has to be coded in full.
struct Noisy {
	obs_source_t *src = nullptr;
	uint32_t w = 1280, h = 720, fps = 30;
	bool noise = true;
	double hz = 0;
	std::atomic<bool> run{true};
	std::thread video, audio;
};

static const char *noisy_name(void *) { return "NTJ test camera, busy picture"; }

static void *noisy_create(obs_data_t *settings, obs_source_t *source)
{
	auto *n = new Noisy;
	n->src = source;
	n->w = (uint32_t)obs_data_get_int(settings, "width");
	n->h = (uint32_t)obs_data_get_int(settings, "height");
	n->fps = (uint32_t)obs_data_get_int(settings, "fps");
	n->noise = obs_data_get_bool(settings, "noise");
	n->hz = obs_data_get_double(settings, "tone");
	n->video = std::thread([n] {
		const size_t luma = (size_t)n->w * n->h, total = luma * 3 / 2;
		std::vector<std::vector<uint8_t>> pics(8, std::vector<uint8_t>(total));
		uint32_t seed = 12345;
		auto rnd = [&seed] {
			seed = seed * 1664525u + 1013904223u;
			return seed >> 24;
		};
		for (size_t p = 0; p < pics.size(); p++) {
			for (uint32_t y = 0; y < n->h; y++)
				for (uint32_t x = 0; x < n->w; x++) {
					int v = 40 + (int)(x * 120 / n->w) + (int)(((x / 64 + y / 64 + p) & 1) * 30);
					if (n->noise)
						v += (int)(rnd() % 41) - 20;
					pics[p][(size_t)y * n->w + x] = (uint8_t)std::min(235, std::max(16, v));
				}
			for (size_t i = luma; i < total; i += 2) { // NV12 chroma, a little noisy as well
				pics[p][i] = (uint8_t)(112 + (n->noise ? (int)(rnd() % 9) : 0));
				pics[p][i + 1] = (uint8_t)(144 + (n->noise ? (int)(rnd() % 9) : 0));
			}
		}
		float matrix[16], lo[3], hi[3];
		video_format_get_parameters_for_format(VIDEO_CS_709, VIDEO_RANGE_PARTIAL, VIDEO_FORMAT_NV12, matrix, lo, hi);
		obs_source_frame f = {};
		f.width = n->w;
		f.height = n->h;
		f.format = VIDEO_FORMAT_NV12;
		std::memcpy(f.color_matrix, matrix, sizeof(matrix));
		std::memcpy(f.color_range_min, lo, sizeof(lo));
		std::memcpy(f.color_range_max, hi, sizeof(hi));
		f.linesize[0] = f.linesize[1] = n->w;
		auto next = std::chrono::steady_clock::now();
		for (uint32_t c = 0; n->run; c++) {
			next += std::chrono::nanoseconds(1000000000ULL / n->fps);
			std::this_thread::sleep_until(next);
			f.data[0] = pics[c % pics.size()].data();
			f.data[1] = f.data[0] + luma;
			f.timestamp = os_gettime_ns();
			obs_source_output_video(n->src, &f);
		}
	});
	if (n->hz > 0) {
		n->audio = std::thread([n] {
			std::vector<float> l(480), r(480);
			double phase = 0;
			uint64_t ts = os_gettime_ns();
			auto next = std::chrono::steady_clock::now();
			while (n->run) {
				for (int i = 0; i < 480; i++) {
					l[i] = r[i] = (float)(0.3 * std::sin(phase));
					phase += 2 * 3.14159265358979 * n->hz / 48000.0;
				}
				obs_source_audio a = {};
				a.data[0] = (const uint8_t *)l.data();
				a.data[1] = (const uint8_t *)r.data();
				a.frames = 480;
				a.speakers = SPEAKERS_STEREO;
				a.format = AUDIO_FORMAT_FLOAT_PLANAR;
				a.samples_per_sec = 48000;
				a.timestamp = ts;
				obs_source_output_audio(n->src, &a);
				ts += 10000000;
				next += std::chrono::milliseconds(10);
				std::this_thread::sleep_until(next);
			}
		});
	}
	return n;
}

static void noisy_destroy(void *data)
{
	auto *n = (Noisy *)data;
	n->run = false;
	if (n->video.joinable())
		n->video.join();
	if (n->audio.joinable())
		n->audio.join();
	delete n;
}

static void register_noisy()
{
	obs_source_info info = {};
	info.id = "ntj_test_noisy_cam";
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO;
	info.get_name = noisy_name;
	info.create = noisy_create;
	info.destroy = noisy_destroy;
	obs_register_source(&info);
}

static obs_source_t *make_noisy(const char *name, uint32_t w, uint32_t h, bool noise, double tone_hz)
{
	obs_data_t *d = obs_data_create();
	obs_data_set_int(d, "width", w);
	obs_data_set_int(d, "height", h);
	obs_data_set_int(d, "fps", 30);
	obs_data_set_bool(d, "noise", noise);
	obs_data_set_double(d, "tone", tone_hz);
	obs_source_t *s = obs_source_create("ntj_test_noisy_cam", name, d, nullptr);
	obs_data_release(d);
	return s;
}

static obs_source_t *make_cam(const char *name, uint32_t w, uint32_t h, uint32_t fps, uint32_t seed = 1,
			      video_format format = VIDEO_FORMAT_NV12)
{
	bench::Camera c;
	c.format = format;
	c.width = w;
	c.height = h;
	c.fps = fps;
	c.seed = seed;
	return bench::create_camera(name, c);
}

// --------------------------------------------------------------------------- plugin control

static std::string g_work, g_verify, g_base;
static obs_source_t *g_settings = nullptr; // the properties source of the plugin
static bool init_env(const char *plugin, const char *data, uint32_t w, uint32_t h, uint32_t fps, const char *sub);

struct Opt {
	std::string encoder = "software";
	std::string limit = "720";
	std::string fps = "30";
	bool guard = false; // the renderer here is software OpenGL and lags; the guard has its own test
	bool debug_lag = false;
	std::string fail_item;
	std::string start_with = "record";
	int stop_wait = 0; // seconds; measurements on a saturated machine need longer than the default to drain
	std::string output_id; // another output instead of mp4_output (the abandon test)
};

struct Pick {
	obs_source_t *src;
	bool sound = false;
};

static void configure(const std::vector<Pick> &picks, const Opt &o = Opt())
{
	obs_data_t *cur = obs_source_get_settings(g_settings);
	obs_data_clear(cur);
	obs_data_release(cur);
	obs_data_t *d = obs_data_create();
	obs_data_set_string(d, "codec", "h264");
	obs_data_set_string(d, "encoder", o.encoder.c_str());
	obs_data_set_string(d, "quality", "normal");
	obs_data_set_string(d, "limit", o.limit.c_str());
	obs_data_set_string(d, "fps", o.fps.c_str());
	obs_data_set_string(d, "start_with", o.start_with.c_str());
	obs_data_set_bool(d, "guard", o.guard);
	obs_data_set_bool(d, "debug_lag", o.debug_lag);
	obs_data_set_string(d, "debug_fail_item", o.fail_item.c_str());
	obs_data_set_string(d, "debug_output_id", o.output_id.c_str());
	if (o.stop_wait)
		obs_data_set_int(d, "debug_stop_wait_s", o.stop_wait);
	for (const Pick &p : picks) {
		std::string u = obs_source_get_uuid(p.src);
		obs_data_set_bool(d, ("v_" + u).c_str(), true);
		obs_data_set_bool(d, ("s_" + u).c_str(), p.sound);
	}
	obs_source_update(g_settings, d);
	obs_data_release(d);
}

// only the sources are ticked; every other setting stays as the plugin ships it
static void configure_defaults(const std::vector<obs_source_t *> &srcs)
{
	obs_data_t *cur = obs_source_get_settings(g_settings);
	obs_data_clear(cur);
	obs_data_release(cur);
	obs_data_t *d = obs_data_create();
	for (obs_source_t *src : srcs)
		obs_data_set_bool(d, (std::string("v_") + obs_source_get_uuid(src)).c_str(), true);
	obs_source_update(g_settings, d);
	obs_data_release(d);
}

static std::string status()
{
	obs_properties_t *p = obs_source_properties(g_settings);
	obs_property_t *prop = obs_properties_get(p, "status");
	std::string r = prop ? obs_property_description(prop) : "";
	obs_properties_destroy(p);
	return r;
}

static int count_in(const std::string &text, const std::string &needle)
{
	int n = 0;
	for (size_t pos = text.find(needle); pos != std::string::npos; pos = text.find(needle, pos + 1))
		n++;
	return n;
}

static bool idle() { return status().rfind("Not recording", 0) == 0; }
static bool wait_recording(int n, int ms = 15000)
{
	return wait_until([&] { return count_in(status(), ": recording,") >= n; }, ms);
}

static void start_rec() { fake_fire_event(OBS_FRONTEND_EVENT_RECORDING_STARTED); }
static double stop_rec()
{
	auto t0 = std::chrono::steady_clock::now();
	fake_fire_event(OBS_FRONTEND_EVENT_RECORDING_STOPPED);
	return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

static std::string newest_session()
{
	std::string best;
	if (!fs::exists(g_base))
		return best;
	for (auto &e : fs::directory_iterator(g_base))
		if (e.is_directory() && e.path().string() > best)
			best = e.path().string();
	return best;
}

static std::vector<std::string> files_in(const std::string &dir)
{
	std::vector<std::string> v;
	if (fs::exists(dir))
		for (auto &e : fs::directory_iterator(dir))
			if (e.path().extension() != ".txt") // start-times.txt is checked on its own
				v.push_back(e.path().filename().string());
	std::sort(v.begin(), v.end());
	return v;
}

// -------------------------------------------------------------------------------- measuring

using Info = std::map<std::string, std::string>;

static Info verify(const std::string &file, const std::string &args = "")
{
	Info info;
	std::string cmd = "python3 -I " + g_verify + " '" + file + "' " + args + " 2>&1";
	FILE *p = popen(cmd.c_str(), "r");
	if (!p)
		return info;
	char line[512];
	while (fgets(line, sizeof(line), p)) {
		std::string s = line;
		while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
			s.pop_back();
		size_t eq = s.find('=');
		if (eq == std::string::npos)
			std::printf("    [verify] %s\n", s.c_str());
		else
			info[s.substr(0, eq)] = s.substr(eq + 1);
	}
	pclose(p);
	return info;
}
static double num(const Info &i, const char *k, double def = -1)
{
	auto it = i.find(k);
	return it == i.end() ? def : std::atof(it->second.c_str());
}
static std::string strv(const Info &i, const char *k)
{
	auto it = i.find(k);
	return it == i.end() ? "" : it->second;
}
static std::string strip_arg(uint32_t w, uint32_t h, int x = 0, int y = 0, int bw = 0)
{
	if (!bw)
		bw = block_of(w, h);
	return "--strip " + std::to_string(x) + "," + std::to_string(y) + "," + std::to_string(bw) + ",24";
}

static std::string thread_names()
{
	std::map<std::string, int> m;
	for (auto &e : fs::directory_iterator("/proc/self/task")) {
		std::ifstream f(e.path() / "comm");
		std::string n;
		std::getline(f, n);
		m[n]++;
	}
	std::string r;
	for (auto &kv : m)
		r += kv.first + "x" + std::to_string(kv.second) + " ";
	return r;
}

// GLib starts a few threads of its own the first time OBS asks the desktop to stay awake (os_inhibit_sleep_create on
// Linux) and keeps them for the life of the process; they are not the plugin's.
static int thread_count()
{
	int n = 0;
	for (auto &e : fs::directory_iterator("/proc/self/task")) {
		std::ifstream f(e.path() / "comm");
		std::string name;
		std::getline(f, name);
		if (name == "gmain" || name == "pool-spawner" || name.rfind("gdbus", 0) == 0)
			continue;
		n++;
	}
	return n;
}

// threads whose name starts with "video-io" and that have this nice value
static int video_threads(int nice_value, bool any)
{
	int n = 0;
	for (auto &e : fs::directory_iterator("/proc/self/task")) {
		std::ifstream comm(e.path() / "comm"), stat(e.path() / "stat");
		std::string name, st;
		std::getline(comm, name);
		std::getline(stat, st);
		if (name.rfind("video-io", 0) != 0)
			continue;
		// the fields after the closing bracket: state is 1, nice is 17
		size_t close = st.rfind(')');
		std::istringstream rest(st.substr(close + 2));
		std::string f;
		int idx = 0, nice = 0;
		while (rest >> f) {
			if (idx == 16)
				nice = std::atoi(f.c_str());
			idx++;
		}
		if (any || nice == nice_value)
			n++;
	}
	return n;
}

static void count_encoders(int &video, int &audio)
{
	video = audio = 0;
	int c[2] = {0, 0};
	obs_enum_encoders(
		[](void *p, obs_encoder_t *e) {
			auto *c = (int *)p;
			if (obs_encoder_get_type(e) == OBS_ENCODER_VIDEO)
				c[0]++;
			else
				c[1]++;
			return true;
		},
		c);
	video = c[0];
	audio = c[1];
}

static void report_survivors(const char *when)
{
	std::string r;
	obs_enum_all_sources(
		[](void *p, obs_source_t *s) {
			*(std::string *)p += std::string(obs_source_get_id(s)) + ":" + obs_source_get_name(s) + " ";
			return true;
		},
		&r);
	std::printf("    sources alive %s: %s (libobs allocations: %ld)\n", when, r.c_str(), bnum_allocs());
}

// Every canvas of a file has one private source of the plugin on its channel 0; both go away together.
static int canvases_alive()
{
	int n = 0;
	obs_enum_all_sources(
		[](void *p, obs_source_t *s) {
			const char *id = obs_source_get_id(s);
			if (id && strcmp(id, "ntj_capture_view") == 0)
				(*(int *)p)++;
			return true;
		},
		&n);
	return n;
}

// -------------------------------------------------------------------------------- the scenarios

static void scenario_menu_and_settings()
{
	step("Tools menu, events, hotkey, settings window, settings file");
	CHECK(fake_menu_count() == 2, "menu items: %d", fake_menu_count());
	CHECK(fake_event_callbacks() == 1);
	CHECK(fake_save_callbacks() == 1);
	CHECK(fake_properties_opened() >= 1);
	CHECK(fake_menu("NTJ Capture settings"));
	g_settings = fake_properties_source();
	CHECK(g_settings != nullptr);
	CHECK(idle(), "status '%s'", status().c_str());

	obs_data_t *save = obs_data_create();
	fake_save(save, true);
	obs_data_array_t *hk = obs_data_get_array(save, "ntj_capture_hotkey");
	CHECK(hk != nullptr, "the hotkey is saved with the scene collection");
	obs_data_array_release(hk);
	fake_save(save, false);
	obs_data_release(save);

	// the properties list the sources and the scenes
	obs_source_t *cam = make_cam("Props cam", 640, 360, 30);
	obs_source_t *gfx = make_gfx("Props gfx", 320, 180, 0xFF0000FF, 0);
	obs_scene_t *scene = obs_scene_create("Props scene");
	obs_properties_t *p = obs_source_properties(g_settings);
	std::string u;
	u = obs_source_get_uuid(cam);
	CHECK(obs_properties_get(p, ("v_" + u).c_str()) != nullptr, "the camera is listed");
	CHECK(obs_properties_get(p, ("s_" + u).c_str()) == nullptr, "a camera without sound has no sound tick");
	u = obs_source_get_uuid(gfx);
	CHECK(obs_properties_get(p, ("v_" + u).c_str()) != nullptr && obs_properties_get(p, ("s_" + u).c_str()) != nullptr);
	u = obs_source_get_uuid(obs_scene_get_source(scene));
	CHECK(obs_properties_get(p, ("v_" + u).c_str()) != nullptr, "the scene is listed");
	obs_properties_destroy(p);

	configure({{gfx, true}});
	std::string file = g_work + "/main-profile/ntj-capture.json";
	CHECK(fs::exists(file), "settings file %s", file.c_str());
	std::ifstream in(file);
	std::stringstream ss;
	ss << in.rdbuf();
	CHECK(ss.str().find("v_" + std::string(obs_source_get_uuid(gfx))) != std::string::npos);
	// a change of profile loads the file again
	obs_data_t *cur = obs_source_get_settings(g_settings);
	obs_data_clear(cur);
	obs_data_release(cur);
	fake_fire_event(OBS_FRONTEND_EVENT_PROFILE_CHANGED);
	cur = obs_source_get_settings(g_settings);
	CHECK(obs_data_get_bool(cur, ("v_" + std::string(obs_source_get_uuid(gfx))).c_str()), "settings come back");
	obs_data_release(cur);

	obs_source_remove(obs_scene_get_source(scene)); // as the user interface does when a scene is deleted
	obs_scene_release(scene);
	obs_source_release(gfx);
	obs_source_release(cam);
}

static void scenario_three_items(bool print_numbers)
{
	step("three items at once: a camera (direct), a drawing source with sound and a scene (canvas)");
	obs_source_t *cam = make_cam("Cam 720", 1280, 720, 30, 1);
	uint64_t t_cam0 = os_gettime_ns(); // after it: its eight pictures are drawn first, which takes longer on a slow PC
	obs_source_t *gfx = make_gfx("Screen", 480, 270, 0xFF0000FF, 440);
	obs_source_t *overlay = make_gfx("Overlay", 336, 222, 0xFFFF0000, 0); // blue
	obs_scene_t *scene = obs_scene_create("Scene A");
	obs_scene_add(scene, cam);
	obs_sceneitem_t *oi = obs_scene_add(scene, overlay);
	vec2 pos = {400.0f, 300.0f};
	obs_sceneitem_set_pos(oi, &pos);
	obs_source_t *scene_src = obs_scene_get_source(scene);

	int enc_v = -1, enc_a = -1;
	count_encoders(enc_v, enc_a);
	CHECK(enc_v == 0 && enc_a == 0, "encoders before the start: %d video, %d audio", enc_v, enc_a);
	CHECK(canvases_alive() == 0, "canvases before the start: %d", canvases_alive());
	int threads0 = thread_count();
	std::string names0 = thread_names();

	// OBS draws the scene and the drawing in software here. On a slow PC its time line then trails the clock, and a file needs
	// more than the default 5 s to reach its end. This step looks at whole files; the forced end has a step of its own.
	Opt slow;
	slow.stop_wait = 30;
	configure({{cam, false}, {gfx, true}, {scene_src, false}}, slow);
	size_t mark = log_mark();
	uint64_t t_start = os_gettime_ns();
	start_rec();
	CHECK(wait_recording(3), "status:\n%s", status().c_str());
	sleep_s(3);

	count_encoders(enc_v, enc_a);
	CHECK(enc_v == 3, "video encoders: %d", enc_v);
	CHECK(enc_a == 4, "audio encoders (one per file for track 1, one for the own sound): %d", enc_a);
	CHECK(canvases_alive() == 2, "canvases while recording: %d (the camera needs none)", canvases_alive());
	int threads_rec = thread_count();
	std::printf("    threads: %d before, %d while recording (3 items)\n", threads0, threads_rec);
	CHECK(threads_rec - threads0 <= 14, "x264 must run with one thread per item");
	CHECK(video_threads(5, false) == 1, "video threads at nice 5: %d of %d (only x264 on the direct path is lowered)",
	      video_threads(5, false), video_threads(0, true));
	// the log names the encoder of every file: without a hardware encoder (this container) all three are x264
	CHECK(log_count("(direct, obs_x264, ", mark) == 1 && log_count("(canvas, obs_x264, ", mark) == 2, "x264 files in the log: %d direct, %d canvas",
	      log_count("(direct, obs_x264, ", mark), log_count("(canvas, obs_x264, ", mark));

	if (print_numbers) {
		bench::Usage u = bench::measure(4);
		std::printf("    3 items (camera 720p30 direct, drawing 480x270 and scene 1080p canvas): cpu %.2f, render %.1f ms\n",
			    u.cpu, u.render_ms);
	} else {
		sleep_s(3);
	}
	std::string during = status();
	std::printf("%s", during.c_str());
	double stop_ms = stop_rec();
	std::printf("    the stop call took %.1f ms\n", stop_ms);
	CHECK(stop_ms < 100, "the stop blocks the UI thread for %.1f ms", stop_ms);
	CHECK(wait_until(idle, 35000), "still recording after the stop"); // longer than the 30 s above

	count_encoders(enc_v, enc_a);
	CHECK(enc_v == 0 && enc_a == 0, "encoders after the stop: %d video, %d audio", enc_v, enc_a);
	CHECK(canvases_alive() == 0, "canvases after the stop: %d", canvases_alive());
	CHECK(wait_until([&] { return thread_count() <= threads0 + 1; }, 3000), "threads after the stop: %d (before %d): %s",
	      thread_count(), threads0, (thread_names() + " / before: " + names0).c_str());

	std::string dir = newest_session();
	auto names = files_in(dir);
	CHECK((names == std::vector<std::string>{"Cam 720.mp4", "Scene A.mp4", "Screen.mp4"}), "files: %zu in %s", names.size(),
	      dir.c_str());

	// the camera: direct path
	Info c = verify(dir + "/Cam 720.mp4", strip_arg(1280, 720) + " --points 1067,620");
	CHECK(num(c, "opens") == 1 && num(c, "width") == 1280 && num(c, "height") == 720, "camera file %sx%s", strv(c, "width").c_str(),
	      strv(c, "height").c_str());
	CHECK(std::fabs(num(c, "fps") - 30) < 1.5, "fps %s", strv(c, "fps").c_str());
	CHECK(num(c, "audio_tracks") == 1);
	CHECK(std::fabs(num(c, "video_duration") - num(c, "audio_duration_0")) < 0.4, "camera file: picture %s s, sound %s s",
	      strv(c, "video_duration").c_str(), strv(c, "audio_duration_0").c_str());
	CHECK(num(c, "monotonic") == 1 && num(c, "frames") > 6 * 30 * 0.8, "frames %s", strv(c, "frames").c_str());
	CHECK(std::fabs(num(c, "avg_step") - 1.0) < 0.2, "the camera's counter advances %s per picture", strv(c, "avg_step").c_str());
	double cam_first = num(c, "first_counter");
	// the first picture of the file was taken when the file started: camera time = created + (counter + 1) / 30
	uint64_t cam_time = t_cam0 + (uint64_t)((cam_first + 1) / 30.0 * 1e9);
	uint64_t log_time = t_start; // the file cannot start before the recording started
	double early_ms = ((double)log_time - (double)cam_time) / 1e6;
	std::printf("    camera file starts %.0f ms after the start button\n", -early_ms);
	CHECK(early_ms < 100 && early_ms > -3500, "the camera file starts %.0f ms after the start", -early_ms);

	// the drawing: canvas path, two sound tracks, red
	Info g = verify(dir + "/Screen.mp4", strip_arg(480, 270) + " --points 240,200 --tone 1:440");
	CHECK(num(g, "width") == 480 && num(g, "height") == 270);
	CHECK(std::fabs(num(g, "fps") - 30) < 1.5, "fps %s", strv(g, "fps").c_str());
	CHECK(num(g, "audio_tracks") == 2, "tracks %s", strv(g, "audio_tracks").c_str());
	CHECK(num(g, "tone_1") > 0.6, "the tone in track 2: %s (rms track 1 %s, track 2 %s, tone in track 1 %s)", strv(g, "tone_1").c_str(),
	      strv(g, "rms_0").c_str(), strv(g, "rms_1").c_str(), strv(g, "tone_0").c_str());
	CHECK(num(g, "monotonic") == 1 && num(g, "avg_step") > 1.5 && num(g, "avg_step") < 3.0,
	      "60 fps of OBS, 30 in the file: counter steps %s", strv(g, "avg_step").c_str());
	{
		int r = 0, gg = 0, b = 0;
		std::sscanf(strv(g, "rgb_240_200").c_str(), "%d,%d,%d", &r, &gg, &b);
		CHECK(r > 180 && gg < 90 && b < 90, "colour of the drawing: %d,%d,%d", r, gg, b);
	}

	// the scene: 1080p scaled to 720p, with the overlay (blue, with a counter of its own)
	Info s = verify(dir + "/Scene A.mp4", "--strip 267,200,8,24 --points '400,280;300,150'");
	CHECK(num(s, "width") == 1280 && num(s, "height") == 720, "scene file %sx%s", strv(s, "width").c_str(), strv(s, "height").c_str());
	CHECK(std::fabs(num(s, "fps") - 30) < 1.5, "fps %s", strv(s, "fps").c_str());
	CHECK(num(s, "audio_tracks") == 1);
	{
		int r = 255, gg = 255, b = 0;
		std::sscanf(strv(s, "rgb_400_280").c_str(), "%d,%d,%d", &r, &gg, &b);
		CHECK(b > 170 && r < 90 && gg < 90, "the overlay is in the scene file: %d,%d,%d", r, gg, b);
	}
	Info cc = verify(dir + "/Cam 720.mp4", "--points 600,420");
	{
		int r = 0, gg = 0, b = 255;
		std::sscanf(strv(cc, "rgb_600_420").c_str(), "%d,%d,%d", &r, &gg, &b);
		CHECK(!(b > 170 && r < 90 && gg < 90), "the raw camera file has no overlay: %d,%d,%d", r, gg, b);
	}
	// both canvas files start on the same frame of OBS
	double a = num(g, "first_counter"), bfirst = num(s, "first_counter");
	std::printf("    first frame of OBS in the drawing file: %.0f, in the scene file: %.0f\n", a, bfirst);
	CHECK(std::fabs(a - bfirst) <= 40, "the files start on frames %.0f and %.0f", a, bfirst);

	obs_source_remove(obs_scene_get_source(scene)); // as the user interface does when a scene is deleted
	obs_scene_release(scene);
	obs_source_release(overlay);
	obs_source_release(gfx);
	obs_source_release(cam);
	configure({});
	sleep_s(1);
	report_survivors("after the three items");
}

// level of the main mix, taken with a raw callback like any plugin would
static std::mutex g_mix_mx;
static double g_mix_sum = 0;
static uint64_t g_mix_n = 0;
static void mix_cb(void *, size_t, audio_data *d)
{
	const float *p = (const float *)d->data[0];
	if (!p)
		return;
	std::lock_guard<std::mutex> lk(g_mix_mx);
	for (uint32_t i = 0; i < d->frames; i++)
		g_mix_sum += (double)p[i] * p[i];
	g_mix_n += d->frames;
}
static double main_mix_rms(double seconds)
{
	{
		std::lock_guard<std::mutex> lk(g_mix_mx);
		g_mix_sum = 0;
		g_mix_n = 0;
	}
	obs_add_raw_audio_callback(0, nullptr, mix_cb, nullptr);
	sleep_s(seconds);
	obs_remove_raw_audio_callback(0, mix_cb, nullptr);
	std::lock_guard<std::mutex> lk(g_mix_mx);
	return g_mix_n ? std::sqrt(g_mix_sum / (double)g_mix_n) : 0.0;
}

static void scenario_live_unchanged()
{
	step("recording changes nothing in the live stream: sound of the main mix, clips of the scene on air");
	obs_source_t *live = make_gfx("Live", 320, 180, 0xFF00FF00, 440);
	obs_source_t *other = make_gfx("Other", 320, 180, 0xFF00FF00, 660);
	obs_scene_t *sc1 = obs_scene_create("Rec 1"), *sc2 = obs_scene_create("Rec 2");
	// obs_scene_add gives an item that the scene owns: it is not released here
	obs_scene_add(sc1, live);
	obs_scene_add(sc1, other);
	obs_scene_add(sc2, other);
	obs_source_t *s1 = obs_scene_get_source(sc1), *s2 = obs_scene_get_source(sc2);
	obs_set_output_source(0, live);
	sleep_s(1);
	double before = main_mix_rms(2);
	std::printf("    main mix level before: %.4f\n", before);
	CHECK(before > 0.15 && before < 0.30, "the tone is in the main mix: %.4f", before);

	Opt slow;
	slow.stop_wait = 30; // two 1080p scenes drawn in software lag; OBS's time line then trails the clock
	configure({{s1, false}, {s2, false}}, slow);
	start_rec();
	CHECK(wait_recording(2), "status:\n%s", status().c_str());
	sleep_s(1);
	double during = main_mix_rms(2);
	// OBS lags while it draws the two scenes in software and may stop the sound for a moment while it adds to its sound buffer.
	// What is looked for (a source that is mixed twice, or not at all) lasts as long as the recording, so it is still there.
	for (int i = 0; i < 2 && std::fabs(during / before - 1.0) >= 0.08; i++) {
		std::printf("    main mix level %.4f, measured again\n", during);
		during = main_mix_rms(2);
	}
	std::printf("    main mix level while two scenes with the source on air are recorded: %.4f\n", during);
	CHECK(std::fabs(during / before - 1.0) < 0.08, "the level of the stream changed: %.4f -> %.4f", before, during);
	// the source goes off air: its sound must not come back through the recorded scenes
	obs_set_output_source(0, nullptr);
	sleep_s(1);
	double off = main_mix_rms(2);
	// The sound buffer of an OBS that lags holds up to about a second of the source that was on air. A leak does not end.
	for (int i = 0; i < 2 && off >= 0.01; i++) {
		std::printf("    main mix level %.4f with nothing on air, measured again\n", off);
		off = main_mix_rms(2);
	}
	std::printf("    main mix level with nothing on air: %.4f\n", off);
	CHECK(off < 0.01, "sound of recorded scenes leaks into the stream: %.4f", off);
	CHECK(g_activations_660 == 0, "a recorded scene that is not on air was activated %d times", g_activations_660.load());
	// when the scene goes on air OBS activates its sources (a clip restarts)
	obs_set_output_source(0, s2);
	sleep_s(1);
	CHECK(g_activations_660 >= 1, "the scene on air did not activate its source: %d", g_activations_660.load());
	obs_set_output_source(0, nullptr);
	stop_rec();
	auto t0 = std::chrono::steady_clock::now();
	CHECK(wait_until(idle, 35000));
	std::printf("    the two scene files finished %.1f s after the stop\n",
		    std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
	obs_source_remove(s1);
	obs_source_remove(s2);
	obs_scene_release(sc1);
	obs_scene_release(sc2);
	obs_source_release(live);
	obs_source_release(other);
	configure({});
	sleep_s(1);
	report_survivors("after the live scenario");
}

static void scenario_silent_sound_first()
{
	step("a source that gives no sound, with its own sound track, as the first item: nothing is held back");
	obs_source_t *mute = make_gfx("A mute", 320, 180, 0xFF00FFFF, 0);
	obs_source_t *cam = make_cam("B cam", 640, 360, 30, 3);
	configure({{mute, true}, {cam, false}});
	start_rec();
	CHECK(wait_recording(2), "status:\n%s", status().c_str());
	sleep_s(4);
	double ms = stop_rec();
	CHECK(ms < 100, "stop call %.1f ms", ms);
	auto t0 = std::chrono::steady_clock::now();
	CHECK(wait_until(idle, 12000), "the files did not finish");
	std::printf("    the files finished %.1f s after the stop\n",
		    std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
	std::string dir = newest_session();
	Info a = verify(dir + "/A mute.mp4"), b = verify(dir + "/B cam.mp4");
	CHECK(num(a, "opens") == 1 && num(a, "duration") > 2.5 && num(a, "audio_tracks") == 2, "mute file: %s s, tracks %s",
	      strv(a, "duration").c_str(), strv(a, "audio_tracks").c_str());
	CHECK(num(b, "opens") == 1 && num(b, "duration") > 2.5 && num(b, "audio_tracks") == 1, "camera file: %s s", strv(b, "duration").c_str());
	obs_source_release(mute);
	obs_source_release(cam);
	configure({});
}

static void scenario_eight()
{
	step("eight items at once: eight files, one video and one sound encoder each, sound as long as the picture");
	std::vector<obs_source_t *> srcs;
	std::vector<Pick> picks;
	for (int i = 0; i < 8; i++) {
		obs_source_t *c = make_cam(("E" + std::to_string(i)).c_str(), 640, 360, 30, 10 + i);
		srcs.push_back(c);
		picks.push_back({c, false});
	}
	configure(picks);
	start_rec();
	CHECK(wait_recording(8, 20000), "status:\n%s", status().c_str());
	sleep_s(3);
	int ev = 0, ea = 0;
	count_encoders(ev, ea);
	CHECK(ev == 8 && ea == 8, "encoders while recording: %d video, %d audio", ev, ea);
	sleep_s(3);
	stop_rec();
	CHECK(wait_until(idle, 15000));
	count_encoders(ev, ea);
	CHECK(ev == 0 && ea == 0, "encoders after the stop: %d video, %d audio", ev, ea);
	std::string dir = newest_session();
	double dmin = 1e9, dmax = 0, worst_av = 0;
	for (int i = 0; i < 8; i++) {
		Info f = verify(dir + "/E" + std::to_string(i) + ".mp4");
		CHECK(num(f, "opens") == 1 && num(f, "width") == 640, "file E%d", i);
		double d = num(f, "video_duration"), au = num(f, "audio_duration_0");
		dmin = std::min(dmin, d);
		dmax = std::max(dmax, d);
		worst_av = std::max(worst_av, std::fabs(d - au));
	}
	std::printf("    8 files: duration %.2f to %.2f s; the sound differs from the picture by at most %.2f s\n", dmin, dmax, worst_av);
	CHECK(dmin > 5.0 && dmax - dmin < 1.0, "durations %.2f to %.2f", dmin, dmax);
	CHECK(worst_av < 0.4, "sound and picture differ by %.2f s", worst_av);
	for (auto *c : srcs)
		obs_source_release(c);
	configure({});
}

static void scenario_defaults()
{
	step("untouched settings: every file is 1280x720 at 30 fps, small sources are not scaled up");
	obs_source_t *cam = make_cam("Cam 1080p60", 1920, 1080, 60, 1);
	obs_source_t *small = make_cam("Cam small", 640, 360, 30, 2);
	obs_source_t *g = make_gfx("Screen 1080", 1920, 1080, 0xFF0000FF, 0);
	configure_defaults({cam, small, g});
	start_rec();
	CHECK(wait_recording(3), "status:\n%s", status().c_str());
	std::string st = status();
	CHECK(st.find("[obs_x264]") != std::string::npos, "encoder named in the status:\n%s", st.c_str());
	sleep_s(5);
	stop_rec();
	CHECK(wait_until(idle, 10000));
	std::string dir = newest_session();
	Info ic = verify(dir + "/Cam 1080p60.mp4"), is = verify(dir + "/Cam small.mp4"), ig = verify(dir + "/Screen 1080.mp4");
	CHECK(num(ic, "opens") == 1 && num(ic, "width") == 1280 && num(ic, "height") == 720, "1080p60 camera: %.0fx%.0f",
	      num(ic, "width"), num(ic, "height"));
	CHECK(std::fabs(num(ic, "fps") - 30) < 1.5, "1080p60 camera fps: %.2f", num(ic, "fps"));
	CHECK(num(is, "opens") == 1 && num(is, "width") == 640 && num(is, "height") == 360, "640x360 stays: %.0fx%.0f",
	      num(is, "width"), num(is, "height"));
	CHECK(num(ig, "opens") == 1 && num(ig, "width") == 1280 && num(ig, "height") == 720, "1080p drawing: %.0fx%.0f",
	      num(ig, "width"), num(ig, "height"));
	obs_source_release(cam);
	obs_source_release(small);
	obs_source_release(g);
	configure({});
}

static void scenario_rename_delete()
{
	step("a source is renamed and another one deleted while recording");
	obs_source_t *a = make_cam("Cam A", 640, 360, 30, 1);
	obs_source_t *b = make_cam("Cam C", 640, 360, 30, 2);
	obs_source_t *g = make_gfx("Screen 2", 320, 180, 0xFF00FF00, 0);
	configure({{a, false}, {b, false}, {g, false}});
	start_rec();
	CHECK(wait_recording(3), "status:\n%s", status().c_str());
	sleep_s(3);
	size_t mark = log_mark();
	obs_source_set_name(g, "Renamed");
	obs_source_remove(a);
	CHECK(wait_until([&] { return status().find("Cam A: ended") != std::string::npos; }, 5000), "status:\n%s", status().c_str());
	sleep_s(2);
	std::string st = status();
	CHECK(count_in(st, ": recording,") == 2, "the others go on:\n%s", st.c_str());
	CHECK(st.find("Renamed: recording") != std::string::npos, "the new name is shown");
	CHECK(log_has("was renamed", mark));
	stop_rec();
	CHECK(wait_until(idle, 10000));
	std::string dir = newest_session();
	auto names = files_in(dir);
	CHECK((names == std::vector<std::string>{"Cam A.mp4", "Cam C.mp4", "Screen 2.mp4"}), "files %zu", names.size());
	Info ia = verify(dir + "/Cam A.mp4"), ic = verify(dir + "/Cam C.mp4"), ig = verify(dir + "/Screen 2.mp4");
	CHECK(num(ia, "opens") == 1 && num(ic, "opens") == 1 && num(ig, "opens") == 1, "all three files open");
	CHECK(num(ia, "duration") > 1.5 && num(ia, "duration") < num(ic, "duration") - 1.5, "the deleted source ends its file: %.1f s and %.1f s",
	      num(ia, "duration"), num(ic, "duration"));
	obs_source_release(a);
	obs_source_release(b);
	obs_source_release(g);
	configure({});
}

static void scenario_names()
{
	step("two sources with the same file name, names that Windows forbids");
	obs_source_t *s1 = make_cam("Same/Name", 640, 360, 30, 1);
	obs_source_t *s2 = make_cam("Same:Name", 640, 360, 30, 2);
	obs_source_t *s3 = make_cam("CON", 640, 360, 30, 3);
	obs_source_t *s4 = make_cam("a<b>c|d?.", 640, 360, 30, 4);
	configure({{s1, false}, {s2, false}, {s3, false}, {s4, false}});
	start_rec();
	CHECK(wait_recording(4), "status:\n%s", status().c_str());
	sleep_s(2);
	stop_rec();
	CHECK(wait_until(idle, 10000));
	auto names = files_in(newest_session());
	std::vector<std::string> want = {"CON_.mp4", "Same_Name (2).mp4", "Same_Name.mp4", "a_b_c_d_.mp4"};
	std::sort(want.begin(), want.end());
	CHECK(names == want, "files: %s", [&] {
		std::string t;
		for (auto &n : names)
			t += n + " | ";
		return t;
	}().c_str());
	for (auto &n : names)
		CHECK(num(verify(newest_session() + "/" + n), "opens") == 1, "%s opens", n.c_str());
	obs_source_release(s1);
	obs_source_release(s2);
	obs_source_release(s3);
	obs_source_release(s4);
	configure({});
}

static void scenario_failures()
{
	step("a folder that cannot be written, an encoder that does not start");
	obs_source_t *a = make_cam("Good", 640, 360, 30, 1);
	obs_source_t *b = make_cam("Bad", 640, 360, 30, 2);
	configure({{a, false}});
	std::ofstream(g_work + "/afile") << "x";
	fake_set_profile((g_work + "/main-profile").c_str(), (g_work + "/main-basic.ini").c_str(), "Simple", (g_work + "/afile/sub").c_str(), "");
	start_rec();
	// the folder is made on the session's own thread, which may need more than a moment on a full machine
	CHECK(wait_until([&] { return status().find("Cannot create the folder") != std::string::npos; }, 5000), "the message: %s", status().c_str());
	CHECK(wait_until(idle, 5000), "nothing records into an unwritable folder");
	fake_set_profile((g_work + "/main-profile").c_str(), (g_work + "/main-basic.ini").c_str(), "Advanced", "/nonexistent-simple", g_base.c_str());
	// the "Advanced" mode takes the other folder
	Opt o;
	o.fail_item = "Bad";
	configure({{a, false}, {b, false}}, o);
	start_rec();
	CHECK(wait_until([&] { return status().find("Bad: failed") != std::string::npos; }, 10000), "status:\n%s", status().c_str());
	CHECK(wait_until([&] { return status().find("Good: recording") != std::string::npos; }, 5000), "status:\n%s", status().c_str());
	std::string st = status();
	CHECK(st.find("Bad: failed:") != std::string::npos, "the item is named: %s", st.c_str());
	sleep_s(2);
	stop_rec();
	CHECK(wait_until(idle, 10000));
	std::string dir = newest_session();
	CHECK(num(verify(dir + "/Good.mp4"), "opens") == 1);
	CHECK(!fs::exists(dir + "/Bad.mp4"), "an item whose encoder does not start leaves no file");
	fake_set_profile((g_work + "/main-profile").c_str(), (g_work + "/main-basic.ini").c_str(), "Simple", g_base.c_str(), "");
	obs_source_release(a);
	obs_source_release(b);
	configure({});
}

static void scenario_obs_events()
{
	step("OBS exit, scene collection change and profile change while recording");
	struct Case {
		const char *name;
		int event;
	} cases[] = {{"exit", OBS_FRONTEND_EVENT_EXIT},
		     {"scene collection cleanup", OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP},
		     {"profile changing", OBS_FRONTEND_EVENT_PROFILE_CHANGING}};
	for (auto &c : cases) {
		std::printf("  %s\n", c.name);
		obs_source_t *g = make_gfx("Ev", 320, 180, 0xFF0000FF, 440);
		obs_source_t *cam = make_cam("EvCam", 640, 360, 30, 5);
		configure({{g, true}, {cam, false}});
		start_rec();
		CHECK(wait_recording(2), "status:\n%s", status().c_str());
		sleep_s(2);
		auto t0 = std::chrono::steady_clock::now();
		fake_fire_event(c.event);
		double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
		std::printf("    the event took %.0f ms\n", ms);
		CHECK(idle(), "the files must be finished when the event returns: %s", status().c_str());
		std::string dir = newest_session();
		Info i1 = verify(dir + "/Ev.mp4"), i2 = verify(dir + "/EvCam.mp4");
		CHECK(num(i1, "opens") == 1 && num(i1, "duration") > 1.0, "file of the drawing: %.2f s", num(i1, "duration"));
		CHECK(num(i2, "opens") == 1 && num(i2, "duration") > 1.0, "file of the camera: %.2f s", num(i2, "duration"));
		// no reference to the source is kept: after the test lets go it is gone
		obs_source_release(g);
		CHECK(wait_until([] { return g_gfx_alive == 0; }, 2000), "the drawing source is still alive: %d", g_gfx_alive.load());
		obs_source_release(cam);
		configure({});
		sleep_s(1.1); // another folder name
	}
}

static void scenario_guard()
{
	step("the stream goes first: half rate, then the last file ends (only while OBS streams)");
	obs_source_t *a = make_cam("A cam", 1920, 1080, 60, 1);
	obs_source_t *z = make_gfx("Z screen", 640, 360, 0xFF0000FF, 0);
	Opt o;
	o.guard = true;
	o.debug_lag = true;
	configure({{a, false}, {z, false}}, o);
	size_t mark = log_mark();
	fake_fire_event(OBS_FRONTEND_EVENT_STREAMING_STARTED); // start_with is "record": this only tells the plugin that OBS streams
	start_rec();
	CHECK(wait_recording(2), "status:\n%s", status().c_str());
	CHECK(wait_until([&] { return log_has("every second frame", mark); }, 8000), "no half rate");
	CHECK(wait_until([&] { return status().find("Z screen: ended") != std::string::npos; }, 14000), "status:\n%s", status().c_str());
	CHECK(status().find("A cam: recording") != std::string::npos, "the first file goes on");
	CHECK(log_has("ended to protect the stream", mark));
	sleep_s(2);
	stop_rec();
	CHECK(wait_until(idle, 10000));
	fake_fire_event(OBS_FRONTEND_EVENT_STREAMING_STOPPED);
	std::string dir = newest_session();
	Info ia = verify(dir + "/A cam.mp4", strip_arg(1920, 1080, 0, 0, 20));
	CHECK(num(ia, "opens") == 1 && num(ia, "width") == 1280 && num(ia, "height") == 720, "A cam %sx%s", strv(ia, "width").c_str(), strv(ia, "height").c_str());
	// 1080p60 camera, 720p30 file: a 24 bit counter is not readable in a scaled picture; the frame rate is
	CHECK(std::fabs(num(ia, "fps") - 30) < 1.5, "fps %s", strv(ia, "fps").c_str());
	CHECK(num(verify(dir + "/Z screen.mp4"), "opens") == 1, "the ended file is complete");
	CHECK(status().find("Z screen: ended to protect the stream") != std::string::npos, "the reason stays after the recording: %s", status().c_str());

	// The same lag while OBS only records and does not stream: half rate may help, but no file is ended.
	mark = log_mark();
	start_rec();
	CHECK(wait_recording(2), "status:\n%s", status().c_str());
	CHECK(wait_until([&] { return log_has("every second frame", mark); }, 8000), "no half rate without a stream");
	sleep_s(11); // more than the 2 + 5 s that ended a file with a stream
	CHECK(!log_has("ended to protect the stream", mark), "a file was ended without a stream");
	CHECK(count_in(status(), ": recording,") == 2, "both files go on:\n%s", status().c_str());
	stop_rec();
	CHECK(wait_until(idle, 10000));
	obs_source_release(a);
	obs_source_release(z);
	configure({});
	sleep_s(1);
	report_survivors("after the guard test");
}


// ------------------------------------------------------------------------------- lost files, restarts

static int dirs_in_base()
{
	int n = 0;
	if (fs::exists(g_base))
		for (auto &e : fs::directory_iterator(g_base))
			n += e.is_directory();
	return n;
}

static void scenario_restart_while_finishing()
{
	step("stop and start again at once: the new recording starts next to the files that are still being finished");
	obs_source_t *a = make_cam("Re A", 1280, 720, 30, 1);
	obs_source_t *g = make_gfx("Re G", 640, 360, 0xFF0000FF, 440);
	configure({{a, false}, {g, true}});
	start_rec();
	CHECK(wait_recording(2), "status:\n%s", status().c_str());
	sleep_s(2);
	int before = dirs_in_base();
	size_t mark = log_mark();
	stop_rec();
	start_rec(); // within a few milliseconds
	CHECK(wait_until([&] { return dirs_in_base() == before + 1; }, 3000), "a new folder: %d -> %d", before, dirs_in_base());
	CHECK(!log_has("not started", mark), "the start was refused");
	CHECK(wait_until([&] { return status().find("Re A: recording") != std::string::npos; }, 8000), "status:\n%s", status().c_str());
	sleep_s(3);
	stop_rec();
	CHECK(wait_until(idle, 15000), "status:\n%s", status().c_str());
	std::vector<std::string> dirs;
	for (auto &e : fs::directory_iterator(g_base))
		if (e.is_directory())
			dirs.push_back(e.path().string());
	std::sort(dirs.begin(), dirs.end());
	CHECK(dirs.size() >= 2);
	if (dirs.size() >= 2) {
		std::string d1 = dirs[dirs.size() - 2], d2 = dirs.back();
		Info a1 = verify(d1 + "/Re A.mp4"), g1 = verify(d1 + "/Re G.mp4"), a2 = verify(d2 + "/Re A.mp4"), g2 = verify(d2 + "/Re G.mp4");
		CHECK(num(a1, "opens") == 1 && num(g1, "opens") == 1, "the files of the first recording are complete");
		CHECK(num(a2, "opens") == 1 && num(g2, "opens") == 1, "the files of the second recording exist");
		CHECK(num(a1, "duration") > 1.5 && num(a2, "duration") > 2.0, "durations %.1f s and %.1f s", num(a1, "duration"), num(a2, "duration"));
	}
	obs_source_release(a);
	obs_source_release(g);
	configure({});
	sleep_s(1.1);
}

static void scenario_size_of_source()
{
	step("'Size of the source' gives a file of the size of the source");
	obs_source_t *a = make_cam("Big cam", 1920, 1080, 30, 1);
	Opt o;
	o.limit = "0";
	configure({{a, false}}, o);
	start_rec();
	CHECK(wait_recording(1), "status:\n%s", status().c_str());
	sleep_s(3);
	stop_rec();
	CHECK(wait_until(idle, 10000));
	Info i = verify(newest_session() + "/Big cam.mp4");
	CHECK(num(i, "opens") == 1 && num(i, "width") == 1920 && num(i, "height") == 1080, "size of the source: %.0fx%.0f", num(i, "width"), num(i, "height"));
	obs_source_release(a);
	configure({});
	sleep_s(1.1);
}

static void scenario_nothing_ticked()
{
	step("nothing ticked: no folder, no box, the reason in the status");
	configure({});
	int before = dirs_in_base();
	start_rec();
	sleep_s(0.5);
	CHECK(idle());
	CHECK(dirs_in_base() == before, "an empty folder was made");
	CHECK(status().find("No source or scene is ticked") != std::string::npos, "status: %s", status().c_str());
	// ticks that exist but whose sources are not here (another scene collection): no folder either
	obs_source_t *a = make_cam("Other collection", 640, 360, 30, 1);
	configure({{a, false}});
	fake_set_collection("Another collection");
	obs_source_update(g_settings, nullptr); // the tick is now stored for "Another collection"
	std::string u = obs_source_get_uuid(a);
	obs_source_remove(a);
	obs_source_release(a);
	CHECK(wait_until([&] { return obs_get_source_by_uuid(u.c_str()) == nullptr; }, 2000));
	fake_set_collection("Test collection");
	size_t mark = log_mark();
	start_rec();
	sleep_s(0.5);
	CHECK(idle());
	CHECK(dirs_in_base() == before, "an empty folder was made for ticks of another collection");
	// ticks exist, but none belongs to this collection: the owner is told (a log line from the start, and the message itself)
	CHECK(status().find("belong to another scene collection") != std::string::npos, "status: %s", status().c_str());
	CHECK(log_count("belong to another scene collection", mark) >= 2, "no message was given: %d", log_count("belong to another scene collection", mark));
	configure({});
	// no tick at all: still only a line in the log and the status, no message
	mark = log_mark();
	start_rec();
	sleep_s(0.5);
	CHECK(log_count("No source or scene is ticked", mark) == 1, "a message for a PC without any tick: %d", log_count("No source or scene is ticked", mark));
}

static void scenario_recreated_source()
{
	step("a camera that is deleted and made again under its name keeps its tick; one that is gone is named");
	obs_source_t *keep = make_cam("Cam keep", 640, 360, 30, 1);
	obs_source_t *r = make_cam("Cam R", 640, 360, 30, 2);
	obs_source_t *gone = make_cam("Cam gone", 640, 360, 30, 3);
	configure({{keep, false}, {r, false}, {gone, false}});
	obs_source_remove(r);
	obs_source_release(r);
	obs_source_remove(gone);
	obs_source_release(gone);
	r = make_cam("Cam R", 640, 360, 30, 4); // another id, the same name
	size_t mark = log_mark();
	start_rec();
	CHECK(wait_until([&] { return count_in(status(), ": recording,") >= 2; }, 10000), "status:\n%s", status().c_str());
	std::string st = status();
	CHECK(st.find("Cam R: recording") != std::string::npos, "the new Cam R is recorded:\n%s", st.c_str());
	CHECK(st.find("Not found in this scene collection: Cam gone") != std::string::npos, "the missing one is named:\n%s", st.c_str());
	CHECK(log_has("keeps its tick", mark));
	// the settings list shows it, so that it can be unticked
	obs_properties_t *props = obs_source_properties(g_settings);
	bool listed = false;
	for (obs_property_t *p = obs_properties_first(props); p; obs_property_next(&p))
		listed = listed || std::string(obs_property_description(p)) == "Cam gone (not found)";
	obs_properties_destroy(props);
	CHECK(listed, "'Cam gone (not found)' is in the list");
	sleep_s(2);
	stop_rec();
	CHECK(wait_until(idle, 10000));
	CHECK(!fs::exists(newest_session() + "/Cam gone.mp4"));
	CHECK(num(verify(newest_session() + "/Cam R.mp4"), "opens") == 1);
	obs_source_release(keep);
	obs_source_release(r);
	configure({});
	sleep_s(1.1);
}

static void scenario_collection_change_restarts()
{
	step("the scene collection changes while OBS records: the files end, and start again for the new collection");
	obs_source_t *a = make_cam("Col A", 640, 360, 30, 1);
	configure({{a, false}});
	fake_set_active(false, true); // OBS records
	start_rec();
	CHECK(wait_recording(1), "status:\n%s", status().c_str());
	sleep_s(2);
	std::string first = newest_session();
	fake_fire_event(OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGING);
	fake_fire_event(OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP);
	CHECK(idle(), "the files end before OBS removes its sources: %s", status().c_str());
	sleep_s(1.1);
	fake_fire_event(OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED);
	CHECK(wait_recording(1), "the files started again:\n%s", status().c_str());
	CHECK(newest_session() != first, "a new folder");
	sleep_s(2);
	// OBS stops its recording: the files end with it, and a later change does not start anything
	fake_set_active(false, false);
	stop_rec();
	CHECK(wait_until(idle, 10000));
	std::string second = newest_session();
	fake_fire_event(OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED);
	sleep_s(0.5);
	CHECK(idle() && newest_session() == second, "nothing starts when OBS does not record");
	CHECK(num(verify(first + "/Col A.mp4"), "opens") == 1 && num(verify(second + "/Col A.mp4"), "opens") == 1);
	obs_source_release(a);
	configure({});
	sleep_s(1.1);
}

// The files were started by hand (menu or hotkey), no OBS output runs: a change of the scene collection ends them and they
// start again in the new collection. If the new collection has no tick, the owner is told.
static void scenario_collection_change_by_hand()
{
	step("the scene collection changes while files recorded that were started by hand: they start again; with no tick in the new collection the owner is told");
	obs_source_t *a = make_cam("Hand A", 640, 360, 30, 1);
	configure({{a, false}});
	fake_set_active(false, false);
	CHECK(fake_menu("NTJ Capture start / stop"));
	CHECK(wait_recording(1), "status:\n%s", status().c_str());
	sleep_s(2);
	std::string first = newest_session();
	fake_fire_event(OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGING);
	fake_fire_event(OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP);
	CHECK(idle(), "the files end before OBS removes its sources: %s", status().c_str());
	sleep_s(1.1);
	fake_fire_event(OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED);
	CHECK(wait_recording(1), "the files started again, although nobody pressed record in OBS:\n%s", status().c_str());
	CHECK(newest_session() != first, "a new folder");
	sleep_s(1.5);
	// by hand again: the owner stops, a change then starts nothing
	CHECK(fake_menu("NTJ Capture start / stop"));
	CHECK(wait_until(idle, 10000));
	std::string second = newest_session();
	fake_fire_event(OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED);
	sleep_s(0.5);
	CHECK(idle() && newest_session() == second, "nothing starts after the owner stopped the files");
	CHECK(num(verify(first + "/Hand A.mp4"), "opens") == 1 && num(verify(second + "/Hand A.mp4"), "opens") == 1);

	// the new collection has no tick of its own (the sources of the old one are not there): a message, not silence
	CHECK(fake_menu("NTJ Capture start / stop"));
	CHECK(wait_recording(1), "status:\n%s", status().c_str());
	size_t mark = log_mark();
	fake_fire_event(OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGING);
	fake_fire_event(OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP);
	CHECK(idle());
	std::string u = obs_source_get_uuid(a);
	obs_source_remove(a);
	obs_source_release(a);
	CHECK(wait_until([&] { return obs_get_source_by_uuid(u.c_str()) == nullptr; }, 2000));
	fake_set_collection("A collection without ticks");
	fake_fire_event(OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED);
	sleep_s(0.5);
	CHECK(idle());
	CHECK(log_has("could not go on in the new scene collection", mark), "no message was given");
	CHECK(status().find("could not go on in the new scene collection") != std::string::npos, "status: %s", status().c_str());
	fake_set_collection("Test collection");
	configure({});
	sleep_s(1.1);
}

static void scenario_dead_camera()
{
	step("a camera that stops sending pictures is named in the status, and the file goes on");
	obs_source_t *a = make_cam("Dead A", 640, 360, 30, 1);
	obs_source_t *b = make_cam("Live B", 640, 360, 30, 2);
	configure({{a, false}, {b, false}});
	size_t mark = log_mark();
	start_rec();
	CHECK(wait_recording(2), "status:\n%s", status().c_str());
	sleep_s(2);
	CHECK(status().find("NO PICTURE") == std::string::npos);
	bench::pause_camera(a, true);
	CHECK(wait_until([&] { return status().find("Dead A: recording") != std::string::npos && status().find("NO PICTURE from the camera since") != std::string::npos; }, 12000), "status:\n%s", status().c_str());
	CHECK(log_has("sends no picture since", mark));
	CHECK(status().find("Live B: recording, ") != std::string::npos && status().find("Live B: recording, ") < status().size());
	{
		std::string st = status();
		size_t b_at = st.find("Live B");
		CHECK(st.find("NO PICTURE", b_at) == std::string::npos, "the good camera is not named:\n%s", st.c_str());
	}
	bench::pause_camera(a, false);
	CHECK(wait_until([&] { return status().find("NO PICTURE") == std::string::npos; }, 8000), "status:\n%s", status().c_str());
	CHECK(log_has("sends pictures again", mark));
	stop_rec();
	CHECK(wait_until(idle, 10000));
	obs_source_release(a);
	obs_source_release(b);
	configure({});
	sleep_s(1.1);
}

static void scenario_start_times()
{
	step("start-times.txt names the start of every file, and the reason of a file that was lost stays in the status");
	obs_source_t *a = make_cam("Time A", 640, 360, 30, 1);
	obs_source_t *b = make_cam("Time B", 640, 360, 30, 2);
	obs_source_t *bad = make_cam("Time bad", 640, 360, 30, 3);
	Opt o;
	o.fail_item = "Time bad";
	configure({{a, false}, {b, false}, {bad, false}}, o);
	start_rec();
	CHECK(wait_recording(2), "status:\n%s", status().c_str());
	sleep_s(2);
	stop_rec();
	CHECK(wait_until(idle, 10000));
	std::ifstream f(newest_session() + "/start-times.txt");
	std::stringstream ss;
	ss << f.rdbuf();
	std::string t = ss.str();
	CHECK(t.find("Time A.mp4: begins ") != std::string::npos && t.find("Time B.mp4: begins ") != std::string::npos, "start-times.txt:\n%s", t.c_str());
	CHECK(t.find("Time bad.mp4: was never started") != std::string::npos, "start-times.txt:\n%s", t.c_str());
	CHECK(status().find("Time bad: ") != std::string::npos && status().find("Not everything was recorded") != std::string::npos,
	      "the reason is still there after the recording:\n%s", status().c_str());
	obs_source_release(a);
	obs_source_release(b);
	obs_source_release(bad);
	configure({});
	sleep_s(1.1);
}

// ------------------------------------------------------------------------------------------ the NTJ Doctor

static std::string doctor_json()
{
	calldata_t cd;
	calldata_init(&cd);
	proc_handler_call(obs_get_proc_handler(), "ntj_doctor_section_capture", &cd);
	const char *j = nullptr;
	calldata_get_string(&cd, "json", &j);
	std::string r = j ? j : "";
	calldata_free(&cd);
	return r;
}

static void scenario_doctor()
{
	using namespace ntj::doctor;
	step("the NTJ Doctor: the plugin gives a valid section; the menu entry exists; nothing runs while the window is closed");
	const int menu0 = fake_menu_count();
	const int threads0 = thread_count();
	obs_post_load_modules(); // OBS calls obs_module_post_load of every module
	CHECK(fake_menu_count() == menu0 + 1, "the doctor's menu entry: %d -> %d", menu0, fake_menu_count());
	{
		calldata_t cd;
		calldata_init(&cd);
		CHECK(proc_handler_call(obs_get_proc_handler(), "ntj_doctor_offer_capture", &cd));
		long long version = 0;
		calldata_get_int(&cd, "version", &version);
		CHECK(version == kVersion, "offer: %lld", version);
		calldata_free(&cd);
	}
	CHECK(thread_count() <= threads0, "the doctor started a thread while its window is closed: %d -> %d", threads0, thread_count());

	obs_source_t *cam = make_cam("Doc cam", 1920, 1080, 30, 1);
	obs_source_t *cam2 = make_cam("Doc cam 2", 1280, 720, 30, 2);
	obs_source_t *gfx = make_gfx("Doc screen", 640, 360, 0xFF0000FF, 0);
	configure({{cam, false}, {cam2, false}, {gfx, false}});
	ParseResult r = parse_section(doctor_json(), "capture");
	CHECK(r.ok, "refused: %s", r.error.c_str());
	CHECK(r.problems.empty(), "parts left out: %s", r.problems.empty() ? "" : r.problems[0].c_str());
	CHECK(r.section.plugin == "capture" && r.section.contract == kContract && !r.section.plugin_version.empty());
	CHECK(r.section.state == "3 items are ticked; not recording now.", "state: %s", r.section.state.c_str());
	int encode = 0, canvas = 0;
	bool x264 = false, inactive = true;
	for (const Workload &w : r.section.workloads) {
		encode += w.kind == Kind::Encode ? w.count : 0;
		canvas += w.kind == Kind::Canvas ? w.count : 0;
		inactive = inactive && !w.active;
		if (w.kind == Kind::Encode && w.encoder == Encoder::X264)
			x264 = w.preset == "ultrafast" && w.threads == 1 && w.rate_control == "cqp" && w.quality == 21 && w.bframes == 0;
	}
	CHECK(encode == 3 && canvas == 1, "encode %d canvas %d", encode, canvas);
	CHECK(x264 && inactive, "x264 settings of the section");
	CHECK(r.section.disk_kb_per_s > 0 && !r.section.disk_path.empty(), "disk %.0f path '%s'", r.section.disk_kb_per_s, r.section.disk_path.c_str());

	// while the files record, their workloads are active
	start_rec();
	CHECK(wait_recording(3), "status:\n%s", status().c_str());
	r = parse_section(doctor_json(), "capture");
	CHECK(r.ok && r.problems.empty());
	bool all_active = !r.section.workloads.empty();
	for (const Workload &w : r.section.workloads)
		all_active = all_active && w.active;
	CHECK(all_active, "workloads while recording: %s", r.section.state.c_str());
	CHECK(r.section.state.find("Recording 3 files") == 0, "state: %s", r.section.state.c_str());
	stop_rec();
	CHECK(wait_until(idle, 10000));
	r = parse_section(doctor_json(), "capture");
	CHECK(r.ok && r.section.state == "3 items are ticked; not recording now.", "state: %s", r.section.state.c_str());
	obs_source_release(cam);
	obs_source_release(cam2);
	obs_source_release(gfx);
	configure({});
	sleep_s(1.1);
}

// ------------------------------------------------------------------------------ CPU table

// Processor seconds per second of the whole process, split by the name of the thread. The test cameras are not
// on the program, so nothing is drawn for them: "graphics" is the renderer of an empty program (and of the
// canvas of a canvas item, which is software OpenGL here), "cameras" is the test, and "rest" is OBS's audio and
// video threads, the tap, the encoders and the files, which is what the plugin adds to.
struct Sample {
	double total = 0, graphics = 0, cameras = 0, rest = 0;
	uint32_t lagged = 0, skipped = 0, frames = 0;
	uint64_t lost = 0, slots = 0; // pictures that the encoders of the files had no room for, and pictures due, in the sample
	double mhz = 0;       // average clock of the processors during the sample (0: not known)
	double throttled = 0; // seconds the container was held back by its processor cap during the sample
};

// A processor that runs at a low clock makes everything look dearer, and a container that is held back by its cap
// makes the encoders fall behind: a row measured like that is marked, and is not used for the table.
static double clock_mhz()
{
	double sum = 0;
	int n = 0;
	for (int c = 0; c < 256; c++) {
		std::ifstream f("/sys/devices/system/cpu/cpu" + std::to_string(c) + "/cpufreq/scaling_cur_freq");
		double khz = 0;
		if (!(f >> khz))
			break;
		sum += khz / 1000.0;
		n++;
	}
	return n ? sum / n : 0;
}

static double throttled_seconds()
{
	std::ifstream f("/sys/fs/cgroup/cpu.stat");
	std::string key;
	double v = 0;
	while (f >> key >> v)
		if (key == "throttled_usec")
			return v / 1e6;
	return 0;
}

// The pictures that the files lost: the counters of the video_t that each file's encoder reads (a picture that the encoder
// had no room for is repeated in the file instead, and OBS and the stream notice nothing). Read from OBS's own outputs, so
// that the test does not rest on the plugin's own bookkeeping.
struct LossSum {
	uint64_t lost = 0, slots = 0;
};
static LossSum loss_sum()
{
	LossSum r;
	obs_enum_outputs(
		[](void *p, obs_output_t *o) {
			const char *name = obs_output_get_name(o);
			if (!name || strncmp(name, "ntj-capture file ", 17) != 0)
				return true;
			obs_encoder_t *e = obs_output_get_video_encoder(o);
			video_t *v = e ? obs_encoder_video(e) : nullptr;
			if (v) {
				((LossSum *)p)->lost += video_output_get_skipped_frames(v);
				((LossSum *)p)->slots += video_output_get_total_frames(v);
			}
			return true;
		},
		&r);
	return r;
}

// `canvas_files`: files of scenes and drawn sources. OBS's own thread draws their canvases, so every frame that it lagged is a
// picture missing from each of them (OBS writes the old one again and the video_t's skipped counter never sees it): the
// lagged frames of the main output are added to their lost pictures, once for each file. The plugin counts the same.
static Sample sample(double seconds, int canvas_files = 0)
{
	const LossSum loss0 = loss_sum();
	video_t *main_video = obs_get_video();
	uint32_t l0 = obs_get_lagged_frames(), t0 = obs_get_total_frames();
	uint32_t s0 = main_video ? (uint32_t)video_output_get_skipped_frames(main_video) : 0;
	double thr0 = throttled_seconds();
	std::atomic<bool> done{false};
	double mhz_sum = 0;
	int mhz_n = 0;
	std::thread clk([&] { // the clock is read every half second while the threads are measured
		while (!done) {
			double m = clock_mhz();
			if (m > 0) {
				mhz_sum += m;
				mhz_n++;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(500));
		}
	});
	auto th = bench::measure_threads(seconds);
	done = true;
	clk.join();
	Sample r;
	r.mhz = mhz_n ? mhz_sum / mhz_n : 0;
	r.throttled = throttled_seconds() - thr0;
	for (auto &t : th)
		r.total += t.cpu;
	r.graphics = bench::cpu_of(th, "libobs: graphic") + bench::cpu_of(th, "llvmpipe");
	r.cameras = bench::cpu_of(th, "ntj-bench-cam");
	r.rest = r.total - r.graphics - r.cameras;
	r.lagged = obs_get_lagged_frames() - l0;
	r.frames = obs_get_total_frames() - t0;
	r.skipped = main_video ? (uint32_t)video_output_get_skipped_frames(main_video) - s0 : 0;
	const LossSum loss1 = loss_sum();
	r.lost = loss1.lost >= loss0.lost ? loss1.lost - loss0.lost : 0;
	r.slots = loss1.slots >= loss0.slots ? loss1.slots - loss0.slots : 0;
	r.lost += (uint64_t)r.lagged * (uint64_t)canvas_files;
	if (r.lost > r.slots)
		r.lost = r.slots;
	return r;
}

static void print_row(const char *label, const Sample &s, double base_rest)
{
	// More than 5 percent of the pictures lost: the cost shown is of files that were not really made, so the row does not fit.
	char lostcol[48];
	if (s.slots == 0)
		std::snprintf(lostcol, sizeof(lostcol), "%s", "-");
	else
		std::snprintf(lostcol, sizeof(lostcol), "%4.1f %% (%llu of %llu)%s", 100.0 * (double)s.lost / (double)s.slots, (unsigned long long)s.lost,
			      (unsigned long long)s.slots, ntjc::does_not_fit(s.lost, s.slots) ? " DOES NOT FIT" : "");
	std::printf("  | %-50s | %5.2f | %5.2f | %5.2f | %5.2f | %+5.2f | %3u / %3u of %u | %-34s | %4.0f MHz%s |\n", label, s.total, s.graphics,
		    s.cameras, s.rest, s.rest - base_rest, s.lagged, s.skipped, s.frames, lostcol, s.mhz,
		    s.throttled > 0.05 ? (std::string(", HELD BACK ") + std::to_string((int)(s.throttled * 1000)) + " ms (not valid)").c_str() : "");
	std::fflush(stdout);
}

static void print_header()
{
	std::printf("  | %-50s | %5s | %5s | %5s | %5s | %5s | %-17s | %-34s |\n", "case", "total", "draw", "cams", "rest", "plugin", "lagged/skipped", "lost pictures of the files");
	std::printf("  (the plugin column is rest minus the rest of OBS alone; a row that was held back by the container cap is not valid;\n"
		    "   a row that lost more than 5 percent of the pictures of its files DOES NOT FIT: the files jerk, however low the cost looks)\n");
}

// Records n items for a while and returns what it costs, minus the part that exists without them.
static Sample measure_case(const char *label, const std::string &kind, int n, uint32_t w, uint32_t h, const char *limit,
			   double base_rest, const char *fps = "30")
{
	std::vector<obs_source_t *> srcs;
	std::vector<Pick> picks;
	for (int i = 0; i < n; i++) {
		std::string name = (kind == "gfx" ? "G" : "C") + std::to_string(i);
		obs_source_t *s;
		if (kind == "gfx")
			s = make_gfx(name.c_str(), w, h, 0xFF0000FF, 0);
		else if (kind == "noisy")
			s = make_noisy(name.c_str(), w, h, true, 0);
		else if (kind == "plain")
			s = make_noisy(name.c_str(), w, h, false, 0);
		else if (kind == "sound")
			s = make_noisy(name.c_str(), w, h, false, 440);
		else
			s = make_cam(name.c_str(), w, h, 30, 1 + i, kind == "i420" ? VIDEO_FORMAT_I420 : VIDEO_FORMAT_NV12);
		srcs.push_back(s);
		picks.push_back({s, kind == "sound"});
	}
	Opt o;
	o.stop_wait = 90;
	o.limit = limit;
	o.fps = fps;
	configure(picks, o);
	start_rec();
	bool ok = wait_recording(n, 20000);
	CHECK(ok, "case '%s': status:\n%s", label, status().c_str());
	sleep_s(3);
	Sample u = sample(6, kind == "gfx" ? n : 0);
	print_row(label, u, base_rest);
	stop_rec();
	// on a saturated machine the encoders need a while to catch up with their backlog (stop_wait is 90 s)
	CHECK(wait_until(idle, 100000), "case '%s': the files did not finish", label);
	for (auto *s : srcs)
		obs_source_release(s);
	configure({});
	sleep_s(1.1);
	return u;
}

static void scenario_cpu_table()
{
	step("CPU use: process seconds per second. Main output 1920x1080 at 60 fps, black; the cameras are not on the program");
	std::printf("  processor: %s\n", bench::cpu_name().c_str());
	print_header();
	Sample idle_s = sample(6);
	print_row("OBS alone, nothing recorded", idle_s, idle_s.rest);
	double b = idle_s.rest;
	measure_case("1 camera 720p30, file 720p", "cam", 1, 1280, 720, "720", b);
	measure_case("4 cameras 720p30, files 720p", "cam", 4, 1280, 720, "720", b);
	measure_case("8 cameras 720p30, files 720p", "cam", 8, 1280, 720, "720", b);
	measure_case("1 camera 1080p30, file 720p (scaled)", "cam", 1, 1920, 1080, "720", b);
	measure_case("4 cameras 1080p30, files 720p (scaled)", "cam", 4, 1920, 1080, "720", b);
	// (8 cameras of 1080p are not measured: eight test cameras of that size need about 400 MB in the test alone, and with
	// the 1.5 GB cap the run is killed when the files fall behind.)
	measure_case("1 camera 1080p30, file 1080p", "cam", 1, 1920, 1080, "0", b);
	measure_case("1 camera 1080p30 as I420, file 720p", "i420", 1, 1920, 1080, "720", b);
	measure_case("4 cameras 720p30 with a noisy picture", "noisy", 4, 1280, 720, "720", b);
	// the same quiet picture without and with own sound (track 2): the difference is the second AAC encoder of each file
	measure_case("4 cameras 720p30, quiet picture, no own sound", "plain", 4, 1280, 720, "720", b);
	measure_case("4 cameras 720p30, quiet picture, own sound", "sound", 4, 1280, 720, "720", b);

	// The stream alone needs more than the 2 processors of the default run; only with NTJ_CPUS=4 (./build.sh linux).
	const char *cpus = getenv("NTJ_CPUS");
	if (!cpus || atoi(cpus) < 4) {
		std::printf("  (no stream case: the stream alone does not fit on 2 processors; run NTJ_CPUS=4 ./build.sh linux)\n");
		return;
	}
	step("a running stream (x264 veryfast, 6000 kbit/s) and 8 cameras 720p30");
	std::string err;
	auto stream = bench::MainStream::start("veryfast", 6000, err);
	CHECK(stream != nullptr, "main stream: %s", err.c_str());
	if (stream) {
		sleep_s(2);
		uint64_t p0 = stream->packets();
		Sample base = sample(6);
		uint64_t p1 = stream->packets();
		print_row("stream alone (x264 veryfast)", base, idle_s.rest);
		uint64_t q0 = stream->packets();
		Sample with4 = measure_case("stream + 4 cameras 720p30, files 720p", "cam", 4, 1280, 720, "720", base.rest);
		std::printf("  the stream: lagged %u skipped %u of %u frames with 4 files\n", with4.lagged, with4.skipped, with4.frames);
		Sample with = measure_case("stream + 8 cameras 720p30, files 720p", "cam", 8, 1280, 720, "720", base.rest);
		uint64_t q1 = stream->packets();
		std::printf("  the stream: lagged %u skipped %u of %u frames alone; lagged %u skipped %u of %u frames with 8 files\n", base.lagged,
			    base.skipped, base.frames, with.lagged, with.skipped, with.frames);
		std::printf("  packets of the stream: %llu in the 6 s alone, %llu in the whole run with the files\n", (unsigned long long)(p1 - p0),
			    (unsigned long long)(q1 - q0));
		stream.reset();
	}
}

// The canvas path draws in software OpenGL here: 1280x720 at 30 fps for the main output (the machine cannot draw more),
// in a process of its own because OBS cannot change its video settings while it runs.
static int canvas_cpu_main(const char *plugin, const char *data)
{
	if (!init_env(plugin, data, 1280, 720, 30, "canvas"))
		return 1;
	step("CPU use of the canvas path: main output 1280x720 at 30 fps (the drawing is software OpenGL)");
	print_header();
	Sample idle_s = sample(6);
	print_row("OBS alone, nothing recorded", idle_s, idle_s.rest);
	measure_case("1 drawing source 720p, canvas path", "gfx", 1, 1280, 720, "720", idle_s.rest);
	measure_case("4 drawing sources 720p, canvas path", "gfx", 4, 1280, 720, "720", idle_s.rest);
	std::printf("%d checks passed, %d failed\n", g_pass, g_fail);
	std::fflush(stdout);
	bench::stop_obs();
	_exit(g_fail ? 1 : 0);
}


// ------------------------------------------------------------------------------ files that do not finish

// An output like mp4_output on a disk that hangs: it ends when the first packet after the stop arrives, and that packet
// callback does not return until the test lets it. The output stays "active" meanwhile, with the encoders connected, as
// OBS's own output does inside mp4_output_actual_stop while it waits for the disk.
static std::atomic<bool> g_hang{false};
static std::atomic<int> g_slow_ms{0}; // every video packet takes this long: the encoders fall behind and pictures are lost
static std::atomic<int> g_stuck_ended{0};
static std::atomic<bool> g_never_stops{false}; // after the stop the output never ends by itself (no stop packet comes): only a force ends it
static std::mutex g_hang_mx;
static std::condition_variable g_hang_cv;

struct StuckOut {
	obs_output_t *out = nullptr;
	std::atomic<bool> stopping{false}, ended{false};
};
static const char *stuck_name(void *) { return "NTJ test output that hangs"; }
static void *stuck_create(obs_data_t *, obs_output_t *o)
{
	auto *s = new StuckOut;
	s->out = o;
	return s;
}
static void stuck_destroy(void *d) { delete (StuckOut *)d; }
static bool stuck_start(void *d)
{
	auto *s = (StuckOut *)d;
	if (!obs_output_can_begin_data_capture(s->out, 0) || !obs_output_initialize_encoders(s->out, 0))
		return false;
	return obs_output_begin_data_capture(s->out, 0);
}
static void stuck_stop(void *d, uint64_t) { ((StuckOut *)d)->stopping = true; }
static void stuck_packet(void *d, struct encoder_packet *pkt)
{
	auto *s = (StuckOut *)d;
	if (pkt && pkt->type == OBS_ENCODER_VIDEO && g_slow_ms > 0 && !s->stopping)
		std::this_thread::sleep_for(std::chrono::milliseconds(g_slow_ms.load()));
	if (s->stopping && g_never_stops)
		return;
	if (!s->stopping || s->ended.exchange(true))
		return;
	const bool hung = g_hang.load(); // an output that ends while the disk does not hang is not one of the stuck ones
	if (hung)
		std::printf("    [test] '%s': first packet after the stop, waits for the disk\n", obs_output_get_name(s->out));
	{
		std::unique_lock<std::mutex> lk(g_hang_mx);
		g_hang_cv.wait(lk, [] { return !g_hang.load(); });
	}
	obs_output_end_data_capture(s->out);
	if (hung) {
		g_stuck_ended++;
		std::printf("    [test] '%s': ended\n", obs_output_get_name(s->out));
	}
}
static void register_stuck_output()
{
	obs_output_info info = {};
	info.id = "ntj_test_stuck_output";
	info.flags = OBS_OUTPUT_AV | OBS_OUTPUT_ENCODED | OBS_OUTPUT_MULTI_TRACK;
	info.get_name = stuck_name;
	info.create = stuck_create;
	info.destroy = stuck_destroy;
	info.start = stuck_start;
	info.stop = stuck_stop;
	info.encoded_packet = stuck_packet;
	obs_register_output(&info);
}

// In a process of its own, because what is given up stays until OBS ends (and is not freed at the end of this test).
// The files of three items do not finish; the scene collection changes meanwhile (the files get 2 s), the sources are
// deleted, OBS goes on drawing, and then the disk comes back. Nothing may crash, hang, or hold a source.
// Pictures are lost while the encoders cannot keep up (every video packet takes 0.4 s here): the owner is told in the
// status and in one message, the files are not ended for it, and the end message lists them. The disk does not hang here.
static void abandon_loss_phase()
{
	step("the encoders fall behind: pictures are lost, and the owner is told (status, one message, log, end message)");
	obs_source_t *cam = make_cam("Slow cam", 1280, 720, 30, 1);
	obs_source_t *cam2 = make_cam("Slow cam 2", 640, 360, 30, 2);
	Opt o;
	o.stop_wait = 20;
	o.output_id = "ntj_test_stuck_output";
	configure({{cam, false}, {cam2, false}}, o);
	size_t lmark = log_mark();
	start_rec();
	CHECK(wait_recording(2), "status:\n%s", status().c_str());
	sleep_s(2);
	CHECK(status().find("PICTURES ARE LOST") == std::string::npos, "status before:\n%s", status().c_str());
	g_slow_ms = 400;
	CHECK(wait_until([] { return status().find("PICTURES ARE LOST (") != std::string::npos; }, 30000), "status:\n%s", status().c_str());
	std::string st = status();
	CHECK(st.find("\nPICTURES ARE LOST: the processor is too slow for all these files") != std::string::npos, "the line over the files is missing:\n%s", st.c_str());
	CHECK(st.find("recording,") != std::string::npos, "the files go on:\n%s", st.c_str());
	sleep_s(4);
	CHECK(log_count("PICTURES ARE LOST in the file of", lmark) >= 1 && log_count("PICTURES ARE LOST in the file of", lmark) <= 2,
	      "one message (the log has it from report and from the box): %d", log_count("PICTURES ARE LOST in the file of", lmark));
	CHECK(!log_has("was ended to protect the stream", lmark), "a file was ended for lost pictures");
	g_slow_ms = 0;
	stop_rec();
	CHECK(wait_until(idle, 40000), "status:\n%s", status().c_str());
	st = status();
	CHECK(st.find("PICTURES WERE LOST") != std::string::npos && st.find("Slow cam: ") != std::string::npos, "the lost pictures are in the end message:\n%s", st.c_str());
	obs_source_release(cam);
	obs_source_release(cam2);
	configure({});
	// anything that was given up ends at once (the disk does not hang), and a new recording is allowed again
	sleep_s(2);
}

// The PC is so slow that the packet that lets the output finish does not arrive in time. The plugin ends the file by force
// (obs_output_signal_stop): it is cut where it is, mp4_output's own stop code never runs. The owner must be told that, like for
// a file that was given up: status, end message, the log and start-times.txt must not say "recorded until the stop".
static void abandon_forced_phase()
{
	step("a file that is ended by force is named: status, end message, log and start-times.txt (not 'stopped')");
	obs_source_t *cam = make_cam("Forced cam", 640, 360, 30, 1);
	Opt o;
	o.stop_wait = 2;
	o.output_id = "ntj_test_stuck_output";
	configure({{cam, false}}, o);
	size_t mark = log_mark();
	start_rec();
	CHECK(wait_recording(1), "status:\n%s", status().c_str());
	sleep_s(2);
	g_never_stops = true;
	stop_rec();
	CHECK(wait_until(idle, 20000), "status:\n%s", status().c_str());
	g_never_stops = false;
	const std::string st = status();
	CHECK(st.find("Not everything was recorded to the end") != std::string::npos && st.find("Forced cam: the PC was too slow to finish the file in time") != std::string::npos,
	      "the end message names the file:\n%s", st.c_str());
	CHECK(log_has("was cut short", mark), "no message in the log");
	CHECK(!log_has("the file did not finish; its parts stay", mark), "the file was not given up: it ended by the force");
	std::ifstream times(newest_session() + "/start-times.txt");
	std::string tt((std::istreambuf_iterator<char>(times)), std::istreambuf_iterator<char>());
	CHECK(tt.find("ended: the PC was too slow") != std::string::npos && tt.find("recorded until the stop") == std::string::npos, "start-times.txt:\n%s", tt.c_str());
	obs_source_release(cam);
	configure({});
	sleep_s(1.1);
}

// OBS's own thread lags while a drawn source is recorded: the canvas is drawn by that thread, so the file repeats the old
// picture. Nothing reaches the video_t's skipped counter, so only OBS's lagged frames show it.
static void canvas_loss_phase()
{
	step("OBS lags while a drawn source is recorded: the pictures lost in its file are counted and the owner is told");
	obs_source_t *g = make_gfx("Lag screen", 640, 360, 0xFF0000FF, 0);
	Opt o;
	o.stop_wait = 30;
	configure({{g, false}}, o);
	size_t mark = log_mark();
	start_rec();
	CHECK(wait_recording(1), "status:\n%s", status().c_str());
	sleep_s(4);
	CHECK(status().find("PICTURES ARE LOST") == std::string::npos, "status before:\n%s", status().c_str());
	g_gfx_render_ms = 50;
	CHECK(wait_until([] { return status().find("PICTURES ARE LOST (") != std::string::npos; }, 40000), "status:\n%s", status().c_str());
	g_gfx_render_ms = 0;
	CHECK(log_has("PICTURES ARE LOST in the file of 'Lag screen'", mark), "no message");
	stop_rec();
	CHECK(wait_until(idle, 60000), "status:\n%s", status().c_str());
	const std::string st = status();
	CHECK(st.find("PICTURES WERE LOST") != std::string::npos && st.find("Lag screen: ") != std::string::npos, "the end message:\n%s", st.c_str());
	obs_source_remove(g);
	obs_source_release(g);
	configure({});
	sleep_s(1.1);
}

static obs_source_t *g_after_cam = nullptr;
static int abandon_main(const char *plugin, const char *data)
{
	if (!init_env(plugin, data, 1920, 1080, 60, "abandon"))
		return 1;
	register_stuck_output();
	abandon_loss_phase();
	abandon_forced_phase();
	canvas_loss_phase();
	step("files that do not finish: the sources are let go of, nothing is freed under OBS's threads");
	obs_source_t *cam = make_cam("Stuck cam", 1280, 720, 30, 1);
	obs_source_t *cam2 = make_cam("Stuck cam 2", 640, 360, 30, 2);
	obs_source_t *gfx = make_gfx("Stuck screen", 640, 360, 0xFF0000FF, 440);
	obs_weak_source_t *weak_cam = obs_source_get_weak_source(cam);
	obs_weak_source_t *weak_cam2 = obs_source_get_weak_source(cam2);
	Opt o;
	o.stop_wait = 2;
	o.output_id = "ntj_test_stuck_output";
	configure({{cam, false}, {cam2, true}, {gfx, true}}, o);
	size_t mark = log_mark();
	start_rec();
	CHECK(wait_recording(3), "status:\n%s", status().c_str());
	sleep_s(2);

	g_hang = true;
	auto t0 = std::chrono::steady_clock::now();
	fake_fire_event(OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP); // waits for the files, at most 8 s
	double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
	std::printf("    the event took %.1f s\n", secs);
	CHECK(secs < 7.5, "OBS must not wait for ever: %.1f s", secs);
	CHECK(idle(), "the session is over: %s", status().c_str());
	CHECK(log_has("the file did not finish", mark));
	CHECK(log_has("the sound feed stays", mark), "the feed of track 1 must not be closed under the encoders");
	// the owner is told that the ends of the files may be missing: in the log, and in the status after the recording
	CHECK(log_has("did not finish: the disk did not finish the file in time", mark), "no message about the given-up files");
	{
		std::string st = status();
		CHECK(st.find("Not everything was recorded to the end") != std::string::npos && st.find("the disk did not finish the file in time") != std::string::npos &&
			      st.find("Stuck cam: ") != std::string::npos,
		      "status:\n%s", st.c_str());
	}
	// a new recording does not start while the disk hangs (its folder would be made on the same disk, on OBS's thread)
	{
		step("a start while the disk still hangs is refused with a reason; after the disk is back it works");
		obs_source_t *after = make_cam("After cam", 640, 360, 30, 5);
		Opt o2;
		configure({{after, false}}, o2);
		int before_dirs = dirs_in_base();
		start_rec();
		sleep_s(0.5);
		CHECK(idle(), "status:\n%s", status().c_str());
		CHECK(status().find("the disk does not answer") != std::string::npos, "status:\n%s", status().c_str());
		CHECK(dirs_in_base() == before_dirs, "a folder was made on the disk that hangs");
		g_after_cam = after;
	}

	// no source is held: when the owner lets go, it is gone, also the drawing one that a canvas drew
	obs_source_release(cam);
	obs_source_release(cam2);
	obs_source_remove(gfx);
	obs_source_release(gfx);
	CHECK(wait_until([] { return g_gfx_alive == 0; }, 3000), "the drawing source is still alive: %d", g_gfx_alive.load());
	obs_source_t *back = obs_weak_source_get_source(weak_cam);
	CHECK(back == nullptr, "a camera is still held by the plugin");
	obs_source_release(back);
	back = obs_weak_source_get_source(weak_cam2);
	CHECK(back == nullptr, "a camera with own sound is still held by the plugin");
	obs_source_release(back);
	obs_weak_source_release(weak_cam);
	obs_weak_source_release(weak_cam2);
	sleep_s(2); // OBS draws on; the canvases of the given-up files must not draw the freed sources

	// the disk is back: OBS's threads finish the files and disconnect the encoders from the sound feed
	{
		std::lock_guard<std::mutex> lk(g_hang_mx);
		g_hang = false;
	}
	g_hang_cv.notify_all();
	CHECK(wait_until([] { return g_stuck_ended == 3; }, 30000), "the files ended: %d", g_stuck_ended.load());
	sleep_s(2);
	{
		start_rec(); // the same start again, the disk is back
		CHECK(wait_recording(1), "a start after the disk came back:\n%s", status().c_str());
		sleep_s(1);
		stop_rec();
		CHECK(wait_until(idle, 15000));
		obs_source_release(g_after_cam);
		g_after_cam = nullptr;
		configure({});
	}
	std::printf("%d checks passed, %d failed\n", g_pass, g_fail);
	std::fflush(stdout);
	_exit(g_fail ? 1 : 0);
}

// --------------------------------------------------------------------------------- the kill

static bool init_env(const char *plugin, const char *data, uint32_t w, uint32_t h, uint32_t fps, const char *sub)
{
	g_base = g_work + "/" + sub + "-out";
	fs::create_directories(g_base);
	fs::create_directories(g_work + "/" + sub + "-profile");
	std::string err = bench::start_obs(w, h, fps);
	if (!err.empty()) {
		std::printf("FAIL start_obs: %s\n", err.c_str());
		return false;
	}
	base_set_log_handler(log_handler, nullptr); // start_obs installs its own
	register_gfx();
	register_noisy();
	err = bench::load_plugin(plugin, data);
	if (!err.empty()) {
		std::printf("FAIL load_plugin: %s\n", err.c_str());
		return false;
	}
	fake_set_profile((g_work + "/" + sub + "-profile").c_str(), (g_work + "/" + sub + "-basic.ini").c_str(), "Simple", g_base.c_str(), "");
	fake_menu("NTJ Capture settings");
	g_settings = fake_properties_source();
	return g_settings != nullptr;
}

static int child_main(const char *plugin, const char *data)
{
	// stdout is a pipe to the parent
	g_work = std::string(getenv("NTJ_WORK"));
	if (!init_env(plugin, data, 1920, 1080, 60, "kill"))
		return 1;
	obs_source_t *cam = make_cam("Cam", 1280, 720, 30, 1);
	obs_source_t *gfx = make_gfx("Screen", 480, 270, 0xFF0000FF, 440);
	configure({{cam, false}, {gfx, true}});
	start_rec();
	if (!wait_recording(2)) {
		std::printf("not recording: %s\n", status().c_str());
		return 1;
	}
	std::printf("READY\n");
	std::fflush(stdout);
	for (;;)
		sleep(1);
	return 0;
}

static void scenario_kill(const char *self, const char *plugin, const char *data)
{
	step("the process is killed in the middle of a recording");
	int fds[2];
	CHECK(pipe(fds) == 0);
	pid_t pid = fork();
	if (pid == 0) {
		dup2(fds[1], 1);
		close(fds[0]);
		setenv("NTJ_WORK", g_work.c_str(), 1);
		execl(self, self, "--child", plugin, data, g_work.c_str(), g_verify.c_str(), (char *)nullptr);
		_exit(127);
	}
	close(fds[1]);
	std::string out;
	char buf[256];
	bool ready = false;
	auto end = std::chrono::steady_clock::now() + std::chrono::seconds(60);
	while (std::chrono::steady_clock::now() < end) {
		fd_set set;
		FD_ZERO(&set);
		FD_SET(fds[0], &set);
		timeval tv = {1, 0};
		if (select(fds[0] + 1, &set, nullptr, nullptr, &tv) > 0) {
			ssize_t n = read(fds[0], buf, sizeof(buf) - 1);
			if (n <= 0)
				break;
			buf[n] = 0;
			out += buf;
			if (out.find("READY") != std::string::npos) {
				ready = true;
				break;
			}
		}
	}
	CHECK(ready, "the child did not start recording: %s", out.c_str());
	sleep_s(6);
	kill(pid, SIGKILL);
	int stt = 0;
	waitpid(pid, &stt, 0);
	close(fds[0]);
	std::string dir;
	for (auto &e : fs::directory_iterator(g_work + "/kill-out"))
		dir = e.path().string();
	Info c = verify(dir + "/Cam.mp4");
	Info s = verify(dir + "/Screen.mp4");
	std::printf("    after SIGKILL: Cam.mp4 %.1f s (%s bytes), Screen.mp4 %.1f s\n", num(c, "duration"), strv(c, "size").c_str(),
		    num(s, "duration"));
	CHECK(num(c, "opens") == 1 && num(c, "duration") > 3.0, "the camera file after the kill");
	CHECK(num(s, "opens") == 1 && num(s, "duration") > 3.0, "the drawing file after the kill");
	CHECK(num(s, "audio_tracks") == 2, "tracks of the drawing file: %s", strv(s, "audio_tracks").c_str());
}

// ------------------------------------------------------------------------------------- main

static void on_crash(int sig)
{
	void *frames[40];
	int n = backtrace(frames, 40);
	const char msg[] = "\nCRASH, backtrace:\n";
	(void)!write(2, msg, sizeof(msg) - 1);
	backtrace_symbols_fd(frames, n, 2);
	_exit(128 + sig);
}

int main(int argc, char **argv)
{
	signal(SIGSEGV, on_crash);
	signal(SIGABRT, on_crash);
	bool child = argc > 1 && std::strcmp(argv[1], "--child") == 0;
	bool canvas_cpu = argc > 1 && std::strcmp(argv[1], "--canvas-cpu") == 0;
	bool abandon = argc > 1 && std::strcmp(argv[1], "--abandon") == 0;
	int a = child || canvas_cpu || abandon ? 2 : 1;
	if (argc < a + 4) {
		std::printf("usage: headless_test <plugin.so> <plugin data dir> <work dir> <verify_media.py>\n");
		return 2;
	}
	const char *plugin = argv[a];
	const char *data = argv[a + 1];
	g_work = argv[a + 2];
	g_verify = argv[a + 3];
	if (child)
		return child_main(plugin, data);
	if (canvas_cpu)
		return canvas_cpu_main(plugin, data);
	if (abandon)
		return abandon_main(plugin, data);

	step("start libobs at 1920x1080, 60 fps, load the plugin");
	if (!init_env(plugin, data, 1920, 1080, 60, "main"))
		return 1;
	// the first scenario opens the settings window itself
	g_settings = nullptr;

	scenario_menu_and_settings();
	report_survivors("after menu_and_settings");
	scenario_three_items(true);
	scenario_defaults();
	scenario_eight();
	report_survivors("after eight");
	scenario_live_unchanged();
	scenario_silent_sound_first();
	report_survivors("after silent_sound_first");
	scenario_rename_delete();
	report_survivors("after rename_delete");
	scenario_names();
	report_survivors("after names");
	scenario_failures();
	report_survivors("after failures");
	scenario_obs_events();
	report_survivors("after obs_events");
	scenario_guard();
	scenario_restart_while_finishing();
	scenario_size_of_source();
	scenario_nothing_ticked();
	scenario_recreated_source();
	scenario_collection_change_restarts();
	scenario_collection_change_by_hand();
	scenario_doctor();
	scenario_dead_camera();
	scenario_start_times();
	report_survivors("after the new scenarios");
	const bool quick = getenv("NTJ_QUICK") && *getenv("NTJ_QUICK"); // working on the tests: no kill test, no CPU table
	if (!quick) {
		scenario_kill(argv[0], plugin, data);
		scenario_cpu_table();
	}

	{
		step("files that do not finish, in a process of its own (freed memory is filled with a pattern)");
		std::string cmd = std::string("MALLOC_PERTURB_=165 '") + argv[0] + "' --abandon '" + plugin + "' '" + data + "' '" + g_work + "' '" + g_verify + "'";
		std::fflush(stdout);
		int rc = system(cmd.c_str());
		CHECK(rc == 0, "the abandon run returned %d", rc);
	}

	if (!quick) {
		step("the canvas path in a process of its own");
		std::string cmd = std::string("'") + argv[0] + "' --canvas-cpu '" + plugin + "' '" + data + "' '" + g_work + "' '" + g_verify + "'";
		std::fflush(stdout);
		int rc = system(cmd.c_str());
		CHECK(rc == 0, "the canvas CPU run returned %d", rc);
	}

	step("stop OBS and unload the plugin");
	CHECK(idle());
	CHECK(g_gfx_alive == 0, "test sources that were not released: %d", g_gfx_alive.load());
	{
		// a leaked test source must not push sound into an audio output that OBS has freed
		std::lock_guard<std::mutex> lk(g_gfx_mx);
		for (Gfx *g : g_gfx_all) {
			g->run = false;
			if (g->tone.joinable())
				g->tone.join();
			std::printf("    leaked test source: %s\n", obs_source_get_name(g->src));
		}
	}
	fake_reset(); // closes the fake frontend's profile config, which is test memory and not the plugin's
	bench::stop_obs();
	long leaks = bnum_allocs();
	CHECK(leaks == 0, "libobs reports %ld leaked allocations after unloading the plugin", leaks);

	std::printf("%d checks passed, %d failed\n", g_pass, g_fail);
	std::fflush(stdout);
	// two copies of libsrt in the process (OBS's and ffmpeg's) crash when it exits normally
	_exit(g_fail ? 1 : 0);
}
