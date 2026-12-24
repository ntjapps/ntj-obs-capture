// Facts about this PC from the operating system (Windows and Linux). No libobs calls in here.
#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace ntj::doctor {

struct CpuSample {
	uint64_t busy = 0;  // ticks
	uint64_t total = 0; // ticks
	bool ok = false;
};

CpuSample read_cpu_sample();
// A reading this old (milliseconds) says what the processor did on average since then, not what it does now.
constexpr int64_t kCpuSampleMaxAgeMs = 2000;
inline bool cpu_sample_too_old(int64_t age_ms)
{
	return age_ms > kCpuSampleMaxAgeMs || age_ms < 0;
}
// Percent of the whole processor that was busy between two samples, or -1 when they cannot be compared.
double cpu_use_between(const CpuSample &a, const CpuSample &b);

std::string cpu_name();
int cpu_cores();
// Physical cores; fewer than cpu_cores() with hyper-threading. 0 when the system does not tell.
int cpu_physical_cores();
// Megabytes. False when the system does not tell.
bool memory_mb(int64_t &total, int64_t &available);
// Free kilobytes on the drive of `path` (1 kB = 1000 bytes). A folder that does not exist yet is looked up through
// its parents. -1 when unknown.
double disk_free_kb(const std::string &path);

// Processor time of this process and of the calling thread, in nanoseconds. 0 when the system does not tell.
uint64_t process_cpu_ns();
uint64_t thread_cpu_ns();

// Lowers the priority of the calling thread, and of the threads that this process starts while the scope lives
// and that lower_new_threads() finds (the threads of an encoder that it opens). Windows puts the old priorities
// back at the end; Linux cannot raise a thread's priority again without more rights, so those threads keep the
// lower one until they end, which they do together with the encoder.
class LowPriorityScope {
public:
	LowPriorityScope();
	~LowPriorityScope();
	LowPriorityScope(const LowPriorityScope &) = delete;
	LowPriorityScope &operator=(const LowPriorityScope &) = delete;
	void lower_new_threads();

private:
	struct Impl;
	std::unique_ptr<Impl> impl_;
};

} // namespace ntj::doctor
