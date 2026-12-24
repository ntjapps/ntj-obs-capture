// A small stand-in for libobs-frontend-api. Without OBS's window the real library returns nothing, so the headless
// tests load this one in its place (same soname). It implements the functions that the plugin uses, keeps the
// callbacks, and lets the test fire events, press menu items and read what the plugin registered.
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <obs-frontend-api.h>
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
obs_source_t *g_props_source = nullptr;
int g_props_opened = 0;
bool g_streaming = false, g_recording = false;
std::string g_collection = "Test collection";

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

EXPORT void obs_frontend_open_source_properties(obs_source_t *source)
{
	g_props_source = source;
	g_props_opened++;
}

// ---- for the test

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

EXPORT void fake_reset(void)
{
	if (g_config)
		config_close(g_config);
	g_config = nullptr;
}

} // extern "C"
