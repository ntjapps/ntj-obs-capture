#include "settings.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/config-file.h>
#include <util/platform.h>

#include "dock/dock_host.hpp"
#include "logic.hpp"
#include "multiview.hpp"
#include "safe_file.hpp"
#include "session.hpp"
#include "switch_log_obs.hpp"

#define LOG(level, fmt, ...) blog(level, "[ntj-obs-capture] " fmt, ##__VA_ARGS__)

namespace ntjc {
namespace settings {

namespace {

const char *kSourceId = "ntj_capture_settings";
const char *kFile = "ntj-capture.json";

// The data of a settings source. Each profile gets a source of its own: a settings window that is still open when the profile
// changes keeps the old source, and what it does then (Cancel puts the old values back) belongs to the old profile's file.
struct Store {
	std::string path;         // the file of the profile this source was made for; it only ever saves there. "": OBS had no profile yet
	bool loading = false;
	bool old = false;         // the profile has changed; only a window that is still open holds this source
	bool save_failed = false; // the file does not hold the values of this source
};

obs_source_t *g_source = nullptr; // the settings of the profile in use

Store *store_of(obs_source_t *source)
{
	return source ? (Store *)obs_obj_get_data(source) : nullptr;
}

obs_hotkey_id g_hotkey = OBS_INVALID_HOTKEY_ID;
// What OBS does, from its events (and from its own state when a session starts).
bool g_stream_on = false, g_record_on = false;
// The owner started OBS's recording (or stream) and the files go with it: if the scene collection changes meanwhile, the
// files end with the old collection and must start again with the new one. Cleared by every stop.
bool g_want = false;
// A recording was running when the scene collection began to change (started by OBS's event, by hand, or by hotkey). It
// starts again when the new collection is there, whichever way it was started.
bool g_resume = false;
std::set<std::string> g_told_missing; // a box for a missing source only once
std::set<std::string> g_told_foreign; // scene collections for which it was told that only the multiview is recorded
DiskTime g_disk_time;                 // the side panel's estimate; OBS's window thread only

std::string current_collection()
{
	char *c = obs_frontend_get_current_scene_collection();
	std::string r = c ? c : "";
	bfree(c);
	return r;
}

void push_outputs()
{
	session::set_obs_outputs(g_stream_on, g_record_on);
}

void adopt_frontend_outputs()
{
	if (obs_frontend_streaming_active())
		g_stream_on = true;
	if (obs_frontend_recording_active())
		g_record_on = true;
	push_outputs();
}

std::string profile_file()
{
	char *p = obs_frontend_get_current_profile_path();
	if (!p)
		return "";
	std::string f = join_path(p, kFile);
	bfree(p);
	return f;
}

// Writes the values of a settings source to the file of its profile. A write that fails (a full disk) leaves the file and its
// .bak as they are; the values stay in memory, the status says so, and every later change tries again.
void save(Store *s, obs_data_t *settings)
{
	Store *current = store_of(g_source);
	if (s == current && s->path.empty())
		s->path = profile_file();
	if (s->path.empty())
		return;
	if (s != current) {
		if (current && current->path == s->path)
			return; // that profile is in use again, with a source of its own: an old window must not write under it
		const size_t cut = s->path.find_last_of("/\\");
		if (cut != std::string::npos && !os_file_exists(s->path.substr(0, cut).c_str())) {
			s->save_failed = false;
			return; // the profile was removed or renamed
		}
	}
	const char *json = obs_data_get_json(settings);
	const bool ok = json && *json && replace_file(s->path, json, true);
	if (!ok && !s->save_failed)
		LOG(LOG_WARNING, "cannot save the settings to %s (is the disk full?): the file keeps the settings before the last change", s->path.c_str());
	if (ok && s->save_failed)
		LOG(LOG_INFO, "the settings are saved again to %s", s->path.c_str());
	s->save_failed = !ok;
}

// The owner may have made room without changing a setting.
void save_again(obs_source_t *source)
{
	Store *s = store_of(source);
	if (!s || !s->save_failed)
		return;
	obs_data_t *d = obs_source_get_settings(source);
	save(s, d);
	obs_data_release(d);
}

void save_last_time(obs_source_t *source)
{
	save_again(source);
	Store *s = store_of(source);
	if (s && s->save_failed)
		LOG(LOG_WARNING, "the last changes of the settings could not be saved to %s and are lost", s->path.c_str());
}

void load_profile()
{
	Store *cur = store_of(g_source);
	if (!cur)
		return;
	const std::string f = profile_file();
	if (f.empty())
		return;
	if (cur->path == f && cur->save_failed) {
		save_again(g_source); // the file is older than what the owner chose: it must not be read over it
		if (cur->save_failed)
			return;
	}
	obs_data_t *saved = obs_data_create_from_json_file_safe(f.c_str(), "bak");
	if (cur->path.empty() || cur->path == f) {
		cur->path = f;
		cur->loading = true;
		obs_data_t *d = obs_source_get_settings(g_source);
		obs_data_clear(d);
		obs_data_release(d);
		if (saved)
			obs_source_update(g_source, saved);
		cur->loading = false;
	} else if (obs_source_t *fresh = obs_source_create_private(kSourceId, "NTJ Capture", saved)) {
		save_last_time(g_source);
		cur->old = true;
		store_of(fresh)->path = f;
		obs_source_release(g_source); // an open window holds its own reference
		g_source = fresh;
	}
	LOG(LOG_INFO, "settings from %s%s", f.c_str(), saved ? "" : " (none yet)");
	obs_data_release(saved);
}

// The text at the top of the settings window.
std::string status_text(const Store *s)
{
	std::string t = session::status();
	if (s && s->old)
		return t + "\nTHIS WINDOW SHOWS THE SETTINGS OF ANOTHER PROFILE. Close it and open it again.";
	if (s && s->save_failed)
		t += "\nTHE SETTINGS CANNOT BE SAVED (is the disk full?). They are used now, but they are lost when OBS closes or the profile changes. Make room, then press Refresh this text.";
	return t;
}

// Texts that could not be shown before OBS closed (session::begin_shutdown writes them).
std::string unshown_file()
{
	char *p = obs_module_config_path("unshown.txt");
	std::string r = p ? p : "";
	bfree(p);
	return r;
}

void show_unshown_from_last_time()
{
	const std::string f = unshown_file();
	if (f.empty() || !os_file_exists(f.c_str()))
		return;
	char *text = os_quick_read_utf8_file(f.c_str());
	os_unlink(f.c_str());
	if (text && *text)
		session::notify("OBS was closed before these messages could be shown:\n\n" + std::string(text), true);
	bfree(text);
}

std::string base_dir()
{
	config_t *cfg = obs_frontend_get_profile_config();
	if (!cfg)
		return "";
	const char *mode = config_get_string(cfg, "Output", "Mode");
	const char *simple = config_get_string(cfg, "SimpleOutput", "FilePath");
	const char *adv = config_get_string(cfg, "AdvOut", "RecFilePath");
	return recording_dir(mode ? mode : "Simple", simple ? simple : "", adv ? adv : "");
}

Config read_config()
{
	Config c;
	obs_data_t *d = g_source ? obs_source_get_settings(g_source) : nullptr;
	if (!d)
		return c;
	c.codec = obs_data_get_string(d, "codec");
	c.encoder = obs_data_get_string(d, "encoder");
	c.quality = obs_data_get_string(d, "quality");
	c.limit = parse_limit(obs_data_get_string(d, "limit")); // "0" is the size of the source
	c.fps = (uint32_t)std::atoi(obs_data_get_string(d, "fps"));
	if (c.fps == 0)
		c.fps = 30;
	c.guard = obs_data_get_bool(d, "guard");
	c.switch_log = obs_data_get_bool(d, "switch_log");
	c.multiview = obs_data_get_bool(d, "multiview");
	c.debug_lag = obs_data_get_bool(d, "debug_lag");
	if (obs_data_get_int(d, "debug_stop_wait_s") > 0)
		c.stop_wait_s = (int)obs_data_get_int(d, "debug_stop_wait_s");
	c.debug_fail_item = obs_data_get_string(d, "debug_fail_item");
	c.debug_output_id = obs_data_get_string(d, "debug_output_id");
	const std::string collection = current_collection();
	std::vector<std::pair<std::string, std::string>> ordered; // name, uuid for a stable order
	std::vector<std::pair<std::string, std::string>> moves;   // old id, new id: a source that was made again
	for (obs_data_item_t *it = obs_data_first(d); it; obs_data_item_next(&it)) {
		const char *key = obs_data_item_get_name(it);
		if (!key || strncmp(key, "v_", 2) != 0 || !obs_data_item_get_bool(it))
			continue;
		ItemDef def;
		def.uuid = key + 2;
		def.sound = obs_data_get_bool(d, ("s_" + def.uuid).c_str());
		obs_source_t *src = obs_get_source_by_uuid(def.uuid.c_str());
		if (!src) {
			// A source that was deleted and made again has another id. In the same scene collection, a source with the
			// name that the tick had takes the tick over. A tick of another collection is left alone.
			const std::string old_name = obs_data_get_string(d, ("n_" + def.uuid).c_str());
			const std::string old_coll = obs_data_get_string(d, ("c_" + def.uuid).c_str());
			if (old_name.empty() || collection.empty() || old_coll != collection) {
				c.foreign++; // counted, so that a start that finds only these says why it records nothing
				continue;
			}
			obs_source_t *again = obs_get_source_by_name(old_name.c_str());
			if (!again || !(obs_source_get_output_flags(again) & OBS_SOURCE_VIDEO)) {
				obs_source_release(again);
				c.missing.push_back(old_name);
				continue;
			}
			std::string fresh = obs_source_get_uuid(again);
			bool taken = false;
			for (const ItemDef &o : c.items)
				taken = taken || o.uuid == fresh;
			if (taken || obs_data_get_bool(d, ("v_" + fresh).c_str())) {
				obs_source_release(again); // that source is ticked already
				continue;
			}
			moves.push_back({def.uuid, fresh});
			def.uuid = fresh;
			src = again;
		}
		std::string name = obs_source_get_name(src);
		obs_source_release(src);
		c.items.push_back(def);
		ordered.push_back({name, def.uuid});
	}
	for (auto &m : moves) {
		LOG(LOG_INFO, "a source that was made again keeps its tick: %s", m.second.c_str());
		const bool snd = obs_data_get_bool(d, ("s_" + m.first).c_str());
		obs_data_set_bool(d, ("v_" + m.second).c_str(), true);
		obs_data_set_bool(d, ("s_" + m.second).c_str(), snd);
		for (const char *pre : {"v_", "s_", "n_", "c_"})
			obs_data_erase(d, (pre + m.first).c_str());
	}
	if (!moves.empty()) {
		// source_update stores the names of the new ticks and saves the file
		obs_data_t *none = obs_data_create();
		obs_source_update(g_source, none);
		obs_data_release(none);
	}
	// order by the name last seen, then by id, so that "the last item" is the same every time
	std::vector<size_t> idx(c.items.size());
	for (size_t i = 0; i < idx.size(); i++)
		idx[i] = i;
	std::sort(idx.begin(), idx.end(), [&](size_t a, size_t b) { return ordered[a] < ordered[b]; });
	std::vector<ItemDef> sorted;
	for (size_t i : idx)
		sorted.push_back(c.items[i]);
	c.items = sorted;
	obs_data_release(d);
	return c;
}

// by_hand: the owner asked (menu, hotkey, button). `restart`: a recording that was running goes on in a new scene
// collection. A start that comes from OBS's recording or stream, with nothing ticked at all (in no collection) and no multiview, is only
// logged and shown in the status: a box for every recording of a PC that has no ticks yet is a nuisance. Any tick that
// exists (also one of another collection) and any restart gets a message when nothing is recorded: the owner must not
// believe that the files are written. These messages are never held while OBS streams (session::notify with
// answers_owner = true): a start that follows his click on Record or Stream, or the restart after a collection change, is
// an answer to what he did, and "no camera file is written" is what he must hear while he can still do something. What is
// lost later is held (session.cpp).
void do_start(bool by_hand, bool restart = false)
{
	adopt_frontend_outputs();
	Config c = read_config();
	std::string err = session::start(c, base_dir());
	if (!err.empty()) {
		if (restart)
			err = "The camera files could not go on in the new scene collection: " + err;
		session::set_message(err);
		LOG(LOG_WARNING, "not started: %s", err.c_str()); // here only, so that it is in the log once
		if (by_hand || restart || !c.items.empty() || !c.missing.empty() || c.foreign > 0 || c.multiview)
			session::notify(err, true, true);
	} else if (c.items.empty() && (c.foreign > 0 || (restart && !c.missing.empty()))) {
		// Cameras are ticked, but none is here: the file of the multiview must not make the owner believe that they are recorded.
		// A restart always tells it, a start once for each scene collection; the status and the side panel say it each time.
		const std::string text = std::string(restart ? "The camera files could not go on in the new scene collection. " : "") +
					 "Only the multiview is recorded: " +
					 (c.foreign > 0 ? "the sources ticked in the NTJ Capture settings belong to another scene collection (OBS gives every source a new id when a collection is copied). Open the NTJ Capture settings and tick the cameras here."
							: "none of the ticked sources is in this scene collection.");
		if (g_told_foreign.insert(current_collection()).second || restart)
			session::notify(text, true);
		else
			LOG(LOG_WARNING, "%s", text.c_str());
	}
	std::vector<std::string> fresh;
	for (const std::string &n : c.missing)
		if (g_told_missing.insert(n).second)
			fresh.push_back(n);
	if (!fresh.empty())
		session::notify(missing_message(fresh), true);
	else if (!c.missing.empty()) // told before: only the log
		LOG(LOG_WARNING, "%s", missing_message(c.missing).c_str());
}

void toggle()
{
	if (session::active())
		stop_by_hand();
	else
		do_start(true);
}


struct Candidate {
	std::string name, uuid;
	bool audio;
};

bool collect_source(void *param, obs_source_t *s)
{
	auto *list = (std::vector<Candidate> *)param;
	uint32_t flags = obs_source_get_output_flags(s);
	if (!(flags & OBS_SOURCE_VIDEO))
		return true;
	list->push_back({obs_source_get_name(s), obs_source_get_uuid(s), (flags & OBS_SOURCE_AUDIO) != 0});
	return true;
}

bool collect_scene(void *param, obs_source_t *s)
{
	auto *list = (std::vector<Candidate> *)param;
	list->push_back({obs_source_get_name(s), obs_source_get_uuid(s), false});
	return true;
}

// The window builds its widgets again from the same properties after a button; the text has to be set on them.
void refresh_status(obs_properties_t *props, void *data)
{
	obs_property_t *st = props ? obs_properties_get(props, "status") : nullptr;
	if (st)
		obs_property_set_description(st, status_text((Store *)data).c_str());
}

bool on_start(obs_properties_t *props, obs_property_t *, void *data)
{
	start_by_hand();
	refresh_status(props, data);
	return true;
}
bool on_stop(obs_properties_t *props, obs_property_t *, void *data)
{
	stop_by_hand();
	refresh_status(props, data);
	return true;
}
bool on_refresh(obs_properties_t *props, obs_property_t *, void *data)
{
	save_again(g_source);
	refresh_status(props, data);
	return true;
}

void add_list(obs_properties_t *p, const char *key, const char *label,
	      std::vector<std::pair<const char *, const char *>> values)
{
	obs_property_t *l = obs_properties_add_list(p, key, label, OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	for (auto &v : values)
		obs_property_list_add_string(l, v.first, v.second);
}

const char *source_name(void *)
{
	return "NTJ Capture settings";
}

void *source_create(obs_data_t *, obs_source_t *)
{
	return new Store;
}

void source_destroy(void *data)
{
	delete (Store *)data;
}

void source_defaults(obs_data_t *d)
{
	obs_data_set_default_string(d, "codec", "h264");
	obs_data_set_default_string(d, "encoder", "auto");
	obs_data_set_default_string(d, "quality", "normal");
	obs_data_set_default_string(d, "limit", "720");
	obs_data_set_default_string(d, "fps", "30");
	obs_data_set_default_string(d, "start_with", "record");
	obs_data_set_default_bool(d, "guard", true);
	obs_data_set_default_bool(d, "switch_log", true);
	obs_data_set_default_bool(d, "multiview", false);
}

obs_properties_t *source_properties(void *data)
{
	obs_properties_t *p = obs_properties_create();
	obs_properties_add_text(p, "status", status_text((Store *)data).c_str(), OBS_TEXT_INFO);
	obs_properties_add_button2(p, "start_now", "Start now", on_start, data);
	obs_properties_add_button2(p, "stop_now", "Stop now", on_stop, data);
	obs_properties_add_button2(p, "refresh", "Refresh this text", on_refresh, data);

	add_list(p, "start_with", "Start and stop with",
		 {{"OBS recording", "record"}, {"OBS stream", "stream"}, {"By hand (Tools menu, hotkey)", "manual"}});
	add_list(p, "encoder", "Encoder",
		 {{"Automatic: Quick Sync, NVENC, AMF, else software", "auto"}, {"Software only (x264)", "software"}});
	add_list(p, "codec", "Codec", {{"H.264", "h264"}, {"H.265 (hardware encoder only)", "hevc"}});
	add_list(p, "quality", "Quality", {{"Smaller files", "small"}, {"Normal", "normal"}, {"Better", "high"}});
	add_list(p, "limit", "Size", {{"At most 720p (default, cheapest)", "720"}, {"At most 1080p (costs more)", "1080"}, {"Size of the source (costs more)", "0"}});
	add_list(p, "fps", "Frame rate", {{"30 (default, cheapest)", "30"}, {"60 (costs more)", "60"}});
	obs_properties_add_bool(p, "guard", "Put the stream first (end the last file if the stream lags)");
	obs_properties_add_bool(p, "switch_log", "Write a switching log (which camera was live or selected, and when)");

	obs_properties_add_bool(p, "multiview", "Record the multiview (all scenes in one picture: live in a red box, selected in a green box)");

	std::vector<Candidate> list;
	obs_enum_scenes(collect_scene, &list);
	obs_enum_sources(collect_source, &list);
	for (const Candidate &c : list) {
		obs_properties_add_bool(p, ("v_" + c.uuid).c_str(), c.name.c_str());
		if (c.audio)
			obs_properties_add_bool(p, ("s_" + c.uuid).c_str(), ("      own sound of " + c.name).c_str());
	}
	// A tick whose source is gone from this scene collection is shown, so that it can be unticked.
	if (obs_data_t *d = g_source ? obs_source_get_settings(g_source) : nullptr) {
		const std::string collection = current_collection();
		for (obs_data_item_t *it = obs_data_first(d); it; obs_data_item_next(&it)) {
			const char *key = obs_data_item_get_name(it);
			if (!key || strncmp(key, "v_", 2) != 0 || !obs_data_item_get_bool(it))
				continue;
			std::string uuid = key + 2;
			obs_source_t *src = obs_get_source_by_uuid(uuid.c_str());
			obs_source_release(src);
			if (src)
				continue;
			std::string name = obs_data_get_string(d, ("n_" + uuid).c_str());
			if (!name.empty() && obs_data_get_string(d, ("c_" + uuid).c_str()) == collection)
				obs_properties_add_bool(p, key, (name + " (not found)").c_str());
		}
		obs_data_release(d);
	}
	return p;
}

// `all`: the settings of this source itself (OBS has put the change into them already).
void source_update(void *data, obs_data_t *all)
{
	Store *store = (Store *)data;
	if (store->loading)
		return;
	{
		// The name and the scene collection of every tick, so that a source that is made again under its name is found.
		const std::string collection = current_collection();
		std::vector<std::pair<std::string, std::string>> names; // uuid, name
		for (obs_data_item_t *it = obs_data_first(all); it; obs_data_item_next(&it)) {
			const char *key = obs_data_item_get_name(it);
			if (!key || strncmp(key, "v_", 2) != 0 || !obs_data_item_get_bool(it))
				continue;
			if (obs_source_t *src = obs_get_source_by_uuid(key + 2)) {
				names.push_back({key + 2, obs_source_get_name(src)});
				obs_source_release(src);
			}
		}
		for (auto &n : names) {
			obs_data_set_string(all, ("n_" + n.first).c_str(), n.second.c_str());
			obs_data_set_string(all, ("c_" + n.first).c_str(), collection.c_str());
		}
	}
	save(store, all);
}

std::string start_with()
{
	obs_data_t *d = g_source ? obs_source_get_settings(g_source) : nullptr;
	std::string s = d ? obs_data_get_string(d, "start_with") : "record";
	obs_data_release(d);
	return s.empty() ? "record" : s;
}

// The scene collection has changed. The files ended with the old collection; a recording that was running starts again
// for the new one: always when it was running when the change began (also when it was started by hand, no OBS output has to
// be active), and when OBS's recording or stream that the files go with still runs. If it cannot start, the owner is told.
void restart_after_collection_change(const std::string &with)
{
	const bool resume = g_resume;
	g_resume = false;
	if (session::active())
		return;
	if (!resume) {
		if (!g_want)
			return;
		const bool still = (with == "record" && obs_frontend_recording_active()) || (with == "stream" && obs_frontend_streaming_active());
		if (!still) {
			g_want = false;
			return;
		}
	}
	LOG(LOG_INFO, "the scene collection changed while the files were recording: they start again");
	do_start(false, true);
}

void on_event(enum obs_frontend_event event, void *)
{
	if (event == OBS_FRONTEND_EVENT_TBAR_VALUE_CHANGED)
		return; // many a second while the bar moves; nothing here uses it
	// First of all: the stop below can take seconds, and the side panel reads and calls nothing any more.
	if (event == OBS_FRONTEND_EVENT_EXIT)
		ntj::dock::remove();
	// The switching log next: a scene collection change, a profile change and OBS closing must end its listening before
	// OBS frees its sources, and before the files are ended below.
	switchlog_obs::on_frontend_event((int)event);
	std::string with = start_with();
	switch (event) {
	case OBS_FRONTEND_EVENT_RECORDING_STARTED:
		g_record_on = true;
		push_outputs();
		if (with == "record") {
			g_want = true;
			if (!session::active())
				do_start(false);
		}
		break;
	case OBS_FRONTEND_EVENT_RECORDING_STOPPED:
		g_record_on = false;
		push_outputs();
		if (with == "record") {
			g_want = false;
			session::stop();
		}
		break;
	case OBS_FRONTEND_EVENT_STREAMING_STARTED:
		g_stream_on = true;
		push_outputs();
		if (with == "stream") {
			g_want = true;
			if (!session::active())
				do_start(false);
		}
		break;
	case OBS_FRONTEND_EVENT_STREAMING_STOPPED:
		g_stream_on = false;
		push_outputs();
		if (with == "stream") {
			g_want = false;
			session::stop();
		}
		break;
	case OBS_FRONTEND_EVENT_RECORDING_PAUSED:
	case OBS_FRONTEND_EVENT_RECORDING_UNPAUSED:
		blog(LOG_INFO, "[ntj-obs-capture] OBS's own recording was %s; the camera files keep running",
		     event == OBS_FRONTEND_EVENT_RECORDING_PAUSED ? "paused" : "resumed");
		break;
	case OBS_FRONTEND_EVENT_EXIT:
		g_want = false;
		g_resume = false;
		g_stream_on = g_record_on = false;
		push_outputs();
		session::stop_and_wait(8000);
		save_last_time(g_source);
		// no thread of the plugin touches libobs or opens a box from here on; what waits is shown at the next start
		session::begin_shutdown(unshown_file());
		break;
	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGING:
	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP:
		// Remember that files were recording: the next event (CLEANUP) finds none, and CHANGED starts them again.
		if (session::active())
			g_resume = true;
		session::stop_and_wait(8000);
		break;
	case OBS_FRONTEND_EVENT_PROFILE_CHANGING:
		// The files must be finished, and no reference to a source may stay behind. A profile change does not restart them.
		session::stop_and_wait(8000);
		break;
	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED:
		restart_after_collection_change(with);
		break;
	case OBS_FRONTEND_EVENT_FINISHED_LOADING:
		load_profile();
		show_unshown_from_last_time();
		break;
	case OBS_FRONTEND_EVENT_PROFILE_CHANGED:
		// OBS sends no PROFILE_CHANGING for a profile that is new, duplicated or renamed (OBSBasic_Profiles.cpp), so files that
		// were started by hand still record here (with OBS's own recording or stream running, its profile menu is locked). They go
		// on: they need nothing of the profile, and a recording must not end because the owner gave his profile another name.
		// "Start and stop with" of the new profile counts from now on.
		if (session::active())
			LOG(LOG_INFO, "the profile is another one now; the files that record go on");
		load_profile();
		break;
	case OBS_FRONTEND_EVENT_SCENE_CHANGED:
	case OBS_FRONTEND_EVENT_SCENE_LIST_CHANGED:
	case OBS_FRONTEND_EVENT_PREVIEW_SCENE_CHANGED:
	case OBS_FRONTEND_EVENT_STUDIO_MODE_ENABLED:
	case OBS_FRONTEND_EVENT_STUDIO_MODE_DISABLED:
		multiview::refresh();
		break;
	default:
		break;
	}
}

void menu_settings(void *)
{
	open_window();
}

void menu_toggle(void *)
{
	toggle();
}

void hotkey_cb(void *, obs_hotkey_id, obs_hotkey_t *, bool pressed)
{
	if (pressed)
		toggle();
}

void on_save(obs_data_t *save_data, bool saving, void *)
{
	if (g_hotkey == OBS_INVALID_HOTKEY_ID)
		return;
	if (saving) {
		obs_data_array_t *a = obs_hotkey_save(g_hotkey);
		obs_data_set_array(save_data, "ntj_capture_hotkey", a);
		obs_data_array_release(a);
	} else {
		obs_data_array_t *a = obs_data_get_array(save_data, "ntj_capture_hotkey");
		if (a) {
			obs_hotkey_load(g_hotkey, a);
			obs_data_array_release(a);
		}
	}
}

} // namespace

void register_source()
{
	obs_source_info info = {};
	info.id = kSourceId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = 0;
	info.get_name = source_name;
	info.create = source_create;
	info.destroy = source_destroy;
	info.get_defaults = source_defaults;
	info.get_properties = source_properties;
	info.update = source_update;
	obs_register_source(&info);
}

void start_by_hand()
{
	if (!session::active())
		do_start(true);
}

void stop_by_hand()
{
	g_want = false;
	session::stop();
}

void open_window()
{
	if (g_source)
		obs_frontend_open_source_properties(g_source);
}

bool panel_read(ntj_panel_state &out)
{
	PanelFacts facts;
	if (!session::panel_facts(facts))
		return false;
	const Store *s = store_of(g_source);
	facts.save_failed = s && s->save_failed;
	out = panel_state(facts, g_disk_time);
	return true;
}

Config current_config()
{
	return read_config();
}

std::string recording_folder()
{
	return base_dir();
}

void init()
{
	g_source = obs_source_create_private(kSourceId, "NTJ Capture", nullptr);
	obs_frontend_add_tools_menu_item("NTJ Capture settings", menu_settings, nullptr);
	obs_frontend_add_tools_menu_item("NTJ Capture start / stop", menu_toggle, nullptr);
	obs_frontend_add_event_callback(on_event, nullptr);
	obs_frontend_add_save_callback(on_save, nullptr);
	g_hotkey = obs_hotkey_register_frontend("ntj_capture_toggle", "NTJ Capture start / stop", hotkey_cb, nullptr);
	load_profile();
}

void shutdown()
{
	session::stop_and_wait(8000);
	session::stop_box_watch();
	obs_frontend_remove_event_callback(on_event, nullptr);
	obs_frontend_remove_save_callback(on_save, nullptr);
	if (g_hotkey != OBS_INVALID_HOTKEY_ID)
		obs_hotkey_unregister(g_hotkey);
	g_hotkey = OBS_INVALID_HOTKEY_ID;
	obs_source_release(g_source);
	g_source = nullptr;
}

} // namespace settings
} // namespace ntjc
