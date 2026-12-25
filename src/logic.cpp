#include "logic.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>

namespace ntjc {

static bool reserved_name(const std::string &stem)
{
	// Windows: the name before the first dot counts, in any case.
	std::string base = stem.substr(0, stem.find('.'));
	while (!base.empty() && base.back() == ' ')
		base.pop_back();
	std::string up;
	for (char c : base)
		up += (char)std::toupper((unsigned char)c);
	if (up == "CON" || up == "PRN" || up == "AUX" || up == "NUL" || up == "CONIN$" || up == "CONOUT$")
		return true;
	if (up.size() == 4 && (up.compare(0, 3, "COM") == 0 || up.compare(0, 3, "LPT") == 0))
		return up[3] >= '0' && up[3] <= '9';
	return false;
}

std::string safe_file_stem(const std::string &name)
{
	std::string out;
	for (size_t i = 0; i < name.size(); i++) {
		unsigned char c = (unsigned char)name[i];
		if (c < 0x20 || c == 0x7f || std::string("<>:\"/\\|?*").find((char)c) != std::string::npos)
			out += '_';
		else
			out += (char)c;
	}
	// no cutting in the middle of a UTF-8 character
	const size_t max_bytes = 100;
	if (out.size() > max_bytes) {
		size_t n = max_bytes;
		while (n > 0 && ((unsigned char)out[n] & 0xC0) == 0x80)
			n--;
		out.resize(n);
	}
	while (!out.empty() && (out.back() == '.' || out.back() == ' '))
		out.pop_back();
	size_t lead = 0;
	while (lead < out.size() && out[lead] == ' ')
		lead++;
	out.erase(0, lead);
	if (out.empty())
		out = "item";
	if (reserved_name(out))
		out += '_';
	return out;
}

static std::string lower(const std::string &s)
{
	std::string r = s;
	for (char &c : r)
		c = (char)std::tolower((unsigned char)c);
	return r;
}

std::vector<std::string> unique_stems(const std::vector<std::string> &stems)
{
	std::vector<std::string> out;
	std::vector<std::string> seen;
	for (const std::string &s : stems) {
		std::string name = s;
		for (int n = 2; std::find(seen.begin(), seen.end(), lower(name)) != seen.end(); n++)
			name = s + " (" + std::to_string(n) + ")";
		seen.push_back(lower(name));
		out.push_back(name);
	}
	return out;
}

Size fit_size_any(uint32_t w, uint32_t h, uint32_t limit)
{
	double scale = 1.0;
	if (limit) {
		uint32_t short_side = std::min(w, h), long_side = std::max(w, h);
		double long_limit = limit * 16.0 / 9.0;
		if (short_side > limit)
			scale = std::min(scale, (double)limit / short_side);
		if (long_side > long_limit)
			scale = std::min(scale, long_limit / long_side);
	}
	auto even = [](uint32_t v) { return std::max(2u, v & ~1u); };
	Size s;
	s.w = scale < 1.0 ? even((uint32_t)(w * scale + 0.5)) : even(w);
	s.h = scale < 1.0 ? even((uint32_t)(h * scale + 0.5)) : even(h);
	return s;
}

Size fit_inside(uint32_t w, uint32_t h, Size out)
{
	auto even = [](double v) { return std::max(2u, (uint32_t)v & ~1u); };
	Size in = out;
	if (!w || !h || !out.ok())
		return in;
	// Both sides of the file were rounded to even numbers, each by less than 2 pixels.
	const bool wide = (uint64_t)w * out.h >= (uint64_t)h * out.w;
	const double exact = wide ? (double)h * out.w / w : (double)w * out.h / h;
	const double full = wide ? out.h : out.w, other = wide ? out.w : out.h;
	if (full - exact <= 2.0 + 2.0 * full / other)
		return in;
	(wide ? in.h : in.w) = even(exact);
	return in;
}

Size fit_size(uint32_t w, uint32_t h, uint32_t limit)
{
	const uint32_t min_side = 64, max_side = 8192;
	if (w < min_side || h < min_side || w > max_side || h > max_side)
		return {};
	Size s = fit_size_any(w, h, limit);
	if (s.w < min_side || s.h < min_side)
		return {};
	return s;
}

Rate record_rate(uint32_t main_num, uint32_t main_den, uint32_t wanted_fps)
{
	Rate r;
	if (!main_num || !main_den) {
		r.num = wanted_fps ? wanted_fps : 30;
		r.den = 1;
		return r;
	}
	double main_fps = (double)main_num / main_den;
	double want = wanted_fps ? wanted_fps : 30;
	uint32_t div = (uint32_t)(main_fps / want + 0.5);
	if (div < 1)
		div = 1;
	r.divisor = div;
	r.num = main_num;
	r.den = main_den * div;
	return r;
}

Codec codec_from(const std::string &s)
{
	return s == "hevc" ? Codec::HEVC : Codec::H264;
}

Quality quality_from(const std::string &s)
{
	if (s == "small")
		return Quality::Small;
	if (s == "high")
		return Quality::High;
	return Quality::Normal;
}

static Setting S(const char *k, const char *v)
{
	Setting s;
	s.type = Setting::Str;
	s.key = k;
	s.s = v;
	return s;
}
static Setting I(const char *k, int64_t v)
{
	Setting s;
	s.type = Setting::Int;
	s.key = k;
	s.i = v;
	return s;
}
static Setting B(const char *k, bool v)
{
	Setting s;
	s.type = Setting::Bool;
	s.key = k;
	s.b = v;
	return s;
}

static int qp_for(Quality q)
{
	return q == Quality::Small ? 28 : q == Quality::High ? 20 : 24;
}

EncoderSpec software_spec(Quality q)
{
	EncoderSpec e;
	e.id = "obs_x264";
	int crf = q == Quality::Small ? 24 : q == Quality::High ? 17 : 20;
	// OBS applies x264opts after the rate control, and "qp" switches x264 to a constant quantizer. CRF makes x264 look
	// ahead on a half-size copy of every picture (about a sixth of its time), which a constant quantizer does not.
	int qp = q == Quality::Small ? 25 : q == Quality::High ? 18 : 21;
	e.settings = {S("rate_control", "CRF"), I("crf", crf), S("preset", "ultrafast"), I("bf", 0), I("keyint_sec", 2),
		      S("x264opts", ("threads=1 qp=" + std::to_string(qp)).c_str()), S("profile", "high")};
	return e;
}

// With pictures from RAM (an own video_t) only these ids are safe. obs_nvenc_h264_soft, obs_nvenc_hevc_soft and
// obs_qsv11_hevc_soft ask OBS for the mix of the video_t while they start, and an own video_t has none: OBS crashes.
std::vector<std::string> hardware_ids(Codec c, bool ram)
{
	if (c == Codec::HEVC) {
		if (ram)
			return {"h265_fallback_amf"};
		return {"obs_qsv11_hevc", "obs_nvenc_hevc_tex", "h265_texture_amf"};
	}
	if (ram)
		return {"obs_qsv11_soft_v2", "h264_fallback_amf"};
	return {"obs_qsv11_v2", "obs_nvenc_h264_tex", "h264_texture_amf"};
}

EncoderSpec hardware_spec(const std::string &id, Quality q)
{
	EncoderSpec e;
	int qp = qp_for(q);
	int icq = q == Quality::Small ? 26 : q == Quality::High ? 19 : 22;
	bool hevc = id.find("hevc") != std::string::npos || id.find("h265") != std::string::npos;
	const char *profile = hevc ? "main" : "high";
	if (id.rfind("obs_nvenc_", 0) == 0) {
		// OBS's own defaults use P5, two passes, look-ahead and adaptive quantization: those load the GPU.
		e.id = id;
		e.texture = id.size() > 4 && id.compare(id.size() - 4, 4, "_tex") == 0;
		e.settings = {S("rate_control", "cqp"), I("cqp", qp), S("preset", "p1"), S("multipass", "disabled"),
			      B("lookahead", false), B("adaptive_quantization", false), I("bf", 0),
			      I("keyint_sec", 2), S("profile", profile)};
	} else if (id.find("_amf") != std::string::npos) {
		e.id = id;
		e.texture = id.find("texture_amf") != std::string::npos;
		e.settings = {S("rate_control", "CQP"), I("cqp", qp), S("preset", "speed"), I("bf", 0),
			      I("keyint_sec", 2), S("profile", profile)};
	} else if (id.rfind("obs_qsv11", 0) == 0) {
		e.id = id;
		e.texture = id == "obs_qsv11_v2" || id == "obs_qsv11_hevc";
		// ICQ: constant quality, and the fastest target usage
		e.settings = {S("rate_control", "ICQ"), I("icq_quality", icq), I("cqp", qp), S("target_usage", "TU7"), S("latency", "ultra-low"),
			      I("bframes", 0), I("keyint_sec", 2), S("profile", profile)};
	}
	return e;
}

Chain encoder_chain(Codec c, Quality q, bool software_only, bool ram,
		    const std::function<bool(const std::string &)> &registered)
{
	Chain ch;
	size_t own_codec = 0; // how many of the specs make the codec that was asked for
	if (!software_only) {
		for (const std::string &id : hardware_ids(c, ram)) {
			if (registered(id))
				ch.specs.push_back(hardware_spec(id, q));
		}
		own_codec = ch.specs.size();
		// H.265 has no software encoder here. When no H.265 encoder is there, or one does not start, the file is H.264, by
		// Quick Sync or another hardware encoder first, and by the processor last.
		if (c == Codec::HEVC) {
			for (const std::string &id : hardware_ids(Codec::H264, ram)) {
				if (registered(id))
					ch.specs.push_back(hardware_spec(id, q));
			}
		}
	}
	ch.specs.push_back(software_spec(q)); // H.264 only, always the last way out
	if (c == Codec::HEVC && own_codec == 0) {
		const bool cpu = ch.specs.front().id == "obs_x264";
		const std::string how = cpu ? ", encoded by the processor (x264)." : " with a hardware encoder (" + ch.specs.front().id + ").";
		ch.note = software_only ? "H.265 needs a hardware encoder; recording H.264" + how
					: "No hardware encoder for H.265 here; recording H.264" + how;
	}
	return ch;
}

DiskState disk_state(uint64_t free_bytes, uint64_t reserve)
{
	if (free_bytes < reserve)
		return DiskState::Stop;
	if (free_bytes < reserve * 2)
		return DiskState::Low;
	return DiskState::Ok;
}

std::string format_bytes(uint64_t b)
{
	char buf[32];
	if (b < 1024ULL * 1024)
		std::snprintf(buf, sizeof(buf), "%.0f KB", b / 1024.0);
	else if (b < 1024ULL * 1024 * 1024)
		std::snprintf(buf, sizeof(buf), "%.1f MB", b / 1048576.0);
	else
		std::snprintf(buf, sizeof(buf), "%.2f GB", b / 1073741824.0);
	return buf;
}

std::string state_text(ItemState s, uint64_t bytes, const std::string &reason)
{
	switch (s) {
	case ItemState::Waiting:
		return reason.empty() ? "waiting for a picture" : reason;
	case ItemState::Recording:
		return "recording, " + format_bytes(bytes);
	case ItemState::Ended:
		return "ended, " + format_bytes(bytes) + (reason.empty() ? "" : ": " + reason);
	case ItemState::Failed:
		return "failed" + (reason.empty() ? std::string() : ": " + reason);
	}
	return "";
}

std::string recording_dir(const std::string &mode, const std::string &simple_path, const std::string &adv_path)
{
	return mode == "Advanced" ? adv_path : simple_path;
}

static std::string two(int v)
{
	char b[8];
	std::snprintf(b, sizeof(b), "%02d", v);
	return b;
}

std::string session_folder_name(int y, int mo, int d, int h, int mi, int s)
{
	// no colons: Windows does not allow them in a name
	char b[16];
	std::snprintf(b, sizeof(b), "%04d-%02d-%02d", y, mo, d);
	return std::string(b) + " " + two(h) + "." + two(mi) + "." + two(s);
}

std::string join_path(const std::string &dir, const std::string &name)
{
	if (dir.empty())
		return name;
	char last = dir.back();
	return (last == '/' || last == '\\') ? dir + name : dir + "/" + name;
}

uint32_t skipped_since(const SkippedOf &last, const SkippedOf &now)
{
	uint32_t sum = 0;
	for (const auto &n : now) {
		auto l = last.find(n.first);
		if (l != last.end())
			sum += n.second < l->second ? n.second : n.second - l->second;
	}
	return sum;
}

Guard::Load Guard::classify(uint32_t lagged_delta, uint32_t skipped_delta, double base_per_second, double fps) const
{
	const double lost = (double)lagged_delta + (double)skipped_delta;
	// a PC that lags a little without us is not asked to do better than that
	const double base = base_per_second < 0 ? kMaxBase : std::min(base_per_second, kMaxBase);
	const double threshold = p_.frames_per_second_bad + 2.0 * base;
	if (lost < threshold)
		return Load::Ok;
	if (fps > 0 && lost * 100.0 >= fps * p_.heavy_percent)
		return Load::Heavy;
	return Load::Bad;
}

Guard::Action Guard::update(Load load, bool can_half, bool can_end)
{
	if (full_seen_ && since_full_ < 1000000)
		since_full_++;
	if (load == Load::Ok) {
		bad_ = bad_ > 0 ? bad_ - 1 : 0; // leaky: one good second does not wipe out the bad ones before it
		heavy_run_ = 0;
		good_++;
		ends_in_row_ = 0; // relief: ending a file (or the end of the lag) helped
		if (gave_up_ && good_ >= p_.seconds_to_full)
			gave_up_ = false;
		if (half_ && !sticky_ && good_ >= p_.seconds_to_full) {
			half_ = false;
			full_seen_ = true;
			since_full_ = 0;
			return Action::Full;
		}
		return Action::None;
	}
	good_ = 0;
	bad_++;
	heavy_run_ = load == Load::Heavy ? heavy_run_ + 1 : 0;

	if (!half_ && can_half) {
		if (load == Load::Heavy || bad_ >= p_.seconds_to_half) {
			half_ = true;
			bad_ = 0;
			heavy_run_ = 0;
			if (full_seen_ && since_full_ <= p_.relapse_seconds)
				sticky_ = true; // it was too much at full rate, twice
			return Action::Half;
		}
		return Action::None;
	}
	const int limit = half_ ? p_.seconds_to_end : p_.seconds_to_end_alone;
	if (!can_end) {
		if (bad_ > limit)
			bad_ = limit;
		return Action::None;
	}
	if (gave_up_)
		return Action::None;
	if (bad_ >= limit || heavy_run_ >= p_.heavy_seconds_to_end) {
		bad_ = 0;
		heavy_run_ = 0;
		if (ends_in_row_ >= p_.give_up_after_ends) {
			gave_up_ = true;
			return Action::GiveUp;
		}
		ends_in_row_++;
		return Action::End;
	}
	return Action::None;
}

uint32_t parse_limit(const std::string &text)
{
	if (text.empty())
		return 720;
	char *end = nullptr;
	long v = std::strtol(text.c_str(), &end, 10);
	if (end == text.c_str() || *end != '\0' || v < 0 || v > 100000)
		return 720;
	return (uint32_t)v;
}

bool LossWatch::update(uint64_t lost_delta, uint64_t slots_delta)
{
	lost_ += lost_delta;
	slots_ += slots_delta;
	const bool lossy = slots_delta >= kMinSlots && (double)lost_delta * 100.0 >= kLossyPercent * (double)slots_delta;
	if (lossy)
		score_ = std::min(score_ + 1, kScoreCap);
	else if (slots_delta >= kMinSlots && score_ > 0)
		score_--;
	const bool was = losing_;
	if (score_ >= kSecondsToFlag)
		losing_ = true;
	else if (score_ == 0)
		losing_ = false;
	if (losing_)
		ever_ = true;
	return losing_ && !was;
}

void BoxQueue::add(const std::string &text, bool hold)
{
	for (const Entry &e : waiting_)
		if (e.text == text)
			return;
	if (waiting_.size() >= 20) // a box with more than that is not read
		return;
	waiting_.push_back({text, hold});
}

std::string BoxQueue::take(bool on_air)
{
	if (open_)
		return "";
	std::string out;
	std::vector<Entry> keep;
	for (const Entry &e : waiting_) {
		if (on_air && e.hold) {
			keep.push_back(e);
			continue;
		}
		out += (out.empty() ? "" : "\n\n") + e.text;
	}
	if (out.empty())
		return "";
	waiting_ = keep;
	open_ = true;
	return out;
}

std::string BoxQueue::drain()
{
	std::string out;
	for (const Entry &e : waiting_)
		out += (out.empty() ? "" : "\n\n") + e.text;
	waiting_.clear();
	return out;
}

void LossMeter::start_camera(uint64_t used, uint64_t lost)
{
	primed_ = true;
	used_ = used;
	lost_ = lost;
}

LossMeter::Second LossMeter::update_camera(uint64_t used, uint64_t lost, bool last)
{
	Second r;
	if (!primed_ || used < used_ || lost < lost_) {
		start_camera(used, lost);
		return r;
	}
	if (used - used_ < (last ? 1 : kMinPictures)) // nothing is thrown away: the next look covers this time as well
		return r;
	r.valid = true;
	r.due = used - used_;
	// a picture that was needed just before this look can be lost just after it: the rest is reported with the next look
	r.lost = std::min(lost - lost_, r.due);
	used_ = used;
	lost_ += r.lost;
	return r;
}

void LossMeter::start_canvas(uint64_t now_ns, uint64_t total, uint64_t skipped, uint64_t late)
{
	primed_ = true;
	t0_ = now_ns;
	total0_ = total_ = total;
	skipped0_ = skipped_ = skipped;
	late0_ = late_ = late;
	due_ = 0;
	late_seen_ = counted_ = 0;
}

void LossMeter::start_at(uint64_t first_picture_ns)
{
	if (first_picture_ns > t0_)
		t0_ = first_picture_ns;
}

LossMeter::Second LossMeter::update_canvas(uint64_t now_ns, uint64_t total, uint64_t skipped, uint64_t late, double fps, uint32_t divisor)
{
	Second r;
	if (fps <= 0)
		return r;
	if (!primed_ || total < total_ || skipped < skipped_ || late < late_ || now_ns < t0_) {
		start_canvas(now_ns, total, skipped, late);
		return r;
	}
	const double div = divisor ? divisor : 1;
	const double due = (double)(now_ns - t0_) / 1e9 * fps; // in slots of the video_t
	const double beyond_queue = std::max(0.0, due - (double)(total - total0_) - kQueueFrames) / div;
	const double lag = (double)(late - late0_);
	if (beyond_queue == 0)
		late_seen_ = lag;
	// The frames that OBS lagged are in the backlog too until the encoder has got through them, so of the two the larger one.
	const double lost = (double)(skipped - skipped0_) / div + late_seen_ + std::max(lag - late_seen_, beyond_queue);
	const uint64_t due_i = (uint64_t)(due / div + 0.5);
	r.valid = true;
	r.due = due_i > due_ ? due_i - due_ : 0;
	r.lost = std::min<uint64_t>((uint64_t)(std::max(0.0, lost - counted_) + 0.5), r.due);
	counted_ = std::max(counted_, lost);
	due_ = due_i;
	total_ = total;
	skipped_ = skipped;
	late_ = late;
	return r;
}

std::string missing_message(const std::vector<std::string> &names)
{
	if (names.empty())
		return "";
	std::string list;
	for (size_t i = 0; i < names.size(); i++)
		list += (i ? ", '" : "'") + names[i] + "'";
	return list + (names.size() == 1 ? " is" : " are") +
	       " ticked in the NTJ Capture settings but not in this scene collection any more. " +
	       (names.size() == 1 ? "It is" : "They are") + " not recorded. Untick " + (names.size() == 1 ? "it" : "them") +
	       " in the settings.";
}

} // namespace ntjc
