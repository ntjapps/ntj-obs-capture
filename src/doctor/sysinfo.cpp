#include "sysinfo.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>

#include <tlhelp32.h>
#else
#include <dirent.h>
#include <sys/resource.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <ctime>
#include <fstream>
#include <sstream>
#endif

namespace ntj::doctor {

double cpu_use_between(const CpuSample &a, const CpuSample &b)
{
	if (!a.ok || !b.ok || b.total <= a.total || b.busy < a.busy)
		return -1;
	double d_total = static_cast<double>(b.total - a.total);
	double d_busy = static_cast<double>(b.busy - a.busy);
	return std::min(100.0, std::max(0.0, d_busy / d_total * 100.0));
}

static std::string trim(const std::string &s)
{
	size_t b = s.find_first_not_of(" \t\r\n");
	if (b == std::string::npos)
		return std::string();
	size_t e = s.find_last_not_of(" \t\r\n");
	std::string t = s.substr(b, e - b + 1);
	// Some processors pad the name with runs of spaces.
	std::string out;
	for (char c : t) {
		if (c == ' ' && !out.empty() && out.back() == ' ')
			continue;
		out += c;
	}
	return out;
}

#ifdef _WIN32

static uint64_t ft_to_u64(const FILETIME &f)
{
	return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime;
}

CpuSample read_cpu_sample()
{
	CpuSample s;
	FILETIME idle, kernel, user;
	if (!GetSystemTimes(&idle, &kernel, &user))
		return s;
	s.total = ft_to_u64(kernel) + ft_to_u64(user); // kernel time includes the idle time
	s.busy = s.total - ft_to_u64(idle);
	s.ok = true;
	return s;
}

std::string cpu_name()
{
	char buf[256] = {};
	DWORD size = sizeof(buf) - 1;
	if (RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "ProcessorNameString",
			 RRF_RT_REG_SZ, nullptr, buf, &size) == ERROR_SUCCESS)
		return trim(buf);
	return std::string();
}

int cpu_cores()
{
	DWORD n = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
	return n > 0 ? static_cast<int>(n) : static_cast<int>(std::thread::hardware_concurrency());
}

int cpu_physical_cores()
{
	DWORD len = 0;
	GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
	if (len == 0)
		return 0;
	std::vector<char> buf(len);
	if (!GetLogicalProcessorInformationEx(RelationProcessorCore, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()),
					      &len))
		return 0;
	int cores = 0;
	for (size_t off = 0; off < len;) {
		auto *p = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data() + off);
		if (p->Size == 0)
			break;
		if (p->Relationship == RelationProcessorCore)
			cores++;
		off += p->Size;
	}
	return cores;
}

bool memory_mb(int64_t &total, int64_t &available)
{
	MEMORYSTATUSEX m = {};
	m.dwLength = sizeof(m);
	if (!GlobalMemoryStatusEx(&m))
		return false;
	total = static_cast<int64_t>(m.ullTotalPhys / (1024 * 1024));
	available = static_cast<int64_t>(m.ullAvailPhys / (1024 * 1024));
	return true;
}

static double disk_free_exact(const std::string &path)
{
	ULARGE_INTEGER avail = {}, total = {}, free_bytes = {};
	if (!GetDiskFreeSpaceExA(path.c_str(), &avail, &total, &free_bytes))
		return -1;
	return static_cast<double>(avail.QuadPart) / 1000.0;
}

uint64_t process_cpu_ns()
{
	FILETIME create, exit_time, kernel, user;
	if (!GetProcessTimes(GetCurrentProcess(), &create, &exit_time, &kernel, &user))
		return 0;
	return (ft_to_u64(kernel) + ft_to_u64(user)) * 100;
}

uint64_t thread_cpu_ns()
{
	FILETIME create, exit_time, kernel, user;
	if (!GetThreadTimes(GetCurrentThread(), &create, &exit_time, &kernel, &user))
		return 0;
	return (ft_to_u64(kernel) + ft_to_u64(user)) * 100;
}

struct LowPriorityScope::Impl {
	struct Lowered {
		HANDLE handle;
		int old_priority;
	};
	std::set<DWORD> known;
	std::vector<Lowered> lowered;

	static std::vector<DWORD> threads()
	{
		std::vector<DWORD> out;
		HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
		if (snap == INVALID_HANDLE_VALUE)
			return out;
		THREADENTRY32 e = {};
		e.dwSize = sizeof(e);
		DWORD pid = GetCurrentProcessId();
		if (Thread32First(snap, &e)) {
			do {
				if (e.th32OwnerProcessID == pid)
					out.push_back(e.th32ThreadID);
			} while (Thread32Next(snap, &e));
		}
		CloseHandle(snap);
		return out;
	}

	void lower(HANDLE h)
	{
		int old = GetThreadPriority(h);
		if (old == THREAD_PRIORITY_ERROR_RETURN || old <= THREAD_PRIORITY_BELOW_NORMAL) {
			CloseHandle(h);
			return;
		}
		SetThreadPriority(h, THREAD_PRIORITY_BELOW_NORMAL);
		lowered.push_back({h, old});
	}
};

LowPriorityScope::LowPriorityScope() : impl_(new Impl)
{
	for (DWORD t : Impl::threads())
		impl_->known.insert(t);
	HANDLE self = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, GetCurrentThreadId());
	if (self)
		impl_->lower(self);
	impl_->known.insert(GetCurrentThreadId());
}

void LowPriorityScope::lower_new_threads()
{
	for (DWORD t : Impl::threads()) {
		if (!impl_->known.insert(t).second)
			continue;
		HANDLE h = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, t);
		if (h)
			impl_->lower(h);
	}
}

LowPriorityScope::~LowPriorityScope()
{
	for (auto &l : impl_->lowered) {
		SetThreadPriority(l.handle, l.old_priority); // fails quietly for a thread that has ended
		CloseHandle(l.handle);
	}
}

#else

CpuSample read_cpu_sample()
{
	CpuSample s;
	std::ifstream f("/proc/stat");
	std::string label;
	uint64_t v[8] = {};
	if (!(f >> label) || label != "cpu")
		return s;
	for (uint64_t &x : v) {
		if (!(f >> x))
			break;
	}
	// user nice system idle iowait irq softirq steal
	s.total = v[0] + v[1] + v[2] + v[3] + v[4] + v[5] + v[6] + v[7];
	s.busy = s.total - v[3] - v[4];
	s.ok = s.total > 0;
	return s;
}

std::string cpu_name()
{
	std::ifstream f("/proc/cpuinfo");
	std::string line;
	while (std::getline(f, line)) {
		if (line.compare(0, 10, "model name") == 0) {
			size_t colon = line.find(':');
			if (colon != std::string::npos)
				return trim(line.substr(colon + 1));
		}
	}
	return std::string();
}

int cpu_cores()
{
	long n = sysconf(_SC_NPROCESSORS_ONLN);
	return n > 0 ? static_cast<int>(n) : static_cast<int>(std::thread::hardware_concurrency());
}

int cpu_physical_cores()
{
	// Every logical processor names the ones that share its core; each different list is one core.
	std::set<std::string> cores;
	if (DIR *d = opendir("/sys/devices/system/cpu")) {
		while (dirent *e = readdir(d)) {
			std::string name = e->d_name;
			if (name.compare(0, 3, "cpu") != 0 || name.size() < 4 || name[3] < '0' || name[3] > '9')
				continue;
			std::ifstream f("/sys/devices/system/cpu/" + name + "/topology/thread_siblings_list");
			std::string list;
			if (f && std::getline(f, list))
				cores.insert(list);
		}
		closedir(d);
	}
	return static_cast<int>(cores.size());
}

bool memory_mb(int64_t &total, int64_t &available)
{
	std::ifstream f("/proc/meminfo");
	std::string key;
	int64_t kb;
	std::string unit;
	int64_t t = -1, a = -1;
	while (f >> key >> kb >> unit) {
		if (key == "MemTotal:")
			t = kb;
		else if (key == "MemAvailable:")
			a = kb;
	}
	if (t < 0 || a < 0)
		return false;
	total = t / 1024;
	available = a / 1024;
	return true;
}

static double disk_free_exact(const std::string &path)
{
	struct statvfs v;
	if (statvfs(path.c_str(), &v) != 0)
		return -1;
	return static_cast<double>(v.f_bavail) * static_cast<double>(v.f_frsize) / 1000.0;
}

static uint64_t clock_ns(clockid_t id)
{
	timespec ts;
	if (clock_gettime(id, &ts) != 0)
		return 0;
	return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

uint64_t process_cpu_ns()
{
	return clock_ns(CLOCK_PROCESS_CPUTIME_ID);
}

uint64_t thread_cpu_ns()
{
	return clock_ns(CLOCK_THREAD_CPUTIME_ID);
}

struct LowPriorityScope::Impl {
	std::set<int> known;

	static std::vector<int> threads()
	{
		std::vector<int> out;
		if (DIR *d = opendir("/proc/self/task")) {
			while (dirent *e = readdir(d)) {
				int tid = std::atoi(e->d_name);
				if (tid > 0)
					out.push_back(tid);
			}
			closedir(d);
		}
		return out;
	}

	static void lower(int tid)
	{
		if (getpriority(PRIO_PROCESS, static_cast<id_t>(tid)) < 10)
			setpriority(PRIO_PROCESS, static_cast<id_t>(tid), 10);
	}
};

LowPriorityScope::LowPriorityScope() : impl_(new Impl)
{
	for (int t : Impl::threads())
		impl_->known.insert(t);
	int self = static_cast<int>(syscall(SYS_gettid));
	impl_->known.insert(self);
	Impl::lower(self);
}

void LowPriorityScope::lower_new_threads()
{
	for (int t : Impl::threads()) {
		if (impl_->known.insert(t).second)
			Impl::lower(t);
	}
}

LowPriorityScope::~LowPriorityScope() = default;

#endif

double disk_free_kb(const std::string &path)
{
	if (path.empty())
		return -1;
	std::string p = path;
	for (int i = 0; i < 64; i++) {
		double v = disk_free_exact(p);
		if (v >= 0)
			return v;
		size_t cut = p.find_last_of("/\\");
		if (cut == std::string::npos || cut == 0)
			return disk_free_exact(cut == 0 ? "/" : p);
		if (cut == 2 && p.size() > 2 && p[1] == ':')
			return disk_free_exact(p.substr(0, 3));
		p.erase(cut);
	}
	return -1;
}

} // namespace ntj::doctor
