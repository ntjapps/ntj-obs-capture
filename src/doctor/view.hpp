// Turns what the doctor knows into the short lines of the window and of the report file. No libobs calls in here.
#pragma once

#include <string>
#include <vector>

#include "estimate.hpp"
#include "measure.hpp"
#include "model.hpp"
#include "verdict.hpp"

namespace ntj::doctor {

enum class Tone { Normal, Warning, Bad };

struct Line {
	Tone tone = Tone::Normal;
	std::string text;
};

struct Block {
	std::string title;
	std::vector<Line> lines;
};

struct View {
	Verdict verdict = Verdict::Fine;
	std::string headline; // "Fine", "Tight" or "Too much for this PC"
	std::string advice;
	std::vector<Block> blocks;
	std::vector<PluginImpact> impacts;
	Judgement judgement;
};

// "NTJ MCam", "NTJ Vertical", "NTJ Capture"
std::string plugin_title(const std::string &plugin);

// The context for estimates: processor count, software drawing, the measurements of this PC.
Context context_of(const Model &m);

// Why OBS's own stream cannot start, in a plain sentence, or "" when nothing is known to stop it. OBS only swaps a
// hardware encoder for x264 when its id is not registered and the mode is Simple; in Advanced mode that stream fails to
// start, and in both modes a registered encoder whose trial failed does not start either.
std::string stream_blocked_reason(const Model &m);

// OBS's own stream as a section of its own ("obs"), so that it is counted like the plugins. No workload when the
// encoder is not known, or when the stream cannot start (see stream_blocked_reason).
Section obs_stream_section(const Model &m);

// The lines of the part of the window that shows a measurement running or done.
std::vector<Line> measuring_lines(const Measurer::Progress &p);

// Everything in the lines went through redact().
View build_view(const Model &m);

// The report file: plain text, nothing private. Disk paths are shortened to the drive.
std::string report_text(const View &v);

} // namespace ntj::doctor
