// The switching log with the real plugin in a real libobs (no window): test cameras that show their own picture number and
// their own identity, scenes, Studio Mode with preview, cuts and a fade, a camera shown and hidden, a selection that is
// dropped, stop, a crash (SIGKILL), a folder that cannot be written, the setting off. The files that the plugin writes are
// read back and the pictures of the ISO files are looked at.
//
// The main point: "which picture of the ISO file is the first one that shows the camera as live?" The log says a picture
// number; the test decodes that picture from the file and compares its own picture number (the camera counts its pictures,
// and writes the count in the top of every picture) with the picture number in the first program picture that shows the
// camera (taken from OBS's main video output with a raw video callback). The difference is printed and checked.
//
// The cost: the same script with the log off and on (idle, one change a second, a hundred changes a second); the time of
// the user interface thread (the thread of the test), of the threads, the memory and the bytes written.
//
// usage: switch_log_e2e_test <plugin.so> <plugin data dir> <work dir> <obs plugin dir> <obs data dir> [labels_tool.py]
//        switch_log_e2e_test --child <same>      records and switches until it is killed (used by the crash test)
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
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
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <graphics/vec2.h>
#include <obs-frontend-api.h>
#include <obs.h>
#include <util/base.h>
#include <util/platform.h>
#include <util/threading.h>

#include "check.hpp"
#include "obs_bench.hpp"

namespace fs = std::filesystem;

extern "C" {
void fake_set_profile(const char *profile_dir, const char *config_file, const char *mode, const char *simple_dir,
		      const char *adv_dir);
void fake_fire_event(int event);
bool fake_menu(const char *name);
obs_source_t *fake_properties_source(void);
void fake_reset(void);
void fake_set_studio(bool on);
void fake_set_preview(obs_source_t *scene);
void fake_set_transition_duration(int ms);
}

namespace {

constexpr uint32_t kW = 640, kH = 360, kFps = 30; // small: the picture timing does not depend on the size, the test PC is slow
constexpr int kBlock = 20;  // the counter: 24 blocks of 20 x 20 pixels along the top edge, most significant bit first
constexpr int kBits = 24;
constexpr int kIdX = 20, kIdY = 60; // the identity: a block of 40 x 40 pixels around this point, its luma says which camera

std::string g_work, g_base, g_tool;
obs_source_t *g_settings = nullptr;

// ------------------------------------------------------------------------------------------------ small helpers

// The UI task handler of OBS as a queue that the test thread (the "user interface" thread) runs itself.
std::mutex g_task_mx;
std::vector<std::pair<obs_task_t, void *>> g_tasks;
const std::thread::id g_main = std::this_thread::get_id();
void ui_handler(obs_task_t task, void *param, bool)
{
	if (std::this_thread::get_id() == g_main) { // OBS (Qt::AutoConnection) runs it at once when it is asked for on its own thread
		task(param);
		return;
	}
	std::lock_guard<std::mutex> lk(g_task_mx);
	g_tasks.push_back({task, param});
}
void pump()
{
	std::vector<std::pair<obs_task_t, void *>> t;
	{
		std::lock_guard<std::mutex> lk(g_task_mx);
		t.swap(g_tasks);
	}
	for (auto &x : t)
		x.first(x.second);
}
void settle(int ms)
{
	const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
	while (std::chrono::steady_clock::now() < end) {
		pump();
		std::this_thread::sleep_for(std::chrono::milliseconds(4));
	}
	pump();
}
bool wait_until(const std::function<bool()> &f, int timeout_ms)
{
	const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
	while (std::chrono::steady_clock::now() < end) {
		pump();
		if (f())
			return true;
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
	return f();
}
void step(const char *s)
{
	std::printf("--- %s\n", s);
	std::fflush(stdout);
}

std::mutex g_log_mx;
std::vector<std::string> g_obs_log;
void log_handler(int level, const char *fmt, va_list args, void *)
{
	char buf[2048];
	vsnprintf(buf, sizeof(buf), fmt, args);
	const std::string s = buf;
	if (s.find("[ntj-obs-capture]") != std::string::npos || level <= LOG_WARNING) {
		std::lock_guard<std::mutex> lk(g_log_mx);
		g_obs_log.push_back(s);
		std::printf("    [obs] %s\n", s.c_str());
	}
}
int log_count(const std::string &needle)
{
	std::lock_guard<std::mutex> lk(g_log_mx);
	int n = 0;
	for (auto &s : g_obs_log)
		n += s.find(needle) != std::string::npos;
	return n;
}

std::string read_all(const std::string &path)
{
	std::ifstream f(path, std::ios::binary);
	std::stringstream ss;
	ss << f.rdbuf();
	return ss.str();
}
std::vector<std::string> read_lines(const std::string &path)
{
	std::vector<std::string> out;
	std::ifstream f(path, std::ios::binary);
	std::string l;
	while (std::getline(f, l))
		out.push_back(l);
	return out;
}

std::string event_of(const std::string &line)
{
	const std::string k = "\"event\":\"";
	size_t p = line.find(k);
	if (p == std::string::npos)
		return "";
	p += k.size();
	return line.substr(p, line.find('"', p) - p);
}
double num_field(const std::string &line, const std::string &key)
{
	const std::string k = "\"" + key + "\":";
	size_t p = line.find(k);
	return p == std::string::npos ? -1 : std::atof(line.c_str() + p + k.size());
}
size_t count_event(const std::vector<std::string> &v, const std::string &e)
{
	size_t n = 0;
	for (auto &l : v)
		n += event_of(l) == e;
	return n;
}
// every line is one object: starts with '{', ends with '}', has an event and a t_ms
bool line_ok(const std::string &l)
{
	return l.size() > 10 && l.front() == '{' && l.back() == '}' && l.find("\"t_ms\":") != std::string::npos &&
	       !event_of(l).empty();
}

// A CSV of RFC 4180 (BOM, CRLF, quotes). Returns the rows.
std::vector<std::vector<std::string>> parse_csv(std::string s)
{
	if (s.compare(0, 3, "\xEF\xBB\xBF") == 0)
		s.erase(0, 3);
	std::vector<std::vector<std::string>> rows;
	std::vector<std::string> row;
	std::string cell;
	bool quoted = false, any = false;
	for (size_t i = 0; i < s.size(); i++) {
		const char c = s[i];
		if (quoted) {
			if (c == '"' && i + 1 < s.size() && s[i + 1] == '"') {
				cell += '"';
				i++;
			} else if (c == '"') {
				quoted = false;
			} else {
				cell += c;
			}
			continue;
		}
		if (c == '"') {
			quoted = true;
			any = true;
		} else if (c == ',') {
			row.push_back(cell);
			cell.clear();
			any = true;
		} else if (c == '\r') {
		} else if (c == '\n') {
			if (any || !cell.empty()) {
				row.push_back(cell);
				rows.push_back(row);
			}
			row.clear();
			cell.clear();
			any = false;
		} else {
			cell += c;
			any = true;
		}
	}
	if (any || !cell.empty()) {
		row.push_back(cell);
		rows.push_back(row);
	}
	return rows;
}

struct Table {
	std::vector<std::string> head;
	std::vector<std::map<std::string, std::string>> rows;
	bool load(const std::string &path)
	{
		auto r = parse_csv(read_all(path));
		if (r.empty())
			return false;
		head = r[0];
		for (size_t i = 1; i < r.size(); i++) {
			std::map<std::string, std::string> m;
			for (size_t k = 0; k < head.size() && k < r[i].size(); k++)
				m[head[k]] = r[i][k];
			rows.push_back(m);
		}
		return true;
	}
};
std::string cell(const std::map<std::string, std::string> &m, const char *k)
{
	auto it = m.find(k);
	return it == m.end() ? "" : it->second;
}

std::string str_field(const std::string &line, const std::string &key)
{
	const std::string k = "\"" + key + "\":\"";
	size_t p = line.find(k);
	if (p == std::string::npos)
		return "";
	p += k.size();
	std::string r;
	for (; p < line.size() && line[p] != '"'; p++) {
		if (line[p] == '\\' && p + 1 < line.size())
			p++;
		r += line[p];
	}
	return r;
}

std::string newest_session()
{
	std::string best;
	if (!fs::exists(g_base))
		return best;
	for (auto &e : fs::directory_iterator(g_base))
		if (e.is_directory() && e.path().string() > best)
			best = e.path().string();
	return best;
}

// ------------------------------------------------------------------------------------------ the test camera

// 640 x 360, NV12, 30 pictures a second from its own thread, like a camera. Every picture has its own number in the top
// 24 blocks (the number of pictures this camera has sent) and a block of its own luma: the camera's identity.
constexpr size_t kSentMax = 16384;
std::atomic<uint64_t> g_cam_sent[3][kSentMax]; // OBS's clock when camera i sent its picture n (0 = not sent)

struct Cam {
	obs_source_t *src = nullptr;
	int id = 0;
	std::atomic<bool> run{true};
	std::thread th;
};
const uint8_t kIdLuma[3] = {40, 110, 180};

void *cam_create(obs_data_t *settings, obs_source_t *source)
{
	auto *c = new Cam;
	c->src = source;
	c->id = (int)obs_data_get_int(settings, "id");
	c->th = std::thread([c] {
		os_set_thread_name("ntj-slog-cam");
		const size_t luma = (size_t)kW * kH, total = luma * 3 / 2;
		std::vector<uint8_t> pic(total);
		for (uint32_t y = 0; y < kH; y++)
			for (uint32_t x = 0; x < kW; x++)
				pic[(size_t)y * kW + x] = (uint8_t)(60 + ((x / 64 + y / 64) & 1) * 40 + x * 60 / kW);
		for (size_t i = luma; i < total; i += 2) {
			pic[i] = (uint8_t)(100 + c->id * 20);
			pic[i + 1] = (uint8_t)(140 - c->id * 20);
		}
		for (int y = kIdY - 20; y < kIdY + 20; y++)
			std::memset(&pic[(size_t)y * kW + kIdX - 20], kIdLuma[c->id % 3], 40);
		float matrix[16], lo[3], hi[3];
		video_format_get_parameters_for_format(VIDEO_CS_709, VIDEO_RANGE_PARTIAL, VIDEO_FORMAT_NV12, matrix, lo, hi);
		obs_source_frame f = {};
		f.width = kW;
		f.height = kH;
		f.format = VIDEO_FORMAT_NV12;
		std::memcpy(f.color_matrix, matrix, sizeof(matrix));
		std::memcpy(f.color_range_min, lo, sizeof(lo));
		std::memcpy(f.color_range_max, hi, sizeof(hi));
		f.linesize[0] = f.linesize[1] = kW;
		f.data[0] = pic.data();
		f.data[1] = pic.data() + luma;
		const uint64_t interval = 1000000000ULL / kFps;
		uint64_t next = os_gettime_ns();
		for (uint32_t counter = 0; c->run; counter++) {
			next += interval;
			const uint64_t now = os_gettime_ns();
			if (now > next + 100000000ULL)
				next = now;
			else
				os_sleepto_ns(next);
			if (!c->run)
				break;
			for (int b = 0; b < kBits; b++) {
				const uint8_t v = (counter >> (kBits - 1 - b)) & 1 ? 235 : 16;
				for (int row = 0; row < kBlock; row++)
					std::memset(&pic[(size_t)row * kW + (size_t)b * kBlock], v, kBlock);
			}
			f.timestamp = os_gettime_ns();
			if (counter < kSentMax)
				g_cam_sent[c->id % 3][counter] = f.timestamp;
			obs_source_output_video(c->src, &f);
		}
	});
	return c;
}
void cam_destroy(void *data)
{
	auto *c = (Cam *)data;
	c->run = false;
	if (c->th.joinable())
		c->th.join();
	delete c;
}
const char *cam_name(void *) { return "NTJ switch-log test camera"; }
void register_cam()
{
	obs_source_info info = {};
	info.id = "ntj_slog_cam";
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_ASYNC_VIDEO;
	info.get_name = cam_name;
	info.create = cam_create;
	info.destroy = cam_destroy;
	obs_register_source(&info);
}
obs_source_t *make_cam(const char *name, int id)
{
	obs_data_t *d = obs_data_create();
	obs_data_set_int(d, "id", id);
	obs_source_t *s = obs_source_create("ntj_slog_cam", name, d, nullptr);
	obs_data_release(d);
	return s;
}

// ---------------------------------------------------------------------------------- what the program shows

// Every picture of OBS's main video output: its time, which camera and which picture number of that camera.
struct ProgPic {
	uint64_t ts;
	int id;      // -1: not a clean picture of one camera (a fade, nothing)
	uint32_t n;  // the camera's picture number
};
std::mutex g_prog_mx;
std::vector<ProgPic> g_prog;

int id_of_luma(int y)
{
	for (int i = 0; i < 3; i++)
		if (std::abs(y - kIdLuma[i]) < 18)
			return i;
	return -1;
}
void prog_cb(void *, video_data *f)
{
	if (!f->data[0])
		return;
	const uint8_t *y = f->data[0];
	const uint32_t ls = f->linesize[0];
	uint32_t n = 0;
	for (int b = 0; b < kBits; b++)
		n = (n << 1) | (y[(size_t)(kBlock / 2) * ls + (size_t)b * kBlock + kBlock / 2] > 125 ? 1 : 0);
	ProgPic p;
	p.ts = f->timestamp;
	p.id = id_of_luma(y[(size_t)kIdY * ls + kIdX]);
	p.n = n;
	std::lock_guard<std::mutex> lk(g_prog_mx);
	g_prog.push_back(p);
}
void start_program_tap()
{
	video_scale_info vi = {};
	vi.format = VIDEO_FORMAT_NV12;
	vi.width = kW;
	vi.height = kH;
	vi.range = VIDEO_RANGE_PARTIAL;
	vi.colorspace = VIDEO_CS_709;
	obs_add_raw_video_callback(&vi, prog_cb, nullptr);
}

// ------------------------------------------------------------------------------- the ISO files, picture by picture

struct IsoPic {
	uint32_t n;
	int id;
};
// every picture of a file: the picture number of the camera and its identity
std::vector<IsoPic> decode_iso(const std::string &path)
{
	std::vector<IsoPic> v;
	const std::string cmd = "ffmpeg -v error -i '" + path + "' -vf crop=" + std::to_string(kBits * kBlock) + ":" + std::to_string(kIdY + 20) + ":0:0,format=gray -f rawvideo - 2>/dev/null";
	FILE *p = popen(cmd.c_str(), "r");
	if (!p)
		return v;
	const size_t fw = (size_t)kBits * kBlock, fh = (size_t)kIdY + 20, size = fw * fh;
	std::vector<uint8_t> buf(size);
	while (fread(buf.data(), 1, size, p) == size) {
		uint32_t n = 0;
		for (int b = 0; b < kBits; b++)
			n = (n << 1) | (buf[(size_t)(kBlock / 2) * fw + (size_t)b * kBlock + kBlock / 2] > 125 ? 1 : 0);
		v.push_back({n, id_of_luma(buf[(size_t)kIdY * fw + kIdX])});
	}
	pclose(p);
	return v;
}

// How whole a file is: pictures, distinct camera pictures in it, the longest run of one picture repeated
std::string iso_stats(const std::vector<IsoPic> &v)
{
	size_t distinct = 0, run = 1, max_run = v.empty() ? 0 : 1;
	for (size_t i = 0; i < v.size(); i++)
		if (i == 0 || v[i].n != v[i - 1].n) {
			distinct++;
			run = 1;
		} else {
			max_run = std::max(max_run, ++run);
		}
	char b[160];
	std::snprintf(b, sizeof b, "%zu pictures, %zu distinct camera pictures (camera pictures %u to %u), longest repeat %zu", v.size(), distinct,
		      v.empty() ? 0u : v.front().n, v.empty() ? 0u : v.back().n, max_run);
	return b;
}

// ------------------------------------------------------------------------------------------ the plugin and OBS

bool init_env(const char *plugin, const char *data, const char *obs_plugins, const char *obs_data, const char *sub)
{
	g_base = g_work + "/" + sub + "-out";
	fs::create_directories(g_base);
	fs::create_directories(g_work + "/" + sub + "-profile");
	std::string err = bench::start_obs(kW, kH, kFps);
	if (!err.empty()) {
		std::printf("FAIL start_obs: %s\n", err.c_str());
		return false;
	}
	base_set_log_handler(log_handler, nullptr);
	err = bench::load_plugin((std::string(obs_plugins) + "/obs-transitions.so").c_str(), (std::string(obs_data) + "/obs-transitions").c_str());
	if (!err.empty()) {
		std::printf("FAIL the transitions of OBS: %s\n", err.c_str());
		return false;
	}
	obs_set_ui_task_handler(ui_handler);
	register_cam();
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

std::string status()
{
	obs_properties_t *p = obs_source_properties(g_settings);
	obs_property_t *prop = obs_properties_get(p, "status");
	std::string r = prop ? obs_property_description(prop) : "";
	obs_properties_destroy(p);
	return r;
}
int count_in(const std::string &text, const std::string &needle)
{
	int n = 0;
	for (size_t pos = text.find(needle); pos != std::string::npos; pos = text.find(needle, pos + 1))
		n++;
	return n;
}
bool idle() { return status().rfind("Not recording", 0) == 0; }

void configure(const std::vector<obs_source_t *> &picks, bool switch_log)
{
	obs_data_t *cur = obs_source_get_settings(g_settings);
	obs_data_clear(cur);
	obs_data_release(cur);
	obs_data_t *d = obs_data_create();
	obs_data_set_string(d, "codec", "h264");
	obs_data_set_string(d, "encoder", "software");
	obs_data_set_string(d, "quality", "normal");
	obs_data_set_string(d, "limit", "720");
	obs_data_set_string(d, "fps", "30");
	obs_data_set_string(d, "start_with", "record");
	obs_data_set_bool(d, "guard", false); // the renderer is software OpenGL
	obs_data_set_bool(d, "switch_log", switch_log);
	obs_data_set_bool(d, "multiview", false); // on by default; it has a test of its own
	for (obs_source_t *s : picks) {
		obs_data_set_bool(d, (std::string("v_") + obs_source_get_uuid(s)).c_str(), true);
		obs_data_set_bool(d, (std::string("s_") + obs_source_get_uuid(s)).c_str(), false);
	}
	obs_source_update(g_settings, d);
	obs_data_release(d);
}

// ----------------------------------------------------------------------------------------- the rig and the operator

struct Rig {
	obs_source_t *cam[3] = {};
	obs_scene_t *scene[3] = {}; // Scene A, B, C: each one camera, full size
	obs_scene_t *mix = nullptr; // camera A full size, camera B small, on top, and it can be hidden
	obs_sceneitem_t *mix_b = nullptr;
	obs_source_t *cut = nullptr, *fade = nullptr;
	obs_source_t *program = nullptr; // the scene source that is the program now (not referenced)
	obs_source_t *preview = nullptr;
	bool studio = false;
	obs_source_t *src(int i) const { return obs_scene_get_source(scene[i]); }
} g_rig;

void build_rig()
{
	Rig &r = g_rig;
	const char *names[3] = {"Cam A", "Cam B", "Cam C"};
	for (int i = 0; i < 3; i++) {
		r.cam[i] = make_cam(names[i], i);
		const std::string sn = std::string("Scene ") + (char)('A' + i);
		r.scene[i] = obs_scene_create(sn.c_str());
		obs_scene_add(r.scene[i], r.cam[i]);
	}
	r.mix = obs_scene_create("Mix");
	obs_scene_add(r.mix, r.cam[0]);
	r.mix_b = obs_scene_add(r.mix, r.cam[1]);
	vec2 sc = {0.25f, 0.25f};
	obs_sceneitem_set_scale(r.mix_b, &sc);
	vec2 pos = {900.0f, 500.0f};
	obs_sceneitem_set_pos(r.mix_b, &pos);
	obs_sceneitem_set_visible(r.mix_b, false);
	r.cut = obs_source_create("cut_transition", "Cut", nullptr, nullptr);
	r.fade = obs_source_create("fade_transition", "Fade", nullptr, nullptr);
	obs_set_output_source(0, r.cut);
	obs_transition_set(r.cut, r.src(0));
	r.program = r.src(0);
}

std::atomic<int> g_tr_start{0}, g_tr_stop{0};
std::atomic<uint64_t> g_tr_start_ns{0}, g_tr_stop_ns{0};
void sig_start(void *, calldata_t *)
{
	g_tr_start++;
	g_tr_start_ns = os_gettime_ns();
}
void sig_stop(void *, calldata_t *)
{
	g_tr_stop++;
	g_tr_stop_ns = os_gettime_ns();
}
void watch_transition_signals()
{
	signal_handler_t *h = obs_get_signal_handler();
	signal_handler_connect(h, "source_transition_start", sig_start, nullptr);
	signal_handler_connect(h, "source_transition_stop", sig_stop, nullptr);
}

void use_transition(obs_source_t *tr)
{
	obs_set_output_source(0, tr);
	obs_transition_set(tr, g_rig.program);
}

// What the operator's hand does in OBS's window: the calls of libobs and the events of the frontend, in the order OBS
// makes them. `go` = the program changes (Studio Mode: to what is in the preview, then the old program is in the preview).
uint64_t go_to(obs_source_t *dest, obs_source_t *tr, int ms)
{
	obs_source_t *cur = obs_get_output_source(0);
	if (cur != tr)
		use_transition(tr);
	obs_source_release(cur);
	fake_set_transition_duration(ms);
	const uint64_t call = os_gettime_ns();
	obs_transition_start(tr, OBS_TRANSITION_MODE_AUTO, (uint32_t)ms, dest);
	obs_source_t *old = g_rig.program;
	g_rig.program = dest;
	if (ms > 0) {
		// OBS's window goes on when the stop signal has come. On a busy machine that is later than the length of the transition, and
		// a transition that is taken off the program before its end never ends.
		settle(ms);
		CHECK(wait_until([call] { return g_tr_stop_ns > call; }, 5000));
		settle(120);
		std::printf("    transition of %d ms: stop signals so far %d (start signals %d), stop - start = %.0f ms\n", ms, g_tr_stop.load(),
			    g_tr_start.load(), g_tr_stop_ns > g_tr_start_ns ? (double)(g_tr_stop_ns - g_tr_start_ns) / 1e6 : -1.0);
	}
	if (g_rig.studio) { // OBS swaps preview and program at the end of the transition (the preview change comes first)
		g_rig.preview = old;
		fake_set_preview(old);
		fake_fire_event(OBS_FRONTEND_EVENT_PREVIEW_SCENE_CHANGED);
	}
	fake_fire_event(OBS_FRONTEND_EVENT_SCENE_CHANGED);
	fake_fire_event(OBS_FRONTEND_EVENT_TRANSITION_STOPPED);
	return call;
}
void select_preview(obs_source_t *scene)
{
	g_rig.preview = scene;
	fake_set_preview(scene);
	fake_fire_event(OBS_FRONTEND_EVENT_PREVIEW_SCENE_CHANGED);
}
void studio(bool on)
{
	g_rig.studio = on;
	fake_set_studio(on);
	if (on) {
		g_rig.preview = g_rig.program;
		fake_set_preview(g_rig.program);
	}
	fake_fire_event(on ? OBS_FRONTEND_EVENT_STUDIO_MODE_ENABLED : OBS_FRONTEND_EVENT_STUDIO_MODE_DISABLED);
}

bool start_recording(int items)
{
	fake_fire_event(OBS_FRONTEND_EVENT_RECORDING_STARTED);
	return wait_until([&] { return count_in(status(), ": recording,") >= items; }, 20000);
}
void stop_recording()
{
	fake_fire_event(OBS_FRONTEND_EVENT_RECORDING_STOPPED);
	wait_until(idle, 20000);
}
std::vector<obs_source_t *> three()
{
	return {g_rig.cam[0], g_rig.cam[1], g_rig.cam[2]};
}

// --------------------------------------------------------------------------------------------------- the main test

struct Cut {
	int dest;       // camera id
	uint64_t call;  // OBS's clock
	bool from_studio_preview;
};

void test_main_scenario()
{
	step("main scenario: cuts, a fade, a camera shown and hidden, Studio Mode with preview, a selection that is dropped");
	Rig &r = g_rig;
	{
		std::lock_guard<std::mutex> lk(g_prog_mx);
		g_prog.clear();
	}
	use_transition(r.cut);
	r.program = r.src(0);
	obs_transition_set(r.cut, r.program);
	// Every camera is on the program before the files start, so that its delay there is known on both sides of that moment.
	for (int id : {1, 2, 0}) {
		go_to(r.src(id), r.cut, 0);
		settle(1500);
	}
	configure(three(), true);
	CHECK(start_recording(3));
	settle(1500);
	const std::string dir = newest_session();
	CHECK(!dir.empty());

	std::vector<Cut> cuts;
	// ten cuts, one after the other, at times that are not a multiple of the picture time
	const int order[10] = {1, 2, 0, 2, 1, 0, 1, 2, 0, 1};
	const int wait_ms[10] = {1130, 1370, 1210, 1050, 1290, 1180, 1410, 1090, 1250, 1330};
	for (int i = 0; i < 10; i++) {
		cuts.push_back({order[i], go_to(r.src(order[i]), r.cut, 0), false});
		settle(wait_ms[i]);
	}
	// a fade to Scene A (camera A), 600 ms
	go_to(r.src(0), r.fade, 600);
	const double fade_ms = g_tr_stop_ns > g_tr_start_ns ? (double)(g_tr_stop_ns - g_tr_start_ns) / 1e6 : -1.0; // what libobs did
	use_transition(r.cut);
	settle(900);
	// a camera shown and hidden in the live scene: Mix has camera A, and camera B small on top, hidden
	go_to(obs_scene_get_source(r.mix), r.cut, 0);
	settle(700);
	obs_sceneitem_set_visible(r.mix_b, true);
	settle(900);
	obs_sceneitem_set_visible(r.mix_b, false);
	settle(900);
	obs_sceneitem_set_visible(r.mix_b, true);
	settle(600);
	// a flash: camera B is live for a quarter of a second, between two ticks of the log
	obs_sceneitem_set_visible(r.mix_b, false);
	settle(700);
	obs_sceneitem_set_visible(r.mix_b, true);
	settle(250);
	obs_sceneitem_set_visible(r.mix_b, false);
	settle(700);
	// Studio Mode: A is the program (Scene A), select B, wait, go with a cut; then C is selected and dropped for A
	go_to(r.src(0), r.cut, 0);
	settle(800);
	studio(true);
	settle(300);
	select_preview(r.src(1));
	settle(800);
	cuts.push_back({1, go_to(r.src(1), r.cut, 0), true}); // B goes live, A is in the preview (swap)
	settle(1000);
	select_preview(r.src(2)); // C is selected ...
	settle(700);
	select_preview(r.src(0)); // ... and dropped again for A (which is what OBS had put in the preview after the swap)
	settle(500);
	go_to(r.src(0), r.fade, 400); // A goes live with a fade of 400 ms, from the preview
	use_transition(r.cut);
	settle(900);
	studio(false);
	settle(900);
	stop_recording();
	settle(300);

	// ---- the files
	const std::string jsonl = dir + "/switch-log.jsonl";
	const std::string csv = dir + "/switch-segments.csv";
	CHECK(fs::exists(jsonl));
	CHECK(fs::exists(csv));
	auto lines = read_lines(jsonl);
	std::printf("    switch-log.jsonl: %zu lines, %zu bytes; switch-segments.csv: %zu bytes\n", lines.size(), (size_t)fs::file_size(jsonl),
		    (size_t)fs::file_size(csv));
	bool all_ok = !lines.empty();
	for (auto &l : lines)
		all_ok = all_ok && line_ok(l);
	CHECK(all_ok);
	CHECK(!lines.empty() && event_of(lines.front()) == "start");
	CHECK(!lines.empty() && event_of(lines.back()) == "end");
	CHECK_EQ(count_event(lines, "start"), 1u);
	CHECK_EQ(count_event(lines, "file_started"), 3u);
	CHECK_EQ(count_event(lines, "file_ended"), 3u);
	CHECK(count_event(lines, "program") >= 14);
	CHECK(count_event(lines, "preview") >= 4);
	CHECK_EQ(count_event(lines, "studio_mode"), 2u);
	CHECK(count_event(lines, "transition_end") >= 1);
	double last_t = -1;
	bool mono = true;
	for (auto &l : lines) {
		if (event_of(l) == "file_started")
			continue; // t_ms of picture 0 can be earlier
		const double t = num_field(l, "t_ms");
		mono = mono && t >= last_t;
		last_t = t;
	}
	CHECK(mono);
	for (auto &l : lines)
		if (event_of(l) == "file_started") {
			CHECK_EQ((int)num_field(l, "width"), (int)kW);
			CHECK_EQ((int)num_field(l, "fps_num"), 30);
		}

	Table t;
	CHECK(t.load(csv));
	const char *want[] = {"kind", "name", "uuid", "file", "state", "scene", "start_ms", "end_ms", "start_utc", "first_picture", "last_picture",
			      "went_live", "ms_to_live", "from_preview", "transition", "transition_ms", "streaming", "recording"};
	for (const char *w : want)
		CHECK(std::find(t.head.begin(), t.head.end(), w) != t.head.end());
	std::printf("    %zu rows in the table\n", t.rows.size());

	// ---- the program rows of the cameras, in order, against the script
	std::vector<std::map<std::string, std::string>> prog;
	for (auto &row : t.rows)
		if (cell(row, "kind") == "item" && cell(row, "state") == "program")
			prog.push_back(row);
	std::sort(prog.begin(), prog.end(), [](auto &a, auto &b) { return std::atof(cell(a, "start_ms").c_str()) < std::atof(cell(b, "start_ms").c_str()); });
	// A (start), then ten cuts, the fade to A, Mix (A, B hidden), B shown ...
	CHECK(prog.size() >= 12);
	if (prog.size() >= 11) {
		CHECK_STR(cell(prog[0], "name"), "Cam A");
		for (int i = 0; i < 10; i++) {
			const char want_name[] = {'A', 'B', 'C'};
			CHECK_STR(cell(prog[(size_t)i + 1], "name"), std::string("Cam ") + want_name[order[i]]);
			CHECK_STR(cell(prog[(size_t)i + 1], "from_preview"), "no");
			CHECK_STR(cell(prog[(size_t)i + 1], "transition"), "Cut");
		}
	}

	// ---- THE MAIN POINT: the picture of the ISO file against the program picture, for every cut
	std::map<std::string, std::vector<IsoPic>> iso;
	for (auto &row : prog) {
		const std::string f = cell(row, "file");
		if (!f.empty() && !iso.count(f)) {
			iso[f] = decode_iso(dir + "/" + f);
			std::printf("    %s: %s\n", f.c_str(), iso_stats(iso[f]).c_str());
		}
	}
	std::vector<int> offsets;
	std::vector<double> latency_ms;
	std::vector<std::pair<size_t, Cut>> done;
	size_t k = 0;
	for (auto &c : cuts) {
		if (c.from_studio_preview)
			continue;
		if (k >= 10)
			break;
		auto &row = prog[++k]; // prog[0] is the camera before the first cut
		const std::string f = cell(row, "file");
		const std::string fp = cell(row, "first_picture");
		CHECK(!fp.empty());
		if (fp.empty() || !iso.count(f))
			continue;
		const size_t P = (size_t)std::atoll(fp.c_str());
		auto &pics = iso[f];
		CHECK(P < pics.size());
		if (P >= pics.size())
			continue;
		// the first picture of the program that shows this camera, after the call
		ProgPic first{0, -1, 0};
		{
			std::lock_guard<std::mutex> lk(g_prog_mx);
			for (auto &pp : g_prog)
				if (pp.ts + 1000000 >= c.call && pp.id == c.dest) {
					first = pp;
					break;
				}
		}
		CHECK(first.id == c.dest);
		CHECK_EQ(pics[P].id, c.dest); // the picture of the ISO file is the right camera
		const int off = (int)pics[P].n - (int)first.n;
		offsets.push_back(off);
		latency_ms.push_back((double)((int64_t)first.ts - (int64_t)c.call) / 1e6);
		std::printf("    cut %zu to %s: log picture %zu is camera picture %u; the first program picture with it is camera picture %u (%.1f ms after the call): ISO - program = %+d\n",
			    k, cell(row, "name").c_str(), P, pics[P].n, first.n, latency_ms.back(), off);
	}
	if (!offsets.empty()) {
		int lo = *std::min_element(offsets.begin(), offsets.end()), hi = *std::max_element(offsets.begin(), offsets.end());
		double mean = 0;
		for (int o : offsets)
			mean += o;
		mean /= (double)offsets.size();
		std::printf("    EXACTNESS: %zu cuts, ISO picture minus program picture: min %+d, max %+d, mean %+.2f\n", offsets.size(), lo, hi, mean);
		CHECK(lo >= -2 && hi <= 2);
	}
	// ---- the anchor: the time that the log gives for picture 0 of a file against the time at which the content of the first
	// picture of the file was sent by the camera (the camera keeps the time of every picture it sends)
	if (!offsets.empty()) {
		std::vector<std::string> plines;
		for (auto &l : lines)
			if (event_of(l) == "program")
				plines.push_back(l);
		std::vector<double> log0;
		size_t ci = 0;
		for (auto &c : cuts) {
			if (c.from_studio_preview || ci >= 10)
				continue;
			if (ci + 1 < plines.size())
				log0.push_back((double)c.call - num_field(plines[ci + 1], "t_ms") * 1e6);
			ci++;
		}
		std::sort(log0.begin(), log0.end());
		// how late OBS shows a camera picture in the program (its asynchronous source holds pictures back): the time of the
		// program picture against the time the camera sent the picture that it shows
		std::vector<double> lag;
		std::vector<std::pair<double, double>> cam_lag[3]; // of each camera in the order of time: OBS's clock, and how late
		{
			std::lock_guard<std::mutex> lk(g_prog_mx);
			for (auto &pp : g_prog)
				if (pp.id >= 0 && pp.n < kSentMax && g_cam_sent[pp.id][pp.n] != 0 && pp.ts > g_cam_sent[pp.id][pp.n]) {
					lag.push_back((double)(pp.ts - g_cam_sent[pp.id][pp.n]) / 1e6);
					cam_lag[pp.id].push_back({(double)pp.ts, lag.back()});
				}
		}
		// The delay is not one number. It is another one for each camera (297 and 331 ms in one run), and OBS makes it a picture
		// longer when pictures come late, which can happen between the start of a file and the moment its camera is on the program
		// next. So a file is compared with the delay that its own camera had in its last second on the program before the file
		// started and in its first second after that, and not with the median of all cameras over the whole run.
		auto around = [&](int id, double at, double &lo, double &hi) {
			const auto &all = cam_lag[id];
			const auto mid = std::partition_point(all.begin(), all.end(), [at](const auto &p) { return p.first < at; });
			const auto before = mid - all.begin(), after = all.end() - mid;
			CHECK(before >= 30 && after >= 30);
			const auto from = mid - std::min<std::ptrdiff_t>(30, before), to = mid + std::min<std::ptrdiff_t>(30, after);
			if (from == to)
				return false;
			const auto mm = std::minmax_element(from, to, [](const auto &a, const auto &b) { return a.second < b.second; });
			lo = mm.first->second;
			hi = mm.second->second;
			std::printf("    camera %c: %.0f to %.0f ms after it was sent, on the program just before and after the start of its file\n", 'A' + id, lo, hi);
			return true;
		};
		std::sort(lag.begin(), lag.end());
		const double prog_lag = lag.empty() ? 0.0 : lag[lag.size() / 2];
		std::printf("    OBS shows a camera picture in the program %.1f ms (%.1f pictures) after the camera sent it (median of %zu program pictures)\n", prog_lag,
			    prog_lag * kFps / 1000.0, lag.size());
		if (!log0.empty()) {
			const double t_log0 = log0[log0.size() / 2];
			std::printf("    the time in the log against the clock of the call of the cut: spread over the 10 cuts %.3f ms\n", (log0.back() - log0.front()) / 1e6);
			for (auto &l : lines)
				if (event_of(l) == "file_started") {
					const std::string f = str_field(l, "file");
					auto it = iso.find(f);
					if (it == iso.end() || it->second.empty())
						continue;
					const int id = it->second[0].id;
					if (id < 0)
						continue;
					const double sent = it->second[0].n < kSentMax ? (double)g_cam_sent[id][it->second[0].n].load() : 0.0;
					if (sent == 0.0)
						continue;
					const double logged = t_log0 + num_field(l, "t_ms") * 1e6;
					const double diff_ms = (logged - sent) / 1e6;
					std::printf("    ANCHOR %s: the log puts picture 0 at %.1f ms after the camera sent its content (camera picture %u): %+.1f pictures\n", f.c_str(), diff_ms,
						    it->second[0].n, diff_ms * kFps / 1000.0);
					// the file's time line is OBS's own: it has the same delay as the program, so a picture number of the log
					// is the picture that was on the program at that time
					double lo = 0, hi = 0;
					CHECK(around(id, logged, lo, hi) && diff_ms > lo - 50 && diff_ms < hi + 50);
				}
		}
	}
	// the picture before first_picture shows the previous camera or is at most one picture earlier: no gap bigger than 2 pictures
	// went_live of the selection of B (cut from the preview) and of C (dropped)
	bool b_live = false, c_dropped = false, a_fade = false, from_preview_b = false, from_preview_a = false;
	for (auto &row : t.rows) {
		if (cell(row, "state") == "preview" && cell(row, "kind") == "item") {
			if (cell(row, "name") == "Cam B" && cell(row, "went_live") == "yes" && cell(row, "selected_by") == "operator") {
				const double ms = std::atof(cell(row, "ms_to_live").c_str());
				b_live = b_live || (ms > 500 && ms < 1400);
			}
			if (cell(row, "name") == "Cam C" && cell(row, "went_live") == "no" && cell(row, "selected_by") == "operator") {
				const double dur = std::atof(cell(row, "end_ms").c_str()) - std::atof(cell(row, "start_ms").c_str());
				c_dropped = c_dropped || (dur > 500 && dur < 1100);
			}
			if (cell(row, "name") == "Cam A" && cell(row, "went_live") == "yes" && cell(row, "selected_by") == "operator") {
				const double ms = std::atof(cell(row, "ms_to_live").c_str());
				a_fade = a_fade || (ms > 300 && ms < 900);
			}
		}
		if (cell(row, "state") == "program" && cell(row, "kind") == "item") {
			if (cell(row, "name") == "Cam B" && cell(row, "from_preview") == "yes")
				from_preview_b = true;
			if (cell(row, "name") == "Cam A" && cell(row, "from_preview") == "yes" && cell(row, "transition") == "Fade")
				from_preview_a = true;
		}
	}
	CHECK(b_live);
	CHECK(c_dropped);
	CHECK(a_fade);
	CHECK(from_preview_b);
	CHECK(from_preview_a);
	// a fade
	bool fade_row = false; // with the length that it really had
	for (auto &row : prog)
		fade_row = fade_row || (cell(row, "transition") == "Fade" && fade_ms >= 590 &&
					std::fabs(std::atof(cell(row, "transition_ms").c_str()) - fade_ms) <= 5);
	CHECK(fade_row);
	// camera B shown and hidden in Mix: three rows of B that start while Mix is the scene
	int b_mix_rows = 0;
	for (auto &row : prog)
		if (cell(row, "name") == "Cam B" && cell(row, "scene").find("Mix") != std::string::npos)
			b_mix_rows++;
	CHECK(b_mix_rows >= 3);
	bool flash = false;
	for (auto &row : prog)
		if (cell(row, "name") == "Cam B" && cell(row, "scene").find("Mix") != std::string::npos) {
			const double dur = std::atof(cell(row, "end_ms").c_str()) - std::atof(cell(row, "start_ms").c_str());
			flash = flash || (dur > 150 && dur < 450);
		}
	CHECK(flash);
	// pictures of every row are inside the file; first <= last
	bool pic_order = true;
	for (auto &row : t.rows) {
		const std::string a = cell(row, "first_picture"), b = cell(row, "last_picture");
		if (!a.empty() && !b.empty()) {
			bool ok = std::atoll(a.c_str()) <= std::atoll(b.c_str());
			auto it = iso.find(cell(row, "file"));
			if (it != iso.end())
				ok = ok && (size_t)std::atoll(b.c_str()) < it->second.size() + 3; // the count of the output can be a picture or two above the file's
			if (!ok)
				std::printf("    bad pictures in a row: %s %s %s..%s (file has %zu)\n", cell(row, "name").c_str(), cell(row, "state").c_str(), a.c_str(), b.c_str(),
					    it != iso.end() ? it->second.size() : (size_t)0);
			pic_order = pic_order && ok;
		}
	}
	CHECK(pic_order);
	// the ISO files are whole and OBS's log has no warning of ours
	for (int i = 0; i < 3; i++) {
		const std::string f = dir + "/Cam " + (char)('A' + i) + ".mp4";
		CHECK(fs::exists(f));
		CHECK(fs::file_size(f) > 10000);
	}
	CHECK_EQ(log_count("switching log cannot"), 0);
}

// ------------------------------------------------------------------------------------ the log off, a folder that cannot be written

int thread_count()
{
	int n = 0;
	for (auto &e : fs::directory_iterator("/proc/self/task"))
		(void)e, n++;
	return n;
}

void test_off_and_unwritable()
{
	step("the setting off: no file; a folder that the log cannot be made in: the ISO files go on");
	// ---- off
	configure(three(), false);
	CHECK(start_recording(3));
	settle(1500);
	const int threads_off = thread_count();
	go_to(g_rig.src(1), g_rig.cut, 0);
	settle(1300);
	go_to(g_rig.src(2), g_rig.cut, 0);
	settle(1600);
	std::string dir = newest_session();
	stop_recording();
	settle(200);
	CHECK(!dir.empty());
	CHECK(!fs::exists(dir + "/switch-log.jsonl"));
	CHECK(!fs::exists(dir + "/switch-segments.csv"));
	std::printf("    with the log off: %d threads while recording, no switch-log file\n", threads_off);
	CHECK(fs::exists(dir + "/Cam A.mp4"));

	// ---- on: the thread count must be the same
	std::this_thread::sleep_for(std::chrono::milliseconds(1100)); // a new folder name (one second)
	configure(three(), true);
	CHECK(start_recording(3));
	settle(1500);
	const int threads_on = thread_count();
	std::printf("    with the log on: %d threads while recording (log off: %d)\n", threads_on, threads_off);
	CHECK_EQ(threads_on, threads_off);
	settle(1300);
	stop_recording();
	settle(200);

	// ---- a folder that cannot be written: every name that the log would use is taken by a directory
	std::this_thread::sleep_for(std::chrono::milliseconds(1100));
	const int before = log_count("switching log cannot");
	configure(three(), true);
	const std::string prev = newest_session();
	fake_fire_event(OBS_FRONTEND_EVENT_RECORDING_STARTED);
	std::string d2;
	wait_until([&] { d2 = newest_session(); return !d2.empty() && d2 != prev; }, 8000);
	for (int n = 1; n <= 50; n++)
		fs::create_directory(d2 + "/switch-log" + (n > 1 ? " (" + std::to_string(n) + ")" : "") + ".jsonl");
	CHECK(wait_until([&] { return count_in(status(), ": recording,") >= 3; }, 20000));
	go_to(g_rig.src(0), g_rig.cut, 0);
	settle(3500);
	CHECK(count_in(status(), ": recording,") >= 3); // the files go on
	go_to(g_rig.src(1), g_rig.cut, 0);
	settle(1500);
	CHECK(log_count("switching log cannot") > before);
	stop_recording();
	settle(300);
	std::printf("    the log could not be made: OBS's log has %d line(s) about it, the ISO files are:\n", log_count("switching log cannot") - before);
	for (int i = 0; i < 3; i++) {
		const std::string f = d2 + "/Cam " + (char)('A' + i) + ".mp4";
		std::printf("      %s %zu bytes\n", f.c_str(), fs::exists(f) ? (size_t)fs::file_size(f) : 0);
		CHECK(fs::exists(f) && fs::file_size(f) > 10000);
		auto pics = decode_iso(f);
		CHECK(pics.size() > 60); // about 6 seconds at 30 pictures
	}
	CHECK_EQ(log_count("switching log cannot"), before + 1); // one line, not one per second
}

// --------------------------------------------------------------------------------------------- the crash (SIGKILL)

int child_main(const char *plugin, const char *data, const char *op, const char *od)
{
	g_work = std::getenv("NTJ_WORK");
	if (!init_env(plugin, data, op, od, "crash"))
		return 1;
	build_rig();
	configure(three(), true);
	if (!start_recording(3)) {
		std::printf("not recording: %s\n", status().c_str());
		return 1;
	}
	std::printf("READY\n");
	std::fflush(stdout);
	const uint64_t t0 = os_gettime_ns();
	for (int i = 0;; i++) {
		go_to(g_rig.src((size_t)(i + 1) % 3), g_rig.cut, 0);
		std::printf("CUT %d %.0f\n", i, (double)(os_gettime_ns() - t0) / 1e6);
		std::fflush(stdout);
		settle(400);
	}
	return 0;
}

void test_crash(const char *self, const char *plugin, const char *data, const char *op, const char *od)
{
	step("the process is killed (SIGKILL) in the middle of a recording: the log is there up to the last second or two");
	int fds[2];
	CHECK(pipe(fds) == 0);
	pid_t pid = fork();
	if (pid == 0) {
		dup2(fds[1], 1);
		close(fds[0]);
		setenv("NTJ_WORK", g_work.c_str(), 1);
		execl(self, self, "--child", plugin, data, g_work.c_str(), op, od, (char *)nullptr);
		_exit(127);
	}
	close(fds[1]);
	std::string out;
	char buf[512];
	bool ready = false;
	int cuts_seen = 0;
	std::vector<std::chrono::steady_clock::time_point> cut_times;
	const auto start = std::chrono::steady_clock::now();
	auto kill_at = start + std::chrono::seconds(60);
	while (std::chrono::steady_clock::now() < kill_at) {
		fd_set set;
		FD_ZERO(&set);
		FD_SET(fds[0], &set);
		timeval tv = {0, 200000};
		if (select(fds[0] + 1, &set, nullptr, nullptr, &tv) > 0) {
			ssize_t n = read(fds[0], buf, sizeof(buf) - 1);
			if (n <= 0)
				break;
			buf[n] = 0;
			out += buf;
			size_t p;
			while ((p = out.find('\n')) != std::string::npos) {
				const std::string line = out.substr(0, p);
				out.erase(0, p + 1);
				if (line == "READY" && !ready) {
					ready = true;
					kill_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(9700); // not at a second's edge
				}
				if (line.compare(0, 4, "CUT ") == 0) {
					cuts_seen++;
					cut_times.push_back(std::chrono::steady_clock::now());
				}
			}
		}
	}
	CHECK(ready);
	const auto killed = std::chrono::steady_clock::now();
	kill(pid, SIGKILL);
	int stt = 0;
	waitpid(pid, &stt, 0);
	close(fds[0]);
	std::string dir;
	for (auto &e : fs::directory_iterator(g_work + "/crash-out"))
		dir = e.path().string();
	const std::string jsonl = dir + "/switch-log.jsonl";
	CHECK(fs::exists(jsonl));
	auto lines = read_lines(jsonl);
	size_t good = 0;
	for (size_t i = 0; i < lines.size(); i++)
		if (line_ok(lines[i]))
			good++;
		else if (i + 1 != lines.size())
			CHECK(false); // only the last line may be cut
	// cuts that the child made at least 2.5 s before the kill must all be in the log (the log is written once a second)
	int old_cuts = 0;
	for (auto &ct : cut_times)
		if (killed - ct > std::chrono::milliseconds(2500))
			old_cuts++;
	const size_t programs = count_event(lines, "program");
	std::printf("    killed after %d cuts; the log has %zu lines (%zu program lines, %zu whole); cuts older than 2.5 s: %d\n", cuts_seen,
		    lines.size(), programs, good, old_cuts);
	CHECK(programs + 1 >= (size_t)old_cuts);   // the first program line is the start
	CHECK(programs <= (size_t)cuts_seen + 3);
	CHECK(count_event(lines, "file_started") == 3);
	CHECK(!fs::exists(dir + "/switch-segments.csv")); // that is written at the end
	// the tool builds the table from what is there
	if (!g_tool.empty()) {
		const std::string cmd = "python3 -I '" + g_tool + "' segments '" + jsonl + "' -o '" + dir + "/rebuilt.csv' 2>&1";
		int rc = system(cmd.c_str());
		CHECK(rc == 0 || WEXITSTATUS(rc) == 1);
		Table t;
		const bool ok = t.load(dir + "/rebuilt.csv");
		CHECK(ok);
		size_t item_rows = 0;
		for (auto &row : t.rows)
			item_rows += cell(row, "kind") == "item" && cell(row, "state") == "program";
		std::printf("    rebuilt switch-segments.csv from the cut log: %zu program rows of cameras\n", item_rows);
		CHECK(item_rows + 1 >= (size_t)old_cuts);
	}
}

// ------------------------------------------------------------------------------------------------------- the cost

struct ThreadCpu {
	std::string name;
	double s = 0;
};
std::map<int, ThreadCpu> thread_cpu()
{
	std::map<int, ThreadCpu> m;
	const double tick = (double)sysconf(_SC_CLK_TCK);
	for (auto &e : fs::directory_iterator("/proc/self/task")) {
		const int tid = std::atoi(e.path().filename().c_str());
		std::ifstream f(e.path() / "stat");
		std::string s;
		std::getline(f, s);
		const size_t rp = s.rfind(')');
		const size_t lp = s.find('(');
		if (rp == std::string::npos || lp == std::string::npos)
			continue;
		std::istringstream is(s.substr(rp + 2));
		std::string tok;
		unsigned long ut = 0, st = 0;
		for (int i = 3; i <= 15 && (is >> tok); i++) {
			if (i == 14)
				ut = std::strtoul(tok.c_str(), nullptr, 10);
			if (i == 15)
				st = std::strtoul(tok.c_str(), nullptr, 10);
		}
		m[tid] = {s.substr(lp + 1, rp - lp - 1), (double)(ut + st) / tick};
	}
	return m;
}
double rss_mb()
{
	std::ifstream f("/proc/self/status");
	std::string l;
	while (std::getline(f, l))
		if (l.compare(0, 6, "VmRSS:") == 0)
			return std::atof(l.c_str() + 6) / 1024.0;
	return 0;
}
double thread_cpu_now()
{
	timespec ts;
	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}
double process_cpu()
{
	rusage ru;
	getrusage(RUSAGE_SELF, &ru);
	return (double)ru.ru_utime.tv_sec + (double)ru.ru_stime.tv_sec + (double)(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1e6;
}

struct Cost {
	double ui_ms = 0;       // CPU time of the user interface thread (the test's thread) in the whole window
	double ui_ops_ms = 0;   // ... of that, inside the calls that change things (the operator's work)
	double ui_walk_ms = 0;  // ... of that, inside the tasks that OBS's user interface runs (the log's walk is one of them)
	double proc_s = 0;      // CPU seconds of the whole process in the window
	double rss_mb = 0;      // growth of the memory of the process in the window
	size_t bytes = 0;       // size of the files of the log
	double named_ms = 0;    // CPU time of the threads that carry the name of the process: the session thread and x264
	double gfx_ms = 0;      // OBS's render thread
	int changes = 0;
	int threads = 0;
};

// One window of `seconds` with the log on or off. rate: 0 idle, 1 = a cut every second, 100 = a hundred changes a second
// (a camera shown and hidden in the live scene).
Cost cost_window(bool log_on, int rate, double seconds)
{
	std::this_thread::sleep_for(std::chrono::milliseconds(1100));
	configure(three(), log_on);
	// the program: Mix (camera A, camera B small) for the changes of the item, Scene A for the cuts
	go_to(rate == 100 ? obs_scene_get_source(g_rig.mix) : g_rig.src(0), g_rig.cut, 0);
	obs_sceneitem_set_visible(g_rig.mix_b, false);
	Cost c;
	if (!start_recording(3))
		std::printf("FAIL not recording\n");
	settle(1500); // the encoders warm up
	c.threads = thread_count();
	const auto th0 = thread_cpu();
	const double p0 = process_cpu();
	const double ui0 = thread_cpu_now();
	const double rss0 = rss_mb();
	double ops = 0, walks = 0;
	auto pump_timed = [&] {
		const double a = thread_cpu_now();
		pump();
		walks += thread_cpu_now() - a;
	};
	const auto t0 = std::chrono::steady_clock::now();
	auto next = t0;
	int i = 0;
	while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < seconds) {
		if (rate == 0) {
			pump_timed();
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
			continue;
		}
		next += std::chrono::microseconds(1000000 / rate);
		const double a = thread_cpu_now();
		if (rate == 1) {
			obs_source_t *dest = g_rig.src((size_t)(i % 2 == 0 ? 1 : 0));
			go_to(dest, g_rig.cut, 0);
		} else {
			obs_sceneitem_set_visible(g_rig.mix_b, i % 2 == 0);
		}
		ops += thread_cpu_now() - a;
		c.changes++;
		i++;
		while (std::chrono::steady_clock::now() < next) {
			pump_timed();
			std::this_thread::sleep_for(std::chrono::microseconds(rate == 100 ? 500 : 5000));
		}
	}
	c.ui_ms = (thread_cpu_now() - ui0) * 1000;
	c.ui_ops_ms = ops * 1000;
	c.ui_walk_ms = walks * 1000;
	c.proc_s = process_cpu() - p0;
	c.rss_mb = rss_mb() - rss0;
	const auto th1 = thread_cpu();
	for (auto &kv : th1) {
		const double before = th0.count(kv.first) ? th0.at(kv.first).s : 0;
		const std::string &n = kv.second.name;
		// threads that carry the name of the process: the session thread and the encoders of x264 (neither names its threads)
		if (n.compare(0, 10, "switch_log") == 0)
			c.named_ms += (kv.second.s - before) * 1000;
		if (n.find("libobs: graphic") != std::string::npos)
			c.gfx_ms += (kv.second.s - before) * 1000;
	}
	const std::string dir = newest_session();
	stop_recording();
	settle(200);
	for (const char *f : {"/switch-log.jsonl", "/switch-segments.csv"})
		if (fs::exists(dir + f))
			c.bytes += (size_t)fs::file_size(dir + f);
	return c;
}

double median(std::vector<double> v)
{
	std::sort(v.begin(), v.end());
	return v.empty() ? 0 : v[v.size() / 2];
}

void test_cost()
{
	step("the cost: log off and on; idle, one change a second, a hundred changes a second (8 s windows, 3 cameras recording, in the order off on on off ...)");
	const double secs = 8;
	std::printf("| log | changes | UI thread: whole window ms | UI thread: in the changing calls ms | UI thread: in the queued tasks (the log's walk) ms | process CPU s | render thread ms | session thread + x264 ms | memory growth MB | threads | bytes written |\n");
	std::printf("|---|---|---|---|---|---|---|---|---|---|---|\n");
	const int rates[3] = {0, 1, 100};
	const int runs[3] = {2, 2, 3}; // windows with the log off and with it on, for each rate
	std::vector<Cost> res[2][3];
	for (int round = 0; round < 3; round++) {
		// off on on off off on: the order does not favour one of them
		const int order[6] = {0, 1, 1, 0, 0, 1};
		int left[2] = {runs[round], runs[round]};
		for (int k = 0; k < 6; k++) {
			const int on = order[k];
			if (left[on] <= 0)
				continue;
			left[on]--;
			const Cost c = cost_window(on == 1, rates[round], secs);
			res[on][round].push_back(c);
			std::printf("| %s | %s | %.1f | %.2f | %.2f | %.2f | %.0f | %.0f | %.1f | %d | %zu |\n", on ? "on" : "off",
				    rates[round] == 0 ? "idle" : std::to_string(c.changes).c_str(), c.ui_ms, c.ui_ops_ms, c.ui_walk_ms, c.proc_s, c.gfx_ms,
				    c.named_ms, c.rss_mb, c.threads, c.bytes);
			std::fflush(stdout);
		}
	}
	auto med = [&](int on, int round, double Cost::*m) {
		std::vector<double> v;
		for (auto &c : res[on][round])
			v.push_back(c.*m);
		return median(v);
	};
	std::printf("\nmedians (off -> on):\n| changes a second | UI thread in the calls ms | UI thread in the queued walks ms | UI thread whole window ms | process CPU s | render thread ms |\n|---|---|---|---|---|---|\n");
	for (int round = 0; round < 3; round++)
		std::printf("| %s | %.2f -> %.2f | %.2f -> %.2f | %.1f -> %.1f | %.2f -> %.2f | %.0f -> %.0f |\n", rates[round] == 0 ? "idle" : std::to_string(rates[round]).c_str(),
			    med(0, round, &Cost::ui_ops_ms), med(1, round, &Cost::ui_ops_ms), med(0, round, &Cost::ui_walk_ms), med(1, round, &Cost::ui_walk_ms),
			    med(0, round, &Cost::ui_ms), med(1, round, &Cost::ui_ms), med(0, round, &Cost::proc_s), med(1, round, &Cost::proc_s),
			    med(0, round, &Cost::gfx_ms), med(1, round, &Cost::gfx_ms));
	for (int round = 0; round < 3; round++) {
		for (auto &c : res[0][round])
			CHECK_EQ(c.bytes, 0u);
		for (auto &c : res[1][round])
			CHECK(c.bytes > 0);
		CHECK_EQ(res[1][round].front().threads, res[0][round].front().threads); // no thread of its own
		const double per_change = res[1][round].front().changes ? (med(1, round, &Cost::ui_ops_ms) + med(1, round, &Cost::ui_walk_ms) -
									  med(0, round, &Cost::ui_ops_ms) - med(0, round, &Cost::ui_walk_ms)) *
									     1000.0 / res[1][round].front().changes
								       : 0.0;
		std::printf("    rate %d: the log adds %+.1f us to the user interface thread for each change (calls and queued walks)\n", rates[round], per_change);
	}
	// idle: nothing is done for the log (no picture callback, no timer): no work on any thread, and the files are small
	CHECK(med(1, 0, &Cost::ui_ms) - med(0, 0, &Cost::ui_ms) < 30);
	for (auto &c : res[1][0])
		CHECK(c.bytes < 20000);
	// a hundred changes a second must stay cheap on the user interface thread (limit with room for a slow machine: 1 ms a change)
	CHECK(med(1, 2, &Cost::ui_ops_ms) + med(1, 2, &Cost::ui_walk_ms) < 800);
}

} // namespace

void on_crash(int sig)
{
	void *bt[32];
	int n = backtrace(bt, 32);
	std::fprintf(stderr, "signal %d\n", sig);
	backtrace_symbols_fd(bt, n, 2);
	_exit(99);
}

int main(int argc, char **argv)
{
	std::setvbuf(stdout, nullptr, _IOLBF, 0);
	std::signal(SIGSEGV, on_crash);
	std::signal(SIGABRT, on_crash);
	const bool child = argc > 1 && std::strcmp(argv[1], "--child") == 0;
	const int a = child ? 2 : 1;
	if (argc < a + 5) {
		std::printf("usage: switch_log_e2e_test [--child] <plugin.so> <plugin data dir> <work dir> <obs plugin dir> <obs data dir> [labels_tool.py]\n");
		return 2;
	}
	const char *plugin = argv[a], *data = argv[a + 1], *obs_plugins = argv[a + 3], *obs_data = argv[a + 4];
	g_work = argv[a + 2];
	if (argc > a + 5)
		g_tool = argv[a + 5];
	if (child)
		return child_main(plugin, data, obs_plugins, obs_data);

	const char *only = std::getenv("SLOG_E2E_ONLY"); // 1 main, 2 off and unwritable, 3 crash, 4 cost
	auto want = [&](char n) { return !only || !*only || std::strchr(only, n); };
	if (!init_env(plugin, data, obs_plugins, obs_data, "main"))
		return 1;
	build_rig();
	start_program_tap();
	watch_transition_signals();
	if (want('1'))
		test_main_scenario();
	if (want('2'))
		test_off_and_unwritable();
	if (want('4'))
		test_cost();
	if (want('3'))
		test_crash(argv[0], plugin, data, obs_plugins, obs_data);
	std::printf("\n%d checks passed, %d failed\n", check::passes(), check::failures());
	std::fflush(stdout);
	_exit(check::failures() ? 1 : 0); // OBS is not shut down (see tests/switch_log_obs_test.cpp)
}
