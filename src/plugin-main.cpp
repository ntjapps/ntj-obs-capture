#include <obs-module.h>

#include "version.hpp"

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("ntj-obs-capture", "en-US")

MODULE_EXPORT const char *obs_module_name(void)
{
	return "NTJ Capture";
}

MODULE_EXPORT const char *obs_module_description(void)
{
	return "Records chosen sources and scenes to files of their own.";
}

bool obs_module_load(void)
{
	blog(LOG_INFO, "[ntj-obs-capture] version %s loaded", NTJ_PLUGIN_VERSION);
	return true;
}
