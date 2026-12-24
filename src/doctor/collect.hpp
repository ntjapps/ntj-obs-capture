// Reads this PC, OBS and the sections of the plugins into a Model. This is the part of the doctor that talks to
// libobs; all judging happens in the files that do not.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "model.hpp"
#include "sysinfo.hpp"

namespace ntj::doctor {

// Where the measurements and the report go: OBS's plugin config folder for the doctor. Created on demand.
// Empty when OBS does not tell.
std::string config_folder();
std::string measurements_file();
std::string default_report_file();

// Takes the processor use between two readings that are at least 250 ms apart, so a call takes about a quarter of a
// second. A reading that is more than a couple of seconds old is not reused (see cpu_sample_too_old).
class CpuUseSampler {
public:
	double use_percent(); // -1 when unknown

private:
	CpuSample last_;
	int64_t last_ms_ = 0;
};

// Asks every known plugin for its section through the global proc handler. A plugin that has no handler is not
// installed and is left out; one that answers with something unreadable is listed with ok = false.
std::vector<SectionEntry> collect_sections();
// The doctor version that the plugin offers, or 0 when it offers none.
int offered_version(const std::string &plugin);

// Everything, in about a quarter of a second (the processor reading takes that long the first time).
Model collect_model(CpuUseSampler &sampler);

std::vector<Measured> load_measurements();
bool save_measurements(const std::vector<Measured> &sets);

bool write_text_file(const std::string &path, const std::string &text);

} // namespace ntj::doctor
