#include <obs-module.h>

#include "dock/dock_host.hpp"
#include "doctor/doctor.hpp"
#include "doctor_section.hpp"
#include "frame_tap.hpp"
#include "multiview.hpp"
#include "session.hpp"
#include "settings.hpp"
#include "switch_log_obs.hpp"
#include "version.hpp"

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("ntj-obs-capture", "en-US")

MODULE_EXPORT const char *obs_module_name(void)
{
	return "NTJ Capture";
}

MODULE_EXPORT const char *obs_module_description(void)
{
	return "Records chosen sources and scenes to files of their own, at very low cost.";
}

// The side panel calls what the settings window calls. No exception may reach it: it is built by another compiler.
static int32_t panel_read(void *, ntj_panel_state *out)
{
	try {
		return ntjc::settings::panel_read(*out) ? 1 : 0;
	} catch (...) {
		return 0;
	}
}

static void panel_call(void (*what)())
{
	try {
		what();
	} catch (...) {
		blog(LOG_WARNING, "[ntj-obs-capture] a button of the side panel failed");
	}
}

static void add_panel()
{
	ntj::dock::Spec panel;
	panel.id = "ntj-obs-capture-panel"; // OBS stores the place of the dock under it: never change it
	panel.title = "NTJ ISO recorder";
	panel.read = panel_read;
	panel.start = [](void *) { panel_call(ntjc::settings::start_by_hand); };
	panel.stop = [](void *) { panel_call(ntjc::settings::stop_by_hand); };
	panel.open_settings = [](void *) { panel_call(ntjc::settings::open_window); };
	ntj::dock::add(panel);
}

bool obs_module_load(void)
{
	ntjc::switchlog_obs::init(); // remembers OBS's user interface thread
	ntjc::FrameTap::register_filter();
	ntjc::session::register_view_source();
	ntjc::multiview::register_source();
	ntjc::settings::register_source();
	ntjc::settings::init();
	// The NTJ Doctor: two procedures and a private source; nothing runs while its window is closed.
	ntj::doctor::Provider doctor;
	doctor.plugin = "capture";
	doctor.section = [] { return ntjc::doctor_section_json(); };
	ntj::doctor::register_provider(doctor);
	blog(LOG_INFO, "[ntj-obs-capture] version %s loaded", NTJ_PLUGIN_VERSION);
	return true;
}

MODULE_EXPORT void obs_module_post_load(void)
{
	add_panel(); // here OBS can still give the dock the place that it had
	ntj::doctor::post_load();
}

void obs_module_unload(void)
{
	ntj::doctor::unload();
	ntjc::settings::shutdown();
}
