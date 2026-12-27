#include "doctor_section.hpp"

#include "doctor/estimate.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>

namespace ntjc {

namespace {

using namespace ntj::doctor;

const Setting *find_setting(const EncoderSpec &e, const char *key)
{
	for (const Setting &s : e.settings)
		if (s.key == key)
			return &s;
	return nullptr;
}

std::string str_of(const EncoderSpec &e, const char *key)
{
	const Setting *s = find_setting(e, key);
	return s && s->type == Setting::Str ? s->s : "";
}

int int_of(const EncoderSpec &e, const char *key, int fallback)
{
	const Setting *s = find_setting(e, key);
	return s && s->type == Setting::Int ? (int)s->i : fallback;
}

// "threads=1 qp=21" -> 21 for "qp="
int opt_of(const std::string &opts, const char *key, int fallback)
{
	const std::string k = std::string(key) + "=";
	size_t at = 0;
	while ((at = opts.find(k, at)) != std::string::npos) {
		if (at == 0 || opts[at - 1] == ' ')
			return std::atoi(opts.c_str() + at + k.size());
		at += k.size();
	}
	return fallback;
}

// What the encoder of the plugin's own setting is, in the words of the doctor. The settings are the ones that
// encoder_chain gives, so a figure of the doctor is "measured" only for what the plugin really sets.
Workload encode_workload(const EncoderSpec &spec, const std::string &label, int count, uint32_t w, uint32_t h, double fps, bool active)
{
	Workload x;
	x.kind = Kind::Encode;
	x.label = label;
	x.count = count;
	x.width = (int)w;
	x.height = (int)h;
	x.fps = fps;
	x.active = active;
	x.fallback_encoder = Encoder::X264; // an encoder that does not start gives way to the next; the last one is x264
	x.fallback_preset = "ultrafast";
	if (spec.id == "obs_x264" || spec.id.empty()) {
		x.encoder = Encoder::X264;
		x.preset = str_of(spec, "preset").empty() ? "ultrafast" : str_of(spec, "preset");
		const std::string opts = str_of(spec, "x264opts");
		x.threads = opt_of(opts, "threads", 1);
		const int qp = opt_of(opts, "qp", 0);
		x.rate_control = qp > 0 ? "cqp" : "crf";
		x.quality = qp > 0 ? qp : int_of(spec, "crf", 0);
		x.bframes = int_of(spec, "bf", 0);
		x.profile = str_of(spec, "profile");
		return x;
	}
	if (spec.id.rfind("obs_qsv11", 0) == 0) {
		x.encoder = Encoder::QuickSync;
		x.preset = str_of(spec, "target_usage");
		x.rate_control = "icq";
		x.quality = int_of(spec, "icq_quality", 0);
		x.bframes = int_of(spec, "bframes", 0);
	} else if (spec.id.rfind("obs_nvenc_", 0) == 0) {
		x.encoder = Encoder::Nvenc;
		x.preset = str_of(spec, "preset");
		x.rate_control = "cqp";
		x.quality = int_of(spec, "cqp", 0);
		x.bframes = int_of(spec, "bf", 0);
	} else {
		x.encoder = Encoder::Amf;
		x.preset = str_of(spec, "preset");
		x.rate_control = "cqp";
		x.quality = int_of(spec, "cqp", 0);
		x.bframes = int_of(spec, "bf", 0);
	}
	x.profile = str_of(spec, "profile");
	return x;
}

int quality_of(const EncoderSpec &spec)
{
	const Workload w = encode_workload(spec, "", 1, 0, 0, 0, false);
	return w.quality > 0 ? w.quality : 21;
}

std::string plural(size_t n, const char *one, const char *many)
{
	return std::to_string(n) + " " + (n == 1 ? one : many);
}

std::string join_names(const std::vector<std::string> &names)
{
	std::string t;
	for (size_t i = 0; i < names.size() && i < 4; i++)
		t += (i ? ", '" : "'") + names[i] + "'";
	if (names.size() > 4)
		t += " and " + std::to_string(names.size() - 4) + " more";
	return t;
}

struct Group {
	bool canvas;
	uint32_t w, h;
	bool active;
	int count;
};

} // namespace

double x264_cores(uint32_t w, uint32_t h, double fps)
{
	return kX264CoresPer720p30 * ((double)w * h * fps) / (1280.0 * 720.0 * 30.0);
}

double estimate_file_kb_per_s(uint32_t w, uint32_t h, double fps, int quality, bool own_sound)
{
	// bits per pixel: x264 ultrafast, qp 21. Six steps of the quantizer halve it.
	const double bpp = 0.2 * std::pow(2.0, (21.0 - (quality > 0 ? quality : 21)) / 6.0);
	const double video_kbps = (double)w * h * fps * bpp / 1000.0;
	const double audio_kbps = 160.0 + (own_sound ? 128.0 : 0.0);
	return (video_kbps + audio_kbps) / 8.0;
}

Section build_doctor_section(const DoctorInput &in)
{
	Section s;
	s.plugin = "capture";
	s.plugin_version = in.plugin_version;
	s.contract = kContract;

	const Rate rate = record_rate(in.main_fps_num, in.main_fps_den, in.wanted_fps);
	const double file_fps = rate.den ? (double)rate.num / rate.den : 30.0;
	const double main_fps = in.main_fps_den ? (double)in.main_fps_num / in.main_fps_den : 60.0;

	std::vector<DoctorFile> files = in.files;
	std::string over;
	if (files.size() > kMaxItems) {
		files.resize(kMaxItems);
		over = "More than 8 items are ticked; only the first 8 are recorded.";
	}

	// One encoder workload for each picture size, rate and path (cameras and drawn sources are encoded by different
	// settings), and one canvas workload for each size of drawn sources.
	std::vector<Group> groups;
	size_t unknown_size = 0;
	double kb_estimate = 0;
	double x264_load = 0; // cores that the plugin's x264 files need, from its own measurements
	size_t x264_files = 0;
	for (const DoctorFile &f : files) {
		uint32_t sw = f.src_w, sh = f.src_h;
		if (!sw || !sh) {
			unknown_size++;
			sw = 1920; // a camera that sends nothing yet: the usual one
			sh = 1080;
		}
		Size out = fit_size(sw, sh, in.limit);
		if (!out.ok()) {
			out.w = 1280;
			out.h = 720;
		}
		auto g = std::find_if(groups.begin(), groups.end(), [&](const Group &x) {
			return x.canvas == f.canvas && x.w == out.w && x.h == out.h && x.active == f.recording;
		});
		if (g == groups.end())
			groups.push_back({f.canvas, out.w, out.h, f.recording, 1});
		else
			g->count++;
		kb_estimate += estimate_file_kb_per_s(out.w, out.h, file_fps, quality_of(f.canvas ? in.canvas_encoder : in.direct_encoder), f.sound);
		const EncoderSpec &enc = f.canvas ? in.canvas_encoder : in.direct_encoder;
		if (enc.id == "obs_x264" || enc.id.empty()) {
			x264_files++;
			x264_load += x264_cores(out.w, out.h, file_fps);
		}
	}
	for (const Group &g : groups) {
		const std::string size = std::to_string(g.w) + "x" + std::to_string(g.h);
		s.workloads.push_back(encode_workload(g.canvas ? in.canvas_encoder : in.direct_encoder,
						      g.canvas ? "Files of scenes and drawn sources " + size : "Files of cameras " + size, g.count,
						      g.w, g.h, file_fps, g.active));
	}
	for (const Group &g : groups) {
		if (!g.canvas)
			continue;
		Workload w;
		w.kind = Kind::Canvas;
		w.label = "Canvas of drawn sources " + std::to_string(g.w) + "x" + std::to_string(g.h);
		w.count = g.count;
		w.width = (int)g.w;
		w.height = (int)g.h;
		w.fps = main_fps; // OBS draws and reads back a canvas at its own rate, also for a file of 30
		w.active = g.active;
		s.workloads.push_back(w);
	}
	if (s.workloads.size() > kMaxWorkloads)
		s.workloads.resize(kMaxWorkloads);

	// state
	size_t recording = 0, losing = 0, ever = 0;
	std::vector<std::string> losing_names, ever_names;
	uint64_t bytes = 0;
	for (const DoctorFile &f : files) {
		if (f.recording) {
			recording++;
			bytes += f.bytes;
		}
		if (f.losing && f.recording) { // a file that ended keeps its flag: that is "lost earlier", not "lost now"
			losing++;
			losing_names.push_back(f.name);
		} else if (f.ever_lost) {
			ever++;
			ever_names.push_back(f.name);
		}
	}
	const bool multiview = std::any_of(files.begin(), files.end(), [](const DoctorFile &f) { return f.multiview; });
	const size_t ticked = files.size() - (multiview ? 1 : 0);
	const std::string fewer = std::string(" In the NTJ Capture settings, ") + what_to_untick(multiview, ticked > 0) + ".";
	if (in.recording && recording > 0) {
		s.state = "Recording " + plural(recording, "file", "files") + (losing ? "; PICTURES ARE LOST in " + std::to_string(losing) : "") + ".";
	} else if (!ticked) {
		s.state = in.not_found || in.foreign ? "Nothing is ticked for this scene collection." : "Nothing is ticked in the NTJ Capture settings.";
		if (multiview)
			s.state += " Only the multiview would be recorded.";
	} else {
		s.state = plural(ticked, "item is", "items are") + " ticked" + (multiview ? ", and the multiview" : "") + "; not recording now.";
	}

	// Nothing goes through the network: the files are written to disk.
	s.network_up_kbps = 0;
	s.network_down_kbps = 0;

	// disk
	s.disk_path = in.disk_path;
	const bool measured = in.recording && recording > 0 && in.recording_seconds >= 10.0 && bytes > 0;
	s.disk_kb_per_s = files.empty() ? 0 : measured ? (double)bytes / 1024.0 / in.recording_seconds : kb_estimate;

	// notes
	if (losing > 0)
		s.notes.push_back({Level::Warning, "PICTURES ARE LOST in the file of " + join_names(losing_names) +
							   ": the processor is too slow for all the files, and they jerk." + fewer});
	else if (ever > 0)
		s.notes.push_back({Level::Warning, "Pictures were lost earlier in the file of " + join_names(ever_names) +
							   ": the processor was too slow." + fewer});
	if (in.not_found > 0)
		s.notes.push_back({Level::Advice, plural(in.not_found, "ticked item is", "ticked items are") +
							  " not in this scene collection, so not recorded. Tick the sources again in the NTJ Capture settings."});
	else if (!ticked && in.foreign > 0)
		s.notes.push_back({Level::Advice, plural(in.foreign, "tick belongs", "ticks belong") +
							  " to another scene collection and does not apply here. Tick the cameras for this scene collection in the NTJ Capture settings."});
	if (!over.empty())
		s.notes.push_back({Level::Advice, over});
	if (unknown_size > 0)
		s.notes.push_back({Level::Advice, plural(unknown_size, "source sends", "sources send") +
							  " no picture yet; 1920x1080 is assumed for the size of the file."});
	if (x264_files >= 2) {
		// Until "Measure this PC" is run the doctor counts x264 at about 40 percent of what the plugin measured, and calls
		// eight cameras on a small PC "Fine". The plugin's own figure is a note, and a warning when it is clearly too much.
		char buf[64];
		std::snprintf(buf, sizeof(buf), "%.1f", x264_load);
		const bool known = in.cpu_logical > 0;
		const double capacity = known ? ntj::doctor::processor_capacity(in.cpu_logical, in.cpu_physical) : 0;
		const bool too_much = known ? x264_load > capacity * 0.6 : x264_files > 4;
		std::string t = plural(x264_files, "file is", "files are") + " encoded by the processor (x264): about " + buf +
				" of a core in all (measured by this plugin: about 0.3 of a core for each file of 1280x720 at 30 per second)";
		if (known) {
			std::snprintf(buf, sizeof(buf), "%.1f", capacity);
			t += ", and this PC has about " + std::string(buf) + " cores of work to give";
		}
		t += ". The live stream needs the same processor and goes first, so test with the stream running before the event.";
		if (too_much)
			t += std::string(" That is too much for this PC: in the NTJ Capture settings, ") + what_to_untick(multiview, ticked > 0) + ", or use a hardware encoder.";
		s.notes.push_back({too_much ? Level::Warning : Level::Advice, t});
	}
	if (!files.empty() && !measured)
		s.notes.push_back({Level::Advice, "The disk figure is a rough estimate of the files; it is measured after 10 seconds of recording."});
	return s;
}

} // namespace ntjc
