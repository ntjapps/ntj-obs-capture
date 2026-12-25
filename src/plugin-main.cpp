#include <obs-module.h>

#include "doctor/doctor.hpp"
#include "doctor_section.hpp"
#include "frame_tap.hpp"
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

bool obs_module_load(void)
{
	ntjc::switchlog_obs::init(); // remembers OBS's user interface thread
	ntjc::FrameTap::register_filter();
	ntjc::session::register_view_source();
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
	ntj::doctor::post_load();
}

void obs_module_unload(void)
{
	ntj::doctor::unload();
	ntjc::settings::shutdown();
}
