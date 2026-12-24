#include "verdict.hpp"

#include <algorithm>

#include "text.hpp"
#include "view.hpp"

namespace ntj::doctor {

const char *verdict_title(Verdict v)
{
	switch (v) {
	case Verdict::Fine: return "Fine";
	case Verdict::Tight: return "Tight";
	case Verdict::TooMuch: return "Too much for this PC";
	}
	return "Fine";
}

namespace {

void raise(Judgement &j, Verdict v, Cause cause, const std::string &reason, const std::string &action = std::string())
{
	if (static_cast<int>(v) > static_cast<int>(j.verdict))
		j.verdict = v;
	if (v != Verdict::Fine)
		j.causes.push_back({cause, v, reason, action});
}

std::string capital(std::string s)
{
	if (!s.empty() && s[0] >= 'a' && s[0] <= 'z')
		s[0] = static_cast<char>(s[0] - 'a' + 'A');
	return s;
}

std::string with_stop(const std::string &s)
{
	return !s.empty() && s.back() != '.' ? s + "." : s;
}

} // namespace

void FrameHistory::add(const FrameReading &now, ObsInfo &obs)
{
	// OBS started its video again: the old counters mean nothing now.
	if (!readings_.empty() && now.total < readings_.back().total)
		readings_.clear();
	readings_.push_back(now);
	readings_.erase(std::remove_if(readings_.begin(), readings_.end(),
				       [&](const FrameReading &r) { return now.at_ms - r.at_ms > kRecentMaxMs; }),
			readings_.end());
	size_t ref = 0;
	for (size_t i = 0; i < readings_.size(); i++) {
		if (now.at_ms - readings_[i].at_ms >= kRecentMinMs)
			ref = i;
	}
	readings_.erase(readings_.begin(), readings_.begin() + static_cast<long>(ref));
	// A long run of readings that are all younger than the limit stays small: the window is only opened by hand.
	if (readings_.size() > 64)
		readings_.erase(readings_.begin() + 1, readings_.end() - 32);
	const FrameReading &r = readings_.front();
	obs.recent_frames = now.total - r.total;
	obs.recent_lagged = now.lagged >= r.lagged ? now.lagged - r.lagged : 0;
	obs.recent_skipped = now.skipped >= r.skipped ? now.skipped - r.skipped : 0;
	obs.recent_seconds = static_cast<double>(now.at_ms - r.at_ms) / 1000.0;
}

Judgement judge(const Model &m, const std::vector<PluginImpact> &impacts)
{
	Judgement j;

	double planned = 0;
	bool any_load = false;
	for (const PluginImpact &p : impacts) {
		planned += p.cpu_percent_planned;
		if (!p.items.empty())
			any_load = true;
	}
	if (m.pc.cpu_use_percent >= 0) {
		// The reading counts every thread as a core; the planned costs count what the processor can do.
		j.now_percent = work_percent(m.pc.cpu_use_percent, m.pc.cores, m.pc.physical_cores);
		j.projected_percent = std::min(100.0, j.now_percent + planned);
	} else if (any_load) {
		// Without a reading of the processor, only what the plugins would cost can be judged.
		double all = 0;
		for (const PluginImpact &p : impacts)
			all += p.cpu_percent;
		j.projected_percent = std::min(100.0, all);
	}
	if (j.projected_percent >= kTooMuchPercent)
		raise(j, Verdict::TooMuch, Cause::Processor, "the processor would be " + fmt_number(j.projected_percent, 0) + "% busy");
	else if (j.projected_percent >= kTightPercent)
		raise(j, Verdict::Tight, Cause::Processor, "the processor would be " + fmt_number(j.projected_percent, 0) + "% busy");

	const ObsInfo &o = m.obs;
	if (static_cast<int>(o.recent_frames) >= kMinFramesToJudge) {
		double lagged = 100.0 * o.recent_lagged / o.recent_frames;
		double skipped = 100.0 * o.recent_skipped / o.recent_frames;
		double worst = std::max(lagged, skipped);
		if (worst >= kLaggedTooMuchPercent)
			raise(j, Verdict::TooMuch, Cause::Processor, "OBS missed " + fmt_number(worst, 1) + "% of its frames lately");
		else if (worst >= kLaggedTightPercent)
			raise(j, Verdict::Tight, Cause::Processor, "OBS missed " + fmt_number(worst, 1) + "% of its frames lately");
	} else if (o.fps > 0) {
		// Too few frames since the last reading to say anything: that must not read as "no late frames".
		j.unknowns.push_back("Late frames are not checked yet. Press Check again in 10 seconds.");
	}
	if (o.render_ms >= 0 && o.fps > 0) {
		double share = o.render_ms / (1000.0 / o.fps) * 100.0;
		if (share >= kRenderTooMuchPercent)
			raise(j, Verdict::TooMuch, Cause::Processor,
			      "drawing a frame takes " + fmt_number(share, 0) + "% of the time that one frame has");
		else if (share >= kRenderTightPercent)
			raise(j, Verdict::Tight, Cause::Processor,
			      "drawing a frame takes " + fmt_number(share, 0) + "% of the time that one frame has");
	}
	const std::string network_action =
		"Send to fewer places or with a lower bitrate, and check the upload speed of this connection.";
	if (o.streaming && o.net_total_frames >= kMinFramesToJudge) {
		double dropped = 100.0 * o.net_dropped_frames / o.net_total_frames;
		if (dropped >= kDroppedTooMuchPercent)
			raise(j, Verdict::TooMuch, Cause::Network, fmt_number(dropped, 1) + "% of the frames were dropped on the network",
			      network_action);
		else if (dropped >= kDroppedTightPercent)
			raise(j, Verdict::Tight, Cause::Network, fmt_number(dropped, 1) + "% of the frames were dropped on the network",
			      network_action);
	}

	// Disk: less than 30 minutes of recording left on a drive that a plugin writes to.
	for (const PluginImpact &p : impacts) {
		if (p.disk_kb_per_s <= 0)
			continue;
		for (const DiskInfo &d : m.disks) {
			if (d.drive != p.disk_drive || d.free_kb < 0)
				continue;
			double hours = d.free_kb / p.disk_kb_per_s / 3600.0;
			std::string what = "the disk " + d.drive + " is full in " + fmt_hours(hours);
			std::string action = "Free some space on " + d.drive + ", record on another drive, or record fewer cameras.";
			if (hours < 0.5)
				raise(j, Verdict::TooMuch, Cause::Disk, what, action);
			else if (hours < 2)
				raise(j, Verdict::Tight, Cause::Disk, what, action);
		}
	}

	// Warnings of the plugins make it at least Tight.
	for (const SectionEntry &e : m.sections) {
		if (!e.ok)
			continue;
		for (const Note &n : e.section.notes) {
			if (n.level == Level::Warning) {
				raise(j, Verdict::Tight, Cause::Plugin, n.text, n.text);
			}
		}
	}

	// A plugin set to a hardware encoder that does not work here, with no fallback: it does not start.
	for (const PluginImpact &p : impacts) {
		for (const Blocked &b : p.blocked)
			raise(j, Verdict::TooMuch, Cause::Unusable, b.text, b.action);
	}

	// OBS does not swap a missing hardware encoder for x264 in Advanced mode: the stream just fails.
	if (std::string blocked = stream_blocked_reason(m); !blocked.empty())
		raise(j, Verdict::TooMuch, Cause::Obs, blocked, "Choose x264 in Settings, Output.");

	// What is not counted must not look like "nothing to worry about".
	for (const SectionEntry &e : m.sections) {
		if (!e.ok)
			j.unknowns.push_back(plugin_title(e.plugin) + " gave something that cannot be read, so its load is not counted.");
	}
	if (o.stream_kind == Encoder::None) {
		if (o.stream_encoder.empty())
			j.unknowns.push_back("The stream of OBS itself is not counted because its encoder is not known.");
		else
			j.unknowns.push_back("The stream of OBS itself is not counted because its encoder, " +
					     clean_text(o.stream_encoder, 40) + ", is one that the doctor does not know.");
	} else if (o.stream_kind == Encoder::X264 && o.stream_preset.empty()) {
		j.unknowns.push_back("The x264 preset of the OBS stream could not be read, so veryfast is assumed.");
	}

	// Worst first, the order of finding them within the same weight.
	std::stable_sort(j.causes.begin(), j.causes.end(),
			 [](const Reason &a, const Reason &b) { return static_cast<int>(a.severity) > static_cast<int>(b.severity); });
	for (const Reason &r : j.causes)
		j.reasons.push_back(r.text);

	// The advice: the biggest saving when the processor is the worst reason; else what fits the worst reason.
	const Saving *best = nullptr;
	for (const PluginImpact &p : impacts) {
		for (const Saving &s : p.savings) {
			if (!best || s.percent > best->percent)
				best = &s;
		}
	}
	std::string unknown_text;
	for (const std::string &u : j.unknowns)
		unknown_text += " " + u;
	j.headline = verdict_title(j.verdict);
	if (j.verdict == Verdict::Fine && any_load && !j.unknowns.empty())
		j.headline = "Fine as far as it is known";
	if (j.verdict != Verdict::Fine) {
		const Reason &worst = j.causes.front();
		if (worst.cause == Cause::Plugin) {
			j.advice = worst.action;
		} else if (worst.cause != Cause::Processor) {
			j.advice = capital(with_stop(worst.text)) + " " + worst.action;
		} else if (best) {
			j.advice = capital(with_stop(worst.text)) + " " + best->text + ".";
		} else if (m.pc.software_render) {
			j.advice = capital(with_stop(worst.text)) +
				   " OBS draws on the processor. A graphics driver, or a smaller canvas and fewer frames per second, "
				   "would free the most.";
		} else {
			j.advice = capital(with_stop(worst.text)) +
				   " Lower the picture size or the frame rate, or use a faster encoder preset.";
		}
	} else if (!any_load) {
		j.advice = "Nothing is set up yet, so there is no extra load to judge." + unknown_text;
	} else if (!j.unknowns.empty()) {
		j.advice = unknown_text.substr(1);
	} else if (best) {
		j.advice = "Nothing to change. If you want to save more: " + best->text + ".";
	} else {
		j.advice = "Nothing to change.";
	}
	return j;
}

} // namespace ntj::doctor
