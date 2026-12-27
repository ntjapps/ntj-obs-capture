// Loads the built plugin into a real libobs (no window) and records with it.
//
// The frontend API of OBS is the fake one in tests/fake_frontend.cpp (same soname, loaded first). The sources are the
// test camera of obs_bench (an async source like a real camera, so it takes the direct path) and an own source
// that draws (not async, so it takes the canvas path) and plays a tone. The files are checked with ffprobe and
// ffmpeg through tests/verify_media.py.
//
// usage: headless_test <plugin.so> <plugin data dir> <work dir> <verify_media.py>
//        headless_test --child <same>        records until it is killed (used by the kill test)
//        headless_test --panel <same>        the side panel, with the stand-in named in NTJ_STUB_PANEL; also --panel-bad
//                                            and --panel-used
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
#include <dlfcn.h>
#include <execinfo.h>
#include <signal.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <graphics/graphics.h>
#include <graphics/vec2.h>
#include <media-io/video-frame.h>
#include <media-io/video-io.h>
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

extern std::atomic<bool> g_scaler_fails; // tests/scaler_stub.cpp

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
void fake_set_dock_log(void (*fn)(const char *));
void fake_use_dock_id(const char *id);
int fake_dock_count(void);
void fake_dock(int index, char *text, int size);
int fake_dock_errors(void);
void fake_exited(void);
void fake_set_studio(bool on);
void fake_set_preview(obs_source_t *scene);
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

// A filter that makes a source half as big, like a crop.
static void register_half()
{
	obs_source_info info = {};
	info.id = "ntj_test_half";
	info.type = OBS_SOURCE_TYPE_FILTER;
	info.output_flags = OBS_SOURCE_VIDEO;
	info.get_name = [](void *) { return "NTJ test filter, half size"; };
	info.create = [](obs_data_t *, obs_source_t *self) { return (void *)self; };
	info.destroy = [](void *) {};
	info.get_width = [](void *d) { return obs_source_get_base_width(obs_filter_get_target((obs_source_t *)d)) / 2; };
	info.get_height = [](void *d) { return obs_source_get_base_height(obs_filter_get_target((obs_source_t *)d)) / 2; };
	info.video_render = [](void *d, gs_effect_t *) { obs_source_skip_video_filter((obs_source_t *)d); };
	obs_register_source(&info);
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

// ------------------------------------------------------------------------------ a camera for the loss tests

// Sends numbered pictures from its own thread at any rate, also in bursts (a camera on a busy USB or network link hands over
// several pictures at once, each with the time it was taken). `buffered` is how OBS treats most video devices by default.
struct LossCam {
	obs_source_t *src = nullptr;
	uint32_t w = 1280, h = 720, burst = 1;
	uint64_t interval = 33333333;
	std::atomic<bool> run{true};
	std::atomic<uint32_t> sent{0};
	std::thread th;
};
static const char *losscam_name(void *) { return "NTJ test camera, numbered pictures at any rate"; }
static void *losscam_create(obs_data_t *settings, obs_source_t *source)
{
	auto *c = new LossCam;
	c->src = source;
	c->w = (uint32_t)obs_data_get_int(settings, "width");
	c->h = (uint32_t)obs_data_get_int(settings, "height");
	c->burst = (uint32_t)obs_data_get_int(settings, "burst");
	c->interval = (uint64_t)(1e9 / obs_data_get_double(settings, "fps"));
	obs_source_set_async_unbuffered(source, !obs_data_get_bool(settings, "buffered"));
	c->th = std::thread([c] {
		const size_t luma = (size_t)c->w * c->h;
		std::vector<uint8_t> pic(luma * 3 / 2, 128);
		for (uint32_t y = 0; y < c->h; y++)
			for (uint32_t x = 0; x < c->w; x++)
				pic[(size_t)y * c->w + x] = (uint8_t)(40 + x * 120 / c->w + ((x / 32 + y / 32) & 1) * 30);
		float matrix[16], lo[3], hi[3];
		video_format_get_parameters_for_format(VIDEO_CS_709, VIDEO_RANGE_PARTIAL, VIDEO_FORMAT_NV12, matrix, lo, hi);
		obs_source_frame f = {};
		f.width = c->w;
		f.height = c->h;
		f.format = VIDEO_FORMAT_NV12;
		std::memcpy(f.color_matrix, matrix, sizeof(matrix));
		std::memcpy(f.color_range_min, lo, sizeof(lo));
		std::memcpy(f.color_range_max, hi, sizeof(hi));
		f.linesize[0] = f.linesize[1] = c->w;
		f.data[0] = pic.data();
		f.data[1] = pic.data() + luma;
		const uint32_t b = (uint32_t)block_of(c->w, c->h);
		uint64_t taken = os_gettime_ns();
		while (c->run) {
			taken += c->interval * c->burst;
			os_sleepto_ns(taken); // the pictures of a burst come when the last of them has been taken
			for (uint32_t i = 0; i < c->burst && c->run; i++) {
				const uint32_t n = c->sent++;
				for (uint32_t bit = 0; bit < 24; bit++)
					for (uint32_t row = 0; row < b; row++)
						std::memset(&pic[(size_t)row * c->w + (size_t)bit * b], (n >> (23 - bit)) & 1 ? 235 : 16, b);
				f.timestamp = taken - (c->burst - 1 - i) * c->interval;
				obs_source_output_video(c->src, &f);
			}
		}
	});
	return c;
}
static void losscam_destroy(void *data)
{
	auto *c = (LossCam *)data;
	c->run = false;
	if (c->th.joinable())
		c->th.join();
	delete c;
}
static void register_losscam()
{
	obs_source_info info = {};
	info.id = "ntj_test_loss_cam";
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_ASYNC_VIDEO;
	info.get_name = losscam_name;
	info.create = losscam_create;
	info.destroy = losscam_destroy;
	obs_register_source(&info);
}
static obs_source_t *make_losscam(const char *name, double fps, uint32_t burst, bool buffered, uint32_t w = 1280, uint32_t h = 720)
{
	obs_data_t *d = obs_data_create();
	obs_data_set_int(d, "width", w);
	obs_data_set_int(d, "height", h);
	obs_data_set_int(d, "burst", burst);
	obs_data_set_double(d, "fps", fps);
	obs_data_set_bool(d, "buffered", buffered);
	obs_source_t *s = obs_source_create("ntj_test_loss_cam", name, d, nullptr);
	obs_data_release(d);
	return s;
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
	bool multiview = false; // it has a test of its own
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
	obs_data_set_bool(d, "multiview", o.multiview);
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
			// start-times.txt and the two files of the switching log are checked on their own; anything else unexpected is a finding
			if (e.path().filename() != "start-times.txt" && e.path().filename() != "switch-log.jsonl" &&
			    e.path().filename() != "switch-segments.csv")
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

struct LossSum {
	uint64_t lost = 0, slots = 0;
	int files = 0;
};
static LossSum loss_of(const std::string &file, size_t from);

static std::string read_file(const std::string &path)
{
	std::ifstream f(path, std::ios::binary);
	std::stringstream ss;
	ss << f.rdbuf();
	return f ? ss.str() : "(no file)";
}

// OBS switches to another profile. As OBS does it: CHANGING first, but not for a profile that is new, duplicated or renamed.
static void use_profile(const std::string &dir, bool changing = true)
{
	fs::create_directories(dir);
	if (changing)
		fake_fire_event(OBS_FRONTEND_EVENT_PROFILE_CHANGING);
	fake_set_profile(dir.c_str(), (g_work + "/other-basic.ini").c_str(), "Simple", g_base.c_str(), "");
	fake_fire_event(OBS_FRONTEND_EVENT_PROFILE_CHANGED);
	fake_menu("NTJ Capture settings");
	g_settings = fake_properties_source();
}

static bool ticked(obs_source_t *settings, obs_source_t *src)
{
	obs_data_t *d = obs_source_get_settings(settings);
	const bool r = obs_data_get_bool(d, (std::string("v_") + obs_source_get_uuid(src)).c_str());
	obs_data_release(d);
	return r;
}

// Everything that the file system of `dir` still has room for goes into one file. Only for a small one.
static std::string fill_disk(const std::string &dir)
{
	const std::string path = dir + "/filling";
	const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
	std::vector<char> block(65536, 'x');
	size_t size = block.size(), all = 0;
	while (fd >= 0 && size > 0 && all < (size_t)300 << 20) {
		const ssize_t n = ::write(fd, block.data(), size);
		if (n > 0)
			all += (size_t)n;
		else
			size /= 2;
	}
	::close(fd);
	CHECK(fd >= 0 && size == 0, "%s could not be filled (%zu MB written)", dir.c_str(), all >> 20);
	return path;
}

static void press(obs_source_t *settings, const char *button)
{
	obs_properties_t *p = obs_source_properties(settings);
	obs_property_t *b = obs_properties_get(p, button);
	CHECK(b != nullptr, "no button %s", button);
	if (b)
		obs_property_button_clicked(b, settings);
	obs_properties_destroy(p);
}

// The profile is on a file system that is really full (/dev/shm of the container, 64 MB). OBS's own functions call the save a
// success there: the first one made the good settings the .bak and put an empty file in their place, the second lost the .bak too.
static void scenario_settings_full_disk()
{
	step("the disk of the profile is full: the settings and their .bak stay as they are, the log and the window say it, and it is tried again");
	char tmpl[] = "/dev/shm/ntj-profile-XXXXXX";
	const char *made = mkdtemp(tmpl);
	CHECK(made != nullptr);
	if (!made)
		return;
	const std::string dir = made, file = dir + "/ntj-capture.json", bak = file + ".bak";
	obs_source_t *a = make_cam("Full A", 640, 360, 30, 1), *b = make_cam("Full B", 640, 360, 30, 2);
	const std::string ub = obs_source_get_uuid(b);
	use_profile(dir);
	configure({{a, false}});
	configure({{a, true}});
	const std::string good = read_file(file), good_bak = read_file(bak);
	CHECK(good.find(obs_source_get_uuid(a)) != std::string::npos && good_bak.find(obs_source_get_uuid(a)) != std::string::npos);
	const std::string filling = fill_disk(dir);
	size_t mark = log_mark();
	configure({{a, true}, {b, false}}); // two saves in a row
	configure({{b, false}});
	CHECK(read_file(file) == good, "the settings after two saves on a full disk:\n%s", read_file(file).c_str());
	CHECK(read_file(bak) == good_bak, "the .bak after two saves on a full disk:\n%s", read_file(bak).c_str());
	CHECK(!fs::exists(file + ".tmp"), "a part of a file was left");
	CHECK(log_count("cannot save the settings to", mark) == 1, "log lines: %d", log_count("cannot save the settings to", mark));
	CHECK(status().find("THE SETTINGS CANNOT BE SAVED") != std::string::npos, "status:\n%s", status().c_str());
	CHECK(ticked(g_settings, b) && !ticked(g_settings, a), "the choice of the owner is used although it is not in the file");
	fake_fire_event(OBS_FRONTEND_EVENT_FINISHED_LOADING); // reads the settings again: not the older ones from the file
	CHECK(ticked(g_settings, b) && !ticked(g_settings, a), "the older settings were read over the choice of the owner");
	fs::remove(filling);
	press(g_settings, "refresh"); // room again, and nothing was changed: the button saves
	CHECK(read_file(file).find(ub) != std::string::npos, "not saved after there was room:\n%s", read_file(file).c_str());
	CHECK(status().find("CANNOT BE SAVED") == std::string::npos, "status:\n%s", status().c_str());
	CHECK(log_has("the settings are saved again", mark));
	use_profile(g_work + "/main-profile");
	fs::remove_all(dir);
	obs_source_release(a);
	obs_source_release(b);
	configure({});
}

// What OBS's settings window does when Cancel is pressed: the values it was opened with, on the source it was opened with.
static void cancel_window(obs_source_t *window, obs_data_t *old_values)
{
	obs_data_t *d = obs_source_get_settings(window);
	obs_data_clear(d);
	obs_data_release(d);
	obs_source_update(window, old_values);
}

static void scenario_window_over_profile_change()
{
	step("a settings window that stays open while the profile changes never writes into the settings of the new profile");
	const std::string pa = g_work + "/prof-a", pb = g_work + "/prof-b", pc = g_work + "/prof-c";
	obs_source_t *a = make_cam("Prof A", 640, 360, 30, 1), *b = make_cam("Prof B", 640, 360, 30, 2);
	const std::string ua = obs_source_get_uuid(a), ub = obs_source_get_uuid(b);
	use_profile(pa);
	configure({{a, false}});
	obs_source_t *window = obs_source_get_ref(g_settings);
	obs_data_t *cur = obs_source_get_settings(window), *old_values = obs_data_create();
	obs_data_apply(old_values, cur);
	obs_data_release(cur);

	use_profile(pb);
	CHECK(!ticked(g_settings, a), "the new profile has the ticks of the old one");
	configure({{b, false}});
	const std::string in_b = read_file(pb + "/ntj-capture.json");
	CHECK(in_b.find(ub) != std::string::npos && in_b.find(ua) == std::string::npos);
	cancel_window(window, old_values);
	CHECK(read_file(pb + "/ntj-capture.json") == in_b, "Cancel in the old window changed the new profile:\n%s", read_file(pb + "/ntj-capture.json").c_str());
	CHECK(ticked(g_settings, b) && !ticked(g_settings, a), "Cancel in the old window changed the settings in use");
	CHECK(read_file(pa + "/ntj-capture.json").find(ua) != std::string::npos, "the old profile lost its settings");
	{
		obs_properties_t *p = obs_source_properties(window);
		obs_property_t *st = obs_properties_get(p, "status");
		CHECK(st && std::strstr(obs_property_description(st), "SETTINGS OF ANOTHER PROFILE"), "the old window does not say what it shows");
		obs_properties_destroy(p);
	}
	CHECK(status().find("ANOTHER PROFILE") == std::string::npos);

	// back in the old profile, which has a new source now: the old window must not write under it either
	use_profile(pa);
	configure({{a, false}, {b, false}});
	const std::string in_a = read_file(pa + "/ntj-capture.json");
	CHECK(in_a.find(ub) != std::string::npos);
	cancel_window(window, old_values);
	CHECK(read_file(pa + "/ntj-capture.json") == in_a, "Cancel in an old window changed the profile that is in use again");

	// the profile of the window is removed (as a rename does): nothing is written, nothing is complained about
	use_profile(pc);
	fs::remove_all(pa);
	const size_t mark = log_mark();
	cancel_window(window, old_values);
	CHECK(!fs::exists(pa) && log_count("cannot save the settings", mark) == 0);
	obs_data_release(old_values);
	obs_source_release(window);
	use_profile(g_work + "/main-profile");
	obs_source_release(a);
	obs_source_release(b);
	configure({});
}

// A new, duplicated or renamed profile: OBS sends only PROFILE_CHANGED. The files that were started by hand go on.
static void scenario_new_profile_while_recording()
{
	step("the profile is duplicated or renamed while files record that were started by hand: they go on, and the owner can stop them");
	obs_source_t *a = make_cam("Rename A", 640, 360, 30, 1);
	Opt o;
	o.start_with = "manual";
	configure({{a, false}}, o);
	CHECK(fake_menu("NTJ Capture start / stop"));
	CHECK(wait_recording(1), "status:\n%s", status().c_str());
	const std::string dir = newest_session();
	sleep_s(1);
	const size_t mark = log_mark();
	use_profile(g_work + "/prof-new", false);
	CHECK(log_has("the files that record go on", mark));
	sleep_s(2);
	CHECK(count_in(status(), ": recording,") == 1 && newest_session() == dir, "status:\n%s", status().c_str());
	CHECK(fake_menu("NTJ Capture start / stop"));
	CHECK(wait_until(idle, 10000), "status:\n%s", status().c_str());
	const Info i = verify(dir + "/Rename A.mp4");
	CHECK(num(i, "opens") == 1 && num(i, "duration") > 2.5, "the file: %.2f s", num(i, "duration"));
	use_profile(g_work + "/main-profile");
	obs_source_release(a);
	configure({});
	sleep_s(1.1);
}

// OBS cannot convert what a camera sends. The file repeats the last picture, and that is said, with the right reason.
static void scenario_cannot_convert()
{
	step("OBS cannot convert the pictures of a camera: they count as lost, and status, message and log do not blame the processor");
	obs_source_t *a = make_cam("Odd cam", 1600, 900, 30, 1); // 1600x900 into 1280x720 goes through OBS's scaler
	configure({{a, false}});
	const size_t mark = log_mark();
	g_scaler_fails = true;
	start_rec();
	CHECK(wait_recording(1), "status:\n%s", status().c_str());
	CHECK(wait_until([] { return status().find("Odd cam: recording") != std::string::npos && status().find("so far): OBS cannot convert") != std::string::npos; }, 15000),
	      "status:\n%s", status().c_str());
	CHECK(status().find("processor is too slow") == std::string::npos, "status:\n%s", status().c_str());
	sleep_s(3);
	CHECK(log_count("PICTURES ARE LOST in the file of 'Odd cam': OBS cannot convert", mark) == 2 && log_count("box: PICTURES ARE LOST in the file of 'Odd cam'", mark) == 1);
	CHECK(log_count("OBS cannot convert the pictures of a camera (", mark) == 1, "one line for each format, not for each picture: %d",
	      log_count("OBS cannot convert the pictures of a camera (", mark));
	stop_rec();
	CHECK(wait_until(idle, 15000));
	g_scaler_fails = false;
	const LossSum l = loss_of("Odd cam", mark);
	std::printf("    pictures lost: %llu of %llu\n", (unsigned long long)l.lost, (unsigned long long)l.slots);
	CHECK(l.slots >= 100 && l.lost + 3 >= l.slots, "all of them are lost");
	CHECK(status().find("PICTURES WERE LOST:") != std::string::npos && status().find("the processor was too slow") == std::string::npos, "status:\n%s", status().c_str());
	obs_source_release(a);
	configure({});
	sleep_s(1.1);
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
	CHECK(fs::exists(dir + "/start-times.txt") && fs::exists(dir + "/switch-log.jsonl") && fs::exists(dir + "/switch-segments.csv"),
	      "the start times and the switching log (on by default) are in the folder");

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

	// what was held during the stream is told now, within two looks of the watch
	CHECK(wait_until([&] { return log_has("box: The stream lags. The file of 'Z screen'", mark); }, 6000), "the held message never came");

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

// ------------------------------------------------------------------------- a stream of another plugin

// Streams like ntj-obs-vertical: an output with a service, an encoder and a video of its own, and OBS itself neither streams
// nor records, so no event of OBS tells the plugin anything. `slow_ms`: the encoder's thread is held up for each picture.
struct OtherStream {
	video_t *video = nullptr;
	obs_encoder_t *enc = nullptr;
	obs_output_t *out = nullptr;
	obs_service_t *service = nullptr;
	std::atomic<int> slow_ms{0};
	std::atomic<bool> run{true};
	std::thread feeder;

	static void slow(void *p, video_data *)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(((OtherStream *)p)->slow_ms.load()));
	}
	bool start()
	{
		video_output_info vi = {};
		vi.name = "ntj test vertical";
		vi.format = VIDEO_FORMAT_NV12;
		vi.fps_num = 30;
		vi.fps_den = 1;
		vi.width = 360;
		vi.height = 640;
		vi.cache_size = 6;
		vi.colorspace = VIDEO_CS_709;
		vi.range = VIDEO_RANGE_PARTIAL;
		if (video_output_open(&video, &vi) != VIDEO_OUTPUT_SUCCESS)
			return false;
		video_output_connect(video, nullptr, slow, this);
		feeder = std::thread([this] {
			auto next = std::chrono::steady_clock::now();
			while (run) {
				video_frame f;
				if (video_output_lock_frame(video, &f, 1, os_gettime_ns())) {
					std::memset(f.data[0], 100, (size_t)f.linesize[0] * 640);
					std::memset(f.data[1], 128, (size_t)f.linesize[1] * 320);
					video_output_unlock_frame(video);
				}
				next += std::chrono::microseconds(33333);
				std::this_thread::sleep_until(next);
			}
		});
		obs_data_t *d = obs_data_create();
		obs_data_set_string(d, "preset", "ultrafast");
		enc = obs_video_encoder_create("obs_x264", "test vertical video", d, nullptr);
		obs_data_release(d);
		obs_encoder_set_video(enc, video);
		service = obs_service_create("ntj_test_service", "test service", nullptr, nullptr);
		out = obs_output_create("ntj_test_stream", "test vertical stream", nullptr, nullptr);
		obs_output_set_video_encoder(out, enc);
		obs_output_set_service(out, service);
		return obs_output_start(out);
	}
	// The order of ntj-obs-vertical: the outputs first, then the encoder, then the video.
	void stop()
	{
		slow_ms = 0;
		obs_output_stop(out);
		wait_until([&] { return !obs_output_active(out); }, 5000);
		obs_output_release(out);
		obs_service_release(service);
		wait_until([&] { return !obs_encoder_active(enc); }, 5000);
		obs_encoder_release(enc);
		run = false;
		feeder.join();
		video_output_disconnect(video, slow, this);
		video_output_close(video);
	}
	static void register_types()
	{
		obs_service_info s = {};
		s.id = "ntj_test_service";
		s.get_name = [](void *) { return "NTJ test service"; };
		s.create = [](obs_data_t *, obs_service_t *) { return bzalloc(1); };
		s.destroy = [](void *p) { bfree(p); };
		s.get_protocol = [](void *) { return "RTMP"; };
		obs_register_service(&s);
		obs_output_info o = {};
		o.id = "ntj_test_stream";
		o.flags = OBS_OUTPUT_VIDEO | OBS_OUTPUT_ENCODED | OBS_OUTPUT_SERVICE;
		o.encoded_video_codecs = "h264";
		o.protocols = "RTMP";
		o.get_name = [](void *) { return "NTJ test stream"; };
		o.create = [](obs_data_t *, obs_output_t *out) { return (void *)out; };
		o.destroy = [](void *) {};
		o.start = [](void *p) {
			auto *out = (obs_output_t *)p;
			return obs_output_can_begin_data_capture(out, 0) && obs_output_initialize_encoders(out, 0) && obs_output_begin_data_capture(out, 0);
		};
		o.stop = [](void *p, uint64_t) { obs_output_end_data_capture((obs_output_t *)p); };
		o.encoded_packet = [](void *, encoder_packet *) {};
		obs_register_output(&o);
	}
};

static void scenario_other_stream()
{
	step("only another plugin streams: its encoder falls behind, so the guard slows and ends a file; the message waits for the end of that stream");
	OtherStream::register_types();
	obs_source_t *a = make_cam("Beside A", 640, 360, 30, 1);
	Opt o;
	o.guard = true;
	configure({{a, false}}, o);
	const size_t mark = log_mark();
	OtherStream s;
	const bool ok = s.start();
	CHECK(ok, "the other stream does not start: %s", s.out && obs_output_get_last_error(s.out) ? obs_output_get_last_error(s.out) : "");
	CHECK(fake_menu("NTJ Capture start / stop"));
	CHECK(wait_recording(1), "status:\n%s", status().c_str());
	const uint32_t lag0 = obs_get_lagged_frames();
	sleep_s(5);
	// (OBS that lags by itself on a busy machine may halve the rate too: that is right, and says nothing here)
	CHECK(!log_has("every second frame", mark) || obs_get_lagged_frames() - lag0 >= 3, "half rate although nothing lags");
	// About 20 of 30 pictures a second get through. (Not much slower: the counter of skipped pictures moves only when the encoder
	// gets to them, so one that does hardly anything skips hardly anything by that counter. OBS's own stream has the same figure.)
	s.slow_ms = 45;
	CHECK(wait_until([&] { return log_has("every second frame", mark); }, 15000), "the guard does not see the other stream");
	CHECK(wait_until([&] { return log_has("was ended to protect the stream", mark); }, 20000), "no file was ended for the other stream");
	CHECK(wait_until(idle, 10000), "status:\n%s", status().c_str());
	sleep_s(5); // longer than the watch needs for two looks
	CHECK(!log_has("box: The stream lags", mark), "a box opened while the other plugin streams");
	CHECK(log_count("was ended to protect the stream", mark) == 1, "the warning is in the log %d times", log_count("was ended to protect the stream", mark));
	s.stop();
	CHECK(wait_until([&] { return log_has("box: The stream lags", mark); }, 8000), "the held message never came, although no stream runs any more");
	sleep_s(0.5);
	const int threads = thread_count();
	sleep_s(3);
	CHECK(thread_count() <= threads, "threads after the message: %d, then %d", threads, thread_count());
	CHECK(log_count("box: The stream lags", mark) == 1);
	if (!idle()) { // only after a failed check: the next scenarios need a clean start
		fake_menu("NTJ Capture start / stop");
		wait_until(idle, 10000);
	}
	obs_source_release(a);
	configure({});
	sleep_s(1.1);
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
	// ticks exist, but none belongs to this collection: the owner is told, and the warning is in the log once
	CHECK(status().find("belong to another scene collection") != std::string::npos, "status: %s", status().c_str());
	CHECK(log_count("not started: Nothing is ticked", mark) == 1 && log_count("box: Nothing is ticked", mark) == 1 &&
		      log_count("belong to another scene collection", mark) == 2,
	      "one log line and one message: %d", log_count("belong to another scene collection", mark));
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
	const size_t mark = log_mark();
	start_rec();
	CHECK(wait_recording(2), "status:\n%s", status().c_str());
	sleep_s(2);
	stop_rec();
	CHECK(wait_until(idle, 10000));
	std::string t = read_file(newest_session() + "/start-times.txt");
	CHECK(t.find("Time A.mp4: begins ") != std::string::npos && t.find("recorded until the stop") != std::string::npos, "start-times.txt:\n%s", t.c_str());
	CHECK(!fs::exists(newest_session() + "/start-times.txt.tmp"));
	CHECK(t.find("Time A.mp4: begins ") != std::string::npos && t.find("Time B.mp4: begins ") != std::string::npos, "start-times.txt:\n%s", t.c_str());
	CHECK(t.find("Time bad.mp4: was never started") != std::string::npos, "start-times.txt:\n%s", t.c_str());
	CHECK(log_count("The file of 'Time bad' could not be started", mark) == 2 && log_count("box: The file of 'Time bad'", mark) == 1 &&
		      log_count("'Time bad': the file did not start", mark) == 0,
	      "a file that does not start is one warning and one box: %d", log_count("The file of 'Time bad' could not be started", mark));
	CHECK(status().find("Time bad: ") != std::string::npos && status().find("Not everything was recorded") != std::string::npos,
	      "the reason is still there after the recording:\n%s", status().c_str());
	obs_source_release(bad);
	sleep_s(1.1);

	// the disk is full when the recording ends (a link to /dev/full, which refuses every byte): the version from the start stays
	configure({{a, false}, {b, false}});
	const size_t mark2 = log_mark();
	start_rec();
	CHECK(wait_recording(2), "status:\n%s", status().c_str());
	const std::string times = newest_session() + "/start-times.txt";
	CHECK(wait_until([&] { return count_in(read_file(times), ": begins ") == 2; }, 5000), "start-times.txt:\n%s", read_file(times).c_str());
	const std::string early = read_file(times);
	CHECK(symlink("/dev/full", (times + ".tmp").c_str()) == 0);
	stop_rec();
	CHECK(wait_until(idle, 10000));
	CHECK(read_file(times) == early, "start-times.txt after a write that failed:\n%s", read_file(times).c_str());
	CHECK(log_count("start-times.txt cannot be written", mark2) == 1);
	obs_source_release(a);
	obs_source_release(b);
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
	{
		// A crop filter makes OBS report a smaller camera, but the raw picture is recorded: the doctor counts the file as it is.
		// A drawn source is recorded with its filters.
		auto sizes = [&] {
			std::string s;
			ParseResult p = parse_section(doctor_json(), "capture");
			for (const Workload &w : p.section.workloads)
				if (w.kind == Kind::Encode)
					s += std::to_string(w.width) + "x" + std::to_string(w.height) + "*" + std::to_string(w.count) + " ";
			return s;
		};
		const std::string before = sizes();
		obs_source_t *f1 = obs_source_create_private("ntj_test_half", "half", nullptr), *f2 = obs_source_create_private("ntj_test_half", "half 2", nullptr);
		obs_source_filter_add(cam, f1);
		CHECK(wait_until([&] { return obs_source_get_width(cam) == 960 && obs_source_get_base_width(cam) == 1920; }, 3000),
		      "the filter halves the camera: %u of %u", obs_source_get_width(cam), obs_source_get_base_width(cam));
		CHECK(sizes() == before, "a filter on a camera changes what the doctor counts: %s, before %s", sizes().c_str(), before.c_str());
		obs_source_filter_add(gfx, f2);
		CHECK(obs_source_get_width(gfx) == 320 && sizes() != before, "the filter of a drawn source counts: %s", sizes().c_str());
		obs_source_filter_remove(cam, f1);
		obs_source_filter_remove(gfx, f2);
		obs_source_release(f1);
		obs_source_release(f2);
		CHECK(sizes() == before, "after the filters: %s", sizes().c_str());
	}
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
	uint64_t lost = 0, slots = 0; // pictures of the files that were lost, and pictures due, in the whole recording (measure_case)
	double mhz = 0;       // average clock of the processors during the sample (0: not known)
	double throttled = 0; // seconds the container was held back by its processor cap during the sample
	double others = 0;    // processors that everything else on the machine used (the encoders run at a low priority and wait behind it)
};
// More than this and the row says "not valid". A machine without other work has 0.05 to 0.1 of its own.
constexpr double kOthersLimit = 0.25;

// Busy seconds of all the processors of the machine, also those of other containers.
static double machine_busy_s()
{
	std::ifstream f("/proc/stat");
	std::string cpu;
	double v[8] = {};
	f >> cpu;
	for (double &x : v)
		f >> x;
	return (v[0] + v[1] + v[2] + v[5] + v[6] + v[7]) / (double)sysconf(_SC_CLK_TCK); // user, nice, system, irq, softirq, steal
}
static double own_busy_s()
{
	rusage u = {};
	getrusage(RUSAGE_SELF, &u);
	return (double)(u.ru_utime.tv_sec + u.ru_stime.tv_sec) + (double)(u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6;
}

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

// What the plugin counted for the files of a recording, from the line that it writes to the log for each file when it ends:
// pictures lost and pictures due, from the start of the file to its end. That this figure is the truth is checked
// against the pictures in the files by the loss cases (loss_case). The counters of the video_t are not used: they do not see a
// picture that OBS or the tap never gave to it, they count repeats, and they count a loss only when the encoder gets to it (in a
// steady overload they had 147 of 209 lost pictures).
static LossSum loss_of(const std::string &file, size_t from) // "" = all files
{
	LossSum r;
	const std::string key = "': pictures lost: ";
	std::lock_guard<std::mutex> lk(g_log_mx);
	for (size_t i = from; i < g_log.size(); i++) {
		const size_t at = g_log[i].find(key);
		if (at == std::string::npos || (!file.empty() && g_log[i].find("'" + file + key) == std::string::npos))
			continue;
		unsigned long long lost = 0, slots = 0;
		if (std::sscanf(g_log[i].c_str() + at + key.size(), "%llu of %llu", &lost, &slots) == 2) {
			r.lost += lost;
			r.slots += slots;
			r.files++;
		}
	}
	return r;
}

static Sample sample(double seconds)
{
	video_t *main_video = obs_get_video();
	uint32_t l0 = obs_get_lagged_frames(), t0 = obs_get_total_frames();
	uint32_t s0 = main_video ? (uint32_t)video_output_get_skipped_frames(main_video) : 0;
	double thr0 = throttled_seconds();
	const double busy0 = machine_busy_s(), own0 = own_busy_s();
	const auto t_busy = std::chrono::steady_clock::now();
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
	r.others = std::max(0.0, ((machine_busy_s() - busy0) - (own_busy_s() - own0)) /
					 std::chrono::duration<double>(std::chrono::steady_clock::now() - t_busy).count());
	for (auto &t : th)
		r.total += t.cpu;
	r.graphics = bench::cpu_of(th, "libobs: graphic") + bench::cpu_of(th, "llvmpipe");
	r.cameras = bench::cpu_of(th, "ntj-bench-cam");
	r.rest = r.total - r.graphics - r.cameras;
	r.lagged = obs_get_lagged_frames() - l0;
	r.frames = obs_get_total_frames() - t0;
	r.skipped = main_video ? (uint32_t)video_output_get_skipped_frames(main_video) - s0 : 0;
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
	char others[64];
	std::snprintf(others, sizeof(others), ", others %.2f%s", s.others, s.others > kOthersLimit ? " BUSY MACHINE (not valid)" : "");
	std::printf("  | %-50s | %5.2f | %5.2f | %5.2f | %5.2f | %+5.2f | %3u / %3u of %u | %-34s | %4.0f MHz%s%s |\n", label, s.total, s.graphics,
		    s.cameras, s.rest, s.rest - base_rest, s.lagged, s.skipped, s.frames, lostcol, s.mhz, others,
		    s.throttled > 0.05 ? (std::string(", HELD BACK ") + std::to_string((int)(s.throttled * 1000)) + " ms (not valid)").c_str() : "");
	std::fflush(stdout);
}

static void print_header()
{
	std::printf("  | %-50s | %5s | %5s | %5s | %5s | %5s | %-17s | %-34s |\n", "case", "total", "draw", "cams", "rest", "plugin", "lagged/skipped", "lost pictures of the files");
	std::printf("  (the plugin column is rest minus the rest of OBS alone; a row that was held back by the container cap is not valid,\n"
		    "   nor is one during which other programs on the machine used more than %.2f of a processor;\n"
		    "   a row that lost more than 5 percent of the pictures of its files DOES NOT FIT: the files jerk, however low the cost looks)\n", kOthersLimit);
}

// Records n items for a while and returns what it costs, minus the part that exists without them.
static Sample measure_case(const char *label, const std::string &kind, int n, uint32_t w, uint32_t h, const char *limit,
			   double base_rest, const char *fps = "30")
{
	std::vector<obs_source_t *> srcs;
	std::vector<Pick> picks;
	const bool multiview = kind == "multiview"; // n scenes with a drawing in each, in one file
	std::vector<obs_scene_t *> scenes;
	for (int i = 0; multiview && i < n; i++) {
		srcs.push_back(make_gfx(("G" + std::to_string(i)).c_str(), w, h, 0xFF0000FF, 0));
		scenes.push_back(obs_scene_create(("MV scene " + std::to_string(i)).c_str()));
		obs_scene_add(scenes.back(), srcs.back());
	}
	const int files = multiview ? 1 : n;
	for (int i = 0; !multiview && i < n; i++) {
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
	o.multiview = multiview;
	configure(picks, o);
	const size_t mark = log_mark();
	start_rec();
	bool ok = wait_recording(files, 20000);
	CHECK(ok, "case '%s': status:\n%s", label, status().c_str());
	sleep_s(3);
	Sample u = sample(6);
	stop_rec();
	// on a saturated machine the encoders need a while to catch up with their backlog (stop_wait is 90 s)
	CHECK(wait_until(idle, 100000), "case '%s': the files did not finish", label);
	const LossSum l = loss_of("", mark);
	CHECK(l.files == files, "case '%s': %d of %d files have a figure of their lost pictures", label, l.files, files);
	u.lost = l.lost;
	u.slots = l.slots;
	print_row(label, u, base_rest);
	for (obs_scene_t *s : scenes) {
		obs_source_remove(obs_scene_get_source(s));
		obs_scene_release(s);
	}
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
	measure_case("the multiview of 8 scenes, 720p", "multiview", 8, 1280, 720, "720", idle_s.rest);
	std::printf("%d checks passed, %d failed\n", g_pass, g_fail);
	std::fflush(stdout);
	bench::stop_obs();
	_exit(g_fail ? 1 : 0);
}


// ------------------------------------------------------------------------------ the loss meter against the files

// Time that the threads of this process that have no name of their own (x264, the session) waited for a processor, in seconds.
static double wait_for_cpu_s()
{
	double sum = 0;
	for (auto &e : fs::directory_iterator("/proc/self/task")) {
		std::ifstream c(e.path() / "comm"), f(e.path() / "schedstat");
		std::string n;
		std::getline(c, n);
		uint64_t on = 0, wait = 0;
		if (n == "headless_test" && f >> on >> wait)
			sum += wait / 1e9;
	}
	return sum;
}

struct LossCase {
	const char *what;
	int cams;
	double fps;
	uint32_t burst;
	bool buffered;
	uint32_t w, h;
	int burners;   // threads that take processor time away from the encoders, as another program would
	int render_ms; // a source on the program takes this long to draw: OBS lags and does not hand over every camera picture
};

// The plugin's figure and the truth: the pictures in the files are decoded and their numbers are read. The camera numbers
// every picture, so a number that is missing between the first and the last one of a file is a picture that was lost. A file that
// ends with repeats of one picture lost the pictures of that time too, but no later number shows it (a loaded run had 84 such
// pictures of 300, and the meter was right): each repeat at the end is one more that was due.
static void loss_case(const LossCase &k)
{
	step(k.what);
	std::vector<obs_source_t *> srcs;
	std::vector<Pick> picks;
	for (int i = 0; i < k.cams; i++) {
		srcs.push_back(make_losscam(("L" + std::to_string(i)).c_str(), k.fps, k.burst, k.buffered, k.w, k.h));
		picks.push_back({srcs.back(), false});
	}
	Opt o;
	o.stop_wait = 60;
	configure(picks, o);
	const size_t mark = log_mark();
	start_rec();
	CHECK(wait_recording(k.cams, 20000), "status:\n%s", status().c_str());
	const uint32_t lag0 = obs_get_lagged_frames(), all0 = obs_get_total_frames();
	const double wait0 = wait_for_cpu_s();
	obs_source_t *slow = k.render_ms ? make_gfx("Slow program", 320, 180, 0xFF0000FF, 0) : nullptr;
	if (slow) {
		obs_set_output_source(0, slow);
		g_gfx_render_ms = k.render_ms;
	}
	std::atomic<bool> burn{true};
	std::vector<std::thread> burners;
	for (int i = 0; i < k.burners; i++)
		burners.emplace_back([&] {
			while (burn) {
			}
		});
	const double thr0 = throttled_seconds();
	sleep_s(10);
	const double wait1 = wait_for_cpu_s(), thr1 = throttled_seconds();
	const uint32_t lag1 = obs_get_lagged_frames(), all1 = obs_get_total_frames();
	burn = false;
	for (auto &t : burners)
		t.join();
	if (slow) {
		g_gfx_render_ms = 0;
		obs_set_output_source(0, nullptr);
		obs_source_release(slow);
	}
	stop_rec();
	CHECK(wait_until(idle, 90000), "the files did not finish");
	const std::string dir = newest_session();
	std::printf("    OBS lagged %u of %u frames; x264 waited %.1f s for a processor in 10 s; container held back %.1f s\n", lag1 - lag0, all1 - all0,
		    wait1 - wait0, thr1 - thr0);
	for (int i = 0; i < k.cams; i++) {
		const std::string name = "L" + std::to_string(i);
		Info f = verify(dir + "/" + name + ".mp4", strip_arg(1280, 720));
		const double span = num(f, "last_counter") - num(f, "first_counter") + 1, distinct = num(f, "distinct");
		const double tail = num(f, "tail_repeats");
		const double wanted = (k.fps > 30 ? span * 30 / k.fps : span) + tail; // a file of 30 takes 30 of the pictures a second
		const double truth = wanted > 0 ? 100.0 * std::max(0.0, wanted - distinct) / wanted : 100;
		const LossSum l = loss_of(name, mark);
		const double lost = (double)l.lost, due = (double)l.slots;
		const double meter = due > 0 ? 100.0 * lost / due : -1;
		std::printf("    %s: file %.0f pictures, camera %.0f to %.0f and %.0f repeats at the end, %.0f of about %.0f are in it: %.1f %% missing | the meter says %.1f %% (%.0f of %.0f)\n",
			    name.c_str(), num(f, "frames"), num(f, "first_counter"), num(f, "last_counter"), tail, distinct, wanted, truth, meter, lost, due);
		std::fflush(stdout);
		CHECK(num(f, "monotonic") == 1 && num(f, "frames") >= 200);
		// The whole file is counted, from its first picture to its last one: the camera pictures between them that were due.
		if (!k.burners && !k.render_ms)
			CHECK(std::fabs(due - wanted) <= 12, "the meter counted %.0f pictures, the file spans %.0f", due, wanted);
		CHECK(due >= 100 && std::fabs(meter - truth) <= 10, "the meter says %.1f %%, the file misses %.1f %%", meter, truth);
	}
	for (auto *s : srcs)
		obs_source_release(s);
	configure({});
	sleep_s(1.1); // another folder name (one second)
}

// The same for a drawn source on a canvas. It draws the number of OBS's frame, so a picture of the file that has the number of the
// one before it is a repeat: OBS was late and drew no new one.
static void canvas_loss_case(const char *what, int render_ms)
{
	step(what);
	obs_source_t *g = make_gfx("Canvas", 480, 270, 0xFF0000FF, 0);
	Opt o;
	o.stop_wait = 60;
	configure({{g, false}}, o);
	const size_t mark = log_mark();
	start_rec();
	CHECK(wait_recording(1, 20000), "status:\n%s", status().c_str());
	const uint32_t lag0 = obs_get_lagged_frames(), all0 = obs_get_total_frames();
	g_gfx_render_ms = render_ms;
	sleep_s(10);
	const uint32_t lag1 = obs_get_lagged_frames(), all1 = obs_get_total_frames();
	stop_rec();
	g_gfx_render_ms = 0;
	CHECK(wait_until(idle, 90000), "the file did not finish");
	Info f = verify(newest_session() + "/Canvas.mp4", strip_arg(480, 270));
	const double frames = num(f, "frames"), truth = frames > 0 ? 100.0 * (frames - num(f, "distinct")) / frames : 100;
	const LossSum l = loss_of("Canvas", mark);
	const double meter = l.slots ? 100.0 * (double)l.lost / (double)l.slots : -1;
	std::printf("    OBS lagged %u of %u frames; %.0f pictures in the file, %.0f of them new: %.1f %% repeated | the meter says %.1f %% (%llu of %llu)\n",
		    lag1 - lag0, all1 - all0, frames, num(f, "distinct"), truth, meter, (unsigned long long)l.lost, (unsigned long long)l.slots);
	CHECK(frames >= 200 && l.slots >= 100 && std::fabs(meter - truth) <= 10, "the meter says %.1f %%, the file repeats %.1f %%", meter, truth);
	obs_source_remove(g);
	obs_source_release(g);
	configure({});
	sleep_s(1.1);
}

static int loss_main(const char *plugin, const char *data)
{
	if (!init_env(plugin, data, 1280, 720, 60, "loss"))
		return 1;
	const LossCase cases[] = {
		{"loss: 1 camera at exactly 30", 1, 30, 1, false, 1280, 720, 0, 0},
		{"loss: 1 camera a little faster (30.3)", 1, 30.3, 1, false, 1280, 720, 0, 0},
		{"loss: 1 camera a little slower (29.7)", 1, 29.7, 1, false, 1280, 720, 0, 0},
		{"loss: 1 camera at 60 into 30", 1, 60, 1, false, 1280, 720, 0, 0},
		{"loss: 1 camera in bursts of 3 (buffered)", 1, 30, 3, true, 1280, 720, 0, 0},
		{"loss: 4 cameras 720p30", 4, 30, 1, false, 1280, 720, 0, 0},
		{"loss: 4 cameras 1080p30 into 720p", 4, 30, 1, false, 1920, 1080, 0, 0},
		{"loss: 2 cameras 720p30 while another program takes the processors", 2, 30, 1, false, 1280, 720, 6, 0},
		{"loss: 1 camera at 30 while OBS draws too slowly (55 ms a frame)", 1, 30, 1, false, 1280, 720, 0, 55},
	};
	const char *only = getenv("NTJ_LOSS_CASE");
	int i = 0;
	for (const LossCase &c : cases)
		if (++i && (!only || !*only || std::strchr(only, '0' + i)))
			loss_case(c);
	const std::pair<const char *, int> canvases[] = {
		{"loss: a drawn source, OBS is on time", 0},
		{"loss: a drawn source, OBS draws every second frame (25 ms a frame): a file of 30 has all its pictures", 25},
		{"loss: a drawn source, OBS draws about 15 frames a second", 60},
	};
	char key = 'A';
	for (const auto &c : canvases) {
		if (!only || !*only || std::strchr(only, key))
			canvas_loss_case(c.first, c.second);
		key++;
	}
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
	CHECK(log_count("PICTURES ARE LOST in the file of", lmark) == 2 && log_count("box: PICTURES ARE LOST in the file of", lmark) == 1,
	      "one log line and one box: %d, %d", log_count("PICTURES ARE LOST in the file of", lmark), log_count("box: PICTURES ARE LOST in the file of", lmark));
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
	register_half();
	register_losscam();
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
	std::string dir;
	for (auto &e : fs::directory_iterator(g_work + "/kill-out"))
		dir = e.path().string();
	sleep_s(6);
	// OBS's file writer (buffered-file-serializer.c) keeps what is less than 64 KB in memory until more comes. A real camera
	// fills that in well under a second, but the small red picture of this test makes only about 20 KB a second, and on one slow
	// processor less: a kill after a fixed 6 s then sometimes found an empty file (it did once). The plugin cannot change it, no
	// setting of the output does. So the kill comes when OBS has written both files for the first time, and from then on they
	// must open. A file that OBS never writes still fails here.
	auto on_disk = [&](const char *name) {
		std::error_code ec;
		const auto n = fs::file_size(dir + "/" + name, ec);
		return ec ? (uintmax_t)0 : n;
	};
	const auto t_disk = std::chrono::steady_clock::now();
	const bool written = wait_until([&] { return on_disk("Cam.mp4") >= 60000 && on_disk("Screen.mp4") >= 60000; }, 30000);
	const double waited = 6 + std::chrono::duration<double>(std::chrono::steady_clock::now() - t_disk).count();
	std::printf("    killed %.1f s after both files record; on the disk: Cam.mp4 %ju, Screen.mp4 %ju bytes\n", waited, on_disk("Cam.mp4"), on_disk("Screen.mp4"));
	CHECK(written, "OBS has written nothing for %.1f s", waited);
	kill(pid, SIGKILL);
	int stt = 0;
	waitpid(pid, &stt, 0);
	close(fds[0]);
	Info c = verify(dir + "/Cam.mp4");
	Info s = verify(dir + "/Screen.mp4");
	std::printf("    after SIGKILL: Cam.mp4 %.1f s (%s bytes), Screen.mp4 %.1f s\n", num(c, "duration"), strv(c, "size").c_str(),
		    num(s, "duration"));
	CHECK(num(c, "opens") == 1 && num(c, "duration") > 3.0, "the camera file after the kill");
	CHECK(num(s, "opens") == 1 && num(s, "duration") > 3.0, "the drawing file after the kill");
	CHECK(num(s, "audio_tracks") == 2, "tracks of the drawing file: %s", strv(s, "audio_tracks").c_str());
}

// ------------------------------------------------------------------------------- the side panel

static std::string g_dock_calls; // "create add_dock detach remove_dock "
static std::string g_status_at_detach;
static void dock_call(const char *what)
{
	g_dock_calls += std::string(what) + " ";
	if (std::strcmp(what, "detach") == 0 && g_settings)
		g_status_at_detach = status();
}
static const ntj_panel_host *g_host = nullptr;

// Every text of a state in one, to look for what must not be in it.
static std::string texts_of(const ntj_panel_state &s)
{
	std::string all = std::string(s.headline) + "\n" + s.summary + "\n" + s.warning + "\n" + s.note;
	for (uint32_t i = 0; i < s.row_count && i < NTJ_PANEL_ROWS; i++)
		all += std::string("\n") + s.rows[i].name + "|" + s.rows[i].state + "|" + s.rows[i].detail + "|" + s.codecs[i].name;
	return all;
}
static std::string g_seen; // the texts of every state that was read

// As the panel does: a state that is busy just now (a thread writes it) is asked for again.
static ntj_panel_state panel_read_now()
{
	ntj_panel_state s = {};
	int32_t r = 0;
	for (int i = 0; i < 100 && r != 1; i++) {
		if (i)
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		s = ntj_panel_state();
		s.size = sizeof(s);
		r = g_host->read(g_host->ctx, &s);
	}
	CHECK(r == 1, "the panel got no state");
	if (r == 1)
		g_seen += texts_of(s) + "\n";
	return s;
}
static bool wait_panel(const std::function<bool(const ntj_panel_state &)> &f, int ms)
{
	ntj_panel_state s;
	const bool ok = wait_until([&] { return f(s = panel_read_now()); }, ms);
	if (!ok)
		std::printf("    the panel shows:\n%s\n", texts_of(s).c_str());
	return ok;
}
static bool has(const char *text, const char *part) { return std::strstr(text, part) != nullptr; }

// read() while another thread holds a lock: it has to come back at once, without a state.
static void read_while_locked(void (*lock)(int, int), int which, const char *name)
{
	lock(which, 1);
	std::atomic<bool> done{false};
	std::atomic<int> got{-1};
	std::atomic<long> us{0};
	std::thread other([&] {
		ntj_panel_state s = {};
		s.size = sizeof(s);
		const auto t0 = std::chrono::steady_clock::now();
		got = g_host->read(g_host->ctx, &s);
		us = (long)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
		done = true;
	});
	const bool came_back = wait_until([&] { return done.load(); }, 2000);
	lock(which, 0);
	other.join();
	CHECK(came_back, "read() waits for %s", name);
	CHECK(got == 0, "read() gave %d with %s held", got.load(), name);
	CHECK(us < 5000, "read() took %ld us with %s held", us.load(), name);
}

static void test_panel(const std::string &plugin)
{
	void *handle = dlopen(plugin.c_str(), RTLD_LAZY | RTLD_NOLOAD);
	auto lock = handle ? (void (*)(int, int))dlsym(handle, "ntj_capture_test_lock") : nullptr;
	CHECK(lock != nullptr, "no lock hook in the plugin");
	if (!lock || !g_host || !g_host->read)
		return;

	step("the panel is in the Docks menu");
	char dock[128] = "";
	CHECK(fake_dock_count() == 1);
	fake_dock(0, dock, sizeof(dock));
	CHECK(std::string(dock) == "ntj-obs-capture-panel|NTJ ISO recorder", "dock '%s'", dock);
	CHECK(g_dock_calls == "create add_dock ", "calls '%s'", g_dock_calls.c_str());
	CHECK(log_has("side panel added"));

	step("nothing records");
	ntj_panel_state s = panel_read_now();
	CHECK(std::string(s.headline) == "Not recording" && s.level == NTJ_NEUTRAL, "%s", texts_of(s).c_str());
	CHECK(s.can_start == 1 && s.can_stop == 0 && s.row_count == 0);
	CHECK(std::string(s.note) == "Disk time is shown while recording" && !s.warning[0], "%s", texts_of(s).c_str());

	step("settings and start from the panel: nothing ticked, then a folder that cannot be written");
	const int opened = fake_properties_opened();
	g_host->open_settings(g_host->ctx);
	CHECK(fake_properties_opened() == opened + 1);
	configure({});
	g_host->start(g_host->ctx);
	s = panel_read_now();
	CHECK(s.level == NTJ_BAD && has(s.warning, "No source or scene is ticked"), "%s", texts_of(s).c_str());
	CHECK(s.can_start == 1 && s.can_stop == 0);

	obs_source_t *cam = make_cam("Panel cam", 640, 360, 30, 1);
	obs_source_t *gfx = make_gfx("Panel screen", 320, 180, 0xFF0000FF, 440);
	configure({{cam, false}, {gfx, true}});
	std::ofstream(g_work + "/panel-afile") << "x";
	const std::string profile = g_work + "/panel-profile", ini = g_work + "/panel-basic.ini";
	fake_set_profile(profile.c_str(), ini.c_str(), "Simple", (g_work + "/panel-afile/sub").c_str(), "");
	g_host->start(g_host->ctx);
	CHECK(wait_panel([](const ntj_panel_state &n) { return has(n.warning, "Cannot create the folder (hidden)") && n.can_start; },
			 10000));
	fake_set_profile(profile.c_str(), ini.c_str(), "Simple", g_base.c_str(), "");

	step("start from the panel: what each camera does, and the disk time");
	g_host->start(g_host->ctx);
	CHECK(wait_panel(
		[](const ntj_panel_state &n) {
			return std::string(n.headline) == "RECORDING" && n.row_count == 2 && has(n.rows[0].state, "Recording") &&
			       has(n.rows[1].state, "Recording");
		},
		20000));
	s = panel_read_now();
	CHECK(s.can_start == 0 && s.can_stop == 1);
	CHECK(std::string(s.rows[0].name) == "Panel cam" && std::string(s.rows[1].name) == "Panel screen", "%s", texts_of(s).c_str());
	for (int i = 0; i < 2; i++)
		CHECK(s.codecs[i].kind == NTJ_CODEC_H264 && std::string(s.codecs[i].name) == "H.264", "%s", texts_of(s).c_str());
	CHECK(s.codecs[2].kind == NTJ_CODEC_NONE);
	CHECK(has(s.summary, "Time 0:00:") && has(s.summary, "2 of 2 files"), "%s", s.summary);
	CHECK(wait_panel([](const ntj_panel_state &n) { return has(n.rows[0].detail, "obs_x264") && has(n.rows[0].detail, "lost "); },
			 10000));
	// as the panel: one look a second
	bool told = false;
	for (int i = 0; i < 25 && !told; i++) {
		sleep_s(1);
		s = panel_read_now();
		told = has(s.note, "Disk time left: "); // how much depends on the disk of the test machine
	}
	CHECK(told, "%s", texts_of(s).c_str());

	step("reading never waits for a lock");
	read_while_locked(lock, 0, "the lock of the sessions");
	read_while_locked(lock, 1, "the lock of the running session");

	step("stop from the panel");
	g_host->stop(g_host->ctx);
	s = panel_read_now();
	CHECK(s.can_stop == 0 && s.can_start == 1, "%s", texts_of(s).c_str());
	CHECK(wait_panel(
		[](const ntj_panel_state &n) { return std::string(n.headline) == "Not recording" && n.row_count == 0; }, 20000));
	CHECK(wait_until(idle, 15000));
	const std::string dir = newest_session();
	CHECK(panel_read_now().codecs[0].kind == NTJ_CODEC_NONE);
	CHECK(num(verify(dir + "/Panel cam.mp4"), "opens") == 1 && num(verify(dir + "/Panel screen.mp4"), "opens") == 1);

	step("no folder and no path in anything that the panel was given");
	for (const std::string &secret : {g_work, g_base, dir, std::string("panel-afile")})
		CHECK(!secret.empty() && g_seen.find(secret) == std::string::npos, "'%s' is in:\n%s", secret.c_str(), g_seen.c_str());

	step("OBS exits while files record: the panel goes first");
	sleep_s(1.1); // another folder name
	g_host->start(g_host->ctx);
	CHECK(wait_recording(2), "status:\n%s", status().c_str());
	fake_fire_event(OBS_FRONTEND_EVENT_EXIT);
	fake_exited();
	CHECK(g_dock_calls == "create add_dock detach remove_dock ", "calls '%s'", g_dock_calls.c_str());
	CHECK(g_status_at_detach.rfind("Recording into", 0) == 0, "at the detach: %s", g_status_at_detach.c_str());
	CHECK(fake_dock_count() == 0 && fake_dock_errors() == 0);
	CHECK(idle());
	obs_source_release(cam);
	obs_source_remove(gfx);
	obs_source_release(gfx);
	configure({});
}

// A copy of the plugin with the stand-in for the panel next to it, in a process of its own. `mode`: "--panel", or a panel
// that does not fit ("--panel-bad"), or an id that is taken ("--panel-used").
static int panel_main(const std::string &mode, const char *plugin, const char *data)
{
	const char *stub = std::getenv("NTJ_STUB_PANEL");
	const std::string dir = g_work + "/with-panel", copy = dir + "/ntj-obs-capture.so", panel = dir + "/ntj-obs-capture-panel.so";
	std::error_code ec;
	fs::create_directories(dir, ec);
	if (!stub || !fs::copy_file(plugin, copy, ec) || !fs::copy_file(stub, panel, ec)) {
		std::printf("FAIL: NTJ_STUB_PANEL\n");
		return 1;
	}
	void *lib = dlopen(panel.c_str(), RTLD_NOW);
	if (!lib) {
		std::printf("FAIL: the stand-in panel does not load\n");
		return 1;
	}
	((void (*)(void (*)(const char *)))dlsym(lib, "stub_set_log"))(dock_call);
	g_host = ((const ntj_panel_host *(*)(void))dlsym(lib, "stub_host"))();
	fake_set_dock_log(dock_call);
	if (mode == "--panel-bad")
		setenv("NTJ_STUB_ABI", "99", 1);
	if (mode == "--panel-used")
		fake_use_dock_id("ntj-obs-capture-panel");

	if (!init_env(copy.c_str(), data, 1280, 720, 30, "panel"))
		return 1;
	obs_post_load_modules();
	fake_fire_event(OBS_FRONTEND_EVENT_FINISHED_LOADING);

	if (mode == "--panel") {
		test_panel(copy);
	} else {
		step("a panel that does not fit, or an id that is taken: the plugin works without the panel");
		CHECK(fake_dock_count() == 0);
		CHECK(log_has("side panel not loaded"));
		CHECK(g_dock_calls == (mode == "--panel-used" ? "create detach " : ""), "calls '%s'", g_dock_calls.c_str());
		CHECK(idle(), "status '%s'", status().c_str());
		fake_fire_event(OBS_FRONTEND_EVENT_EXIT);
		fake_exited();
		CHECK(fake_dock_errors() == 0 && g_dock_calls.find("remove_dock") == std::string::npos);
	}
	std::printf("%d checks passed, %d failed\n", g_pass, g_fail);
	std::fflush(stdout);
	_exit(g_fail ? 1 : 0);
}

// ------------------------------------------------------------------------------------- the multiview

// OBS's user interface thread is this one: its tasks wait until ui_sleep runs them.
static std::mutex g_ui_mx;
static std::vector<std::pair<obs_task_t, void *>> g_ui_tasks;
static void ui_queue(obs_task_t task, void *param, bool)
{
	std::lock_guard<std::mutex> lk(g_ui_mx);
	g_ui_tasks.push_back({task, param});
}
static void ui_sleep(double seconds)
{
	const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
	while (std::chrono::steady_clock::now() < end) {
		std::vector<std::pair<obs_task_t, void *>> now;
		{
			std::lock_guard<std::mutex> lk(g_ui_mx);
			now.swap(g_ui_tasks);
		}
		for (auto &t : now)
			t.first(t.second);
		sleep_s(0.02);
	}
}

struct Rgb {
	int r = -1, g = -1, b = -1;
	bool is(int R, int G, int B, int tol = 40) const { return std::abs(r - R) <= tol && std::abs(g - G) <= tol && std::abs(b - B) <= tol; }
	// a frame is 4 pixels wide and the video has half the colour resolution: the picture next to it shows a little
	bool red() const { return r > 140 && g < 60 && b < 60; }
	bool green() const { return g > 140 && r < 60 && b < 60; }
	bool grey() const { return is(153, 153, 153); }
	std::string text() const { return std::to_string(r) + "," + std::to_string(g) + "," + std::to_string(b); }
};
static Rgb rgb_at(const Info &i, int x, int y)
{
	Rgb c;
	std::sscanf(strv(i, ("rgb_" + std::to_string(x) + "_" + std::to_string(y)).c_str()).c_str(), "%d,%d,%d", &c.r, &c.g, &c.b);
	return c;
}

static int multiview_main(const char *plugin, const char *data)
{
	step("the multiview: off by default; when it is on, red around the live scene, green around the selected one");
	if (!init_env(plugin, data, 1920, 1080, 60, "multiview"))
		return 1;
	obs_set_ui_task_handler(ui_queue);
	for (const char *name : {"obs-transitions", "text-freetype2"}) { // the fade, and the names under the pictures
		const std::string err = bench::load_plugin((std::string("/usr/lib/x86_64-linux-gnu/obs-plugins/") + name + ".so").c_str(),
							   (std::string("/usr/share/obs/obs-plugins/") + name).c_str());
		CHECK(err.empty(), "%s", err.c_str());
	}
	fake_menu("NTJ Capture settings");
	g_settings = fake_properties_source();

	const uint32_t colours[4] = {0xFF800080, 0xFF808000, 0xFFFF0000, 0xFF00FFFF}; // ABGR: purple, teal, blue, yellow
	obs_source_t *gfx[4];
	obs_scene_t *scene[4];
	obs_source_t *src[4];
	for (int i = 0; i < 4; i++) {
		gfx[i] = make_gfx(("Drawing " + std::to_string(i + 1)).c_str(), 1920, 1080, colours[i], 0);
		scene[i] = obs_scene_create(("Scene " + std::to_string(i + 1)).c_str());
		src[i] = obs_scene_get_source(scene[i]);
		obs_sceneitem_t *item = obs_scene_add(scene[i], gfx[i]);
		if (i == 1) { // stands out of its scene at the right: it must be cut off there and not cover the next place
			vec2 pos = {300.0f, 0.0f};
			obs_sceneitem_set_pos(item, &pos);
		}
	}
	// the list of the frontend has no fixed order in this stand-in: ask it
	struct obs_frontend_source_list list = {};
	obs_frontend_get_scenes(&list);
	int place[4] = {-1, -1, -1, -1};
	for (size_t k = 0; k < list.sources.num; k++)
		for (int i = 0; i < 4; i++)
			if (list.sources.array[k] == src[i])
				place[i] = (int)k;
	obs_frontend_source_list_free(&list);

	obs_source_t *fade = obs_source_create_private("fade_transition", "Fade", nullptr);
	CHECK(fade != nullptr, "no fade transition in this OBS");
	obs_transition_set(fade, src[0]);
	obs_set_output_source(0, fade);

	// nothing at all is set: the plugin's own defaults
	configure_defaults({});
	long before = 0;
	for (int i = 0; i < 4; i++)
		before += obs_source_showing(src[i]) ? 1 : 0;
	CHECK(before == 1, "only the live scene is showing before: %ld", before);
	start_rec();
	ui_sleep(1.0);
	CHECK(idle() && !obs_source_showing(src[3]), "the multiview is off by default:\n%s", status().c_str());
	stop_rec();
	// only its tick is set
	{
		obs_data_t *d = obs_data_create();
		obs_data_set_bool(d, "multiview", true);
		obs_source_update(g_settings, d);
		obs_data_release(d);
	}
	start_rec();
	bool all = false;
	for (int i = 0; i < 100 && !all; i++) {
		ui_sleep(0.1);
		all = count_in(status(), "Multiview: recording,") == 1;
	}
	CHECK(all, "the multiview is recorded when only its tick is set:\n%s", status().c_str());
	CHECK(obs_source_showing(src[3]) && !obs_source_active(src[3]), "a scene in the multiview is showing, never active");

	// 0 to 3 s: scene 1 is live. Then Studio Mode with scene 3 selected. At 6 s a long fade to scene 3: red at its start.
	const std::string file = newest_session() + "/Multiview.mp4";
	ui_sleep(3.0);
	fake_set_studio(true);
	fake_set_preview(src[2]);
	fake_fire_event(OBS_FRONTEND_EVENT_STUDIO_MODE_ENABLED);
	ui_sleep(3.0);
	obs_transition_start(fade, OBS_TRANSITION_MODE_AUTO, 4000, src[2]);
	fake_set_preview(src[1]);
	fake_fire_event(OBS_FRONTEND_EVENT_PREVIEW_SCENE_CHANGED);
	ui_sleep(3.0); // no SCENE_CHANGED yet
	ui_sleep(2.0);
	// scene 4 is deleted while it is recorded: it goes, and nothing holds it
	obs_source_set_name(src[0], "A scene with a very long name that does not fit under its small picture in the multiview");
	obs_source_remove(src[3]);
	fake_fire_event(OBS_FRONTEND_EVENT_SCENE_LIST_CHANGED);
	// OBS's drawing thread can be in the middle of the picture before, which still has the scene
	CHECK(wait_until([&] { return !obs_source_showing(src[3]); }, 3000), "a deleted scene is still held");
	ui_sleep(3.0);
	// Studio Mode with "duplicate scene": a private copy is on air. Its scene gets another name meanwhile and stays the red one.
	obs_scene_t *copy = obs_scene_duplicate(scene[1], "Scene 2", OBS_SCENE_DUP_PRIVATE_REFS);
	obs_transition_set(fade, obs_scene_get_source(copy));
	ui_sleep(1.0);
	obs_source_set_name(src[1], "Another name");
	ui_sleep(3.0);
	obs_frontend_get_scenes(&list);
	int place_copy = -1;
	for (size_t k = 0; k < list.sources.num; k++)
		if (list.sources.array[k] == src[1])
			place_copy = (int)k;
	obs_frontend_source_list_free(&list);
	stop_rec();
	CHECK(wait_until([] { return idle(); }, 8000));
	obs_transition_set(fade, src[2]);
	obs_scene_release(copy);
	CHECK(!obs_source_showing(src[1]) && obs_source_showing(src[2]), "after the stop only the live scene is showing");
	CHECK(canvases_alive() == 0);

	// 1280x720: places of 320x180 from y 360. The frame is 4 pixels, so points of 4x4 pixels sit in the corner of a place.
	auto corner = [&](int i) { return std::make_pair(place[i] % 4 * 320 + 2, 360 + place[i] / 4 * 180 + 2); };
	auto middle = [&](int i) { return std::make_pair(place[i] % 4 * 320 + 160, 360 + place[i] / 4 * 180 + 90); };
	std::string points = "--points '";
	for (int i = 0; i < 4; i++)
		for (auto p : {corner(i), middle(i)})
			points += std::to_string(p.first) + "," + std::to_string(p.second) + ";";
	points += "320,250;960,250;1278,718' --at ";
	auto look = [&](double at) { return verify(file, points + std::to_string(at)); };
	auto box = [&](const Info &i, int k) { return rgb_at(i, corner(k).first, corner(k).second); };
	auto pic = [&](const Info &i, int k) { return rgb_at(i, middle(k).first, middle(k).second); };

	Info i = look(1.5);
	CHECK(num(i, "width") == 1280 && num(i, "height") == 720, "size %s x %s", strv(i, "width").c_str(), strv(i, "height").c_str());
	CHECK(num(i, "audio_tracks") == 1);
	CHECK(box(i, 0).red() && box(i, 1).grey() && box(i, 2).grey() && box(i, 3).grey(), "boxes: %s | %s | %s | %s", box(i, 0).text().c_str(),
	      box(i, 1).text().c_str(), box(i, 2).text().c_str(), box(i, 3).text().c_str());
	CHECK(pic(i, 0).is(128, 0, 128) && pic(i, 1).is(0, 128, 128) && pic(i, 2).is(0, 0, 255) && pic(i, 3).is(255, 255, 0), "pictures: %s | %s | %s | %s",
	      pic(i, 0).text().c_str(), pic(i, 1).text().c_str(), pic(i, 2).text().c_str(), pic(i, 3).text().c_str());
	CHECK(rgb_at(i, 960, 250).is(128, 0, 128), "program: %s", rgb_at(i, 960, 250).text().c_str());
	CHECK(rgb_at(i, 1278, 718).grey(), "an empty place: %s", rgb_at(i, 1278, 718).text().c_str());

	i = look(4.7);
	CHECK(box(i, 0).red() && box(i, 2).green() && box(i, 1).grey(), "Studio Mode: %s | %s | %s", box(i, 0).text().c_str(), box(i, 2).text().c_str(),
	      box(i, 1).text().c_str());
	CHECK(rgb_at(i, 320, 250).is(0, 0, 255) && rgb_at(i, 960, 250).is(128, 0, 128), "preview %s, program %s", rgb_at(i, 320, 250).text().c_str(),
	      rgb_at(i, 960, 250).text().c_str());

	i = look(7.7); // in the fade
	CHECK(box(i, 2).red() && box(i, 1).green() && box(i, 0).grey(), "in the fade: %s | %s | %s", box(i, 2).text().c_str(), box(i, 1).text().c_str(),
	      box(i, 0).text().c_str());

	i = look(13.0);
	CHECK(pic(i, 3).is(0, 0, 0) || !pic(i, 3).is(255, 255, 0), "the deleted scene is still in the picture: %s", pic(i, 3).text().c_str());
	CHECK(rgb_at(i, 960, 250).is(0, 0, 255), "program after the fade: %s", rgb_at(i, 960, 250).text().c_str());

	{
		const int x = place_copy * 320 + 2;
		const double end = num(i, "video_duration");
		const Rgb c = rgb_at(verify(file, "--points '" + std::to_string(x) + ",362' --at " + std::to_string(end - 1.0)), x, 362);
		CHECK(end > 16 && place_copy >= 0 && c.red(), "a renamed scene whose copy is on air: %s (place %d, %.1f s)", c.text().c_str(), place_copy, end);
	}

	// unticked: no file, and nothing holds a scene
	configure({});
	start_rec();
	ui_sleep(0.5);
	CHECK(idle() && !obs_source_showing(src[1]));
	stop_rec();

	// eight cameras: the multiview gives way
	std::vector<Pick> eight;
	std::vector<obs_source_t *> cams;
	for (int k = 0; k < 8; k++) {
		cams.push_back(make_cam(("Cam " + std::to_string(k)).c_str(), 320, 180, 30, (uint32_t)k + 1));
		eight.push_back({cams.back(), false});
	}
	Opt on;
	on.multiview = true;
	configure(eight, on);
	sleep_s(1.1); // another folder name
	start_rec();
	CHECK(wait_recording(8), "status:\n%s", status().c_str());
	CHECK(count_in(status(), "Multiview: ") == 0 && status().find("the multiview is not recorded") != std::string::npos, "status:\n%s", status().c_str());
	stop_rec();
	CHECK(wait_until([] { return idle(); }, 8000));

	// ticks that belong to another scene collection: the owner hears that only the multiview is recorded
	{
		obs_source_t *other = make_cam("Other collection", 320, 180, 30, 1);
		configure({{other, false}}, on);
		fake_set_collection("Another collection");
		obs_source_update(g_settings, nullptr);
		obs_source_remove(other);
		obs_source_release(other);
		ui_sleep(0.5);
		fake_set_collection("Test collection");
		sleep_s(1.1);
		for (int round = 0; round < 2; round++) {
			const size_t mark = log_mark();
			start_rec();
			CHECK(wait_recording(1), "status:\n%s", status().c_str());
			CHECK(status().find("Only the multiview is recorded") != std::string::npos, "status:\n%s", status().c_str());
			CHECK(log_count("box: Only the multiview is recorded", mark) == (round ? 0 : 1), "a box for the first start only");
			stop_rec();
			CHECK(wait_until([] { return idle(); }, 8000));
			sleep_s(1.1);
		}
	}

	// The PC is too slow to draw the scenes (each drawing takes 60 ms here, and nothing is live, so that OBS itself has nothing to
	// draw). Alone, the multiview goes on. Beside a camera it is redrawn half as often and then ended, and the camera goes on.
	obs_set_output_source(0, nullptr);
	for (const bool beside : {false, true}) {
		configure(beside ? std::vector<Pick>{eight[0]} : std::vector<Pick>{}, on);
		sleep_s(1.1);
		const size_t mark = log_mark();
		start_rec();
		CHECK(wait_recording(beside ? 2 : 1), "status:\n%s", status().c_str());
		ui_sleep(2.0);
		CHECK(!log_has("multiview was ended", mark), "ended before the PC was slow");
		g_gfx_render_ms = 60;
		if (beside)
			CHECK(wait_until([&] { return log_has("The file of the multiview was ended", mark); }, 30000), "status:\n%s", status().c_str());
		else
			ui_sleep(12.0);
		CHECK(log_has("the multiview is redrawn half as often", mark));
		if (!beside)
			CHECK(!log_has("multiview was ended", mark) && count_in(status(), "Multiview: recording,") == 1, "alone it goes on:\n%s", status().c_str());
		ui_sleep(beside ? 18.0 : 0.1); // the scenes are still as slow, and nobody draws them now
		const std::string st = status();
		if (beside) {
			CHECK(count_in(st, "Multiview: ended, ") == 1 && count_in(st, "KB: the PC was too slow for all the files") == 1, "status:\n%s", st.c_str());
			CHECK(count_in(st, "Cam 0: recording,") == 1 && count_in(st, "PICTURES ARE LOST") == 0, "the camera goes on and loses nothing now:\n%s", st.c_str());
			CHECK(log_count("box: The file of the multiview was ended", mark) == 1 && log_count("box: PICTURES ARE LOST", mark) == 0, "one box, and only this one");
			CHECK(!obs_source_showing(src[0]), "a scene is still held");
		}
		g_gfx_render_ms = 0;
		stop_rec();
		CHECK(wait_until([] { return idle(); }, 20000), "status:\n%s", status().c_str());
		if (beside) {
			const Info mv = verify(newest_session() + "/Multiview.mp4");
			CHECK(num(mv, "width") == 1280 && num(mv, "video_duration") > 1.5, "the part of the multiview until then can be played: %.1f s", num(mv, "video_duration"));
		}
	}
	obs_set_output_source(0, fade);

	// a camera and the multiview, and the scene collection goes while both record
	configure({eight[0]}, on);
	sleep_s(1.1);
	start_rec();
	CHECK(wait_recording(2), "status:\n%s", status().c_str());
	fake_fire_event(OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP);
	CHECK(!obs_source_showing(src[1]), "a scene is held after the collection has gone");
	configure({});
	stop_rec();
	CHECK(wait_until([] { return idle(); }, 8000));

	for (obs_source_t *c : cams)
		obs_source_release(c);
	fake_set_preview(nullptr);
	obs_set_output_source(0, nullptr);
	obs_transition_clear(fade);
	obs_source_release(fade);
	for (int k = 0; k < 4; k++) {
		obs_source_remove(src[k]);
		obs_scene_release(scene[k]);
		obs_source_release(gfx[k]);
	}
	CHECK(wait_until([] { return g_gfx_alive == 0; }, 3000), "sources that are still held: %d", g_gfx_alive.load());
	ui_sleep(0.2);
	obs_set_ui_task_handler(nullptr);
	fake_reset();
	bench::stop_obs();
	CHECK(bnum_allocs() == 0, "leaked allocations: %ld", bnum_allocs());
	std::printf("%d checks passed, %d failed\n", g_pass, g_fail);
	std::fflush(stdout);
	_exit(g_fail ? 1 : 0);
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
	bool loss = argc > 1 && std::strcmp(argv[1], "--loss") == 0;
	bool table = argc > 1 && std::strcmp(argv[1], "--cpu") == 0; // only the CPU table, to repeat it on a quiet machine
	const std::string first = argc > 1 ? argv[1] : "";
	const bool multiview = first == "--multiview";
	bool panel = first == "--panel" || first == "--panel-bad" || first == "--panel-used";
	int a = child || canvas_cpu || abandon || loss || table || panel || multiview ? 2 : 1;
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
	if (loss)
		return loss_main(plugin, data);
	if (multiview)
		return multiview_main(plugin, data);
	if (panel)
		return panel_main(first, plugin, data);

	step("start libobs at 1920x1080, 60 fps, load the plugin");
	if (!init_env(plugin, data, 1920, 1080, 60, "main"))
		return 1;
	if (table) {
		scenario_cpu_table();
		std::printf("%d checks passed, %d failed\n", g_pass, g_fail);
		std::fflush(stdout);
		_exit(g_fail ? 1 : 0);
	}
	// the first scenario opens the settings window itself
	g_settings = nullptr;

	scenario_menu_and_settings();
	report_survivors("after menu_and_settings");
	scenario_settings_full_disk();
	scenario_window_over_profile_change();
	scenario_new_profile_while_recording();
	scenario_cannot_convert();
	report_survivors("after settings and profiles");
	if (getenv("NTJ_FILES_ONLY")) { // working on these scenarios
		scenario_start_times();
		std::printf("%d checks passed, %d failed\n", g_pass, g_fail);
		std::fflush(stdout);
		_exit(g_fail ? 1 : 0);
	}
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
	scenario_other_stream();
	report_survivors("after other_stream");
	scenario_restart_while_finishing();
	scenario_size_of_source();
	scenario_nothing_ticked();
	scenario_recreated_source();
	scenario_collection_change_restarts();
	scenario_collection_change_by_hand();
	scenario_doctor(); // calls obs_module_post_load: there is no panel file next to the plugin
	CHECK(fake_dock_count() == 0 && log_has("side panel not installed"), "a dock without a panel file");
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

	{
		step("the figure of the lost pictures against the pictures in the files, in a process of its own");
		std::string cmd = std::string("'") + argv[0] + "' --loss '" + plugin + "' '" + data + "' '" + g_work + "' '" + g_verify + "'";
		std::fflush(stdout);
		int rc = system(cmd.c_str());
		CHECK(rc == 0, "the loss run returned %d", rc);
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
