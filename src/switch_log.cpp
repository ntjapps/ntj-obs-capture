// The switching log: pure logic, see switch_log.hpp and docs/switch-log.md. The same rules are in
// tools/switch_labels.py (it rebuilds the table from the log); keep the two in step.
#include "switch_log.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace ntjc {
namespace switchlog {

namespace {

using i64 = long long;
#ifdef __SIZEOF_INT128__
__extension__ typedef __int128 wide;
#else
using wide = long long;
#endif

constexpr size_t kMaxName = 256;     // bytes of a name, a scene or a collection
constexpr size_t kMaxShort = 64;     // uuids, transitions, reasons, file names are cut here (file names: kMaxName)
constexpr size_t kMaxLogItems = 64;  // items of a recording
constexpr size_t kMaxVisible = 64;   // visible items of one look
constexpr size_t kMaxRowScenes = 16; // scene names that one row lists
constexpr i64 kPairWindowUs = 100000; // OBS sends the events of one switch within a few microseconds; 100 ms is generous
// OBS puts the old program in the preview from its user interface, one or two pictures after a cut, later when it is busy. Nobody
// chooses the scene that he has just left within a quarter of a second.
constexpr i64 kSwapWindowUs = 250000;

// ---- text ----------------------------------------------------------------------------------------------------------

// Valid UTF-8 only, cut at `max_bytes` on a character boundary. Every wrong byte becomes U+FFFD.
std::string clean(const std::string &in, size_t max_bytes)
{
	std::string out;
	out.reserve(std::min(in.size(), max_bytes));
	size_t i = 0;
	while (i < in.size()) {
		const unsigned char c = static_cast<unsigned char>(in[i]);
		size_t len = 0;
		uint32_t cp = 0;
		if (c < 0x80) {
			len = 1;
			cp = c;
		} else if (c >= 0xC2 && c <= 0xDF) {
			len = 2;
			cp = c & 0x1Fu;
		} else if ((c & 0xF0) == 0xE0) {
			len = 3;
			cp = c & 0x0Fu;
		} else if (c >= 0xF0 && c <= 0xF4) {
			len = 4;
			cp = c & 0x07u;
		}
		bool ok = len > 0 && i + len <= in.size();
		for (size_t k = 1; ok && k < len; k++) {
			const unsigned char b = static_cast<unsigned char>(in[i + k]);
			if ((b & 0xC0) != 0x80)
				ok = false;
			else
				cp = (cp << 6) | (b & 0x3Fu);
		}
		if (ok && ((len == 3 && cp < 0x800) || (len == 4 && (cp < 0x10000 || cp > 0x10FFFF)) ||
			   (cp >= 0xD800 && cp <= 0xDFFF)))
			ok = false;
		const char *seg = ok ? in.data() + i : "\xEF\xBF\xBD";
		const size_t seglen = ok ? len : 3;
		i += ok ? len : 1;
		if (out.size() + seglen > max_bytes)
			break;
		out.append(seg, seglen);
	}
	return out;
}

void json_string(std::string &o, const std::string &s)
{
	o += '"';
	for (size_t i = 0; i < s.size(); i++) {
		const unsigned char c = static_cast<unsigned char>(s[i]);
		switch (c) {
		case '"': o += "\\\""; break;
		case '\\': o += "\\\\"; break;
		case '\n': o += "\\n"; break;
		case '\r': o += "\\r"; break;
		case '\t': o += "\\t"; break;
		case '\b': o += "\\b"; break;
		case '\f': o += "\\f"; break;
		default:
			if (c < 0x20 || c == 0x7F) {
				char b[8];
				std::snprintf(b, sizeof b, "\\u%04x", c);
				o += b;
			} else if (c == 0xE2 && i + 2 < s.size() && static_cast<unsigned char>(s[i + 1]) == 0x80 &&
				   (static_cast<unsigned char>(s[i + 2]) == 0xA8 ||
				    static_cast<unsigned char>(s[i + 2]) == 0xA9)) {
				o += static_cast<unsigned char>(s[i + 2]) == 0xA8 ? "\\u2028" : "\\u2029";
				i += 2;
			} else {
				o += static_cast<char>(c);
			}
		}
	}
	o += '"';
}

// Numbers are written by hand: no printf format for 64 bits (it differs between Windows runtimes) and no locale.
void append_u(std::string &o, unsigned long long v, int min_digits = 1)
{
	char b[24];
	int n = 0;
	do {
		b[n++] = static_cast<char>('0' + v % 10);
		v /= 10;
	} while (v || n < min_digits);
	while (n)
		o += b[--n];
}

void append_int(std::string &o, i64 v)
{
	if (v < 0) {
		o += '-';
		append_u(o, 0ULL - static_cast<unsigned long long>(v));
	} else {
		append_u(o, static_cast<unsigned long long>(v));
	}
}

// Microseconds as milliseconds with three decimals; `trim` drops zeros at the end (JSON), otherwise fixed (CSV).
void append_ms(std::string &o, i64 us, bool trim)
{
	const unsigned long long u = us < 0 ? 0ULL - static_cast<unsigned long long>(us) : static_cast<unsigned long long>(us);
	if (us < 0)
		o += '-';
	append_u(o, u / 1000);
	unsigned frac = static_cast<unsigned>(u % 1000);
	if (trim && frac == 0)
		return;
	o += '.';
	char d[3] = {static_cast<char>('0' + frac / 100), static_cast<char>('0' + frac / 10 % 10),
		     static_cast<char>('0' + frac % 10)};
	size_t n = 3;
	if (trim)
		while (d[n - 1] == '0')
			n--;
	o.append(d, n);
}

// One cell of the CSV. Controls become spaces (the log has the exact text), a cell that a spreadsheet could take for
// a formula gets a ' in front, and a cell with , or " is quoted.
void csv_cell(std::string &o, const std::string &s)
{
	std::string v;
	v.reserve(s.size() + 2);
	for (unsigned char c : s)
		v += (c < 0x20 || c == 0x7F) ? ' ' : static_cast<char>(c);
	size_t k = 0;
	while (k < v.size() && v[k] == ' ')
		k++;
	if (k < v.size() && (v[k] == '=' || v[k] == '+' || v[k] == '-' || v[k] == '@'))
		v.insert(v.begin(), '\'');
	if (v.find_first_of(",\"") == std::string::npos) {
		o += v;
		return;
	}
	o += '"';
	for (char c : v) {
		if (c == '"')
			o += '"';
		o += c;
	}
	o += '"';
}

// ---- time ----------------------------------------------------------------------------------------------------------

i64 div_round_us(i64 ns) // nanoseconds to microseconds, half away from zero
{
	return ns >= 0 ? (ns + 500) / 1000 : -((-ns + 500) / 1000);
}

wide ceil_div(wide a, wide b) // b > 0
{
	return a >= 0 ? (a + b - 1) / b : -((-a) / b);
}

i64 days_from_civil(i64 y, unsigned m, unsigned d)
{
	y -= m <= 2;
	const i64 era = (y >= 0 ? y : y - 399) / 400;
	const unsigned yoe = static_cast<unsigned>(y - era * 400);
	const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + static_cast<i64>(doe) - 719468;
}

void civil_from_days(i64 z, i64 &y, unsigned &m, unsigned &d)
{
	z += 719468;
	const i64 era = (z >= 0 ? z : z - 146096) / 146097;
	const unsigned doe = static_cast<unsigned>(z - era * 146097);
	const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	y = static_cast<i64>(yoe) + era * 400;
	const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	const unsigned mp = (5 * doy + 2) / 153;
	d = doy - (153 * mp + 2) / 5 + 1;
	m = mp < 10 ? mp + 3 : mp - 9;
	y += m <= 2;
}

// "2026-12-24T09:15:02.123Z" (fraction optional, any length) to microseconds since 1970. False if it is not that.
bool parse_utc(const std::string &s, i64 &us)
{
	// exactly "YYYY-MM-DDTHH:MM:SS", then an optional fraction, then Z
	static const char shape[] = "dddd-dd-ddTdd:dd:dd";
	if (s.size() < 20)
		return false;
	for (size_t i = 0; i < 19; i++) {
		if (shape[i] == 'd' ? (s[i] < '0' || s[i] > '9') : s[i] != shape[i])
			return false;
	}
	auto num = [&](size_t at, size_t n) {
		unsigned v = 0;
		for (size_t i = 0; i < n; i++)
			v = v * 10 + static_cast<unsigned>(s[at + i] - '0');
		return v;
	};
	const unsigned Y = num(0, 4), M = num(5, 2), D = num(8, 2), h = num(11, 2), mi = num(14, 2), se = num(17, 2);
	if (M < 1 || M > 12 || D < 1 || D > 31 || h > 23 || mi > 59 || se > 60)
		return false;
	i64 frac = 0;
	size_t p = 19;
	if (s[p] == '.') {
		p++;
		int digits = 0;
		while (p < s.size() && s[p] >= '0' && s[p] <= '9') {
			if (digits < 6) {
				frac = frac * 10 + (s[p] - '0');
				digits++;
			}
			p++;
		}
		if (p == 20)
			return false;
		for (; digits < 6; digits++)
			frac *= 10;
	}
	if (p + 1 != s.size() || s[p] != 'Z')
		return false;
	us = ((days_from_civil(Y, M, D) * 86400 + h * 3600 + mi * 60 + se) * 1000000) + frac;
	return true;
}

void append_utc(std::string &o, i64 us)
{
	const i64 secs = us >= 0 ? us / 1000000 : -((-us + 999999) / 1000000);
	const i64 frac = us - secs * 1000000;
	const i64 days = secs >= 0 ? secs / 86400 : -((-secs + 86399) / 86400);
	const i64 rem = secs - days * 86400;
	i64 y;
	unsigned m, d;
	civil_from_days(days, y, m, d);
	append_u(o, static_cast<unsigned long long>(y), 4);
	o += '-';
	append_u(o, m, 2);
	o += '-';
	append_u(o, d, 2);
	o += 'T';
	append_u(o, static_cast<unsigned long long>(rem / 3600), 2);
	o += ':';
	append_u(o, static_cast<unsigned long long>(rem % 3600 / 60), 2);
	o += ':';
	append_u(o, static_cast<unsigned long long>(rem % 60), 2);
	o += '.';
	append_u(o, static_cast<unsigned long long>(frac), 6);
	o += 'Z';
}

// ---- model ---------------------------------------------------------------------------------------------------------

struct Ent {
	std::string uuid, name;
	bool scene = false;
};

struct OpenRow {
	uint64_t seq = 0;
	std::string uuid, name;
	bool is_scene = false, preview = false;
	i64 start_us = 0, end_us = 0;
	std::vector<std::string> scenes;
	bool scenes_more = false;
	i64 live_us = -1; // preview rows: when the entity first was in the program while the row was open
	bool already_live = false, swap = false, from_preview = false;
	std::string transition;
	uint32_t transition_ms = 0;
	bool streaming = false, recording = false;
};

struct Row {
	uint64_t seq = 0;
	i64 start_us = 0, end_us = 0, live_us = -1;
	uint32_t name = 0, uuid = 0, scene = 0, transition = 0, transition_ms = 0;
	bool is_scene = false, preview = false, already_live = false, swap = false, from_preview = false;
	bool streaming = false, recording = false;
};

struct Strings {
	std::vector<std::string> v;
	std::unordered_map<std::string, uint32_t> m;
	uint32_t get(const std::string &s)
	{
		auto it = m.find(s);
		if (it != m.end())
			return it->second;
		v.push_back(s);
		m.emplace(s, static_cast<uint32_t>(v.size() - 1));
		return static_cast<uint32_t>(v.size() - 1);
	}
};

struct FileInfo {
	std::string file;
	i64 start_us = 0; // picture 0
	uint32_t num = 30, den = 1;
	bool ended = false;
	uint64_t pictures = 0;
};

Look clean_look(const Look &in)
{
	Look l;
	l.scene_uuid = clean(in.scene_uuid, kMaxShort);
	l.scene_name = clean(in.scene_name, kMaxName);
	for (const std::string &u : in.visible) {
		if (l.visible.size() >= kMaxVisible)
			break;
		std::string c = clean(u, kMaxShort);
		if (std::find(l.visible.begin(), l.visible.end(), c) == l.visible.end())
			l.visible.push_back(std::move(c));
	}
	return l;
}

bool same_look(const Look &a, const Look &b)
{
	if (a.scene_uuid != b.scene_uuid || a.scene_name != b.scene_name || a.visible.size() != b.visible.size())
		return false;
	std::vector<std::string> x = a.visible, y = b.visible;
	std::sort(x.begin(), x.end());
	std::sort(y.begin(), y.end());
	return x == y;
}

void look_json(std::string &o, const Look &l)
{
	o += ",\"scene\":";
	json_string(o, l.scene_name);
	o += ",\"scene_uuid\":";
	json_string(o, l.scene_uuid);
	o += ",\"visible\":[";
	for (size_t i = 0; i < l.visible.size(); i++) {
		if (i)
			o += ',';
		json_string(o, l.visible[i]);
	}
	o += ']';
}

} // namespace

// ---- Recorder ------------------------------------------------------------------------------------------------------

struct Recorder::Impl {
	std::mutex mu;
	std::mutex finish_mu; // serialises finish() calls; mu is never held while the table is built

	uint64_t start_ns = 0, last_ns = 0;
	i64 base_utc_us = 0;
	bool have_utc = false;
	std::unordered_map<std::string, Item> items;
	bool finished = false;

	bool studio = false, streaming = false, recording = false;
	bool has_prog = false, has_prev = false, in_transition = false;
	Look prog, prev;
	std::string left_scene; // the scene that the last program change took out of the program
	i64 last_change_us = -1; // of the program, or the end of its transition, whichever came last
	i64 trans_start_us = 0;  // of the transition that runs (in_transition)
	i64 last_look_us = 0;    // the last time at which a row could begin or end

	std::vector<OpenRow> open;
	std::vector<OpenRow> pending; // preview rows that ended a moment ago and may still turn out to have gone live
	uint64_t next_seq = 0;
	std::vector<Row> rows;
	Strings strings;
	std::unordered_map<std::string, FileInfo> files;
	size_t dropped_rows = 0;

	std::string pending_lines;
	size_t dropped_lines = 0, dropped_total = 0;
	i64 dropped_first_us = 0;

	std::string csv;
	bool csv_ready = false;

	// -- time --
	i64 clock(uint64_t ns)
	{
		if (ns < last_ns)
			ns = last_ns;
		last_ns = ns;
		return div_round_us(static_cast<i64>(ns - start_ns));
	}
	i64 clock_free(uint64_t ns) const // a time that is only data (picture 0 of a file), it may be before the start
	{
		return div_round_us(static_cast<i64>(ns) - static_cast<i64>(start_ns));
	}

	// -- lines --
	void put(const std::string &line, bool force = false)
	{
		if (!force && pending_lines.size() + line.size() > kMaxPendingBytes) {
			if (dropped_lines == 0)
				dropped_first_us = div_round_us(static_cast<i64>(last_ns - start_ns));
			dropped_lines++;
			dropped_total++;
			return;
		}
		pending_lines += line;
	}
	static void head(std::string &o, i64 t_us, const char *event)
	{
		o += "{\"t_ms\":";
		append_ms(o, t_us, true);
		o += ",\"event\":\"";
		o += event;
		o += '"';
	}

	// -- entities --
	void entities(const Look &l, std::vector<Ent> &out) const
	{
		out.push_back({l.scene_uuid, l.scene_name, true});
		for (const std::string &u : l.visible) {
			if (u == l.scene_uuid)
				continue;
			auto it = items.find(u);
			if (it == items.end())
				continue;
			out.push_back({u, it->second.name, it->second.scene});
		}
	}

	OpenRow *find_open(const std::string &uuid, bool preview)
	{
		for (OpenRow &r : open)
			if (r.preview == preview && r.uuid == uuid)
				return &r;
		return nullptr;
	}

	void note_scene(OpenRow &r, const std::string &scene)
	{
		if (!r.scenes.empty() && r.scenes.back() == scene)
			return;
		if (r.scenes.size() >= kMaxRowScenes)
			r.scenes_more = true;
		else
			r.scenes.push_back(scene);
	}

	void finalize(OpenRow &r)
	{
		if (r.preview && r.end_us <= r.start_us)
			return; // one change that reached the program and the preview one after the other: nothing was selected
		if (rows.size() >= kMaxSegments) {
			dropped_rows++;
			return;
		}
		Row w;
		w.seq = r.seq;
		w.start_us = r.start_us;
		w.end_us = r.end_us;
		w.live_us = r.live_us;
		w.name = strings.get(r.name);
		w.uuid = strings.get(r.uuid);
		std::string sc;
		for (size_t i = 0; i < r.scenes.size(); i++) {
			if (i)
				sc += " | ";
			sc += r.scenes[i];
		}
		if (r.scenes_more)
			sc += " | ...";
		w.scene = strings.get(sc);
		w.transition = strings.get(r.transition);
		w.transition_ms = r.transition_ms;
		w.is_scene = r.is_scene;
		w.preview = r.preview;
		w.already_live = r.already_live;
		w.swap = r.swap;
		w.from_preview = r.from_preview;
		w.streaming = r.streaming;
		w.recording = r.recording;
		rows.push_back(w);
	}

	void expire_pending(i64 t_us, bool all)
	{
		size_t keep = 0;
		for (size_t i = 0; i < pending.size(); i++) {
			if (all || t_us - pending[i].end_us > kPairWindowUs)
				finalize(pending[i]);
			else if (keep++ != i)
				pending[keep - 1] = std::move(pending[i]);
		}
		pending.resize(keep);
	}

	// Brings the open rows in line with the program and the preview. `taken`: a scene was taken into the program (then new
	// program rows carry the transition).
	void reconcile(i64 t, bool taken, const std::string &transition, uint32_t transition_ms,
		       bool preview_changed = false)
	{
		last_look_us = t;
		expire_pending(t, false);
		std::vector<Ent> P, V;
		if (has_prog)
			entities(prog, P);
		auto in = [](const std::vector<Ent> &v, const std::string &u) {
			for (const Ent &e : v)
				if (e.uuid == u)
					return true;
			return false;
		};
		if (studio && has_prev) {
			entities(prev, V);
			// The scene that is on air is also in the preview: with "duplicate scene" the program is a copy, and the operator
			// prepares the next look in the same scene. What he shows there and what is not on air is selected; the rest is not.
			if (has_prog && prev.scene_uuid == prog.scene_uuid)
				V.erase(std::remove_if(V.begin(), V.end(), [&](const Ent &e) { return e.uuid == prev.scene_uuid || in(P, e.uuid); }),
					V.end());
		}

		// 1. a selection that is (now) in the program went live; also one that ended a moment ago
		for (OpenRow &r : open)
			if (r.preview && r.live_us < 0 && in(P, r.uuid))
				r.live_us = t;
		for (OpenRow &r : pending)
			if (r.live_us < 0 && in(P, r.uuid))
				r.live_us = t;

		// 2. new program rows: was the entity selected a moment ago?
		std::vector<OpenRow> fresh;
		for (const Ent &e : P) {
			if (find_open(e.uuid, false))
				continue;
			OpenRow r;
			r.seq = next_seq++;
			r.uuid = e.uuid;
			r.name = e.name;
			r.is_scene = e.scene;
			r.start_us = t;
			r.from_preview = find_open(e.uuid, true) != nullptr;
			for (const OpenRow &p : pending)
				if (p.uuid == e.uuid)
					r.from_preview = true;
			if (taken) {
				r.transition = transition;
				r.transition_ms = transition_ms;
			}
			r.streaming = streaming;
			r.recording = recording;
			fresh.push_back(std::move(r));
		}

		// 3. close what is no longer there
		std::vector<OpenRow> still;
		for (OpenRow &r : open) {
			const bool keep = r.preview ? in(V, r.uuid) : in(P, r.uuid);
			if (keep) {
				still.push_back(std::move(r));
				continue;
			}
			r.end_us = t;
			if (r.preview && r.end_us > r.start_us)
				pending.push_back(std::move(r));
			else
				finalize(r);
		}
		open = std::move(still);

		// 4. open the new ones
		for (OpenRow &r : fresh)
			open.push_back(std::move(r));
		const bool left_recent = !left_scene.empty() && (in_transition || (last_change_us >= 0 && t - last_change_us <= kSwapWindowUs));
		const bool swap_now = left_recent && has_prev && prev.scene_uuid == left_scene;
		for (const Ent &e : V) {
			if (OpenRow *have = find_open(e.uuid, true)) {
				if (preview_changed && !swap_now)
					have->swap = false; // the operator chose a look that still holds it
				continue;
			}
			OpenRow r;
			r.seq = next_seq++;
			r.uuid = e.uuid;
			r.name = e.name;
			r.is_scene = e.scene;
			r.preview = true;
			r.start_us = t;
			r.already_live = in(P, e.uuid);
			if (r.already_live)
				r.live_us = t;
			r.swap = swap_now;
			r.streaming = streaming;
			r.recording = recording;
			open.push_back(std::move(r));
		}

		// 5. the scenes that the rows were visible in
		for (OpenRow &r : open)
			note_scene(r, r.preview ? prev.scene_name : prog.scene_name);
	}

	std::string build_csv(std::vector<Row> &rs, const Strings &st, const std::unordered_map<std::string, FileInfo> &fs) const
	{
		std::sort(rs.begin(), rs.end(), [](const Row &a, const Row &b) {
			return a.start_us != b.start_us ? a.start_us < b.start_us : a.seq < b.seq;
		});
		std::string o = "\xEF\xBB\xBF"
				"kind,name,uuid,file,state,scene,start_ms,end_ms,start_utc,first_picture,last_picture,went_live,"
				"ms_to_live,already_live,selected_by,from_preview,transition,transition_ms,streaming,recording\r\n";
		o.reserve(o.size() + rs.size() * 200);
		auto yn = [&](bool b) { o += b ? "yes" : "no"; };
		for (const Row &r : rs) {
			const std::string &uuid = st.v[r.uuid];
			o += r.is_scene ? "scene," : "item,";
			csv_cell(o, st.v[r.name]);
			o += ',';
			csv_cell(o, uuid);
			o += ',';
			auto f = fs.find(uuid);
			if (f != fs.end())
				csv_cell(o, f->second.file);
			o += r.preview ? ",preview," : ",program,";
			csv_cell(o, st.v[r.scene]);
			o += ',';
			append_ms(o, r.start_us, false);
			o += ',';
			append_ms(o, r.end_us, false);
			o += ',';
			if (have_utc)
				append_utc(o, base_utc_us + r.start_us);
			o += ',';
			i64 first = 0, last = 0;
			const bool pic = f != fs.end() && picture_range(r.start_us, r.end_us, f->second, first, last);
			if (pic) {
				append_int(o, first);
				o += ',';
				append_int(o, last);
			} else {
				o += ',';
			}
			o += ',';
			if (r.preview) {
				yn(r.live_us >= 0);
				o += ',';
				if (r.live_us >= 0)
					append_ms(o, r.live_us - r.start_us, false);
				o += ',';
				yn(r.already_live);
				o += r.swap ? ",swap,,,," : ",operator,,,,";
			} else {
				o += ",,,,";
				yn(r.from_preview);
				o += ',';
				csv_cell(o, st.v[r.transition]);
				o += ',';
				if (!st.v[r.transition].empty() || r.transition_ms)
					append_int(o, r.transition_ms);
				o += ',';
			}
			yn(r.streaming);
			o += ',';
			yn(r.recording);
			o += "\r\n";
		}
		return o;
	}

	static bool picture_range(i64 s, i64 e, const FileInfo &f, i64 &first, i64 &last)
	{
		if (f.num == 0 || f.den == 0 || e <= s || e <= f.start_us)
			return false;
		const wide den6 = static_cast<wide>(f.den) * 1000000;
		first = s <= f.start_us ? 0 : static_cast<i64>(ceil_div(static_cast<wide>(s - f.start_us) * f.num, den6));
		last = static_cast<i64>(ceil_div(static_cast<wide>(e - f.start_us) * f.num, den6)) - 1;
		if (f.ended) {
			if (f.pictures == 0)
				return false;
			if (static_cast<unsigned long long>(last) >= f.pictures)
				last = static_cast<i64>(f.pictures) - 1;
		}
		return first <= last;
	}
};

Recorder::Recorder(Start start) : d_(new Impl)
{
	Impl &d = *d_;
	d.start_ns = d.last_ns = start.ns;
	d.have_utc = parse_utc(start.utc, d.base_utc_us);
	d.studio = start.studio_mode;
	d.streaming = start.streaming;
	d.recording = start.recording;
	std::string o;
	Impl::head(o, 0, "start");
	o += ",\"log_version\":1,\"utc\":";
	json_string(o, clean(start.utc, kMaxShort));
	o += ",\"plugin_version\":";
	json_string(o, clean(start.plugin_version, kMaxShort));
	o += ",\"obs_version\":";
	json_string(o, clean(start.obs_version, kMaxShort));
	o += ",\"collection\":";
	json_string(o, clean(start.collection, kMaxName));
	o += ",\"items\":[";
	for (const Item &it : start.items) {
		if (d.items.size() >= kMaxLogItems)
			break;
		Item c;
		c.uuid = clean(it.uuid, kMaxShort);
		c.name = clean(it.name, kMaxName);
		c.scene = it.scene;
		if (!d.items.emplace(c.uuid, c).second)
			continue;
		if (d.items.size() > 1)
			o += ',';
		o += "{\"uuid\":";
		json_string(o, c.uuid);
		o += ",\"name\":";
		json_string(o, c.name);
		o += ",\"scene\":";
		o += c.scene ? "true" : "false";
		o += '}';
	}
	o += "],\"studio_mode\":";
	o += d.studio ? "true" : "false";
	o += ",\"streaming\":";
	o += d.streaming ? "true" : "false";
	o += ",\"recording\":";
	o += d.recording ? "true" : "false";
	o += "}\n";
	d.put(o, true);
}

Recorder::~Recorder() = default;

void Recorder::program(uint64_t ns, const Look &in, const std::string &transition, uint32_t transition_ms)
{
	Impl &d = *d_;
	const Look look = clean_look(in);
	const std::string tr = clean(transition, kMaxShort);
	std::lock_guard<std::mutex> lk(d.mu);
	if (d.finished)
		return;
	if (d.has_prog && same_look(look, d.prog))
		return;
	const i64 t = d.clock(ns);
	const bool scene_changed = !d.has_prog || d.prog.scene_uuid != look.scene_uuid;
	// Studio Mode with "duplicate scene" can take the same scene again with other cameras in it: a transition like any other.
	const bool taken = scene_changed || !tr.empty();
	std::string o;
	Impl::head(o, t, "program");
	look_json(o, look);
	o += ",\"transition\":";
	json_string(o, tr);
	o += ",\"transition_ms\":";
	append_int(o, transition_ms);
	o += "}\n";
	d.put(o);
	if (taken) {
		d.left_scene = d.has_prog && scene_changed ? d.prog.scene_uuid : std::string();
		d.last_change_us = d.trans_start_us = t;
		d.in_transition = d.has_prog && transition_ms > 0;
	}
	d.prog = look;
	d.has_prog = true;
	d.reconcile(t, taken, tr, transition_ms);
}

void Recorder::transition_ended(uint64_t ns)
{
	Impl &d = *d_;
	std::lock_guard<std::mutex> lk(d.mu);
	if (d.finished || !d.in_transition)
		return;
	const i64 t = d.clock(ns);
	d.in_transition = false;
	d.last_change_us = t;
	// How long it really took: the length that OBS shows is not that of a quick transition, of a scene's own transition, of a
	// stinger or of the T-bar.
	for (OpenRow &r : d.open)
		if (!r.preview && r.start_us == d.trans_start_us)
			r.transition_ms = static_cast<uint32_t>(std::min<i64>((t - d.trans_start_us + 500) / 1000, UINT32_MAX));
	std::string o;
	Impl::head(o, t, "transition_end");
	o += "}\n";
	d.put(o);
}

void Recorder::preview(uint64_t ns, const Look &in)
{
	Impl &d = *d_;
	const Look look = clean_look(in);
	std::lock_guard<std::mutex> lk(d.mu);
	if (d.finished || !d.studio)
		return;
	if (d.has_prev && same_look(look, d.prev))
		return;
	const i64 t = d.clock(ns);
	std::string o;
	Impl::head(o, t, "preview");
	look_json(o, look);
	o += "}\n";
	d.put(o);
	d.prev = look;
	d.has_prev = true;
	d.reconcile(t, false, std::string(), 0, true);
}

void Recorder::studio_mode(uint64_t ns, bool on)
{
	Impl &d = *d_;
	std::lock_guard<std::mutex> lk(d.mu);
	if (d.finished || d.studio == on)
		return;
	const i64 t = d.clock(ns);
	std::string o;
	Impl::head(o, t, "studio_mode");
	o += ",\"on\":";
	o += on ? "true" : "false";
	o += "}\n";
	d.put(o);
	d.studio = on;
	d.has_prev = false;
	d.prev = Look();
	d.reconcile(t, false, std::string(), 0);
}

void Recorder::on_air(uint64_t ns, bool streaming, bool recording)
{
	Impl &d = *d_;
	std::lock_guard<std::mutex> lk(d.mu);
	if (d.finished || (d.streaming == streaming && d.recording == recording))
		return;
	const i64 t = d.clock(ns);
	std::string o;
	Impl::head(o, t, "on_air");
	o += ",\"streaming\":";
	o += streaming ? "true" : "false";
	o += ",\"recording\":";
	o += recording ? "true" : "false";
	o += "}\n";
	d.put(o);
	d.streaming = streaming;
	d.recording = recording;
}

void Recorder::program_file(uint64_t ns, const std::string &file)
{
	Impl &d = *d_;
	const std::string f = clean(file, kMaxName);
	std::lock_guard<std::mutex> lk(d.mu);
	if (d.finished)
		return;
	std::string o;
	Impl::head(o, d.clock(ns), "program_file");
	o += ",\"file\":";
	json_string(o, f);
	o += "}\n";
	d.put(o);
}

void Recorder::file_started(const File &in)
{
	Impl &d = *d_;
	const std::string uuid = clean(in.uuid, kMaxShort), file = clean(in.file, kMaxName);
	std::lock_guard<std::mutex> lk(d.mu);
	if (d.finished)
		return;
	const i64 t0 = d.clock_free(in.first_ns);
	const i64 logged = div_round_us(static_cast<i64>(d.last_ns - d.start_ns));
	std::string o;
	Impl::head(o, t0, "file_started");
	o += ",\"logged_ms\":";
	append_ms(o, logged, true);
	o += ",\"file\":";
	json_string(o, file);
	o += ",\"item\":";
	json_string(o, uuid);
	o += ",\"fps_num\":";
	append_int(o, in.fps_num);
	o += ",\"fps_den\":";
	append_int(o, in.fps_den);
	o += ",\"width\":";
	append_int(o, in.cx);
	o += ",\"height\":";
	append_int(o, in.cy);
	o += "}\n";
	d.put(o);
	if (d.files.size() < kMaxLogItems && !d.files.count(uuid)) {
		FileInfo f;
		f.file = file;
		f.start_us = t0;
		f.num = in.fps_num;
		f.den = in.fps_den;
		d.files.emplace(uuid, f);
	}
}

void Recorder::file_ended(uint64_t ns, const std::string &in_uuid, const std::string &in_reason, uint64_t pictures,
			  uint64_t lost)
{
	Impl &d = *d_;
	const std::string uuid = clean(in_uuid, kMaxShort), reason = clean(in_reason, kMaxShort);
	std::lock_guard<std::mutex> lk(d.mu);
	if (d.finished)
		return;
	std::string o;
	Impl::head(o, d.clock(ns), "file_ended");
	o += ",\"item\":";
	json_string(o, uuid);
	o += ",\"reason\":";
	json_string(o, reason);
	o += ",\"pictures\":";
	append_int(o, static_cast<i64>(pictures));
	o += ",\"lost\":";
	append_int(o, static_cast<i64>(lost));
	o += "}\n";
	d.put(o);
	auto it = d.files.find(uuid);
	if (it != d.files.end() && !it->second.ended) {
		it->second.ended = true;
		it->second.pictures = pictures;
	}
}

std::string Recorder::take_lines()
{
	Impl &d = *d_;
	std::lock_guard<std::mutex> lk(d.mu);
	std::string out;
	out.swap(d.pending_lines);
	if (d.dropped_lines) {
		std::string o;
		Impl::head(o, d.dropped_first_us, "dropped");
		o += ",\"lines\":";
		append_int(o, static_cast<i64>(d.dropped_lines));
		o += "}\n";
		d.pending_lines += o;
		d.dropped_lines = 0;
	}
	return out;
}

bool Recorder::has_lines() const
{
	std::lock_guard<std::mutex> lk(d_->mu);
	return !d_->pending_lines.empty();
}

std::string Recorder::finish(uint64_t ns)
{
	Impl &d = *d_;
	std::lock_guard<std::mutex> fl(d.finish_mu);
	std::vector<Row> rows;
	Strings strings;
	std::unordered_map<std::string, FileInfo> files;
	{
		std::lock_guard<std::mutex> lk(d.mu);
		if (d.csv_ready)
			return d.csv;
		// The rows end when the log stopped listening, also when a file ended (or was closed) later than that.
		const i64 until = std::max(d.clock_free(ns), d.last_look_us);
		const i64 t = d.clock(ns);
		for (OpenRow &r : d.open) {
			r.end_us = until;
			d.finalize(r);
		}
		d.open.clear();
		d.expire_pending(t, true);
		std::string o;
		Impl::head(o, t, "end");
		o += ",\"until_ms\":";
		append_ms(o, until, true);
		o += ",\"rows\":";
		append_int(o, static_cast<i64>(d.rows.size()));
		o += ",\"dropped_rows\":";
		append_int(o, static_cast<i64>(d.dropped_rows));
		o += ",\"dropped_lines\":";
		append_int(o, static_cast<i64>(d.dropped_total));
		o += "}\n";
		d.put(o, true);
		d.finished = true;
		rows.swap(d.rows);
		strings = std::move(d.strings);
		files = std::move(d.files);
	}
	std::string csv = d.build_csv(rows, strings, files);
	std::lock_guard<std::mutex> lk(d.mu);
	d.csv = csv;
	d.csv_ready = true;
	return csv;
}

} // namespace switchlog
} // namespace ntjc
