#include "text.hpp"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <vector>

namespace ntj::doctor {

namespace {

// Length of the valid UTF-8 sequence at s[i], or 0.
size_t seq_len(const std::string &s, size_t i)
{
	unsigned char c = static_cast<unsigned char>(s[i]);
	size_t n;
	unsigned cp;
	if (c < 0x80)
		return 1;
	if (c >= 0xC2 && c <= 0xDF) {
		n = 2;
		cp = c & 0x1F;
	} else if (c >= 0xE0 && c <= 0xEF) {
		n = 3;
		cp = c & 0x0F;
	} else if (c >= 0xF0 && c <= 0xF4) {
		n = 4;
		cp = c & 0x07;
	} else {
		return 0;
	}
	if (i + n > s.size())
		return 0;
	for (size_t k = 1; k < n; k++) {
		unsigned char d = static_cast<unsigned char>(s[i + k]);
		if ((d & 0xC0) != 0x80)
			return 0;
		cp = (cp << 6) | (d & 0x3F);
	}
	if ((n == 3 && cp < 0x800) || (n == 4 && (cp < 0x10000 || cp > 0x10FFFF)))
		return 0;
	if (cp >= 0xD800 && cp <= 0xDFFF)
		return 0;
	return n;
}

bool is_space(char c)
{
	return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

std::string lower(std::string s)
{
	for (char &c : s)
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return s;
}

bool is_digit(char c)
{
	return c >= '0' && c <= '9';
}

bool is_alpha(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool is_hex(char c)
{
	return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

// Words that announce a value that must stay private.
bool private_word(const std::string &w)
{
	static const char *words[] = {"key",      "streamkey", "password", "passwd",   "pwd",      "token",   "secret",
				      "ssid",     "wifi",      "wi-fi",    "user",     "username", "hostname", "host",
				      "computer", "login",     "account",  "apikey",   "api-key",  "passphrase"};
	std::string l = lower(w);
	for (const char *p : words) {
		if (l == p)
			return true;
	}
	return false;
}

// Is this word an IPv4 address (four numbers up to 255, maybe with :port)?
bool is_ipv4(const std::string &w)
{
	size_t i = 0;
	int groups = 0;
	while (i < w.size()) {
		size_t start = i;
		int v = 0;
		while (i < w.size() && is_digit(w[i]) && i - start < 4) {
			v = v * 10 + (w[i] - '0');
			i++;
		}
		if (i == start || i - start > 3 || v > 255)
			return false;
		groups++;
		if (groups == 4)
			return i == w.size() || w[i] == ':' || w[i] == '/';
		if (i >= w.size() || w[i] != '.')
			return false;
		i++;
	}
	return false;
}

bool is_ipv6(const std::string &w)
{
	std::string t = w;
	if (!t.empty() && t.front() == '[')
		t.erase(0, 1);
	size_t colons = 0;
	bool dbl = false;
	if (t.size() < 3)
		return false;
	for (size_t i = 0; i < t.size(); i++) {
		char c = t[i];
		if (c == ':') {
			colons++;
			if (i + 1 < t.size() && t[i + 1] == ':')
				dbl = true;
		} else if (c == ']' && i + 1 <= t.size()) {
			break;
		} else if (!is_hex(c) && c != '.') {
			return false;
		}
	}
	return dbl || colons >= 5;
}

bool has_scheme(const std::string &w)
{
	size_t p = w.find("://");
	if (p == std::string::npos || p == 0 || p > 10)
		return false;
	for (size_t i = 0; i < p; i++) {
		if (!is_alpha(w[i]) && w[i] != '+')
			return false;
	}
	return true;
}

// A token of letters and digits that looks like a key: long, with both.
bool looks_like_key(const std::string &w)
{
	if (w.size() < 24)
		return false;
	bool digit = false, letter = false;
	for (char c : w) {
		if (is_digit(c))
			digit = true;
		else if (is_alpha(c))
			letter = true;
		else if (c != '_' && c != '-' && c != '=' && c != '+' && c != '/' && c != '?' && c != '&' && c != '.' && c != '%' &&
			 c != ':' && c != '~' && c != '!')
			return false; // Instagram keys carry ? and & inside
	}
	return digit && letter;
}

bool looks_like_email(const std::string &w)
{
	size_t at = w.find('@');
	if (at == std::string::npos || at == 0)
		return false;
	return w.find('.', at) != std::string::npos && w.find('.', at) + 1 < w.size();
}

// "C:\Users\name\x" and "C:\anything" become "C:\...".
bool is_windows_path(const std::string &w)
{
	return w.size() >= 3 && is_alpha(w[0]) && w[1] == ':' && (w[2] == '\\' || w[2] == '/');
}

// "/home/bob/x" becomes "/home/[user]/x"; so does "/Users/bob/x".
std::string clean_posix_home(const std::string &w)
{
	static const char *homes[] = {"/home/", "/Users/"};
	for (const char *h : homes) {
		size_t p = w.find(h);
		if (p == std::string::npos)
			continue;
		size_t name = p + std::string(h).size();
		size_t end = w.find('/', name);
		return w.substr(0, name) + "[user]" + (end == std::string::npos ? std::string() : w.substr(end));
	}
	return w;
}

// An address that sits inside a word: "url=rtmp://host/key", "ip=192.168.1.20", "(10.0.0.2:8080)".
std::string hide_embedded_addresses(const std::string &w)
{
	std::string out;
	size_t i = 0;
	while (i < w.size()) {
		// scheme://...
		if (is_alpha(w[i]) && (i == 0 || !is_alpha(w[i - 1]))) {
			size_t k = i;
			while (k < w.size() && (is_alpha(w[k]) || w[k] == '+'))
				k++;
			if (k + 2 < w.size() && k - i <= 10 && w.compare(k, 3, "://") == 0) {
				size_t end = k + 3;
				while (end < w.size() && w[end] != '"' && w[end] != '\'' && w[end] != ')' && w[end] != ',' && w[end] != ';')
					end++;
				out += "[address]";
				i = end;
				continue;
			}
		}
		// 1.2.3.4 with an optional :port, not part of a longer number
		if (is_digit(w[i]) && (i == 0 || (!is_digit(w[i - 1]) && w[i - 1] != '.'))) {
			size_t k = i;
			int groups = 0;
			bool ok = true;
			while (ok && groups < 4) {
				size_t g = k;
				int v = 0;
				while (k < w.size() && is_digit(w[k]) && k - g < 4) {
					v = v * 10 + (w[k] - '0');
					k++;
				}
				if (k == g || k - g > 3 || v > 255) {
					ok = false;
					break;
				}
				groups++;
				if (groups < 4) {
					if (k < w.size() && w[k] == '.')
						k++;
					else
						ok = false;
				}
			}
			if (ok && !(k < w.size() && (is_digit(w[k]) || is_alpha(w[k]) || (w[k] == '.' && k + 1 < w.size() && is_digit(w[k + 1]))))) {
				if (k < w.size() && w[k] == ':') {
					size_t p = k + 1;
					while (p < w.size() && is_digit(w[p]))
						p++;
					k = p;
				}
				out += "[address]";
				i = k;
				continue;
			}
		}
		out += w[i++];
	}
	return out;
}

// Changes one word (no spaces inside). `after_private` is true when the word before it was "key" and so on.
std::string redact_word(const std::string &w, bool after_private)
{
	if (w.empty())
		return w;
	// Leading and trailing punctuation stays, so that "(rtmp://x)" becomes "([address])".
	size_t b = 0, e = w.size();
	while (b < e && (w[b] == '(' || w[b] == '"' || w[b] == '\'' || w[b] == ',' || w[b] == ';'))
		b++;
	while (e > b && (w[e - 1] == ')' || w[e - 1] == '"' || w[e - 1] == '\'' || w[e - 1] == ',' || w[e - 1] == ';' ||
			 w[e - 1] == '.'))
		e--;
	std::string lead = w.substr(0, b), core = w.substr(b, e - b), tail = w.substr(e);
	if (core.empty())
		return w;
	if (after_private)
		return lead + "[hidden]" + tail;

	// key=value without spaces
	size_t eq = core.find_first_of("=:");
	if (eq != std::string::npos && eq > 0 && eq + 1 < core.size() && !has_scheme(core) && !is_windows_path(core) &&
	    private_word(core.substr(0, eq)))
		return lead + core.substr(0, eq + 1) + "[hidden]" + tail;

	if (has_scheme(core) || is_ipv4(core) || is_ipv6(core))
		return lead + "[address]" + tail;
	if (looks_like_email(core))
		return lead + "[email]" + tail;
	if (is_windows_path(core)) {
		if (core.size() == 3 && tail.compare(0, 3, "...") == 0)
			return w; // already shortened by an earlier pass
		return lead + core.substr(0, 2) + "\\..." + tail;
	}
	if (looks_like_key(core))
		return lead + "[hidden]" + tail;
	return lead + clean_posix_home(hide_embedded_addresses(core)) + tail;
}

// Folders of a person can have spaces in them ("C:\Users\Budi\OneDrive - Gereja Contoh\Videos"), and nothing says
// where such a path ends. So a path is cut away from its start to the end of the text; a path in quotes ends at the
// closing quote. A little text after a path is lost, which is better than a folder name that is left in.
// A line break ends it too: a report is many lines, each one already cut by an earlier pass.
size_t path_end(const std::string &s, size_t start)
{
	if (start > 0 && s[start - 1] == '"') {
		size_t q = s.find('"', start);
		return q == std::string::npos ? s.size() : q;
	}
	if (start > 0 && s[start - 1] == '\'') {
		// A Windows folder or user name can hold an apostrophe (O'Brien). An apostrophe closes the path only when
		// what follows is the end of the line, a space or punctuation, and no path separator comes before the next
		// apostrophe or the end of the line. When in doubt the path goes on, that is, more is cut.
		size_t eol = s.find_first_of("\r\n", start);
		if (eol == std::string::npos)
			eol = s.size();
		for (size_t q = s.find('\'', start); q != std::string::npos && q < eol; q = s.find('\'', q + 1)) {
			if (q + 1 < eol && (is_alpha(s[q + 1]) || is_digit(s[q + 1]) || s[q + 1] == '\\' || s[q + 1] == '/' ||
					    static_cast<unsigned char>(s[q + 1]) >= 0x80))
				continue;
			size_t next = s.find('\'', q + 1);
			size_t stop = next == std::string::npos || next > eol ? eol : next;
			if (s.find_first_of("\\/", q + 1) < stop)
				continue;
			return q;
		}
		return eol;
	}
	size_t nl = s.find_first_of("\r\n", start);
	return nl == std::string::npos ? s.size() : nl;
}

// True when the "..." at `pos` is what an earlier pass left of a path, and not the start of a folder name.
bool shortened_at(const std::string &s, size_t pos)
{
	if (s.compare(pos, 3, "...") != 0)
		return false;
	size_t next = pos + 3;
	return next >= s.size() || !(is_alpha(s[next]) || is_digit(s[next]) || s[next] == '\\' || s[next] == '/');
}

std::string hide_paths(const std::string &in)
{
	std::string out;
	size_t i = 0;
	while (i < in.size()) {
		bool before_ok = i == 0 || !(is_alpha(in[i - 1]) || is_digit(in[i - 1]));
		// C:\ or C:/
		if (before_ok && i + 2 < in.size() && is_alpha(in[i]) && in[i + 1] == ':' && (in[i + 2] == '\\' || in[i + 2] == '/')) {
			if (shortened_at(in, i + 3)) {
				out += in.substr(i, 6); // shortened by an earlier pass
				i += 6;
				continue;
			}
			out += in.substr(i, 2) + "\\...";
			i = path_end(in, i);
			continue;
		}
		// \\server\share
		if (in[i] == '\\' && i + 2 < in.size() && in[i + 1] == '\\' && !is_space(in[i + 2]) && (i == 0 || in[i - 1] != '\\')) {
			if (shortened_at(in, i + 2)) {
				out += in.substr(i, 5); // shortened by an earlier pass
				i += 5;
				continue;
			}
			out += "\\\\...";
			i = path_end(in, i);
			continue;
		}
		// //server/share, as Qt writes a network path
		if (in[i] == '/' && i + 2 < in.size() && in[i + 1] == '/' && !is_space(in[i + 2]) && in[i + 2] != '/' &&
		    (i == 0 || (in[i - 1] != '/' && in[i - 1] != ':' && in[i - 1] != '\\' && !is_alpha(in[i - 1]) && !is_digit(in[i - 1])))) {
			if (shortened_at(in, i + 2)) {
				out += in.substr(i, 5); // shortened by an earlier pass
				i += 5;
				continue;
			}
			out += "//...";
			i = path_end(in, i);
			continue;
		}
		// /home/name/x and /Users/name/x
		if (in[i] == '/' && before_ok) {
			bool done = false;
			for (const char *h : {"/home/", "/Users/"}) {
				size_t n = std::char_traits<char>::length(h);
				if (in.compare(i, n, h) != 0)
					continue;
				done = true;
				if (in.compare(i + n, 6, "[user]") == 0) {
					out += in.substr(i, n);
					i += n;
					break;
				}
				out += std::string(h) + "[user]/...";
				i = path_end(in, i);
				break;
			}
			if (done)
				continue;
		}
		out += in[i++];
	}
	return out;
}

} // namespace

bool valid_utf8(const std::string &s)
{
	for (size_t i = 0; i < s.size();) {
		size_t n = seq_len(s, i);
		if (n == 0)
			return false;
		i += n;
	}
	return true;
}

std::string clean_text(const std::string &in, size_t max_bytes)
{
	std::string out;
	bool space = true; // swallows leading spaces
	for (size_t i = 0; i < in.size();) {
		size_t n = seq_len(in, i);
		char c = in[i];
		std::string piece;
		if (n == 0) {
			piece = " ";
			n = 1;
		} else if (n == 1) {
			unsigned char u = static_cast<unsigned char>(c);
			if (u < 0x20 || u == 0x7F)
				piece = " ";
			else if (c == '<')
				piece = "(";
			else if (c == '>')
				piece = ")";
			else
				piece = std::string(1, c);
		} else {
			piece = in.substr(i, n);
		}
		i += n;
		if (piece == " ") {
			if (space)
				continue;
			space = true;
		} else {
			space = false;
		}
		if (out.size() + piece.size() > max_bytes)
			break;
		out += piece;
	}
	while (!out.empty() && out.back() == ' ')
		out.pop_back();
	return out;
}

std::string redact(const std::string &in_text)
{
	const std::string in = hide_paths(in_text);
	// 0: nothing, 1: a word like "key" was seen, 2: the next word is its value
	int state = 0;
	std::string out;
	size_t i = 0;
	while (i < in.size()) {
		if (is_space(in[i])) {
			out += in[i++];
			continue;
		}
		size_t j = i;
		while (j < in.size() && !is_space(in[j]))
			j++;
		std::string word = in.substr(i, j - i);
		out += redact_word(word, state == 2);

		if (state == 2) {
			state = 0;
		} else if (state == 1 && (word == ":" || word == "=")) {
			state = 2;
		} else {
			std::string core = word;
			bool separator = false;
			while (!core.empty() && (core.back() == ':' || core.back() == '=')) {
				core.pop_back();
				separator = true;
			}
			if (private_word(core))
				state = separator ? 2 : 1;
			else
				state = 0;
		}
		i = j;
	}
	return out;
}

bool is_software_renderer(const std::string &adapter_name)
{
	std::string l = lower(adapter_name);
	static const char *phrases[] = {"basic render", "basic display", "llvmpipe", "softpipe", "swiftshader",
					"software rasterizer", "lavapipe", "gdi generic", "/software"};
	for (const char *p : phrases) {
		if (l.find(p) != std::string::npos)
			return true;
	}
	// WARP as a word of its own.
	for (size_t pos = l.find("warp"); pos != std::string::npos; pos = l.find("warp", pos + 1)) {
		bool before = pos == 0 || !is_alpha(l[pos - 1]);
		bool after = pos + 4 >= l.size() || !is_alpha(l[pos + 4]);
		if (before && after)
			return true;
	}
	return false;
}

std::string drive_of(const std::string &path)
{
	if (path.size() >= 2 && is_alpha(path[0]) && path[1] == ':')
		return std::string(1, static_cast<char>(std::toupper(static_cast<unsigned char>(path[0])))) + ":";
	// A network path, \\server\share or //server/share, is not a drive with a free space of its own.
	if (path.size() >= 2 && (path[0] == '\\' || path[0] == '/') && path[1] == path[0])
		return std::string();
	if (!path.empty() && path[0] == '/')
		return "/";
	return std::string();
}

std::string fmt_number(double v, int decimals)
{
	if (!std::isfinite(v))
		return "?";
	char buf[64];
	std::snprintf(buf, sizeof(buf), "%.*f", decimals, v);
	return buf;
}

std::string fmt_rate(double kbps)
{
	if (!std::isfinite(kbps) || kbps < 0)
		return "?";
	if (kbps >= 1000)
		return fmt_number(kbps / 1000.0, kbps >= 100000 ? 0 : 1) + " Mbps";
	return fmt_number(kbps, 0) + " kbps";
}

std::string fmt_size(double kb)
{
	if (!std::isfinite(kb) || kb < 0)
		return "?";
	if (kb >= 1e9)
		return fmt_number(kb / 1e9, 1) + " TB";
	if (kb >= 1e6)
		return fmt_number(kb / 1e6, 1) + " GB";
	if (kb >= 1e3)
		return fmt_number(kb / 1e3, 0) + " MB";
	return fmt_number(kb, 0) + " kB";
}

std::string fmt_hours(double hours)
{
	if (!std::isfinite(hours) || hours < 0)
		return "?";
	if (hours < 1)
		return fmt_number(hours * 60.0, 0) + " minutes";
	if (hours < 48)
		return fmt_number(hours, 1) + " hours";
	if (hours < 24 * 100)
		return fmt_number(hours / 24.0, 0) + " days";
	return "more than 100 days";
}

std::string fmt_percent(double p)
{
	if (!std::isfinite(p))
		return "?";
	if (p < 1.0)
		return "under 1%";
	return fmt_number(p, 0) + "%";
}

} // namespace ntj::doctor
