#include "encoders.hpp"

#include <cctype>

#include "json.hpp"
#include "text.hpp"

namespace ntj::doctor {

const char *obs_encoder_id(Encoder e)
{
	switch (e) {
	case Encoder::X264: return "obs_x264";
	case Encoder::QuickSync: return "obs_qsv11_soft_v2";
	case Encoder::Nvenc: return "obs_nvenc_h264_soft";
	case Encoder::Amf: return "h264_fallback_amf";
	case Encoder::None: break;
	}
	return "";
}

const char *encoder_title(Encoder e)
{
	switch (e) {
	case Encoder::X264: return "x264 (processor)";
	case Encoder::QuickSync: return "Intel Quick Sync";
	case Encoder::Nvenc: return "NVIDIA NVENC";
	case Encoder::Amf: return "AMD AMF";
	case Encoder::None: break;
	}
	return "none";
}

const char *trial_preset(Encoder e)
{
	switch (e) {
	case Encoder::X264: return "veryfast";
	case Encoder::QuickSync: return "TU7";
	case Encoder::Nvenc: return "p3";
	case Encoder::Amf: return "speed";
	case Encoder::None: break;
	}
	return "";
}

bool is_hardware(Encoder e)
{
	return e == Encoder::QuickSync || e == Encoder::Nvenc || e == Encoder::Amf;
}

bool can_measure(Encoder e)
{
	return e == Encoder::X264 || e == Encoder::QuickSync || e == Encoder::Amf;
}

Encoder encoder_from_obs_id(const std::string &id)
{
	for (Encoder e : {Encoder::X264, Encoder::QuickSync, Encoder::Nvenc, Encoder::Amf}) {
		if (id == obs_encoder_id(e))
			return e;
	}
	return Encoder::None;
}

std::string stream_encoder_title(const std::string &id)
{
	std::string l;
	for (char c : id)
		l += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	if (l.find("x264") != std::string::npos)
		return "x264";
	if (l.find("qsv") != std::string::npos)
		return "Intel Quick Sync";
	if (l.find("nvenc") != std::string::npos)
		return "NVIDIA NVENC";
	if (l.find("amf") != std::string::npos || l == "amd")
		return "AMD AMF";
	return id;
}

Encoder stream_encoder_kind(const std::string &id)
{
	std::string t = stream_encoder_title(id);
	if (t == "x264")
		return Encoder::X264;
	if (t == "Intel Quick Sync")
		return Encoder::QuickSync;
	if (t == "NVIDIA NVENC")
		return Encoder::Nvenc;
	if (t == "AMD AMF")
		return Encoder::Amf;
	return Encoder::None;
}

namespace {

std::string lower_of(std::string s)
{
	for (char &c : s)
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return s;
}

} // namespace

EncodeSetup make_setup(const std::string &rate_control, int quality, int bframes, const std::string &profile, int threads,
		       int bitrate_kbps)
{
	EncodeSetup s;
	std::string rc = lower_of(rate_control);
	s.rate_control = rc == "crf" || rc == "cqp" || rc == "icq" ? rc : "cbr";
	s.bframes = bframes < 0 ? -1 : bframes;
	s.profile = lower_of(profile);
	s.threads = threads < 0 ? 0 : threads;
	if (s.rate_control == "cbr") {
		s.quality = 0;
		s.bitrate_kbps = bitrate_kbps > 0 ? bitrate_kbps : 6000;
	} else {
		s.quality = quality < 0 ? 0 : quality;
		s.bitrate_kbps = 0;
	}
	return s;
}

EncodeSetup setup_of(const Workload &w)
{
	return make_setup(w.rate_control, w.quality, w.bframes, w.profile, w.threads, w.bitrate_kbps);
}

EncodeSetup setup_of(const Measurement &m)
{
	return make_setup(m.rate_control, m.quality, m.bframes, m.profile, m.threads, m.bitrate_kbps);
}

bool operator==(const EncodeSetup &a, const EncodeSetup &b)
{
	return a.rate_control == b.rate_control && a.quality == b.quality && a.bframes == b.bframes && a.profile == b.profile &&
	       a.threads == b.threads && a.bitrate_kbps == b.bitrate_kbps;
}

std::string setup_text(const EncodeSetup &s)
{
	if (s.rate_control == "cbr")
		return std::string();
	if (s.quality > 0)
		return "constant quality " + std::to_string(s.quality);
	return "constant quality";
}

EncoderSettings encoder_settings(Encoder e, const std::string &preset, const EncodeSetup &setup)
{
	EncoderSettings s;
	std::string p = preset.empty() ? trial_preset(e) : preset;
	const bool cbr = setup.rate_control == "cbr";
	const bool upper_case_rc = e != Encoder::Nvenc; // NVENC names them in lower case
	auto rc = [&](const char *name) {
		std::string n = name;
		if (upper_case_rc) {
			for (char &c : n)
				c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
		}
		s.strings.emplace_back("rate_control", n);
	};
	switch (e) {
	case Encoder::X264:
		rc(cbr ? "cbr" : "crf");
		if (cbr)
			s.ints.emplace_back("bitrate", setup.bitrate_kbps);
		else if (setup.quality > 0)
			s.ints.emplace_back("crf", setup.quality);
		break;
	case Encoder::QuickSync:
		rc(cbr ? "cbr" : setup.rate_control == "cqp" ? "cqp" : "icq");
		if (cbr)
			s.ints.emplace_back("bitrate", setup.bitrate_kbps);
		else if (setup.quality > 0)
			s.ints.emplace_back(setup.rate_control == "cqp" ? "cqp" : "icq_quality", setup.quality);
		break;
	case Encoder::Nvenc:
	case Encoder::Amf:
		rc(cbr ? "cbr" : "cqp");
		if (cbr)
			s.ints.emplace_back("bitrate", setup.bitrate_kbps);
		else if (setup.quality > 0)
			s.ints.emplace_back("cqp", setup.quality);
		break;
	case Encoder::None:
		break;
	}
	s.ints.emplace_back("keyint_sec", 2);
	if (setup.bframes >= 0)
		s.ints.emplace_back(e == Encoder::QuickSync ? "bframes" : "bf", setup.bframes);
	if (!setup.profile.empty())
		s.strings.emplace_back("profile", setup.profile);
	switch (e) {
	case Encoder::X264:
		s.strings.emplace_back("preset", p);
		{
			// OBS applies x264opts after the rate control, and "qp" switches x264 to a constant quantizer without
			// the lookahead that CRF has. That is what NTJ Capture sets for "cqp", so that is what is measured.
			std::string opts;
			if (setup.threads > 0)
				opts = "threads=" + std::to_string(setup.threads);
			if (setup.rate_control == "cqp" && setup.quality > 0)
				opts += (opts.empty() ? "" : " ") + std::string("qp=") + std::to_string(setup.quality);
			if (!opts.empty())
				s.strings.emplace_back("x264opts", opts);
		}
		break;
	case Encoder::QuickSync:
		s.strings.emplace_back("target_usage", p);
		break;
	case Encoder::Nvenc:
	case Encoder::Amf:
		s.strings.emplace_back("preset", p);
		break;
	case Encoder::None:
		break;
	}
	return s;
}

bool read_stream_encoder_file(const std::string &text, StreamEncoderFile &out)
{
	if (text.empty() || text.size() > 64 * 1024)
		return false;
	json::Value root;
	std::string err;
	if (!json::parse(text, root, err) || !root.is(json::Value::Type::Object))
		return false;
	for (const char *key : {"preset", "target_usage"}) {
		const json::Value *v = root.get(key);
		if (v && v->is(json::Value::Type::String) && !v->str.empty()) {
			out.preset = clean_text(v->str, kMaxPreset);
			break;
		}
	}
	const json::Value *b = root.get("bitrate");
	if (b && b->is(json::Value::Type::Number) && b->num >= 0 && b->num <= 1000000)
		out.bitrate_kbps = static_cast<int>(b->num);
	return true;
}

bool rescale_size(int filter, const std::string &res, int &w, int &h)
{
	if (filter == 0 || res.empty() || res.size() > 16)
		return false;
	size_t x = res.find('x');
	if (x == std::string::npos || x == 0 || x + 1 >= res.size())
		return false;
	long long v[2] = {0, 0};
	for (int part = 0; part < 2; part++) {
		size_t from = part == 0 ? 0 : x + 1, to = part == 0 ? x : res.size();
		for (size_t i = from; i < to; i++) {
			if (res[i] < '0' || res[i] > '9')
				return false;
			v[part] = v[part] * 10 + (res[i] - '0');
		}
		if (v[part] < 16 || v[part] > 16384)
			return false;
	}
	w = static_cast<int>(v[0]);
	h = static_cast<int>(v[1]);
	return true;
}

} // namespace ntj::doctor
