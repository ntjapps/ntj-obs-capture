// What "Measure this PC" would encode, and whether it may run. No libobs calls in here.
#pragma once

#include <string>
#include <vector>

#include "encoders.hpp"
#include "model.hpp"
#include "section.hpp"

namespace ntj::doctor {

// A size that would take more memory than a test may use (it makes 6 pictures of it). Sizes come from other DLLs.
constexpr double kMaxMeasuredPixels = 3840.0 * 2160.0;

struct Timing {
	int baseline_ms = 1000;   // listening to the PC while it does nothing, to subtract it later
	int config_ms = 2000;     // encoding of one workload's setting
	int trial_ms = 1500;      // trying one hardware encoder
	int overhead_ms = 300;    // opening and closing an encoder, per step
	int budget_ms = 18000;    // what a plan may add up to
	int hard_limit_ms = 20000; // the run stops here whatever is left
};

struct MeasureConfig {
	Encoder encoder = Encoder::X264;
	std::string preset;
	int width = 1280;
	int height = 720;
	int fps = 30;
	int threads = 0;
	int bitrate_kbps = 6000;
	std::string rate_control; // as in the workload; empty is cbr
	int quality = 0;
	int bframes = -1;
	std::string profile;
	bool trial = false; // tries an encoder that no workload uses
	std::string label;  // for the progress text
};

// The pictures that are being received now, and the first plugin that receives one.
struct Receiving {
	int pictures = 0;
	std::string plugin;
};

struct MeasurePlan {
	Timing timing;
	Receiving receiving; // when the plan was made
	std::vector<MeasureConfig> configs;
	int left_out = 0; // steps that did not fit into the time budget
};

EncodeSetup setup_of(const MeasureConfig &c);

// The name of the first plugin whose section says that it works now ("NTJ Vertical"), or "". Receiving does not
// count: a camera that is kept ready is received all the time, so measuring would never be possible.
std::string working_plugin(const std::vector<SectionEntry> &sections);

Receiving receiving_now(const std::vector<SectionEntry> &sections);

// What the window says after a measurement that ran next to received cameras, or "".
std::string receiving_note(const Receiving &receiving);

// A reason why measuring must not start now, or "".
std::string refusal_reason(const Model &m);

// The steps, trials of the hardware encoders first, then the settings of the plugins' encode workloads (each
// setting once), then a reference of x264 when none of them uses x264. At most what fits in timing.budget_ms.
MeasurePlan plan_measurement(const Model &m, const Timing &timing = Timing());

// Time that the whole plan is expected to take.
int planned_ms(const MeasurePlan &p);

} // namespace ntj::doctor
