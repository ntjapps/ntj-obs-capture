// A small, strict JSON reader for text that comes from another DLL. No libobs calls in here.
#pragma once

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace ntj::doctor::json {

struct Value {
	enum class Type { Null, Bool, Number, String, Array, Object };
	Type type = Type::Null;
	bool b = false;
	double num = 0;
	bool is_int = false; // a number written without fraction or exponent
	std::string str;
	std::vector<Value> items;                           // Array
	std::vector<std::pair<std::string, Value>> members; // Object, in the order of the text

	// The last member of that name, or nullptr. Only for objects.
	const Value *get(const std::string &key) const;
	bool is(Type t) const { return type == t; }
};

constexpr size_t kMaxDepth = 8;
constexpr size_t kMaxNodes = 4096;

// Strict JSON: no comments, no trailing commas, no text after the value, valid UTF-8 in strings, nothing
// deeper than kMaxDepth or bigger than kMaxNodes values. Returns false and an error text otherwise.
bool parse(const std::string &text, Value &out, std::string &error);

// The text as a JSON string with quotes. Bytes below 0x20 are escaped; the rest must be valid UTF-8.
std::string quote(const std::string &s);

} // namespace ntj::doctor::json
