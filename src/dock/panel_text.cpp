#include "panel_text.hpp"

#include <cstring>

namespace ntj {
namespace dock {

void put(char *dst, size_t n, const std::string &text)
{
	if (!n)
		return;
	size_t len = text.find('\0');
	if (len == std::string::npos)
		len = text.size();
	if (len > n - 1) {
		len = n - 1;
		// not inside a character: its following bytes are 10xxxxxx
		while (len > 0 && ((unsigned char)text[len] & 0xC0) == 0x80)
			len--;
	}
	std::memcpy(dst, text.data(), len);
	dst[len] = 0;
}

static bool is_letter(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static bool is_alnum(char c)
{
	return is_letter(c) || (c >= '0' && c <= '9');
}

static bool is_space(char c)
{
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

// What can stand in front of a path: the start, a space, a quote, a bracket, "=" or ":".
static bool opens_path(const std::string &t, size_t i)
{
	return i == 0 || is_space(t[i - 1]) || std::strchr("\"'(<[=:,;", t[i - 1]) != nullptr;
}

// The end of the path that begins at `start`, looked for from `i`. A file name may hold a ' ("John's videos"), so
// that only ends a path which a ' opened.
static size_t end_of_path(const std::string &t, size_t start, size_t i)
{
	const bool quoted = start > 0 && t[start - 1] == '\'';
	for (; i < t.size() && !std::strchr("\"<>|*?:\r\n", t[i]); i++) {
		if (quoted && t[i] == '\'' && (i + 1 == t.size() || std::strchr(" \t\r\n.,;:)]}", t[i + 1])))
			break;
	}
	return i;
}

std::string hide_private(const std::string &text)
{
	static const char *kHidden = "(hidden)";
	std::string out;
	size_t done = 0; // text before this is in `out`
	auto hide = [&](size_t from, size_t to) {
		out.append(text, done, from - done);
		out += kHidden;
		done = to;
	};
	for (size_t i = 0; i < text.size(); i++) {
		if (i < done)
			continue;
		const char c = text[i];
		const char next = i + 1 < text.size() ? text[i + 1] : 0;
		const char third = i + 2 < text.size() ? text[i + 2] : 0;
		if (c == ':' && next == '/' && third == '/') {
			size_t from = i;
			while (from > done && (is_alnum(text[from - 1]) || std::strchr("+.-", text[from - 1])))
				from--;
			size_t to = i + 3;
			while (to < text.size() && !is_space(text[to]) && text[to] != '"' && text[to] != '\'')
				to++;
			// "rtmp://" with nothing behind it names no server
			if (from < i && to > i + 3) {
				while (to > i + 4 && std::strchr(".,;:)]>", text[to - 1]))
					to--;
				hide(from, to);
			}
			continue;
		}
		if (is_letter(c) && next == ':' && (third == '\\' || third == '/') && (i == 0 || !is_alnum(text[i - 1]))) {
			hide(i, end_of_path(text, i, i + 3));
			continue;
		}
		if (c == '\\' && next == '\\' && third && !is_space(third)) {
			hide(i, end_of_path(text, i, i + 2));
			continue;
		}
		// a network folder written with "/": "//server/share". Not the "//" of an address without a server.
		if (c == '/' && next == '/' && third && !is_space(third) && !std::strchr("/\"'<>|*?:", third) &&
		    opens_path(text, i) && (i == 0 || text[i - 1] != ':')) {
			hide(i, end_of_path(text, i, i + 2));
			continue;
		}
		// two parts at least, so that "a / b", "30/1" and "and/or" stay
		if (c == '/' && next && next != '/' && !is_space(next) && opens_path(text, i)) {
			const size_t to = end_of_path(text, i, i + 1);
			const size_t second = text.find('/', i + 1);
			if (second != std::string::npos && second < to) {
				hide(i, to);
				continue;
			}
		}
	}
	out.append(text, done, std::string::npos);
	return out;
}

} // namespace dock
} // namespace ntj
