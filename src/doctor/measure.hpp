// "Measure this PC": encodes a few seconds of moving synthetic pictures from memory with the real OBS encoders and
// the settings of the plugins, and measures the processor time of one picture. Runs on a thread of its own at a
// lower priority. Uses an own video output and an own output that throws the packets away, so nothing of OBS's
// stream or recording is touched, and it leaves nothing behind.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "measure_plan.hpp"
#include "model.hpp"

namespace ntj::doctor {

class Measurer {
public:
	struct Progress {
		enum class State { Idle, Running, Finished, Cancelled, Failed };
		State state = State::Idle;
		int step = 0;  // the step that runs now, from 1
		int steps = 0;
		std::string text;    // what runs now, or how it ended
		std::vector<Measurement> results; // those done so far
	};

	// `on_change` is called from the measuring thread, at most every 300 ms and at the end; it must be quick and
	// must not wait for this object. `on_results` is called from that thread once, when everything ran to the end;
	// it keeps the results.
	using OnChange = std::function<void()>;
	using OnResults = std::function<void(const std::vector<Measurement> &)>;

	Measurer();
	// Cancels, and waits up to two seconds for the thread. A thread that is still busy then (a hardware driver
	// that does not come back) is handed to shutdown(), which waits for it.
	~Measurer();
	Measurer(const Measurer &) = delete;
	Measurer &operator=(const Measurer &) = delete;

	// False, with the reason, when one already runs or the plan is empty. The caller has checked refusal_reason.
	bool start(const MeasurePlan &plan, OnChange on_change, OnResults on_results, std::string &why);
	// `why` is shown instead of "Cancelled" when the measurement ends because of it; the first reason wins.
	void cancel(const std::string &why = std::string());
	bool running() const;
	Progress progress() const;

	// For obs_module_unload: cancels every measurement of this module and waits until all threads have ended.
	static void shutdown();

	struct Impl;

private:
	std::shared_ptr<Impl> impl_;
};

// Registers the small output type that the test needs. Called while OBS loads the modules (obs_module_load): libobs
// adds to its list of output types without a lock, so it must not happen later on another thread.
void prepare_measuring();

// One step on the calling thread, without a thread of its own. The tests use it; the Measurer calls it too.
// `idle_core_ns_per_s` is the processor time that the process uses while it does nothing.
Measurement measure_one(const MeasureConfig &config, int duration_ms, double idle_core_ns_per_s, const std::atomic<bool> &cancel);

// The processor time per second of the whole process while this thread sleeps for `ms`.
double idle_core_ns_per_s(int ms, const std::atomic<bool> &cancel);

} // namespace ntj::doctor
