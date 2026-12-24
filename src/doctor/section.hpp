// The section that a plugin gives to the doctor (contract version 1, see docs/doctor.md), the strict reader for
// sections that come from another DLL, and the writer for a plugin's own section. No libobs calls in here.
#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace ntj::doctor {

constexpr int kContract = 1;

// The plugins that know each other, in the order that decides a tie for the menu entry.
const std::vector<std::string> &known_plugins();
bool is_known_plugin(const std::string &name);

enum class Kind { Encode, Compose, Canvas, Receive, Send };
enum class Encoder { None, X264, QuickSync, Nvenc, Amf };
enum class Level { Ok, Advice, Warning };

const char *kind_name(Kind k);
const char *encoder_name(Encoder e); // "x264", "quicksync", "nvenc", "amf", "" for None
std::optional<Kind> parse_kind(const std::string &s);
std::optional<Encoder> parse_encoder(const std::string &s);
const char *level_name(Level l);

// One kind of work that the plugin does or would do, with its numbers as the plugin has configured them.
//   encode   a video encoder: count encoders of this picture size and rate
//   compose  a picture made in memory from one that OBS already has
//   canvas   an extra canvas that draws sources again
//   receive  a picture that arrives from outside and is decoded
//   send     a picture that OBS already has, compressed and sent over the local network with NDI
struct Workload {
	Kind kind = Kind::Encode;
	std::string label;
	int count = 1;
	int width = 0;
	int height = 0;
	double fps = 0;
	Encoder encoder = Encoder::None;
	std::string preset; // the name that the encoder itself uses
	int threads = 0;    // 0: the encoder decides
	int bitrate_kbps = 0;
	// What the plugin really sets, so that a figure is only called "measured" for the same setting. All optional.
	std::string rate_control; // cbr (the default), crf, cqp or icq; empty is cbr
	int quality = 0;          // the value of crf, cqp or icq; 0: the encoder's own default
	int bframes = -1;         // -1: the encoder's own default
	std::string profile;      // high, main, baseline; empty: the encoder's own default
	// What the plugin takes when this hardware encoder is missing or does not work. None means x264, with
	// `fallback_preset`; without a preset the doctor assumes one and says so. `no_fallback` (JSON: "fallback_encoder":
	// "none") means the plugin takes nothing: it does not start, and the doctor counts no load for it.
	Encoder fallback_encoder = Encoder::None;
	std::string fallback_preset;
	bool no_fallback = false;
	bool active = false; // true while it runs now
};

struct Note {
	Level level = Level::Advice;
	std::string text;
};

struct Section {
	std::string plugin; // mcam, vertical or capture
	std::string plugin_version;
	int contract = kContract;
	std::string state; // one plain sentence
	std::vector<Workload> workloads;
	std::optional<double> network_up_kbps;   // absent: not known; 0: nothing goes out
	std::optional<double> network_down_kbps; // absent: not known; 0: nothing comes in
	double disk_kb_per_s = 0;     // 0: not given
	std::string disk_path;        // where the plugin writes; only the drive is ever shown
	std::optional<double> measured_cpu_cores; // only while the plugin works: processor time per second, 1 = one core
	std::vector<Note> notes;
};

constexpr size_t kMaxSectionBytes = 64 * 1024;
constexpr size_t kMaxWorkloads = 16;
constexpr size_t kMaxNotes = 12;
constexpr size_t kMaxLabel = 48;
constexpr size_t kMaxNote = 240;
constexpr size_t kMaxState = 200;
constexpr size_t kMaxVersion = 24;
constexpr size_t kMaxPreset = 24;
constexpr size_t kMaxPath = 260;

struct ParseResult {
	bool ok = false;
	std::string error; // why the whole section was refused
	Section section;
	std::vector<std::string> problems; // parts that were left out; for the log only
};

// Reads the text of a section that `expected_plugin` was asked for. Every field is checked: types, ranges,
// text length and characters. A field of the wrong type or outside its range is left out; a workload of an
// unknown kind is dropped; unknown fields are ignored. The section is refused only when it is not JSON, too
// big, names another plugin, or has no contract number.
ParseResult parse_section(const std::string &text, const std::string &expected_plugin);

// The text a plugin gives to the doctor. Parses again with parse_section to the same values.
std::string section_to_json(const Section &s);

} // namespace ntj::doctor
