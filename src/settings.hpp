// The settings window (the properties of a private source), the file in the profile folder, the Tools menu,
// the hotkey, and OBS's events.
#pragma once

#include <string>

#include "session.hpp"

namespace ntjc {
namespace settings {

void register_source();
void init();     // menu, events, hotkey
void shutdown(); // stops a recording, removes everything

// For the doctor: what a recording would use now (the choices, the ticked items of this scene collection), and the folder
// OBS records into. Called on OBS's user interface thread, only while the doctor's window is open.
Config current_config();
std::string recording_folder();

// What the Tools menu, the hotkey, the buttons of the settings window and the side panel call. OBS's window thread.
void start_by_hand(); // does nothing while files are recorded
void stop_by_hand();
void open_window();
// What the side panel shows. Never waits: false leaves the panel as it is. OBS's window thread.
bool panel_read(ntj_panel_state &out);

} // namespace settings
} // namespace ntjc
