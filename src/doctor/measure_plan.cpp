#include "measure_plan.hpp"

#include <algorithm>
#include <cmath>

#include "encoders.hpp"
#include "view.hpp"

namespace ntj::doctor {

namespace {

bool registered(const Model &m, Encoder e)
{
	for (const EncoderInfo &i : m.encoders) {
		if (i.encoder == e)
			return i.registered;
	}
	return false;
}

bool same(const MeasureConfig &a, const MeasureConfig &b)
{
	return a.encoder == b.encoder && a.preset == b.preset && a.width == b.width && a.height == b.height && a.fps == b.fps &&
	       setup_of(a) == setup_of(b);
}

std::string label_of(const MeasureConfig &c)
{
	std::string s = encoder_title(c.encoder);
	if (!c.preset.empty())
		s += " " + c.preset;
	s += " " + std::to_string(c.width) + "x" + std::to_string(c.height) + " at " + std::to_string(c.fps) + " fps";
	std::string more = setup_text(setup_of(c));
	return more.empty() ? s : s + ", " + more;
}

} // namespace

EncodeSetup setup_of(const MeasureConfig &c)
{
	return make_setup(c.rate_control, c.quality, c.bframes, c.profile, c.threads, c.bitrate_kbps);
}

std::string working_plugin(const std::vector<SectionEntry> &sections)
{
	for (const SectionEntry &e : sections) {
		if (!e.ok)
			continue;
		for (const Workload &w : e.section.workloads) {
			if (w.active && w.kind != Kind::Receive)
				return plugin_title(e.plugin);
		}
	}
	return std::string();
}

Receiving receiving_now(const std::vector<SectionEntry> &sections)
{
	Receiving r;
	for (const SectionEntry &e : sections) {
		if (!e.ok)
			continue;
		for (const Workload &w : e.section.workloads) {
			if (!w.active || w.kind != Kind::Receive)
				continue;
			r.pictures += w.count;
			if (r.plugin.empty())
				r.plugin = plugin_title(e.plugin);
		}
	}
	return r;
}

std::string receiving_note(const Receiving &receiving)
{
	if (receiving.pictures <= 0)
		return std::string();
	return receiving.plugin + " was receiving cameras meanwhile. Their load is not part of the figures, but the figures "
				  "are less sure than with no camera running.";
}

std::string refusal_reason(const Model &m)
{
	if (m.obs.streaming)
		return "OBS is streaming. Stop the stream first.";
	if (m.obs.recording)
		return "OBS is recording. Stop the recording first.";
	std::string working = working_plugin(m.sections);
	return working.empty() ? working : working + " is working. Stop it first.";
}

int planned_ms(const MeasurePlan &p)
{
	int total = p.configs.empty() ? 0 : p.timing.baseline_ms;
	for (const MeasureConfig &c : p.configs)
		total += (c.trial ? p.timing.trial_ms : p.timing.config_ms) + p.timing.overhead_ms;
	return total;
}

MeasurePlan plan_measurement(const Model &m, const Timing &timing)
{
	MeasurePlan plan;
	plan.timing = timing;
	plan.receiving = receiving_now(m.sections);
	std::vector<MeasureConfig> wanted;

	// The settings that the plugins use, and OBS's own stream.
	std::vector<Section> sections;
	for (const SectionEntry &e : m.sections) {
		if (e.ok)
			sections.push_back(e.section);
	}
	Section own = obs_stream_section(m);
	if (!own.workloads.empty())
		sections.push_back(own);
	std::vector<MeasureConfig> used;
	for (const Section &sec : sections) {
		for (const Workload &w : sec.workloads) {
			if (w.kind != Kind::Encode || w.width <= 0 || w.height <= 0 || w.fps <= 0)
				continue;
			MeasureConfig c;
			c.encoder = w.encoder == Encoder::None ? Encoder::X264 : w.encoder;
			// Not an encoder that cannot be tried without risk, and not a size from another DLL that would eat the memory.
			if (!registered(m, c.encoder) || !can_measure(c.encoder))
				continue;
			if (static_cast<double>(w.width) * w.height > kMaxMeasuredPixels) {
				plan.left_out++;
				continue;
			}
			c.preset = w.preset.empty() ? trial_preset(c.encoder) : w.preset;
			c.width = w.width;
			c.height = w.height;
			c.fps = std::max(1, static_cast<int>(std::lround(w.fps)));
			c.threads = w.threads;
			c.bitrate_kbps = w.bitrate_kbps > 0 ? w.bitrate_kbps : 6000;
			c.rate_control = w.rate_control;
			c.quality = w.quality;
			c.bframes = w.bframes;
			c.profile = w.profile;
			c.label = label_of(c);
			if (std::none_of(used.begin(), used.end(), [&](const MeasureConfig &o) { return same(o, c); }))
				used.push_back(c);
		}
	}

	// Trials of the hardware encoders that no plugin uses.
	for (Encoder e : {Encoder::QuickSync, Encoder::Nvenc, Encoder::Amf}) {
		if (!registered(m, e) || !can_measure(e))
			continue;
		if (std::any_of(used.begin(), used.end(), [&](const MeasureConfig &c) { return c.encoder == e; }))
			continue;
		MeasureConfig c;
		c.encoder = e;
		c.preset = trial_preset(e);
		c.trial = true;
		c.label = label_of(c);
		wanted.push_back(c);
	}
	for (const MeasureConfig &c : used)
		wanted.push_back(c);
	if (registered(m, Encoder::X264) &&
	    std::none_of(wanted.begin(), wanted.end(), [](const MeasureConfig &c) { return c.encoder == Encoder::X264; })) {
		MeasureConfig c;
		c.encoder = Encoder::X264;
		c.preset = trial_preset(Encoder::X264);
		c.trial = true;
		c.label = label_of(c);
		wanted.push_back(c);
	}

	int total = timing.baseline_ms;
	for (const MeasureConfig &c : wanted) {
		int cost = (c.trial ? timing.trial_ms : timing.config_ms) + timing.overhead_ms;
		if (total + cost > timing.budget_ms) {
			plan.left_out++;
			continue;
		}
		total += cost;
		plan.configs.push_back(c);
	}
	return plan;
}

} // namespace ntj::doctor
