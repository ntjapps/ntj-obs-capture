// How much a configuration costs: processor, upload, download and disk. Without a measurement the processor
// figure is a rough estimate from tables; with one it comes from the measured processor time of one picture.
// No libobs calls in here.
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "model.hpp"
#include "section.hpp"

namespace ntj::doctor {

struct Context {
	int cores = 1;          // logical processors
	int physical_cores = 0; // 0: not known
	double obs_fps = 0;     // OBS's own frame rate; every canvas is drawn at it
	bool software_render = false;
	const Measured *measured = nullptr;
	std::vector<Encoder> usable_hardware;  // encoders whose trial worked on this PC
	std::vector<Encoder> failed_hardware;  // encoders whose newest trial did not work: the plugins fall back to x264
	std::vector<Encoder> measurable;       // encoders that "Measure this PC" can try here
};

// What the processor can do in core-seconds per second. Two threads on one core give about 1.25 times the work
// of one, so a processor with hyper-threading is not worth as many cores as it has logical processors.
constexpr double kHyperThreadGain = 1.25;
double processor_capacity(int logical, int physical);
double processor_capacity(const Context &ctx);

// The reading of the processor counts every thread as a whole core, but the second thread of a core does only about
// a quarter of what the first does. A reading is the time that threads are busy, not work: Windows fills whole cores
// first. So the first `physical` threads count fully, and the rest only for what they add. Returns percent of
// processor_capacity(), which is what the planned costs are in. Without hyper-threading it is the reading itself.
double work_percent(double reading_percent, int logical, int physical);

// Processor time per megapixel and picture in milliseconds, for the rough estimate (typical moving pictures).
double x264_ms_per_mp(const std::string &preset);
constexpr double kHardwareMsPerMp = 2.5;      // copy to the encoder from memory, driver
constexpr double kReceiveMsPerMp = 6.0;       // decode and copy of a picture that arrives
constexpr double kSendMsPerMp = 4.7;          // full NDI of a picture that OBS has, measured on an i3-6100T
constexpr double kComposeMsPerMp = 1.2;       // a picture made in memory from one that OBS has; no renderer involved
constexpr double kCanvasMsPerMp = 1.0;        // an extra canvas, drawn by a graphics card
constexpr double kSoftwareCanvasMsPerMp = 30.0; // the same drawn on the processor

// A measurement is scaled to another picture size only up to this ratio of pixels, either way.
constexpr double kMaxScaleRatio = 4.0;

struct Cost {
	bool known = false;    // false when the size or rate is missing
	double cores = 0;      // processor time per second, 1 = one full core
	double percent = 0;    // of the whole processor
	bool measured = false; // from a measurement on this PC of this very setting
	int scaled_width = 0;  // else, when calculated from a measurement of another size or rate: that size
	int scaled_height = 0;
	// The hardware encoder is not there or does not work on this PC, so the plugin falls back to another one.
	bool fell_back = false;
	Encoder fallback_encoder = Encoder::None;
	std::string fallback_preset;
	bool fallback_preset_assumed = false; // the plugin did not say which preset it falls back to
	// The hardware encoder is not there or does not work, and the plugin takes no other one (`no_fallback`): it will
	// not start. Known, but no load is counted.
	bool blocked = false;
};

double megapixels(int width, int height);
Cost estimate_workload(const Workload &w, const Context &ctx);

struct Saving {
	std::string text;
	double percent = 0; // points of the whole processor
};

// Cheaper choices for one workload, the best first. Only those that save at least one percent.
std::vector<Saving> savings_for(const Workload &w, const Context &ctx);

struct ItemImpact {
	std::string label;
	Kind kind = Kind::Encode;
	bool active = false;
	Encoder encoder = Encoder::None;
	Cost cost;
	bool can_measure = false; // "Measure this PC" could replace the estimate (never for a fallback)
};

// Something that will not start, and what to do about it.
struct Blocked {
	std::string text;   // plain, without a full stop at the end
	std::string action; // a whole sentence
};

struct PluginImpact {
	std::string plugin;
	std::vector<Blocked> blocked; // workloads that will not start; the same text only once
	std::vector<ItemImpact> items;
	double cpu_percent = 0;         // everything that is known
	double cpu_percent_planned = 0; // what is not running now and would be added when it starts
	bool any_estimated = false;
	bool any_scaled = false;     // calculated from a measurement of another size or rate
	bool any_measured = false;
	bool any_measurable = false; // an estimate that "Measure this PC" could replace
	bool any_active = false;
	bool has_encoders = false;   // has encode workloads, so an upload could be expected
	std::optional<double> up_kbps;   // as the plugin says; absent when it does not say
	std::optional<double> down_kbps;
	double disk_kb_per_s = 0;
	std::string disk_drive;
	std::optional<double> measured_percent; // what the plugin measured on itself while it runs
	std::vector<Saving> savings;            // of all its workloads, the best first, at most 4
};

PluginImpact impact_of(const Section &s, const Context &ctx);

} // namespace ntj::doctor
