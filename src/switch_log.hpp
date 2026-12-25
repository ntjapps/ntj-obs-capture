// The switching log of a recording: which camera or scene was live, which was only selected, and when.
// Pure logic, no libobs and no files, so that the unit tests run without OBS. The part that listens to OBS is
// switch_log_obs.cpp; the session's own thread writes what take_lines() returns, so nothing here waits for a disk.
//
// Words: "program" is the scene in OBS's program picture (it goes to the stream and to OBS's recording when these run).
// "preview" is the scene selected in Studio Mode that is not (yet) in the program. Exactly one scene is the program at
// any time: with a fade the new scene counts as the program from the start of the transition, and the row says how long
// the transition took.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ntjc {
namespace switchlog {

// One recorded item (a tick in the settings): a camera, a source or a scene.
struct Item {
	std::string uuid;
	std::string name;
	bool scene = false;
};

// The file of an item, once its first picture is in it. All times are OBS's clock (os_gettime_ns).
struct File {
	std::string uuid;      // of the item
	std::string file;      // name in the folder, without the path
	uint64_t first_ns = 0; // time of picture 0
	uint32_t fps_num = 30, fps_den = 1;
	uint32_t cx = 0, cy = 0;
};

// What one side (program or preview) shows.
struct Look {
	std::string scene_uuid;
	std::string scene_name;
	std::vector<std::string> visible; // uuids of recorded items that are visible in this scene, itself included
};

struct Start {
	uint64_t ns = 0;       // OBS's clock
	std::string utc;       // the same moment as wall clock, "2026-12-24T09:15:02.123Z"
	std::string plugin_version, obs_version, collection;
	std::vector<Item> items;
	bool studio_mode = false;
	bool streaming = false, recording = false; // OBS's own outputs
};

// All functions may be called from any thread: one short lock, no file, no wait, no work for each picture.
// Times that go backwards are raised to the last one. After finish() everything else does nothing.
class Recorder {
public:
	explicit Recorder(Start start);
	~Recorder();
	Recorder(const Recorder &) = delete;
	Recorder &operator=(const Recorder &) = delete;

	// The same look again changes nothing and writes nothing.
	void program(uint64_t ns, const Look &look, const std::string &transition, uint32_t transition_ms);
	void transition_ended(uint64_t ns);
	void preview(uint64_t ns, const Look &look);
	void studio_mode(uint64_t ns, bool on); // off: there is no preview any more
	void on_air(uint64_t ns, bool streaming, bool recording);
	// OBS's own recording, so that the program file can be lined up with the camera files. `file` without the path.
	void program_file(uint64_t ns, const std::string &file);
	void file_started(const File &file);
	void file_ended(uint64_t ns, const std::string &uuid, const std::string &reason, uint64_t pictures, uint64_t lost);

	// switch-log.jsonl: the new lines since the last call ("" if none). Every line is a complete JSON object.
	std::string take_lines();
	bool has_lines() const; // cheap
	// switch-segments.csv: ends everything that is open at `ns` (when the log stopped listening; it may be before the last
	// file_ended) and returns the whole table.
	std::string finish(uint64_t ns);

private:
	struct Impl;
	std::unique_ptr<Impl> d_;
};

constexpr size_t kMaxPendingBytes = 4u << 20; // lines nobody fetched; more are dropped and counted, with a line that says so
constexpr size_t kMaxSegments = 100000;

} // namespace switchlog
} // namespace ntjc
