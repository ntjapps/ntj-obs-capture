#include "section.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>

#include "json.hpp"
#include "text.hpp"

namespace ntj::doctor {

const std::vector<std::string> &known_plugins()
{
	static const std::vector<std::string> names = {"mcam", "vertical", "capture"};
	return names;
}

bool is_known_plugin(const std::string &name)
{
	const auto &n = known_plugins();
	return std::find(n.begin(), n.end(), name) != n.end();
}

const char *kind_name(Kind k)
{
	switch (k) {
	case Kind::Encode: return "encode";
	case Kind::Compose: return "compose";
	case Kind::Canvas: return "canvas";
	case Kind::Receive: return "receive";
	case Kind::Send: return "send";
	}
	return "encode";
}

const char *encoder_name(Encoder e)
{
	switch (e) {
	case Encoder::None: return "";
	case Encoder::X264: return "x264";
	case Encoder::QuickSync: return "quicksync";
	case Encoder::Nvenc: return "nvenc";
	case Encoder::Amf: return "amf";
	}
	return "";
}

const char *level_name(Level l)
{
	switch (l) {
	case Level::Ok: return "ok";
	case Level::Advice: return "advice";
	case Level::Warning: return "warning";
	}
	return "advice";
}

std::optional<Kind> parse_kind(const std::string &s)
{
	for (Kind k : {Kind::Encode, Kind::Compose, Kind::Canvas, Kind::Receive, Kind::Send}) {
		if (s == kind_name(k))
			return k;
	}
	return std::nullopt;
}

std::optional<Encoder> parse_encoder(const std::string &s)
{
	for (Encoder e : {Encoder::X264, Encoder::QuickSync, Encoder::Nvenc, Encoder::Amf}) {
		if (s == encoder_name(e))
			return e;
	}
	return std::nullopt;
}

namespace {

using json::Value;

// A number in a range, as an int. Anything else leaves `out` alone and is reported.
bool read_int(const Value *v, const char *name, int64_t lo, int64_t hi, int &out, std::vector<std::string> &problems)
{
	if (!v)
		return false;
	if (!v->is(Value::Type::Number) || v->num < static_cast<double>(lo) || v->num > static_cast<double>(hi)) {
		problems.push_back(std::string("field ") + name + " is not a number from " + std::to_string(lo) + " to " +
				   std::to_string(hi));
		return false;
	}
	out = static_cast<int>(std::llround(v->num));
	return true;
}

bool read_double(const Value *v, const char *name, double lo, double hi, double &out, std::vector<std::string> &problems)
{
	if (!v)
		return false;
	if (!v->is(Value::Type::Number) || v->num < lo || v->num > hi) {
		problems.push_back(std::string("field ") + name + " is not a number in range");
		return false;
	}
	out = v->num;
	return true;
}

bool read_text(const Value *v, const char *name, size_t max, std::string &out, std::vector<std::string> &problems)
{
	if (!v)
		return false;
	if (!v->is(Value::Type::String)) {
		problems.push_back(std::string("field ") + name + " is not text");
		return false;
	}
	out = clean_text(v->str, max);
	return true;
}

bool preset_chars(const std::string &s)
{
	for (char c : s) {
		bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
			  c == '.';
		if (!ok)
			return false;
	}
	return true;
}

bool is_rate_control(const std::string &s)
{
	return s == "cbr" || s == "crf" || s == "cqp" || s == "icq";
}

void read_workload(const Value &w, ParseResult &r)
{
	if (!w.is(Value::Type::Object)) {
		r.problems.push_back("a workload is not an object");
		return;
	}
	Workload out;
	const Value *kind = w.get("kind");
	if (!kind || !kind->is(Value::Type::String) || !parse_kind(kind->str)) {
		r.problems.push_back("a workload has no known kind");
		return;
	}
	out.kind = *parse_kind(kind->str);
	read_text(w.get("label"), "label", kMaxLabel, out.label, r.problems);
	read_int(w.get("count"), "count", 0, 64, out.count, r.problems);
	if (!w.get("count"))
		out.count = 1;
	read_int(w.get("width"), "width", 0, 16384, out.width, r.problems);
	read_int(w.get("height"), "height", 0, 16384, out.height, r.problems);
	read_double(w.get("fps"), "fps", 0, 1000, out.fps, r.problems);
	if (const Value *e = w.get("encoder")) {
		if (e->is(Value::Type::String) && parse_encoder(e->str))
			out.encoder = *parse_encoder(e->str);
		else
			r.problems.push_back("a workload names an unknown encoder");
	}
	std::string preset;
	if (read_text(w.get("preset"), "preset", kMaxPreset, preset, r.problems)) {
		if (preset_chars(preset))
			out.preset = preset;
		else
			r.problems.push_back("a preset has odd characters");
	}
	read_int(w.get("threads"), "threads", 0, 256, out.threads, r.problems);
	read_int(w.get("bitrate_kbps"), "bitrate_kbps", 0, 1000000, out.bitrate_kbps, r.problems);
	std::string rate_control;
	if (read_text(w.get("rate_control"), "rate_control", kMaxPreset, rate_control, r.problems)) {
		for (char &c : rate_control)
			c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		if (is_rate_control(rate_control))
			out.rate_control = rate_control;
		else
			r.problems.push_back("a workload names an unknown rate control");
	}
	read_int(w.get("quality"), "quality", 0, 100, out.quality, r.problems);
	read_int(w.get("bframes"), "bframes", 0, 16, out.bframes, r.problems);
	std::string profile;
	if (read_text(w.get("profile"), "profile", kMaxPreset, profile, r.problems)) {
		if (preset_chars(profile))
			out.profile = profile;
		else
			r.problems.push_back("a profile has odd characters");
	}
	if (const Value *e = w.get("fallback_encoder")) {
		if (e->is(Value::Type::String) && e->str == "none")
			out.no_fallback = true;
		else if (e->is(Value::Type::String) && parse_encoder(e->str))
			out.fallback_encoder = *parse_encoder(e->str);
		else
			r.problems.push_back("a workload names an unknown fallback encoder");
	}
	std::string fallback_preset;
	if (read_text(w.get("fallback_preset"), "fallback_preset", kMaxPreset, fallback_preset, r.problems)) {
		if (preset_chars(fallback_preset))
			out.fallback_preset = fallback_preset;
		else
			r.problems.push_back("a fallback preset has odd characters");
	}
	if (const Value *a = w.get("active")) {
		if (a->is(Value::Type::Bool))
			out.active = a->b;
		else
			r.problems.push_back("field active is not true or false");
	}
	r.section.workloads.push_back(std::move(out));
}

void read_note(const Value &n, ParseResult &r)
{
	if (!n.is(Value::Type::Object)) {
		r.problems.push_back("a note is not an object");
		return;
	}
	Note out;
	const Value *level = n.get("level");
	if (!level || !level->is(Value::Type::String)) {
		r.problems.push_back("a note has no level");
		return;
	}
	if (level->str == "ok")
		out.level = Level::Ok;
	else if (level->str == "advice")
		out.level = Level::Advice;
	else if (level->str == "warning")
		out.level = Level::Warning;
	else {
		r.problems.push_back("a note has an unknown level");
		return;
	}
	if (!read_text(n.get("text"), "text", kMaxNote, out.text, r.problems) || out.text.empty()) {
		r.problems.push_back("a note has no text");
		return;
	}
	r.section.notes.push_back(std::move(out));
}

} // namespace

ParseResult parse_section(const std::string &text, const std::string &expected_plugin)
{
	ParseResult r;
	if (text.empty()) {
		r.error = "the plugin gave no text";
		return r;
	}
	if (text.size() > kMaxSectionBytes) {
		r.error = "the section is bigger than " + std::to_string(kMaxSectionBytes / 1024) + " kB";
		return r;
	}
	Value root;
	std::string err;
	if (!json::parse(text, root, err)) {
		r.error = "the section is not valid JSON (" + err + ")";
		return r;
	}
	if (!root.is(Value::Type::Object)) {
		r.error = "the section is not a JSON object";
		return r;
	}
	const Value *plugin = root.get("plugin");
	if (!plugin || !plugin->is(Value::Type::String) || plugin->str != expected_plugin) {
		r.error = "the section does not name the plugin that was asked";
		return r;
	}
	r.section.plugin = expected_plugin;
	const Value *contract = root.get("contract");
	if (!contract || !contract->is(Value::Type::Number) || !contract->is_int || contract->num < 1 || contract->num > 1000) {
		r.error = "the section has no contract number";
		return r;
	}
	r.section.contract = static_cast<int>(contract->num);

	read_text(root.get("plugin_version"), "plugin_version", kMaxVersion, r.section.plugin_version, r.problems);
	read_text(root.get("state"), "state", kMaxState, r.section.state, r.problems);
	double kbps;
	if (read_double(root.get("network_up_kbps"), "network_up_kbps", 0, 1e7, kbps, r.problems))
		r.section.network_up_kbps = kbps;
	if (read_double(root.get("network_down_kbps"), "network_down_kbps", 0, 1e7, kbps, r.problems))
		r.section.network_down_kbps = kbps;
	read_double(root.get("disk_kb_per_s"), "disk_kb_per_s", 0, 1e7, r.section.disk_kb_per_s, r.problems);
	read_text(root.get("disk_path"), "disk_path", kMaxPath, r.section.disk_path, r.problems);
	double cores;
	if (read_double(root.get("measured_cpu_cores"), "measured_cpu_cores", 0, 1024, cores, r.problems))
		r.section.measured_cpu_cores = cores;

	if (const Value *list = root.get("workloads")) {
		if (!list->is(Value::Type::Array)) {
			r.problems.push_back("workloads is not a list");
		} else {
			if (list->items.size() > kMaxWorkloads)
				r.problems.push_back("more than " + std::to_string(kMaxWorkloads) + " workloads; the rest is left out");
			for (size_t i = 0; i < list->items.size() && i < kMaxWorkloads; i++)
				read_workload(list->items[i], r);
		}
	}
	if (const Value *list = root.get("notes")) {
		if (!list->is(Value::Type::Array)) {
			r.problems.push_back("notes is not a list");
		} else {
			if (list->items.size() > kMaxNotes)
				r.problems.push_back("more than " + std::to_string(kMaxNotes) + " notes; the rest is left out");
			for (size_t i = 0; i < list->items.size() && i < kMaxNotes; i++)
				read_note(list->items[i], r);
		}
	}
	r.ok = true;
	return r;
}

namespace {

std::string num(double v)
{
	char buf[64];
	std::snprintf(buf, sizeof(buf), "%.3f", v);
	std::string s = buf;
	while (!s.empty() && s.back() == '0')
		s.pop_back();
	if (!s.empty() && s.back() == '.')
		s.pop_back();
	return s.empty() ? "0" : s;
}

} // namespace

std::string section_to_json(const Section &s)
{
	std::string o = "{";
	o += "\"plugin\":" + json::quote(s.plugin);
	o += ",\"plugin_version\":" + json::quote(clean_text(s.plugin_version, kMaxVersion));
	o += ",\"contract\":" + std::to_string(s.contract);
	o += ",\"state\":" + json::quote(clean_text(s.state, kMaxState));
	o += ",\"workloads\":[";
	for (size_t i = 0; i < s.workloads.size(); i++) {
		const Workload &w = s.workloads[i];
		if (i)
			o += ",";
		o += "{\"kind\":" + json::quote(kind_name(w.kind));
		o += ",\"label\":" + json::quote(clean_text(w.label, kMaxLabel));
		o += ",\"count\":" + std::to_string(w.count);
		o += ",\"width\":" + std::to_string(w.width);
		o += ",\"height\":" + std::to_string(w.height);
		o += ",\"fps\":" + num(w.fps);
		if (w.encoder != Encoder::None)
			o += ",\"encoder\":" + json::quote(encoder_name(w.encoder));
		if (!w.preset.empty())
			o += ",\"preset\":" + json::quote(clean_text(w.preset, kMaxPreset));
		o += ",\"threads\":" + std::to_string(w.threads);
		o += ",\"bitrate_kbps\":" + std::to_string(w.bitrate_kbps);
		if (!w.rate_control.empty())
			o += ",\"rate_control\":" + json::quote(clean_text(w.rate_control, kMaxPreset));
		if (w.quality > 0)
			o += ",\"quality\":" + std::to_string(w.quality);
		if (w.bframes >= 0)
			o += ",\"bframes\":" + std::to_string(w.bframes);
		if (!w.profile.empty())
			o += ",\"profile\":" + json::quote(clean_text(w.profile, kMaxPreset));
		if (w.no_fallback)
			o += ",\"fallback_encoder\":\"none\"";
		else if (w.fallback_encoder != Encoder::None)
			o += ",\"fallback_encoder\":" + json::quote(encoder_name(w.fallback_encoder));
		if (!w.fallback_preset.empty())
			o += ",\"fallback_preset\":" + json::quote(clean_text(w.fallback_preset, kMaxPreset));
		o += std::string(",\"active\":") + (w.active ? "true" : "false") + "}";
	}
	o += "]";
	if (s.network_up_kbps)
		o += ",\"network_up_kbps\":" + num(*s.network_up_kbps);
	if (s.network_down_kbps)
		o += ",\"network_down_kbps\":" + num(*s.network_down_kbps);
	o += ",\"disk_kb_per_s\":" + num(s.disk_kb_per_s);
	o += ",\"disk_path\":" + json::quote(clean_text(s.disk_path, kMaxPath));
	if (s.measured_cpu_cores)
		o += ",\"measured_cpu_cores\":" + num(*s.measured_cpu_cores);
	o += ",\"notes\":[";
	for (size_t i = 0; i < s.notes.size(); i++) {
		if (i)
			o += ",";
		o += "{\"level\":" + json::quote(level_name(s.notes[i].level)) + ",\"text\":" + json::quote(clean_text(s.notes[i].text, kMaxNote)) + "}";
	}
	o += "]}";
	return o;
}

} // namespace ntj::doctor
