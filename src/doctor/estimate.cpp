#include "estimate.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "encoders.hpp"
#include "text.hpp"

namespace ntj::doctor {

namespace {

const char *const kX264Presets[] = {"ultrafast", "superfast", "veryfast", "faster", "fast",
				    "medium",    "slow",      "slower",   "veryslow", "placebo"};
const double kX264MsPerMp[] = {5, 8, 13, 20, 27, 40, 75, 140, 250, 400};

int preset_index(const std::string &preset)
{
	for (int i = 0; i < 10; i++) {
		if (preset == kX264Presets[i])
			return i;
	}
	return 5; // medium, the x264 default
}

std::string size_text(int w, int h)
{
	return std::to_string(w) + "x" + std::to_string(h);
}

std::string fps_text(double fps)
{
	return fmt_number(fps, std::fabs(fps - std::round(fps)) < 0.01 ? 0 : 2);
}

// ms per megapixel from the measurement that fits best: same encoder and preset, nearest picture size. `exact` is
// true when its size and rate are those of the workload, else the figure is only scaled to it.
struct MeasuredRate {
	double ms_per_mp = 0;
	bool exact = false;
	int width = 0, height = 0;
};

std::optional<MeasuredRate> measured_ms_per_mp(const Workload &w, const Context &ctx)
{
	if (!ctx.measured || w.encoder == Encoder::None)
		return std::nullopt;
	std::string preset = w.preset.empty() ? trial_preset(w.encoder) : w.preset;
	const EncodeSetup setup = setup_of(w);
	double want = megapixels(w.width, w.height);
	if (want <= 0)
		return std::nullopt;
	const Measurement *best = nullptr;
	double best_distance = 0;
	for (const Measurement &m : ctx.measured->items) {
		// Only a measurement of the same setting says anything about this one.
		if (!m.works || m.core_ms_per_frame < 0 || m.encoder != w.encoder || m.preset != preset || !(setup_of(m) == setup))
			continue;
		double mp = megapixels(m.width, m.height);
		if (mp <= 0)
			continue;
		double d = std::fabs(std::log(mp / want));
		if (!best || d < best_distance) {
			best = &m;
			best_distance = d;
		}
	}
	// A picture has a cost of its own that does not shrink with its size, so a figure scaled by the pixels from a
	// picture much smaller (or bigger) is wrong by a large factor. Only sizes within kMaxScaleRatio are scaled.
	if (!best || best_distance > std::log(kMaxScaleRatio) + 1e-9)
		return std::nullopt;
	MeasuredRate r;
	r.ms_per_mp = best->core_ms_per_frame / megapixels(best->width, best->height);
	// The measurement makes even sizes, and the rate is a whole number.
	r.exact = std::abs(best->width - w.width) <= 1 && std::abs(best->height - w.height) <= 1 &&
		  std::fabs(best->fps - w.fps) <= 1.0;
	r.width = best->width;
	r.height = best->height;
	return r;
}

double table_ms_per_mp(const Workload &w, const Context &ctx)
{
	switch (w.kind) {
	case Kind::Encode:
		if (w.encoder == Encoder::X264 || w.encoder == Encoder::None)
			return x264_ms_per_mp(w.preset.empty() ? trial_preset(Encoder::X264) : w.preset);
		return kHardwareMsPerMp;
	case Kind::Compose:
		return kComposeMsPerMp;
	case Kind::Canvas:
		return ctx.software_render ? kSoftwareCanvasMsPerMp : kCanvasMsPerMp;
	case Kind::Receive:
		return kReceiveMsPerMp;
	case Kind::Send:
		return kSendMsPerMp;
	}
	return 0;
}

Cost make_cost(double cores, bool measured, const Context &ctx)
{
	Cost c;
	c.known = true;
	c.cores = cores;
	c.measured = measured;
	c.percent = cores / processor_capacity(ctx) * 100.0;
	return c;
}

bool hardware_failed(const Context &ctx, Encoder e)
{
	return std::find(ctx.failed_hardware.begin(), ctx.failed_hardware.end(), e) != ctx.failed_hardware.end();
}

bool hardware_works(const Context &ctx, Encoder e)
{
	return std::find(ctx.usable_hardware.begin(), ctx.usable_hardware.end(), e) != ctx.usable_hardware.end();
}

Saving make_saving(const std::string &what, double points)
{
	Saving s;
	s.percent = points;
	s.text = what + " saves about " + fmt_number(std::round(points), 0) + "% of the processor";
	return s;
}

} // namespace

double x264_ms_per_mp(const std::string &preset)
{
	return kX264MsPerMp[preset_index(preset)];
}

double megapixels(int width, int height)
{
	return static_cast<double>(width) * height / 1e6;
}

double processor_capacity(int logical, int physical)
{
	if (logical < 1)
		return 1;
	if (physical > 0 && physical < logical)
		return std::min(static_cast<double>(logical), physical * kHyperThreadGain);
	return logical;
}

double processor_capacity(const Context &ctx)
{
	return processor_capacity(ctx.cores, ctx.physical_cores);
}

double work_percent(double reading_percent, int logical, int physical)
{
	if (logical < 1)
		return reading_percent;
	if (physical < 1 || physical >= logical)
		return reading_percent;
	double capacity = processor_capacity(logical, physical);
	double busy = reading_percent / 100.0 * logical;
	double work = std::min(busy, static_cast<double>(physical)) +
		      std::max(0.0, busy - physical) * (capacity - physical) / (logical - physical);
	return work / capacity * 100.0;
}

Cost estimate_workload(const Workload &w, const Context &ctx)
{
	if (w.width <= 0 || w.height <= 0 || w.fps <= 0 || w.count <= 0)
		return Cost();
	Workload used = w;
	bool fell_back = false;
	// A canvas is drawn at OBS's own rate, whatever the plugin did with the encoding of it.
	if (w.kind == Kind::Canvas && ctx.obs_fps > 0)
		used.fps = ctx.obs_fps;
	// A hardware encoder that is not there or does not work here: the plugin takes another one, x264 unless it says
	// otherwise. What it sets for the one that is gone does not apply to the other.
	Encoder fallback = Encoder::None;
	std::string fallback_preset;
	bool assumed = false;
	if (w.kind == Kind::Encode && is_hardware(w.encoder) && hardware_failed(ctx, w.encoder)) {
		// No fallback at all (an encoder chosen by hand): the plugin does not start, so nothing is counted.
		if (w.no_fallback) {
			Cost b = make_cost(0, false, ctx);
			b.blocked = true;
			return b;
		}
		fallback = w.fallback_encoder == Encoder::None ? Encoder::X264 : w.fallback_encoder;
		bool as_told = !w.fallback_preset.empty();
		if (fallback == w.encoder || (is_hardware(fallback) && hardware_failed(ctx, fallback))) {
			fallback = Encoder::X264;
			as_told = false;
		}
		// The capture plugin takes ultrafast, the others veryfast: without the plugin's word veryfast is a guess.
		fallback_preset = as_told ? w.fallback_preset : trial_preset(fallback);
		assumed = !as_told;
		used.encoder = fallback;
		used.preset = fallback_preset;
		used.rate_control.clear();
		used.quality = 0;
		used.bframes = -1;
		used.profile.clear();
		used.threads = 0;
		fell_back = true;
	}
	double per_mp;
	Cost c;
	// No measurement is used for a fallback: the plugin's setting for it is not known.
	std::optional<MeasuredRate> found;
	if (!fell_back)
		found = measured_ms_per_mp(used, ctx);
	if (const auto &m = found) {
		per_mp = m->ms_per_mp;
		if (m->exact) {
			c.measured = true;
		} else {
			c.scaled_width = m->width;
			c.scaled_height = m->height;
		}
	} else {
		per_mp = table_ms_per_mp(used, ctx);
	}
	double cores = per_mp * megapixels(used.width, used.height) * used.fps * used.count / 1000.0;
	bool measured = c.measured;
	int sw = c.scaled_width, sh = c.scaled_height;
	c = make_cost(cores, measured, ctx);
	c.scaled_width = sw;
	c.scaled_height = sh;
	c.fell_back = fell_back;
	c.fallback_encoder = fallback;
	c.fallback_preset = fallback_preset;
	c.fallback_preset_assumed = assumed;
	return c;
}

std::vector<Saving> savings_for(const Workload &w, const Context &ctx)
{
	std::vector<Saving> out;
	Cost now = estimate_workload(w, ctx);
	if (!now.known || now.percent <= 0)
		return out;
	const std::string who = w.label.empty() ? std::string(kind_name(w.kind)) : w.label;
	auto add = [&](const std::string &what, double new_percent) {
		double points = now.percent - new_percent;
		if (points >= 1.0)
			out.push_back(make_saving(who + ": " + what, points));
	};
	// Every cost is in proportion to the pixels per second, so a smaller picture or fewer frames scale it.
	if (megapixels(w.width, w.height) > 1280.0 * 720.0 / 1e6 * 1.05) {
		bool portrait = w.height > w.width;
		int nw = portrait ? 720 : 1280, nh = portrait ? 1280 : 720;
		double factor = static_cast<double>(nw) * nh / (static_cast<double>(w.width) * w.height);
		add(size_text(nw, nh) + " instead of " + size_text(w.width, w.height), now.percent * factor);
	}
	// OBS draws every canvas at its own rate, so a canvas is not helped by fewer frames for the encoder.
	if (w.fps > 30.5 && w.kind != Kind::Canvas) {
		add("30 frames per second instead of " + fps_text(w.fps), now.percent * 30.0 / w.fps);
	}
	if (w.kind == Kind::Encode && w.encoder == Encoder::X264) {
		std::string cur = w.preset.empty() ? trial_preset(Encoder::X264) : w.preset;
		int ci = preset_index(cur);
		if (ci > preset_index("veryfast"))
			add("preset veryfast instead of " + cur, now.percent * x264_ms_per_mp("veryfast") / kX264MsPerMp[ci]);
	}
	if (w.kind == Kind::Encode && w.encoder == Encoder::X264) {
		for (Encoder hw : {Encoder::QuickSync, Encoder::Nvenc, Encoder::Amf}) {
			if (!hardware_works(ctx, hw))
				continue;
			Workload alt = w;
			alt.encoder = hw;
			alt.preset = trial_preset(hw);
			// The trial of the encoder was made with its plain setting, so that is what is compared with.
			alt.rate_control.clear();
			alt.quality = 0;
			alt.bframes = -1;
			alt.profile.clear();
			alt.threads = 0;
			alt.bitrate_kbps = 0;
			Cost c = estimate_workload(alt, ctx);
			if (c.known)
				add(std::string(encoder_title(hw)) + " instead of x264 (it works on this PC)", c.percent);
		}
	}
	std::sort(out.begin(), out.end(), [](const Saving &a, const Saving &b) { return a.percent > b.percent; });
	return out;
}

PluginImpact impact_of(const Section &s, const Context &ctx)
{
	PluginImpact r;
	r.plugin = s.plugin;
	std::vector<Saving> all;
	for (const Workload &w : s.workloads) {
		ItemImpact it;
		it.label = w.label.empty() ? std::string(kind_name(w.kind)) : w.label;
		it.kind = w.kind;
		it.active = w.active;
		it.encoder = w.encoder;
		it.cost = estimate_workload(w, ctx);
		if (it.cost.blocked) {
			Blocked b;
			b.text = plugin_title(s.plugin) + " is set to " + encoder_title(w.encoder) +
				 ", which does not work on this PC, so it will not start";
			b.action = "Choose Automatic as the encoder in " + plugin_title(s.plugin) + ".";
			bool seen = false;
			for (const Blocked &o : r.blocked)
				seen = seen || o.text == b.text;
			if (!seen)
				r.blocked.push_back(std::move(b));
		}
		if (w.kind == Kind::Encode) {
			r.has_encoders = true;
			Encoder e = w.encoder == Encoder::None ? Encoder::X264 : w.encoder;
			// A fallback is never costed from a measurement, so a measurement could not replace its figure.
			it.can_measure = !it.cost.fell_back &&
					 std::find(ctx.measurable.begin(), ctx.measurable.end(), e) != ctx.measurable.end();
		}
		if (it.cost.known && !it.cost.blocked) {
			r.cpu_percent += it.cost.percent;
			if (!w.active)
				r.cpu_percent_planned += it.cost.percent;
			if (it.cost.measured) {
				r.any_measured = true;
			} else if (it.cost.scaled_width > 0) {
				r.any_scaled = true;
			} else {
				r.any_estimated = true;
				if (it.can_measure)
					r.any_measurable = true;
			}
		}
		if (w.active)
			r.any_active = true;
		for (const Saving &sv : savings_for(w, ctx))
			all.push_back(sv);
		r.items.push_back(std::move(it));
	}
	// The plugin says what goes over the network; nothing is guessed from the bitrates, because a recording to
	// disk has a bitrate too.
	r.up_kbps = s.network_up_kbps;
	r.down_kbps = s.network_down_kbps;
	r.disk_kb_per_s = s.disk_kb_per_s;
	r.disk_drive = drive_of(s.disk_path);
	if (s.measured_cpu_cores)
		r.measured_percent = *s.measured_cpu_cores / processor_capacity(ctx) * 100.0;
	std::sort(all.begin(), all.end(), [](const Saving &a, const Saving &b) { return a.percent > b.percent; });
	if (all.size() > 4)
		all.resize(4);
	r.savings = std::move(all);
	return r;
}

} // namespace ntj::doctor
