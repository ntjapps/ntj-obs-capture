#include "json.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace ntj::doctor::json {

const Value *Value::get(const std::string &key) const
{
	if (type != Type::Object)
		return nullptr;
	for (size_t i = members.size(); i > 0; i--) {
		if (members[i - 1].first == key)
			return &members[i - 1].second;
	}
	return nullptr;
}

namespace {

struct Reader {
	const std::string &s;
	size_t pos = 0;
	size_t nodes = 0;
	std::string error;

	explicit Reader(const std::string &text) : s(text) {}

	bool fail(const char *why)
	{
		if (error.empty())
			error = std::string(why) + " at byte " + std::to_string(pos);
		return false;
	}

	void skip_space()
	{
		while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\n' || s[pos] == '\r'))
			pos++;
	}

	static void put_utf8(std::string &out, unsigned cp)
	{
		if (cp < 0x80) {
			out += static_cast<char>(cp);
		} else if (cp < 0x800) {
			out += static_cast<char>(0xC0 | (cp >> 6));
			out += static_cast<char>(0x80 | (cp & 0x3F));
		} else if (cp < 0x10000) {
			out += static_cast<char>(0xE0 | (cp >> 12));
			out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
			out += static_cast<char>(0x80 | (cp & 0x3F));
		} else {
			out += static_cast<char>(0xF0 | (cp >> 18));
			out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
			out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
			out += static_cast<char>(0x80 | (cp & 0x3F));
		}
	}

	bool hex4(unsigned &v)
	{
		if (pos + 4 > s.size())
			return fail("short \\u escape");
		v = 0;
		for (int i = 0; i < 4; i++) {
			char c = s[pos++];
			v <<= 4;
			if (c >= '0' && c <= '9')
				v |= static_cast<unsigned>(c - '0');
			else if (c >= 'a' && c <= 'f')
				v |= static_cast<unsigned>(c - 'a' + 10);
			else if (c >= 'A' && c <= 'F')
				v |= static_cast<unsigned>(c - 'A' + 10);
			else
				return fail("bad \\u escape");
		}
		return true;
	}

	// Length of the UTF-8 sequence at `pos` if it is valid, else 0.
	size_t utf8_len() const
	{
		unsigned char c = static_cast<unsigned char>(s[pos]);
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
		if (pos + n > s.size())
			return 0;
		for (size_t i = 1; i < n; i++) {
			unsigned char d = static_cast<unsigned char>(s[pos + i]);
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

	bool string(std::string &out)
	{
		if (pos >= s.size() || s[pos] != '"')
			return fail("string expected");
		pos++;
		out.clear();
		for (;;) {
			if (pos >= s.size())
				return fail("unterminated string");
			unsigned char c = static_cast<unsigned char>(s[pos]);
			if (c == '"') {
				pos++;
				return true;
			}
			if (c < 0x20)
				return fail("control character in string");
			if (c != '\\') {
				size_t n = utf8_len();
				if (n == 0)
					return fail("invalid UTF-8");
				out.append(s, pos, n);
				pos += n;
				continue;
			}
			pos++;
			if (pos >= s.size())
				return fail("unterminated escape");
			char e = s[pos++];
			switch (e) {
			case '"': out += '"'; break;
			case '\\': out += '\\'; break;
			case '/': out += '/'; break;
			case 'b': out += '\b'; break;
			case 'f': out += '\f'; break;
			case 'n': out += '\n'; break;
			case 'r': out += '\r'; break;
			case 't': out += '\t'; break;
			case 'u': {
				unsigned cp = 0;
				if (!hex4(cp))
					return false;
				if (cp >= 0xD800 && cp <= 0xDBFF) {
					unsigned lo = 0;
					if (pos + 2 > s.size() || s[pos] != '\\' || s[pos + 1] != 'u')
						return fail("lone surrogate");
					pos += 2;
					if (!hex4(lo))
						return false;
					if (lo < 0xDC00 || lo > 0xDFFF)
						return fail("lone surrogate");
					cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
				} else if (cp >= 0xDC00 && cp <= 0xDFFF) {
					return fail("lone surrogate");
				}
				put_utf8(out, cp);
				break;
			}
			default:
				return fail("bad escape");
			}
		}
	}

	bool number(Value &v)
	{
		size_t start = pos;
		if (pos < s.size() && s[pos] == '-')
			pos++;
		if (pos >= s.size())
			return fail("number expected");
		if (s[pos] == '0') {
			pos++;
		} else if (s[pos] >= '1' && s[pos] <= '9') {
			while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9')
				pos++;
		} else {
			return fail("number expected");
		}
		bool integer = true;
		if (pos < s.size() && s[pos] == '.') {
			integer = false;
			pos++;
			size_t d = pos;
			while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9')
				pos++;
			if (pos == d)
				return fail("digits expected after the point");
		}
		if (pos < s.size() && (s[pos] == 'e' || s[pos] == 'E')) {
			integer = false;
			pos++;
			if (pos < s.size() && (s[pos] == '+' || s[pos] == '-'))
				pos++;
			size_t d = pos;
			while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9')
				pos++;
			if (pos == d)
				return fail("digits expected in the exponent");
		}
		std::string text = s.substr(start, pos - start);
		v.type = Value::Type::Number;
		v.num = std::strtod(text.c_str(), nullptr);
		if (!std::isfinite(v.num))
			return fail("number out of range");
		v.is_int = integer && std::fabs(v.num) < 9007199254740992.0;
		return true;
	}

	bool literal(const char *word)
	{
		size_t n = std::char_traits<char>::length(word);
		if (s.compare(pos, n, word) != 0)
			return fail("unknown word");
		pos += n;
		return true;
	}

	bool value(Value &v, size_t depth)
	{
		if (++nodes > kMaxNodes)
			return fail("too many values");
		if (depth > kMaxDepth)
			return fail("nested too deep");
		skip_space();
		if (pos >= s.size())
			return fail("value expected");
		char c = s[pos];
		if (c == '{') {
			pos++;
			v.type = Value::Type::Object;
			skip_space();
			if (pos < s.size() && s[pos] == '}') {
				pos++;
				return true;
			}
			for (;;) {
				skip_space();
				std::string key;
				if (!string(key))
					return false;
				skip_space();
				if (pos >= s.size() || s[pos] != ':')
					return fail("':' expected");
				pos++;
				Value member;
				if (!value(member, depth + 1))
					return false;
				v.members.emplace_back(std::move(key), std::move(member));
				skip_space();
				if (pos < s.size() && s[pos] == ',') {
					pos++;
					continue;
				}
				if (pos < s.size() && s[pos] == '}') {
					pos++;
					return true;
				}
				return fail("',' or '}' expected");
			}
		}
		if (c == '[') {
			pos++;
			v.type = Value::Type::Array;
			skip_space();
			if (pos < s.size() && s[pos] == ']') {
				pos++;
				return true;
			}
			for (;;) {
				Value item;
				if (!value(item, depth + 1))
					return false;
				v.items.push_back(std::move(item));
				skip_space();
				if (pos < s.size() && s[pos] == ',') {
					pos++;
					continue;
				}
				if (pos < s.size() && s[pos] == ']') {
					pos++;
					return true;
				}
				return fail("',' or ']' expected");
			}
		}
		if (c == '"') {
			v.type = Value::Type::String;
			return string(v.str);
		}
		if (c == 't') {
			v.type = Value::Type::Bool;
			v.b = true;
			return literal("true");
		}
		if (c == 'f') {
			v.type = Value::Type::Bool;
			v.b = false;
			return literal("false");
		}
		if (c == 'n') {
			v.type = Value::Type::Null;
			return literal("null");
		}
		return number(v);
	}
};

} // namespace

bool parse(const std::string &text, Value &out, std::string &error)
{
	Reader r(text);
	out = Value();
	if (!r.value(out, 0)) {
		error = r.error;
		out = Value();
		return false;
	}
	r.skip_space();
	if (r.pos != text.size()) {
		error = "text after the value at byte " + std::to_string(r.pos);
		out = Value();
		return false;
	}
	return true;
}

std::string quote(const std::string &s)
{
	std::string out = "\"";
	for (char ch : s) {
		unsigned char c = static_cast<unsigned char>(ch);
		switch (c) {
		case '"': out += "\\\""; break;
		case '\\': out += "\\\\"; break;
		case '\n': out += "\\n"; break;
		case '\r': out += "\\r"; break;
		case '\t': out += "\\t"; break;
		default:
			if (c < 0x20) {
				char buf[8];
				std::snprintf(buf, sizeof(buf), "\\u%04x", c);
				out += buf;
			} else {
				out += ch;
			}
		}
	}
	out += '"';
	return out;
}

} // namespace ntj::doctor::json
