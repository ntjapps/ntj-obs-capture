// A small stand-in for libobs-frontend-api. Without OBS's window the real library returns nothing, so the headless
// tests load this one in its place (same soname). It implements the functions that the plugin uses, keeps the
// callbacks, and lets the test fire events, press menu items and read what the plugin registered.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <obs-frontend-api.h>
#include <obs.h>
#include <util/bmem.h>
#include <util/config-file.h>

namespace {

struct MenuItem {
	std::string name;
	obs_frontend_cb cb;
	void *data;
};
struct EventCb {
	obs_frontend_event_cb cb;
	void *data;
};
struct SaveCb {
	obs_frontend_save_cb cb;
	void *data;
};

std::vector<MenuItem> g_menu;
std::vector<EventCb> g_events;
std::vector<SaveCb> g_saves;
std::string g_profile_path;
config_t *g_config = nullptr;
config_t *g_user_config = nullptr;
obs_source_t *g_props_source = nullptr;
int g_props_opened = 0;
bool g_streaming = false, g_recording = false;
std::string g_collection = "Test collection";
bool g_studio = false;
obs_source_t *g_preview = nullptr; // a reference that the test gave
int g_transition_ms = 300;
std::string g_last_recording;

struct Dock {
	std::string id, title;
	void *widget;
};
std::vector<Dock> g_docks;
std::string g_used_dock_id; // a dock that somebody else made
bool g_exited = false;      // OBS has sent EXIT: its frontend answers no dock call any more
int g_dock_errors = 0;
void (*g_dock_log)(const char *) = nullptr;

} // namespace

extern "C" {

EXPORT void obs_frontend_add_tools_menu_item(const char *name, obs_frontend_cb callback, void *private_data)
{
	g_menu.push_back({name, callback, private_data});
}

EXPORT void obs_frontend_add_event_callback(obs_frontend_event_cb callback, void *private_data)
{
	g_events.push_back({callback, private_data});
}

EXPORT void obs_frontend_remove_event_callback(obs_frontend_event_cb callback, void *private_data)
{
	for (size_t i = 0; i < g_events.size(); i++) {
		if (g_events[i].cb == callback && g_events[i].data == private_data) {
			g_events.erase(g_events.begin() + (long)i);
			return;
		}
	}
}

EXPORT void obs_frontend_add_save_callback(obs_frontend_save_cb callback, void *private_data)
{
	g_saves.push_back({callback, private_data});
}

EXPORT void obs_frontend_remove_save_callback(obs_frontend_save_cb callback, void *private_data)
{
	for (size_t i = 0; i < g_saves.size(); i++) {
		if (g_saves[i].cb == callback && g_saves[i].data == private_data) {
			g_saves.erase(g_saves.begin() + (long)i);
			return;
		}
	}
}

EXPORT char *obs_frontend_get_current_profile_path(void)
{
	return g_profile_path.empty() ? nullptr : bstrdup(g_profile_path.c_str());
}

EXPORT obs_output_t *obs_frontend_get_streaming_output(void)
{
	return nullptr;
}

EXPORT config_t *obs_frontend_get_profile_config(void)
{
	return g_config;
}

EXPORT bool obs_frontend_streaming_active(void)
{
	return g_streaming;
}

EXPORT bool obs_frontend_recording_active(void)
{
	return g_recording;
}

EXPORT char *obs_frontend_get_current_scene_collection(void)
{
	return bstrdup(g_collection.c_str());
}

EXPORT bool obs_frontend_preview_program_mode_active(void)
{
	return g_studio;
}

EXPORT obs_source_t *obs_frontend_get_current_preview_scene(void)
{
	return g_studio ? obs_source_get_ref(g_preview) : nullptr;
}

EXPORT void obs_frontend_get_scenes(struct obs_frontend_source_list *sources)
{
	obs_enum_scenes(
		[](void *p, obs_source_t *s) {
			if (obs_source_t *ref = obs_source_get_ref(s))
				da_push_back(((obs_frontend_source_list *)p)->sources, &ref);
			return true;
		},
		sources);
}

EXPORT config_t *obs_frontend_get_user_config(void)
{
	if (!g_user_config) {
		config_open_string(&g_user_config, "");
		config_set_default_bool(g_user_config, "BasicWindow", "MultiviewDrawNames", true);
		config_set_default_bool(g_user_config, "BasicWindow", "MultiviewDrawAreas", true);
	}
	return g_user_config;
}

EXPORT int obs_frontend_get_transition_duration(void)
{
	return g_transition_ms;
}

EXPORT char *obs_frontend_get_last_recording(void)
{
	return bstrdup(g_last_recording.c_str());
}

EXPORT void obs_frontend_open_source_properties(obs_source_t *source)
{
	g_props_source = source;
	g_props_opened++;
}

EXPORT bool obs_frontend_add_dock_by_id(const char *id, const char *title, void *widget)
{
	if (g_exited)
		g_dock_errors++;
	if (g_exited || g_used_dock_id == id)
		return false;
	for (const Dock &d : g_docks)
		if (d.id == id)
			return false;
	g_docks.push_back({id, title, widget});
	if (g_dock_log)
		g_dock_log("add_dock");
	return true;
}

EXPORT void obs_frontend_remove_dock(const char *id)
{
	if (g_exited)
		g_dock_errors++;
	size_t i = 0;
	while (i < g_docks.size() && g_docks[i].id != id)
		i++;
	if (i == g_docks.size())
		g_dock_errors++;
	else
		g_docks.erase(g_docks.begin() + (long)i);
	if (g_dock_log)
		g_dock_log("remove_dock");
}

// ---- for the test

EXPORT void fake_set_dock_log(void (*fn)(const char *))
{
	g_dock_log = fn;
}

EXPORT void fake_use_dock_id(const char *id)
{
	g_used_dock_id = id;
}

EXPORT int fake_dock_count(void)
{
	return (int)g_docks.size();
}

// "id|title" of a dock
EXPORT void fake_dock(int index, char *text, int size)
{
	if (index >= 0 && index < (int)g_docks.size())
		std::snprintf(text, (size_t)size, "%s|%s", g_docks[(size_t)index].id.c_str(), g_docks[(size_t)index].title.c_str());
}

EXPORT int fake_dock_errors(void)
{
	return g_dock_errors;
}

// OBS has sent EXIT and gone past it
EXPORT void fake_exited(void)
{
	g_exited = true;
}

EXPORT void fake_set_profile(const char *profile_dir, const char *config_file, const char *mode, const char *simple_dir,
			     const char *adv_dir)
{
	g_profile_path = profile_dir;
	if (g_config)
		config_close(g_config);
	g_config = nullptr;
	if (config_open(&g_config, config_file, CONFIG_OPEN_ALWAYS) != CONFIG_SUCCESS)
		return;
	config_set_string(g_config, "Output", "Mode", mode);
	config_set_string(g_config, "SimpleOutput", "FilePath", simple_dir);
	config_set_string(g_config, "AdvOut", "RecFilePath", adv_dir);
}

EXPORT void fake_fire_event(int event)
{
	std::vector<EventCb> copy = g_events;
	for (auto &e : copy)
		e.cb((obs_frontend_event)event, e.data);
}

EXPORT bool fake_menu(const char *name)
{
	for (auto &m : g_menu) {
		if (m.name == name) {
			m.cb(m.data);
			return true;
		}
	}
	return false;
}

EXPORT int fake_menu_count(void)
{
	return (int)g_menu.size();
}

EXPORT int fake_event_callbacks(void)
{
	return (int)g_events.size();
}

EXPORT int fake_save_callbacks(void)
{
	return (int)g_saves.size();
}

EXPORT void fake_save(obs_data_t *data, bool saving)
{
	for (auto &s : g_saves)
		s.cb(data, saving, s.data);
}

EXPORT obs_source_t *fake_properties_source(void)
{
	return g_props_source;
}

EXPORT int fake_properties_opened(void)
{
	return g_props_opened;
}

EXPORT void fake_set_active(bool streaming, bool recording)
{
	g_streaming = streaming;
	g_recording = recording;
}

EXPORT void fake_set_collection(const char *name)
{
	g_collection = name;
}

EXPORT void fake_set_studio(bool on)
{
	g_studio = on;
}

// The preview scene of Studio Mode. The stand-in takes its own reference.
EXPORT void fake_set_preview(obs_source_t *scene)
{
	obs_source_t *keep = obs_source_get_ref(scene);
	obs_source_release(g_preview);
	g_preview = keep;
}

EXPORT void fake_set_transition_duration(int ms)
{
	g_transition_ms = ms;
}

EXPORT void fake_set_last_recording(const char *path)
{
	g_last_recording = path;
}

EXPORT void fake_reset(void)
{
	obs_source_release(g_preview);
	g_preview = nullptr;
	g_studio = false;
	if (g_config)
		config_close(g_config);
	g_config = nullptr;
	if (g_user_config)
		config_close(g_user_config);
	g_user_config = nullptr;
}

} // extern "C"
