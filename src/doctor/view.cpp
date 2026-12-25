#include "view.hpp"

#include <algorithm>
#include <cmath>

#include "encoders.hpp"
#include "text.hpp"

namespace ntj::doctor {

std::string plugin_title(const std::string &plugin)
{
	if (plugin == "mcam")
		return "NTJ MCam";
	if (plugin == "vertical")
		return "NTJ Vertical";
	if (plugin == "capture")
		return "NTJ Capture";
	if (plugin == "obs")
		return "OBS stream";
	return "Unknown plugin";
}

namespace {

constexpr Encoder kAllEncoders[] = {Encoder::X264, Encoder::QuickSync, Encoder::Nvenc, Encoder::Amf};

struct Trial {
	bool tried = false;
	bool works = false;
	std::string reason;
	double core_ms = -1;
	int width = 0, height = 0;
};

// The newest trial of an encoder in the measurements decides. The store puts a new result at the end.
Trial trial_of(const Model &m, Encoder e)
{
	Trial t;
	for (const Measurement &x : m.measured.items) {
		if (x.encoder != e)
			continue;
		t = Trial();
		t.tried = true;
		t.works = x.works;
		t.width = x.width;
		t.height = x.height;
		if (x.works)
			t.core_ms = x.core_ms_per_frame;
		else
			t.reason = x.reason;
	}
	return t;
}

const EncoderInfo *encoder_info(const Model &m, Encoder e)
{
	for (const EncoderInfo &i : m.encoders) {
		if (i.encoder == e)
			return &i;
	}
	return nullptr;
}

void add(Block &b, const std::string &text, Tone tone = Tone::Normal)
{
	b.lines.push_back({tone, text});
}

std::string size_text(int w, int h)
{
	return std::to_string(w) + "x" + std::to_string(h);
}

std::string workload_details(const Workload &w)
{
	std::string s;
	switch (w.kind) {
	case Kind::Encode:
		s = std::to_string(w.count) + (w.count == 1 ? " encoder " : " encoders ");
		s += w.encoder == Encoder::None ? "x264" : encoder_title(w.encoder);
		if (!w.preset.empty())
			s += " " + w.preset;
		break;
	case Kind::Compose:
		s = std::to_string(w.count) + (w.count == 1 ? " picture made in memory" : " pictures made in memory");
		break;
	case Kind::Canvas:
		s = std::to_string(w.count) + (w.count == 1 ? " extra canvas" : " extra canvases");
		break;
	case Kind::Receive:
		s = std::to_string(w.count) + (w.count == 1 ? " incoming picture" : " incoming pictures");
		break;
	case Kind::Send:
		s = std::to_string(w.count) + (w.count == 1 ? " picture sent over NDI" : " pictures sent over NDI");
		break;
	}
	if (w.width > 0 && w.height > 0)
		s += ", " + size_text(w.width, w.height);
	if (w.fps > 0)
		s += " at " + fmt_number(w.fps, std::fabs(w.fps - static_cast<int>(w.fps)) < 0.01 ? 0 : 2) + " fps";
	if (w.kind == Kind::Encode && w.bitrate_kbps > 0)
		s += ", " + fmt_rate(w.bitrate_kbps);
	return s;
}

Block pc_block(const Model &m)
{
	Block b;
	b.title = "This PC";
	const PcInfo &p = m.pc;
	std::string cpu = p.cpu_name.empty() ? "unknown processor" : p.cpu_name;
	std::string count;
	if (p.cores > 0) {
		if (p.physical_cores > 0 && p.physical_cores < p.cores)
			count = ", " + std::to_string(p.physical_cores) + " cores, " + std::to_string(p.cores) + " threads";
		else
			count = ", " + std::to_string(p.cores) + " cores";
	}
	add(b, "Processor: " + cpu + count);
	if (p.cpu_use_percent >= 0) {
		Tone t = p.cpu_use_percent >= kTooMuchPercent ? Tone::Bad
			 : p.cpu_use_percent >= kTightPercent ? Tone::Warning
							      : Tone::Normal;
		add(b, "Processor use now: " + fmt_number(p.cpu_use_percent, 0) + "% of the whole processor", t);
	} else {
		add(b, "Processor use now: not known");
	}
	if (p.mem_total_mb > 0) {
		Tone t = p.mem_free_mb < 1024 ? Tone::Warning : Tone::Normal;
		add(b, "Memory: " + std::to_string(p.mem_free_mb) + " MB free of " + std::to_string(p.mem_total_mb) + " MB", t);
	}
	add(b, "Graphics: " + (p.gpu_name.empty() ? std::string("not known") : p.gpu_name));
	if (p.software_render) {
		add(b,
		    "OBS draws in software, on the processor. That is slow and takes a lot of processor time. A graphics "
		    "driver or a graphics card would free it.",
		    Tone::Warning);
	}
	for (const DiskInfo &d : m.disks) {
		if (d.free_kb >= 0)
			add(b, "Free disk space on " + d.drive + " " + fmt_size(d.free_kb));
	}
	return b;
}

Block obs_block(const Model &m)
{
	Block b;
	b.title = "OBS";
	const ObsInfo &o = m.obs;
	add(b, "Version: " + (o.version.empty() ? std::string("not known") : o.version));
	if (o.base_width > 0) {
		add(b, "Canvas " + size_text(o.base_width, o.base_height) + ", output " + size_text(o.out_width, o.out_height) +
			       ", " + fmt_number(o.fps, std::fabs(o.fps - static_cast<int>(o.fps)) < 0.01 ? 0 : 2) + " frames per second");
	}
	if (o.streaming || o.recording) {
		std::string what = o.streaming && o.recording ? "streaming and recording" : (o.streaming ? "streaming" : "recording");
		add(b, std::string("OBS is ") + what + " now. Measuring is not possible until it stops.");
	}
	if (!o.stream_encoder.empty())
		add(b, "Stream encoder: " + o.stream_encoder +
			       (!o.stream_preset.empty() ? ", preset " + o.stream_preset
				: o.stream_kind == Encoder::X264 ? ", preset not known (veryfast is assumed)"
								 : ""));
	else
		add(b, "Stream encoder: not known");
	if (o.total_frames > 0) {
		add(b, "Since OBS started: " + std::to_string(o.lagged_frames) + " frames were drawn too late and " +
			       std::to_string(o.skipped_frames) + " were skipped by the encoder, of " + std::to_string(o.total_frames));
	}
	if (o.recent_frames > 0) {
		double lagged = 100.0 * o.recent_lagged / o.recent_frames;
		double skipped = 100.0 * o.recent_skipped / o.recent_frames;
		double worst = std::max(lagged, skipped);
		bool enough = static_cast<int>(o.recent_frames) >= kMinFramesToJudge;
		Tone t = !enough                         ? Tone::Normal
			 : worst >= kLaggedTooMuchPercent ? Tone::Bad
			 : worst >= kLaggedTightPercent   ? Tone::Warning
							  : Tone::Normal;
		add(b, "In the last " + fmt_number(o.recent_seconds, 0) + " seconds: " + std::to_string(o.recent_lagged) +
			       " frames drawn too late and " + std::to_string(o.recent_skipped) + " skipped, of " +
			       std::to_string(o.recent_frames) + (enough ? "" : " (too few to judge; press Check again later)"),
		    t);
	} else if (o.fps > 0) {
		add(b, "In the last seconds: not checked yet. Press Check again in 10 seconds.", Tone::Warning);
	}
	if (o.streaming && o.net_total_frames > 0) {
		double dropped = 100.0 * o.net_dropped_frames / o.net_total_frames;
		Tone t = dropped >= kDroppedTooMuchPercent ? Tone::Bad : dropped >= kDroppedTightPercent ? Tone::Warning : Tone::Normal;
		add(b, "Frames lost on the way to the stream server: " + std::to_string(o.net_dropped_frames) + " of " +
			       std::to_string(o.net_total_frames),
		    t);
	}
	if (o.render_ms >= 0 && o.fps > 0) {
		double frame_ms = 1000.0 / o.fps;
		double share = o.render_ms / frame_ms * 100.0;
		Tone t = share >= kRenderTooMuchPercent ? Tone::Bad : share >= kRenderTightPercent ? Tone::Warning : Tone::Normal;
		add(b, "Drawing a frame takes " + fmt_number(o.render_ms, 1) + " ms of the " + fmt_number(frame_ms, 1) +
			       " ms that one frame has (" + fmt_number(share, 0) + "%)",
		    t);
	}
	return b;
}

Block available_block(const Model &m)
{
	Block b;
	b.title = "Available";
	add(b, "Video encoders that this OBS can use in the plugins:");
	for (Encoder e : kAllEncoders) {
		const EncoderInfo *info = encoder_info(m, e);
		Trial t = trial_of(m, e);
		std::string line = std::string(encoder_title(e)) + ": ";
		Tone tone = Tone::Normal;
		if (e == Encoder::X264) {
			line += info && info->registered ? "ready" : "missing in this OBS";
			if (!(info && info->registered))
				tone = Tone::Warning;
		} else if (!info || !info->registered) {
			line += "this OBS cannot use it here";
		} else if (!can_measure(e)) {
			line += "found, but the doctor cannot try it without risk";
		} else if (!t.tried) {
			line += "found, not tried yet. Press Measure this PC to try it";
		} else if (t.works) {
			line += "found, and a trial worked";
		} else {
			line += "found, but a trial did not work here" + (t.reason.empty() ? std::string() : " (" + t.reason + ")");
			tone = Tone::Warning;
		}
		add(b, line, tone);
	}
	add(b, std::string("NDI cameras: ") +
		       (m.ways.ndi ? "possible, with the free NDI 6 Runtime" : "NTJ MCam is missing. Only needed if you use NDI."));
	add(b, std::string("SRT cameras: ") + (m.ways.media ? "possible" : "the Media Source is missing. Only needed if you use SRT."));
	add(b, std::string("WebRTC cameras: ") +
		       (m.ways.browser ? "possible" : "the Browser Source is missing. Only needed if you use WebRTC."));
	return b;
}

Tone tone_of(Level l)
{
	return l == Level::Warning ? Tone::Warning : Tone::Normal;
}

// The program of the system in which people look at the processor use.
#ifdef _WIN32
constexpr const char *kProcessorWindow = "Task Manager";
#elif defined(__APPLE__)
constexpr const char *kProcessorWindow = "Activity Monitor";
#else
constexpr const char *kProcessorWindow = "the system monitor";
#endif

Block total_block(const Model &m, const std::vector<PluginImpact> &impacts, const Judgement &j)
{
	Block b;
	b.title = "In total";
	if (j.projected_percent >= 0) {
		double planned = 0;
		for (const PluginImpact &p : impacts)
			planned += p.cpu_percent_planned;
		std::string line = "Processor: about " + fmt_number(j.projected_percent, 0) + "% busy when everything runs";
		if (j.now_percent >= 0) {
			// The reading counts each thread as a whole core, so it is lower than what the processor really does.
			std::string now = fmt_number(j.now_percent, 0) + "% of what this processor can do now";
			if (std::fabs(j.now_percent - m.pc.cpu_use_percent) >= 1.0)
				now += std::string(", which ") + kProcessorWindow + " shows as " + fmt_number(m.pc.cpu_use_percent, 0) + "%";
			if (planned >= 0.5)
				line += " (" + now + ", plus " + fmt_number(planned, 0) + "% that is not running yet)";
			else if (std::fabs(j.now_percent - m.pc.cpu_use_percent) >= 1.0)
				line += " (" + now + ")";
		}
		Tone t = j.projected_percent >= kTooMuchPercent ? Tone::Bad : j.projected_percent >= kTightPercent ? Tone::Warning
													 : Tone::Normal;
		add(b, line, t);
	}
	double up = 0;
	bool any_up = false, up_missing = false;
	for (const PluginImpact &p : impacts) {
		if (p.up_kbps) {
			up += *p.up_kbps;
			any_up = true;
		} else if (p.has_encoders) {
			up_missing = true;
		}
	}
	if (any_up && up > 0)
		add(b, "Upload: " + fmt_rate(up) + " when everything runs" +
			       (up_missing ? " (not every plugin says how much it sends)" : ""));
	for (const Reason &r : j.causes)
		add(b, "Reason: " + r.text, r.severity == Verdict::TooMuch ? Tone::Bad : Tone::Warning);
	for (const std::string &u : j.unknowns)
		add(b, u, Tone::Warning);
	return b;
}

// "about 12%", but "under 1%" for a small one
std::string about(double percent)
{
	return percent < 1.0 ? fmt_percent(percent) : "about " + fmt_percent(percent);
}

std::string measured_note(const ItemImpact &it)
{
	if (it.cost.measured)
		return "measured on this PC";
	if (it.cost.scaled_width > 0)
		return "calculated from a measurement at " + size_text(it.cost.scaled_width, it.cost.scaled_height);
	return "a rough estimate";
}

Block plugin_block(const Model &m, const SectionEntry &e, const PluginImpact *impact)
{
	Block b;
	b.title = "Impact of " + plugin_title(e.plugin);
	if (!e.ok) {
		add(b, plugin_title(e.plugin) + " did not answer in a way the doctor understands, so its load is not counted. "
		       "Update it to the newest version.",
		    Tone::Warning);
		return b;
	}
	const Section &s = e.section;
	if (!s.plugin_version.empty())
		add(b, "Version " + s.plugin_version);
	if (!s.state.empty())
		add(b, s.state);
	if (s.workloads.empty())
		add(b, "Nothing is configured that costs processor time.");
	for (size_t i = 0; i < s.workloads.size() && impact && i < impact->items.size(); i++) {
		const ItemImpact &it = impact->items[i];
		std::string line = it.label + " (" + workload_details(s.workloads[i]) + "): ";
		if (!it.cost.known)
			line += "cost not known";
		else if (it.cost.blocked)
			line += "will not start, because " + std::string(encoder_title(it.encoder)) +
				" does not work on this PC and the plugin takes no other encoder; no load is counted";
		else
			line += about(it.cost.percent) + " of the processor, " + measured_note(it);
		if (it.cost.fell_back) {
			line += "; " + std::string(encoder_title(it.encoder)) + " does not work on this PC, so " +
				(it.cost.fallback_encoder == Encoder::X264 ? "x264" : encoder_title(it.cost.fallback_encoder)) + " " +
				it.cost.fallback_preset + " is counted" +
				(it.cost.fallback_preset_assumed ? " (a guess; the plugin does not say which preset it falls back to)" : "");
		}
		line += it.active ? ", running now" : ", not running now";
		add(b, line);
	}
	if (impact && !s.workloads.empty()) {
		std::string total = "In total " + about(impact->cpu_percent) + " of the processor";
		bool partly = impact->any_measured && (impact->any_estimated || impact->any_scaled);
		if (partly)
			total += " (partly measured, partly calculated or estimated)";
		else if (impact->any_estimated)
			total += impact->any_measurable ? " (a rough estimate; press Measure this PC for a real figure)"
							: " (a rough estimate)";
		else if (impact->any_scaled)
			total += " (calculated from a measurement of another size)";
		else if (impact->any_measured)
			total += " (measured on this PC)";
		add(b, total);
	}
	if (impact && impact->measured_percent)
		add(b, "Measured while it runs: " + fmt_percent(*impact->measured_percent) + " of the processor");
	if (impact && impact->up_kbps && *impact->up_kbps > 0)
		add(b, "Upload: " + fmt_rate(*impact->up_kbps));
	else if (impact && !impact->up_kbps && impact->has_encoders)
		add(b, "Upload: this plugin does not say how much it sends");
	if (impact && impact->down_kbps && *impact->down_kbps > 0)
		add(b, "Download: about " + fmt_rate(*impact->down_kbps) + ", a rough figure of the plugin");
	if (impact && impact->disk_kb_per_s > 0) {
		std::string line = "Disk: " + fmt_size(impact->disk_kb_per_s * 3600.0) + " per hour";
		if (!impact->disk_drive.empty())
			line += " on " + impact->disk_drive;
		for (const DiskInfo &d : m.disks) {
			if (d.drive == impact->disk_drive && d.free_kb >= 0) {
				line += "; the free space lasts about " + fmt_hours(d.free_kb / impact->disk_kb_per_s / 3600.0);
				break;
			}
		}
		add(b, line);
	}
	if (impact) {
		for (const Saving &sv : impact->savings)
			add(b, "A cheaper choice: " + sv.text + (impact->any_estimated ? " (rough)" : ""));
	}
	for (const Note &n : s.notes)
		add(b, n.text, tone_of(n.level));
	return b;
}

} // namespace

Context context_of(const Model &m)
{
	Context ctx;
	ctx.cores = std::max(1, m.pc.cores);
	ctx.physical_cores = m.pc.physical_cores;
	ctx.obs_fps = m.obs.fps;
	ctx.software_render = m.pc.software_render;
	ctx.measured = &m.measured;
	for (Encoder e : kAllEncoders) {
		const EncoderInfo *info = encoder_info(m, e);
		const bool registered = info && info->registered;
		// A hardware encoder that this OBS does not have at all (OBS adds Quick Sync only when there is an Intel
		// adapter) is as good as one that failed: the plugins fall back.
		if (is_hardware(e) && !registered) {
			ctx.failed_hardware.push_back(e);
			continue;
		}
		if (!registered)
			continue;
		if (!can_measure(e))
			continue; // never tried, so there is no trial to go by
		ctx.measurable.push_back(e);
		if (!is_hardware(e))
			continue;
		Trial t = trial_of(m, e);
		if (t.tried && t.works)
			ctx.usable_hardware.push_back(e);
		else if (t.tried)
			ctx.failed_hardware.push_back(e);
	}
	return ctx;
}

std::string stream_blocked_reason(const Model &m)
{
	const ObsInfo &o = m.obs;
	// A stream that runs has an encoder that works.
	if (o.streaming || !is_hardware(o.stream_kind))
		return std::string();
	const EncoderInfo *info = encoder_info(m, o.stream_kind);
	const bool registered = info && info->registered;
	// OBS swaps the encoder for x264 only in Simple mode and only when its id is not registered. A registered encoder
	// that fails (a Quick Sync fault, say) is not swapped in either mode: the stream just does not start.
	if (!registered && o.advanced_output)
		return "OBS is set to stream with " + std::string(encoder_title(o.stream_kind)) +
		       ", which is not available on this PC, so the stream will not start";
	Trial t = trial_of(m, o.stream_kind);
	if (t.tried && !t.works)
		return "OBS is set to stream with " + std::string(encoder_title(o.stream_kind)) +
		       ", which does not work on this PC, so the stream will not start";
	return std::string();
}

Section obs_stream_section(const Model &m)
{
	Section s;
	s.plugin = "obs";
	const ObsInfo &o = m.obs;
	if (o.stream_kind == Encoder::None || o.out_width <= 0 || o.out_height <= 0 || o.fps <= 0)
		return s;
	// A stream that cannot start costs nothing; the verdict says why, and nothing is guessed about a fallback.
	if (!stream_blocked_reason(m).empty())
		return s;
	s.state = o.streaming ? "OBS is streaming now." : "The stream of OBS itself, as set in its settings.";
	Workload w;
	w.kind = Kind::Encode;
	w.label = "OBS stream";
	const bool scaled = o.stream_width > 0 && o.stream_height > 0;
	w.width = scaled ? o.stream_width : o.out_width;
	w.height = scaled ? o.stream_height : o.out_height;
	w.fps = o.fps;
	w.encoder = o.stream_kind;
	// The preset names of OBS's hardware encoders are not the ones of the soft versions; leave them out.
	w.preset = o.stream_kind == Encoder::X264 ? o.stream_preset : std::string();
	w.bitrate_kbps = o.stream_bitrate_kbps;
	w.active = o.streaming;
	s.workloads.push_back(w);
	if (o.stream_bitrate_kbps > 0)
		s.network_up_kbps = o.stream_bitrate_kbps;
	return s;
}

View build_view(const Model &m)
{
	View v;
	Context ctx = context_of(m);
	for (const SectionEntry &e : m.sections) {
		if (e.ok)
			v.impacts.push_back(impact_of(e.section, ctx));
	}
	// OBS's own stream is the biggest single load of many PCs; it counts like a plugin's.
	SectionEntry obs_entry;
	obs_entry.plugin = "obs";
	obs_entry.ok = true;
	obs_entry.section = obs_stream_section(m);
	const bool has_obs_stream = !obs_entry.section.workloads.empty();
	if (has_obs_stream)
		v.impacts.push_back(impact_of(obs_entry.section, ctx));
	v.judgement = judge(m, v.impacts);
	v.verdict = v.judgement.verdict;
	v.headline = v.judgement.headline;
	v.advice = v.judgement.advice;

	v.blocks.push_back(total_block(m, v.impacts, v.judgement));
	v.blocks.push_back(pc_block(m));
	v.blocks.push_back(obs_block(m));
	v.blocks.push_back(available_block(m));

	Block plugins;
	plugins.title = "Plugins";
	for (const std::string &name : known_plugins()) {
		const SectionEntry *found = nullptr;
		for (const SectionEntry &e : m.sections) {
			if (e.plugin == name)
				found = &e;
		}
		if (!found)
			add(plugins, plugin_title(name) + ": not installed");
		else if (!found->ok)
			add(plugins, plugin_title(name) + ": installed, but it needs an update", Tone::Warning);
		else
			add(plugins, plugin_title(name) + ": installed" +
					     (found->section.plugin_version.empty() ? "" : ", version " + found->section.plugin_version));
	}
	v.blocks.push_back(plugins);

	size_t impact_index = 0;
	for (const SectionEntry &e : m.sections) {
		const PluginImpact *impact = nullptr;
		if (e.ok)
			impact = &v.impacts[impact_index++];
		v.blocks.push_back(plugin_block(m, e, impact));
	}
	if (has_obs_stream)
		v.blocks.push_back(plugin_block(m, obs_entry, &v.impacts[impact_index]));

	// Nothing leaves this PC unredacted.
	v.advice = redact(v.advice);
	for (Block &b : v.blocks) {
		for (Line &l : b.lines)
			l.text = redact(l.text);
	}
	return v;
}

std::vector<Line> measuring_lines(const Measurer::Progress &p)
{
	using State = Measurer::Progress::State;
	std::vector<Line> out;
	if (p.state == State::Idle)
		return out;
	if (p.state == State::Running)
		out.push_back({Tone::Normal, "Step " + std::to_string(std::max(1, p.step)) + " of " + std::to_string(p.steps) + ": " +
						     p.text + ". Do not start a stream or a recording meanwhile."});
	else
		out.push_back({p.state == State::Failed ? Tone::Warning : Tone::Normal, p.text});
	for (const Measurement &m : p.results) {
		std::string what = std::string(encoder_title(m.encoder)) + " " + m.preset + " " + std::to_string(m.width) + "x" +
				   std::to_string(m.height) + " at " + fmt_number(m.fps, 0) + " fps: ";
		if (!m.works)
			out.push_back({Tone::Warning, what + "does not work" + (m.reason.empty() ? "" : " (" + m.reason + ")")});
		else if (m.core_ms_per_frame < 0)
			out.push_back({Tone::Normal, what + "works; its processor time is too small to measure"});
		else
			out.push_back({Tone::Normal, what + "works, " + fmt_number(m.core_ms_per_frame, 1) +
							     " ms of processor time for one picture"});
	}
	for (Line &l : out)
		l.text = redact(l.text);
	return out;
}

std::string report_text(const View &v)
{
	std::string r = "NTJ Doctor report\n=================\n\n";
	r += v.headline + "\n" + v.advice + "\n";
	for (const Block &b : v.blocks) {
		r += "\n" + b.title + "\n";
		for (size_t i = 0; i < b.title.size(); i++)
			r += '-';
		r += "\n";
		for (const Line &l : b.lines) {
			const char *mark = l.tone == Tone::Bad ? "[problem] " : l.tone == Tone::Warning ? "[warning] " : "";
			r += "- " + std::string(mark) + l.text + "\n";
		}
	}
	return redact(r);
}

} // namespace ntj::doctor
