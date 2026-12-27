// One recording session: the items, their encoders and files, the shared sound, and the thread that looks after them.
// The thread exists only while something is recorded.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "logic.hpp"

namespace ntjc {

struct ItemDef {
	std::string uuid;
	bool sound = false;
};

struct Config {
	std::string codec = "h264";    // h264 | hevc (hevc only with a GPU encoder)
	std::string encoder = "auto";  // auto | software
	std::string quality = "normal";
	uint32_t limit = 720;          // short side; 0 = the size of the source
	uint32_t fps = 30;             // 30 | 60
	bool guard = true;
	bool multiview = false;        // one more file: the multiview (src/multiview.hpp)
	bool switch_log = true;        // write switch-log.jsonl and switch-segments.csv next to the files
	int stop_wait_s = 5;           // how long a file may take to finish before it is ended by force
	bool debug_lag = false;        // tests: pretend that the main output lags
	std::string debug_fail_item;   // tests: the encoder of the item with this name does not exist
	std::string debug_output_id;   // tests: another output instead of mp4_output (one whose file does not finish)
	std::vector<ItemDef> items;
	std::vector<std::string> missing; // names of ticked items that are not in this scene collection any more
	size_t foreign = 0;               // ticks that belong to another scene collection (not recorded, but they exist)
};

// What one file does now, for the settings window's status, the doctor and the tests.
struct FileHealth {
	std::string name;
	bool recording = false;
	bool canvas = false;
	bool multiview = false; // the plugin's own multiview, not a scene that has this name
	uint64_t bytes = 0;
	uint64_t lost = 0, slots = 0; // pictures the encoder had no room for, and pictures due, since the file started
	bool losing = false;          // losing pictures now
	bool ever_lost = false;       // was losing at some time
};
struct Health {
	bool active = false;       // files are recorded and not being stopped
	double seconds = 0;        // since the session started
	std::vector<FileHealth> files;
};

namespace session {

// The private source that draws a scene or source into the canvas of its file. Register it once at load.
void register_view_source();

// Returns "" or the reason why nothing was started (the caller logs it). Returns at once; the files start a moment later.
std::string start(const Config &config, const std::string &base_dir);
// Ends all files in the background. Does not wait.
void stop();
// Ends all files and waits (OBS exit, scene collection change).
void stop_and_wait(int timeout_ms);
// True while files are recorded and not being stopped. Files that are still being finished do not count: a new session
// may start next to them.
bool active();
// What OBS does now, from its events and at the start. The guard looks at OBS's main video only while it streams or
// records, and ends files only while it streams.
void set_obs_outputs(bool streaming, bool recording);
void get_obs_outputs(bool &streaming, bool &recording);
// Text for the settings window.
std::string status();
// The facts behind it. Cheap; takes only the session's locks.
Health health();
// For the side panel: the same facts without the folder, without joining a thread and without waiting for a lock. False
// when another thread has one just now.
bool panel_facts(PanelFacts &facts);
// The last message of a session that ended by itself (full disk, stream first), "" if none.
std::string last_message();
void set_message(const std::string &text);
// Log and, on Windows, a message box that does not block. While OBS streams no box is opened over the screen (the taskbar
// entry flashes, the text is in the status and the log, and the box comes when the stream has ended), unless the text
// answers something the owner just did (`answers_owner`: a menu entry, a hotkey, a button). `in_log`: the caller has written it
// to the log already.
void notify(const std::string &text, bool answers_owner = false, bool in_log = false);
// Ends the thread that waits for the end of a stream to show a held box. Part of begin_shutdown; also for the unload.
void stop_box_watch();
// OBS is closing (its exit event): from now on no thread of this plugin that outlives the event touches libobs, no box is
// opened, and the texts that still wait for a box are written to `unshown_path` (the settings show them at the next start
// of OBS, so that a lost file is still told). Call it after stop_and_wait.
void begin_shutdown(const std::string &unshown_path);

} // namespace session
} // namespace ntjc
