// The texts of the side panel: cut at a character, and no address or full path in them. And where its file can be.
#include <cstring>
#include <string>

#include "../panel_path.hpp"
#include "../panel_text.hpp"
#include "check.hpp"

using ntj::dock::codec_label;
using ntj::dock::hand_over;
using ntj::dock::hide_private;
using ntj::dock::put;

static std::string cut(const std::string &text, size_t n)
{
	std::string buf(n + 4, '#');
	put(buf.data(), n, text);
	DOCK_CHECK(buf[n] == '#'); // nothing behind the field is touched
	return std::string(buf.c_str());
}

static void test_panel_path()
{
	using ntj::dock::panel_path;
	auto files = [](const char *plugin) {
		std::string all;
		for (const std::string &f : panel_path(plugin).files)
			all += f + "|";
		return all;
	};
	DOCK_CHECK(files("C:/ProgramData/obs-studio/plugins/a-b/a-b.dll") ==
		   "C:/ProgramData/obs-studio/plugins/a-b/a-b-panel.dll|C:/ProgramData/obs-studio/plugins/a-b/a-b/a-b-panel.dll|");
	DOCK_CHECK(files("..\\plugins\\ab.dll") == "..\\plugins\\ab-panel.dll|..\\plugins\\ab/ab-panel.dll|");
	DOCK_CHECK(files("/usr/lib/x86_64-linux-gnu/obs-plugins/ab.so") ==
		   "/usr/lib/x86_64-linux-gnu/obs-plugins/ab-panel.so|/usr/lib/x86_64-linux-gnu/obs-plugins/ab/ab-panel.so|");
	// macOS: a dot in a folder is not the ending of the file
	DOCK_CHECK(files("/Users/a/plugins/ab.plugin/Contents/MacOS/ab") ==
		   "/Users/a/plugins/ab.plugin/Contents/MacOS/ab-panel|/Users/a/plugins/ab.plugin/Contents/MacOS/ab/ab-panel|");
	DOCK_CHECK(panel_path("/x.y/ab").module == "ab" && panel_path("/x/ab.so").module == "ab" && panel_path("ab.so").module == "ab");
	DOCK_CHECK(files("ab.so") == "ab-panel.so|ab/ab-panel.so|");
	DOCK_CHECK(files("") == "" && files("/usr/lib/") == "" && files("/usr/.so") == "");
}

int main()
{
	test_panel_path();
	// put
	DOCK_CHECK(cut("abc", 8) == "abc");
	DOCK_CHECK(cut("abcdefgh", 8) == "abcdefg");
	DOCK_CHECK(cut("abcdefg", 8) == "abcdefg");
	DOCK_CHECK(cut("", 8) == "");
	DOCK_CHECK(cut("abc", 1) == "");
	DOCK_CHECK(cut("ab\xC3\xA9", 4) == "ab");            // the two bytes of an e with an accent stay together
	DOCK_CHECK(cut("ab\xC3\xA9", 5) == "ab\xC3\xA9");
	DOCK_CHECK(cut("a\xF0\x9F\x98\x80z", 5) == "a");     // a character of four bytes
	DOCK_CHECK(cut("a\xF0\x9F\x98\x80z", 6) == "a\xF0\x9F\x98\x80");
	DOCK_CHECK(cut(std::string("ab\0cd", 5), 8) == "ab");
	char untouched = 'x';
	put(&untouched, 0, "abc");
	DOCK_CHECK(untouched == 'x');
	char field[4];
	put(field, "abcdef");
	DOCK_CHECK(std::strcmp(field, "abc") == 0);

	// hide_private: addresses
	DOCK_CHECK(hide_private("Cannot reach rtmp://live.example.com:1935/app now") == "Cannot reach (hidden) now");
	DOCK_CHECK(hide_private("rtmps://a.example.com/live2") == "(hidden)");
	DOCK_CHECK(hide_private("(https://example.com/x?key=abc).") == "((hidden)).");
	DOCK_CHECK(hide_private("see http://example.com, then stop") == "see (hidden), then stop");
	DOCK_CHECK(hide_private("The server must start with rtmp:// or rtmps://") ==
		   "The server must start with rtmp:// or rtmps://");
	DOCK_CHECK(hide_private("srt://a.example.com rist://b") == "(hidden) (hidden)");
	// paths
	DOCK_CHECK(hide_private("Cannot write C:\\Users\\someone\\My Videos\\a.mkv: no room") ==
		   "Cannot write (hidden): no room");
	DOCK_CHECK(hide_private("folder D:/rec is full") == "folder (hidden)");
	DOCK_CHECK(hide_private("Failed: \"E:\\a b\\c\" gone") == "Failed: \"(hidden)\" gone");
	DOCK_CHECK(hide_private("\\\\server\\share\\file.mkv: gone") == "(hidden): gone");
	DOCK_CHECK(hide_private("open /home/someone/a.png failed") == "open (hidden)");
	DOCK_CHECK(hide_private("/media/disk/x: full") == "(hidden): full");
	DOCK_CHECK(hide_private("path=/a/b") == "path=(hidden)");
	DOCK_CHECK(hide_private("Cannot create the folder //nas/video/2026-12-27 09.55.12") ==
		   "Cannot create the folder (hidden)");
	DOCK_CHECK(hide_private("//nas/video: gone") == "(hidden): gone");
	DOCK_CHECK(hide_private("Cannot write in D:/John's videos/day one") == "Cannot write in (hidden)");
	DOCK_CHECK(hide_private("Cannot write in /home/o'neil/x") == "Cannot write in (hidden)");
	DOCK_CHECK(hide_private("open 'D:/John's videos/a.mp4' failed") == "open '(hidden)' failed");
	DOCK_CHECK(hide_private("'/a/b', '/c/d'.") == "'(hidden)', '(hidden)'.");
	// what is not an address or a path stays
	for (const char *keep : {"1080x1920, 30 fps, x264 (software)", "Stills: Top picture: not a PNG/JPEG file",
				 "30 / 2 and/or 60000/1001", "Stopped: 3/4 of it", "a / b", "Lost 5 of 100 (5 %)",
				 "No connection. Check the internet and the server address.", "Since 12:30", "/", "C:",
				 "A: B", "a // b", "see //  here", ""})
		DOCK_CHECK(hide_private(keep) == keep);

	// the codec as OBS names it
	struct {
		const char *obs, *name;
		int kind;
	} const codecs[] = {{"h264", "H.264", NTJ_CODEC_H264}, {"hevc", "H.265", NTJ_CODEC_H265},
			    {"h265", "H.265", NTJ_CODEC_H265}, {"av1", "AV1", NTJ_CODEC_OTHER},
			    {"prores", "PRORES", NTJ_CODEC_OTHER}, {"", "", NTJ_CODEC_NONE}, {"/\n", "", NTJ_CODEC_NONE}};
	for (const auto &c : codecs) {
		const ntj_panel_codec label = codec_label(c.obs);
		DOCK_CHECK(label.kind == c.kind && std::string(label.name) == c.name);
	}
	DOCK_CHECK(std::string(codec_label(std::string(100, 'x')).name).size() == sizeof(ntj_panel_codec::name) - 1);

	// a panel of any age: nothing is written behind the room that it has
	ntj_panel_state full = {};
	full.size = sizeof(full);
	full.row_count = 1;
	put(full.rows[7].detail, "the last row");
	full.codecs[0] = codec_label("hevc");
	for (const uint32_t room : {NTJ_PANEL_STATE_FIRST, (uint32_t)sizeof(full)}) {
		ntj_panel_state got = {};
		got.size = room;
		DOCK_CHECK(hand_over(full, &got) == 1);
		DOCK_CHECK(got.size == room && got.row_count == 1 && std::string(got.rows[7].detail) == "the last row");
		DOCK_CHECK(got.codecs[0].kind == (room == sizeof(full) ? NTJ_CODEC_H265 : NTJ_CODEC_NONE));
	}
	{
		struct {
			ntj_panel_state state;
			char behind[8];
		} newer = {};
		newer.state.size = sizeof(newer);
		DOCK_CHECK(hand_over(full, &newer.state) == 1);
		DOCK_CHECK(newer.state.size == sizeof(full) && newer.behind[0] == 0);
		newer.state.size = NTJ_PANEL_STATE_FIRST - 1;
		DOCK_CHECK(hand_over(full, &newer.state) == 0);
	}

	return dock_check::result("panel_text_test");
}
