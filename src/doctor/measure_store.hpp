// The file in which measurements are kept between runs, one set for each processor name and OBS version.
// No libobs calls in here (the caller reads and writes the file).
#pragma once

#include <string>
#include <vector>

#include "model.hpp"

namespace ntj::doctor {

constexpr size_t kMaxSets = 8;
constexpr size_t kMaxItemsPerSet = 64;
constexpr size_t kMaxStoreBytes = 256 * 1024;

std::string store_to_json(const std::vector<Measured> &sets);

// Reads what store_to_json wrote. A file that is damaged or from someone else gives an empty list and false;
// single items that are not right are left out.
bool store_from_json(const std::string &text, std::vector<Measured> &out);

// The set of this processor and OBS version, or nullptr.
const Measured *find_set(const std::vector<Measured> &sets, const std::string &cpu, const std::string &obs);

// Puts the new items into the set of this processor and OBS version (made when there is none). An item with the
// same encoder, preset, size and rate replaces the old one. Keeps the newest kMaxSets sets.
void merge_measurements(std::vector<Measured> &sets, const std::string &cpu, const std::string &obs, int64_t when_unix,
			const std::vector<Measurement> &items);

} // namespace ntj::doctor
