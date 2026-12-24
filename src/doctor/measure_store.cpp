#include "measure_store.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "encoders.hpp"
#include "json.hpp"
#include "text.hpp"

namespace ntj::doctor {

namespace {

using json::Value;

std::string num(double v)
{
	char buf[64];
	std::snprintf(buf, sizeof(buf), "%.4f", v);
	return buf;
}

bool same_key(const Measurement &a, const Measurement &b)
{
	return a.encoder == b.encoder && a.preset == b.preset && a.width == b.width && a.height == b.height &&
	       std::fabs(a.fps - b.fps) < 0.01 && setup_of(a) == setup_of(b);
}

} // namespace

std::string store_to_json(const std::vector<Measured> &sets)
{
	std::string o = "{\"format\":1,\"sets\":[";
	for (size_t i = 0; i < sets.size(); i++) {
		const Measured &s = sets[i];
		if (i)
			o += ",";
		o += "{\"cpu\":" + json::quote(clean_text(s.cpu_name, 120));
		o += ",\"obs\":" + json::quote(clean_text(s.obs_version, 40));
		o += ",\"when\":" + std::to_string(s.when_unix);
		o += ",\"items\":[";
		for (size_t k = 0; k < s.items.size(); k++) {
			const Measurement &m = s.items[k];
			if (k)
				o += ",";
			o += "{\"encoder\":" + json::quote(encoder_name(m.encoder));
			o += ",\"preset\":" + json::quote(clean_text(m.preset, kMaxPreset));
			o += ",\"width\":" + std::to_string(m.width);
			o += ",\"height\":" + std::to_string(m.height);
			o += ",\"fps\":" + num(m.fps);
			EncodeSetup setup = setup_of(m);
			o += ",\"rate_control\":" + json::quote(setup.rate_control);
			o += ",\"quality\":" + std::to_string(setup.quality);
			o += ",\"bframes\":" + std::to_string(setup.bframes);
			o += ",\"profile\":" + json::quote(clean_text(setup.profile, kMaxPreset));
			o += ",\"threads\":" + std::to_string(setup.threads);
			o += ",\"bitrate_kbps\":" + std::to_string(setup.bitrate_kbps);
			o += std::string(",\"works\":") + (m.works ? "true" : "false");
			o += ",\"reason\":" + json::quote(redact(clean_text(m.reason, 200)));
			o += ",\"core_ms_per_frame\":" + num(m.core_ms_per_frame) + "}";
		}
		o += "]}";
	}
	o += "]}";
	return o;
}

bool store_from_json(const std::string &text, std::vector<Measured> &out)
{
	out.clear();
	if (text.empty() || text.size() > kMaxStoreBytes)
		return false;
	Value root;
	std::string err;
	if (!json::parse(text, root, err) || !root.is(Value::Type::Object))
		return false;
	const Value *fmt = root.get("format");
	const Value *sets = root.get("sets");
	if (!fmt || !fmt->is(Value::Type::Number) || fmt->num != 1 || !sets || !sets->is(Value::Type::Array))
		return false;
	for (const Value &sv : sets->items) {
		if (out.size() >= kMaxSets)
			break;
		if (!sv.is(Value::Type::Object))
			continue;
		const Value *cpu = sv.get("cpu");
		const Value *obs = sv.get("obs");
		const Value *when = sv.get("when");
		const Value *items = sv.get("items");
		if (!cpu || !cpu->is(Value::Type::String) || !obs || !obs->is(Value::Type::String) || !items ||
		    !items->is(Value::Type::Array))
			continue;
		Measured set;
		set.cpu_name = clean_text(cpu->str, 120);
		set.obs_version = clean_text(obs->str, 40);
		if (when && when->is(Value::Type::Number) && when->num >= 0 && when->num < 4e12)
			set.when_unix = static_cast<int64_t>(when->num);
		for (const Value &iv : items->items) {
			if (set.items.size() >= kMaxItemsPerSet)
				break;
			if (!iv.is(Value::Type::Object))
				continue;
			const Value *enc = iv.get("encoder");
			const Value *preset = iv.get("preset");
			const Value *w = iv.get("width");
			const Value *h = iv.get("height");
			const Value *fps = iv.get("fps");
			const Value *works = iv.get("works");
			const Value *reason = iv.get("reason");
			const Value *ms = iv.get("core_ms_per_frame");
			if (!enc || !enc->is(Value::Type::String) || !parse_encoder(enc->str) || !preset ||
			    !preset->is(Value::Type::String) || !w || !w->is(Value::Type::Number) || !h ||
			    !h->is(Value::Type::Number) || !fps || !fps->is(Value::Type::Number) || !works ||
			    !works->is(Value::Type::Bool) || !ms || !ms->is(Value::Type::Number))
				continue;
			if (w->num < 1 || w->num > 16384 || h->num < 1 || h->num > 16384 || fps->num <= 0 || fps->num > 1000 ||
			    ms->num < -1 || ms->num > 1e6)
				continue;
			Measurement m;
			m.encoder = *parse_encoder(enc->str);
			m.preset = clean_text(preset->str, kMaxPreset);
			m.width = static_cast<int>(w->num);
			m.height = static_cast<int>(h->num);
			m.fps = fps->num;
			// Older files have none of these: that is the plain default setting.
			std::string rc, profile;
			int quality = 0, bframes = -1, threads = 0, bitrate = 0;
			auto number = [&](const char *key, double lo, double hi, int &into) {
				const Value *v = iv.get(key);
				if (v && v->is(Value::Type::Number) && v->num >= lo && v->num <= hi)
					into = static_cast<int>(v->num);
			};
			if (const Value *v = iv.get("rate_control"); v && v->is(Value::Type::String))
				rc = clean_text(v->str, kMaxPreset);
			if (const Value *v = iv.get("profile"); v && v->is(Value::Type::String))
				profile = clean_text(v->str, kMaxPreset);
			number("quality", 0, 100, quality);
			number("bframes", -1, 16, bframes);
			number("threads", 0, 256, threads);
			number("bitrate_kbps", 0, 1000000, bitrate);
			EncodeSetup setup = make_setup(rc, quality, bframes, profile, threads, bitrate);
			m.rate_control = setup.rate_control;
			m.quality = setup.quality;
			m.bframes = setup.bframes;
			m.profile = setup.profile;
			m.threads = setup.threads;
			m.bitrate_kbps = setup.bitrate_kbps;
			m.works = works->b;
			if (reason && reason->is(Value::Type::String))
				m.reason = redact(clean_text(reason->str, 200));
			m.core_ms_per_frame = ms->num;
			set.items.push_back(std::move(m));
		}
		out.push_back(std::move(set));
	}
	return true;
}

const Measured *find_set(const std::vector<Measured> &sets, const std::string &cpu, const std::string &obs)
{
	for (const Measured &s : sets) {
		if (s.cpu_name == cpu && s.obs_version == obs)
			return &s;
	}
	return nullptr;
}

void merge_measurements(std::vector<Measured> &sets, const std::string &cpu, const std::string &obs, int64_t when_unix,
			const std::vector<Measurement> &items)
{
	auto it = std::find_if(sets.begin(), sets.end(),
			       [&](const Measured &s) { return s.cpu_name == cpu && s.obs_version == obs; });
	if (it == sets.end()) {
		Measured fresh;
		fresh.cpu_name = cpu;
		fresh.obs_version = obs;
		sets.push_back(fresh);
		it = sets.end() - 1;
	}
	it->when_unix = when_unix;
	for (const Measurement &m : items) {
		auto old = std::find_if(it->items.begin(), it->items.end(), [&](const Measurement &o) { return same_key(o, m); });
		// The newest result goes last: the order is the age, and the newest trial of an encoder decides.
		if (old != it->items.end())
			it->items.erase(old);
		it->items.push_back(m);
	}
	if (it->items.size() > kMaxItemsPerSet)
		it->items.erase(it->items.begin(), it->items.end() - static_cast<long>(kMaxItemsPerSet));
	// The set that was just changed moves to the end; the oldest ones go first.
	Measured keep = *it;
	sets.erase(it);
	sets.push_back(std::move(keep));
	while (sets.size() > kMaxSets)
		sets.erase(sets.begin());
}

} // namespace ntj::doctor
