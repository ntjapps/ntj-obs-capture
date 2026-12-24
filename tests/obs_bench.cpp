// Implements obs_bench.hpp: libobs without a window, a test camera, a normal stream that throws its packets
// away, an ffmpeg that receives RTMP, and a measurement of what a process costs.
// The same file is in ntj-obs-vertical and ntj-obs-capture; change both.
//
// The picture of the test camera (every size, both formats):
//   - A frame counter in 24 blocks along the top edge, most significant bit first. A block is
//     B = min(height / 18, width / 24) rounded down to an even number, at x = i * B, y = 0, B x B pixels.
//     White (Y 235) is 1, black (Y 16) is 0, the colour of the block is neutral. The counter counts the
//     pictures that this camera has sent, from 0.
//   - Colour bars below the counter, a moving box and a moving circle, a gradient that moves, a little noise
//     that is different in every picture, and lines of small text-like symbols (5 x 7 dots) that run
//     sideways in the lower half.
//   - All of it is drawn when the camera is created, into 12 pictures that are sent round and round, so the
//     camera costs one memcpy of a picture and nothing else while it runs.
#include "obs_bench.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include <fcntl.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

// Xlib defines macros such as Bool and None, so it comes after the standard headers.
#include <obs-nix-platform.h>
#include <util/base.h>
#include <util/bmem.h>
#include <util/platform.h>
#include <util/threading.h>
#include <X11/Xlib.h>

namespace bench {

void register_bench_types();

namespace {

Display *g_display = nullptr;
bool g_log_all = false;

void log_handler(int level, const char *fmt, va_list args, void *)
{
	if (level > LOG_WARNING && !g_log_all)
		return;
	char buf[2048];
	vsnprintf(buf, sizeof(buf), fmt, args);
	std::fprintf(stderr, "    [obs] %s\n", buf);
}

bool file_exists(const std::string &path)
{
	return access(path.c_str(), R_OK) == 0;
}

std::string module_error(int code)
{
	switch (code) {
	case MODULE_FILE_NOT_FOUND:
		return "file not found";
	case MODULE_MISSING_EXPORTS:
		return "it is not an OBS module (exports missing)";
	case MODULE_INCOMPATIBLE_VER:
		return "built for another OBS version";
	case MODULE_HARDCODED_SKIP:
		return "OBS skips it";
	default:
		return "it could not be loaded (a library that it needs is probably missing)";
	}
}

std::string load_module(const std::string &path, const std::string &data)
{
	obs_module_t *module = nullptr;
	int code = obs_open_module(&module, path.c_str(), data.c_str());
	if (code != MODULE_SUCCESS)
		return "cannot load " + path + ": " + module_error(code);
	if (!obs_init_module(module))
		return "the module " + path + " did not start (obs_module_load returned false)";
	return "";
}

bool has_encoder(const char *id)
{
	const char *type_id = nullptr;
	for (size_t i = 0; obs_enum_encoder_types(i, &type_id); i++) {
		if (std::strcmp(type_id, id) == 0)
			return true;
	}
	return false;
}

} // namespace

// ------------------------------------------------------------------------ start and stop

std::string start_obs(uint32_t width, uint32_t height, uint32_t fps)
{
	g_log_all = std::getenv("NTJ_BENCH_LOG") != nullptr;
	base_set_log_handler(log_handler, nullptr);

	// Mesa's software renderer starts one thread per core and they spin while they wait for each other; that
	// doubled the cost in the tests. One thread is cheaper and the numbers are easier to subtract.
	setenv("LP_NUM_THREADS", "1", 0);

	g_display = XOpenDisplay(nullptr);
	if (!g_display)
		return "no X display; run it under xvfb-run (or set DISPLAY to a running Xvfb)";

	// The three plugins that a stream needs. They are looked up where the distribution puts them.
	std::vector<std::string> dirs;
	if (const char *env = std::getenv("NTJ_OBS_PLUGIN_DIR"))
		dirs.push_back(env);
	for (const char *d : {"/usr/lib/x86_64-linux-gnu/obs-plugins", "/usr/lib/aarch64-linux-gnu/obs-plugins",
			      "/usr/lib64/obs-plugins", "/usr/lib/obs-plugins", "/usr/local/lib/obs-plugins"})
		dirs.push_back(d);
	std::vector<std::string> data_dirs;
	if (const char *env = std::getenv("NTJ_OBS_DATA_DIR"))
		data_dirs.push_back(env);
	for (const char *d : {"/usr/share/obs/obs-plugins", "/usr/local/share/obs/obs-plugins"})
		data_dirs.push_back(d);

	if (!obs_startup("en-US", nullptr, nullptr)) {
		XCloseDisplay(g_display);
		g_display = nullptr;
		return "obs_startup failed";
	}

	auto fail = [](const std::string &why) {
		obs_shutdown();
		XCloseDisplay(g_display);
		g_display = nullptr;
		return why;
	};

	for (const char *name : {"obs-x264", "obs-ffmpeg", "obs-outputs"}) {
		std::string so;
		for (auto &d : dirs) {
			if (file_exists(d + "/" + name + ".so")) {
				so = d + "/" + name + ".so";
				break;
			}
		}
		if (so.empty()) {
			std::string list;
			for (auto &d : dirs)
				list += (list.empty() ? "" : ", ") + d;
			return fail(std::string(name) + ".so is not in any plugin directory (" + list +
				    "); install OBS Studio (Ubuntu: apt install obs-studio) or set NTJ_OBS_PLUGIN_DIR");
		}
		std::string data;
		for (auto &d : data_dirs) {
			if (file_exists(d + "/" + name + "/locale.ini") || access((d + "/" + name).c_str(), R_OK) == 0) {
				data = d + "/" + name;
				break;
			}
		}
		std::string err = load_module(so, data);
		if (!err.empty())
			return fail(err);
	}
	if (!has_encoder("obs_x264"))
		return fail("obs-x264 is loaded but has no obs_x264 encoder");
	if (!has_encoder("ffmpeg_aac"))
		return fail("obs-ffmpeg is loaded but has no ffmpeg_aac encoder (libavcodec without AAC?)");

	obs_set_nix_platform(OBS_NIX_PLATFORM_X11_EGL);
	obs_set_nix_platform_display(g_display);

	obs_video_info ovi = {};
	ovi.graphics_module = "libobs-opengl";
	ovi.fps_num = fps;
	ovi.fps_den = 1;
	ovi.base_width = ovi.output_width = width;
	ovi.base_height = ovi.output_height = height;
	ovi.output_format = VIDEO_FORMAT_NV12;
	ovi.gpu_conversion = true;
	ovi.colorspace = VIDEO_CS_709;
	ovi.range = VIDEO_RANGE_PARTIAL;
	ovi.scale_type = OBS_SCALE_BILINEAR;
	int vr = obs_reset_video(&ovi);
	if (vr != OBS_VIDEO_SUCCESS)
		return fail("obs_reset_video failed with code " + std::to_string(vr) +
			    " (is libGL / Mesa software rendering installed? is the display up?)");

	obs_audio_info oai = {};
	oai.samples_per_sec = 48000;
	oai.speakers = SPEAKERS_STEREO;
	if (!obs_reset_audio(&oai))
		return fail("obs_reset_audio failed");

	// The test camera and the output that counts packets come from this file.
	register_bench_types();
	return "";
}

std::string load_plugin(const char *path, const char *data_path)
{
	return load_module(path, data_path ? data_path : "");
}

void stop_obs()
{
	for (uint32_t channel = 0; channel < MAX_CHANNELS; channel++)
		obs_set_output_source(channel, nullptr);
	obs_shutdown();
	long leaks = bnum_allocs();
	if (leaks != 0)
		std::printf("bench: libobs reports %ld leaked allocations\n", leaks);
	if (g_display) {
		XCloseDisplay(g_display);
		g_display = nullptr;
	}
}

// ------------------------------------------------------------------------------- camera

namespace {

constexpr int kPictures = 12; // pictures that are sent round and round
constexpr int kCounterBits = 24;

struct Pictures {
	uint32_t width = 0, height = 0;
	video_format format = VIDEO_FORMAT_NV12;
	std::vector<std::vector<uint8_t>> data; // Y, then UV (NV12) or U and V (I420)
	size_t uv_offset = 0, v_offset = 0;
	uint32_t block = 0;
};

uint32_t hash32(uint32_t x)
{
	x ^= x >> 16;
	x *= 0x7feb352dU;
	x ^= x >> 15;
	x *= 0x846ca68bU;
	x ^= x >> 16;
	return x;
}

uint8_t clamp8(int v)
{
	return (uint8_t)(v < 16 ? 16 : (v > 240 ? 240 : v));
}

// One picture while it is drawn, in separate planes. Chroma has half the size in both directions.
struct Canvas {
	uint32_t w, h;
	std::vector<uint8_t> y, u, v;

	Canvas(uint32_t w_, uint32_t h_) : w(w_), h(h_), y(w_ * h_), u(w_ / 2 * (h_ / 2)), v(w_ / 2 * (h_ / 2)) {}

	void rect(int x0, int y0, int rw, int rh, uint8_t yy, uint8_t uu, uint8_t vv)
	{
		int x1 = std::min<int>(x0 + rw, (int)w), y1 = std::min<int>(y0 + rh, (int)h);
		x0 = std::max(x0, 0);
		y0 = std::max(y0, 0);
		for (int j = y0; j < y1; j++) {
			std::memset(&y[(size_t)j * w + x0], yy, (size_t)std::max(0, x1 - x0));
			if (j % 2)
				continue;
			for (int i = x0 / 2; i < (x1 + 1) / 2; i++) {
				u[(size_t)(j / 2) * (w / 2) + i] = uu;
				v[(size_t)(j / 2) * (w / 2) + i] = vv;
			}
		}
	}

	void disc(int cx, int cy, int r, uint8_t yy, uint8_t uu, uint8_t vv)
	{
		for (int j = std::max(cy - r, 0); j < std::min<int>(cy + r, (int)h); j++) {
			int dx = (int)std::sqrt((double)(r * r - (j - cy) * (j - cy)));
			rect(cx - dx, j, 2 * dx, 1, yy, uu, vv);
			if (j % 2 == 0 && j + 1 < (int)h)
				rect(cx - dx, j + 1, 2 * dx, 1, yy, uu, vv);
		}
	}
};

// A symbol of 5 x 7 dots, taken from a hash, so that it looks like writing from far away.
void draw_symbol(Canvas &c, int x, int y, int scale, uint32_t code, uint8_t luma)
{
	uint64_t bits = ((uint64_t)hash32(code) << 32 | hash32(code ^ 0x9e3779b9U)) | 1;
	for (int row = 0; row < 7; row++) {
		for (int col = 0; col < 5; col++) {
			if ((bits >> (row * 5 + col)) & 1)
				c.rect(x + col * scale, y + row * scale, scale, scale, luma, 128, 128);
		}
	}
}

void draw_picture(Canvas &c, int p, uint32_t seed, uint32_t block)
{
	const int w = (int)c.w, h = (int)c.h;
	const double phase = 2.0 * M_PI * p / kPictures;

	// Gradient that moves; it repeats after exactly kPictures pictures.
	const int period = 40 * kPictures;
	for (int j = 0; j < h; j++) {
		for (int i = 0; i < w; i++) {
			int t = (i + j + p * 40) % period;
			int tri = t < period / 2 ? t : period - t;
			c.y[(size_t)j * w + i] = clamp8(60 + tri * 70 / (period / 2));
		}
	}
	for (int j = 0; j < h / 2; j++) {
		for (int i = 0; i < w / 2; i++) {
			c.u[(size_t)j * (w / 2) + i] = clamp8(110 + (i * 40) / (w / 2));
			c.v[(size_t)j * (w / 2) + i] = clamp8(150 - (j * 40) / (h / 2));
		}
	}

	// Colour bars under the counter.
	static const uint8_t bars[7][3] = {{235, 128, 128}, {210, 16, 146}, {170, 166, 16}, {145, 54, 34},
					   {106, 202, 222}, {81, 90, 240}, {41, 240, 110}};
	int bar_top = (int)block + (int)block / 2, bar_h = h / 12;
	for (int b = 0; b < 7; b++)
		c.rect(b * w / 7, bar_top, w / 7 + 1, bar_h, bars[b][0], bars[b][1], bars[b][2]);

	// A box and a disc on paths that close after kPictures pictures.
	int bw = w / 7, bh = h / 7;
	int bx = (int)(w / 2 - bw / 2 + std::sin(phase + seed) * w / 3);
	int by = (int)(h * 0.30 + std::cos(phase * 2 + seed) * h / 12);
	c.rect(bx, by, bw, bh, 200, 90, 200);
	c.rect(bx + bw / 8, by + bh / 8, bw * 3 / 4, bh * 3 / 4, 70, 190, 90);
	int r = h / 10;
	c.disc((int)(w / 2 + std::cos(phase + seed * 3) * w / 4), (int)(h * 0.45 + std::sin(phase) * h / 14), r, 150, 60,
	       200);

	// Text-like lines, a panel behind them. The lines run sideways by one symbol per picture and repeat
	// after kPictures symbols, so that the last picture leads to the first one without a jump.
	int scale = std::max(1, h / 540);
	int cell_w = 6 * scale, cell_h = 9 * scale;
	int panel_top = h * 55 / 100, panel_h = h * 40 / 100;
	c.rect(w / 20, panel_top, w * 9 / 10, panel_h, 215, 128, 128);
	int lines = panel_h / cell_h - 1;
	int cols = w * 9 / 10 / cell_w - 1;
	for (int line = 0; line < lines; line++) {
		int dir = (line % 2) ? 1 : -1;
		int shift = ((dir * p) % kPictures + kPictures) % kPictures;
		for (int col = 0; col < cols; col++) {
			uint32_t code = (uint32_t)(((col + shift) % kPictures) + 1000 * line) ^ (seed * 7919U);
			draw_symbol(c, w / 20 + cell_w / 2 + col * cell_w, panel_top + cell_h / 2 + line * cell_h, scale,
				    code, 35);
		}
	}

	// A little noise like a sensor makes, different in every picture.
	for (size_t k = 0; k < c.y.size(); k++) {
		uint32_t n = hash32((uint32_t)k ^ (uint32_t)p * 0x9e3779b1U ^ seed);
		c.y[k] = clamp8((int)c.y[k] + (int)(n & 3) - 1);
	}

	// The counter area. The bits are written when the picture is sent.
	c.rect(0, 0, (int)(block * kCounterBits), (int)block, 16, 128, 128);
}

Pictures make_pictures(const Camera &cam)
{
	Pictures pics;
	pics.width = cam.width;
	pics.height = cam.height;
	pics.format = cam.format;
	pics.block = std::min(cam.height / 18, cam.width / kCounterBits) & ~1U;
	if (pics.block < 2)
		pics.block = 2;
	const size_t luma = (size_t)cam.width * cam.height, chroma = luma / 4;
	pics.uv_offset = luma;
	pics.v_offset = luma + chroma;
	for (int p = 0; p < kPictures; p++) {
		Canvas c(cam.width, cam.height);
		draw_picture(c, p, cam.seed, pics.block);
		std::vector<uint8_t> out(luma + 2 * chroma);
		std::memcpy(out.data(), c.y.data(), luma);
		if (cam.format == VIDEO_FORMAT_NV12) {
			for (size_t k = 0; k < chroma; k++) {
				out[luma + 2 * k] = c.u[k];
				out[luma + 2 * k + 1] = c.v[k];
			}
		} else {
			std::memcpy(out.data() + luma, c.u.data(), chroma);
			std::memcpy(out.data() + luma + chroma, c.v.data(), chroma);
		}
		pics.data.push_back(std::move(out));
	}
	return pics;
}

struct CameraSource {
	obs_source_t *source = nullptr;
	Camera cam;
	Pictures pics;
	std::atomic<bool> run{true};
	std::atomic<bool> paused{false};
	std::thread thread;

	void loop()
	{
		float matrix[16], range_min[3], range_max[3];
		video_format_get_parameters_for_format(VIDEO_CS_709, VIDEO_RANGE_PARTIAL, cam.format, matrix, range_min,
						       range_max);
		obs_source_frame frame = {};
		frame.width = cam.width;
		frame.height = cam.height;
		frame.format = cam.format;
		frame.full_range = false;
		std::memcpy(frame.color_matrix, matrix, sizeof(matrix));
		std::memcpy(frame.color_range_min, range_min, sizeof(range_min));
		std::memcpy(frame.color_range_max, range_max, sizeof(range_max));
		frame.linesize[0] = cam.width;
		if (cam.format == VIDEO_FORMAT_NV12) {
			frame.linesize[1] = cam.width;
		} else {
			frame.linesize[1] = frame.linesize[2] = cam.width / 2;
		}

		const uint64_t interval = 1000000000ULL / std::max<uint32_t>(cam.fps, 1);
		uint64_t next = os_gettime_ns();
		uint32_t counter = 0;
		while (run) {
			next += interval;
			uint64_t now = os_gettime_ns();
			if (now > next + 100000000ULL)
				next = now; // we were stopped for a while: do not send a burst
			else
				os_sleepto_ns(next);
			if (!run)
				break;
			if (paused)
				continue;

			auto &buf = pics.data[counter % kPictures];
			uint8_t *base = buf.data();
			for (int bit = 0; bit < kCounterBits; bit++) {
				uint8_t value = (counter >> (kCounterBits - 1 - bit)) & 1 ? 235 : 16;
				for (uint32_t row = 0; row < pics.block; row++)
					std::memset(base + (size_t)row * cam.width + (size_t)bit * pics.block, value,
						    pics.block);
			}
			frame.data[0] = base;
			if (cam.format == VIDEO_FORMAT_NV12) {
				frame.data[1] = base + pics.uv_offset;
			} else {
				frame.data[1] = base + pics.uv_offset;
				frame.data[2] = base + pics.v_offset;
			}
			frame.timestamp = os_gettime_ns();
			obs_source_output_video(source, &frame); // copies the picture before it returns
			counter++;
		}
	}
};

std::mutex g_cameras_mx;
std::map<obs_source_t *, CameraSource *> g_cameras;

const char *camera_name(void *)
{
	return "Bench test camera";
}

void *camera_create(obs_data_t *settings, obs_source_t *source)
{
	auto *c = new CameraSource;
	c->source = source;
	c->cam.width = (uint32_t)obs_data_get_int(settings, "width");
	c->cam.height = (uint32_t)obs_data_get_int(settings, "height");
	c->cam.fps = (uint32_t)obs_data_get_int(settings, "fps");
	c->cam.format = (video_format)obs_data_get_int(settings, "format");
	c->cam.seed = (uint32_t)obs_data_get_int(settings, "seed");
	if (c->cam.width < 64 || c->cam.height < 36 || (c->cam.width | c->cam.height) % 2 ||
	    (c->cam.format != VIDEO_FORMAT_NV12 && c->cam.format != VIDEO_FORMAT_I420)) {
		blog(LOG_ERROR, "bench camera: size must be even and at least 64 x 36, format NV12 or I420");
		delete c;
		return nullptr;
	}
	c->pics = make_pictures(c->cam);
	obs_source_set_async_unbuffered(source, true); // like a USB camera in OBS
	{
		std::lock_guard<std::mutex> lk(g_cameras_mx);
		g_cameras[source] = c;
	}
	c->thread = std::thread([c] {
		os_set_thread_name("ntj-bench-cam");
		c->loop();
	});
	return c;
}

void camera_destroy(void *data)
{
	auto *c = (CameraSource *)data;
	{
		std::lock_guard<std::mutex> lk(g_cameras_mx);
		g_cameras.erase(c->source);
	}
	c->run = false;
	c->thread.join();
	delete c;
}

// -------------------------------------------------------------------------------- stream

// An output that takes the packets of the encoders and counts them. The encoders are connected to
// OBS's main video and audio, the same as for a real stream.
struct NullOutput {
	obs_output_t *output;
	std::atomic<uint64_t> packets{0};
};

std::mutex g_outputs_mx;
std::map<obs_output_t *, NullOutput *> g_outputs;

const char *null_name(void *)
{
	return "Bench output that throws packets away";
}
void *null_create(obs_data_t *, obs_output_t *output)
{
	auto *o = new NullOutput;
	o->output = output;
	std::lock_guard<std::mutex> lk(g_outputs_mx);
	g_outputs[output] = o;
	return o;
}
void null_destroy(void *data)
{
	{
		std::lock_guard<std::mutex> lk(g_outputs_mx);
		g_outputs.erase(((NullOutput *)data)->output);
	}
	delete (NullOutput *)data;
}
bool null_start(void *data)
{
	auto *o = (NullOutput *)data;
	if (!obs_output_can_begin_data_capture(o->output, 0))
		return false;
	if (!obs_output_initialize_encoders(o->output, 0))
		return false;
	return obs_output_begin_data_capture(o->output, 0);
}
void null_stop(void *data, uint64_t)
{
	obs_output_end_data_capture(((NullOutput *)data)->output);
}
void null_packet(void *data, encoder_packet *)
{
	((NullOutput *)data)->packets++;
}

class MainStreamImpl : public MainStream {
public:
	obs_encoder_t *video = nullptr, *audio = nullptr;
	obs_output_t *output = nullptr;
	NullOutput *counter = nullptr;

	~MainStreamImpl() override
	{
		if (output) {
			obs_output_stop(output);
			for (int i = 0; i < 500 && obs_output_active(output); i++)
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
			obs_output_release(output);
		}
		if (video)
			obs_encoder_release(video);
		if (audio)
			obs_encoder_release(audio);
	}
	obs_encoder_t *video_encoder() override { return video; }
	obs_encoder_t *audio_encoder() override { return audio; }
	uint64_t packets() const override { return counter ? counter->packets.load() : 0; }
};

// ------------------------------------------------------------------------------ receiver

bool listening(int port)
{
	std::FILE *f = std::fopen("/proc/net/tcp", "r");
	if (!f)
		return false;
	char line[512];
	char want[32];
	std::snprintf(want, sizeof(want), "0100007F:%04X", port);
	bool found = false;
	while (std::fgets(line, sizeof(line), f)) {
		char local[64], remote[64], state[8];
		if (std::sscanf(line, " %*d: %63s %63s %7s", local, remote, state) == 3 && std::strcmp(local, want) == 0 &&
		    std::strcmp(state, "0A") == 0) {
			found = true;
			break;
		}
	}
	std::fclose(f);
	return found;
}

class ReceiverImpl : public Receiver {
public:
	pid_t pid = -1;
	std::string address;

	~ReceiverImpl() override { stop(); }

	bool wait_exit(int ms)
	{
		for (int i = 0; i < ms / 20; i++) {
			int status;
			if (waitpid(pid, &status, WNOHANG) == pid) {
				pid = -1;
				return true;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
		return false;
	}

	std::string url() const override { return address; }

	void stop() override
	{
		if (pid <= 0)
			return;
		// When the sender has gone, ffmpeg ends by itself and has finished the file.
		if (wait_exit(1500))
			return;
		kill(pid, SIGINT); // ffmpeg closes the file properly on SIGINT
		if (wait_exit(8000))
			return;
		kill(pid, SIGKILL);
		wait_exit(2000);
	}
};

} // namespace

// Called by start_obs, when libobs is up.
void register_bench_types()
{
	obs_source_info cam = {};
	cam.id = "ntj_bench_camera";
	cam.type = OBS_SOURCE_TYPE_INPUT;
	cam.output_flags = OBS_SOURCE_ASYNC_VIDEO;
	cam.get_name = camera_name;
	cam.create = camera_create;
	cam.destroy = camera_destroy;
	obs_register_source(&cam);

	obs_output_info out = {};
	out.id = "ntj_bench_null_output";
	out.flags = OBS_OUTPUT_AV | OBS_OUTPUT_ENCODED;
	out.get_name = null_name;
	out.create = null_create;
	out.destroy = null_destroy;
	out.start = null_start;
	out.stop = null_stop;
	out.encoded_packet = null_packet;
	obs_register_output(&out);
}

obs_source_t *create_camera(const char *name, const Camera &camera)
{
	obs_data_t *settings = obs_data_create();
	obs_data_set_int(settings, "width", camera.width);
	obs_data_set_int(settings, "height", camera.height);
	obs_data_set_int(settings, "fps", camera.fps);
	obs_data_set_int(settings, "format", camera.format);
	obs_data_set_int(settings, "seed", camera.seed);
	obs_source_t *source = obs_source_create("ntj_bench_camera", name, settings, nullptr);
	obs_data_release(settings);
	return source;
}

void pause_camera(obs_source_t *camera, bool paused)
{
	std::lock_guard<std::mutex> lk(g_cameras_mx);
	auto it = g_cameras.find(camera);
	if (it != g_cameras.end())
		it->second->paused = paused;
}

std::unique_ptr<MainStream> MainStream::start(const char *x264_preset, int bitrate_kbps, std::string &error)
{
	auto stream = std::make_unique<MainStreamImpl>();

	obs_data_t *vs = obs_data_create();
	obs_data_set_string(vs, "rate_control", "CBR");
	obs_data_set_int(vs, "bitrate", bitrate_kbps);
	obs_data_set_bool(vs, "use_bufsize", true);
	obs_data_set_int(vs, "buffer_size", bitrate_kbps);
	obs_data_set_int(vs, "keyint_sec", 2);
	obs_data_set_string(vs, "preset", x264_preset);
	stream->video = obs_video_encoder_create("obs_x264", "bench video", vs, nullptr);
	obs_data_release(vs);

	obs_data_t *as = obs_data_create();
	obs_data_set_int(as, "bitrate", 160);
	stream->audio = obs_audio_encoder_create("ffmpeg_aac", "bench audio", as, 0, nullptr);
	obs_data_release(as);

	if (!stream->video || !stream->audio) {
		error = "cannot create the encoders obs_x264 and ffmpeg_aac";
		return nullptr;
	}
	obs_encoder_set_video(stream->video, obs_get_video());
	obs_encoder_set_audio(stream->audio, obs_get_audio());

	stream->output = obs_output_create("ntj_bench_null_output", "bench stream", nullptr, nullptr);
	if (!stream->output) {
		error = "cannot create the output";
		return nullptr;
	}
	{
		std::lock_guard<std::mutex> lk(g_outputs_mx);
		stream->counter = g_outputs[stream->output];
	}
	obs_output_set_video_encoder(stream->output, stream->video);
	obs_output_set_audio_encoder(stream->output, stream->audio, 0);
	if (!obs_output_start(stream->output)) {
		const char *why = obs_output_get_last_error(stream->output);
		error = std::string("the stream did not start: ") + (why ? why : "no reason given");
		return nullptr;
	}
	return stream;
}

std::unique_ptr<Receiver> Receiver::start(int port, const std::string &file, std::string &error)
{
	if (access("/usr/bin/ffmpeg", X_OK) != 0 && access("/usr/local/bin/ffmpeg", X_OK) != 0) {
		error = "ffmpeg is not installed (Ubuntu: apt install ffmpeg)";
		return nullptr;
	}
	auto rx = std::make_unique<ReceiverImpl>();
	rx->address = "rtmp://127.0.0.1:" + std::to_string(port) + "/live";

	bool flv = file.size() > 4 && file.compare(file.size() - 4, 4, ".flv") == 0;
	std::string in = rx->address + "/bench";
	std::string log_file = file + ".log";
	const char *level = std::getenv("NTJ_BENCH_FFMPEG_LOG"); // for example "debug"
	std::vector<std::string> args = {"ffmpeg", "-hide_banner", "-nostdin", "-y", "-loglevel", level ? level : "info",
					 "-listen", "1", "-i", in,
					 "-c",     "copy",         "-f",       flv ? "flv" : "matroska", file};
	std::vector<char *> argv;
	for (auto &a : args)
		argv.push_back(const_cast<char *>(a.c_str()));
	argv.push_back(nullptr);

	pid_t parent = getpid();
	pid_t pid = fork();
	if (pid < 0) {
		error = "fork failed";
		return nullptr;
	}
	if (pid == 0) {
		// Only calls that are safe between fork and exec.
		prctl(PR_SET_PDEATHSIG, SIGKILL);
		if (getppid() != parent)
			_exit(127);
		int fd = open(log_file.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd >= 0) {
			dup2(fd, 1);
			dup2(fd, 2);
		}
		execvp("ffmpeg", argv.data());
		_exit(127);
	}
	rx->pid = pid;
	for (int i = 0; i < 500; i++) {
		if (listening(port))
			return rx;
		int status;
		if (waitpid(pid, &status, WNOHANG) == pid) {
			rx->pid = -1;
			error = "ffmpeg ended at start, see " + log_file;
			return nullptr;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
	error = "ffmpeg does not listen on port " + std::to_string(port) + ", see " + log_file;
	return nullptr;
}

// ---------------------------------------------------------------------------- measuring

namespace {

double cpu_seconds()
{
	rusage ru;
	getrusage(RUSAGE_SELF, &ru);
	return (double)ru.ru_utime.tv_sec + ru.ru_utime.tv_usec / 1e6 + (double)ru.ru_stime.tv_sec +
	       ru.ru_stime.tv_usec / 1e6;
}

uint64_t rss_mb_now()
{
	std::FILE *f = std::fopen("/proc/self/status", "r");
	if (!f)
		return 0;
	char line[256];
	uint64_t kb = 0;
	while (std::fgets(line, sizeof(line), f)) {
		if (std::sscanf(line, "VmRSS: %lu kB", (unsigned long *)&kb) == 1)
			break;
	}
	std::fclose(f);
	return kb / 1024;
}

} // namespace

Usage measure(double seconds)
{
	video_t *video = obs_get_video();
	uint32_t lagged0 = obs_get_lagged_frames();
	uint32_t skipped0 = video ? video_output_get_skipped_frames(video) : 0;
	uint32_t total0 = video ? video_output_get_total_frames(video) : 0;
	double cpu0 = cpu_seconds();
	uint64_t t0 = os_gettime_ns();

	std::this_thread::sleep_for(std::chrono::duration<double>(seconds));

	double cpu1 = cpu_seconds();
	uint64_t t1 = os_gettime_ns();
	Usage u;
	u.cpu = (cpu1 - cpu0) / ((double)(t1 - t0) / 1e9);
	u.lagged = obs_get_lagged_frames() - lagged0;
	if (video) {
		u.skipped = video_output_get_skipped_frames(video) - skipped0;
		u.total = video_output_get_total_frames(video) - total0;
	}
	u.render_ms = (double)obs_get_average_frame_time_ns() / 1e6;
	u.rss_mb = rss_mb_now();
	return u;
}

namespace {

struct ThreadStat {
	std::string name;
	double seconds = 0;
};

// Processor time of one thread in seconds: schedstat has nanoseconds, stat has clock ticks.
bool thread_seconds(int tid, double &seconds)
{
	char path[64];
	std::snprintf(path, sizeof(path), "/proc/self/task/%d/schedstat", tid);
	if (std::FILE *f = std::fopen(path, "r")) {
		unsigned long long run_ns = 0;
		int n = std::fscanf(f, "%llu", &run_ns);
		std::fclose(f);
		if (n == 1) {
			seconds = (double)run_ns / 1e9;
			return true;
		}
	}
	std::snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
	std::FILE *f = std::fopen(path, "r");
	if (!f)
		return false;
	char line[1024];
	bool ok = std::fgets(line, sizeof(line), f) != nullptr;
	std::fclose(f);
	if (!ok)
		return false;
	// The name is in brackets and may hold spaces; the fields that we want come after the last bracket.
	const char *p = std::strrchr(line, ')');
	unsigned long utime = 0, stime = 0;
	if (!p || std::sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu", &utime, &stime) != 2)
		return false;
	seconds = (double)(utime + stime) / (double)sysconf(_SC_CLK_TCK);
	return true;
}

std::string thread_name(int tid)
{
	char path[64];
	std::snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
	std::string name;
	if (std::FILE *f = std::fopen(path, "r")) {
		char buf[64] = {};
		if (std::fgets(buf, sizeof(buf), f))
			name = buf;
		std::fclose(f);
	}
	while (!name.empty() && (name.back() == '\n' || name.back() == ' '))
		name.pop_back();
	return name;
}

std::unordered_map<int, ThreadStat> snapshot_threads()
{
	std::unordered_map<int, ThreadStat> out;
	DIR *dir = opendir("/proc/self/task");
	if (!dir)
		return out;
	while (dirent *e = readdir(dir)) {
		int tid = std::atoi(e->d_name);
		if (tid <= 0)
			continue;
		ThreadStat st;
		// A thread can end between the listing and the reading: skip it.
		if (!thread_seconds(tid, st.seconds))
			continue;
		st.name = thread_name(tid);
		out[tid] = st;
	}
	closedir(dir);
	return out;
}

} // namespace

std::vector<ThreadCpu> measure_threads(double seconds)
{
	auto before = snapshot_threads();
	uint64_t t0 = os_gettime_ns();
	std::this_thread::sleep_for(std::chrono::duration<double>(seconds));
	auto after = snapshot_threads();
	double wall = (double)(os_gettime_ns() - t0) / 1e9;

	std::vector<ThreadCpu> out;
	for (auto &kv : after) {
		auto old = before.find(kv.first);
		double start = old == before.end() ? 0 : old->second.seconds;
		ThreadCpu t;
		t.tid = kv.first;
		t.name = kv.second.name;
		t.cpu = (kv.second.seconds - start) / wall;
		out.push_back(t);
	}
	std::sort(out.begin(), out.end(), [](const ThreadCpu &a, const ThreadCpu &b) { return a.cpu > b.cpu; });
	return out;
}

double cpu_of(const std::vector<ThreadCpu> &threads, const std::string &name_part)
{
	double sum = 0;
	for (auto &t : threads) {
		if (t.name.find(name_part) != std::string::npos)
			sum += t.cpu;
	}
	return sum;
}

std::string cpu_name()
{
	std::FILE *f = std::fopen("/proc/cpuinfo", "r");
	if (!f)
		return "unknown";
	char line[512];
	std::string name = "unknown";
	while (std::fgets(line, sizeof(line), f)) {
		if (std::strncmp(line, "model name", 10) == 0) {
			const char *colon = std::strchr(line, ':');
			if (colon) {
				name = colon + 1;
				while (!name.empty() && (name.front() == ' ' || name.front() == '\t'))
					name.erase(name.begin());
				while (!name.empty() && (name.back() == '\n' || name.back() == ' '))
					name.pop_back();
			}
			break;
		}
	}
	std::fclose(f);
	return name;
}

} // namespace bench
