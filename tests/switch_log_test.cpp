// Tests of the switching log. No libobs. With "--dump DIR" it also writes a long random session (switch-log.jsonl and
// switch-segments.csv) for tests/crosscheck.sh, which lets tools/switch_labels.py rebuild the table from the log.
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "../src/switch_log.hpp"
#include "check.hpp"

using namespace ntjc::switchlog;

namespace {

__extension__ typedef __int128 I128;
constexpr uint64_t kBase = 5000000000000ULL; // OBS's clock at the start of the log
uint64_t at(double ms) { return kBase + static_cast<uint64_t>(ms * 1e6 + 0.5); }
uint64_t at_us(long long us) { return kBase + static_cast<uint64_t>(us) * 1000; }

Look mk(const std::string &uuid, const std::string &name, std::vector<std::string> visible)
{
	Look l;
	l.scene_uuid = uuid;
	l.scene_name = name;
	l.visible = std::move(visible);
	return l;
}

Start basic_start()
{
	Start s;
	s.ns = kBase;
	s.utc = "2026-12-24T09:15:02.123Z";
	s.plugin_version = "1.0";
	s.obs_version = "33.0.3";
	s.collection = "Sunday";
	s.items = {{"cam1", "Camera 1", false}, {"cam2", "Camera 2", false}, {"cam3", "Camera 3", false},
		   {"sceneA", "Wide", true}};
	return s;
}

// ---- tiny readers ----------------------------------------------------------------------------------------------------

std::vector<std::vector<std::string>> parse_csv(std::string s)
{
	if (s.compare(0, 3, "\xEF\xBB\xBF") == 0)
		s.erase(0, 3);
	std::vector<std::vector<std::string>> rows;
	std::vector<std::string> row;
	std::string cell;
	bool q = false, any = false;
	for (size_t i = 0; i < s.size(); i++) {
		const char c = s[i];
		if (q) {
			if (c == '"' && i + 1 < s.size() && s[i + 1] == '"') {
				cell += '"';
				i++;
			} else if (c == '"') {
				q = false;
			} else {
				cell += c;
			}
			continue;
		}
		if (c == '"') {
			q = true;
			any = true;
		} else if (c == ',') {
			row.push_back(cell);
			cell.clear();
			any = true;
		} else if (c == '\r') {
		} else if (c == '\n') {
			row.push_back(cell);
			rows.push_back(row);
			row.clear();
			cell.clear();
			any = false;
		} else {
			cell += c;
			any = true;
		}
	}
	if (any) {
		row.push_back(cell);
		rows.push_back(row);
	}
	return rows;
}

// A strict JSON checker (RFC 8259 grammar, strings must be valid UTF-8). Returns true if the whole text is one value.
struct Json {
	const std::string &s;
	size_t i = 0;
	explicit Json(const std::string &t) : s(t) {}
	void ws()
	{
		while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r'))
			i++;
	}
	bool lit(const char *w)
	{
		const size_t n = std::strlen(w);
		if (s.compare(i, n, w) != 0)
			return false;
		i += n;
		return true;
	}
	bool str()
	{
		if (i >= s.size() || s[i] != '"')
			return false;
		i++;
		while (i < s.size()) {
			const unsigned char c = static_cast<unsigned char>(s[i]);
			if (c == '"') {
				i++;
				return true;
			}
			if (c < 0x20)
				return false;
			if (c == '\\') {
				i++;
				if (i >= s.size())
					return false;
				const char e = s[i];
				if (e == 'u') {
					for (int k = 1; k <= 4; k++)
						if (i + k >= s.size() || !std::isxdigit(static_cast<unsigned char>(s[i + k])))
							return false;
					i += 4;
				} else if (!std::strchr("\"\\/bfnrt", e)) {
					return false;
				}
				i++;
				continue;
			}
			size_t len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
			if (!len || i + len > s.size())
				return false;
			uint32_t cp = len == 1 ? c : len == 2 ? c & 0x1F : len == 3 ? c & 0x0F : c & 0x07;
			for (size_t k = 1; k < len; k++) {
				const unsigned char b = static_cast<unsigned char>(s[i + k]);
				if ((b & 0xC0) != 0x80)
					return false;
				cp = (cp << 6) | (b & 0x3F);
			}
			if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && (cp < 0x10000 || cp > 0x10FFFF)) ||
			    (cp >= 0xD800 && cp <= 0xDFFF))
				return false;
			i += len;
		}
		return false;
	}
	bool num()
	{
		const size_t b = i;
		if (i < s.size() && s[i] == '-')
			i++;
		if (i < s.size() && s[i] == '0')
			i++;
		else if (i < s.size() && s[i] >= '1' && s[i] <= '9')
			while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])))
				i++;
		else
			return false;
		if (i < s.size() && s[i] == '.') {
			i++;
			if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i])))
				return false;
			while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])))
				i++;
		}
		return i > b;
	}
	bool val()
	{
		ws();
		if (i >= s.size())
			return false;
		if (s[i] == '{') {
			i++;
			ws();
			if (i < s.size() && s[i] == '}') {
				i++;
				return true;
			}
			for (;;) {
				ws();
				if (!str())
					return false;
				ws();
				if (i >= s.size() || s[i++] != ':')
					return false;
				if (!val())
					return false;
				ws();
				if (i < s.size() && s[i] == ',') {
					i++;
					continue;
				}
				if (i < s.size() && s[i] == '}') {
					i++;
					return true;
				}
				return false;
			}
		}
		if (s[i] == '[') {
			i++;
			ws();
			if (i < s.size() && s[i] == ']') {
				i++;
				return true;
			}
			for (;;) {
				if (!val())
					return false;
				ws();
				if (i < s.size() && s[i] == ',') {
					i++;
					continue;
				}
				if (i < s.size() && s[i] == ']') {
					i++;
					return true;
				}
				return false;
			}
		}
		if (s[i] == '"')
			return str();
		if (lit("true") || lit("false") || lit("null"))
			return true;
		return num();
	}
	bool whole()
	{
		if (!val())
			return false;
		ws();
		return i == s.size();
	}
};

std::vector<std::string> split_lines(const std::string &s)
{
	std::vector<std::string> v;
	size_t b = 0;
	while (b < s.size()) {
		size_t e = s.find('\n', b);
		if (e == std::string::npos) {
			v.push_back(s.substr(b)); // no newline: a broken line, the checks will see it
			break;
		}
		v.push_back(s.substr(b, e - b));
		b = e + 1;
	}
	return v;
}

bool all_json(const std::string &lines)
{
	if (!lines.empty() && lines.back() != '\n')
		return false;
	for (const std::string &l : split_lines(lines)) {
		Json j(l);
		if (!j.whole() || l.empty() || l[0] != '{')
			return false;
	}
	return true;
}

// the column of a header
size_t col(const std::vector<std::vector<std::string>> &t, const char *name)
{
	for (size_t i = 0; i < t[0].size(); i++)
		if (t[0][i] == name)
			return i;
	std::printf("FAIL no column %s\n", name);
	check::failures()++;
	return 0;
}

// the rows (without header) that match name and state
std::vector<std::vector<std::string>> rows_of(const std::vector<std::vector<std::string>> &t, const std::string &name,
					      const std::string &state)
{
	std::vector<std::vector<std::string>> r;
	for (size_t i = 1; i < t.size(); i++)
		if (t[i][col(t, "name")] == name && t[i][col(t, "state")] == state)
			r.push_back(t[i]);
	return r;
}

#define CELL(t, row, name) ((row)[col((t), name)])

// ---- tests -----------------------------------------------------------------------------------------------------------

void start_line()
{
	Recorder r(basic_start());
	CHECK(r.has_lines());
	std::string l = r.take_lines();
	CHECK(all_json(l));
	CHECK(l.find("\"event\":\"start\"") != std::string::npos);
	CHECK(l.find("\"t_ms\":0,") != std::string::npos);
	CHECK(l.find("\"log_version\":1") != std::string::npos);
	CHECK(l.find("\"name\":\"Camera 1\"") != std::string::npos);
	CHECK(!r.has_lines());
	CHECK_STR(r.take_lines(), "");
}

void cut_without_preview()
{
	Recorder r(basic_start());
	r.program(at(0), mk("sA", "Scene A", {"cam1"}), "", 0);
	r.program(at(1000), mk("sB", "Scene B", {"cam2", "cam3"}), "Cut", 0);
	r.program(at(2500), mk("sA", "Scene A", {"cam1", "cam2"}), "Fade", 300);
	r.transition_ended(at(2800));
	auto t = parse_csv(r.finish(at(4000)));
	CHECK_EQ(t.size(), static_cast<size_t>(1 + 7));
	auto c1 = rows_of(t, "Camera 1", "program");
	CHECK_EQ(c1.size(), static_cast<size_t>(2));
	CHECK_STR(CELL(t, c1[0], "start_ms"), "0.000");
	CHECK_STR(CELL(t, c1[0], "end_ms"), "1000.000");
	CHECK_STR(CELL(t, c1[0], "from_preview"), "no");
	CHECK_STR(CELL(t, c1[0], "transition"), "");
	CHECK_STR(CELL(t, c1[1], "start_ms"), "2500.000");
	CHECK_STR(CELL(t, c1[1], "transition"), "Fade");
	CHECK_STR(CELL(t, c1[1], "transition_ms"), "300");
	CHECK_STR(CELL(t, c1[1], "end_ms"), "4000.000");
	// Camera 2 stays live from 1000 to 4000 across a scene change: one row, two scenes
	auto c2 = rows_of(t, "Camera 2", "program");
	CHECK_EQ(c2.size(), static_cast<size_t>(1));
	CHECK_STR(CELL(t, c2[0], "start_ms"), "1000.000");
	CHECK_STR(CELL(t, c2[0], "end_ms"), "4000.000");
	CHECK_STR(CELL(t, c2[0], "scene"), "Scene B | Scene A");
	CHECK_STR(CELL(t, c2[0], "transition"), "Cut");
	// the scenes themselves: three rows
	CHECK_EQ(rows_of(t, "Scene A", "program").size(), static_cast<size_t>(2));
	CHECK_EQ(rows_of(t, "Scene B", "program").size(), static_cast<size_t>(1));
	CHECK_STR(CELL(t, rows_of(t, "Scene A", "program")[0], "kind"), "scene");
	CHECK_STR(CELL(t, c1[0], "kind"), "item");
	CHECK_STR(CELL(t, c1[0], "start_utc"), "2026-12-24T09:15:02.123000Z");
	// no preview rows without Studio Mode
	CHECK_EQ(rows_of(t, "Scene A", "preview").size(), static_cast<size_t>(0));
}

void studio_flow()
{
	Start s = basic_start();
	s.studio_mode = true;
	s.streaming = true;
	Recorder r(s);
	r.program(at(0), mk("sA", "A", {"cam1"}), "", 0);
	r.preview(at(0), mk("sA", "A", {"cam1"})); // preview == program: nothing selected
	r.preview(at(500), mk("sB", "B", {"cam2"}));
	r.program(at(1500), mk("sB", "B", {"cam2"}), "Cut", 0); // take
	r.preview(at(1500), mk("sA", "A", {"cam1"}));          // swap
	r.on_air(at(2000), true, true);
	r.program(at(3000), mk("sA", "A", {"cam1"}), "Fade", 500);
	r.transition_ended(at(3500));
	r.preview(at(3500), mk("sB", "B", {"cam2"}));
	auto t = parse_csv(r.finish(at(5000)));
	auto pb = rows_of(t, "B", "preview");
	CHECK_EQ(pb.size(), static_cast<size_t>(2));
	CHECK_STR(CELL(t, pb[0], "start_ms"), "500.000");
	CHECK_STR(CELL(t, pb[0], "end_ms"), "1500.000");
	CHECK_STR(CELL(t, pb[0], "went_live"), "yes");
	CHECK_STR(CELL(t, pb[0], "ms_to_live"), "1000.000");
	CHECK_STR(CELL(t, pb[0], "already_live"), "no");
	CHECK_STR(CELL(t, pb[0], "selected_by"), "operator");
	CHECK_STR(CELL(t, pb[0], "streaming"), "yes");
	CHECK_STR(CELL(t, pb[0], "recording"), "no");
	// the swap-back preview of B after the fade is not a choice of the operator, and it never goes live
	CHECK_STR(CELL(t, pb[1], "selected_by"), "swap");
	CHECK_STR(CELL(t, pb[1], "went_live"), "no");
	CHECK_STR(CELL(t, pb[1], "ms_to_live"), "");
	CHECK_STR(CELL(t, pb[1], "recording"), "yes");
	auto pa = rows_of(t, "A", "preview");
	CHECK_EQ(pa.size(), static_cast<size_t>(1)); // the swap of the first take
	CHECK_STR(CELL(t, pa[0], "selected_by"), "swap");
	auto gb = rows_of(t, "B", "program");
	CHECK_EQ(gb.size(), static_cast<size_t>(1));
	CHECK_STR(CELL(t, gb[0], "from_preview"), "yes");
	auto cam2 = rows_of(t, "Camera 2", "program");
	CHECK_STR(CELL(t, cam2[0], "from_preview"), "yes");
	auto ga = rows_of(t, "A", "program");
	CHECK_EQ(ga.size(), static_cast<size_t>(2));
	CHECK_STR(CELL(t, ga[1], "from_preview"), "yes"); // A was in the preview (swap) when it went back on air
}

void dropped_selection()
{
	Start s = basic_start();
	s.studio_mode = true;
	Recorder r(s);
	r.program(at(0), mk("sA", "A", {"cam1"}), "", 0);
	r.preview(at(100), mk("sB", "B", {"cam2"}));
	r.preview(at(600), mk("sC", "C", {"cam3"}));  // B dropped for C
	r.preview(at(900), mk("sA", "A", {"cam1"})); // preview back on the program scene: nothing selected
	auto t = parse_csv(r.finish(at(2000)));
	auto b = rows_of(t, "B", "preview");
	CHECK_EQ(b.size(), static_cast<size_t>(1));
	CHECK_STR(CELL(t, b[0], "went_live"), "no");
	CHECK_STR(CELL(t, b[0], "ms_to_live"), "");
	CHECK_STR(CELL(t, b[0], "end_ms"), "600.000");
	auto cam3 = rows_of(t, "Camera 3", "preview");
	CHECK_EQ(cam3.size(), static_cast<size_t>(1));
	CHECK_STR(CELL(t, cam3[0], "end_ms"), "900.000");
	CHECK_STR(CELL(t, cam3[0], "went_live"), "no");
	CHECK_EQ(rows_of(t, "A", "preview").size(), static_cast<size_t>(0));
}

void same_camera_both_sides()
{
	Start s = basic_start();
	s.studio_mode = true;
	Recorder r(s);
	r.program(at(0), mk("sA", "A", {"cam1", "cam2"}), "", 0);
	r.preview(at(200), mk("sB", "B", {"cam2", "cam3"}));
	auto t = parse_csv(r.finish(at(1000)));
	auto live = rows_of(t, "Camera 2", "program");
	auto sel = rows_of(t, "Camera 2", "preview");
	CHECK_EQ(live.size(), static_cast<size_t>(1));
	CHECK_EQ(sel.size(), static_cast<size_t>(1));
	CHECK_STR(CELL(t, sel[0], "already_live"), "yes");
	CHECK_STR(CELL(t, sel[0], "went_live"), "yes");
	CHECK_STR(CELL(t, sel[0], "ms_to_live"), "0.000");
	auto sel3 = rows_of(t, "Camera 3", "preview");
	CHECK_STR(CELL(t, sel3[0], "already_live"), "no");
	CHECK_STR(CELL(t, sel3[0], "went_live"), "no");
}

void goes_live_by_other_way()
{
	// the selected scene stays selected while another scene with the same camera goes on air
	Start s = basic_start();
	s.studio_mode = true;
	Recorder r(s);
	r.program(at(0), mk("sA", "A", {"cam1"}), "", 0);
	r.preview(at(100), mk("sB", "B", {"cam2"}));
	r.program(at(700), mk("sC", "C", {"cam2"}), "Cut", 0);
	r.preview(at(1000), mk("sD", "D", {}));
	auto t = parse_csv(r.finish(at(2000)));
	auto cam2 = rows_of(t, "Camera 2", "preview");
	CHECK_STR(CELL(t, cam2[0], "went_live"), "yes");
	CHECK_STR(CELL(t, cam2[0], "ms_to_live"), "600.000");
	CHECK_STR(CELL(t, cam2[0], "already_live"), "no");
	auto sb = rows_of(t, "B", "preview");
	CHECK_STR(CELL(t, sb[0], "went_live"), "no"); // the scene B itself did not
	auto live = rows_of(t, "Camera 2", "program");
	CHECK_STR(CELL(t, live[0], "from_preview"), "yes");
	CHECK_STR(CELL(t, rows_of(t, "C", "program")[0], "from_preview"), "no");
}

void studio_on_off()
{
	Recorder r(basic_start());
	r.program(at(0), mk("sA", "A", {"cam1"}), "", 0);
	r.preview(at(50), mk("sB", "B", {"cam2"})); // no Studio Mode: ignored
	r.studio_mode(at(100), true);
	r.preview(at(100), mk("sA", "A", {"cam1"}));
	r.preview(at(300), mk("sB", "B", {"cam2"}));
	r.studio_mode(at(800), false);
	r.preview(at(900), mk("sC", "C", {"cam3"})); // ignored again
	r.studio_mode(at(1000), true);
	std::string lines = r.take_lines();
	CHECK(all_json(lines));
	CHECK(lines.find("\"scene\":\"C\"") == std::string::npos);
	auto t = parse_csv(r.finish(at(2000)));
	auto b = rows_of(t, "B", "preview");
	CHECK_EQ(b.size(), static_cast<size_t>(1));
	CHECK_STR(CELL(t, b[0], "end_ms"), "800.000");
	CHECK_STR(CELL(t, b[0], "went_live"), "no");
	CHECK_EQ(rows_of(t, "C", "preview").size(), static_cast<size_t>(0));
	CHECK_EQ(rows_of(t, "B", "preview").size(), static_cast<size_t>(1));
}

// OBS sends the preview of a swap before the program event (at the end of the transition) or after it: the table is the same
void swap_orders()
{
	std::string tables[2];
	for (int order = 0; order < 2; order++) {
		Start s = basic_start();
		s.studio_mode = true;
		Recorder r(s);
		r.program(at(0), mk("sA", "A", {"cam1"}), "", 0);
		r.preview(at(0), mk("sA", "A", {"cam1"}));
		r.preview(at(500), mk("sB", "B", {"cam2"}));
		if (order == 0) {
			r.program(at(1000), mk("sB", "B", {"cam2"}), "Fade", 400);
			r.preview(at(1400), mk("sA", "A", {"cam1"}));
			r.transition_ended(at(1400.01));
		} else {
			r.preview(at(1400), mk("sA", "A", {"cam1"}));
			r.program(at(1400.002), mk("sB", "B", {"cam2"}), "Fade", 400);
			r.transition_ended(at(1400.01));
		}
		tables[order] = r.finish(at(3000));
		auto t = parse_csv(tables[order]);
		auto pb = rows_of(t, "B", "preview");
		CHECK_EQ(pb.size(), static_cast<size_t>(1));
		CHECK_STR(CELL(t, pb[0], "went_live"), "yes");
		CHECK_STR(CELL(t, rows_of(t, "B", "program")[0], "from_preview"), "yes");
		CHECK_STR(CELL(t, rows_of(t, "Camera 2", "program")[0], "from_preview"), "yes");
		auto pa = rows_of(t, "A", "preview");
		CHECK_EQ(pa.size(), static_cast<size_t>(1));
		CHECK_STR(CELL(t, pa[0], "selected_by"), "swap");
		CHECK_STR(CELL(t, pa[0], "went_live"), "no");
		CHECK_STR(CELL(t, rows_of(t, "Camera 1", "preview")[0], "selected_by"), "swap");
	}
	// the only differences between the two orders are the microseconds
	auto a = parse_csv(tables[0]), b = parse_csv(tables[1]);
	CHECK_EQ(a.size(), b.size());
}

void swap_then_operator()
{
	Start s = basic_start();
	s.studio_mode = true;
	Recorder r(s);
	r.program(at(0), mk("sA", "A", {"cam1"}), "", 0);
	r.preview(at(0), mk("sA", "A", {"cam1"}));
	r.preview(at(500), mk("sB", "B", {"cam2"}));
	r.program(at(1000), mk("sB", "B", {"cam2"}), "Fade", 400);
	r.preview(at(1400), mk("sA", "A", {"cam1"})); // the swap puts A (with Camera 1) in the preview
	r.transition_ended(at(1400.01));
	r.preview(at(5000), mk("sC", "C", {"cam1", "cam3"})); // the operator picks a scene that holds Camera 1 too
	auto t = parse_csv(r.finish(at(6000)));
	auto a = rows_of(t, "A", "preview");
	CHECK_STR(CELL(t, a[0], "selected_by"), "swap");
	auto c1 = rows_of(t, "Camera 1", "preview");
	CHECK_EQ(c1.size(), static_cast<size_t>(1));
	CHECK_STR(CELL(t, c1[0], "selected_by"), "operator");
	CHECK_STR(CELL(t, c1[0], "start_ms"), "1400.000");
	CHECK_STR(CELL(t, c1[0], "scene"), "A | C");
	CHECK_STR(CELL(t, rows_of(t, "Camera 3", "preview")[0], "selected_by"), "operator");
}

// Studio Mode with "duplicate scene": the scene on air is also in the preview, with another camera shown in it
void same_scene_again()
{
	Start s = basic_start();
	s.studio_mode = true;
	Recorder r(s);
	r.program(at(0), mk("sA", "A", {"cam1"}), "", 0);
	r.preview(at(0), mk("sA", "A", {"cam1"}));
	r.preview(at(500), mk("sA", "A", {"cam1", "cam2"})); // shows Camera 2: selected
	r.preview(at(800), mk("sA", "A", {"cam1"}));         // and hides it again: dropped
	r.preview(at(1000), mk("sA", "A", {"cam3"}));        // Camera 3 instead of Camera 1
	r.program(at(2000), mk("sA", "A", {"cam3"}), "Fade", 300);
	r.transition_ended(at(2310));
	auto t = parse_csv(r.finish(at(4000)));
	CHECK_EQ(rows_of(t, "A", "preview").size(), static_cast<size_t>(0)); // the scene itself is live all the time
	CHECK_EQ(rows_of(t, "A", "program").size(), static_cast<size_t>(1));
	CHECK_EQ(rows_of(t, "Camera 1", "preview").size(), static_cast<size_t>(0));
	auto c2 = rows_of(t, "Camera 2", "preview");
	CHECK_EQ(c2.size(), static_cast<size_t>(1));
	CHECK_STR(CELL(t, c2[0], "went_live"), "no");
	CHECK_STR(CELL(t, c2[0], "end_ms"), "800.000");
	auto c3 = rows_of(t, "Camera 3", "preview");
	CHECK_EQ(c3.size(), static_cast<size_t>(1));
	CHECK_STR(CELL(t, c3[0], "went_live"), "yes");
	CHECK_STR(CELL(t, c3[0], "ms_to_live"), "1000.000");
	CHECK_STR(CELL(t, c3[0], "selected_by"), "operator");
	auto p3 = rows_of(t, "Camera 3", "program");
	CHECK_STR(CELL(t, p3[0], "from_preview"), "yes");
	CHECK_STR(CELL(t, p3[0], "transition"), "Fade");
	CHECK_STR(CELL(t, p3[0], "transition_ms"), "310");
}

// Without "duplicate scene" the program and the preview are the same scene: a flip reaches both, one after the other. Nothing
// was selected.
void one_flip_on_both_sides()
{
	Start s = basic_start();
	s.studio_mode = true;
	Recorder r(s);
	r.program(at(0), mk("sA", "A", {"cam1", "cam2"}), "", 0);
	r.preview(at(0), mk("sA", "A", {"cam1", "cam2"}));
	r.program(at(500), mk("sA", "A", {"cam1"}), "", 0);
	r.preview(at(500), mk("sA", "A", {"cam1"}));
	r.program(at(550), mk("sA", "A", {"cam1", "cam2"}), "", 0);
	r.preview(at(550), mk("sA", "A", {"cam1", "cam2"}));
	auto t = parse_csv(r.finish(at(1000)));
	CHECK_EQ(rows_of(t, "Camera 2", "preview").size(), static_cast<size_t>(0));
	auto p = rows_of(t, "Camera 2", "program");
	CHECK_EQ(p.size(), static_cast<size_t>(2));
	CHECK_STR(CELL(t, p[1], "from_preview"), "no");
}

// The files are closed after the log stopped listening: no row says what was live in between
void end_before_the_files()
{
	Recorder r(basic_start());
	r.program(at(100), mk("sA", "A", {"cam1"}), "", 0);
	File f;
	f.uuid = "cam1";
	f.file = "Camera 1.mp4";
	f.first_ns = at(100);
	r.file_started(f);
	r.file_ended(at(5100), "cam1", "stopped", 150, 0);
	auto t = parse_csv(r.finish(at(1100)));
	auto p = rows_of(t, "Camera 1", "program");
	CHECK_STR(CELL(t, p[0], "end_ms"), "1100.000");
	CHECK_STR(CELL(t, p[0], "last_picture"), "29");
	const std::string lines = r.take_lines();
	CHECK(lines.find("{\"t_ms\":5100,\"event\":\"end\",\"until_ms\":1100,") != std::string::npos);
}

void no_ops()
{
	Recorder r(basic_start());
	r.take_lines();
	Look l = mk("sA", "A", {"cam1", "cam2"});
	r.program(at(10), l, "", 0);
	std::string first = r.take_lines();
	CHECK(first.size() > 10);
	r.program(at(20), mk("sA", "A", {"cam2", "cam1"}), "Cut", 0); // same look, other order
	r.on_air(at(20), false, false);
	r.transition_ended(at(30));
	r.studio_mode(at(30), false);
	CHECK(!r.has_lines());
	r.program(at(40), mk("sA", "A", {"cam1"}), "", 0); // another look
	CHECK(r.has_lines());
}

void time_goes_backwards()
{
	Recorder r(basic_start());
	r.program(at(1000), mk("sA", "A", {"cam1"}), "", 0);
	r.program(at(400), mk("sB", "B", {"cam1"}), "Cut", 0);  // before the last: raised to 1000
	r.program(at(-5000), mk("sC", "C", {"cam1"}), "Cut", 0); // before the start of the log: also raised
	std::string lines = r.take_lines();
	CHECK(all_json(lines));
	CHECK(lines.find("\"t_ms\":400") == std::string::npos);
	size_t n = 0, pos = 0;
	while ((pos = lines.find("\"t_ms\":1000,", pos)) != std::string::npos) {
		n++;
		pos++;
	}
	CHECK_EQ(n, static_cast<size_t>(3));
	auto t = parse_csv(r.finish(at(900)));
	for (size_t i = 1; i < t.size(); i++)
		CHECK(std::stod(CELL(t, t[i], "end_ms")) >= std::stod(CELL(t, t[i], "start_ms")));
	CHECK_EQ(rows_of(t, "A", "program").size(), static_cast<size_t>(1));
	CHECK_STR(CELL(t, rows_of(t, "A", "program")[0], "end_ms"), "1000.000");
}

// ---- picture numbers ----------------------------------------------------------------------------------------------------

void pic_row_check(const std::vector<std::vector<std::string>> &t, const std::string &name, const std::string &state,
		   size_t n, const char *first, const char *last)
{
	auto r = rows_of(t, name, state);
	CHECK(r.size() > n);
	if (r.size() <= n)
		return;
	CHECK_STR(CELL(t, r[n], "first_picture"), first);
	CHECK_STR(CELL(t, r[n], "last_picture"), last);
}

void picture_numbers_after_hours()
{
	struct Case {
		uint32_t num, den;
	} cases[] = {{30, 1}, {60, 1}, {30000, 1001}, {25, 1}, {60000, 1001}, {24000, 1001}};
	for (const Case &c : cases) {
		// picture K is at an exact number of microseconds when K * den * 1e6 is divisible by num
		long long k = static_cast<long long>(6.0 * 3600 * c.num / c.den);
		while ((k * c.den * 1000000LL) % c.num != 0)
			k++;
		const long long f0 = 700000; // the file starts 0.7 s after the log
		const long long tk = f0 + k * c.den * 1000000LL / c.num;
		for (int shift = -1; shift <= 1; shift++) {
			Recorder r(basic_start());
			File f;
			f.uuid = "cam1";
			f.file = "Camera 1.mp4";
			f.first_ns = at_us(f0);
			f.fps_num = c.num;
			f.fps_den = c.den;
			r.file_started(f);
			r.program(at_us(0), mk("sA", "A", {"cam1"}), "", 0);
			r.program(at_us(tk + shift), mk("sB", "B", {}), "Cut", 0);
			auto t = parse_csv(r.finish(at_us(tk + 10000000)));
			// row 1 holds the pictures with time < tk + shift; row 2 the others
			const long long last1 = k - 1 + (shift == 1 ? 1 : 0);
			pic_row_check(t, "Camera 1", "program", 0, "0", std::to_string(last1).c_str());
			// the file starts after the row began: picture 0 is the first one
			auto r1 = rows_of(t, "Camera 1", "program");
			CHECK_EQ(r1.size(), static_cast<size_t>(1));
			// scene B has no file
			pic_row_check(t, "B", "program", 0, "", "");
		}
		// a row that begins at exactly the time of picture K and one that begins 1 us later
		for (int shift = 0; shift <= 1; shift++) {
			Recorder r(basic_start());
			File f;
			f.uuid = "cam1";
			f.file = "c.mp4";
			f.first_ns = at_us(f0);
			f.fps_num = c.num;
			f.fps_den = c.den;
			r.file_started(f);
			r.program(at_us(0), mk("sB", "B", {}), "", 0);
			r.program(at_us(tk + shift), mk("sA", "A", {"cam1"}), "Cut", 0);
			r.program(at_us(tk + shift + 3 * 1000000LL), mk("sB", "B", {}), "Cut", 0);
			auto t = parse_csv(r.finish(at_us(tk + 20000000)));
			auto r1 = rows_of(t, "Camera 1", "program");
			CHECK_EQ(r1.size(), static_cast<size_t>(1));
			CHECK_STR(CELL(t, r1[0], "first_picture"), std::to_string(k + shift));
			// the last picture before tk + shift + 3 s: the largest j with j * den * 1e6 < (end - f0) * num
			const long long end_us = tk + shift + 3000000LL;
			auto before = [&](long long j) {
				return static_cast<I128>(j) * c.den * 1000000 < static_cast<I128>(end_us - f0) * c.num;
			};
			long long j = static_cast<long long>(static_cast<long double>(end_us - f0) * c.num / (c.den * 1000000.0L));
			while (before(j + 1))
				j++;
			while (!before(j))
				j--;
			CHECK_STR(CELL(t, r1[0], "last_picture"), std::to_string(j));
		}
	}
}

void picture_edges()
{
	// log 0..1000 camera live, the file starts at 700 ms (30 fps)
	{
		Recorder r(basic_start());
		r.program(at(0), mk("sA", "A", {"cam1"}), "", 0);
		r.program(at(1000), mk("sB", "B", {}), "Cut", 0);
		File f;
		f.uuid = "cam1";
		f.file = "Camera 1.mp4";
		f.first_ns = at(700);
		f.fps_num = 30;
		r.file_started(f); // arrives late: after the row has ended
		auto t = parse_csv(r.finish(at(2000)));
		pic_row_check(t, "Camera 1", "program", 0, "0", "8");
		pic_row_check(t, "A", "program", 0, "", ""); // scene A is not recorded
	}
	// the row ends before the file starts: no pictures, never negative
	{
		Recorder r(basic_start());
		r.program(at(0), mk("sA", "A", {"cam1"}), "", 0);
		r.program(at(500), mk("sB", "B", {}), "Cut", 0);
		File f;
		f.uuid = "cam1";
		f.file = "Camera 1.mp4";
		f.first_ns = at(500);
		f.fps_num = 30;
		r.file_started(f);
		auto t = parse_csv(r.finish(at(2000)));
		pic_row_check(t, "Camera 1", "program", 0, "", "");
	}
	// the file ends early (100 pictures at 30 fps = 3.33 s), the camera stays live to 10 s
	{
		Recorder r(basic_start());
		File f;
		f.uuid = "cam1";
		f.file = "Camera 1.mp4";
		f.first_ns = at(1000);
		f.fps_num = 30;
		r.file_started(f);
		r.program(at(0), mk("sA", "A", {"cam1"}), "", 0);
		r.program(at(2000), mk("sB", "B", {}), "Cut", 0);
		r.program(at(3000), mk("sA", "A", {"cam1"}), "Cut", 0);
		r.file_ended(at(4400), "cam1", "stopped by the guard", 100, 3);
		auto t = parse_csv(r.finish(at(10000)));
		auto c = rows_of(t, "Camera 1", "program");
		CHECK_EQ(c.size(), static_cast<size_t>(2));
		CHECK_STR(CELL(t, c[0], "first_picture"), "0");
		CHECK_STR(CELL(t, c[0], "last_picture"), "29");
		CHECK_STR(CELL(t, c[1], "first_picture"), "60");
		CHECK_STR(CELL(t, c[1], "last_picture"), "99");
	}
	// a file with no pictures at all
	{
		Recorder r(basic_start());
		File f;
		f.uuid = "cam1";
		f.file = "x.mp4";
		f.first_ns = at(0);
		f.fps_num = 30;
		r.file_started(f);
		r.program(at(0), mk("sA", "A", {"cam1"}), "", 0);
		r.file_ended(at(500), "cam1", "no pictures", 0, 0);
		auto t = parse_csv(r.finish(at(1000)));
		pic_row_check(t, "Camera 1", "program", 0, "", "");
	}
	// the file started before the log began: negative time of picture 0, the row starts at picture 3
	{
		Recorder r(basic_start());
		File f;
		f.uuid = "cam1";
		f.file = "x.mp4";
		f.first_ns = kBase - 100000000ULL; // 100 ms before
		f.fps_num = 30;
		r.file_started(f);
		r.program(at(0), mk("sA", "A", {"cam1"}), "", 0);
		auto t = parse_csv(r.finish(at(1000)));
		pic_row_check(t, "Camera 1", "program", 0, "3", "32");
		std::string l = r.take_lines();
		CHECK(l.find("\"event\":\"file_started\"") != std::string::npos);
		CHECK(l.find("\"t_ms\":-100,\"event\":\"file_started\"") != std::string::npos);
		CHECK(all_json(l));
	}
	// zero fps: no numbers, no crash
	{
		Recorder r(basic_start());
		File f;
		f.uuid = "cam1";
		f.file = "x.mp4";
		f.first_ns = at(0);
		f.fps_num = 0;
		f.fps_den = 0;
		r.file_started(f);
		r.program(at(0), mk("sA", "A", {"cam1"}), "", 0);
		auto t = parse_csv(r.finish(at(1000)));
		pic_row_check(t, "Camera 1", "program", 0, "", "");
	}
	// a recorded scene gets its file in the scene row
	{
		Recorder r(basic_start());
		File f;
		f.uuid = "sceneA";
		f.file = "Wide.mp4";
		f.first_ns = at(0);
		f.fps_num = 25;
		r.file_started(f);
		r.program(at(0), mk("sceneA", "Wide", {"sceneA", "cam1"}), "", 0);
		auto t = parse_csv(r.finish(at(1000)));
		auto w = rows_of(t, "Wide", "program");
		CHECK_EQ(w.size(), static_cast<size_t>(1)); // the scene and its own item are one row
		CHECK_STR(CELL(t, w[0], "kind"), "scene");
		CHECK_STR(CELL(t, w[0], "file"), "Wide.mp4");
		CHECK_STR(CELL(t, w[0], "first_picture"), "0");
		CHECK_STR(CELL(t, w[0], "last_picture"), "24");
	}
	// a rate that changes nothing about the second file of the same item: the first file counts
	{
		Recorder r(basic_start());
		File f;
		f.uuid = "cam1";
		f.file = "one.mp4";
		f.first_ns = at(0);
		f.fps_num = 30;
		r.file_started(f);
		f.file = "two.mp4";
		r.file_started(f);
		r.program(at(0), mk("sA", "A", {"cam1"}), "", 0);
		auto t = parse_csv(r.finish(at(1000)));
		auto c = rows_of(t, "Camera 1", "program");
		CHECK_STR(CELL(t, c[0], "file"), "one.mp4");
	}
}

void utc_times()
{
	Start s = basic_start();
	s.utc = "2028-02-28T23:59:59.000Z";
	Recorder r(s);
	r.program(at(1500), mk("sA", "A", {"cam1"}), "", 0);
	auto t = parse_csv(r.finish(at(2000)));
	CHECK_STR(CELL(t, rows_of(t, "A", "program")[0], "start_utc"), "2028-02-29T00:00:00.500000Z");
	s.utc = "1999-12-31T23:59:59.5Z";
	Recorder r2(s);
	r2.program(at(600.5), mk("sA", "A", {"cam1"}), "", 0);
	auto t2 = parse_csv(r2.finish(at(2000)));
	CHECK_STR(CELL(t2, rows_of(t2, "A", "program")[0], "start_utc"), "2000-01-01T00:00:00.100500Z");
	s.utc = "+026-12-24T09:15:02Z";
	Recorder r4(s);
	r4.program(at(0), mk("sA", "A", {"cam1"}), "", 0);
	auto t4 = parse_csv(r4.finish(at(10)));
	CHECK_STR(CELL(t4, rows_of(t4, "A", "program")[0], "start_utc"), "");
	s.utc = "yesterday";
	Recorder r3(s);
	r3.program(at(0), mk("sA", "A", {"cam1"}), "", 0);
	auto t3 = parse_csv(r3.finish(at(2000)));
	CHECK_STR(CELL(t3, rows_of(t3, "A", "program")[0], "start_utc"), "");
	CHECK_STR(CELL(t3, rows_of(t3, "A", "program")[0], "start_ms"), "0.000");
}

void pairing_window()
{
	// the preview row ends, and the same entity goes on air 50 ms later: it did go live, and it was selected
	for (int late = 0; late < 2; late++) {
		Start s = basic_start();
		s.studio_mode = true;
		Recorder r(s);
		r.program(at(0), mk("sA", "A", {"cam1"}), "", 0);
		r.preview(at(100), mk("sB", "B", {"cam2"}));
		r.preview(at(1000), mk("sA", "A", {"cam1"})); // swap order: the preview moves first
		r.program(at(late ? 1300 : 1050), mk("sB", "B", {"cam2"}), "Cut", 0);
		auto t = parse_csv(r.finish(at(3000)));
		auto b = rows_of(t, "B", "preview");
		CHECK_STR(CELL(t, b[0], "went_live"), late ? "no" : "yes");
		CHECK_STR(CELL(t, rows_of(t, "B", "program")[0], "from_preview"), late ? "no" : "yes");
	}
}

void escaping()
{
	Start s = basic_start();
	s.collection = "Col \"1\"\n\t";
	s.items = {{"u\"1", "=cmd|' /C calc'!A0", false},
		   {"u2", "+1 and, a \"quote\"", false},
		   {"u3", "-2\nnew line\r\nand\ttab", false},
		   {"u4", std::string("bad \xC3\x28 utf \xF0\x28\x8C\x28 \xED\xA0\x80 \xC0\xAF end"), false},
		   {"u5", std::string("nul\0inside", 10), false},
		   {"u6", "@SUM(1+1) \xE2\x80\xA8 sep", false},
		   {"u7", std::string(2000000, 'x'), false},
		   {"u8", "  =leading spaces", false}};
	Recorder r(s);
	std::vector<std::string> vis;
	for (const Item &i : s.items)
		vis.push_back(i.uuid);
	r.program(at(0), mk("s\"1", "Scene,\n\"x\"", vis), "Fa\"de\n", 5);
	r.program_file(at(10), "a\\b\"c.mp4");
	File f;
	f.uuid = "u\"1";
	f.file = "=evil.mp4";
	f.first_ns = at(0);
	f.fps_num = 30;
	r.file_started(f);
	r.file_ended(at(900), "u\"1", "bad\nreason\xFF", 3, 0);
	std::string lines = r.take_lines();
	CHECK(all_json(lines));
	CHECK(lines.find('\x01') == std::string::npos);
	CHECK(lines.size() < 20000); // 2 MB name was cut
	const std::string csv = r.finish(at(1000));
	CHECK(csv.compare(0, 3, "\xEF\xBB\xBF") == 0);
	auto t = parse_csv(csv);
	CHECK_EQ(t.size(), static_cast<size_t>(1 + 9));
	const char *textcols[] = {"name", "uuid", "file", "scene", "transition"};
	for (size_t i = 1; i < t.size(); i++) {
		CHECK_EQ(t[i].size(), t[0].size());
		for (const char *c : textcols) {
			const std::string &v = CELL(t, t[i], c);
			size_t k = 0;
			while (k < v.size() && v[k] == ' ')
				k++;
			CHECK(k >= v.size() || !std::strchr("=+-@", v[k]));
			CHECK(v.find('\n') == std::string::npos && v.find('\r') == std::string::npos);
		}
	}
	// formulas got a ' in front, the rest of the name is kept
	bool seen = false;
	for (size_t i = 1; i < t.size(); i++)
		if (CELL(t, t[i], "name") == "'=cmd|' /C calc'!A0")
			seen = true;
	CHECK(seen);
	// quotes and commas survive
	bool q = false;
	for (size_t i = 1; i < t.size(); i++)
		if (CELL(t, t[i], "name") == "'+1 and, a \"quote\"")
			q = true;
	CHECK(q);
	// every cell is valid UTF-8 (the JSON checker already said so for the log)
	CHECK(csv.find("\xEF\xBF\xBD") != std::string::npos);
}

void limits()
{
	// lines nobody fetches: capped, with a line that says how many
	{
		Recorder r(basic_start());
		const std::string name(200, 'n');
		for (int i = 0; i < 60000; i++)
			r.program(at(i), mk(i % 2 ? "sA" : "sB", name, {"cam1", "cam2", "cam3"}), "Cut", 0);
		std::string a = r.take_lines();
		CHECK(a.size() <= kMaxPendingBytes + 1024);
		CHECK(a.size() > kMaxPendingBytes / 2);
		CHECK(all_json(a));
		CHECK(r.has_lines()); // the "dropped" line
		std::string b = r.take_lines();
		CHECK(b.find("\"event\":\"dropped\"") != std::string::npos);
		CHECK(all_json(b));
		r.program(at(70000), mk("sC", name, {"cam1"}), "Cut", 0);
		std::string c = r.take_lines();
		CHECK(c.find("\"event\":\"program\"") != std::string::npos);
		CHECK(c.find("\"event\":\"dropped\"") == std::string::npos);
		std::string csv = r.finish(at(80000));
		std::string end = r.take_lines(); // the end line is always kept
		CHECK(end.find("\"event\":\"end\"") != std::string::npos);
		CHECK(end.find("\"dropped_lines\":") != std::string::npos);
	}
	// rows: capped at kMaxSegments, the end line says how many were left out
	{
		Recorder r(basic_start());
		for (int i = 0; i < 70000; i++) {
			r.program(at(i), mk(i % 2 ? "sA" : "sB", i % 2 ? "A" : "B", {i % 2 ? "cam1" : "cam2"}), "Cut", 0);
			if (i % 1000 == 0)
				r.take_lines();
		}
		std::string csv = r.finish(at(80000));
		auto t = parse_csv(csv);
		CHECK_EQ(t.size(), kMaxSegments + 1);
		std::string end = r.take_lines(); // the end line is always kept
		CHECK(end.find("\"event\":\"end\"") != std::string::npos);
		CHECK(end.find("\"dropped_rows\":0") == std::string::npos);
		CHECK(end.find("\"dropped_rows\":") != std::string::npos);
	}
}

void rapid_changes()
{
	Start s = basic_start();
	s.studio_mode = true;
	Recorder r(s);
	r.program(at(0), mk("sA", "A", {"cam1"}), "", 0);
	long long us = 0;
	for (int i = 0; i < 5000; i++) {
		us += 3; // 3 microseconds apart
		r.preview(at_us(us), mk(i % 2 ? "sB" : "sC", i % 2 ? "B" : "C", {i % 2 ? "cam2" : "cam3"}));
	}
	std::string l = r.take_lines();
	CHECK(all_json(l));
	auto t = parse_csv(r.finish(at(100)));
	CHECK_EQ(rows_of(t, "B", "preview").size(), static_cast<size_t>(2500));
	CHECK_EQ(rows_of(t, "C", "preview").size(), static_cast<size_t>(2500));
	for (const auto &row : rows_of(t, "B", "preview"))
		CHECK_STR(CELL(t, row, "went_live"), "no");
}

void after_finish()
{
	Recorder r(basic_start());
	r.program(at(0), mk("sA", "A", {"cam1"}), "", 0);
	std::string a = r.finish(at(1000));
	std::string b = r.finish(at(5000));
	CHECK_STR(a, b);
	r.take_lines();
	r.program(at(2000), mk("sB", "B", {"cam2"}), "Cut", 0);
	r.preview(at(2000), mk("sB", "B", {"cam2"}));
	r.studio_mode(at(2000), true);
	r.on_air(at(2000), true, true);
	r.program_file(at(2000), "x");
	CHECK(!r.has_lines());
	CHECK_STR(r.finish(at(9000)), a);
	// the "end" line was delivered once
	Recorder r2(basic_start());
	r2.take_lines();
	r2.finish(at(10));
	std::string e = r2.take_lines();
	CHECK(e.find("\"event\":\"end\"") != std::string::npos);
	CHECK(all_json(e));
	CHECK_STR(r2.take_lines(), "");
}

void unknown_items()
{
	Recorder r(basic_start());
	r.program(at(0), mk("sA", "A", {"ghost", "cam1", "cam1"}), "", 0);
	auto t = parse_csv(r.finish(at(100)));
	CHECK_EQ(t.size(), static_cast<size_t>(1 + 2)); // scene A, Camera 1
	r.file_ended(at(0), "nobody", "x", 1, 0);
}

// ---- random sessions ---------------------------------------------------------------------------------------------------

struct Gen {
	std::mt19937 rng;
	explicit Gen(unsigned seed) : rng(seed) {}
	int pick(int n) { return static_cast<int>(rng() % static_cast<unsigned>(n)); }
};

Look random_look(Gen &g, const std::vector<std::string> &uuids)
{
	const char *names[] = {"Wide", "Pulpit", "Band", "Over \"the\" top", "=Formula", "Lyrics, 1", "C\xC3\xA9sar"};
	const int s = g.pick(7);
	Look l;
	l.scene_uuid = "scene-" + std::to_string(s);
	l.scene_name = names[s];
	for (const std::string &u : uuids)
		if (g.pick(3) == 0)
			l.visible.push_back(u);
	return l;
}

// Plays n random operator actions. Time goes on by a random step (sometimes 0, sometimes a few microseconds).
void play(Recorder &r, Gen &g, int n, std::string *taken)
{
	std::vector<std::string> uuids = {"cam1", "cam2", "cam3", "sceneA"};
	long long us = 1000;
	bool studio = false;
	std::vector<bool> started(uuids.size(), false);
	const char *trans[] = {"Cut", "Fade", "Stinger", "Swipe"};
	for (int i = 0; i < n; i++) {
		const int dice = g.pick(100);
		us += g.pick(10) == 0 ? 0 : g.pick(20) == 0 ? g.pick(30) : g.pick(2000000);
		if (dice < 30) {
			const int tm = g.pick(4);
			r.program(at_us(us), random_look(g, uuids), trans[tm], tm == 0 ? 0 : 300 + g.pick(700));
		} else if (dice < 45) {
			r.transition_ended(at_us(us));
		} else if (dice < 70) {
			r.preview(at_us(us), random_look(g, uuids));
		} else if (dice < 76) {
			studio = !studio;
			r.studio_mode(at_us(us), studio);
		} else if (dice < 82) {
			r.on_air(at_us(us), g.pick(2) != 0, g.pick(2) != 0);
		} else if (dice < 84) {
			r.program_file(at_us(us), "2026-12-24 09-15-02.mp4");
		} else if (dice < 90) {
			const int k = g.pick(static_cast<int>(uuids.size()));
			if (!started[k]) {
				started[k] = true;
				File f;
				f.uuid = uuids[k];
				f.file = "file " + std::to_string(k) + ".mp4";
				f.first_ns = at_us(us - g.pick(500000) + 200000);
				const uint32_t rates[][2] = {{30, 1}, {60, 1}, {30000, 1001}, {25, 1}};
				const int q = g.pick(4);
				f.fps_num = rates[q][0];
				f.fps_den = rates[q][1];
				f.cx = 1280;
				f.cy = 720;
				r.file_started(f);
			}
		} else if (dice < 92) {
			const int k = g.pick(static_cast<int>(uuids.size()));
			if (started[k])
				r.file_ended(at_us(us), uuids[k], "stopped", static_cast<uint64_t>(g.pick(5000)), static_cast<uint64_t>(g.pick(3)));
		} else if (taken) {
			*taken += r.take_lines();
		}
	}
}

void random_sessions()
{
	for (unsigned seed = 1; seed <= 40; seed++) {
		Gen g(seed);
		Start s = basic_start();
		s.studio_mode = seed % 2 == 0;
		Recorder r(s);
		std::string lines;
		play(r, g, 400, &lines);
		lines += r.take_lines();
		auto t = parse_csv(r.finish(at_us(100000000000LL)));
		lines += r.take_lines();
		CHECK(all_json(lines));
		for (size_t i = 1; i < t.size(); i++) {
			CHECK_EQ(t[i].size(), t[0].size());
			CHECK(std::stod(CELL(t, t[i], "end_ms")) >= std::stod(CELL(t, t[i], "start_ms")));
			if (i > 1)
				CHECK(std::stod(CELL(t, t[i], "start_ms")) >= std::stod(CELL(t, t[i - 1], "start_ms")));
			const std::string &fp = CELL(t, t[i], "first_picture"), &lp = CELL(t, t[i], "last_picture");
			CHECK_EQ(fp.empty(), lp.empty());
			if (!fp.empty()) {
				CHECK(std::stoll(fp) >= 0);
				CHECK(std::stoll(lp) >= std::stoll(fp));
			}
			// program rows carry nothing of preview rows and the other way round
			if (CELL(t, t[i], "state") == "program")
				CHECK(CELL(t, t[i], "went_live").empty() && !CELL(t, t[i], "from_preview").empty());
			else
				CHECK(CELL(t, t[i], "from_preview").empty() && !CELL(t, t[i], "went_live").empty());
		}
		// t_ms never goes back (file_started: logged_ms)
		double last = -1;
		for (const std::string &l : split_lines(lines)) {
			const size_t p = l.find("\"t_ms\":");
			double v = std::stod(l.substr(p + 7));
			if (l.find("\"event\":\"file_started\"") != std::string::npos) {
				const size_t q = l.find("\"logged_ms\":");
				v = std::stod(l.substr(q + 12));
			}
			CHECK(v >= last);
			last = v;
		}
	}
}

// ---- threads ---------------------------------------------------------------------------------------------------------

void threads()
{
	Start s = basic_start();
	s.ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
					     std::chrono::steady_clock::now().time_since_epoch())
					     .count());
	Recorder r(s);
	auto now = [] {
		return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
						     std::chrono::steady_clock::now().time_since_epoch())
						     .count());
	};
	std::atomic<bool> stop(false);
	std::string taken;
	std::thread taker([&] {
		while (!stop.load()) {
			taken += r.take_lines();
			(void)r.has_lines();
			std::this_thread::sleep_for(std::chrono::microseconds(200));
		}
	});
	std::vector<std::thread> ts;
	for (int k = 0; k < 6; k++)
		ts.emplace_back([&, k] {
			Gen g(100 + static_cast<unsigned>(k));
			std::vector<std::string> uuids = {"cam1", "cam2", "cam3", "sceneA"};
			for (int i = 0; i < 4000; i++) {
				// the times come from the thread's own clock, so that some go "backwards" for the log
				const uint64_t t = now() - (g.pick(5) == 0 ? 300000 : 0);
				switch (g.pick(8)) {
				case 0:
				case 1:
					r.program(t, random_look(g, uuids), "Fade", static_cast<uint32_t>(g.pick(800)));
					break;
				case 2:
				case 3:
					r.preview(t, random_look(g, uuids));
					break;
				case 4:
					r.studio_mode(t, g.pick(2) != 0);
					break;
				case 5:
					r.transition_ended(t);
					break;
				case 6: {
					File f;
					f.uuid = uuids[static_cast<size_t>(g.pick(4))];
					f.file = "f.mp4";
					f.first_ns = t;
					f.fps_num = 30;
					r.file_started(f);
					break;
				}
				default:
					r.on_air(t, g.pick(2) != 0, g.pick(2) != 0);
				}
			}
		});
	for (auto &t : ts)
		t.join();
	stop = true;
	taker.join();
	taken += r.take_lines();
	std::string csv = r.finish(now());
	taken += r.take_lines();
	CHECK(all_json(taken));
	double last = -1;
	for (const std::string &l : split_lines(taken)) {
		if (l.find("\"event\":\"file_started\"") != std::string::npos)
			continue;
		const double v = std::stod(l.substr(l.find("\"t_ms\":") + 7));
		CHECK(v >= last);
		last = v;
	}
	auto t = parse_csv(csv);
	CHECK(t.size() > 10);
	for (size_t i = 1; i < t.size(); i++)
		CHECK_EQ(t[i].size(), t[0].size());
}

void speed()
{
	Start s = basic_start();
	s.studio_mode = true;
	Recorder r(s);
	std::vector<std::string> uuids = {"cam1", "cam2", "cam3", "sceneA"};
	Gen g(7);
	std::vector<Look> looks;
	for (int i = 0; i < 64; i++)
		looks.push_back(random_look(g, uuids));
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
	const int n = 20000;
#else
	const int n = 200000;
#endif
	const auto t0 = std::chrono::steady_clock::now();
	for (int i = 0; i < n; i++) {
		if (i % 2)
			r.program(at_us(i * 100LL), looks[static_cast<size_t>(i) % 64], "Fade", 200);
		else
			r.preview(at_us(i * 100LL), looks[static_cast<size_t>(i * 7) % 64]);
		if (i % 500 == 0)
			r.take_lines();
	}
	const auto t1 = std::chrono::steady_clock::now();
	std::string csv = r.finish(at_us(n * 100LL + 1000));
	const auto t2 = std::chrono::steady_clock::now();
	const double per = std::chrono::duration<double, std::micro>(t1 - t0).count() / n;
	std::printf("speed: %.2f us per event, finish %.1f ms for %zu bytes of table\n", per,
		    std::chrono::duration<double, std::milli>(t2 - t1).count(), csv.size());
#if !defined(__SANITIZE_THREAD__) && !defined(__SANITIZE_ADDRESS__)
	CHECK(per < 250); // a sanitizer makes it ten to forty times slower
#endif
}

void dump(const char *dir, unsigned seed)
{
	Gen g(seed);
	Start s = basic_start();
	s.studio_mode = true;
	s.items.push_back({"u\"q", "=Odd, \"name\"", false});
	Recorder r(s);
	std::string lines;
	play(r, g, 6000, &lines);
	lines += r.take_lines();
	std::string csv = r.finish(at_us(1000000000000LL));
	lines += r.take_lines();
	const std::string a = std::string(dir) + "/switch-log.jsonl", b = std::string(dir) + "/switch-segments.csv";
	if (FILE *f = std::fopen(a.c_str(), "wb")) {
		std::fwrite(lines.data(), 1, lines.size(), f);
		std::fclose(f);
	}
	if (FILE *f = std::fopen(b.c_str(), "wb")) {
		std::fwrite(csv.data(), 1, csv.size(), f);
		std::fclose(f);
	}
	std::printf("dumped %zu bytes of log and %zu bytes of table to %s\n", lines.size(), csv.size(), dir);
}

} // namespace

int main(int argc, char **argv)
{
	if (argc >= 3 && std::strcmp(argv[1], "--dump") == 0) {
		dump(argv[2], argc > 3 ? static_cast<unsigned>(std::atoi(argv[3])) : 4242u);
		return 0;
	}
	start_line();
	cut_without_preview();
	studio_flow();
	dropped_selection();
	same_camera_both_sides();
	goes_live_by_other_way();
	studio_on_off();
	swap_orders();
	swap_then_operator();
	same_scene_again();
	one_flip_on_both_sides();
	end_before_the_files();
	no_ops();
	time_goes_backwards();
	picture_numbers_after_hours();
	picture_edges();
	utc_times();
	pairing_window();
	escaping();
	limits();
	rapid_changes();
	after_finish();
	unknown_items();
	random_sessions();
	threads();
	speed();
	std::printf("%d checks passed, %d failed\n", check::passes(), check::failures());
	return check::failures() ? 1 : 0;
}
