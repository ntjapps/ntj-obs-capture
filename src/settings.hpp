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

} // namespace settings
} // namespace ntjc
