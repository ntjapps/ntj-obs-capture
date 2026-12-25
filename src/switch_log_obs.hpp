// The part of the switching log that listens to OBS (see switch_log.hpp for the log itself and docs/switch-log.md for the
// files). One Log for each session. While no Log exists nothing of this is connected to OBS: no signal handler, no thread,
// no memory.
//
// What it costs while a Log exists:
//  - nothing for each picture, nothing on a timer of its own, no thread of its own;
//  - work only when the operator (or a script) does something: a transition, a cut, a scene item shown or hidden, Studio
//    Mode, OBS's own recording or stream. Such a change takes one short lock and one queued task for OBS's destroy thread, which
//    walks the scene that is on air or selected. Nothing is walked inside a signal of libobs (OBS could lock up) and nothing on
//    OBS's user interface thread (it would wait for the renderer), except once at the start and at the end (see
//    switch_log_obs.cpp);
//  - nothing waits for a disk on OBS's user interface, video or audio thread. The files are written by tick() and end(),
//    which the session calls from its own thread that wakes once a second anyway;
//  - a failure of the log (full disk, no permission) gives one line in OBS's log and nothing else: the files of the
//    cameras and the stream are never held up or ended because of it.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "switch_log.hpp"

namespace ntjc {
namespace switchlog_obs {

struct State; // what listens (switch_log_obs.cpp)

struct Params {
	std::vector<switchlog::Item> items; // the items of the session: uuid, name, scene or not
	std::string folder;                 // the folder of the recording (only used by tick() and end())
	std::string plugin_version;
	bool streaming = false, recording = false; // OBS's own outputs, as the session knows them
};

class Log {
public:
	// Starts listening. Call it from where the session is made (OBS's user interface thread or the hotkey thread); it makes
	// no file. Returns null when there is nothing to log (no items).
	static std::unique_ptr<Log> begin(const Params &params);
	// Does not write anything (see end()).
	~Log();
	Log(const Log &) = delete;
	Log &operator=(const Log &) = delete;

	// The first picture of the file of an item is known (from the place that writes start-times.txt).
	void file_started(const switchlog::File &file);
	// The file of an item has ended (stop, a failure, the disk), `ago_ns` nanoseconds ago (the session notices it a moment
	// after it happened). `lost`: pictures the encoder had no room for.
	void file_ended(const std::string &uuid, const std::string &reason, uint64_t pictures, uint64_t lost, uint64_t ago_ns = 0);
	// From the session's thread, once the folder of the recording exists (the session makes it on its own thread, after begin()).
	// Until then tick() writes nothing and end() makes no file. The folder of Params, if it has one, is replaced.
	void set_folder(const std::string &folder);
	// From the session's thread, once a second: takes up what changed while nobody looked, and writes the new lines.
	void tick();
	// Stops listening at once (any thread, cheap, idempotent): no signal stays connected and no reference to a source stays.
	// The session calls it when the stop is asked, so that a recording that starts again at once has the signals to itself.
	void stop_listening();
	// From the session's thread, when the files are closed: stops listening, writes the last lines and switch-segments.csv.
	// `write` false (a disk that hangs): nothing is written.
	void end(bool write);

private:
	explicit Log(std::shared_ptr<State> state, std::string folder);

	std::shared_ptr<State> s_;
	std::string folder_;
	struct Out;
	std::unique_ptr<Out> out_;
	bool ended_ = false;
};

// At load, on OBS's user interface thread: remembers that thread (the frontend's functions are only called on it).
void init();
// OBS's frontend events (settings.cpp's on_event, first thing). Cheap for every event that does not matter; the T-bar's
// value (many events a second) returns at once.
void on_frontend_event(int event);
// The task for the event loop of OBS's user interface thread (what only that thread can read, and what can only be read after the
// call that sent a signal has returned).
void run_pending_ui_work();

// For the tests.
struct Stats {
	uint64_t walks = 0;       // walks of a scene made so far (all logs)
	uint64_t work_ns = 0;     // time the walker has used so far (all logs)
	uint64_t call_ns = 0;     // time inside the signals and events, on the threads of OBS that called (all logs)
	bool listening = false;   // a log is connected to OBS's signals
	size_t connections = 0;   // scenes and sources whose signals are connected
};
Stats stats();

} // namespace switchlog_obs
} // namespace ntjc
