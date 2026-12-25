// The two things about threads that every system does in its own way: giving way to more important threads, and finding out
// whether a thread of somebody else has ended. No libobs. The same file is in ntj-obs-vertical and ntj-obs-capture.
#pragma once

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <pthread.h>
#include <pthread/qos.h>
#else
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#endif

#include <memory>

namespace ntj {
namespace platform {

// Can a thread get its priority back after set_this_thread_low(true)? Not on Linux: that needs rights that a normal user
// does not have, and the thread simply stays low.
#if defined(_WIN32) || defined(__APPLE__)
constexpr bool kPriorityComesBack = true;
#else
constexpr bool kPriorityComesBack = false;
#endif

// Lowers or restores the priority of this thread.
inline void set_this_thread_low(bool low)
{
#ifdef _WIN32
	SetThreadPriority(GetCurrentThread(), low ? THREAD_PRIORITY_BELOW_NORMAL : THREAD_PRIORITY_NORMAL);
#elif defined(__APPLE__)
	// macOS goes by the class of the work, not by a number. "Utility" is long work that the user sees the result of; unlike
	// "background" it may use every kind of processor core. The class from before is put back.
	static thread_local bool is_low = false;
	static thread_local qos_class_t before = QOS_CLASS_DEFAULT;
	if (low == is_low)
		return;
	if (low) {
		int relative = 0;
		if (pthread_get_qos_class_np(pthread_self(), &before, &relative) != 0 || before == QOS_CLASS_UNSPECIFIED)
			before = QOS_CLASS_DEFAULT;
		is_low = pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0) == 0;
	} else {
		is_low = pthread_set_qos_class_self_np(before, 0) != 0;
	}
#else
	setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), low ? 5 : 0);
#endif
}

// The thread that makes this object. Another thread can ask later whether it has ended, also when it was detached and its
// pthread_t or std::thread::id may no longer be used.
class ThreadWatch {
#ifdef _WIN32
	DWORD id = GetCurrentThreadId();
	std::shared_ptr<void> handle{OpenThread(SYNCHRONIZE, FALSE, id), [](HANDLE h) {
					     if (h)
						     CloseHandle(h);
				     }};

public:
	bool is_this_thread() const { return id == GetCurrentThreadId(); }
	bool ended() const { return handle && WaitForSingleObject(handle.get(), 0) == WAIT_OBJECT_0; }
#elif defined(__APPLE__)
	// The number of a thread is never used twice while OBS runs. The port becomes a dead name when the thread has ended.
	static uint64_t this_id()
	{
		uint64_t n = 0;
		pthread_threadid_np(nullptr, &n);
		return n;
	}
	struct Port {
		mach_port_t name = mach_thread_self(); // a reference of our own
		Port() = default;
		Port(const Port &) = delete;
		Port &operator=(const Port &) = delete;
		~Port() { mach_port_deallocate(mach_task_self(), name); }
	};
	uint64_t id = this_id();
	std::shared_ptr<Port> port = std::make_shared<Port>();

public:
	bool is_this_thread() const { return id == this_id(); }
	bool ended() const
	{
		mach_port_type_t type = 0;
		return mach_port_type(mach_task_self(), port->name, &type) == KERN_SUCCESS && (type & MACH_PORT_TYPE_DEAD_NAME);
	}
#else
	pid_t id = (pid_t)syscall(SYS_gettid);

public:
	bool is_this_thread() const { return id == (pid_t)syscall(SYS_gettid); }
	bool ended() const { return syscall(SYS_tgkill, getpid(), id, 0) != 0 && errno == ESRCH; } // signal 0: only asks
#endif
};

} // namespace platform
} // namespace ntj
