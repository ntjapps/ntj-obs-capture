// The plugin's side of the side panel: it loads the panel DLL that lies next to the plugin and hands its widget to
// OBS's Docks menu. All logic stays in the plugin; the panel only draws what `read` gives and calls the rest.
#pragma once

#include "ntj_panel_api.h"

namespace ntj {
namespace dock {

struct Spec {
	const char *id = nullptr; // OBS stores the place of the dock under it: never change it
	const char *title = nullptr;
	int32_t (*read)(void *ctx, ntj_panel_state *out) = nullptr;
	void (*start)(void *ctx) = nullptr;
	void (*stop)(void *ctx) = nullptr;
	void (*open_settings)(void *ctx) = nullptr;
	void *ctx = nullptr;
};

// From obs_module_post_load, on OBS's window thread: loads "<module>-panel" from the folder of the plugin. False when
// there is no panel or it does not fit; the plugin then works as without one.
bool add(const Spec &spec);

// First thing on OBS_FRONTEND_EVENT_EXIT: after it OBS calls no frontend function for us any more, and OBS deletes
// the dock and its widget here. Does nothing without a dock. The DLL stays loaded.
void remove();

bool added();

} // namespace dock
} // namespace ntj
