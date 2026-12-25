// NTJ Doctor: one entry in OBS's Tools menu for as many of the NTJ plugins as are installed. This file is the
// whole interface of the module in src/doctor/. The module is copied unchanged into every plugin; everything
// that belongs to one plugin stays outside it, in the plugin's section provider. See docs/doctor.md.
//
// A plugin calls, in its module functions:
//   obs_module_load       ntj::doctor::register_provider(...)
//   obs_module_post_load  ntj::doctor::post_load()
//   obs_module_unload     ntj::doctor::unload()
// and exports obs_module_post_load and obs_module_unload.
#pragma once

#include <functional>
#include <string>

#include "measure_plan.hpp"

namespace ntj::doctor {

// The version of this module's code. The plugin whose copy has the highest number owns the menu entry.
constexpr int kVersion = 2;

struct Provider {
	std::string plugin; // "mcam", "vertical" or "capture"
	int version = kVersion;
	// Returns the section as JSON (section_to_json). Called on the OBS user interface thread, only while the
	// doctor window is opened or refreshed. May be called with no plugin work going on.
	std::function<std::string()> section;
};

// Makes the plugin known to the doctor: two procedures in OBS's global procedure handler, and the private source
// that carries the window. Costs nothing while the window is closed. Returns false (and logs why) when the
// plugin name is not one of the known three or is registered twice.
bool register_provider(const Provider &provider);

// Adds the menu entry when this plugin's copy owns it.
void post_load();

// Ends measurements and waits for their threads. Only the user interface and the procedures remain, and those
// end with OBS.
void unload();

// For tests: the times of "Measure this PC" of this copy of the module.
Timing &measure_timing();

} // namespace ntj::doctor
