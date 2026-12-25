#include "safe_file.hpp"

#include <algorithm>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace ntjc {

namespace {

#ifdef _WIN32
std::wstring wide(const std::string &s)
{
	const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
	if (n <= 0)
		return std::wstring();
	std::wstring w((size_t)n, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
	w.resize((size_t)n - 1);
	return w;
}
#endif

bool file_exists(const std::string &path)
{
#ifdef _WIN32
	return GetFileAttributesW(wide(path).c_str()) != INVALID_FILE_ATTRIBUTES;
#else
	struct stat st;
	return ::stat(path.c_str(), &st) == 0;
#endif
}

// Also over a file that exists.
bool move_file(const std::string &from, const std::string &to)
{
#ifdef _WIN32
	return MoveFileExW(wide(from).c_str(), wide(to).c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
#else
	return std::rename(from.c_str(), to.c_str()) == 0;
#endif
}

void delete_file(const std::string &path)
{
#ifdef _WIN32
	DeleteFileW(wide(path).c_str());
#else
	::unlink(path.c_str());
#endif
}

} // namespace

bool OutFile::open(const std::string &path, bool only_new, bool &exists)
{
	close();
	exists = false;
#ifdef _WIN32
	const std::wstring w = wide(path);
	if (w.empty())
		return false;
	const HANDLE h = CreateFileW(w.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, only_new ? CREATE_NEW : CREATE_ALWAYS,
				     FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE) {
		const DWORD e = GetLastError();
		exists = only_new && (e == ERROR_FILE_EXISTS || e == ERROR_ALREADY_EXISTS);
		return false;
	}
	h_ = h;
#else
	fd_ = ::open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC | (only_new ? O_EXCL : O_TRUNC), 0644);
	if (fd_ < 0) {
		exists = only_new && errno == EEXIST;
		return false;
	}
#endif
	return true;
}

bool OutFile::open_new(const std::string &path, bool &exists)
{
	return open(path, true, exists);
}

bool OutFile::open_over(const std::string &path)
{
	bool exists = false;
	return open(path, false, exists);
}

bool OutFile::write(const char *p, size_t n)
{
	if (!is_open())
		return false;
	while (n > 0) {
#ifdef _WIN32
		DWORD done = 0;
		if (!WriteFile((HANDLE)h_, p, (DWORD)std::min<size_t>(n, 1u << 20), &done, nullptr) || done == 0)
			return false;
#else
		const ssize_t done = ::write(fd_, p, std::min<size_t>(n, 1u << 20));
		if (done < 0 && errno == EINTR)
			continue;
		if (done <= 0)
			return false;
#endif
		p += done;
		n -= (size_t)done;
	}
	return true;
}

bool OutFile::close()
{
	if (!is_open())
		return true;
#ifdef _WIN32
	const bool ok = CloseHandle((HANDLE)h_) != 0;
	h_ = nullptr;
#else
	const bool ok = ::close(fd_) == 0;
	fd_ = -1;
#endif
	return ok;
}

bool OutFile::is_open() const
{
#ifdef _WIN32
	return h_ != nullptr;
#else
	return fd_ >= 0;
#endif
}

bool write_new_file(const std::string &path, const std::string &content, bool &exists)
{
	OutFile f;
	if (!f.open_new(path, exists))
		return false;
	bool ok = f.write(content.data(), content.size());
	ok = f.close() && ok;
	if (!ok)
		delete_file(path); // ours: it did not exist before
	return ok;
}

bool replace_file(const std::string &path, const std::string &content, bool keep_backup)
{
	const std::string tmp = path + ".tmp", bak = path + ".bak";
	OutFile f;
	if (!f.open_over(tmp))
		return false;
	bool ok = f.write(content.data(), content.size());
	ok = f.close() && ok;
	if (ok) {
		const bool had = keep_backup && file_exists(path);
		if (!had || move_file(path, bak)) {
			if (move_file(tmp, path))
				return true;
			if (had)
				move_file(bak, path); // half way: the file goes back to its place
		}
	}
	delete_file(tmp);
	return false;
}

} // namespace ntjc
