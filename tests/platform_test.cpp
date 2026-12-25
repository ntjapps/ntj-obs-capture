// What each system does in its own way (src/platform), on the system that runs the test. The same file is in
// ntj-obs-vertical and ntj-obs-capture.
#include <atomic>
#include <chrono>
#include <cmath>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "check.hpp"
#include "doctor/sysinfo.hpp"
#include "platform/threads.hpp"

using ntj::platform::ThreadWatch;

static void pause_ms(int ms)
{
	std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

static bool ends(const ThreadWatch &w)
{
	for (int i = 0; i < 2000 && !w.ended(); i++)
		pause_ms(1);
	return w.ended();
}

// The threads of OBS that this is for detach themselves: nobody may join them or use their pthread_t afterwards.
static void test_thread_watch()
{
	ThreadWatch mine;
	CHECK(mine.is_this_thread() && !mine.ended());

	std::atomic<bool> go{false};
	std::unique_ptr<ThreadWatch> other;
	std::atomic<bool> ready{false};
	std::thread([&] {
		other = std::make_unique<ThreadWatch>();
		CHECK(other->is_this_thread() && !other->ended());
		ready = true;
		while (!go)
			pause_ms(1);
	}).detach();
	while (!ready)
		pause_ms(1);
	CHECK(!other->is_this_thread());
	pause_ms(30);
	CHECK(!other->ended());
	ThreadWatch copy = *other; // they are kept in a vector
	go = true;
	CHECK(ends(*other));
	CHECK(copy.ended());

	// one that has ended is not taken for a new thread
	std::vector<ThreadWatch> old;
	for (int i = 0; i < 50; i++) {
		std::thread([&] { old.emplace_back(); }).join();
		CHECK(ends(old.back()));
	}
	std::thread([&] {
		for (const ThreadWatch &w : old)
			CHECK(!w.is_this_thread());
	}).join();
	CHECK(!mine.ended());
}

#ifdef __APPLE__
static qos_class_t qos()
{
	qos_class_t c = QOS_CLASS_UNSPECIFIED;
	int relative = 0;
	pthread_get_qos_class_np(pthread_self(), &c, &relative);
	return c;
}
#endif

static void test_priority()
{
	std::thread([] {
		using ntj::platform::set_this_thread_low;
#ifdef __APPLE__
		pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
		set_this_thread_low(false); // it was not low: nothing changes
		CHECK(qos() == QOS_CLASS_USER_INITIATED);
		set_this_thread_low(true);
		set_this_thread_low(true);
		CHECK(qos() == QOS_CLASS_UTILITY);
		set_this_thread_low(false);
		CHECK(qos() == QOS_CLASS_USER_INITIATED);
		{
			ntj::doctor::LowPriorityScope low;
			CHECK(qos() == QOS_CLASS_UTILITY);
		}
		CHECK(qos() == QOS_CLASS_USER_INITIATED);
#elif defined(_WIN32)
		set_this_thread_low(true);
		CHECK(GetThreadPriority(GetCurrentThread()) == THREAD_PRIORITY_BELOW_NORMAL);
		set_this_thread_low(false);
		CHECK(GetThreadPriority(GetCurrentThread()) == THREAD_PRIORITY_NORMAL);
#else
		set_this_thread_low(true);
		CHECK(getpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid)) == 5);
#endif
	}).join();
}

// What the NTJ Doctor asks the system.
static void test_doctor_sysinfo()
{
	using namespace ntj::doctor;
	CHECK(cpu_cores() >= 1);
	CHECK(cpu_physical_cores() >= 1 && cpu_physical_cores() <= cpu_cores());
	CHECK(!cpu_name().empty());
	int64_t total = 0, available = 0;
	CHECK(memory_mb(total, available));
	CHECK(total > 500 && available > 0 && available <= total);
#ifndef _WIN32
	CHECK(disk_free_kb("/") > 0);
	CHECK(disk_free_kb("/tmp/this/folder/does/not/exist/yet") > 0); // the parent answers
#endif
	CHECK(disk_free_kb("") < 0);

	const CpuSample a = read_cpu_sample();
	CHECK(a.ok);
	const uint64_t process = process_cpu_ns(), thread = thread_cpu_ns();
	const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(400);
	volatile double sink = 0;
	while (std::chrono::steady_clock::now() < until)
		sink = sink + std::sqrt(sink + 2);
	CHECK(thread_cpu_ns() > thread + 1000000);
	CHECK(process_cpu_ns() > process + 1000000);
	const double use = cpu_use_between(a, read_cpu_sample());
	CHECK(use > 0 && use <= 100);
	CHECK(cpu_use_between(read_cpu_sample(), a) < 0);

	// threads that begin while the scope lives; some have ended when it looks, one lives longer than the scope
	std::atomic<bool> go{false};
	std::vector<std::thread> threads;
	{
		LowPriorityScope low;
		for (int i = 0; i < 4; i++)
			threads.emplace_back([&go, i] {
				while (i > 1 && !go)
					pause_ms(1);
			});
		low.lower_new_threads();
		low.lower_new_threads();
		threads[2].detach();
	}
	go = true;
	for (std::thread &t : threads) {
		if (t.joinable())
			t.join();
	}
	pause_ms(50); // the detached one uses `go`
}

int main()
{
	test_thread_watch();
	test_priority();
	test_doctor_sysinfo();
	std::printf("%d checks passed, %d failed\n", check::passes(), check::failures());
	return check::failures() ? 1 : 0;
}
