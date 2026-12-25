#include "doctor.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/platform.h>

#include <atomic>
#include <ctime>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "collect.hpp"
#include "measure.hpp"
#include "measure_store.hpp"
#include "owner.hpp"
#include "text.hpp"
#include "view.hpp"

namespace ntj::doctor {

namespace {

constexpr const char *kReportKey = "report_file";
constexpr const char *kLogPrefix = "[ntj-doctor]";

// ------------------------------------------------------------ the plugin's side

struct ProviderState {
	std::atomic<bool> active{false};
	std::string plugin;
	int version = kVersion;
	std::string source_id;
	std::function<std::string()> section;
	Timing timing;
};

// Never freed: the procedures that point at it live as long as OBS does.
ProviderState &state()
{
	static ProviderState s;
	return s;
}

void offer_cb(void *param, calldata_t *cd)
{
	auto *s = static_cast<ProviderState *>(param);
	calldata_set_int(cd, "version", s->active ? s->version : 0);
}

void section_cb(void *param, calldata_t *cd)
{
	auto *s = static_cast<ProviderState *>(param);
	std::string json;
	if (s->active && s->section) {
		try {
			json = s->section();
		} catch (...) {
			json.clear();
		}
	}
	calldata_set_string(cd, "json", json.c_str());
}

// ------------------------------------------------------------ the window

// What the measuring thread may touch: it can ask the window to draw again, and nothing else. It holds no
// pointer to the window, so a window that goes away while the thread winds down is no danger.
struct Notifier {
	std::mutex mx;
	obs_weak_source_t *weak = nullptr;
	bool alive = true;
	std::atomic<bool> results_ready{false};

	void poke()
	{
		obs_source_t *s = nullptr;
		{
			std::lock_guard<std::mutex> lk(mx);
			if (alive && weak)
				s = obs_weak_source_get_source(weak);
		}
		if (!s)
			return;
		obs_source_update_properties(s);
		obs_source_release(s); // the window may end here, on this thread
	}

	void kill()
	{
		std::lock_guard<std::mutex> lk(mx);
		alive = false;
		if (weak) {
			obs_weak_source_release(weak);
			weak = nullptr;
		}
	}
};

// A button callback runs inside OBS's properties window, which afterwards only redraws the properties that it
// already has: it does not ask for new ones. New text needs a reload, and the reload is asked for with the
// "update properties" signal. Sent from the callback itself, that signal would take the clicked button away while
// it is in use; sent from another thread, it is queued and runs after the callback has returned. So each click
// starts a thread that does nothing but send it.
struct PokeThread {
	std::thread thread;
	std::shared_ptr<std::atomic<bool>> done;
};
std::mutex g_poke_mx;
std::vector<PokeThread> g_poke;
bool g_poke_closed = false;

void poke_soon(const std::shared_ptr<Notifier> &notifier)
{
	std::vector<std::thread> finished;
	{
		std::lock_guard<std::mutex> lk(g_poke_mx);
		if (g_poke_closed)
			return;
		for (size_t i = 0; i < g_poke.size();) {
			if (*g_poke[i].done) {
				finished.push_back(std::move(g_poke[i].thread));
				g_poke.erase(g_poke.begin() + static_cast<long>(i));
			} else {
				i++;
			}
		}
		auto done = std::make_shared<std::atomic<bool>>(false);
		g_poke.push_back({std::thread([notifier, done] {
					  notifier->poke();
					  *done = true;
				  }),
				  done});
	}
	for (std::thread &t : finished)
		t.join();
}

void join_poke_threads()
{
	std::vector<PokeThread> all;
	{
		std::lock_guard<std::mutex> lk(g_poke_mx);
		g_poke_closed = true;
		all.swap(g_poke);
	}
	for (PokeThread &p : all) {
		if (p.thread.joinable())
			p.thread.join();
	}
}

struct Window {
	obs_source_t *source = nullptr; // not owned
	std::shared_ptr<Notifier> notifier = std::make_shared<Notifier>();

	std::mutex mx; // guards model, view, message
	CpuUseSampler sampler;
	Model model;
	View view;
	std::string message;
	bool message_is_progress = false; // "Measuring ..." is not shown once the measurement has ended
	Measurer measurer;
	FrameHistory frames;
	bool was_measuring = false; // for the frame history, see note_measuring()
	int received_at_start = 0;  // pictures that were being received when the measurement started

	void refresh()
	{
		Model m = collect_model(sampler);
		frames.add({static_cast<int64_t>(os_gettime_ns() / 1000000), m.obs.total_frames, m.obs.lagged_frames,
			    m.obs.skipped_frames},
			   m.obs);
		View v = build_view(m);
		std::lock_guard<std::mutex> lk(mx);
		model = std::move(m);
		view = std::move(v);
	}

	// While the doctor measures, the processor is loaded by the doctor itself, so the frame readings of a span that
	// contains a measurement say nothing about OBS. They are dropped when it starts and when it has ended, and the
	// next press of "Check again" counts as a first reading.
	void note_measuring()
	{
		const bool now = measurer.running();
		if (now || was_measuring)
			frames.clear();
		was_measuring = now;
	}

	// Measurements that the thread has saved since the window drew last.
	void take_new_results()
	{
		if (!notifier->results_ready.exchange(false))
			return;
		std::vector<Measured> sets = load_measurements();
		std::lock_guard<std::mutex> lk(mx);
		if (const Measured *found = find_set(sets, model.pc.cpu_name, model.obs.version))
			model.measured = *found;
		view = build_view(model);
	}
};

std::string file_name_of(const std::string &path)
{
	size_t cut = path.find_last_of("/\\");
	return cut == std::string::npos ? path : path.substr(cut + 1);
}

bool check_again_clicked(obs_properties_t *, obs_property_t *, void *data)
{
	auto *w = static_cast<Window *>(data);
	w->refresh();
	std::lock_guard<std::mutex> lk(w->mx);
	w->message = "Checked again.";
	w->message_is_progress = false;
	poke_soon(w->notifier);
	return true;
}

bool measure_clicked(obs_properties_t *, obs_property_t *, void *data)
{
	auto *w = static_cast<Window *>(data);
	if (w->measurer.running()) {
		w->measurer.cancel();
		std::lock_guard<std::mutex> lk(w->mx);
		w->message = "Cancelling.";
		w->message_is_progress = true;
		poke_soon(w->notifier);
		return true;
	}
	w->refresh(); // the situation may have changed since the window opened
	Model m;
	{
		std::lock_guard<std::mutex> lk(w->mx);
		m = w->model;
	}
	w->frames.clear(); // the reading that refresh() just took is from before the measurement
	std::string refusal = refusal_reason(m);
	MeasurePlan plan = plan_measurement(m, state().timing);
	std::string why = refusal;
	bool started = false;
	if (refusal.empty()) {
		std::shared_ptr<Notifier> notifier = w->notifier;
		std::string cpu = m.pc.cpu_name, obs = m.obs.version;
		w->received_at_start = plan.receiving.pictures;
		started = w->measurer.start(
			plan, [notifier] { notifier->poke(); },
			[notifier, cpu, obs](const std::vector<Measurement> &results) {
				std::vector<Measurement> keep;
				for (const Measurement &r : results)
					keep.push_back(r);
				std::vector<Measured> sets = load_measurements();
				merge_measurements(sets, cpu, obs, static_cast<int64_t>(time(nullptr)), keep);
				if (!save_measurements(sets))
					blog(LOG_WARNING, "%s the measurements could not be saved", kLogPrefix);
				notifier->results_ready = true;
			},
			why);
	}
	std::lock_guard<std::mutex> lk(w->mx);
	if (started) {
		int seconds = (planned_ms(plan) + 999) / 1000;
		w->message_is_progress = true;
		w->message = "Measuring, about " + std::to_string(seconds) + " seconds. The processor will be busy.";
		if (plan.left_out > 0)
			w->message += " " + std::to_string(plan.left_out) + " settings do not fit into the time and are left out.";
	} else {
		w->message_is_progress = false;
		w->message = why;
	}
	poke_soon(w->notifier);
	return true;
}

bool save_report_clicked(obs_properties_t *, obs_property_t *, void *data)
{
	auto *w = static_cast<Window *>(data);
	std::string path;
	if (obs_data_t *s = obs_source_get_settings(w->source)) {
		path = obs_data_get_string(s, kReportKey);
		obs_data_release(s);
	}
	if (path.empty())
		path = default_report_file();
	std::string text;
	{
		std::lock_guard<std::mutex> lk(w->mx);
		text = report_text(w->view);
	}
	bool ok = write_text_file(path, text);
	std::lock_guard<std::mutex> lk(w->mx);
	w->message_is_progress = false;
	w->message = ok ? "Report saved as " + clean_text(file_name_of(path), 80) +
				  ". It has no addresses, keys or passwords in it, but it does show the names that you gave to "
				  "cameras, phones and stream destinations. Look through it before you send it."
			: "The report could not be saved. Choose another file.";
	if (!ok)
		blog(LOG_WARNING, "%s the report could not be written", kLogPrefix);
	poke_soon(w->notifier);
	return true;
}

void add_info(obs_properties_t *props, const std::string &name, const std::string &text, Tone tone)
{
	obs_property_t *p = obs_properties_add_text(props, name.c_str(), clean_text(text, 500).c_str(), OBS_TEXT_INFO);
	obs_property_text_set_info_type(p, tone == Tone::Bad       ? OBS_TEXT_INFO_ERROR
					   : tone == Tone::Warning ? OBS_TEXT_INFO_WARNING
								   : OBS_TEXT_INFO_NORMAL);
	obs_property_text_set_info_word_wrap(p, true);
}

void add_block(obs_properties_t *props, const std::string &id, const Block &b)
{
	obs_properties_t *sub = obs_properties_create();
	for (size_t i = 0; i < b.lines.size(); i++)
		add_info(sub, id + "_" + std::to_string(i), b.lines[i].text, b.lines[i].tone);
	obs_properties_add_group(props, id.c_str(), clean_text(b.title, 80).c_str(), OBS_GROUP_NORMAL, sub);
}

const char *window_name(void *)
{
	return "NTJ Doctor";
}

void *window_create(obs_data_t *, obs_source_t *source)
{
	auto *w = new Window;
	w->source = source;
	w->notifier->weak = obs_source_get_weak_source(source);
	w->refresh();
	return w;
}

void window_destroy(void *data)
{
	auto *w = static_cast<Window *>(data);
	w->notifier->kill();
	delete w; // ~Measurer cancels the measurement and waits for its thread
}

obs_properties_t *window_properties(void *data)
{
	obs_properties_t *props = obs_properties_create();
	auto *w = static_cast<Window *>(data);
	if (!w)
		return props;
	w->take_new_results();
	// A plugin that starts while the measurement runs would load the processor and spoil the figures, and so would
	// a camera that comes or goes, because the load of the cameras is taken off as it was at the start. The
	// measuring thread cannot ask the plugins (their sections are for the user interface thread), so it is
	// looked at here, each time the window is drawn while measuring. That costs nothing while nothing is measured.
	if (w->measurer.running()) {
		std::vector<SectionEntry> sections = collect_sections();
		std::string working = working_plugin(sections);
		if (!working.empty())
			w->measurer.cancel("Stopped because " + working + " started working. Nothing was kept.");
		else if (receiving_now(sections).pictures != w->received_at_start)
			w->measurer.cancel("Stopped because a camera started or stopped being received. Nothing was kept.");
	}
	w->note_measuring();
	Measurer::Progress progress = w->measurer.progress();
	std::lock_guard<std::mutex> lk(w->mx);

	Tone tone = w->view.verdict == Verdict::Fine ? Tone::Normal : w->view.verdict == Verdict::Tight ? Tone::Warning : Tone::Bad;
	add_info(props, "verdict", w->view.headline, tone);
	add_info(props, "advice", w->view.advice, Tone::Normal);

	obs_properties_add_button2(props, "check_again", "Check again", check_again_clicked, w);
	obs_properties_add_button2(props, "measure", w->measurer.running() ? "Cancel measuring" : "Measure this PC", measure_clicked, w);
	if (!w->message.empty() && (!w->message_is_progress || progress.state == Measurer::Progress::State::Running))
		add_info(props, "message", w->message, Tone::Normal);

	Block measuring;
	measuring.title = "Measuring";
	measuring.lines = measuring_lines(progress);
	if (!measuring.lines.empty())
		add_block(props, "grp_measuring", measuring);

	for (size_t i = 0; i < w->view.blocks.size(); i++)
		add_block(props, "grp_" + std::to_string(i), w->view.blocks[i]);

	// No default for the box: OBS shows a default in it, and the full path holds the Windows user name.
	obs_properties_add_path(props, kReportKey, "Report file (empty: the doctor's own folder)", OBS_PATH_FILE_SAVE,
				"Text file (*.txt)", nullptr);
	obs_properties_add_button2(props, "save_report", "Save report", save_report_clicked, w);
	return props;
}

void open_window(void *)
{
	ProviderState &st = state();
	if (!st.active)
		return;
	obs_data_t *settings = obs_data_create();
	obs_source_t *src = obs_source_create_private(st.source_id.c_str(), "NTJ Doctor", settings);
	obs_data_release(settings);
	if (!src) {
		blog(LOG_WARNING, "%s the window could not be made", kLogPrefix);
		return;
	}
	// The window holds its own reference for as long as it is open; the source ends with it.
	obs_frontend_open_source_properties(src);
	obs_source_release(src);
}

void register_window_source(const std::string &id)
{
	obs_source_info info = {};
	info.id = id.c_str();
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_CAP_DISABLED;
	info.get_name = window_name;
	info.create = window_create;
	info.destroy = window_destroy;
	info.get_properties = window_properties;
	obs_register_source(&info);
}

} // namespace

bool register_provider(const Provider &provider)
{
	ProviderState &st = state();
	if (st.active || !is_known_plugin(provider.plugin) || !provider.section) {
		blog(LOG_WARNING, "%s the plugin '%s' cannot be registered", kLogPrefix, provider.plugin.c_str());
		return false;
	}
	proc_handler_t *ph = obs_get_proc_handler();
	if (!ph)
		return false;
	st.plugin = provider.plugin;
	st.version = provider.version;
	st.section = provider.section;
	st.source_id = "ntj_doctor_window_" + provider.plugin;
	st.active = true;
	std::string offer = "void ntj_doctor_offer_" + provider.plugin + "(out int version)";
	std::string section = "void ntj_doctor_section_" + provider.plugin + "(out string json)";
	proc_handler_add(ph, offer.c_str(), offer_cb, &st);
	proc_handler_add(ph, section.c_str(), section_cb, &st);
	register_window_source(st.source_id);
	prepare_measuring();
	return true;
}

void post_load()
{
	ProviderState &st = state();
	if (!st.active)
		return;
	std::vector<std::pair<std::string, int>> offers;
	for (const std::string &name : known_plugins()) {
		int v = offered_version(name);
		if (v > 0)
			offers.emplace_back(name, v);
	}
	if (choose_owner(offers) != st.plugin)
		return;
	obs_frontend_add_tools_menu_item("NTJ Doctor", open_window, nullptr);
	blog(LOG_INFO, "%s the menu entry is added by %s", kLogPrefix, st.plugin.c_str());
}

void unload()
{
	state().active = false;
	join_poke_threads();
	Measurer::shutdown();
}

Timing &measure_timing()
{
	return state().timing;
}

} // namespace ntj::doctor
