// Unit tests of everything that needs no libobs.
#include <algorithm>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

#include <cmath>
#include <cstring>
#include <random>

#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../src/doctor/section.hpp"
#include "../src/doctor_section.hpp"
#include "../src/logic.hpp"
#include "../src/multiview_layout.hpp"
#include "../src/pacing.hpp"
#include "../src/safe_file.hpp"
#include "../src/scale_kernels.hpp"
#include "../src/sound_window.hpp"
#include "check.hpp"

using namespace ntjc;

static const Setting *find(const EncoderSpec &e, const char *key)
{
	for (const Setting &s : e.settings)
		if (s.key == key)
			return &s;
	return nullptr;
}

static void file_names()
{
	CHECK_STR(safe_file_stem("Camera 1"), "Camera 1");
	CHECK_STR(safe_file_stem("a/b\\c:d*e?f\"g<h>i|j"), "a_b_c_d_e_f_g_h_i_j");
	CHECK_STR(safe_file_stem("../../etc/passwd"), ".._.._etc_passwd");
	CHECK_STR(safe_file_stem("name. . "), "name");
	CHECK_STR(safe_file_stem("   "), "item");
	CHECK_STR(safe_file_stem(""), "item");
	CHECK_STR(safe_file_stem("..."), "item");
	CHECK_STR(safe_file_stem("tab\there\nnew"), "tab_here_new");
	// reserved names of Windows, in any case, with or without an extension
	CHECK_STR(safe_file_stem("CON"), "CON_");
	CHECK_STR(safe_file_stem("nul"), "nul_");
	CHECK_STR(safe_file_stem("Com1"), "Com1_");
	CHECK_STR(safe_file_stem("lpt9"), "lpt9_");
	CHECK_STR(safe_file_stem("aux.txt"), "aux.txt_");
	CHECK_STR(safe_file_stem("COM10"), "COM10");
	CHECK_STR(safe_file_stem("CONSOLE"), "CONSOLE");
	// long names are cut, not in the middle of a UTF-8 character
	std::string long_name(300, 'x');
	CHECK_EQ(safe_file_stem(long_name).size(), (size_t)100);
	std::string utf8;
	for (int i = 0; i < 80; i++)
		utf8 += "\xC3\xA9"; // two bytes each
	std::string cut = safe_file_stem(utf8);
	CHECK(cut.size() <= 100);
	CHECK(cut.size() % 2 == 0);
	CHECK_STR(safe_file_stem("Kamera \xC3\xA9"), "Kamera \xC3\xA9");
}

static void unique_names()
{
	auto u = unique_stems({"A", "B", "A", "a", "A (2)"});
	CHECK_EQ(u.size(), (size_t)5);
	CHECK_STR(u[0], "A");
	CHECK_STR(u[1], "B");
	CHECK_STR(u[2], "A (2)");
	CHECK_STR(u[3], "a (3)"); // same name for Windows
	CHECK_STR(u[4], "A (2) (2)");
	for (size_t i = 0; i < u.size(); i++)
		for (size_t j = i + 1; j < u.size(); j++)
			CHECK(u[i] != u[j]);
	CHECK(unique_stems({}).empty());
}

static void sizes()
{
	Size s = fit_size(1920, 1080, 720);
	CHECK(s.w == 1280 && s.h == 720);
	s = fit_size(1920, 1080, 0);
	CHECK(s.w == 1920 && s.h == 1080);
	s = fit_size(1280, 720, 1080); // never up
	CHECK(s.w == 1280 && s.h == 720);
	s = fit_size(1080, 1920, 720); // vertical: short side 1080 -> 720
	CHECK(s.w == 720 && s.h == 1280);
	s = fit_size(1921, 1081, 0); // odd sizes become even
	CHECK(s.w == 1920 && s.h == 1080);
	s = fit_size(3840, 2160, 1080);
	CHECK(s.w == 1920 && s.h == 1080);
	s = fit_size(3840, 800, 720); // very wide: the long side is limited too
	CHECK(s.w % 2 == 0 && s.h % 2 == 0 && s.w <= 1280 && s.h <= 720);
	CHECK(s.ok());
	CHECK_EQ(parse_limit("720"), 720u); // "Size of the source" is stored as 0 and must stay 0
	CHECK_EQ(parse_limit("1080"), 1080u);
	CHECK_EQ(parse_limit("0"), 0u);
	CHECK_EQ(parse_limit(""), 720u);
	CHECK_EQ(parse_limit("abc"), 720u);
	CHECK_EQ(parse_limit("720p"), 720u);
	CHECK_EQ(parse_limit("-5"), 720u);
	s = fit_size(480, 270, 720); // small stays small
	CHECK(s.w == 480 && s.h == 270);
	CHECK(!fit_size(0, 0, 720).ok());
	CHECK(!fit_size(32, 32, 720).ok());
	CHECK(!fit_size(100000, 100, 0).ok());
	for (uint32_t w = 64; w < 4100; w += 37) {
		Size t = fit_size(w, 700, 720);
		CHECK(!t.ok() || (t.w % 2 == 0 && t.h % 2 == 0 && t.w <= w + 1));
	}
}

// The limit is the SHORT side, whichever way the camera is held: an upright phone costs what a lying one costs and keeps its
// sharpness (404x720 was the size of a 16:9 box), and no shape ever has more pixels than 16:9 at the limit.
static void sizes_short_side()
{
	struct Case {
		uint32_t w, h, limit, out_w, out_h;
	} const cases[] = {
		{1920, 1080, 720, 1280, 720},  {1080, 1920, 720, 720, 1280},  // the pair: the same cost, the exact 3:2 reduction
		{1080, 1080, 720, 720, 720},   {1440, 1080, 720, 960, 720},   {1080, 1440, 720, 720, 960},  // square, 4:3 both ways
		{1280, 960, 720, 960, 720},    {2560, 1080, 720, 1280, 540},  {1080, 2560, 720, 540, 1280}, // 21:9 both ways: long side 1280
		{1280, 720, 720, 1280, 720},   {720, 1280, 720, 720, 1280},   {540, 960, 720, 540, 960},    // never up
		{1080, 1920, 1080, 1080, 1920}, {2160, 3840, 1080, 1080, 1920}, {3840, 2160, 1080, 1920, 1080},
		{1080, 1920, 0, 1080, 1920},   {1081, 1921, 0, 1080, 1920},
		{3840, 800, 720, 1280, 266},   {800, 3840, 720, 266, 1280},   // very long: the long side is the limit, the short one follows
	};
	for (const Case &c : cases) {
		const Size s = fit_size(c.w, c.h, c.limit);
		CHECK(s.w == c.out_w && s.h == c.out_h);
		if (!(s.w == c.out_w && s.h == c.out_h))
			std::printf("    %ux%u limit %u: got %ux%u, want %ux%u\n", c.w, c.h, c.limit, s.w, s.h, c.out_w, c.out_h);
		CHECK(fit_size_any(c.w, c.h, c.limit) == s);
	}
	// every shape between 3:1 and 1:3, both ways up: even, never larger than the source, short side at most 720, long side at
	// most 1280, so never more than 1280x720 pixels; the shape is kept to a pixel or two
	for (uint32_t w = 64; w <= 4096; w += 53)
		for (uint32_t h = 64; h <= 4096; h += 59) {
			if (w > 3 * h || h > 3 * w)
				continue;
			const Size s = fit_size(w, h, 720);
			CHECK(s.ok());
			CHECK(s.w % 2 == 0 && s.h % 2 == 0 && s.w <= w && s.h <= h);
			CHECK(std::min(s.w, s.h) <= 720 && std::max(s.w, s.h) <= 1280);
			CHECK((uint64_t)s.w * s.h <= 1280ull * 720);
			CHECK(std::fabs((double)s.w / s.h - (double)w / h) <= 2.0 / std::min(s.w, s.h) * ((double)w / h + 1));
		}
	// the tap takes every picture: no gate on the size, and never zero
	CHECK(fit_size_any(100000, 100, 720).w <= 1280 && fit_size_any(100000, 100, 720).h >= 2);
	CHECK(fit_size_any(1, 1, 720) == (Size{2, 2}));
	CHECK(fit_size_any(16, 9, 720) == (Size{16, 8}));
	CHECK(!fit_size(100000, 100, 720).ok() && !fit_size(16, 9, 720).ok());

	// The picture inside its own file: no bar of 2 pixels from the rounding (these three had one)
	const Size odd[] = {{1366, 768}, {1920, 1088}, {2340, 1080}};
	for (const Size &c : odd)
		CHECK(fit_inside(c.w, c.h, fit_size(c.w, c.h, 720)) == fit_size(c.w, c.h, 720));
	int bars = 0;
	for (uint32_t w = 64; w <= 4096; w += 7)
		for (uint32_t h = 64; h <= 2400; h += 5) {
			const Size file = fit_size_any(w, h, 720);
			if (file.w >= 64 && file.h >= 64) // (a strip of a few pixels is cut to an even size that has another shape)
				bars += !(fit_inside(w, h, file) == file);
		}
	CHECK_EQ(bars, 0);
	// another shape than the file still gets its bars, and nothing is ever bigger than the file
	CHECK(fit_inside(1080, 1920, Size{1280, 720}) == (Size{404, 720}));
	CHECK(fit_inside(1920, 1080, Size{720, 1280}) == (Size{720, 404}));
	CHECK(fit_inside(960, 720, Size{1280, 720}) == (Size{960, 720}));
	CHECK(fit_inside(1280, 714, Size{1280, 720}) == (Size{1280, 714}));
	CHECK(fit_inside(0, 0, Size{1280, 720}) == (Size{1280, 720}));
}

static void rates()
{
	Rate r = record_rate(60, 1, 30);
	CHECK(r.num == 60 && r.den == 2 && r.divisor == 2);
	r = record_rate(60, 1, 60);
	CHECK(r.num == 60 && r.den == 1 && r.divisor == 1);
	r = record_rate(30, 1, 60); // never faster than OBS
	CHECK(r.num == 30 && r.den == 1 && r.divisor == 1);
	r = record_rate(60000, 1001, 30);
	CHECK(r.divisor == 2 && r.num == 60000 && r.den == 2002);
	r = record_rate(24, 1, 30);
	CHECK(r.divisor == 1);
	r = record_rate(0, 0, 30);
	CHECK(r.num == 30 && r.den == 1);
}

static void encoders()
{
	EncoderSpec x = software_spec(Quality::Normal);
	CHECK_STR(x.id, "obs_x264");
	CHECK(!x.texture);
	CHECK(find(x, "preset") && find(x, "preset")->s == "ultrafast");
	CHECK(find(x, "rate_control") && find(x, "rate_control")->s == "CRF");
	CHECK(find(x, "crf") && find(x, "crf")->i == 20);
	CHECK(find(x, "bf") && find(x, "bf")->i == 0);
	CHECK(find(x, "keyint_sec") && find(x, "keyint_sec")->i == 2);
	// a constant quantizer: x264 skips its look-ahead on a half-size copy of the picture
	CHECK(find(x, "x264opts") && find(x, "x264opts")->s == "threads=1 qp=21");
	CHECK(find(software_spec(Quality::Small), "x264opts")->s == "threads=1 qp=25");
	CHECK(find(software_spec(Quality::High), "x264opts")->s == "threads=1 qp=18");
	CHECK(find(software_spec(Quality::Small), "crf")->i > find(x, "crf")->i);
	CHECK(find(software_spec(Quality::High), "crf")->i < find(x, "crf")->i);

	auto ids = hardware_ids(Codec::H264, false);
	CHECK_EQ(ids.size(), (size_t)3);
	CHECK_STR(ids[0], "obs_qsv11_v2"); // Quick Sync first
	CHECK_STR(ids[1], "obs_nvenc_h264_tex");
	CHECK_STR(ids[2], "h264_texture_amf");
	ids = hardware_ids(Codec::H264, true);
	CHECK_STR(ids[0], "obs_qsv11_soft_v2");
	CHECK_STR(ids[1], "h264_fallback_amf");
	CHECK_EQ(ids.size(), (size_t)2);
	CHECK_STR(hardware_ids(Codec::HEVC, false)[1], "obs_nvenc_hevc_tex");
	CHECK_STR(hardware_ids(Codec::HEVC, true)[0], "h265_fallback_amf");
	// These three crash OBS when the encoder is fed from an own video_t (they ask for a mix that does not exist).
	for (Codec codec : {Codec::H264, Codec::HEVC})
		for (const std::string &id : hardware_ids(codec, true))
			CHECK(id != "obs_nvenc_h264_soft" && id != "obs_nvenc_hevc_soft" && id != "obs_qsv11_hevc_soft");

	// NVENC: cheap, no look-ahead, no adaptive quantization, one pass
	EncoderSpec n = hardware_spec("obs_nvenc_h264_tex", Quality::Normal);
	CHECK(n.texture);
	CHECK(find(n, "preset")->s == "p1");
	CHECK(find(n, "multipass")->s == "disabled");
	CHECK(!find(n, "lookahead")->b);
	CHECK(!find(n, "adaptive_quantization")->b);
	CHECK(find(n, "rate_control")->s == "cqp");
	CHECK(find(n, "cqp")->i == 24);
	CHECK(find(n, "profile")->s == "high");
	CHECK(find(n, "bf")->i == 0 && find(n, "keyint_sec")->i == 2);
	CHECK(find(hardware_spec("obs_nvenc_hevc_tex", Quality::Normal), "profile")->s == "main");
	EncoderSpec a = hardware_spec("h264_texture_amf", Quality::High);
	CHECK(a.texture && find(a, "rate_control")->s == "CQP" && find(a, "cqp")->i == 20 && find(a, "preset")->s == "speed");
	CHECK(!hardware_spec("h264_fallback_amf", Quality::High).texture);
	EncoderSpec q = hardware_spec("obs_qsv11_soft_v2", Quality::Small);
	CHECK(find(q, "latency")->s == "ultra-low");
	CHECK(!q.texture && find(q, "rate_control")->s == "ICQ" && find(q, "icq_quality")->i == 26 && find(q, "target_usage")->s == "TU7");
	CHECK(find(q, "bframes")->i == 0 && find(q, "keyint_sec")->i == 2);
	CHECK(hardware_spec("obs_qsv11_v2", Quality::Small).texture);
	CHECK(hardware_spec("something_else", Quality::Normal).id.empty());
	CHECK(codec_from("hevc") == Codec::HEVC && codec_from("h264") == Codec::H264 && codec_from("x") == Codec::H264);
	CHECK(quality_from("small") == Quality::Small && quality_from("") == Quality::Normal);

	// the choice, with a fake registry
	auto none = [](const std::string &) { return false; };
	auto only = [](std::vector<std::string> ids) {
		return [ids](const std::string &id) { return std::find(ids.begin(), ids.end(), id) != ids.end(); };
	};
	Chain c = encoder_chain(Codec::H264, Quality::Normal, false, true, none);
	CHECK(c.specs.size() == 1 && c.specs[0].id == "obs_x264");
	c = encoder_chain(Codec::H264, Quality::Normal, false, true,
			  only({"obs_x264", "h264_fallback_amf", "obs_nvenc_h264_soft", "obs_qsv11_soft_v2", "obs_qsv11_v2"}));
	CHECK(c.specs.size() == 3); // Quick Sync, AMF, x264: each next one is the fallback of the one before
	CHECK(c.specs[0].id == "obs_qsv11_soft_v2" && c.specs[1].id == "h264_fallback_amf" && c.specs[2].id == "obs_x264");
	c = encoder_chain(Codec::H264, Quality::Normal, false, false, only({"obs_nvenc_h264_tex", "obs_nvenc_h264_soft"}));
	CHECK(c.specs.size() == 2 && c.specs[0].id == "obs_nvenc_h264_tex" && c.specs[0].texture && c.specs[1].id == "obs_x264");
	c = encoder_chain(Codec::H264, Quality::Normal, true, true, only({"obs_qsv11_soft_v2"}));
	CHECK(c.specs.size() == 1 && c.specs[0].id == "obs_x264"); // software only
	c = encoder_chain(Codec::HEVC, Quality::Normal, false, true, only({"h265_fallback_amf"}));
	// H.265 is followed by the whole H.264 chain: an H.265 encoder that does not start still gives a file
	CHECK(c.specs.size() == 2 && c.specs[0].id == "h265_fallback_amf" && c.specs[1].id == "obs_x264" && c.note.empty());
	c = encoder_chain(Codec::HEVC, Quality::Normal, false, true, only({"obs_nvenc_hevc_soft", "obs_qsv11_hevc_soft"}));
	CHECK(c.specs.size() == 1 && c.specs[0].id == "obs_x264" && !c.note.empty()); // never the ids that crash
	CHECK(c.note.find("processor (x264)") != std::string::npos); // says who encodes
	c = encoder_chain(Codec::HEVC, Quality::Normal, false, true, none);
	CHECK(c.specs.size() == 1 && c.specs[0].id == "obs_x264" && !c.note.empty());
	// an Intel PC that asks for H.265 and has only Quick Sync H.264: Quick Sync, then x264, and the note says it is H.264
	c = encoder_chain(Codec::HEVC, Quality::Normal, false, true, only({"obs_qsv11_soft_v2"}));
	CHECK(c.specs.size() == 2 && c.specs[0].id == "obs_qsv11_soft_v2" && c.specs[1].id == "obs_x264");
	CHECK(c.note.find("recording H.264 with a hardware encoder") != std::string::npos && c.note.find("processor") == std::string::npos);
	// H.265 on a card that has it, and Quick Sync behind it
	c = encoder_chain(Codec::HEVC, Quality::Normal, false, true, only({"h265_fallback_amf", "obs_qsv11_soft_v2"}));
	CHECK(c.specs.size() == 3 && c.specs[0].id == "h265_fallback_amf" && c.specs[1].id == "obs_qsv11_soft_v2" && c.specs[2].id == "obs_x264");
	c = encoder_chain(Codec::HEVC, Quality::Normal, true, true, only({"h265_fallback_amf", "obs_qsv11_soft_v2"}));
	CHECK(c.specs.size() == 1 && c.specs[0].id == "obs_x264" && !c.note.empty()); // software only
}

static void disk()
{
	const uint64_t gb = 1024ULL * 1024 * 1024;
	CHECK(disk_state(10 * gb) == DiskState::Ok);
	CHECK(disk_state(4 * gb) == DiskState::Ok);
	CHECK(disk_state(3 * gb) == DiskState::Low);
	CHECK(disk_state(2 * gb) == DiskState::Low);
	CHECK(disk_state(2 * gb - 1) == DiskState::Stop);
	CHECK(disk_state(0) == DiskState::Stop);
}

static void texts()
{
	CHECK_STR(format_bytes(0), "0 KB");
	CHECK_STR(format_bytes(2048), "2 KB");
	CHECK_STR(format_bytes(5 * 1024 * 1024 + 200000), "5.2 MB");
	CHECK_STR(format_bytes(3ULL * 1024 * 1024 * 1024), "3.00 GB");
	CHECK_STR(state_text(ItemState::Waiting, 0, ""), "waiting for a picture");
	CHECK_STR(state_text(ItemState::Recording, 1048576, ""), "recording, 1.0 MB");
	CHECK_STR(state_text(ItemState::Ended, 1048576, "the source was deleted"), "ended, 1.0 MB: the source was deleted");
	CHECK_STR(state_text(ItemState::Failed, 0, "no encoder"), "failed: no encoder");
	CHECK_STR(state_text(ItemState::Failed, 0, ""), "failed");
}

static void folders()
{
	CHECK_STR(recording_dir("Simple", "/s", "/a"), "/s");
	CHECK_STR(recording_dir("Advanced", "/s", "/a"), "/a");
	CHECK_STR(recording_dir("", "/s", "/a"), "/s");
	CHECK_STR(session_folder_name(2026, 12, 4, 9, 5, 7), "2026-12-04 09.05.07");
	CHECK_STR(join_path("/x", "f.mp4"), "/x/f.mp4");
	CHECK_STR(join_path("/x/", "f.mp4"), "/x/f.mp4");
	CHECK_STR(join_path("C:\\Videos\\", "f.mp4"), "C:\\Videos\\f.mp4");
	CHECK_STR(join_path("", "f.mp4"), "f.mp4");
}

static void guard()
{
	using A = Guard::Action;
	using L = Guard::Load;
	{
		Guard g; // lagging, an item can be halved: first half rate, then the last item ends
		CHECK(g.update(L::Bad, true) == A::None);
		CHECK(g.update(L::Bad, true) == A::Half);
		CHECK(g.half());
		for (int i = 0; i < 4; i++)
			CHECK(g.update(L::Bad, true) == A::None);
		CHECK(g.update(L::Bad, true) == A::End);
		for (int i = 0; i < 4; i++)
			CHECK(g.update(L::Bad, true) == A::None);
		CHECK(g.update(L::Bad, true) == A::End); // and the next one 5 s later
	}
	{
		Guard g; // a short lag does nothing
		CHECK(g.update(L::Bad, true) == A::None);
		CHECK(g.update(L::Ok, true) == A::None);
		CHECK(g.update(L::Bad, true) == A::None);
		CHECK(g.update(L::Ok, true) == A::None);
		CHECK(!g.half());
	}
	{
		Guard g; // nothing to halve (canvas items only): the last item ends sooner
		CHECK(g.update(L::Bad, false) == A::None);
		CHECK(g.update(L::Bad, false) == A::None);
		CHECK(g.update(L::Bad, false) == A::End);
	}
	{
		Guard g; // the thresholds: 3 frames in a second, more on a PC that lags a little on its own
		CHECK(g.classify(3, 0) == L::Bad && g.classify(1, 2) == L::Bad && g.classify(2, 0) == L::Ok);
		CHECK(g.classify(4, 0, 1.0) == L::Ok); // OBS lagged 1 frame per second before the recording: 3 + 2 needed
		CHECK(g.classify(5, 0, 1.0) == L::Bad);
		CHECK(g.classify(12, 0, 0, 60) == L::Heavy); // 20 percent of 60 frames
		CHECK(g.classify(11, 0, 0, 60) == L::Bad);
		CHECK(g.classify(6, 0, 0, 30) == L::Heavy);
	}
	{
		Guard::Params p; // thresholds can be changed
		p.seconds_to_half = 1;
		p.seconds_to_end = 2;
		p.seconds_to_full = 3;
		p.frames_per_second_bad = 10;
		Guard g(p);
		CHECK(g.classify(4, 5) == L::Ok);
		CHECK(g.classify(4, 6) == L::Bad);
		CHECK(g.update(L::Bad, true) == A::Half);
		CHECK(g.update(L::Bad, true) == A::None);
		CHECK(g.update(L::Bad, true) == A::End);
		CHECK(g.update(L::Ok, true) == A::None);
		CHECK(g.update(L::Ok, true) == A::None);
		CHECK(g.update(L::Ok, true) == A::Full);
	}
	{
		Guard g; // full rate again after 30 good seconds
		g.update(L::Bad, true);
		CHECK(g.update(L::Bad, true) == A::Half);
		for (int i = 0; i < 29; i++)
			CHECK(g.update(L::Ok, true) == A::None);
		CHECK(g.update(L::Ok, true) == A::Full);
		CHECK(!g.half());
	}
	{
		Guard g; // one good second does not wipe out four bad ones: the file still ends
		g.update(L::Bad, true);
		g.update(L::Bad, true); // half
		int ends = 0;
		for (int round = 0; round < 3; round++) {
			for (int i = 0; i < 4; i++)
				ends += g.update(L::Bad, true) == A::End;
			ends += g.update(L::Ok, true) == A::End;
		}
		CHECK(ends >= 1);
	}
	{
		Guard g; // a heavy second goes to half rate at once; a single heavy second never ends a file
		CHECK(g.update(L::Heavy, true) == A::Half);
		CHECK(g.update(L::Heavy, true) == A::None);
		CHECK(g.update(L::Heavy, true) == A::End); // two heavy seconds in a row at half rate
		CHECK(g.update(L::Heavy, true) == A::None);
		CHECK(g.update(L::Heavy, true) == A::End); // and the next one 2 s later
	}
	{
		Guard g; // a heavy second, then a good one, then a heavy one: no file ends
		g.update(L::Heavy, true);
		for (int i = 0; i < 4; i++) {
			CHECK(g.update(L::Heavy, true) != A::End || i > 0);
			CHECK(g.update(L::Ok, true) == A::None);
		}
		CHECK(g.half());
	}
	{
		Guard g; // without a stream nothing is ended, and half rate is still allowed
		CHECK(g.update(L::Heavy, true, false) == A::Half);
		for (int i = 0; i < 20; i++)
			CHECK(g.update(L::Heavy, true, false) == A::None);
		CHECK(g.update(L::Heavy, true, true) == A::End); // the stream starts and still lags: ends at once
		Guard h;
		for (int i = 0; i < 20; i++)
			CHECK(h.update(L::Bad, false, false) == A::None);
	}
	{
		Guard g; // it manages half rate but not full rate: after the first return it stays at half rate
		g.update(L::Bad, true);
		CHECK(g.update(L::Bad, true) == A::Half);
		CHECK(!g.sticky());
		for (int i = 0; i < 29; i++)
			g.update(L::Ok, true);
		CHECK(g.update(L::Ok, true) == A::Full);
		for (int i = 0; i < 60; i++) // fine for a minute
			g.update(L::Ok, true);
		g.update(L::Bad, true);
		CHECK(g.update(L::Bad, true) == A::Half); // relapse within 5 minutes
		CHECK(g.sticky());
		for (int i = 0; i < 500; i++)
			CHECK(g.update(L::Ok, true) != A::Full); // never again
		CHECK(g.half());
	}
	{
		Guard g; // a lag long after the first return is a new case: full rate may come back once more
		g.update(L::Bad, true);
		g.update(L::Bad, true);
		for (int i = 0; i < 30; i++)
			g.update(L::Ok, true);
		for (int i = 0; i < 400; i++)
			g.update(L::Ok, true);
		g.update(L::Bad, true);
		CHECK(g.update(L::Bad, true) == A::Half);
		CHECK(!g.sticky());
		for (int i = 0; i < 29; i++)
			g.update(L::Ok, true);
		CHECK(g.update(L::Ok, true) == A::Full);
	}
	{
		Guard::Params p; // ending files does not help: after some of them it stops and says so, once
		p.give_up_after_ends = 3;
		Guard g(p);
		g.update(L::Heavy, true);
		int ends = 0, gave_up = 0;
		for (int i = 0; i < 60; i++) {
			A a = g.update(L::Heavy, true);
			ends += a == A::End;
			gave_up += a == A::GiveUp;
		}
		CHECK_EQ(ends, 3);
		CHECK_EQ(gave_up, 1);
		for (int i = 0; i < 29; i++)
			g.update(L::Ok, true);
		CHECK(g.update(L::Ok, true) != A::End); // recovered
		g.update(L::Heavy, true);
		int again = 0;
		for (int i = 0; i < 10; i++)
			again += g.update(L::Heavy, true) == A::End;
		CHECK(again >= 1); // and it works again after a recovery
	}
	{
		Guard::Params p; // a good second between two ends counts as relief: the count starts again
		p.give_up_after_ends = 2;
		Guard g(p);
		g.update(L::Heavy, true);
		int ends = 0, gave_up = 0;
		for (int round = 0; round < 6; round++) {
			for (int i = 0; i < 3; i++) {
				A a = g.update(L::Heavy, true);
				ends += a == A::End;
				gave_up += a == A::GiveUp;
			}
			g.update(L::Ok, true);
		}
		CHECK(ends >= 5);
		CHECK_EQ(gave_up, 0);
	}
	{
		// the multiview gives way for lost pictures: half the redrawing first, then its end, but only for another file
		CHECK(loss_load(0) == L::Ok && loss_load(4.9) == L::Ok && loss_load(5) == L::Bad && loss_load(19.9) == L::Bad && loss_load(20) == L::Heavy);
		auto second_of_end = [](double percent, bool others_lose) {
			GiveWay g;
			for (int i = 1; i <= 60; i++)
				if (g.update(percent, others_lose ? percent : 0) == A::End)
					return i;
			return 0;
		};
		CHECK_EQ(second_of_end(60, true), 4);
		CHECK_EQ(second_of_end(10, true), 7);
		CHECK_EQ(second_of_end(4, true), 0);
		CHECK_EQ(second_of_end(60, false), 0); // alone, or only the multiview itself loses pictures
		GiveWay g; // three bad seconds at the start of a recording end nothing
		for (int i = 0; i < 3; i++)
			CHECK(g.update(60, 60) != A::End);
		int full = 0;
		for (int i = 0; i < 40; i++) {
			const A a = g.update(0, 0);
			CHECK(a != A::End);
			full += a == A::Full;
		}
		CHECK(full == 1 && !g.half());
		GiveWay own; // the multiview alone loses pictures for a minute: that does not count when another file stutters then
		for (int i = 0; i < 60; i++)
			CHECK(own.update(60, 0) != A::End);
		CHECK(own.half() && own.update(60, 60) == A::None && own.update(60, 60) == A::None && own.update(60, 60) == A::End);
	}
	{
		// the stream lags and the files lose pictures at the same time: when the multiview was ended for the files, the guard
		// waits as long as after an end of its own before it ends a camera
		Guard g;
		GiveWay w;
		int ended = 0, next = 0;
		for (int i = 1; i <= 30 && !next; i++) {
			if (!ended && w.update(13, 13) == A::End) {
				ended = i;
				g.relieve();
			}
			if (g.update(L::Bad, true) == A::End)
				next = i;
		}
		CHECK_EQ(ended, 7);
		CHECK_EQ(next, 11);
	}
}


// ------------------------------------------------------------------------------ the picture kernels

// Exact mean of the 1.5 x 1.5 pixels that an output pixel covers, in floating point.
static double exact_mean(const std::vector<uint8_t> &src, size_t ls, size_t w, size_t h, size_t ox, size_t oy)
{
	auto cover = [](size_t o, size_t i) { // part of input pixel i that lies in output pixel o (1.5 input pixels each)
		double a = o * 1.5, b = a + 1.5;
		double lo = std::max(a, (double)i), hi = std::min(b, (double)i + 1);
		return std::max(0.0, hi - lo);
	};
	double sum = 0, wsum = 0;
	for (size_t y = oy * 3 / 2; y <= std::min(h - 1, oy * 3 / 2 + 2); y++)
		for (size_t x = ox * 3 / 2; x <= std::min(w - 1, ox * 3 / 2 + 2); x++) {
			double wt = cover(ox, x) * cover(oy, y);
			sum += wt * src[y * ls + x];
			wsum += wt;
		}
	return sum / wsum;
}

static void reduce32_one(size_t w, size_t h, size_t src_pad, size_t dst_pad, unsigned seed)
{
	std::mt19937 rnd(seed);
	const size_t ow = w * 2 / 3, oh = h * 2 / 3, sls = w + src_pad, dls = ow + dst_pad;
	std::vector<uint8_t> src(sls * h);
	for (auto &b : src)
		b = (uint8_t)rnd();
	std::vector<uint8_t> a(dls * oh, 0xAA), b(dls * oh, 0xAA), tmp(w + 32);
	kern::reduce32_plane(a.data(), dls, src.data(), sls, w, h, 1, tmp.data(), false);
	if (kern::have_ssse3()) {
		kern::reduce32_plane(b.data(), dls, src.data(), sls, w, h, 1, tmp.data(), true);
		CHECK(a == b); // the fast version gives the same bytes as the plain one, also in the tails
	}
	// nothing is written outside the picture
	bool pad_ok = true;
	for (size_t y = 0; y < oh; y++)
		for (size_t x = ow; x < dls; x++)
			pad_ok = pad_ok && a[y * dls + x] == 0xAA && b[y * dls + x] == 0xAA;
	CHECK(pad_ok);
	// and it is the mean of the covered pixels (the weights are 85/128 and 43/128 instead of 2/3 and 1/3: at most 2 levels off)
	int worst = 0;
	for (size_t y = 0; y < oh; y += 7)
		for (size_t x = 0; x < ow; x += 5) {
			double e = exact_mean(src, sls, w, h, x, y);
			worst = std::max(worst, (int)std::lround(std::fabs(e - a[y * dls + x])));
		}
	CHECK(worst <= 2);
}

static void kernels()
{
	reduce32_one(1920, 1080, 0, 0, 1);
	reduce32_one(1920, 1080, 64, 32, 2); // lines with padding, as OBS and the video_t have them
	reduce32_one(960, 540, 0, 0, 3);
	reduce32_one(96, 36, 5, 3, 4);       // shorter than one block of 16 output pixels, and not a multiple of 24 either
	reduce32_one(30, 6, 0, 0, 5);
	reduce32_one(6, 3, 0, 0, 6);
	{
		// flat stays flat, also at the extremes
		for (int v : {0, 16, 100, 235, 255}) {
			std::vector<uint8_t> src(192 * 54, (uint8_t)v), dst(128 * 36), tmp(224);
			kern::reduce32_plane(dst.data(), 128, src.data(), 192, 192, 54, 1, tmp.data(), kern::have_ssse3());
			bool flat = true;
			for (uint8_t b : dst)
				flat = flat && b == v;
			CHECK(flat);
		}
	}
	{
		// interleaved chroma (NV12): the two bytes of a pair are mixed on their own
		const size_t w = 192, h = 54, ow = 128, oh = 36;
		std::vector<uint8_t> src(w * h), a(ow * oh), b(ow * oh), tmp(w + 32);
		for (size_t y = 0; y < h; y++)
			for (size_t x = 0; x < w; x += 2) {
				src[y * w + x] = 60;      // U
				src[y * w + x + 1] = 200; // V
			}
		kern::reduce32_plane(a.data(), ow, src.data(), w, w, h, 2, tmp.data(), false);
		bool ok = true;
		for (size_t i = 0; i < a.size(); i += 2)
			ok = ok && a[i] == 60 && a[i + 1] == 200;
		CHECK(ok);
		if (kern::have_ssse3()) {
			kern::reduce32_plane(b.data(), ow, src.data(), w, w, h, 2, tmp.data(), true);
			CHECK(a == b);
		}
		std::mt19937 rnd(9);
		for (auto &v : src)
			v = (uint8_t)rnd();
		kern::reduce32_plane(a.data(), ow, src.data(), w, w, h, 2, tmp.data(), false);
		if (kern::have_ssse3()) {
			kern::reduce32_plane(b.data(), ow, src.data(), w, w, h, 2, tmp.data(), true);
			CHECK(a == b);
		}
	}
	{
		// 4:2:2 to 4:2:0: two lines become their mean, rounded up
		const size_t w = 37, rows = 10;
		std::vector<uint8_t> src(w * rows), dst(w * rows / 2);
		for (size_t y = 0; y < rows; y++)
			for (size_t x = 0; x < w; x++)
				src[y * w + x] = (uint8_t)(y % 2 ? 11 : 20);
		kern::chroma422to420(dst.data(), w, src.data(), w, w, rows / 2);
		bool ok = true;
		for (uint8_t b : dst)
			ok = ok && b == 16; // (20 + 11 + 1) / 2
		CHECK(ok);
		src.assign(w * rows, 255);
		kern::chroma422to420(dst.data(), w, src.data(), w, w, rows / 2);
		CHECK(dst[0] == 255 && dst.back() == 255); // no overflow
	}
}

// ------------------------------------------------------------------------------------- own sound

// A sample carries its own number; the time of sample n is t0 + n frames. Whatever comes out of a slot must sit in
// the slot that its time belongs to: a track that is late stays late for ever.
struct SoundRig {
	static constexpr uint32_t rate = 48000;
	SoundWindow w{rate, 2, rate};
	std::vector<float> l = std::vector<float>(1024), r = std::vector<float>(1024);
	uint64_t t0 = 5000000000ULL;
	uint64_t slot_k = 0;
	int wrong = 0;      // samples that sit in the wrong slot
	size_t played = 0;  // real samples played
	size_t silent_slots = 0;
	uint64_t delay_frames = 0; // the delay of the track: sample n belongs to the time of sample n + delay

	uint64_t slot_ns(uint64_t k) const { return t0 + w.frames_to_ns(k * 1024); }
	// one block of 1024 samples, numbered from `first`, that began at its own time plus `delay_ns`
	void push_block(uint64_t first, uint64_t delay_ns = 0)
	{
		std::vector<float> a(1024), b(1024);
		for (size_t i = 0; i < 1024; i++)
			a[i] = b[i] = (float)(first + i + 1); // 0 means silence
		const float *planes[2] = {a.data(), b.data()};
		delay_frames = w.ns_to_frames(delay_ns);
		w.push(planes, 1024, t0 + w.frames_to_ns(first) + delay_ns, false);
	}
	void pull_slot()
	{
		float *out[2] = {l.data(), r.data()};
		uint64_t s = slot_ns(slot_k);
		size_t n = w.pull(out, 1024, s);
		played += n;
		if (n == 0)
			silent_slots++;
		uint64_t base = s - t0;
		for (size_t i = 0; i < 1024; i++) {
			if (l[i] == 0.0f)
				continue;
			// the sample number that belongs to this place on the time line
			double expect = (double)w.ns_to_frames(base) - (double)delay_frames + (double)i + 1;
			if (std::fabs(l[i] - expect) > 2.0 || r[i] != l[i])
				wrong++;
		}
		slot_k++;
	}
};

static void sound_window()
{
	{
		SoundRig s; // steady sound, the slots run 5 blocks behind the clock: every sample comes out once, in place
		for (uint64_t k = 0; k < 40; k++) {
			s.push_block(k * 1024);
			if (k >= 5)
				s.pull_slot(); // slot k - 5 is the one that block k - 5 belongs to
		}
		CHECK_EQ(s.wrong, 0);
	}
	{
		SoundRig s;
		s.slot_k = 0;
		size_t pushed = 0;
		for (uint64_t k = 0; k < 60; k++) {
			s.push_block(k * 1024);
			pushed += 1024;
			if (k >= 2)
				s.pull_slot();
		}
		CHECK_EQ(s.wrong, 0);
		CHECK(s.played >= pushed - 3 * 1024 - 8);
		CHECK_EQ(s.silent_slots, (size_t)0);
	}
	{
		SoundRig s; // a source that starts late: silence first, then the sound lands in its own place, not at the start
		for (uint64_t k = 0; k < 80; k++) {
			if (k >= 30)
				s.push_block(k * 1024);
			s.pull_slot();
		}
		CHECK_EQ(s.wrong, 0);
		CHECK(s.silent_slots >= 28);
		CHECK(s.played > 40 * 1024);
	}
	{
		SoundRig s; // sound that arrives too late for its slot is dropped, not played later: nothing moves behind the picture
		for (uint64_t k = 0; k < 120; k++) {
			if (k % 10 == 4) {
				// this block is held back by 300 ms (a stall of the source) and comes after its slot
			} else {
				s.push_block(k * 1024);
			}
			if (k % 10 == 7)
				s.push_block((k - 3) * 1024); // the late one, now 3 blocks late
			s.pull_slot();
		}
		CHECK_EQ(s.wrong, 0);
	}
	{
		SoundRig s; // the whole track runs 200 ms late for good: the slots still hold the right sound, with a gap for the delay
		for (uint64_t k = 0; k < 200; k++) {
			s.push_block(k * 1024, 200000000ULL);
			s.pull_slot();
		}
		CHECK_EQ(s.wrong, 0);
	}
	{
		SoundRig s; // bursts: three blocks come together after a pause, the rest of the time they come on time
		for (uint64_t k = 0; k < 150; k++) {
			if (k % 15 == 5) {
				// nothing now
			} else if (k % 15 == 8) {
				s.push_block((k - 3) * 1024);
				s.push_block((k - 2) * 1024);
				s.push_block((k - 1) * 1024);
				s.push_block(k * 1024);
			} else {
				s.push_block(k * 1024);
			}
			s.pull_slot();
		}
		CHECK_EQ(s.wrong, 0);
	}
	{
		SoundRig s; // a muted source gives silence of the right length
		std::vector<float> a(1024, 0.5f);
		const float *planes[2] = {a.data(), a.data()};
		s.w.push(planes, 1024, s.t0, true);
		float *out[2] = {s.l.data(), s.r.data()};
		CHECK_EQ(s.w.pull(out, 1024, s.t0), (size_t)1024);
		bool zero = true;
		for (float v : s.l)
			zero = zero && v == 0.0f;
		CHECK(zero);
	}
}

static void guard_baseline()
{
	using L = Guard::Load;
	Guard g;
	// The lag that OBS had on its own (an average since OBS started) may not blind the guard: a base of 5 used to let 12
	// lost frames a second pass for hours, and 15 with a base of 8.
	CHECK(g.classify(12, 0, 5, 60) == L::Heavy);
	CHECK(g.classify(15, 0, 8, 60) == L::Heavy);
	CHECK(g.classify(9, 0, 3.3, 60) == L::Bad);
	CHECK(g.classify(7, 0, 5, 60) == L::Bad);  // 3 + 2 * 2
	CHECK(g.classify(6, 0, 5, 60) == L::Ok);
	// not known (the recording started by hand before the stream, or OBS has just started): the largest allowance, not none
	CHECK(g.classify(6, 0, -1, 60) == L::Ok);
	CHECK(g.classify(7, 0, -1, 60) == L::Bad);
	CHECK(g.classify(3, 0, 0, 60) == L::Bad); // known to be zero: the plain limit
	// a steady 9 lost frames a second on a PC with a base of 3.3 now halves the pictures within 2 seconds
	Guard h;
	Guard::Action a = Guard::Action::None;
	for (int i = 0; i < 2; i++)
		a = h.update(h.classify(9, 0, 3.3, 60), true, true);
	CHECK(a == Guard::Action::Half);
}

static void loss_watch()
{
	{
		LossWatch w; // a healthy file never gets flagged, also with a few lost pictures now and then
		for (int i = 0; i < 100; i++)
			CHECK(!w.update(i % 10 == 0 ? 1 : 0, 30));
		CHECK(!w.losing() && !w.ever());
		CHECK_EQ(w.slots(), (uint64_t)3000);
		CHECK_EQ(w.lost(), (uint64_t)10);
	}
	{
		LossWatch w; // 8 of 30 pictures lost every second (as with eight files on two processors): flagged in the third second
		CHECK(!w.update(24, 30));
		CHECK(!w.update(24, 30));
		CHECK(w.update(24, 30)); // true only once, when it becomes "losing"
		CHECK(w.losing() && w.ever());
		CHECK(!w.update(24, 30));
		CHECK(std::fabs(w.percent() - 80.0) < 0.01);
		// it stays flagged through one good second, and clears after as many good seconds as there were lossy ones
		w.update(0, 30);
		CHECK(w.losing());
		for (int i = 0; i < 10; i++)
			w.update(0, 30);
		CHECK(!w.losing() && w.ever());
	}
	{
		LossWatch w; // just under 5 percent a second is not lossy; exactly 5 percent is
		for (int i = 0; i < 20; i++)
			w.update(1, 30); // 3.3 percent
		CHECK(!w.losing());
		LossWatch x;
		for (int i = 0; i < 3; i++)
			x.update(3, 60); // 5 percent
		CHECK(x.losing());
	}
	{
		LossWatch w; // seconds with almost no pictures (a camera that sends nothing) say nothing either way
		for (int i = 0; i < 10; i++)
			CHECK(!w.update(3, 3));
		CHECK(!w.losing());
	}
	{
		LossWatch w; // a long bad phase does not keep the flag for as long again: it clears about 10 good seconds after the end
		for (int i = 0; i < 1800; i++)
			w.update(24, 30);
		CHECK(w.losing());
		for (int i = 0; i < 9; i++)
			w.update(0, 30);
		CHECK(w.losing());
		w.update(0, 30);
		CHECK(!w.losing() && w.ever());
	}
	CHECK(does_not_fit(6, 100) && !does_not_fit(5, 100) && !does_not_fit(0, 0) && does_not_fit(80, 100));
}

// Plays a camera to OBS and to the pacer without OBS: OBS ticks at 60, `late(i)` ticks are lost after tick i, and only the newest
// picture is handed over (as OBS does for a USB camera). `woken_late`: OBS's thread was not busy but woken late, so its counter of
// lagged frames moves only after the picture was handed over.
struct Handover {
	uint64_t lost = 0, taken = 0, sent = 0;
	Handover(double cam_fps, uint32_t file_fps, double seconds, const std::function<uint32_t(int)> &late,
		 const std::function<bool(uint64_t)> &sends = [](uint64_t) { return true; }, uint32_t unit = 1, bool woken_late = false)
	{
		const uint64_t s = 1000000000ULL, tick = s / 60;
		Pacer pacer(file_fps, 1, tick);
		pacer.set_unit(unit);
		HandoverLoss h(pacer.slot_ns(), tick);
		uint64_t now = s, lagged = 0, last_ts = 0, n = 0;
		for (int i = 0; now < s + (uint64_t)(seconds * 1e9); i++) {
			const uint32_t skip = late(i);
			const uint32_t behind = woken_late ? skip : 0;
			if (!woken_late)
				lagged += skip;
			struct After { // whatever happens to the picture, OBS counts at the end of the frame
				uint64_t &counter;
				uint32_t n;
				~After() { counter += n; }
			} after{lagged, behind};
			now += (1 + skip) * tick;
			uint64_t newest = 0;
			for (; s + (uint64_t)((double)n * 1e9 / cam_fps) <= now; n++)
				if (sends(n)) {
					newest = s + (uint64_t)((double)n * 1e9 / cam_fps);
					sent++;
				}
			if (!newest || newest == last_ts)
				continue;
			last_ts = newest;
			const Pacer::Slots p = pacer.picture(newest, now);
			h.received(newest, lagged, behind);
			if (p.count) {
				taken++;
				lost += h.taken(newest, lagged, behind, p.missed, unit);
			}
			pacer.repeat(now);
		}
	}
};

static void handover_loss()
{
	auto never = [](int) { return 0u; };
	for (double fps : {30.0, 30.3, 29.7, 25.0, 24.0, 15.0, 10.0, 60.0, 59.94}) // OBS is on time: nothing is lost, whatever the camera sends
		CHECK_EQ(Handover(fps, 30, 20, never).lost, (uint64_t)0);
	CHECK_EQ(Handover(30, 60, 20, never).lost, (uint64_t)0); // every second window of the file stays empty

	auto one_now_and_then = [](int i) { return i % 60 == 59 ? 1u : 0u; }; // one lagged frame a second costs a camera of 30 almost nothing
	CHECK(Handover(30, 30, 20, one_now_and_then).lost <= 20);
	for (double fps : {15.0, 10.0})
		CHECK_EQ(Handover(fps, 30, 20, one_now_and_then).lost, (uint64_t)0);

	// after a second in which it was on time OBS needs 5 frames for each one (12 a second): 30 are sent, 12 come
	auto slow = [](int i) { return i < 60 ? 0u : 4u; };
	for (double fps : {30.0, 60.0}) {
		const Handover h(fps, 30, 20, slow);
		const double missing = 600.0 - (double)h.taken;
		std::printf("  camera %.0f, OBS at 12 a second: %llu pictures in the file, %.0f missing, counted %llu\n", fps, (unsigned long long)h.taken, missing,
			    (unsigned long long)h.lost);
		CHECK(missing >= 300 && std::fabs((double)h.lost - missing) <= 0.05 * missing);
	}
	{
		// Other programs take the processors and OBS's thread is woken late, ten times a second for 3 frames, after a second in
		// which it was on time: about 190 of the 600 pictures are lost, and OBS's counter does not say so at the time.
		auto starved = [](int i) { return i < 60 || i % 4 ? 0u : 3u; };
		const Handover h(30, 30, 20, starved, [](uint64_t) { return true; }, 1, true);
		const double missing = 600.0 - (double)h.taken;
		std::printf("  camera 30, OBS woken late: %llu pictures in the file, %.0f missing, counted %llu\n", (unsigned long long)h.taken, missing,
			    (unsigned long long)h.lost);
		CHECK(missing >= 100 && std::fabs((double)h.lost - missing) <= 0.1 * missing);
		// cameras that send less, or stop for a moment: only what OBS threw away
		CHECK(Handover(10, 30, 20, starved, [](uint64_t) { return true; }, 1, true).lost <= 10);
		CHECK_EQ(Handover(30, 30, 20, never, [](uint64_t n) { return n % 30 < 18; }, 1, true).lost, (uint64_t)0);
	}
	{
		const Handover h(10, 30, 20, slow); // this camera sends fewer than OBS takes: nothing is lost, although windows are empty and OBS lags
		CHECK(h.lost <= h.sent / 20);
	}
	{
		// a camera that stops for 0.4 s every second, while OBS lags a frame now and then: its own gaps are not lost pictures
		auto gaps = [](uint64_t n) { return n % 30 < 18; };
		CHECK_EQ(Handover(30, 30, 20, never, gaps).lost, (uint64_t)0);
		CHECK(Handover(30, 30, 20, one_now_and_then, gaps).lost <= 20);
	}
	CHECK_EQ(Handover(30, 30, 20, never, [](uint64_t) { return true; }, 2).lost, (uint64_t)0); // the half rate of the guard is no loss
}

static void loss_meter_camera()
{
	{
		LossMeter m; // nothing lost, whatever the rate of the camera is
		CHECK(!m.update_camera(100, 3).valid); // the first look only notes the counters
		for (int i = 1; i <= 10; i++) {
			LossMeter::Second r = m.update_camera(100 + 30 * i, 3);
			CHECK(r.valid && r.lost == 0 && r.due == 30);
		}
		CHECK(m.update_camera(415, 3).due == 15);
	}
	{
		LossMeter m; // the heaviest overload is flagged, and the figure is the one of the pictures
		LossWatch w;
		m.update_camera(0, 0);
		for (int i = 1; i <= 5; i++) {
			LossMeter::Second r = m.update_camera(30 * i, 24 * i);
			CHECK(r.valid && r.lost == 24 && r.due == 30);
			w.update(r.lost, r.due);
		}
		CHECK(w.losing() && std::fabs(w.percent() - 80.0) < 0.01);
	}
	{
		LossMeter m; // a slow camera (3 pictures a second): looked at over several seconds, and nothing is forgotten meanwhile
		LossWatch w;
		m.update_camera(0, 0);
		int looks = 0;
		for (int i = 1; i <= 16; i++) {
			LossMeter::Second r = m.update_camera(3 * i, 2 * i);
			if (r.valid) {
				looks++;
				CHECK(r.due == 12 && r.lost == 8);
				w.update(r.lost, r.due);
			}
		}
		CHECK_EQ(looks, 4);
		CHECK(w.losing());
	}
	{
		LossMeter m; // a camera that sends nothing: no second at all, neither good nor bad
		m.update_camera(50, 0);
		for (int i = 0; i < 20; i++)
			CHECK(!m.update_camera(50, 0).valid);
	}
	{
		LossMeter m; // lost just after the look at which it was needed: reported with the next one, never more than was due
		m.update_camera(0, 0);
		LossMeter::Second r = m.update_camera(10, 12);
		CHECK(r.valid && r.lost == 10);
		r = m.update_camera(40, 12);
		CHECK(r.valid && r.lost == 2);
		CHECK(!m.update_camera(5, 0).valid); // another tap: read again from there
		CHECK(m.update_camera(35, 0).lost == 0);
	}
}

static void loss_meter_canvas()
{
	const uint64_t s = 1000000000ULL;
	{
		LossMeter m; // a file that keeps up with the clock: nothing is lost, also with the phase of the two clocks
		CHECK(!m.update_canvas(0, 0, 0, 0, 30, 1).valid); // the first look only notes the counters
		for (int i = 1; i <= 20; i++) {
			LossMeter::Second r = m.update_canvas(i * s + 10000000ULL * (i % 3), (uint64_t)(30 * i) - (i % 2), 0, 0, 30, 1);
			CHECK(r.valid && r.lost == 0 && r.due >= 29 && r.due <= 31);
		}
	}
	{
		LossMeter m; // the encoder falls behind the clock: it gets through 6 pictures a second where 30 are due. What it got
		m.update_canvas(0, 100, 0, 0, 30, 1); // through alone would be below the minimum, and the heaviest overload would say nothing
		LossWatch w;
		bool flagged = false;
		for (int i = 1; i <= 6; i++) {
			LossMeter::Second r = m.update_canvas(i * s, 100 + 6 * i, 0, 0, 30, 1);
			CHECK(r.valid && r.due >= 29 && r.due <= 31);
			flagged = flagged || w.update(r.lost, r.due);
			CHECK(i == 1 || r.lost >= 20);
		}
		CHECK(flagged && w.losing() && w.percent() > 60.0);
	}
	{
		LossMeter m; // late, not lost: the pictures that wait in the queue of the video_t (up to 6) come into the file
		m.update_canvas(0, 0, 0, 0, 30, 1);
		CHECK(m.update_canvas(s, 24, 0, 0, 30, 1).lost == 0);
		CHECK(m.update_canvas(2 * s, 60, 0, 0, 30, 1).lost == 0);
		CHECK(m.update_canvas(3 * s, 83, 0, 0, 30, 1).lost == 0);
		CHECK(m.update_canvas(4 * s, 120, 0, 0, 30, 1).lost == 0);
	}
	{
		// The encoder stands still for 2 seconds and catches up in the next one. 60 pictures were due, 6 (and 2 for the phase)
		// had room, 52 are lost. OBS counts them as skipped only when the encoder gets to them: they are not counted again then.
		LossMeter m;
		m.update_canvas(0, 0, 0, 0, 30, 1);
		uint64_t lost = m.update_canvas(s, 0, 0, 0, 30, 1).lost;
		CHECK_EQ(lost, (uint64_t)22);
		lost += m.update_canvas(2 * s, 0, 0, 0, 30, 1).lost;
		CHECK_EQ(lost, (uint64_t)52);
		lost += m.update_canvas(3 * s, 90, 52, 0, 30, 1).lost;
		lost += m.update_canvas(4 * s, 120, 52, 0, 30, 1).lost;
		CHECK_EQ(lost, (uint64_t)52);
		lost += m.update_canvas(5 * s, 150, 61, 0, 30, 1).lost; // a new loss after it counts again
		CHECK_EQ(lost, (uint64_t)61);
	}
	{
		LossMeter m; // skipped pictures of an encoder that is not behind the clock
		m.update_canvas(0, 0, 0, 0, 30, 1);
		CHECK(m.update_canvas(s, 30, 9, 0, 30, 1).lost == 9);
	}
	{
		LossMeter m; // frames that OBS lagged never reach the video_t
		m.update_canvas(0, 0, 0, 0, 60, 1);
		LossMeter::Second r = m.update_canvas(s, 60, 0, 28, 60, 1);
		CHECK(r.valid && r.lost == 28 && r.due == 60);
		r = m.update_canvas(2 * s, 120, 0, 28, 60, 1);
		CHECK(r.lost == 0);
		r = m.update_canvas(3 * s, 180, 0, 500, 60, 1); // never more than was due
		CHECK(r.lost == 60);
	}
	{
		LossMeter m; // OBS's drawing thread stands still for half a second: 30 frames due, written late as one with 29 repeats
		m.update_canvas(0, 0, 0, 0, 60, 1);
		uint64_t lost = m.update_canvas(s, 30, 0, 0, 60, 1).lost; // before the stop has ended: only the backlog shows it
		lost += m.update_canvas(2 * s, 120, 0, 29, 60, 1).lost;
		lost += m.update_canvas(3 * s, 180, 0, 29, 60, 1).lost;
		CHECK_EQ(lost, (uint64_t)29);
	}
	{
		LossMeter m; // a counter that went back (OBS reset it): read again from there, nothing invented
		m.update_canvas(0, 500, 5, 5, 30, 1);
		CHECK(m.update_canvas(s, 530, 5, 5, 30, 1).valid);
		CHECK(!m.update_canvas(2 * s, 10, 0, 0, 30, 1).valid);
		LossMeter::Second r = m.update_canvas(3 * s, 40, 0, 0, 30, 1);
		CHECK(r.valid && r.lost == 0);
		CHECK(!m.update_canvas(4 * s, 70, 0, 0, 0, 1).valid); // no rate known
	}
	{
		LossMeter m; // the encoder catches up again: the backlog that shrinks is not a loss
		m.update_canvas(0, 0, 0, 0, 30, 1);
		CHECK(m.update_canvas(s, 10, 0, 0, 30, 1).lost > 0);
		CHECK(m.update_canvas(2 * s, 70, 0, 0, 30, 1).lost == 0);
		CHECK(m.update_canvas(3 * s, 100, 0, 0, 30, 1).lost == 0);
	}
	{
		LossMeter m; // OBS at 60, a file of 30: everything is in pictures of the file
		m.update_canvas(0, 0, 0, 0, 60, 2);
		LossMeter::Second r = m.update_canvas(s, 60, 0, 0, 60, 2);
		CHECK(r.valid && r.lost == 0 && r.due == 30);
		r = m.update_canvas(2 * s, 120, 0, 15, 60, 2); // half of the pictures were not drawn
		CHECK(r.lost == 15 && r.due == 30);
		r = m.update_canvas(3 * s, 180, 20, 15, 60, 2); // 20 slots without room are 10 pictures
		CHECK(r.lost == 10 && r.due == 30);
	}
}

// The first and the last second of a file: the meter gets the counters of the moment when the file starts, and looks once more when
// it stops. Without that about two seconds of each file were not counted, and a loss in them was "0 lost".
static void loss_meter_whole_file()
{
	const uint64_t s = 1000000000ULL;
	{
		LossMeter m; // 10 of the first 30 pictures are lost while the encoders open; a file of 3.3 s
		LossWatch w;
		m.start_camera(1000, 7);
		auto look = [&](uint64_t used, uint64_t lost, bool last) {
			const LossMeter::Second r = m.update_camera(used, lost, last);
			if (r.valid)
				w.update(r.lost, r.due);
		};
		look(1030, 17, false);
		look(1060, 17, false);
		look(1090, 17, false);
		look(1099, 19, true); // the last look has only 9 pictures, 2 of them lost
		CHECK_EQ(w.slots(), (uint64_t)99);
		CHECK_EQ(w.lost(), (uint64_t)12);
	}
	{
		LossMeter m; // nothing came since the last look: nothing to say, also at the end
		m.start_camera(10, 0);
		CHECK(!m.update_camera(10, 0, true).valid);
		CHECK(!m.update_camera(15, 0).valid); // not the last look: too few, kept for the next one
		CHECK(m.update_camera(15, 0, true).due == 5);
	}
	{
		// A canvas: the file is started at 0, OBS draws it for the first time after half a second (30 slots at 60). That time is
		// not in the file, so it is not lost.
		LossMeter m;
		m.start_canvas(0, 0, 0, 0);
		m.start_at(s / 2);
		LossMeter::Second r = m.update_canvas(s + s / 2, 60, 0, 0, 60, 2);
		CHECK(r.valid && r.lost == 0 && r.due == 30);
		r = m.update_canvas(2 * s + s / 2, 120, 20, 0, 60, 2);
		CHECK(r.lost == 10 && r.due == 30);
		LossMeter n; // and a loss in the first second is counted
		n.start_canvas(0, 0, 0, 0);
		n.start_at(0);
		CHECK_EQ(n.update_canvas(s, 60, 24, 0, 60, 2).lost, (uint64_t)12);
	}
	CHECK(std::string(loss_cause(false)).find("processor") != std::string::npos && std::string(loss_cause(true)).find("processor") == std::string::npos);
}

static std::string content(const std::string &path)
{
	std::ifstream f(path, std::ios::binary);
	std::stringstream ss;
	ss << f.rdbuf();
	return f ? ss.str() : "(no file)";
}

static bool there(const std::string &path)
{
	struct stat st;
	return ::lstat(path.c_str(), &st) == 0;
}

// A disk that is full as long as this lives. (headless_test does the same with a file system that is really full.)
// Linux: /dev/full takes the open and refuses every write with "no space left"; a link to it stands where the file is made.
// macOS has no such file: there a limit of 0 bytes for files refuses every write of this program, with "file too large".
class FullDisk {
public:
	explicit FullDisk(const std::string &path)
	{
#ifdef __APPLE__
		(void)path;
		signal(SIGXFSZ, SIG_IGN); // the write returns an error and the program goes on
		struct rlimit none;
		CHECK(getrlimit(RLIMIT_FSIZE, &before_) == 0);
		none = before_;
		none.rlim_cur = 0;
		CHECK(setrlimit(RLIMIT_FSIZE, &none) == 0);
#else
		CHECK(::symlink("/dev/full", path.c_str()) == 0);
#endif
	}
	~FullDisk()
	{
#ifdef __APPLE__
		CHECK(setrlimit(RLIMIT_FSIZE, &before_) == 0);
#endif
	}
	FullDisk(const FullDisk &) = delete;
	FullDisk &operator=(const FullDisk &) = delete;

private:
#ifdef __APPLE__
	struct rlimit before_ = {};
#endif
};

static void files_that_cannot_be_written()
{
	char tmpl[] = "/tmp/ntj-files-XXXXXX";
	const char *made = ::mkdtemp(tmpl);
	CHECK(made != nullptr);
	if (!made)
		return;
	const std::string dir = made, f = dir + "/s.json", tmp = f + ".tmp", bak = f + ".bak";
	CHECK(replace_file(f, "one", true));
	CHECK_STR(content(f), "one");
	CHECK(!there(bak) && !there(tmp)); // there was nothing to keep
	CHECK(replace_file(f, "two", true));
	CHECK_STR(content(f), "two");
	CHECK_STR(content(bak), "one");
	// two saves in a row on a full disk: the first must not make the good file the backup, the second must not lose the backup
	for (int i = 0; i < 2; i++) {
		FullDisk full(tmp);
		CHECK(!replace_file(f, "three", true));
		CHECK_STR(content(f), "two");
		CHECK_STR(content(bak), "one");
		CHECK(!there(tmp));
	}
	CHECK(replace_file(f, "four", true)); // there is room again
	CHECK_STR(content(f), "four");
	CHECK_STR(content(bak), "two");
	CHECK(replace_file(f, "five", false)); // no backup asked: the old one stays
	CHECK_STR(content(f), "five");
	CHECK_STR(content(bak), "two");
	CHECK(!replace_file(dir + "/none/s.json", "x", true)); // no such folder

	bool exists = true;
	const std::string n = dir + "/new.csv";
	CHECK(write_new_file(n, std::string(3000000, 'x'), exists) && !exists); // more than one block
	CHECK_EQ(content(n).size(), (size_t)3000000);
	CHECK(!write_new_file(n, "y", exists) && exists); // never over a file
	CHECK_EQ(content(n).size(), (size_t)3000000);
	CHECK(!write_new_file(dir + "/none/new.csv", "y", exists) && !exists);

	OutFile o;
	CHECK(!o.is_open() && !o.write("x", 1) && o.close());
	const std::string last = dir + "/last.jsonl";
	FullDisk full(last);
	CHECK(o.open_over(last));
	CHECK(!o.write("x", 1)); // the write itself tells it, not a flush later
	CHECK(o.close() && !o.is_open());
}

static void late_draws()
{
	auto run = [](uint32_t step, uint32_t divisor, uint32_t frames) {
		LateDraws d;
		for (uint32_t f = 1000; f < 1000 + frames; f += step)
			d.drawn(f, divisor);
		return d.late();
	};
	CHECK_EQ(run(1, 1, 600), (uint64_t)0);
	CHECK_EQ(run(1, 2, 600), (uint64_t)0);
	CHECK_EQ(run(2, 2, 600), (uint64_t)0);   // OBS lags every second frame, the file of half the rate has all its pictures
	CHECK_EQ(run(2, 1, 600), (uint64_t)299); // the file of the full rate has half of them
	CHECK_EQ(run(4, 2, 600), (uint64_t)149); // 15 a second of the 30 are new
	CHECK_EQ(run(60, 2, 600), (uint64_t)(9 * 29));
	LateDraws d; // drawn twice in one frame, and a counter that starts again
	d.drawn(10, 1);
	d.drawn(10, 1);
	d.drawn(3, 1);
	d.drawn(4, 1);
	CHECK_EQ(d.late(), (uint64_t)0);
}

static void message_holds()
{
	// what the owner must hear at once, while OBS streams: no camera file is written
	CHECK(!hold_on_air(Msg::NothingRecorded) && !hold_on_air(Msg::FileNotStarted));
	// what is lost later waits for the end of the stream
	CHECK(hold_on_air(Msg::FileLost) && hold_on_air(Msg::LostPictures) && hold_on_air(Msg::Guard));
	CHECK(hold_on_air(Msg::DiskFull) && hold_on_air(Msg::CameraQuiet) && hold_on_air(Msg::SoundOverflow));
	{
		BoxQueue q; // a text that is not held is shown on air, a held one is not; at the close of OBS everything is kept
		q.add("nothing is recorded", hold_on_air(Msg::NothingRecorded));
		q.add("a file was lost", hold_on_air(Msg::FileLost));
		CHECK_STR(q.take(true), "nothing is recorded");
		q.closed();
		CHECK_EQ(q.waiting(), (size_t)1);
		CHECK_STR(q.drain(), "a file was lost");
		CHECK_EQ(q.waiting(), (size_t)0);
		CHECK_STR(q.take(false), "");
		q.add("one", true);
		q.add("two", false);
		CHECK_STR(q.drain(), "one\n\ntwo");
	}
}

static void streams_of_others()
{
	const int a = 0, b = 0; // only their addresses count
	SkippedOf last{{&a, 10}};
	CHECK_EQ(skipped_since(last, {{&a, 14}}), 4u);
	CHECK_EQ(skipped_since(last, {{&a, 14}, {&b, 500}}), 4u); // a stream that has just started: its 500 are from before
	last = {{&a, 14}, {&b, 500}};
	CHECK_EQ(skipped_since(last, {{&a, 15}, {&b, 503}}), 4u); // both streams count
	CHECK_EQ(skipped_since(last, {{&b, 2}}), 2u);             // one has ended, the other was reset
	CHECK_EQ(skipped_since(last, {}), 0u);
}

static void boxes_and_messages()
{
	{
		BoxQueue q; // the second text is not thrown away while the first box is open: it goes into the next box
		q.add("first", false);
		CHECK_STR(q.take(false), "first");
		CHECK(q.open());
		q.add("second", false);
		q.add("third", false);
		q.add("second", false); // the same text twice is one
		CHECK_STR(q.take(false), ""); // a box is open
		q.closed();
		CHECK_STR(q.take(false), "second\n\nthird");
		q.closed();
		CHECK_STR(q.take(false), "");
		CHECK(!q.open() || q.waiting() == 0);
	}
	{
		BoxQueue q; // while OBS streams a held text waits; a text that is not held does not
		q.add("lost files", true);
		CHECK_STR(q.take(true), "");
		CHECK(!q.open());
		CHECK_EQ(q.waiting(), (size_t)1);
		q.add("you pressed Start", false);
		CHECK_STR(q.take(true), "you pressed Start");
		q.closed();
		CHECK_STR(q.take(true), "");
		CHECK_STR(q.take(false), "lost files"); // the stream ended
	}
	{
		BoxQueue q; // not more than 20 texts wait
		for (int i = 0; i < 30; i++)
			q.add("text " + std::to_string(i), false);
		CHECK_EQ(q.waiting(), (size_t)20);
	}
	CHECK_STR(missing_message({}), "");
	CHECK_STR(missing_message({"Cam 3"}),
		  "'Cam 3' is ticked in the NTJ Capture settings but not in this scene collection any more. It is not recorded. Untick it in the settings.");
	std::string two = missing_message({"Cam 3", "Cam 5"});
	CHECK(two.find("'Cam 3', 'Cam 5' are ticked") == 0 && two.find("They are not recorded") != std::string::npos);
}

static DoctorFile cam(const char *name, uint32_t w, uint32_t h)
{
	DoctorFile f;
	f.name = name;
	f.src_w = w;
	f.src_h = h;
	return f;
}

static const ntj::doctor::Workload *find_work(const ntj::doctor::Section &s, ntj::doctor::Kind k, bool active = false, int count = -1)
{
	for (const auto &w : s.workloads)
		if (w.kind == k && w.active == active && (count < 0 || w.count == count))
			return &w;
	return nullptr;
}

static DoctorInput base_input()
{
	DoctorInput in;
	in.plugin_version = "0.1.2";
	in.direct_encoder = software_spec(Quality::Normal);
	in.canvas_encoder = software_spec(Quality::Normal);
	in.disk_path = "D:/Recordings";
	return in;
}

static void doctor_section()
{
	using namespace ntj::doctor;
	{
		DoctorInput in = base_input(); // four cameras of 1080p and a scene: x264 files of 720p30, one drawn canvas
		for (int i = 0; i < 4; i++)
			in.files.push_back(cam(("Cam " + std::to_string(i)).c_str(), 1920, 1080));
		DoctorFile scene = cam("Scene", 1920, 1080);
		scene.canvas = true;
		in.files.push_back(scene);
		Section s = build_doctor_section(in);
		CHECK_STR(s.plugin, "capture");
		CHECK_EQ(s.contract, kContract);
		CHECK_EQ(s.workloads.size(), (size_t)3);
		const Workload *e = find_work(s, Kind::Encode, false, 4);
		CHECK(e != nullptr);
		if (e) {
			CHECK(e->encoder == Encoder::X264);
			CHECK_STR(e->preset, "ultrafast");
			CHECK_EQ(e->threads, 1);
			CHECK_STR(e->rate_control, "cqp");
			CHECK_EQ(e->quality, 21); // the real quantizer of "Normal"
			CHECK_EQ(e->bframes, 0);
			CHECK_STR(e->profile, "high");
			CHECK(e->fallback_encoder == Encoder::X264);
			CHECK_STR(e->fallback_preset, "ultrafast");
			CHECK(e->width == 1280 && e->height == 720 && std::fabs(e->fps - 30) < 0.01);
		}
		CHECK(find_work(s, Kind::Encode, false, 1) != nullptr); // the scene's own file
		const Workload *c = find_work(s, Kind::Canvas, false, 1);
		CHECK(c != nullptr);
		if (c)
			CHECK(c->width == 1280 && c->height == 720 && std::fabs(c->fps - 60) < 0.01); // OBS draws at its own rate
		CHECK(s.network_up_kbps && *s.network_up_kbps == 0 && s.network_down_kbps && *s.network_down_kbps == 0);
		CHECK_STR(s.disk_path, "D:/Recordings");
		CHECK(s.disk_kb_per_s > 2000 && s.disk_kb_per_s < 5000); // five files, about 700 KB/s each, an estimate
		CHECK_STR(s.state, "5 items are ticked; not recording now.");
		// the text that goes to the doctor reads back to the same values and has nothing that is left out
		ParseResult r = parse_section(section_to_json(s), "capture");
		CHECK(r.ok && r.problems.empty());
		CHECK_EQ(r.section.workloads.size(), s.workloads.size());
		CHECK_STR(r.section.state, s.state);
	}
	{
		DoctorInput in = base_input(); // a hardware encoder in this OBS: its own settings, x264 ultrafast as the way out
		in.direct_encoder = hardware_spec("obs_qsv11_soft_v2", Quality::Normal);
		in.files.push_back(cam("Cam", 1280, 720));
		Section s = build_doctor_section(in);
		const Workload *e = find_work(s, Kind::Encode);
		CHECK(e && e->encoder == Encoder::QuickSync);
		if (e) {
			CHECK_STR(e->preset, "TU7");
			CHECK_STR(e->rate_control, "icq");
			CHECK_EQ(e->quality, 22);
			CHECK_STR(e->fallback_preset, "ultrafast");
		}
	}
	{
		DoctorInput in = base_input(); // 60 fps wanted, OBS at 30: never faster than OBS; size of the source
		in.main_fps_num = 30;
		in.wanted_fps = 60;
		in.limit = 0;
		in.files.push_back(cam("Cam", 1920, 1080));
		Section s = build_doctor_section(in);
		const Workload *e = find_work(s, Kind::Encode);
		CHECK(e && e->width == 1920 && e->height == 1080 && std::fabs(e->fps - 30) < 0.01);
	}
	{
		DoctorInput in = base_input(); // while recording: the workloads are active, the disk figure is measured, lost pictures warn
		for (int i = 0; i < 3; i++) {
			DoctorFile f = cam(("Cam " + std::to_string(i)).c_str(), 1280, 720);
			f.recording = true;
			f.bytes = 20ull * 1024 * 1024; // in 20 seconds: 1 MB a second each
			f.slots = 600;
			in.files.push_back(f);
		}
		in.files[1].losing = true;
		in.files[1].ever_lost = true;
		in.files[1].lost = 400;
		in.recording = true;
		in.recording_seconds = 20;
		Section s = build_doctor_section(in);
		CHECK(find_work(s, Kind::Encode, true, 3) != nullptr);
		CHECK(find_work(s, Kind::Encode, false) == nullptr);
		CHECK(std::fabs(s.disk_kb_per_s - 3072.0) < 1.0);
		CHECK_STR(s.state, "Recording 3 files; PICTURES ARE LOST in 1.");
		bool warned = false;
		for (const Note &n : s.notes)
			warned = warned || (n.level == Level::Warning && n.text.find("PICTURES ARE LOST in the file of 'Cam 1'") == 0);
		CHECK(warned);
		in.files[1].losing = false; // it recovered: still a warning, in the past tense
		Section t = build_doctor_section(in);
		warned = false;
		for (const Note &n : t.notes)
			warned = warned || (n.level == Level::Warning && n.text.find("Pictures were lost earlier in the file of 'Cam 1'") == 0);
		CHECK(warned);
		// less than 10 seconds of recording: no measured figure yet
		in.recording_seconds = 4;
		CHECK(std::fabs(build_doctor_section(in).disk_kb_per_s - 3072.0) > 100.0);
	}
	{
		DoctorInput in = base_input(); // nothing ticked, or ticks of another scene collection
		Section s = build_doctor_section(in);
		CHECK(s.workloads.empty() && s.disk_kb_per_s == 0);
		CHECK_STR(s.state, "Nothing is ticked in the NTJ Capture settings.");
		in.not_found = 2;
		s = build_doctor_section(in);
		CHECK_STR(s.state, "Nothing is ticked for this scene collection.");
		CHECK(!s.notes.empty() && s.notes[0].text.find("2 ticked items are not in this scene collection") == 0);
		CHECK(parse_section(section_to_json(s), "capture").ok);
	}
	{
		DoctorInput in = base_input(); // ticks of another scene collection are not "missing items"
		in.foreign = 3;
		Section s = build_doctor_section(in);
		CHECK_STR(s.state, "Nothing is ticked for this scene collection.");
		CHECK(!s.notes.empty() && s.notes[0].text.find("3 ticks belong to another scene collection") == 0);
		CHECK(s.notes[0].text.find("not in this scene collection") == std::string::npos);
		in.files.push_back(cam("Cam 1", 1280, 720)); // something is ticked here: the other ticks are not mentioned
		s = build_doctor_section(in);
		for (const Note &n : s.notes)
			CHECK(n.text.find("another scene collection") == std::string::npos);
	}
	{
		DoctorInput in = base_input(); // the multiview is a file, but nothing that was ticked
		DoctorFile mv = cam("Multiview", 1920, 1080);
		mv.canvas = mv.multiview = true;
		in.files.push_back(mv);
		Section s = build_doctor_section(in);
		CHECK_STR(s.state, "Nothing is ticked in the NTJ Capture settings. Only the multiview would be recorded.");
		CHECK(!s.workloads.empty() && s.disk_kb_per_s > 0);
		in.foreign = 3;
		s = build_doctor_section(in);
		CHECK_STR(s.state, "Nothing is ticked for this scene collection. Only the multiview would be recorded.");
		CHECK(!s.notes.empty() && s.notes[0].text.find("3 ticks belong to another scene collection") == 0);
		in.files.insert(in.files.begin(), cam("Cam 1", 1280, 720));
		s = build_doctor_section(in);
		CHECK_STR(s.state, "1 item is ticked, and the multiview; not recording now.");
		in.recording = true;
		in.files[1].recording = in.files[1].losing = true;
		s = build_doctor_section(in);
		CHECK(!s.notes.empty() && s.notes[0].text.find("untick 'Record the multiview' first, then some cameras") != std::string::npos);
	}
	{
		DoctorInput in = base_input(); // 8 cameras on 2 cores, 4 threads: the plugin's own figure, not the doctor's estimate
		for (int i = 0; i < 8; i++)
			in.files.push_back(cam(("Cam " + std::to_string(i)).c_str(), 1280, 720));
		in.cpu_logical = 4;
		in.cpu_physical = 2;
		Section s = build_doctor_section(in);
		bool warned = false;
		for (const Note &n : s.notes)
			warned = warned || (n.level == Level::Warning && n.text.find("8 files are encoded by the processor (x264): about 2.6 of a core") == 0 &&
					    n.text.find("too much for this PC") != std::string::npos);
		CHECK(warned);
		in.files.resize(7); // the multiview is what to leave out first
		in.files.push_back(cam("Multiview", 1920, 1080));
		in.files.back().canvas = in.files.back().multiview = true;
		s = build_doctor_section(in);
		warned = false;
		for (const Note &n : s.notes)
			warned = warned || (n.level == Level::Warning && n.text.find("too much for this PC: in the NTJ Capture settings, untick 'Record the multiview' first") != std::string::npos);
		CHECK(warned);
		in.files.resize(2); // two cameras are only an advice
		s = build_doctor_section(in);
		bool advice = false;
		for (const Note &n : s.notes)
			advice = advice || (n.level == Level::Advice && n.text.find("2 files are encoded by the processor") == 0 && n.text.find("too much") == std::string::npos);
		CHECK(advice);
		in.files.resize(1); // one file says nothing
		s = build_doctor_section(in);
		for (const Note &n : s.notes)
			CHECK(n.text.find("encoded by the processor") == std::string::npos);
		CHECK(std::fabs(x264_cores(1280, 720, 30) - 0.33) < 0.001 && x264_cores(1920, 1080, 30) > 0.7);
	}
	{
		DoctorInput in = base_input(); // a file that ended while it lost pictures is "lost earlier", not "lost now"
		DoctorFile f = cam("Cam 1", 1280, 720);
		f.losing = true;
		f.ever_lost = true;
		f.recording = false;
		in.files.push_back(f);
		in.recording = true;
		Section s = build_doctor_section(in);
		for (const Note &n : s.notes)
			CHECK(n.text.find("PICTURES ARE LOST in the file of") == std::string::npos);
		CHECK_STR(s.state, "1 item is ticked; not recording now.");
	}
	{
		DoctorInput in = base_input(); // more than 8 ticked: 8 are counted, and a camera that sends nothing yet gets a guess
		for (int i = 0; i < 10; i++)
			in.files.push_back(cam(("Cam " + std::to_string(i)).c_str(), 0, 0));
		Section s = build_doctor_section(in);
		const Workload *e = find_work(s, Kind::Encode);
		CHECK(e && e->count == 8 && e->width == 1280 && e->height == 720);
		CHECK_STR(s.state, "8 items are ticked; not recording now.");
		ParseResult r = parse_section(section_to_json(s), "capture");
		CHECK(r.ok && r.problems.empty());
	}
	// the estimate: six steps of the quantizer halve the picture part, and own sound adds to the sound
	const double a = estimate_file_kb_per_s(1280, 720, 30, 21, false), b = estimate_file_kb_per_s(1280, 720, 30, 27, false);
	CHECK(a > 600 && a < 800 && b < a * 0.6);
	CHECK(estimate_file_kb_per_s(1280, 720, 30, 21, true) > a + 10);
}

// ---- the side panel

static PanelItem panel_item(const char *name, ItemState state = ItemState::Recording)
{
	PanelItem it;
	it.name = name;
	it.state = state;
	if (state == ItemState::Recording) {
		it.encoder = "obs_x264";
		it.codec = "h264";
	}
	it.slots = 100;
	it.bytes = 1024 * 1024;
	return it;
}
static PanelFacts recording_facts()
{
	PanelFacts f;
	f.active = true;
	f.session = 1;
	f.seconds = 3723;
	f.free_bytes = 100LL * 1024 * 1024 * 1024;
	f.items = {panel_item("Camera left"), panel_item("Camera right")};
	return f;
}
static bool has(const char *text, const char *part) { return std::strstr(text, part) != nullptr; }
static ntj_panel_state shown(const PanelFacts &f)
{
	DiskTime disk;
	return panel_state(f, disk);
}

static void panel_idle()
{
	PanelFacts f;
	ntj_panel_state s = shown(f);
	CHECK_EQ(s.size, (uint32_t)sizeof(s));
	CHECK_STR(s.headline, "Not recording");
	CHECK_STR(s.note, "Disk time is shown while recording");
	CHECK(s.level == NTJ_NEUTRAL && s.can_start == 1 && s.can_stop == 0 && s.row_count == 0);
	CHECK(!s.warning[0] && !s.summary[0]);

	// why the last recording did not start: in red, without the folder
	f.message = "Cannot create the folder D:/John's videos/2026-12-27 09.55.12";
	s = shown(f);
	CHECK(s.level == NTJ_BAD && s.can_start == 1);
	CHECK_STR(s.warning, "Cannot create the folder (hidden)");
	f.message = "Cannot write in the folder //nas/video/2026-12-27 09.55.12";
	CHECK_STR(shown(f).warning, "Cannot write in the folder (hidden)");

	f.message.clear();
	f.save_failed = true;
	s = shown(f);
	CHECK(s.level == NTJ_WARN && has(s.warning, "cannot be saved"));
}

static void panel_recording()
{
	PanelFacts f = recording_facts();
	ntj_panel_state s = shown(f);
	CHECK_STR(s.headline, "RECORDING");
	CHECK(s.level == NTJ_GOOD && s.can_start == 0 && s.can_stop == 1 && s.row_count == 2);
	CHECK_STR(s.summary, "Time 1:02:03, 2 of 2 files, 2.0 MB");
	CHECK_STR(s.note, "Disk time: measuring (100.00 GB free)");
	CHECK_STR(s.rows[0].name, "Camera left");
	CHECK_STR(s.rows[0].state, "Recording");
	CHECK_STR(s.rows[0].detail, "lost 0 of 100 pictures, obs_x264, 1.0 MB");
	CHECK(s.rows[0].level == NTJ_GOOD && !s.warning[0]);

	f.free_bytes = -1;
	CHECK_STR(shown(f).note, "Disk time: not known yet");

	f = recording_facts();
	f.preparing = true;
	s = shown(f);
	CHECK_STR(s.headline, "Starting");
	CHECK(s.level == NTJ_BUSY && s.can_stop == 1 && !s.summary[0]);

	f = recording_facts();
	for (PanelItem &it : f.items) {
		it.state = ItemState::Waiting;
		it.encoder.clear();
		it.slots = it.bytes = 0;
	}
	s = shown(f);
	CHECK_STR(s.headline, "Waiting for a picture");
	CHECK(s.level == NTJ_BUSY && s.rows[0].level == NTJ_BUSY);
	CHECK_STR(s.rows[0].state, "Waiting for a picture");
	CHECK_STR(s.rows[0].detail, "");

	// a note of the recording is something to look at
	f = recording_facts();
	f.note = "Not found in this scene collection: Old cam.";
	s = shown(f);
	CHECK(s.level == NTJ_WARN && has(s.warning, "Old cam"));
}

// The label for the codec: of each file that is recorded, and of no other.
static void panel_codec()
{
	PanelFacts f = recording_facts();
	f.items.push_back(panel_item("Camera three"));
	f.items[1].codec = "hevc";
	f.items[2].codec = "av1";
	ntj_panel_state s = shown(f);
	CHECK(s.codecs[0].kind == NTJ_CODEC_H264 && s.codecs[1].kind == NTJ_CODEC_H265 && s.codecs[2].kind == NTJ_CODEC_OTHER);
	CHECK_STR(s.codecs[0].name, "H.264");
	CHECK_STR(s.codecs[1].name, "H.265");
	CHECK_STR(s.codecs[2].name, "AV1");
	CHECK(s.codecs[3].kind == NTJ_CODEC_NONE);
	for (ItemState state : {ItemState::Waiting, ItemState::Ended, ItemState::Failed}) {
		f.items[1].state = state;
		CHECK(shown(f).codecs[1].kind == NTJ_CODEC_NONE);
	}
}

static void panel_trouble()
{
	PanelFacts f = recording_facts();
	f.items[1].silent = true;
	f.items[1].silent_since = "10:02:11";
	ntj_panel_state s = shown(f);
	CHECK_STR(s.headline, "RECORDING");
	CHECK_STR(s.rows[1].state, "NO PICTURE since 10:02:11");
	CHECK(s.rows[1].level == NTJ_BAD && s.level == NTJ_WARN);
	CHECK_STR(s.warning, "NO PICTURE from Camera right");

	f = recording_facts();
	f.items[0].losing = f.items[0].ever_lost = true;
	f.items[0].percent = 12.4;
	f.items[0].lost = 12;
	s = shown(f);
	CHECK_STR(s.rows[0].state, "PICTURES ARE LOST 12%");
	CHECK(s.rows[0].level == NTJ_BAD && s.level == NTJ_WARN && has(s.warning, "PICTURES ARE LOST: the processor is too slow"));
	CHECK(has(s.rows[0].detail, "lost 12 of 100"));
	f.items[0].cannot_convert = true;
	s = shown(f);
	CHECK(has(s.warning, "cannot convert") && !has(s.warning, "too slow"));

	f.items[0].losing = false; // earlier, not now
	s = shown(f);
	CHECK_STR(s.rows[0].state, "Recording, pictures were lost");
	CHECK(s.rows[0].level == NTJ_WARN && s.level == NTJ_WARN && !s.warning[0]);

	f = recording_facts();
	f.items[0].state = ItemState::Ended;
	f.items[0].reason = "the source was deleted";
	f.items[0].encoder.clear();
	s = shown(f);
	CHECK_STR(s.rows[0].state, "Ended early");
	CHECK_STR(s.rows[0].detail, "the source was deleted, lost 0 of 100 pictures, 1.0 MB");
	CHECK(s.rows[0].level == NTJ_BAD && s.level == NTJ_WARN);
	CHECK_STR(s.warning, "1 of 2 files are not being recorded");
	CHECK(has(s.summary, "1 of 2 files"));

	// an error of OBS can name the file
	f.items[1].state = ItemState::Failed;
	f.items[1].reason = "the file did not start: cannot open 'C:/Users/x/Videos/day/Camera right.mp4'";
	f.items[1].slots = f.items[1].bytes = 0;
	s = shown(f);
	CHECK_STR(s.headline, "Not recording");
	CHECK(s.level == NTJ_BAD && has(s.warning, "2 of 2 files"));
	CHECK_STR(s.rows[1].state, "Failed");
	CHECK_STR(s.rows[1].detail, "the file did not start: cannot open '(hidden)'");

	// a camera that is named after its address
	f = recording_facts();
	f.items[0].name = "rtsp://admin:pw@192.0.2.5/stream";
	s = shown(f);
	CHECK_STR(s.rows[0].name, "(hidden)");
}

static void panel_disk()
{
	PanelFacts f = recording_facts();
	// 2 files of 1 MB, then 1 MB more in each second
	auto at = [&](DiskTime &disk, double second, uint64_t mb, uint64_t free_mb_over_reserve) {
		f.seconds = second;
		f.items[0].bytes = mb * 1024 * 1024;
		f.items[1].bytes = 0;
		f.free_bytes = (int64_t)(kDiskReserve + free_mb_over_reserve * 1024 * 1024);
		return panel_state(f, disk);
	};
	DiskTime disk;
	at(disk, 0, 1, 7200);
	ntj_panel_state s = at(disk, 9, 10, 7200);
	CHECK(has(s.note, "measuring") && s.level == NTJ_GOOD);
	s = at(disk, 10, 11, 7200); // 7200 MB at 1 MB/s
	CHECK(has(s.note, "Disk time left: about 2 h 0 min (") && s.level == NTJ_GOOD && !s.warning[0]);
	s = at(disk, 11, 12, 1700);
	CHECK(s.level == NTJ_GOOD && has(s.note, "about 28 min"));
	CHECK(has(s.warning, "The disk is nearly full: 28 min of recording left"));
	s = at(disk, 12, 13, 500);
	CHECK(s.level == NTJ_BAD && has(s.warning, "8 min of recording left"));
	s = at(disk, 13, 14, 200000); // no "about" before a text that is no figure
	CHECK(has(s.note, "Disk time left: more than 48 h (") && s.level == NTJ_GOOD && !s.warning[0]);
	s = at(disk, 14, 15, 30);
	CHECK(has(s.note, "Disk time left: less than 1 min (") && s.level == NTJ_BAD);
}

static void disk_time()
{
	const int64_t free = (int64_t)(kDiskReserve + 1000000);
	DiskTime d;
	CHECK(d.update(1, 0, 0, free) < 0);
	CHECK(d.update(1, 5, 500, free) < 0);      // too short a time
	CHECK_EQ(d.update(1, 10, 1000, free), 10000.0); // 100 bytes a second
	// only the last minute counts: the files grow ten times as fast now
	for (int t = 11; t <= 130; t++)
		d.update(1, t, 1000 + (uint64_t)(t - 10) * 1000, free);
	CHECK_EQ(d.update(1, 131, 122000, free), 1000.0);
	CHECK(d.update(1, 132, 123000, -1) < 0);                           // the free space is not known
	CHECK_EQ(d.update(1, 133, 124000, (int64_t)kDiskReserve), 0.0); // nothing left above the reserve
	CHECK_EQ(d.update(1, 134, 125000, 0), 0.0);
	// another recording, and a figure that went back, start again
	CHECK(d.update(2, 200, 200000, free) < 0);
	CHECK_EQ(d.update(2, 210, 201000, free), 10000.0);
	CHECK(d.update(2, 220, 5, free) < 0);
	// files that do not grow say nothing
	DiskTime still;
	still.update(1, 0, 700, free);
	CHECK(still.update(1, 30, 700, free) < 0);
	// a panel that nobody saw for ten minutes: the whole time counts, no new measuring
	DiskTime hidden;
	hidden.update(1, 0, 0, free);
	CHECK_EQ(hidden.update(1, 600, 60000, free), 10000.0);
}

static void panel_finishing()
{
	PanelFacts f = recording_facts();
	f.active = false;
	f.finishing = 1;
	for (PanelItem &it : f.items) {
		it.state = ItemState::Ended;
		it.reason = "stopped";
		it.encoder.clear();
	}
	f.items[1].ever_lost = true;
	ntj_panel_state s = shown(f);
	CHECK_STR(s.headline, "Finishing the files");
	CHECK(s.level == NTJ_BUSY && s.can_start == 1 && s.can_stop == 0 && !s.warning[0]);
	CHECK_STR(s.summary, "2.0 MB written");
	CHECK_STR(s.rows[0].state, "Stopped");
	CHECK(s.rows[0].level == NTJ_NEUTRAL && s.rows[1].level == NTJ_WARN);
	CHECK_STR(s.rows[1].state, "Stopped, pictures were lost");

	f.stuck = true;
	s = shown(f);
	CHECK(s.level == NTJ_BAD && has(s.warning, "the disk does not answer"));

	// a new recording next to files that are still being finished
	f = recording_facts();
	f.finishing = 1;
	s = shown(f);
	CHECK_STR(s.headline, "RECORDING");
	CHECK(s.level == NTJ_GOOD && has(s.summary, "still being finished"));
	f.stuck = true;
	s = shown(f);
	CHECK(s.level == NTJ_BAD && has(s.warning, "the disk does not answer"));
}

static void panel_limits()
{
	PanelFacts f = recording_facts();
	f.items.clear();
	for (int i = 0; i < 9; i++)
		f.items.push_back(panel_item("Cam"));
	f.items[0].name = std::string(126, 'a') + "\xC3\xA9\xC3\xA9"; // cut before the character, not inside it
	f.message.assign(2000, 'x');
	ntj_panel_state s = shown(f);
	CHECK_EQ(s.row_count, (uint32_t)NTJ_PANEL_ROWS);
	CHECK_STR(s.rows[0].name, std::string(126, 'a'));
	f.active = false;
	f.items.clear();
	s = shown(f);
	CHECK_EQ(std::strlen(s.warning), sizeof(s.warning) - 1);
}

static void test_multiview_layout()
{
	const float w = 1920, h = 1080;
	const size_t scenes[] = {8, 8, 8, 8, 24, 18, 8, 9, 16, 25}; // by OBS's number of the layout; 6 has 4 in OBS
	for (int kind = -1; kind <= 11; kind++) {
		const MultiviewGrid g = multiview_grid(kind, w, h);
		const bool known = kind >= 0 && kind <= 9;
		CHECK(g.scenes.size() == (known ? scenes[kind] : 8));
		CHECK(g.scenes.size() >= kMinScenes);
		CHECK(g.main == !(kind >= 7 && kind <= 9));
		std::vector<Rect> all = g.scenes;
		if (g.main) {
			all.push_back(g.preview);
			all.push_back(g.program);
		}
		for (size_t i = 0; i < all.size(); i++) {
			const Rect &a = all[i];
			CHECK(a.x >= -0.1f && a.y >= -0.1f && a.x + a.w <= w + 0.1f && a.y + a.h <= h + 0.1f);
			CHECK(std::fabs(a.w / a.h - w / h) < 0.01f); // no picture is stretched
			for (size_t k = i + 1; k < all.size(); k++) {
				const Rect &b = all[k];
				CHECK(a.x + a.w <= b.x + 0.1f || b.x + b.w <= a.x + 0.1f || a.y + a.h <= b.y + 0.1f || b.y + b.h <= a.y + 0.1f);
			}
		}
	}
	const Rect in = inside_frame({10, 20, 100, 50}, 6);
	CHECK(in.x == 16 && in.y == 26 && in.w == 88 && in.h == 38);
	CHECK(box_of(true, true) == Box::Live && box_of(false, true) == Box::Selected && box_of(false, false) == Box::None);
}

int main()
{
	test_multiview_layout();
	file_names();
	unique_names();
	sizes();
	sizes_short_side();
	rates();
	encoders();
	disk();
	texts();
	folders();
	guard();
	guard_baseline();
	streams_of_others();
	loss_watch();
	handover_loss();
	loss_meter_camera();
	loss_meter_canvas();
	loss_meter_whole_file();
	files_that_cannot_be_written();
	late_draws();
	message_holds();
	boxes_and_messages();
	doctor_section();
	kernels();
	sound_window();
	panel_idle();
	panel_recording();
	panel_codec();
	panel_trouble();
	panel_disk();
	disk_time();
	panel_finishing();
	panel_limits();
	std::printf("%d checks passed, %d failed\n", check::passes(), check::failures());
	return check::failures() ? 1 : 0;
}
