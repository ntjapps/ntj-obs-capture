// A very small test helper for the tests of src/dock, so that the folder is complete on its own.
#pragma once

#include <cstdio>

namespace dock_check {
inline int &failures()
{
	static int n = 0;
	return n;
}
inline int &passes()
{
	static int n = 0;
	return n;
}
inline void check(bool ok, const char *what, const char *file, int line)
{
	if (ok) {
		passes()++;
	} else {
		failures()++;
		std::printf("FAIL %s:%d: %s\n", file, line, what);
	}
}
inline int result(const char *name)
{
	std::printf("%s: %d checks passed, %d failed\n", name, passes(), failures());
	return failures() ? 1 : 0;
}
} // namespace dock_check

#define DOCK_CHECK(cond) dock_check::check(static_cast<bool>(cond), #cond, __FILE__, __LINE__)
