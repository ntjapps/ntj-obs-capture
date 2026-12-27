// The section that NTJ Capture gives to the NTJ Doctor (docs/doctor.md): what the ticked files cost this PC. No libobs
// calls in here, so that it is unit tested without OBS. src/doctor_provider.cpp reads OBS and fills the input.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "doctor/section.hpp"
#include "logic.hpp"
#include "session.hpp"

namespace ntjc {

// One ticked item of this scene collection, with what is known about it now.
struct DoctorFile {
	std::string name;
	bool canvas = false;            // a scene or a source that is drawn (canvas path); else a camera (direct path)
	uint32_t src_w = 0, src_h = 0;  // the size of the source now; 0: not known (a camera that sends nothing yet)
	bool multiview = false;         // the plugin's own multiview, which is not ticked in the list of sources
	bool sound = false;             // own sound (track 2)
	// From the running session, matched by name; all 0 when nothing is recorded.
	bool recording = false;
	uint64_t bytes = 0;
	uint64_t lost = 0, slots = 0;
	bool losing = false, ever_lost = false;
};

struct DoctorInput {
	std::string plugin_version;
	uint32_t limit = 720;           // the "Size" choice: short side, 0 = the size of the source
	uint32_t wanted_fps = 30;       // the "Frame rate" choice
	uint32_t main_fps_num = 60, main_fps_den = 1; // OBS's own rate: a canvas is drawn at it
	EncoderSpec direct_encoder;     // what encoder_chain gives first for a camera in this OBS
	EncoderSpec canvas_encoder;     // and for a canvas
	std::vector<DoctorFile> files;  // in the order that the files are recorded
	size_t not_found = 0;           // ticked for this scene collection, but the source is gone
	size_t foreign = 0;             // ticked for another scene collection: not this collection's business unless nothing else is ticked
	int cpu_logical = 0;            // logical and physical processors of this PC; 0: not known
	int cpu_physical = 0;
	bool recording = false;         // files are recorded now
	double recording_seconds = 0;   // since they started
	std::string disk_path;          // the folder OBS records into
};

// What one file writes per second (kilobytes), from the picture size, the rate and the quantizer or quality that the
// encoder is set to, plus the sound. A rough figure for real pictures: ultrafast x264 at qp 21 gives about 0.2 bit per pixel.
// What an x264 file costs the processor, in cores, measured by this plugin (README, "Measured cost": 4 files of 720p30
// cost +1.32 on an i3-6100T). Scaled by pixels per second. The doctor's own estimate for x264 ultrafast is about 40 percent of
// this, so the plugin adds its figure as a note (see build_doctor_section).
constexpr double kX264CoresPer720p30 = 0.33;
double x264_cores(uint32_t w, uint32_t h, double fps);

double estimate_file_kb_per_s(uint32_t w, uint32_t h, double fps, int quality, bool own_sound);

ntj::doctor::Section build_doctor_section(const DoctorInput &in);

// Defined in doctor_provider.cpp (libobs): reads OBS and the plugin's settings and gives the section as JSON.
std::string doctor_section_json();

} // namespace ntjc
