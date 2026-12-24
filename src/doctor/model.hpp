// What the doctor knows about this PC, OBS and the plugins. Plain data. No libobs calls in here.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "section.hpp"

namespace ntj::doctor {

struct PcInfo {
	std::string cpu_name;
	int cores = 0;                // logical processors
	int physical_cores = 0;       // 0 when unknown; fewer than `cores` with hyper-threading
	double cpu_use_percent = -1;  // of the whole processor, -1 when unknown
	int64_t mem_total_mb = 0;
	int64_t mem_free_mb = 0;
	std::string gpu_name;
	bool software_render = false; // OBS draws on the processor
};

struct DiskInfo {
	std::string drive;     // "C:", never a folder
	double free_kb = -1;   // -1 when unknown
};

struct ObsInfo {
	std::string version;
	int base_width = 0, base_height = 0;
	int out_width = 0, out_height = 0;
	// The size of OBS's own stream when it is scaled down (Advanced mode: the encoder's size while streaming, else
	// RescaleRes when RescaleFilter is not off). 0 when the stream has the output size.
	int stream_width = 0, stream_height = 0;
	double fps = 0;
	bool streaming = false;
	bool recording = false;
	// OBS's Advanced output mode. Only Simple mode swaps a hardware encoder for x264, and only one whose id is not
	// registered; Advanced mode does not swap, and a registered encoder that fails is not swapped in either mode.
	bool advanced_output = false;
	std::string stream_encoder; // "x264", "Quick Sync", "NVENC", "AMF" or the id; empty when unknown
	std::string stream_preset;                // empty when unknown; for x264 the doctor then assumes veryfast and says so
	Encoder stream_kind = Encoder::None; // the stream encoder as one of the four, None when it is another one or unknown
	int stream_bitrate_kbps = 0;         // 0 when unknown
	// Counters of OBS since it started; they only say how long OBS has been open.
	uint32_t total_frames = 0;
	uint32_t lagged_frames = 0;
	uint32_t skipped_frames = 0;
	// The same counters for the last few seconds (see FrameHistory); this is what the verdict looks at.
	uint32_t recent_frames = 0;
	uint32_t recent_lagged = 0;
	uint32_t recent_skipped = 0;
	double recent_seconds = 0;
	int net_total_frames = 0;
	int net_dropped_frames = 0;
	double render_ms = -1; // average time of one frame in the renderer, -1 when unknown
};

// The four encoders that take pictures from memory, and the ways in for a camera.
struct EncoderInfo {
	Encoder encoder = Encoder::X264;
	bool registered = false;
	std::string obs_id;
};

struct Ways {
	bool ndi = false;     // a source that receives NDI: the one of NTJ MCam, or DistroAV's
	bool media = false;   // Media Source, for SRT
	bool browser = false; // Browser Source, for WebRTC
};

// The result of encoding with one real encoder for a short time.
struct Measurement {
	Encoder encoder = Encoder::X264;
	std::string preset;
	int width = 0;
	int height = 0;
	double fps = 0;
	// The rest of the setting that was measured, as EncodeSetup keeps it (see encoders.hpp). Measurements that
	// were made without them count as the default: constant bitrate 6000, nothing else set.
	std::string rate_control;
	int quality = 0;
	int bframes = -1;
	std::string profile;
	int threads = 0;
	int bitrate_kbps = 0;
	bool works = false;
	std::string reason;               // why it does not work
	double core_ms_per_frame = -1;    // processor time of one picture in milliseconds, -1 when too small to measure
};

// Kept between runs, for one processor and one OBS version.
struct Measured {
	std::string cpu_name;
	std::string obs_version;
	int64_t when_unix = 0;
	std::vector<Measurement> items;
};

// "NTJ MCam", "NTJ Vertical", "NTJ Capture", "OBS stream"
std::string plugin_title(const std::string &plugin);

struct SectionEntry {
	std::string plugin;
	bool ok = false;
	std::string error; // for a plugin that gave a broken section
	Section section;
};

struct Model {
	PcInfo pc;
	std::vector<DiskInfo> disks;
	ObsInfo obs;
	Ways ways;
	std::vector<EncoderInfo> encoders;
	Measured measured;
	std::vector<SectionEntry> sections;
	std::string config_drive; // drive of the OBS settings folder, where the report goes
};

} // namespace ntj::doctor
