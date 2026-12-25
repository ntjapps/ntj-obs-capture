// The part of the switching log that listens to OBS. See switch_log_obs.hpp for the budget and docs/switch-log.md for what
// the files hold. Written from OBS's API and its sources (frontend/widgets/OBSBasic_Transitions.cpp, libobs/obs-scene.c and
// obs-source-transition.c); nothing is taken from other plugins.
//
// How OBS tells what is on air, and how exact it is (OBS 32 and 33):
//
//  - There is no frontend event at the start of a transition. OBS_FRONTEND_EVENT_SCENE_CHANGED and ..._TRANSITION_STOPPED
//    come when it has ended (SCENE_CHANGED comes at once for a forced change such as a load). The start is the libobs
//    signal "source_transition_start" on the global handler: obs_transition_start() sends it, on the thread that started
//    the transition (OBS's user interface thread for the menu, hotkeys, the T-bar, quick transitions and the websocket, which
//    all go through OBSBasic::TransitionToScene), after the target is set as source B of the transition and in the same
//    call that stores the transition's own start time. The signal reaches us at most a few microseconds after
//    obs_transition_start() set transition_start_time, so the time we take is that start time. The first picture of OBS's
//    program that can show the change is the first frame that OBS renders after this moment (a cut shows the whole new scene
//    in it, a fade starts with 0 percent of it): at most one frame of OBS's video (16.7 ms at 60, 33 ms at 30 fps) after
//    the time in the log. A picture number computed from it is therefore right to within one picture of the ISO file.
//  - NOTHING IS WALKED OR READ FROM OBS INSIDE A SIGNAL. libobs holds the mutex of a signal while it calls us, and some
//    signals come with the locks of a scene held as well ("item_remove" from obs_sceneitem_remove, the transitions of the
//    items of a group). OBS's renderer holds channel 0 and the outer scene while it locks the inner one, so a walk (outer,
//    then inner) or obs_get_output_source() from inside a signal can lock up OBS for good. A signal notes what happened with
//    its time, takes one short lock of our own, and posts one task.
//  - A WALK CAN WAIT FOR THE RENDERER, which keeps a scene locked while it draws it. So OBS's user interface does not walk
//    either: its events are noted like the signals, and the work is done on OBS's destroy thread (an existing thread that runs
//    small jobs; see State::post) or by the session's thread, whichever comes first. Everything is noted with its own time and
//    taken up in that order, so a selection that lasted a moment is in the log also when the work is done late.
//  - The destination is source B of the transition on channel 0. In Studio Mode with "duplicate scene" it is a private copy
//    of the scene that has the name of the scene: canon() maps it back to the real scene. The copy is what is on air: an
//    item that the operator shows in the real scene (the preview) is not in the program. So the program is told from the
//    object on channel 0, never from the name or the uuid of the scene: when Studio Mode is switched, OBS swaps the scene
//    for its copy (or back) without any transition. A fade to black has no destination: the program is "(black)".
//  - The global signal is also sent for the transitions of other canvases (a vertical canvas), of scene items and by other
//    plugins. Only the transition that sits on channel 0 of the main canvas counts. OBS puts a quick transition or the
//    transition of a scene there before it starts it, and takes it away in an event that it queues after its end, so the
//    task that we post at the start still finds it there.
//  - The T-bar starts the transition (manual mode) at its first move. If the bar goes back to the top, or a transition is cut
//    short by another one, libobs sends "source_transition_stop" before it resets the sources, so the truth can only be read
//    afterwards: the stop is noted (time exact), and the truth is read from channel 0 after a task has gone through the event
//    loop of OBS's user interface, so after the call that sent the signal has returned. A transition that ends by itself is told from the same signal, on OBS's
//    video or audio thread.
//  - Which recorded items are visible: our own walk of the scene (nested scenes, groups, hidden items, disabled sources, and
//    composite sources). obs_source_active() and showing are not used: they are also true when our own recording, a canvas
//    of another plugin, a multiview or a projector shows the source.
//  - Changes of what is visible: the signals item_visible, item_add, item_remove and enable of the scenes that the walk
//    visited and of the recorded sources in them. They are connected only while the log runs. A signal only notes the time;
//    the walk is made once for all changes that came since, and the log gets the time of the last change. A script that
//    flips items many times a second costs one walk at a time, and what changes meanwhile is one more.
#include "switch_log_obs.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include <obs-frontend-api.h>
#include <obs.h>
#include <util/bmem.h>
#include <util/platform.h>

#include "safe_file.hpp"

#define LOG(level, fmt, ...) blog(level, "[ntj-obs-capture] " fmt, ##__VA_ARGS__)

namespace ntjc {
namespace switchlog_obs {

namespace {

constexpr int kMaxDepth = 12;
constexpr size_t kMaxNodes = 4000; // scene items and sources of one walk
const char *const kBlackId = "black";
const char *const kBlackName = "(black)";

std::thread::id g_ui_thread; // written once at load, before any other thread can look

bool on_ui_thread()
{
	return std::this_thread::get_id() == g_ui_thread;
}

struct Router;
void on_transition_start(void *, calldata_t *);
void on_transition_stop(void *, calldata_t *);
void on_scene_signal(void *, calldata_t *);
void ui_task(void *);
void work_task(void *);
constexpr size_t kMaxSigs = 1024; // things noted and not yet taken up (a script that starts transitions without end)

} // namespace

struct TrackedWeak {
	obs_weak_source_t *w = nullptr;
	bool scene = false;
};

// One side of the picture: the program, or the preview of Studio Mode.
struct SideState {
	obs_weak_source_t *target = nullptr; // an owned reference; null with `set` = black (program) or nothing (preview)
	bool set = false;                    // a target has been decided
	bool dirty = false;                  // something in it was shown or hidden: it has to be walked again
	uint64_t ns = 0;                     // ... at this time
	std::vector<TrackedWeak> tracked; // owned references to what is connected for this side
};

// What a signal or an event told, with its time. Taken up in this order by State::step().
struct Sig {
	enum Kind { TransitionStart, TransitionStop, Preview, Studio, OnAir, ProgramFile } kind = TransitionStart;
	uint64_t ns = 0;
	obs_source_t *tr = nullptr;           // of a transition: only ever compared
	obs_weak_source_t *tr_weak = nullptr; // of a start (an owned reference)
	obs_weak_source_t *scene = nullptr;   // an owned reference: where a transition goes (none = black), or what is selected
	std::string name;                     // of the transition, or the program file
	uint32_t ms = 0;
	bool a = false, b = false; // Studio Mode on; streaming, recording

	void release()
	{
		if (tr_weak)
			obs_weak_source_release(tr_weak);
		if (scene)
			obs_weak_source_release(scene);
		tr_weak = scene = nullptr;
	}
};

struct State {
	State(switchlog::Start start, const Params &params) : rec(std::move(start))
	{
		for (const switchlog::Item &i : params.items)
			ids.insert(i.uuid);
		streaming = params.streaming;
		recording = params.recording;
	}
	~State();

	switchlog::Recorder rec;
	std::unordered_set<std::string> ids; // uuids of the recorded items

	std::atomic<bool> stopped{false}, walking{false}, cleaned{false};
	std::atomic<uint64_t> seq{0}, walked{0};
	std::atomic<bool> verify_pending{false}; // read channel 0
	std::atomic<uint64_t> verify_ns{0};
	std::atomic<bool> late_verify{false}; // the same, once a task has gone through the event loop of OBS's user interface
	std::atomic<uint64_t> late_verify_ns{0};
	std::atomic<obs_source_t *> main_tr{nullptr}; // the transition of channel 0, only ever compared
	std::atomic<bool> queued{false}, ui_sync_pending{false};

	std::mutex mx; // never held while OBS or the log is called
	bool closed = false; // cleaned up: takes no more references
	SideState prog, prev;
	std::vector<Sig> sigs;             // in the order in which they came
	obs_source_t *recent[8] = {};      // the transitions that started last (only compared): their stop is of interest
	size_t recent_at = 0;
	struct Entry {
		int refs = 0;
		bool scene = false;
	};
	std::unordered_map<obs_weak_source_t *, Entry> conn; // what is connected, by its weak reference
	bool streaming = false, recording = false;
	std::string last_program_file;
	uint64_t end_ns = 0;

	// ---- from the signals (any thread)
	void on_transition_start(uint64_t ns, obs_source_t *tr);
	void on_transition_stop(uint64_t ns, obs_source_t *tr);
	void mark_visibility(uint64_t ns);
	bool note(Sig &&g); // takes its references
	void post();
	void run_work(); // on OBS's destroy thread
	// ---- from the frontend (OBS's user interface thread)
	void on_event(int event, uint64_t ns);
	void ui_sync(uint64_t ns);
	void sync_preview(uint64_t ns);
	void report_program_file(uint64_t ns);
	void run_ui_work();
	void request_verify(uint64_t ns)
	{
		verify_ns.store(ns);
		verify_pending.store(true);
	}
	// ---- the walker: one thread at a time, no lock held while OBS is called
	void flush();
	void step(uint64_t target_seq);
	std::string canon(obs_source_t *s);
	std::unordered_map<std::string, std::string> alias; // uuid of a private copy -> of the real one (only the walker uses it)
	switchlog::Look walk(obs_source_t *root, std::vector<TrackedWeak> &weaks);
	void emit_program(uint64_t ns, obs_weak_source_t *w, const std::string &trans, uint32_t ms);
	void emit_preview(uint64_t ns, obs_weak_source_t *w);
	void update_tracking(SideState &side, std::vector<TrackedWeak> &now);
	void set_target(SideState &side, obs_weak_source_t *w);
	obs_weak_source_t *target_of(SideState &side); // a new reference
	// ---- end
	void stop_listening();
	void try_cleanup();
	void cleanup();
};

namespace {

// ---- the helpers that read OBS

} // namespace

// The uuid that a source counts under. The program of Studio Mode can be a private copy of a scene (or, when OBS is set to
// edit the program, of its sources); it has the name and the kind of the real one, which is the public source of that name.
// Once found it is remembered: the operator can rename the scene while its copy, with the old name, is on air.
std::string State::canon(obs_source_t *s)
{
	const char *u = obs_source_get_uuid(s);
	std::string r = u ? u : "";
	if (!obs_obj_is_private(s))
		return r;
	auto known = alias.find(r);
	if (known != alias.end())
		return known->second;
	const char *name = obs_source_get_name(s);
	if (!name || !*name)
		return r;
	obs_source_t *pub = obs_get_source_by_name(name);
	if (pub) {
		const char *id = obs_source_get_id(s), *pid = obs_source_get_id(pub);
		if (pub != s && !obs_obj_is_private(pub) && id && pid && std::strcmp(id, pid) == 0) {
			const char *pu = obs_source_get_uuid(pub);
			if (pu) {
				if (alias.size() >= 1000) // every transition of Studio Mode makes a new copy
					alias.clear();
				alias.emplace(r, pu);
				r = pu;
			}
		}
		obs_source_release(pub);
	}
	return r;
}

namespace {

obs_weak_source_t *weak_of(obs_source_t *s)
{
	return s ? obs_source_get_weak_source(s) : nullptr;
}

// What is on air now according to channel 0: the destination of the transition (the old scene when it is not moving).
struct Truth {
	bool known = false;
	obs_weak_source_t *weak = nullptr; // null with `known` = black
};

Truth channel0()
{
	Truth t;
	obs_source_t *c0 = obs_get_output_source(0);
	if (!c0)
		return t;
	obs_source_t *act = obs_source_get_type(c0) == OBS_SOURCE_TYPE_TRANSITION ? obs_transition_get_active_source(c0)
										   : obs_source_get_ref(c0);
	obs_source_release(c0);
	t.known = true;
	t.weak = weak_of(act);
	obs_source_release(act);
	return t;
}

// ---- the walk

struct Walk {
	State *st;
	std::unordered_set<obs_source_t *> seen;
	std::vector<std::string> visible;
	std::vector<TrackedWeak> weaks;
	size_t nodes = 0;
	int depth = 0;

	void add_weak(obs_source_t *s, bool scene)
	{
		obs_weak_source_t *w = weak_of(s);
		if (!w)
			return;
		for (const TrackedWeak &o : weaks) {
			if (o.w == w) { // the same source again: the weak object is the same, only the count went up
				obs_weak_source_release(w);
				return;
			}
		}
		weaks.push_back({w, scene});
	}

	static bool item_cb(obs_scene_t *, obs_sceneitem_t *item, void *p)
	{
		Walk *w = (Walk *)p;
		if (!obs_sceneitem_visible(item))
			return true;
		obs_source_t *s = obs_sceneitem_get_source(item);
		if (s)
			w->visit(s, true);
		return true;
	}

	static void child_cb(obs_source_t *, obs_source_t *child, void *p)
	{
		// Only a public source can be ticked; the private child of a wrapper (Bildfunk Phone) is the wrapper's own business.
		if (child && !obs_obj_is_private(child))
			((Walk *)p)->visit(child, true);
	}

	void visit(obs_source_t *s, bool check_enabled)
	{
		if (depth > kMaxDepth || nodes >= kMaxNodes)
			return;
		nodes++;
		if (!seen.insert(s).second)
			return;
		const bool enabled = !check_enabled || obs_source_enabled(s);
		obs_scene_t *sc = obs_scene_from_source(s);
		if (!sc)
			sc = obs_group_from_source(s);
		const std::string id = st->canon(s);
		const bool recorded = st->ids.count(id) > 0;
		if (sc) {
			add_weak(s, true); // a scene or group is always followed: an item may appear in it
			if (!enabled)
				return;
			if (recorded)
				visible.push_back(id);
			depth++;
			obs_scene_enum_items(sc, item_cb, this);
			depth--;
			return;
		}
		if (recorded)
			add_weak(s, false); // follow its "enable"
		if (!enabled)
			return;
		if (recorded)
			visible.push_back(id);
		if (obs_source_get_output_flags(s) & OBS_SOURCE_COMPOSITE) {
			depth++;
			obs_source_enum_active_sources(s, child_cb, this);
			depth--;
		}
	}
};

std::atomic<uint64_t> g_walks{0};
std::atomic<uint64_t> g_work_ns{0}; // time spent in the walker, for the tests
std::atomic<uint64_t> g_call_ns{0}; // time spent inside the signals and events, on the threads of OBS that called, for the tests
void add_call(uint64_t since)
{
	g_call_ns.fetch_add(os_gettime_ns() - since, std::memory_order_relaxed);
}

} // namespace

switchlog::Look State::walk(obs_source_t *root, std::vector<TrackedWeak> &weaks)
{
	g_walks.fetch_add(1, std::memory_order_relaxed);
	Walk w;
	w.st = this;
	w.visit(root, false);
	switchlog::Look look;
	look.scene_uuid = canon(root);
	look.scene_name = obs_source_get_name(root) ? obs_source_get_name(root) : "";
	look.visible = std::move(w.visible);
	weaks = std::move(w.weaks);
	return look;
}

namespace {

switchlog::Look black_look()
{
	switchlog::Look l;
	l.scene_uuid = kBlackId;
	l.scene_name = kBlackName;
	return l;
}

// ---- connections to scenes (only while a log runs). `tag` is the State, only ever compared: with it the connections of a log
// that still finishes are not those of the next one, which may follow the same scene.

void connect_one(obs_weak_source_t *w, bool scene, void *tag)
{
	obs_source_t *s = obs_weak_source_get_source(w);
	if (!s)
		return;
	signal_handler_t *h = obs_source_get_signal_handler(s);
	if (scene) {
		signal_handler_connect(h, "item_visible", on_scene_signal, tag);
		signal_handler_connect(h, "item_add", on_scene_signal, tag);
		signal_handler_connect(h, "item_remove", on_scene_signal, tag);
	}
	signal_handler_connect(h, "enable", on_scene_signal, tag);
	obs_source_release(s);
}

void disconnect_one(obs_weak_source_t *w, bool scene, void *tag)
{
	obs_source_t *s = obs_weak_source_get_source(w);
	if (!s)
		return; // the source is gone, and its handler with it
	signal_handler_t *h = obs_source_get_signal_handler(s);
	if (scene) {
		signal_handler_disconnect(h, "item_visible", on_scene_signal, tag);
		signal_handler_disconnect(h, "item_add", on_scene_signal, tag);
		signal_handler_disconnect(h, "item_remove", on_scene_signal, tag);
	}
	signal_handler_disconnect(h, "enable", on_scene_signal, tag);
	obs_source_release(s);
}

// ---- the router: the signals of libobs reach the log that runs now (there is at most one that listens)

std::atomic<bool> g_any{false}; // a log listens: lets an event return before it takes any lock

struct Router {
	std::mutex mx;
	std::shared_ptr<State> cur;
	std::shared_ptr<State> current()
	{
		std::lock_guard<std::mutex> lk(mx);
		return cur;
	}
} g_router;

void connect_globals(void *tag)
{
	signal_handler_t *h = obs_get_signal_handler();
	signal_handler_connect(h, "source_transition_start", on_transition_start, tag);
	signal_handler_connect(h, "source_transition_stop", on_transition_stop, tag);
}

void disconnect_globals(void *tag)
{
	signal_handler_t *h = obs_get_signal_handler();
	signal_handler_disconnect(h, "source_transition_start", on_transition_start, tag);
	signal_handler_disconnect(h, "source_transition_stop", on_transition_stop, tag);
}

// Called with no lock of ours held: libobs holds the mutex of a signal while it runs the callbacks, and a callback takes
// the router's.
void router_install(const std::shared_ptr<State> &st)
{
	std::shared_ptr<State> old;
	{
		std::lock_guard<std::mutex> lk(g_router.mx);
		old = g_router.cur;
		g_router.cur = st;
		g_any.store(true);
	}
	if (old)
		old->stop_listening();
	connect_globals(st.get());
	if (st->stopped) // stopped by another thread in between: nothing may stay connected
		disconnect_globals(st.get());
}

void router_clear(State *st)
{
	{
		std::lock_guard<std::mutex> lk(g_router.mx);
		if (g_router.cur.get() == st) {
			g_router.cur.reset();
			g_any.store(false);
		}
	}
	disconnect_globals(st);
}

void on_transition_start(void *tag, calldata_t *cd)
{
	const uint64_t ns = os_gettime_ns(); // as early as possible
	obs_source_t *tr = nullptr;
	calldata_get_ptr(cd, "source", &tr);
	std::shared_ptr<State> st = g_router.current();
	if (st && st.get() == tag)
		st->on_transition_start(ns, tr);
	add_call(ns);
}

void on_transition_stop(void *tag, calldata_t *cd)
{
	const uint64_t ns = os_gettime_ns();
	obs_source_t *tr = nullptr;
	calldata_get_ptr(cd, "source", &tr);
	std::shared_ptr<State> st = g_router.current();
	if (st && st.get() == tag)
		st->on_transition_stop(ns, tr);
	add_call(ns);
}

void on_scene_signal(void *tag, calldata_t *)
{
	const uint64_t ns = os_gettime_ns();
	std::shared_ptr<State> st = g_router.current();
	if (st && st.get() == tag) {
		st->mark_visibility(ns);
		// The walk runs at once on another thread (one task for any number of changes until it runs), and not at the session's next
		// tick: a camera that is shown for a quarter of a second and hidden again must be in the log.
		st->post();
	}
	add_call(ns);
}

void ui_task(void *)
{
	run_pending_ui_work();
}

// On OBS's destroy thread (see State::post).
void work_task(void *)
{
	if (std::shared_ptr<State> st = g_router.current())
		st->run_work();
}

std::string utc_now()
{
	const int64_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
	const time_t sec = (time_t)(ms / 1000);
	tm t = {};
#ifdef _WIN32
	gmtime_s(&t, &sec);
#else
	gmtime_r(&sec, &t);
#endif
	char b[96];
	std::snprintf(b, sizeof(b), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour,
		      t.tm_min, t.tm_sec, (int)(ms % 1000));
	return b;
}

std::string base_name(const std::string &path)
{
	const size_t cut = path.find_last_of("/\\");
	return cut == std::string::npos ? path : path.substr(cut + 1);
}

} // namespace

// ============================================================================================================ State

State::~State()
{
	if (!cleaned.exchange(true))
		cleanup();
}

// Only the walker calls it.
void State::set_target(SideState &side, obs_weak_source_t *w)
{
	if (w)
		obs_weak_source_addref(w);
	obs_weak_source_t *old;
	{
		std::lock_guard<std::mutex> lk(mx);
		old = side.target;
		side.target = w;
		side.set = true;
	}
	if (old)
		obs_weak_source_release(old);
}

obs_weak_source_t *State::target_of(SideState &side)
{
	std::lock_guard<std::mutex> lk(mx);
	if (side.target)
		obs_weak_source_addref(side.target);
	return side.target;
}

bool State::note(Sig &&g)
{
	bool taken = false;
	{
		std::lock_guard<std::mutex> lk(mx);
		if (!closed && sigs.size() < kMaxSigs) {
			sigs.push_back(std::move(g));
			seq.fetch_add(1);
			taken = true;
		}
	}
	if (!taken) {
		g.release();
		request_verify(g.ns); // too many at once: the next look at channel 0 says what is on air
	}
	return taken;
}

// Has the walker called soon, on a thread that nobody waits for: OBS's destroy thread, an existing thread that runs small jobs
// in order. Never a task for OBS's user interface (OBS_TASK_UI) from here: OBS runs such a task at once when it is asked for
// on that thread (Qt::AutoConnection), which would be inside the signal that we are called from, with the locks of a scene
// held, and before libobs has finished what the signal tells.
void State::post()
{
	if (!stopped.load(std::memory_order_relaxed) && !queued.exchange(true))
		obs_queue_task(OBS_TASK_DESTROY, work_task, nullptr, false);
}

void State::run_work()
{
	queued.store(false);
	if (late_verify.load() || ui_sync_pending.load())
		obs_queue_task(OBS_TASK_UI, ui_task, nullptr, false); // from this thread it goes into the event queue
	flush();
}

void State::mark_visibility(uint64_t ns)
{
	if (stopped.load(std::memory_order_relaxed))
		return;
	std::lock_guard<std::mutex> lk(mx);
	for (SideState *s : {&prog, &prev}) {
		if (!s->set || !s->target)
			continue;
		if (!s->dirty) {
			s->dirty = true;
			s->ns = ns;
		} else {
			s->ns = std::max(s->ns, ns); // the state that the walk will see began with the last change
		}
	}
	seq.fetch_add(1);
}

// Inside the signal: only what belongs to the transition itself is read (its name, its target: no lock that the renderer
// holds). Whether it is the one on channel 0 is found out later, by step().
void State::on_transition_start(uint64_t ns, obs_source_t *tr)
{
	if (stopped || !tr)
		return;
	Sig g;
	g.kind = Sig::TransitionStart;
	g.ns = ns;
	g.tr = tr;
	g.tr_weak = obs_source_get_weak_source(tr);
	obs_source_t *b = obs_transition_get_source(tr, OBS_TRANSITION_SOURCE_B);
	g.scene = weak_of(b); // null: fade to black
	obs_source_release(b);
	const char *name = obs_source_get_name(tr);
	const char *id = obs_source_get_id(tr);
	g.name = name && *name ? name : id ? id : "";
	// The length is the one that OBS shows (its user interface is read on its own thread only). A cut is 0. A quick
	// transition, the transition of a scene and a stinger can differ: the table has the length that was measured.
	if (!(id && std::strcmp(id, "cut_transition") == 0) && on_ui_thread()) {
		const int d = obs_frontend_get_transition_duration();
		g.ms = d > 0 ? (uint32_t)d : 0;
	}
	{
		std::lock_guard<std::mutex> lk(mx);
		recent[recent_at++ % 8] = tr;
	}
	note(std::move(g));
	post();
}

void State::on_transition_stop(uint64_t ns, obs_source_t *tr)
{
	// OBS's video or audio thread may be here: one short lock of our own (nobody calls OBS or writes with it), no wait.
	if (stopped.load(std::memory_order_relaxed) || !tr)
		return;
	if (tr != main_tr.load()) {
		std::lock_guard<std::mutex> lk(mx);
		if (std::find(std::begin(recent), std::end(recent), tr) == std::end(recent))
			return; // the transition of another canvas or plugin
	}
	Sig g;
	g.kind = Sig::TransitionStop;
	g.ns = ns;
	g.tr = tr;
	note(std::move(g)); // the next event or tick takes it up
	// A stop that is sent before the transition reached its end (the T-bar went back, or another transition cut this one
	// short) comes before libobs has reset the sources: what is on air can only be read when that call has returned.
	if (obs_transition_get_time(tr) < 1.0f) {
		late_verify_ns.store(ns);
		late_verify.store(true);
		post();
	}
}

void State::on_event(int event, uint64_t ns)
{
	switch (event) {
	case OBS_FRONTEND_EVENT_SCENE_CHANGED:
	case OBS_FRONTEND_EVENT_TRANSITION_STOPPED:
		request_verify(ns);
		break;
	case OBS_FRONTEND_EVENT_PREVIEW_SCENE_CHANGED:
		sync_preview(ns);
		break;
	case OBS_FRONTEND_EVENT_STUDIO_MODE_ENABLED:
	case OBS_FRONTEND_EVENT_STUDIO_MODE_DISABLED: {
		Sig g;
		g.kind = Sig::Studio;
		g.ns = ns;
		g.a = event == OBS_FRONTEND_EVENT_STUDIO_MODE_ENABLED;
		note(std::move(g));
		sync_preview(ns);
		request_verify(ns); // OBS put a copy of the scene on air, or the scene itself again
		break;
	}
	case OBS_FRONTEND_EVENT_STREAMING_STARTED:
	case OBS_FRONTEND_EVENT_STREAMING_STOPPING:
	case OBS_FRONTEND_EVENT_STREAMING_STOPPED:
	case OBS_FRONTEND_EVENT_RECORDING_STARTED:
	case OBS_FRONTEND_EVENT_RECORDING_STOPPING:
	case OBS_FRONTEND_EVENT_RECORDING_STOPPED: {
		Sig g;
		g.kind = Sig::OnAir;
		g.ns = ns;
		{
			std::lock_guard<std::mutex> lk(mx);
			if (event == OBS_FRONTEND_EVENT_STREAMING_STARTED)
				streaming = true;
			else if (event == OBS_FRONTEND_EVENT_STREAMING_STOPPING || event == OBS_FRONTEND_EVENT_STREAMING_STOPPED)
				streaming = false;
			else if (event == OBS_FRONTEND_EVENT_RECORDING_STARTED)
				recording = true;
			else
				recording = false;
			g.a = streaming;
			g.b = recording;
		}
		note(std::move(g));
		if (event == OBS_FRONTEND_EVENT_RECORDING_STARTED)
			report_program_file(ns);
		break;
	}
	case OBS_FRONTEND_EVENT_RECORDING_PAUSED:
	case OBS_FRONTEND_EVENT_RECORDING_UNPAUSED:
		// The agreed interface of the log (switch_log.hpp) has no call for a pause of OBS's own recording; the camera
		// files go on. Only OBS's log says it, with the time on OBS's clock that the log's t_ms counts from.
		LOG(LOG_INFO, "switching log: OBS's own recording was %s at OBS clock %llu ms",
		    event == OBS_FRONTEND_EVENT_RECORDING_PAUSED ? "paused" : "resumed", (unsigned long long)(ns / 1000000ULL));
		return;
	default:
		return;
	}
	post();
}

void State::report_program_file(uint64_t ns)
{
	char *p = obs_frontend_get_last_recording();
	if (!p)
		return;
	const std::string name = base_name(p);
	bfree(p);
	if (name.empty() || name == last_program_file)
		return;
	last_program_file = name;
	Sig g;
	g.kind = Sig::ProgramFile;
	g.ns = ns;
	g.name = name;
	note(std::move(g));
}

void State::sync_preview(uint64_t ns)
{
	obs_source_t *p = obs_frontend_preview_program_mode_active() ? obs_frontend_get_current_preview_scene() : nullptr;
	Sig g;
	g.kind = Sig::Preview;
	g.ns = ns;
	g.scene = weak_of(p);
	obs_source_release(p);
	note(std::move(g));
}

// The part of the start that needs OBS's user interface: what is selected in Studio Mode, and the file of OBS's recording.
void State::ui_sync(uint64_t ns)
{
	Sig g;
	g.kind = Sig::Studio;
	g.ns = ns;
	g.a = obs_frontend_preview_program_mode_active(); // no change if the log began with the same
	const bool studio = g.a;
	note(std::move(g));
	if (studio)
		sync_preview(ns);
	bool r;
	{
		std::lock_guard<std::mutex> lk(mx);
		r = recording;
	}
	if (r)
		report_program_file(ns);
}

void State::run_ui_work()
{
	if (ui_sync_pending.exchange(false))
		ui_sync(os_gettime_ns());
	if (late_verify.exchange(false))
		request_verify(late_verify_ns.load());
	post();
}

// ---- the walker

void State::flush()
{
	auto idle = [&] { return seq.load() == walked.load() && !verify_pending.load(); };
	if (stopped.load() || idle() || walking.exchange(true))
		return; // nothing to do, or the walker that runs will see it
	for (int round = 0;; round++) {
		if (round < 3 && !stopped.load() && !idle()) {
			const uint64_t t0 = os_gettime_ns();
			step(seq.load());
			g_work_ns.fetch_add(os_gettime_ns() - t0, std::memory_order_relaxed);
		}
		walking.store(false);
		if (stopped.load()) {
			try_cleanup();
			return;
		}
		if (idle())
			return;
		if (round >= 2) { // a script that changes things without end must not hold this thread: later
			post();
			return;
		}
		if (walking.exchange(true))
			return;
	}
}

// Takes up everything that was noted so far, in the order of its times.
void State::step(uint64_t target_seq)
{
	std::vector<Sig> got;
	bool pdirty, vdirty;
	uint64_t pns, vns;
	{
		std::lock_guard<std::mutex> lk(mx);
		got.swap(sigs);
		pdirty = prog.dirty && prog.set;
		pns = prog.ns;
		vdirty = prev.dirty && prev.set;
		vns = prev.ns;
		prog.dirty = prev.dirty = false;
	}
	const bool verify = verify_pending.exchange(false);
	const uint64_t verify_at = verify_ns.load();

	// Something was shown or hidden in the scenes that are on air and selected, before `until` (the program first: a scene
	// that is on both sides is not "selected" for the moment between the two).
	auto flips = [&](uint64_t until) {
		if (pdirty && pns <= until) {
			pdirty = false;
			obs_weak_source_t *w = target_of(prog);
			emit_program(pns, w, std::string(), 0);
			if (w)
				obs_weak_source_release(w);
		}
		if (vdirty && vns <= until) {
			vdirty = false;
			obs_weak_source_t *w = target_of(prev);
			emit_preview(vns, w);
			if (w)
				obs_weak_source_release(w);
		}
	};
	obs_source_t *c0 = nullptr;
	for (const Sig &g : got)
		if (g.kind == Sig::TransitionStart && !c0)
			c0 = obs_get_output_source(0);
	for (Sig &g : got) {
		flips(g.ns);
		switch (g.kind) {
		case Sig::TransitionStart:
			if (c0 && g.tr_weak && obs_weak_source_references_source(g.tr_weak, c0)) {
				main_tr.store(g.tr);
				set_target(prog, g.scene);
				emit_program(g.ns, g.scene, g.name, g.ms);
			}
			break;
		case Sig::TransitionStop:
			if (g.tr == main_tr.load())
				rec.transition_ended(g.ns);
			break;
		case Sig::Preview:
			set_target(prev, g.scene);
			emit_preview(g.ns, g.scene);
			break;
		case Sig::Studio:
			rec.studio_mode(g.ns, g.a);
			break;
		case Sig::OnAir:
			rec.on_air(g.ns, g.a, g.b);
			break;
		case Sig::ProgramFile:
			rec.program_file(g.ns, g.name);
			break;
		}
		g.release();
	}
	obs_source_release(c0);
	flips(UINT64_MAX);
	if (verify) {
		Truth t = channel0();
		bool same;
		{
			// The object, not the uuid that it counts under: a scene and its copy have different items. A weak reference is one
			// object for each source, and `target` keeps it.
			std::lock_guard<std::mutex> lk(mx);
			same = prog.set && prog.target == t.weak;
		}
		if (t.known && !same) { // a T-bar that went back, a forced change, Studio Mode switched, the first look
			set_target(prog, t.weak);
			emit_program(verify_at, t.weak, std::string(), 0);
		}
		if (t.weak)
			obs_weak_source_release(t.weak);
	}
	// The newest number that was seen before the snapshot is done; a change after it raised `seq` again.
	walked.store(target_seq);
}

void State::emit_program(uint64_t ns, obs_weak_source_t *w, const std::string &trans, uint32_t ms)
{
	std::vector<TrackedWeak> now;
	switchlog::Look look;
	if (!w) {
		look = black_look();
	} else {
		obs_source_t *src = obs_weak_source_get_source(w);
		if (!src)
			return; // the scene has gone; OBS's next event says what is on air now
		look = walk(src, now);
		obs_source_release(src);
	}
	rec.program(ns, look, trans, ms);
	update_tracking(prog, now);
}

void State::emit_preview(uint64_t ns, obs_weak_source_t *w)
{
	std::vector<TrackedWeak> now;
	obs_source_t *src = w ? obs_weak_source_get_source(w) : nullptr;
	if (src) {
		switchlog::Look look = walk(src, now);
		obs_source_release(src);
		rec.preview(ns, look);
	}
	update_tracking(prev, now); // nothing selected: nothing is followed
}

// Brings the connections of one side in line with what its last walk found. Connects and disconnects with no lock held.
void State::update_tracking(SideState &side, std::vector<TrackedWeak> &now)
{
	std::vector<TrackedWeak> to_connect, to_disconnect;
	std::vector<obs_weak_source_t *> release_after;
	{
		std::lock_guard<std::mutex> lk(mx);
		std::unordered_set<obs_weak_source_t *> now_set, old_set;
		for (const TrackedWeak &n : now)
			now_set.insert(n.w);
		for (const TrackedWeak &o : side.tracked)
			old_set.insert(o.w);
		std::vector<TrackedWeak> next;
		for (const TrackedWeak &o : side.tracked) {
			if (now_set.count(o.w)) {
				next.push_back(o);
				continue;
			}
			Entry &e = conn[o.w];
			if (--e.refs <= 0) {
				to_disconnect.push_back(o);
				conn.erase(o.w);
			}
			release_after.push_back(o.w);
		}
		for (const TrackedWeak &n : now) {
			if (old_set.count(n.w)) {
				release_after.push_back(n.w); // the reference of this walk; the side keeps the one it has
				continue;
			}
			Entry &e = conn[n.w];
			if (e.refs++ == 0) {
				e.scene = n.scene;
				to_connect.push_back(n);
			}
			next.push_back(n);
		}
		side.tracked = std::move(next);
	}
	now.clear();
	for (const TrackedWeak &d : to_disconnect)
		disconnect_one(d.w, d.scene, this);
	for (const TrackedWeak &c : to_connect)
		connect_one(c.w, c.scene, this);
	for (obs_weak_source_t *w : release_after)
		obs_weak_source_release(w);
	if (!to_connect.empty()) {
		// An item may have been shown between the walk and the connection of its scene, and no signal told. Look once more; the
		// same look writes nothing, and nothing new is connected then.
		std::lock_guard<std::mutex> lk(mx);
		if (!side.dirty) {
			side.dirty = true;
			side.ns = os_gettime_ns();
		}
		seq.fetch_add(1);
	}
}

// ---- end

void State::stop_listening()
{
	flush(); // a change of a moment ago is still in the log
	if (stopped.exchange(true))
		return;
	{
		std::lock_guard<std::mutex> lk(mx);
		end_ns = os_gettime_ns();
	}
	router_clear(this);
	try_cleanup();
}

void State::try_cleanup()
{
	if (walking.exchange(true))
		return; // the walker that runs does it when it leaves
	if (!cleaned.exchange(true))
		cleanup();
	walking.store(false);
}

void State::cleanup()
{
	std::vector<std::pair<obs_weak_source_t *, bool>> conns;
	std::vector<obs_weak_source_t *> refs;
	std::vector<Sig> left;
	{
		std::lock_guard<std::mutex> lk(mx);
		closed = true;
		left.swap(sigs);
		for (auto &kv : conn)
			conns.push_back({kv.first, kv.second.scene});
		conn.clear();
		for (SideState *s : {&prog, &prev}) {
			for (TrackedWeak &t : s->tracked)
				refs.push_back(t.w);
			s->tracked.clear();
			if (s->target)
				refs.push_back(s->target);
			s->target = nullptr;
			s->set = s->dirty = false;
		}
	}
	for (Sig &g : left)
		g.release();
	for (auto &c : conns)
		disconnect_one(c.first, c.second, this);
	for (obs_weak_source_t *w : refs)
		obs_weak_source_release(w);
}

// ============================================================================================================ files

namespace {

std::string numbered(const std::string &folder, const std::string &stem, const std::string &ext, int n)
{
	return folder + (folder.empty() || folder.back() == '/' || folder.back() == '\\' ? "" : "/") + stem +
	       (n > 1 ? " (" + std::to_string(n) + ")" : "") + ext;
}

} // namespace

struct Log::Out {
	OutFile file;
	bool failed = false;
	// Makes switch-log.jsonl (or "switch-log (2).jsonl" when that exists). Only on the session's thread.
	bool open(const std::string &folder)
	{
		if (file.is_open())
			return true;
		for (int n = 1; n <= 50; n++) {
			bool exists = false;
			if (file.open_new(numbered(folder, "switch-log", ".jsonl", n), exists))
				return true;
			if (!exists)
				break;
		}
		failed = true;
		return false;
	}
};

Log::Log(std::shared_ptr<State> state, std::string folder) : s_(std::move(state)), folder_(std::move(folder)), out_(new Out) {}

Log::~Log()
{
	if (!ended_)
		end(false);
}

std::unique_ptr<Log> Log::begin(const Params &params)
{
	if (params.items.empty())
		return nullptr;
	switchlog::Start s;
	s.ns = os_gettime_ns();
	s.utc = utc_now();
	s.plugin_version = params.plugin_version;
	const char *ver = obs_get_version_string();
	s.obs_version = ver ? ver : "";
	char *coll = obs_frontend_get_current_scene_collection();
	s.collection = coll ? coll : "";
	bfree(coll);
	s.items = params.items;
	s.studio_mode = obs_frontend_preview_program_mode_active();
	s.streaming = params.streaming;
	s.recording = params.recording;
	const uint64_t ns = s.ns;
	auto st = std::make_shared<State>(std::move(s), params);
	router_install(st);
	// What is on air now: from channel 0, which needs no user interface.
	st->request_verify(ns);
	st->flush();
	// What is selected in Studio Mode and the file of OBS's recording are read by OBS's user interface.
	if (on_ui_thread()) {
		st->ui_sync(ns);
		st->flush();
	} else {
		st->ui_sync_pending.store(true);
		st->post();
	}
	return std::unique_ptr<Log>(new Log(st, params.folder));
}

void Log::file_started(const switchlog::File &file)
{
	s_->flush();
	s_->rec.file_started(file);
}

void Log::file_ended(const std::string &uuid, const std::string &reason, uint64_t pictures, uint64_t lost, uint64_t ago_ns)
{
	s_->flush();
	const uint64_t now = os_gettime_ns();
	s_->rec.file_ended(now > ago_ns ? now - ago_ns : now, uuid, reason, pictures, lost);
}

void Log::stop_listening()
{
	s_->stop_listening();
}

void Log::set_folder(const std::string &folder)
{
	folder_ = folder;
}

void Log::tick()
{
	s_->flush();
	if (folder_.empty() || out_->failed || !s_->rec.has_lines())
		return; // no folder yet: the lines wait in the Recorder
	const std::string lines = s_->rec.take_lines();
	if (lines.empty())
		return;
	if (!out_->open(folder_)) {
		LOG(LOG_WARNING, "the switching log cannot be made in %s; the recording goes on without it", folder_.c_str());
		s_->stop_listening();
		return;
	}
	if (!out_->file.write(lines.data(), lines.size())) {
		out_->failed = true;
		out_->file.close();
		LOG(LOG_WARNING, "the switching log cannot be written (disk full?); the recording goes on without it");
		s_->stop_listening();
	}
}

void Log::end(bool write)
{
	if (ended_)
		return;
	ended_ = true;
	s_->stop_listening();
	if (!write || out_->failed || folder_.empty()) {
		return; // nothing is written (a disk that hangs, or the log failed before): the Recorder goes with the State
	}
	uint64_t until;
	{
		std::lock_guard<std::mutex> lk(s_->mx);
		until = s_->end_ns; // nobody knows what was live after this moment, although the files took a while to close
	}
	const std::string csv = s_->rec.finish(until);
	// the "end" line is in the lines now
	const std::string lines = s_->rec.take_lines();
	if (!lines.empty()) {
		if (!out_->open(folder_))
			LOG(LOG_WARNING, "the switching log cannot be made in %s", folder_.c_str());
		else if (!out_->file.write(lines.data(), lines.size()) || !out_->file.close())
			LOG(LOG_WARNING, "the switching log cannot be written (disk full?): its last lines are missing");
	}
	out_->file.close();
	if (csv.empty())
		return;
	// The table has its byte order mark (a spreadsheet then reads UTF-8). Never over an existing file. A table that could not be
	// written whole is taken away again: a part of it would look like the truth, and it can be made from the log.
	std::string path;
	bool exists = true;
	for (int n = 1; n <= 50 && exists; n++) {
		path = numbered(folder_, "switch-segments", ".csv", n);
		if (write_new_file(path, csv, exists))
			return;
	}
	if (exists)
		LOG(LOG_WARNING, "the switching table cannot be made in %s: every name is taken", folder_.c_str());
	else
		LOG(LOG_WARNING, "the switching table %s cannot be written (disk full?)", path.c_str());
}

// ============================================================================================================ API

void init()
{
	g_ui_thread = std::this_thread::get_id();
}

void on_frontend_event(int event)
{
	switch (event) {
	case OBS_FRONTEND_EVENT_SCENE_CHANGED:
	case OBS_FRONTEND_EVENT_TRANSITION_STOPPED:
	case OBS_FRONTEND_EVENT_PREVIEW_SCENE_CHANGED:
	case OBS_FRONTEND_EVENT_STUDIO_MODE_ENABLED:
	case OBS_FRONTEND_EVENT_STUDIO_MODE_DISABLED:
	case OBS_FRONTEND_EVENT_STREAMING_STARTED:
	case OBS_FRONTEND_EVENT_STREAMING_STOPPING:
	case OBS_FRONTEND_EVENT_STREAMING_STOPPED:
	case OBS_FRONTEND_EVENT_RECORDING_STARTED:
	case OBS_FRONTEND_EVENT_RECORDING_STOPPING:
	case OBS_FRONTEND_EVENT_RECORDING_STOPPED:
	case OBS_FRONTEND_EVENT_RECORDING_PAUSED:
	case OBS_FRONTEND_EVENT_RECORDING_UNPAUSED:
	case OBS_FRONTEND_EVENT_EXIT:
	case OBS_FRONTEND_EVENT_SCRIPTING_SHUTDOWN:
	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGING:
	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP:
	case OBS_FRONTEND_EVENT_PROFILE_CHANGING:
		break;
	default:
		return; // the T-bar's value and everything else: nothing, not even a lock
	}
	if (!g_any.load(std::memory_order_relaxed))
		return; // no log: nothing is listening
	const uint64_t ns = os_gettime_ns();
	std::shared_ptr<State> st = g_router.current();
	if (!st)
		return;
	switch (event) {
	case OBS_FRONTEND_EVENT_EXIT:
	case OBS_FRONTEND_EVENT_SCRIPTING_SHUTDOWN:
	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGING:
	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP:
	case OBS_FRONTEND_EVENT_PROFILE_CHANGING:
		// Before OBS frees its sources: no signal stays connected, no reference stays. The session ends the files next, and
		// writes the log's last lines on its own thread.
		st->stop_listening();
		return;
	default:
		st->on_event(event, ns);
		add_call(ns);
	}
}

Stats stats()
{
	Stats r;
	r.walks = g_walks.load();
	r.work_ns = g_work_ns.load();
	r.call_ns = g_call_ns.load();
	if (std::shared_ptr<State> st = g_router.current()) {
		r.listening = true;
		std::lock_guard<std::mutex> lk(st->mx);
		r.connections = st->conn.size();
	}
	return r;
}

void run_pending_ui_work()
{
	if (std::shared_ptr<State> st = g_router.current())
		st->run_ui_work();
}

} // namespace switchlog_obs
} // namespace ntjc
