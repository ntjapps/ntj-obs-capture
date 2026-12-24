// The one-line answer: Fine, Tight or Too much for this PC, with the most useful single advice.
// No libobs calls in here.
#pragma once

#include <string>
#include <vector>

#include "estimate.hpp"
#include "model.hpp"

namespace ntj::doctor {

enum class Verdict { Fine, Tight, TooMuch };

const char *verdict_title(Verdict v); // "Fine", "Tight", "Too much for this PC"

// Limits, in percent of the whole processor or of the time of one frame.
constexpr double kTightPercent = 70;
constexpr double kTooMuchPercent = 90;
constexpr double kLaggedTightPercent = 1;
constexpr double kLaggedTooMuchPercent = 5;
constexpr double kRenderTightPercent = 70;
constexpr double kRenderTooMuchPercent = 100;
constexpr double kDroppedTightPercent = 1;
constexpr double kDroppedTooMuchPercent = 5;
constexpr int kMinFramesToJudge = 120;

// What a reason is about, so that the advice fits it: a processor saving does not help a full disk.
// Lagged frames and slow drawing are processor reasons too.
enum class Cause { Processor, Disk, Network, Plugin, Obs, Unusable };

struct Reason {
	Cause cause = Cause::Processor;
	Verdict severity = Verdict::Tight;
	std::string text;   // plain, without a full stop at the end
	std::string action; // what to do about it; empty for the processor, which has savings to choose from
};

struct Judgement {
	Verdict verdict = Verdict::Fine;
	std::string headline;        // the verdict's title; "Fine as far as it is known" when something could not be counted
	std::string advice;          // the most useful single advice for the worst reason; never empty
	double now_percent = -1;       // the processor reading as share of what the processor can do (see work_percent); -1 when unknown
	double projected_percent = -1; // now_percent plus what would be added; -1 when unknown
	std::vector<std::string> reasons; // short plain reasons for a verdict that is not Fine, the worst first
	std::vector<Reason> causes;       // the same with their kind
	std::vector<std::string> unknowns; // what could not be counted, as plain sentences
};

// OBS counts lagged and skipped frames from its start. Hours of idle time hide a problem of the last minutes, and
// the start of OBS counts as one. So the verdict looks at the change over the last few seconds instead.
struct FrameReading {
	int64_t at_ms = 0;
	uint32_t total = 0;
	uint32_t lagged = 0;
	uint32_t skipped = 0;
};

constexpr int kRecentMinMs = 10000;
// A reference older than this is dropped: the change since then would hide ten bad minutes in hours of calm.
constexpr int kRecentMaxMs = 60000;

class FrameHistory {
public:
	// Adds a reading and fills the recent_* fields of `obs`: the change since the newest reading that is at least
	// kRecentMinMs old, or since the oldest one. Readings older than kRecentMaxMs are forgotten. With one reading
	// (or only old ones) they are 0.
	void add(const FrameReading &now, ObsInfo &obs);
	// Forgets every reading, so that the next one counts as a first reading. Used when the doctor itself loads the
	// processor (a measurement starts or ends): a span that contains it says nothing about OBS.
	void clear() { readings_.clear(); }

private:
	std::vector<FrameReading> readings_;
};

// `impacts` are those of every section that was read. The processor use of the PC now already contains
// everything that runs; what does not run yet is added.
Judgement judge(const Model &m, const std::vector<PluginImpact> &impacts);

} // namespace ntj::doctor
