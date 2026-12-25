// The part of the switching log that listens to OBS (src/switch_log_obs.*), in a real libobs without a window. The
// frontend API is the stand-in of tests/fake_frontend.cpp; the transitions are those of OBS (obs-transitions). The test does
// what OBS's window does (obs_transition_start, scene items shown and hidden, the events of the frontend) and reads the files
// that the log writes.
//
// usage (needs a display, for example xvfb-run):   switch_log_obs_test [plugin_dir data_dir]
#include <algorithm>
#include <dlfcn.h>
#include <execinfo.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <obs-frontend-api.h>
#include <obs.h>
#include <util/base.h>
#include <util/platform.h>

#include "../src/switch_log_obs.hpp"
#include "check.hpp"
#include "obs_bench.hpp"

extern "C" {
void fake_set_studio(bool on);
void fake_set_preview(obs_source_t *scene);
void fake_set_transition_duration(int ms);
void fake_set_last_recording(const char *path);
void fake_reset(void);
}

using namespace ntjc;
namespace sl = ntjc::switchlog_obs;

namespace {

// ---------------------------------------------------------------------------------------------- helpers

void sleep_ms(int ms)
{
	std::this_thread::sleep_for(std::chrono::milliseconds(ms));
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

std::string read_all(const std::string &path)
{
	std::ifstream f(path, std::ios::binary);
	std::stringstream ss;
	ss << f.rdbuf();
	return ss.str();
}

bool has(const std::string &s, const std::string &needle)
{
	return s.find(needle) != std::string::npos;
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

// the string value of "key" (no escapes inside in these tests)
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

double num_field(const std::string &line, const std::string &key)
{
	const std::string k = "\"" + key + "\":";
	size_t p = line.find(k);
	return p == std::string::npos ? -1 : std::atof(line.c_str() + p + k.size());
}

std::vector<std::string> visible_of(const std::string &line)
{
	std::vector<std::string> r;
	size_t p = line.find("\"visible\":[");
	if (p == std::string::npos)
		return r;
	p += 11;
	size_t e = line.find(']', p);
	std::string body = line.substr(p, e - p);
	size_t i = 0;
	while ((i = body.find('"', i)) != std::string::npos) {
		size_t j = body.find('"', i + 1);
		r.push_back(body.substr(i + 1, j - i - 1));
		i = j + 1;
	}
	return r;
}

bool contains(const std::vector<std::string> &v, const std::string &s)
{
	return std::find(v.begin(), v.end(), s) != v.end();
}

std::string make_dir()
{
	char tmpl[] = "/tmp/ntj-slog-XXXXXX";
	return mkdtemp(tmpl);
}

// ---- OBS objects

struct Rig {
	obs_source_t *cam_a = nullptr, *cam_b = nullptr, *cam_c = nullptr;
	obs_scene_t *s1 = nullptr, *s2 = nullptr, *nested = nullptr, *deep = nullptr;
	obs_sceneitem_t *s1_a = nullptr, *s1_b = nullptr, *s2_b = nullptr, *n_a = nullptr, *n_group = nullptr, *n_s2 = nullptr;
	obs_source_t *cut = nullptr, *fade = nullptr;
	std::string id_a, id_b, id_s2;
	obs_source_t *src(obs_scene_t *s) const { return obs_scene_get_source(s); }
};

Rig g_rig;

obs_scene_t *new_scene(const char *name)
{
	return obs_scene_create(name);
}

void build_rig()
{
	Rig &r = g_rig;
	bench::Camera c;
	c.width = 320;
	c.height = 180;
	c.fps = 30;
	r.cam_a = bench::create_camera("Cam A", c);
	r.cam_b = bench::create_camera("Cam B", c);
	r.cam_c = bench::create_camera("Cam C", c);
	r.s1 = new_scene("Scene 1");
	r.s2 = new_scene("Scene 2");
	r.nested = new_scene("Nested");
	r.s1_a = obs_scene_add(r.s1, r.cam_a);
	r.s1_b = obs_scene_add(r.s1, r.cam_b);
	obs_sceneitem_set_visible(r.s1_b, false); // Cam B is in Scene 1 but hidden
	r.s2_b = obs_scene_add(r.s2, r.cam_b);
	r.n_a = obs_scene_add(r.nested, r.cam_a);
	r.n_s2 = obs_scene_add(r.nested, r.src(r.s2)); // a scene in a scene
	obs_sceneitem_set_visible(r.n_s2, false);
	r.n_group = obs_scene_add_group(r.nested, "Group");
	obs_sceneitem_t *in_group = obs_scene_add(obs_sceneitem_group_get_scene(r.n_group), r.cam_c);
	(void)in_group;
	r.cut = obs_source_create("cut_transition", "Cut", nullptr, nullptr);
	r.fade = obs_source_create("fade_transition", "Fade", nullptr, nullptr);
	r.id_a = obs_source_get_uuid(r.cam_a);
	r.id_b = obs_source_get_uuid(r.cam_b);
	r.id_s2 = obs_source_get_uuid(r.src(r.s2));
}

// The tests do not free the rig: OBS 32.1 crashes in its own destroy thread when it is shut down after a scene that holds a
// scene has been released (seen with this rig alone, with no log in the process). Nothing of the plugin is alive then; the
// process ends in main().

// The UI task handler of OBS (frontend/OBSApp.cpp): Qt::AutoConnection, so a task that is asked for on the user interface thread
// (here the main thread) runs at once, inside the call; from another thread it goes into a queue, which the test runs itself.
const std::thread::id g_main = std::this_thread::get_id();
std::mutex g_task_mx;
std::vector<std::pair<obs_task_t, void *>> g_tasks;
void ui_handler(obs_task_t task, void *param, bool)
{
	if (std::this_thread::get_id() == g_main) {
		task(param);
		return;
	}
	std::lock_guard<std::mutex> lk(g_task_mx);
	g_tasks.push_back({task, param});
}

// How many of the queued tasks are the plugin's (libobs queues some for OBS's interface itself)
size_t our_tasks()
{
	Dl_info me{};
	dladdr((void *)&ui_handler, &me);
	obs_wait_for_destroy_queue(); // the plugin's tasks come over OBS's destroy thread
	size_t n = 0;
	std::lock_guard<std::mutex> lk(g_task_mx);
	for (auto &x : g_tasks) {
		Dl_info d{};
		if (dladdr((void *)x.first, &d) && d.dli_fbase == me.dli_fbase)
			n++;
	}
	return n;
}
void run_tasks()
{
	obs_wait_for_destroy_queue();
	std::vector<std::pair<obs_task_t, void *>> t;
	{
		std::lock_guard<std::mutex> lk(g_task_mx);
		t.swap(g_tasks);
	}
	for (auto &x : t)
		x.first(x.second);
	obs_wait_for_destroy_queue(); // what these tasks posted
}

// What libobs itself says about the end of a transition, whatever the log makes of it.
std::atomic<uint64_t> g_stop_ns{0};
void sig_stop(void *, calldata_t *)
{
	g_stop_ns = os_gettime_ns();
}
uint64_t wait_for_stop()
{
	for (int i = 0; i < 1000 && !g_stop_ns; i++) // a busy computer can take seconds for it
		sleep_ms(10);
	sleep_ms(5); // the other handlers of the signal
	return g_stop_ns;
}

void show(obs_source_t *transition, obs_scene_t *scene)
{
	obs_set_output_source(0, transition);
	obs_transition_set(transition, obs_scene_get_source(scene));
}

// A log in a new folder; lines() reads what it wrote.
struct Run {
	std::string dir;
	std::unique_ptr<sl::Log> log;
	uint64_t b0 = 0, b1 = 0; // OBS's clock around begin(): the log's t_ms = 0 is in between
	size_t seen = 0;

	bool start(const std::vector<switchlog::Item> &items, bool streaming = false, bool recording = false)
	{
		dir = make_dir();
		sl::Params p;
		p.items = items;
		p.folder = dir;
		p.plugin_version = "test";
		p.streaming = streaming;
		p.recording = recording;
		b0 = os_gettime_ns();
		log = sl::Log::begin(p);
		b1 = os_gettime_ns();
		return log != nullptr;
	}
	std::string jsonl() const { return dir + "/switch-log.jsonl"; }
	std::vector<std::string> all() { return read_lines(jsonl()); }
	// the lines that came after the last call (writes them first)
	std::vector<std::string> fresh()
	{
		run_tasks(); // what the plugin's tasks do at once in OBS
		log->tick();
		std::vector<std::string> a = all();
		std::vector<std::string> r(a.begin() + (long)std::min(seen, a.size()), a.end());
		seen = a.size();
		return r;
	}
	// the absolute OBS time of a line, to within the time that begin() took
	bool time_between(const std::string &line, uint64_t before, uint64_t after, uint64_t slack_ns = 3000000) const
	{
		const double t_ns = num_field(line, "t_ms") * 1e6;
		const uint64_t lo = b0 + (uint64_t)t_ns, hi = b1 + (uint64_t)t_ns;
		return hi + slack_ns >= before && lo <= after + slack_ns;
	}
};

std::string last_of(const std::vector<std::string> &v, const std::string &event)
{
	for (size_t i = v.size(); i-- > 0;)
		if (event_of(v[i]) == event)
			return v[i];
	return "";
}

size_t count_of(const std::vector<std::string> &v, const std::string &event)
{
	size_t n = 0;
	for (auto &l : v)
		n += event_of(l) == event;
	return n;
}

// ---------------------------------------------------------------------------------------------- the tests

void test_program_and_visibility()
{
	std::printf("-- program, transitions, nested scenes, groups, hidden items\n");
	Rig &r = g_rig;
	fake_reset();
	fake_set_transition_duration(300);
	show(r.cut, r.s1);
	Run run;
	CHECK(run.start({{r.id_a, "Cam A", false}, {r.id_b, "Cam B", false}, {r.id_s2, "Scene 2", true}}));
	auto st = sl::stats();
	CHECK(st.listening);
	CHECK(st.connections >= 2); // Scene 1 and Cam A (a recorded source) at least

	auto l = run.fresh();
	CHECK_EQ(count_of(l, "start"), 1u);
	std::string p = last_of(l, "program");
	CHECK_STR(str_field(p, "scene"), "Scene 1");
	CHECK_STR(str_field(p, "scene_uuid"), obs_source_get_uuid(r.src(r.s1)));
	CHECK(contains(visible_of(p), r.id_a));
	CHECK(!contains(visible_of(p), r.id_b)); // hidden in the scene

	// our own recording, a canvas, a multiview or a projector show Cam B: that is not on air
	obs_source_inc_showing(r.cam_b);
	obs_source_inc_active(r.cam_b);
	obs_sceneitem_set_visible(r.s1_a, false);
	sleep_ms(5);
	l = run.fresh();
	p = last_of(l, "program");
	CHECK(!p.empty());
	CHECK(!contains(visible_of(p), r.id_a));
	CHECK(!contains(visible_of(p), r.id_b));
	obs_source_dec_active(r.cam_b);
	obs_source_dec_showing(r.cam_b);
	obs_sceneitem_set_visible(r.s1_a, true);

	// a cut to Scene 2 (Cam B visible): the time is the moment of the call
	uint64_t before = os_gettime_ns();
	obs_transition_start(r.cut, OBS_TRANSITION_MODE_AUTO, 0, r.src(r.s2));
	uint64_t after = os_gettime_ns();
	l = run.fresh();
	p = last_of(l, "program");
	CHECK_STR(str_field(p, "scene"), "Scene 2");
	CHECK_STR(str_field(p, "transition"), "Cut");
	CHECK_EQ((int)num_field(p, "transition_ms"), 0);
	CHECK(contains(visible_of(p), r.id_b));
	CHECK(contains(visible_of(p), r.id_s2)); // a recorded scene that is the program
	CHECK(run.time_between(p, before, after));
	sleep_ms(100);

	// a fade to Nested (Cam A visible, Scene 2 hidden inside it, Cam C inside a group): the new scene is the program from the
	// start, and the end of the transition comes with its own time
	fake_set_transition_duration(250);
	before = os_gettime_ns();
	obs_transition_start(r.fade, OBS_TRANSITION_MODE_AUTO, 250, r.src(r.nested));
	after = os_gettime_ns();
	// the transition of channel 0 is the cut: the fade is not on channel 0, so it is not the program's transition
	l = run.fresh();
	CHECK_EQ(count_of(l, "program"), 0u);
	obs_transition_set(r.fade, nullptr);
	show(r.fade, r.s2);
	sleep_ms(50);
	g_stop_ns = 0;
	before = os_gettime_ns();
	obs_transition_start(r.fade, OBS_TRANSITION_MODE_AUTO, 250, r.src(r.nested));
	after = os_gettime_ns();
	l = run.fresh();
	p = last_of(l, "program");
	CHECK_STR(str_field(p, "scene"), "Nested");
	CHECK_STR(str_field(p, "transition"), "Fade");
	CHECK_EQ((int)num_field(p, "transition_ms"), 250);
	CHECK(contains(visible_of(p), r.id_a));
	CHECK(!contains(visible_of(p), r.id_s2)); // hidden item
	CHECK(run.time_between(p, before, after));
	const uint64_t start_of_fade = before;
	const uint64_t stopped_at = wait_for_stop(); // the fade ends by itself, on OBS's video or audio thread
	CHECK(stopped_at > start_of_fade);
	sl::on_frontend_event(OBS_FRONTEND_EVENT_TRANSITION_STOPPED);
	run.fresh();
	std::string end = last_of(run.all(), "transition_end"); // of all lines: the first fade can be over before fresh() above was
	CHECK_EQ(count_of(run.all(), "transition_end"), 1u);
	CHECK(!end.empty());
	const double t_end = num_field(end, "t_ms") * 1e6 + (double)run.b0;
	CHECK(std::abs(t_end - (double)stopped_at) < 20e6);

	// show Scene 2 inside Nested: a nested scene brings its items (Cam B) and is itself recorded
	obs_sceneitem_set_visible(r.n_s2, true);
	sleep_ms(2);
	l = run.fresh();
	p = last_of(l, "program");
	CHECK(contains(visible_of(p), r.id_b));
	CHECK(contains(visible_of(p), r.id_s2));
	// and hide the nested scene's own item: Cam B goes with it
	obs_sceneitem_set_visible(r.s2_b, false);
	l = run.fresh();
	p = last_of(l, "program");
	CHECK(!contains(visible_of(p), r.id_b));
	CHECK(contains(visible_of(p), r.id_s2));
	obs_sceneitem_set_visible(r.s2_b, true);
	// a disabled source is not visible
	obs_source_set_enabled(r.cam_a, false);
	l = run.fresh();
	p = last_of(l, "program");
	CHECK(!contains(visible_of(p), r.id_a));
	obs_source_set_enabled(r.cam_a, true);
	l = run.fresh();
	CHECK(contains(visible_of(last_of(l, "program")), r.id_a));
	// hide the group that holds Cam C (not recorded): nothing recorded changes, no new line
	run.fresh();
	obs_sceneitem_set_visible(r.n_group, false);
	l = run.fresh();
	CHECK_EQ(count_of(l, "program"), 0u);
	obs_sceneitem_set_visible(r.n_group, true);
	run.fresh();

	// a script that flips an item 500 times: never more walks than changes, and the log has the last state with the time of the last change
	obs_sceneitem_set_visible(r.n_a, true);
	run.fresh();
	const uint64_t walks0 = sl::stats().walks;
	uint64_t last_change = 0;
	for (int i = 0; i < 500; i++) {
		obs_sceneitem_set_visible(r.n_a, i % 2 == 1); // ends visible=true on i=499
		last_change = os_gettime_ns();
	}
	obs_sceneitem_set_visible(r.n_a, false);
	last_change = os_gettime_ns();
	l = run.fresh();
	CHECK(sl::stats().walks - walks0 <= 501u); // the changes that come during a walk are one more walk
	(void)last_change;
	p = last_of(l, "program");
	CHECK(!p.empty());
	CHECK(!contains(visible_of(p), r.id_a));
	CHECK(run.time_between(p, last_change - 5000000, last_change));
	obs_sceneitem_set_visible(r.n_a, true);
	run.fresh();

	// a camera that is hidden for a moment and shown again between two ticks: both changes are in the log, because the change
	// has the scene walked at once on OBS's destroy thread
	run_tasks();
	obs_sceneitem_set_visible(r.n_a, false);
	run_tasks(); // the walk of the first change
	obs_sceneitem_set_visible(r.n_a, true);
	run_tasks();
	l = run.fresh();
	CHECK_EQ(count_of(l, "program"), 2u);

	// the scene collection changes: the log stops listening before OBS frees anything
	sl::on_frontend_event(OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGING);
	CHECK(!sl::stats().listening);
	CHECK_EQ(sl::stats().connections, 0u);
	const uint64_t w1 = sl::stats().walks;
	obs_sceneitem_set_visible(r.n_a, false);
	obs_transition_start(r.fade, OBS_TRANSITION_MODE_AUTO, 0, r.src(r.s1));
	run.log->tick();
	CHECK_EQ(sl::stats().walks, w1);
	run.log->end(true);
	l = run.all();
	CHECK_EQ(count_of(l, "end"), 1u);
	const std::string csv = read_all(run.dir + "/switch-segments.csv");
	CHECK(csv.size() > 100);
	CHECK(csv.compare(0, 3, "\xEF\xBB\xBF") == 0);
	CHECK(has(csv, "scene,Scene 1"));
	CHECK(has(csv, "item,Cam A"));
	run.log.reset();
	obs_sceneitem_set_visible(r.n_a, true);
	sleep_ms(300);
}

void test_studio_mode()
{
	std::printf("-- Studio Mode: preview, a private copy as the program, swap\n");
	Rig &r = g_rig;
	fake_reset();
	fake_set_transition_duration(0);
	obs_sceneitem_set_visible(r.s1_a, true);
	show(r.cut, r.s2);
	fake_set_studio(true);
	fake_set_preview(r.src(r.s1));
	Run run;
	CHECK(run.start({{r.id_a, "Cam A", false}, {r.id_b, "Cam B", false}, {r.id_s2, "Scene 2", true}}));
	auto l = run.fresh();
	CHECK(has(l[0], "\"studio_mode\":true"));
	std::string pv = last_of(l, "preview");
	CHECK_STR(str_field(pv, "scene"), "Scene 1");
	CHECK(contains(visible_of(pv), r.id_a));
	CHECK_STR(str_field(last_of(l, "program"), "scene"), "Scene 2");

	// the preview changes to Scene 2's neighbour: Nested
	fake_set_preview(r.src(r.nested));
	sl::on_frontend_event(OBS_FRONTEND_EVENT_PREVIEW_SCENE_CHANGED);
	l = run.fresh();
	pv = last_of(l, "preview");
	CHECK_STR(str_field(pv, "scene"), "Nested");

	// an item in the previewed scene is hidden: the preview changes, the program does not
	obs_sceneitem_set_visible(r.n_a, false);
	l = run.fresh();
	pv = last_of(l, "preview");
	CHECK(!pv.empty());
	CHECK(!contains(visible_of(pv), r.id_a));
	CHECK_EQ(count_of(l, "program"), 0u);
	obs_sceneitem_set_visible(r.n_a, true);
	run.fresh();

	// the owner goes live with the preview, as OBS does with "duplicate scene": the program is a private copy of the scene
	obs_scene_t *dup = obs_scene_duplicate(r.nested, obs_source_get_name(r.src(r.nested)), OBS_SCENE_DUP_PRIVATE_REFS);
	const uint64_t before = os_gettime_ns();
	obs_transition_start(r.cut, OBS_TRANSITION_MODE_AUTO, 0, obs_scene_get_source(dup));
	const uint64_t after = os_gettime_ns();
	l = run.fresh();
	std::string p = last_of(l, "program");
	CHECK_STR(str_field(p, "scene"), "Nested");
	CHECK_STR(str_field(p, "scene_uuid"), obs_source_get_uuid(r.src(r.nested))); // the real scene, not the copy
	CHECK(contains(visible_of(p), r.id_a));
	CHECK(run.time_between(p, before, after));
	// editing the previewed scene does not change the program (its copy has its own items)...
	obs_sceneitem_set_visible(r.n_a, false);
	l = run.fresh();
	CHECK_EQ(count_of(l, "program"), 0u);
	CHECK_EQ(count_of(l, "preview"), 1u);
	obs_sceneitem_set_visible(r.n_a, true);
	l = run.fresh();
	CHECK_EQ(count_of(l, "program"), 0u);
	CHECK_EQ(count_of(l, "preview"), 1u);

	// a private copy of the sources too ("edit the program"): the copy of Cam A has another uuid, the real one is meant
	obs_scene_t *dup2 = obs_scene_duplicate(r.s1, obs_source_get_name(r.src(r.s1)), OBS_SCENE_DUP_PRIVATE_COPY);
	obs_transition_start(r.cut, OBS_TRANSITION_MODE_AUTO, 0, obs_scene_get_source(dup2));
	l = run.fresh();
	p = last_of(l, "program");
	CHECK_STR(str_field(p, "scene_uuid"), obs_source_get_uuid(r.src(r.s1)));
	CHECK(contains(visible_of(p), r.id_a));
	obs_scene_release(dup2);
	obs_scene_release(dup);

	// Studio Mode off: no preview any more, no connection for it
	fake_set_studio(false);
	sl::on_frontend_event(OBS_FRONTEND_EVENT_STUDIO_MODE_DISABLED);
	l = run.fresh();
	CHECK(has(last_of(l, "studio_mode"), "\"on\":false"));
	run.log->end(true);
	CHECK_EQ(sl::stats().connections, 0u);
	CHECK(!sl::stats().listening);
	run.log.reset();
	fake_reset();
}

void test_black_and_t_bar()
{
	std::printf("-- fade to black, the T-bar that goes back, a transition cut short\n");
	Rig &r = g_rig;
	fake_reset();
	fake_set_transition_duration(400);
	run_tasks(); // what is left of the earlier tests
	show(r.fade, r.s1);
	sleep_ms(50);
	Run run;
	CHECK(run.start({{r.id_a, "Cam A", false}, {r.id_b, "Cam B", false}}));
	auto l = run.fresh();
	CHECK_STR(str_field(last_of(l, "program"), "scene"), "Scene 1");

	// fade to black: no destination
	obs_transition_start(r.fade, OBS_TRANSITION_MODE_AUTO, 100, nullptr);
	l = run.fresh();
	std::string p = last_of(l, "program");
	CHECK_STR(str_field(p, "scene"), "(black)");
	CHECK(visible_of(p).empty());
	sleep_ms(300);
	obs_transition_set(r.fade, r.src(r.s1)); // a forced change: OBS sends its event
	sl::on_frontend_event(OBS_FRONTEND_EVENT_SCENE_CHANGED);
	l = run.fresh();
	CHECK_STR(str_field(last_of(l, "program"), "scene"), "Scene 1");

	// the T-bar starts a manual transition to Scene 2, then goes back to the top
	obs_transition_start(r.fade, OBS_TRANSITION_MODE_MANUAL, 400, r.src(r.s2));
	l = run.fresh();
	CHECK_STR(str_field(last_of(l, "program"), "scene"), "Scene 2");
	obs_transition_set_manual_time(r.fade, 0.3f);
	sleep_ms(80);
	const uint64_t before_cancel = os_gettime_ns();
	obs_transition_set_manual_time(r.fade, 0.0f); // back: the transition is set to its first source
	const uint64_t after_cancel = os_gettime_ns();
	CHECK_EQ(our_tasks(), 1u); // a task for OBS's user interface thread: the truth can be read afterwards
	run_tasks();
	l = run.fresh();
	p = last_of(l, "program");
	CHECK_STR(str_field(p, "scene"), "Scene 1"); // back on Scene 1
	CHECK(run.time_between(p, before_cancel, after_cancel));
	CHECK(!last_of(l, "transition_end").empty());

	// a transition that is cut short by the next one: B is logged, then C, and the program is C
	obs_transition_start(r.fade, OBS_TRANSITION_MODE_AUTO, 500, r.src(r.s2));
	sleep_ms(60);
	obs_transition_start(r.fade, OBS_TRANSITION_MODE_AUTO, 500, r.src(r.nested));
	run_tasks();
	l = run.fresh();
	CHECK_EQ(count_of(l, "program"), 2u);
	CHECK_STR(str_field(last_of(l, "program"), "scene"), "Nested");
	// the events that OBS sends later change nothing
	sleep_ms(700);
	sl::on_frontend_event(OBS_FRONTEND_EVENT_TRANSITION_STOPPED);
	sl::on_frontend_event(OBS_FRONTEND_EVENT_SCENE_CHANGED);
	l = run.fresh();
	CHECK_EQ(count_of(l, "program"), 0u);

	// a forced change (what OBS does at a load) has no start signal: the event tells
	obs_transition_set(r.fade, r.src(r.s2));
	sl::on_frontend_event(OBS_FRONTEND_EVENT_SCENE_CHANGED);
	l = run.fresh();
	CHECK_STR(str_field(last_of(l, "program"), "scene"), "Scene 2");

	run.log->end(true);
	run.log.reset();
	fake_reset();
}

void test_outputs_and_files()
{
	std::printf("-- OBS's recording and stream, the files of the items, the table\n");
	Rig &r = g_rig;
	fake_reset();
	fake_set_transition_duration(0);
	show(r.cut, r.s1);
	Run run;
	CHECK(run.start({{r.id_a, "Cam A", false}, {r.id_b, "=Cam \"B\", evil", false}}));
	run.fresh();
	fake_set_last_recording("/home/x/Videos/2026-12-24 09-15-02.mkv");
	sl::on_frontend_event(OBS_FRONTEND_EVENT_RECORDING_STARTED);
	sl::on_frontend_event(OBS_FRONTEND_EVENT_STREAMING_STARTED);
	auto l = run.fresh();
	CHECK_STR(str_field(last_of(l, "program_file"), "file"), "2026-12-24 09-15-02.mkv");
	CHECK(has(last_of(l, "on_air"), "\"recording\":true"));
	CHECK_EQ(count_of(l, "on_air"), 2u);
	sl::on_frontend_event(OBS_FRONTEND_EVENT_RECORDING_PAUSED); // only OBS's log
	sl::on_frontend_event(OBS_FRONTEND_EVENT_RECORDING_STOPPING);
	sl::on_frontend_event(OBS_FRONTEND_EVENT_RECORDING_STOPPED);
	l = run.fresh();
	CHECK_EQ(count_of(l, "on_air"), 1u);
	CHECK(has(last_of(l, "on_air"), "\"recording\":false"));
	CHECK(has(last_of(l, "on_air"), "\"streaming\":true"));

	const uint64_t t0 = os_gettime_ns();
	switchlog::File f;
	f.uuid = r.id_a;
	f.file = "Cam A.mp4";
	f.first_ns = t0 - 50000000;
	run.log->file_started(f);
	obs_transition_start(r.cut, OBS_TRANSITION_MODE_AUTO, 0, r.src(r.s2));
	sleep_ms(400);
	run.log->file_ended(r.id_a, "stopped", 20, 0);
	run.log->end(true);
	l = run.all();
	CHECK(!last_of(l, "file_started").empty());
	CHECK(!last_of(l, "file_ended").empty());
	CHECK_EQ(count_of(l, "end"), 1u);
	const std::string csv = read_all(run.dir + "/switch-segments.csv");
	CHECK(has(csv, "Cam A.mp4"));
	CHECK(has(csv, "'=Cam \"\"B\"\", evil") || has(csv, "\"'=Cam \"\"B\"\", evil\"")); // no formula, quotes doubled
	// the folder has the two files and no others of ours
	CHECK(os_file_exists((run.dir + "/switch-log.jsonl").c_str()));
	CHECK(os_file_exists((run.dir + "/switch-segments.csv").c_str()));
	run.log.reset();

	// a second recording in the same folder never overwrites
	Run again;
	again.dir = run.dir;
	sl::Params p;
	p.items = {{r.id_a, "Cam A", false}};
	p.folder = run.dir;
	again.log = sl::Log::begin(p);
	again.log->tick();
	again.log->end(true);
	CHECK(os_file_exists((run.dir + "/switch-log (2).jsonl").c_str()));
	CHECK(os_file_exists((run.dir + "/switch-segments (2).csv").c_str()));
	again.log.reset();
	fake_reset();
}

void test_failure_and_off()
{
	std::printf("-- a log that cannot be written, nothing items, nothing left connected\n");
	Rig &r = g_rig;
	fake_reset();
	show(r.cut, r.s1);
	CHECK(sl::Log::begin(sl::Params()) == nullptr); // nothing to log: nothing listens
	CHECK(!sl::stats().listening);

	Run run;
	CHECK(run.start({{r.id_a, "Cam A", false}}));
	run.log.reset(); // dropped without end(): nothing written, nothing left
	CHECK(!sl::stats().listening);
	CHECK_EQ(sl::stats().connections, 0u);

	// the folder does not exist: one line in OBS's log, the log stops, nothing else happens
	sl::Params p;
	p.items = {{r.id_a, "Cam A", false}};
	p.folder = "/nonexistent-ntj-dir/x";
	auto log = sl::Log::begin(p);
	CHECK(log != nullptr);
	log->tick();
	CHECK(!sl::stats().listening); // gave up listening
	obs_transition_start(r.cut, OBS_TRANSITION_MODE_AUTO, 0, r.src(r.s2));
	log->tick();
	log->end(true);
	log.reset();
	CHECK(!sl::stats().listening);

	// the session makes its folder after begin(): nothing is written until set_folder(), and a log that never gets one writes nothing
	{
		fake_reset();
		show(r.cut, r.s1);
		sl::Params q;
		q.items = {{r.id_a, "Cam A", false}};
		auto late = sl::Log::begin(q); // no folder
		obs_transition_start(r.cut, OBS_TRANSITION_MODE_AUTO, 0, r.src(r.s2));
		late->tick();
		CHECK(sl::stats().listening); // not a failure: it waits
		const std::string d = make_dir();
		late->set_folder(d);
		late->tick();
		CHECK(os_file_exists((d + "/switch-log.jsonl").c_str()));
		CHECK(has(read_all(d + "/switch-log.jsonl"), "\"event\":\"program\""));
		late->end(true);
		CHECK(os_file_exists((d + "/switch-segments.csv").c_str()));
		late.reset();
		auto never = sl::Log::begin(q);
		never->tick();
		never->end(true); // nothing is made in the working directory
		CHECK(!os_file_exists("switch-log.jsonl"));
		CHECK(!os_file_exists("switch-segments.csv"));
		never.reset();
	}

	// the disk is full at the end (really: /dev/shm of the container): the table is not there, no empty or cut one, and it is said
	{
		char tmpl[] = "/dev/shm/ntj-slog-XXXXXX";
		const std::string d = mkdtemp(tmpl);
		show(r.cut, r.s1);
		sl::Params q;
		q.items = {{r.id_a, "Cam A", false}};
		q.folder = d;
		auto full = sl::Log::begin(q);
		full->tick();
		CHECK(os_file_exists((d + "/switch-log.jsonl").c_str()));
		const std::string filling = d + "/filling";
		const int fd = ::open(filling.c_str(), O_WRONLY | O_CREAT, 0644);
		std::vector<char> block(65536, 'x');
		size_t size = block.size(), all = 0;
		while (size > 0 && all < (size_t)300 << 20) {
			const ssize_t n = ::write(fd, block.data(), size);
			if (n > 0)
				all += (size_t)n;
			else
				size /= 2;
		}
		::close(fd);
		CHECK_EQ(size, (size_t)0); // it is full
		log_handler_t before = nullptr;
		void *before_param = nullptr;
		base_get_log_handler(&before, &before_param);
		static std::string lines;
		static std::mutex lines_mx;
		base_set_log_handler([](int, const char *fmt, va_list args, void *) {
			char line[1024];
			std::vsnprintf(line, sizeof(line), fmt, args);
			std::lock_guard<std::mutex> lk(lines_mx);
			lines += std::string(line) + "\n";
		}, nullptr);
		full->end(true);
		base_set_log_handler(before, before_param);
		CHECK(has(lines, "the switching table") && has(lines, "cannot be written"));
		CHECK(!os_file_exists((d + "/switch-segments.csv").c_str()));
		full.reset();
		os_unlink(filling.c_str());
		os_unlink((d + "/switch-log.jsonl").c_str());
		os_rmdir(d.c_str());
	}

	// a second log starts while the first one still finishes: the first stops listening, the second has the signals
	Run one, two;
	CHECK(one.start({{r.id_a, "Cam A", false}}));
	CHECK(two.start({{r.id_a, "Cam A", false}}));
	obs_transition_start(r.cut, OBS_TRANSITION_MODE_AUTO, 0, r.src(r.s1));
	auto l2 = two.fresh();
	CHECK(!last_of(l2, "program").empty());
	one.log->end(true);
	CHECK(sl::stats().listening); // the first one's end does not take it from the second
	two.log->end(true);
	CHECK(!sl::stats().listening);
}

std::vector<std::string> cells(const std::string &line)
{
	std::vector<std::string> r;
	std::stringstream ss(line);
	std::string c;
	while (std::getline(ss, c, ','))
		r.push_back(c);
	return r;
}
// the rows of the table (no quoted cells in these tests): the cells of kind, name, state
std::vector<std::vector<std::string>> table_rows(const std::string &dir, const std::string &name, const std::string &state)
{
	std::vector<std::vector<std::string>> r;
	for (auto &l : read_lines(dir + "/switch-segments.csv")) {
		auto c = cells(l);
		if (c.size() >= 19 && c[1] == name && c[4] == state)
			r.push_back(c);
	}
	return r;
}
enum { kStartMs = 6, kEndMs = 7, kWentLive = 11, kSelectedBy = 14, kFromPreview = 15, kTransition = 16, kTransitionMs = 17 };

// Studio Mode with "duplicate scene" (OBS's default): the program is a copy of the scene, and the operator prepares the next
// look in the same scene. What he shows in the preview is not on air.
void test_same_scene_in_both()
{
	std::printf("-- Studio Mode on the scene that is on air: the copy is the program, the scene itself is the preview\n");
	Rig &r = g_rig;
	fake_reset();
	fake_set_transition_duration(0);
	run_tasks();
	obs_sceneitem_set_visible(r.s1_a, true);
	obs_sceneitem_set_visible(r.s1_b, false);
	show(r.cut, r.s1);
	Run run;
	CHECK(run.start({{r.id_a, "Cam A", false}, {r.id_b, "Cam B", false}}));
	run.fresh();

	// what OBSBasic::SetPreviewProgramMode(true) does
	const char *name = obs_source_get_name(r.src(r.s1));
	obs_scene_t *dup = obs_scene_duplicate(r.s1, name, OBS_SCENE_DUP_PRIVATE_REFS);
	fake_set_studio(true);
	fake_set_preview(r.src(r.s1));
	obs_transition_set(r.cut, obs_scene_get_source(dup));
	obs_scene_release(dup);
	sl::on_frontend_event(OBS_FRONTEND_EVENT_STUDIO_MODE_ENABLED);
	auto l = run.fresh();
	CHECK_EQ(count_of(l, "program"), 0u); // the same look
	CHECK_EQ(count_of(l, "preview"), 1u);

	obs_sceneitem_set_visible(r.s1_b, true); // only in the preview
	run_tasks();
	l = run.fresh();
	CHECK_EQ(count_of(l, "program"), 0u); // Cam B is NOT live
	CHECK(contains(visible_of(last_of(l, "preview")), r.id_b));
	sleep_ms(50);

	// the operator corrects the name of the scene while its copy, with the old name, is on air
	obs_source_set_name(r.src(r.s1), "Scene 1 renamed");
	obs_sceneitem_set_visible(r.s1_a, false);
	run_tasks();
	obs_sceneitem_set_visible(r.s1_a, true);
	run_tasks();
	l = run.fresh();
	CHECK_EQ(count_of(l, "program"), 0u);
	obs_source_set_name(r.src(r.s1), "Scene 1");

	// he takes it: the same scene, another copy, Cam B in it
	dup = obs_scene_duplicate(r.s1, "Scene 1", OBS_SCENE_DUP_PRIVATE_REFS);
	obs_transition_start(r.cut, OBS_TRANSITION_MODE_AUTO, 0, obs_scene_get_source(dup));
	obs_scene_release(dup);
	run_tasks();
	l = run.fresh();
	std::string p = last_of(l, "program");
	CHECK(contains(visible_of(p), r.id_b));
	CHECK_STR(str_field(p, "transition"), "Cut");
	CHECK_STR(str_field(p, "scene_uuid"), obs_source_get_uuid(r.src(r.s1)));

	// Studio Mode off: OBS puts the scene itself back, without a transition
	sleep_ms(50);
	obs_transition_set(r.cut, r.src(r.s1));
	fake_set_studio(false);
	sl::on_frontend_event(OBS_FRONTEND_EVENT_STUDIO_MODE_DISABLED);
	run.fresh();
	obs_sceneitem_set_visible(r.s1_b, false); // now this is on air
	run_tasks();
	l = run.fresh();
	CHECK_EQ(count_of(l, "program"), 1u);
	CHECK(!contains(visible_of(last_of(l, "program")), r.id_b));
	run.log->end(true);
	run.log.reset();

	auto sel = table_rows(run.dir, "Cam B", "preview");
	CHECK_EQ(sel.size(), 1u);
	if (!sel.empty()) {
		CHECK_STR(sel[0][kWentLive], "yes");
		CHECK_STR(sel[0][kSelectedBy], "operator");
	}
	auto live = table_rows(run.dir, "Cam B", "program");
	CHECK_EQ(live.size(), 1u);
	if (!live.empty()) {
		CHECK_STR(live[0][kFromPreview], "yes");
		CHECK_STR(live[0][kTransition], "Cut");
	}
	CHECK_EQ(table_rows(run.dir, "Cam A", "program").size(), 1u);
	fake_reset();
}

void test_transition_facts()
{
	std::printf("-- a quick transition of another length, a camera shown after it, the end of the log before the files are closed\n");
	Rig &r = g_rig;
	fake_reset();
	run_tasks();
	fake_set_transition_duration(300); // what OBS's window shows; the quick transition below takes 700 ms
	obs_sceneitem_set_visible(r.s1_b, false);
	show(r.fade, r.s2);
	sleep_ms(50);
	Run run;
	CHECK(run.start({{r.id_a, "Cam A", false}, {r.id_b, "Cam B", false}}));
	run.fresh();
	g_stop_ns = 0;
	const uint64_t taken = os_gettime_ns();
	obs_transition_start(r.fade, OBS_TRANSITION_MODE_AUTO, 700, r.src(r.s1));
	run_tasks();
	const double took_ms = (double)(wait_for_stop() - taken) / 1e6;
	sl::on_frontend_event(OBS_FRONTEND_EVENT_TRANSITION_STOPPED);
	auto l = run.fresh();
	CHECK_EQ(count_of(l, "transition_end"), 1u);
	obs_sceneitem_set_visible(r.s1_b, true);
	run_tasks();
	l = run.fresh();
	CHECK_EQ(count_of(l, "program"), 1u);
	CHECK_STR(str_field(last_of(l, "program"), "transition"), ""); // shown by hand, not by the fade before
	CHECK_EQ((int)num_field(last_of(l, "program"), "transition_ms"), 0);

	// a transition of a scene item runs at the same time as the program's: it is not a change of the program
	// One of its own, as OBS's window makes it. Never r.cut: that one still shows Scene 1 after an earlier test, an item of Scene 1
	// that holds it closes a circle, and OBS then locks the transition a second time on the same thread and waits for ever.
	obs_source_t *own = obs_source_create_private("cut_transition", "Hide", nullptr);
	CHECK(own != nullptr);
	obs_sceneitem_set_transition(r.s1_b, false, own);
	obs_sceneitem_set_visible(r.s1_b, false);
	run_tasks();
	l = run.fresh();
	CHECK_EQ(count_of(l, "program"), 1u);
	CHECK_STR(str_field(last_of(l, "program"), "scene"), "Scene 1");
	obs_sceneitem_set_transition(r.s1_b, false, nullptr);
	obs_source_release(own);

	// the stop: the log stops listening, the files take a while to close, and OBS cuts to another scene in the meantime
	const uint64_t stop = os_gettime_ns();
	run.log->stop_listening();
	sleep_ms(400);
	obs_transition_set(r.fade, r.src(r.s2));
	run.log->end(true);
	run.log.reset();
	auto live = table_rows(run.dir, "Cam A", "program");
	CHECK_EQ(live.size(), 1u);
	if (!live.empty()) {
		const double ms = std::atof(live[0][kTransitionMs].c_str());
		CHECK(ms >= 650 && std::abs(ms - took_ms) <= 20); // measured, not the 300 of the window
		const double end = std::atof(live[0][kEndMs].c_str()), asked = (double)(stop - run.b0) / 1e6;
		CHECK(end >= asked - 5 && end <= asked + 50); // no label for what nobody watched
	}
	fake_reset();
}

// OBS removes an item with the locks of its scene held, and sends the signal inside. The renderer locks the outer scene first
// and then the inner one. A log that walked the scenes inside the signal would lock up OBS here.
void test_no_lock_up()
{
	std::printf("-- items added and removed in a nested scene while it is drawn\n");
	Rig &r = g_rig;
	fake_reset();
	run_tasks();
	obs_sceneitem_set_visible(r.n_s2, true);
	show(r.cut, r.nested);
	Run run;
	CHECK(run.start({{r.id_a, "Cam A", false}, {r.id_b, "Cam B", false}, {r.id_s2, "Scene 2", true}}));
	std::atomic<bool> done{false};
	std::atomic<int> rounds{0};
	std::thread watchdog([&] {
		int last = -1, still = 0;
		while (!done) {
			sleep_ms(100);
			still = rounds == last ? still + 1 : 0;
			last = rounds;
			if (still > 100) {
				std::printf("FAIL: OBS is locked up after %d rounds (user interface thread against the renderer)\n", rounds.load());
				std::fflush(stdout);
				_exit(1);
			}
		}
	});
	std::thread drawer([&] { // the renderer's order of locks, more often than 30 times a second
		auto inner = [](obs_scene_t *, obs_sceneitem_t *item, void *) {
			obs_scene_t *s = obs_scene_from_source(obs_sceneitem_get_source(item));
			if (s)
				obs_scene_enum_items(s, [](obs_scene_t *, obs_sceneitem_t *, void *) { return true; }, nullptr);
			return true;
		};
		while (!done)
			obs_scene_enum_items(r.nested, inner, nullptr);
	});
	for (; rounds < 3000; rounds++) {
		obs_sceneitem_t *item = obs_scene_add(r.s2, r.cam_c);
		obs_sceneitem_remove(item);
		if (rounds % 100 == 0)
			run_tasks();
	}
	done = true;
	drawer.join();
	watchdog.join();
	run_tasks();
	CHECK_EQ(rounds.load(), 3000);
	run.log->end(true);
	run.log.reset();
	CHECK(!sl::stats().listening);
	obs_sceneitem_set_visible(r.n_s2, false);
	fake_reset();
}

// What it costs. Printed; the limits are far above what it should cost, so that a slow machine does not fail it.
void test_cost()
{
	std::printf("-- cost\n");
	Rig &r = g_rig;
	fake_reset();
	fake_set_transition_duration(0);
	// a busy scene: 60 sources in 6 nested scenes
	std::vector<obs_scene_t *> keep;
	obs_scene_t *big = new_scene("Big");
	for (int k = 0; k < 6; k++) {
		obs_scene_t *sub = new_scene(("Sub " + std::to_string(k)).c_str());
		for (int i = 0; i < 10; i++)
			obs_scene_add(sub, i % 3 == 0 ? r.cam_a : r.cam_b);
		obs_scene_add(big, obs_scene_get_source(sub));
		keep.push_back(sub);
	}
	show(r.cut, big);
	// the cost of one transition's start: the walk of the scene that goes on air, with no log, with the log, with no log
	auto start_cost = [&]() {
		std::vector<double> us;
		for (int i = 0; i < 40; i++) {
			obs_scene_t *to = i % 2 ? big : r.s1;
			const uint64_t a = os_gettime_ns();
			obs_transition_start(r.cut, OBS_TRANSITION_MODE_AUTO, 0, obs_scene_get_source(to));
			const uint64_t b = os_gettime_ns();
			us.push_back((double)(b - a) / 1000.0);
			sleep_ms(40);
		}
		std::sort(us.begin(), us.end());
		return us;
	};
	std::vector<double> us_off = start_cost();
	Run run;
	CHECK(run.start({{r.id_a, "Cam A", false}, {r.id_b, "Cam B", false}}));
	run.fresh();
	const uint64_t call0 = sl::stats().call_ns;
	std::vector<double> us = start_cost();
	const double call_us = (double)(sl::stats().call_ns - call0) / 1000.0 / 40.0; // start and stop
	run.fresh();
	// the walker alone: the big scene is selected, not on air (the renderer keeps a scene that it draws locked, and a walk waits)
	obs_transition_start(r.cut, OBS_TRANSITION_MODE_AUTO, 0, r.src(r.s1));
	fake_set_studio(true);
	sl::on_frontend_event(OBS_FRONTEND_EVENT_STUDIO_MODE_ENABLED);
	run.fresh();
	const sl::Stats st0 = sl::stats();
	double event_us = 0;
	for (int i = 0; i < 40; i++) {
		fake_set_preview(i % 2 ? obs_scene_get_source(big) : r.src(r.s2));
		const uint64_t a = os_gettime_ns();
		sl::on_frontend_event(OBS_FRONTEND_EVENT_PREVIEW_SCENE_CHANGED);
		event_us += (double)(os_gettime_ns() - a) / 1000.0 / 40.0;
		run_tasks();
	}
	auto selections = run.fresh();
	CHECK_EQ(count_of(selections, "preview"), 40u);
	const sl::Stats st1 = sl::stats();
	const double walk_us = (double)(st1.work_ns - st0.work_ns) / 1000.0 / 40.0;
	// selected faster than anybody walks: every selection is in the log
	for (int i = 0; i < 100; i++) {
		fake_set_preview(i % 2 ? r.src(r.s2) : r.src(r.nested));
		sl::on_frontend_event(OBS_FRONTEND_EVENT_PREVIEW_SCENE_CHANGED);
	}
	selections = run.fresh();
	CHECK_EQ(count_of(selections, "preview"), 100u);
	run.log->end(true);
	run.log.reset();
	fake_reset();
	std::vector<double> us_off2 = start_cost();
	auto slow = [](const std::vector<double> &v) { return (int)std::count_if(v.begin(), v.end(), [](double x) { return x > 5000; }); };
	std::printf("   40 cuts: obs_transition_start waited for the renderer (over 5 ms, OBS's own locks) %d times before the log, %d with "
		    "it, %d after it\n",
		    slow(us_off), slow(us), slow(us_off2));
	std::printf("   obs_transition_start (cut, 60 sources in 7 scenes): median %.0f us before the log, %.0f us with it, %.0f us "
		    "after it (OBS's own work); inside the log's signals: %.1f us a cut\n   a selection: %.1f us on the user interface thread, %.0f us of walking on the destroy thread "
		    "(%llu walks for 40 selections)\n",
		    us_off[us_off.size() / 2], us[us.size() / 2], us_off2[us_off2.size() / 2], call_us, event_us, walk_us,
		    (unsigned long long)(st1.walks - st0.walks));
	CHECK(walk_us < 5000);
	CHECK(event_us < 1000);
	CHECK(call_us < 1000);
	run.start({{r.id_a, "Cam A", false}, {r.id_b, "Cam B", false}});

	// the cost of a signal that only notes the change (what a script pays for each flip), against no log at all
	obs_sceneitem_t *item = r.s1_a;
	obs_transition_start(r.cut, OBS_TRANSITION_MODE_AUTO, 0, r.src(r.s1));
	run.fresh();
	const int N = 20000;
	uint64_t a = os_gettime_ns();
	for (int i = 0; i < N; i++)
		obs_sceneitem_set_visible(item, i % 2 == 0);
	const double on_ns = (double)(os_gettime_ns() - a) / N;
	run.fresh();
	run.log->end(true);
	run.log.reset();
	a = os_gettime_ns();
	for (int i = 0; i < N; i++)
		obs_sceneitem_set_visible(item, i % 2 == 0);
	const double off_ns = (double)(os_gettime_ns() - a) / N;
	std::printf("   obs_sceneitem_set_visible: %.0f ns with the log, %.0f ns without (%.0f ns for the log)\n", on_ns, off_ns,
		    on_ns - off_ns);
	CHECK(on_ns - off_ns < 20000);

	// a recording that begins and ends leaves no signal behind
	CHECK(!sl::stats().listening);
	for (auto s : keep)
		obs_scene_release(s);
	obs_scene_release(big);
	obs_sceneitem_set_visible(item, true);
}

} // namespace

namespace {
void on_crash(int)
{
	void *frames[40];
	const int n = backtrace(frames, 40);
	backtrace_symbols_fd(frames, n, 2);
	_exit(139);
}
} // namespace

int main(int argc, char **argv)
{
	std::setvbuf(stdout, nullptr, _IOLBF, 0);
	std::signal(SIGSEGV, on_crash);
	std::signal(SIGABRT, on_crash);
	std::string err = bench::start_obs(640, 360, 30);
	if (!err.empty()) {
		std::printf("cannot start OBS: %s\n", err.c_str());
		return 2;
	}
	const char *plugins = argc > 2 ? argv[1] : "/usr/lib/x86_64-linux-gnu/obs-plugins";
	const char *data = argc > 2 ? argv[2] : "/usr/share/obs/obs-plugins";
	err = bench::load_plugin((std::string(plugins) + "/obs-transitions.so").c_str(), (std::string(data) + "/obs-transitions").c_str());
	if (!err.empty()) {
		std::printf("cannot load the transitions of OBS: %s\n", err.c_str());
		bench::stop_obs();
		return 2;
	}
	sl::init();
	signal_handler_connect(obs_get_signal_handler(), "source_transition_stop", sig_stop, nullptr);
	obs_set_ui_task_handler(ui_handler);
	build_rig();
	const char *only = std::getenv("SLOG_TEST_ONLY"); // for finding a failing test: the numbers 1-9, as in the list below
	auto want = [&](char n) { return !only || std::strchr(only, n); };
	if (want('1'))
		test_program_and_visibility();
	if (want('2'))
		test_studio_mode();
	if (want('3'))
		test_black_and_t_bar();
	if (want('4'))
		test_outputs_and_files();
	if (want('5'))
		test_failure_and_off();
	if (want('6'))
		test_cost();
	if (want('7'))
		test_same_scene_in_both();
	if (want('8'))
		test_transition_facts();
	if (want('9'))
		test_no_lock_up();
	std::printf("\n%d checks passed, %d failed\n", check::passes(), check::failures());
	std::fflush(stdout);
	std::fflush(stderr);
	_exit(check::failures() ? 1 : 0); // OBS is not shut down: see the note at build_rig()
}
