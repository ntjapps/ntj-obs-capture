// The facts about the PC for the NTJ Doctor on macOS. CMake builds this file there in the place of src/doctor/sysinfo.cpp,
// which knows Windows and Linux (/proc) and is copied unchanged between the NTJ plugins. The same file is in all of them.
#include "doctor/sysinfo.hpp"

#include <mach/mach.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <sys/statvfs.h>
#include <sys/sysctl.h>
#include <time.h>

#include <algorithm>
#include <set>
#include <thread>
#include <vector>

namespace ntj::doctor {

double cpu_use_between(const CpuSample &a, const CpuSample &b)
{
	if (!a.ok || !b.ok || b.total <= a.total || b.busy < a.busy)
		return -1;
	const double d_total = static_cast<double>(b.total - a.total), d_busy = static_cast<double>(b.busy - a.busy);
	return std::min(100.0, std::max(0.0, d_busy / d_total * 100.0));
}

namespace {

// mach_host_self() gives a new reference with every call
mach_port_t host()
{
	static const mach_port_t port = mach_host_self();
	return port;
}

template<class T> bool ask(const char *name, T &out)
{
	size_t size = sizeof(out);
	return sysctlbyname(name, &out, &size, nullptr, 0) == 0 && size == sizeof(out);
}

double disk_free_exact(const std::string &path)
{
	struct statvfs v;
	if (statvfs(path.c_str(), &v) != 0)
		return -1;
	return static_cast<double>(v.f_bavail) * static_cast<double>(v.f_frsize) / 1000.0;
}

} // namespace

CpuSample read_cpu_sample()
{
	CpuSample s;
	host_cpu_load_info_data_t load;
	mach_msg_type_number_t n = HOST_CPU_LOAD_INFO_COUNT;
	if (host_statistics(host(), HOST_CPU_LOAD_INFO, reinterpret_cast<host_info_t>(&load), &n) != KERN_SUCCESS)
		return s;
	const uint64_t user = load.cpu_ticks[CPU_STATE_USER], system = load.cpu_ticks[CPU_STATE_SYSTEM],
		       nice = load.cpu_ticks[CPU_STATE_NICE], idle = load.cpu_ticks[CPU_STATE_IDLE];
	s.busy = user + system + nice;
	s.total = s.busy + idle;
	s.ok = s.total > 0;
	return s;
}

std::string cpu_name()
{
	char buf[256] = {};
	size_t size = sizeof(buf) - 1;
	return sysctlbyname("machdep.cpu.brand_string", buf, &size, nullptr, 0) == 0 ? std::string(buf) : std::string();
}

int cpu_cores()
{
	int32_t n = 0;
	return ask("hw.logicalcpu", n) && n > 0 ? n : static_cast<int>(std::thread::hardware_concurrency());
}

int cpu_physical_cores()
{
	int32_t n = 0;
	return ask("hw.physicalcpu", n) && n > 0 ? n : 0;
}

bool memory_mb(int64_t &total, int64_t &available)
{
	uint64_t bytes = 0;
	vm_size_t page = 0;
	vm_statistics64_data_t vm;
	mach_msg_type_number_t n = HOST_VM_INFO64_COUNT;
	if (!ask("hw.memsize", bytes) || host_page_size(host(), &page) != KERN_SUCCESS ||
	    host_statistics64(host(), HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vm), &n) != KERN_SUCCESS)
		return false;
	// what macOS can give away without writing to the disk first: free (it counts the pages read ahead) and not used lately
	const uint64_t free_bytes = (static_cast<uint64_t>(vm.free_count) + vm.inactive_count) * page;
	total = static_cast<int64_t>(bytes / (1024 * 1024));
	available = static_cast<int64_t>(std::min(free_bytes, bytes) / (1024 * 1024));
	return true;
}

double disk_free_kb(const std::string &path)
{
	std::string p = path;
	while (!p.empty()) {
		const double v = disk_free_exact(p);
		if (v >= 0)
			return v;
		const size_t cut = p.find_last_of('/');
		if (cut == std::string::npos)
			return -1;
		if (cut == 0)
			return disk_free_exact("/");
		p.erase(cut);
	}
	return -1;
}

uint64_t process_cpu_ns()
{
	return clock_gettime_nsec_np(CLOCK_PROCESS_CPUTIME_ID);
}

uint64_t thread_cpu_ns()
{
	return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
}

// The calling thread goes to the class "utility" and back. The class of another thread cannot be changed from outside, but its
// precedence inside this process can: that is what the threads of an encoder get. Both can be undone.
struct LowPriorityScope::Impl {
	std::set<uint64_t> known;
	std::vector<mach_port_t> lowered; // a reference of our own to each
	pthread_t self = pthread_self();
	qos_class_t before = QOS_CLASS_DEFAULT;
	bool self_low = false;

	static uint64_t id_of(mach_port_t thread)
	{
		thread_identifier_info_data_t info;
		mach_msg_type_number_t n = THREAD_IDENTIFIER_INFO_COUNT;
		if (thread_info(thread, THREAD_IDENTIFIER_INFO, reinterpret_cast<thread_info_t>(&info), &n) != KERN_SUCCESS)
			return 0; // it has just ended
		return info.thread_id;
	}
	static bool set_precedence(mach_port_t thread, integer_t importance)
	{
		thread_precedence_policy_data_t policy = {importance};
		return thread_policy_set(thread, THREAD_PRECEDENCE_POLICY, reinterpret_cast<thread_policy_t>(&policy),
					 THREAD_PRECEDENCE_POLICY_COUNT) == KERN_SUCCESS;
	}
	// Every thread that is new since the last call; with `lower` it is lowered too.
	void look(bool lower)
	{
		thread_act_array_t list = nullptr;
		mach_msg_type_number_t n = 0;
		if (task_threads(mach_task_self(), &list, &n) != KERN_SUCCESS)
			return;
		for (mach_msg_type_number_t i = 0; i < n; i++) {
			const uint64_t id = id_of(list[i]);
			if (id && known.insert(id).second && lower && set_precedence(list[i], -10))
				lowered.push_back(list[i]);
			else
				mach_port_deallocate(mach_task_self(), list[i]);
		}
		vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(list), n * sizeof(*list));
	}
};

LowPriorityScope::LowPriorityScope() : impl_(new Impl)
{
	impl_->look(false);
	int relative = 0;
	if (pthread_get_qos_class_np(impl_->self, &impl_->before, &relative) != 0 || impl_->before == QOS_CLASS_UNSPECIFIED)
		impl_->before = QOS_CLASS_DEFAULT;
	impl_->self_low = pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0) == 0;
}

void LowPriorityScope::lower_new_threads()
{
	impl_->look(true);
}

LowPriorityScope::~LowPriorityScope()
{
	for (mach_port_t t : impl_->lowered) {
		Impl::set_precedence(t, 0); // fails quietly for a thread that has ended
		mach_port_deallocate(mach_task_self(), t);
	}
	if (impl_->self_low && pthread_equal(impl_->self, pthread_self()))
		pthread_set_qos_class_self_np(impl_->before, 0);
}

} // namespace ntj::doctor
