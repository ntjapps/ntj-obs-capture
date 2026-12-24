// A very small test helper, so the tests need no library.
#pragma once

#include <cstdio>

namespace check {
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
} // namespace check

#define CHECK(cond)                                                                           \
	do {                                                                                  \
		if (cond) {                                                                   \
			check::passes()++;                                                    \
		} else {                                                                      \
			check::failures()++;                                                  \
			std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
		}                                                                             \
	} while (0)

#define CHECK_EQ(a, b)                                                                        \
	do {                                                                                  \
		if ((a) == (b)) {                                                             \
			check::passes()++;                                                    \
		} else {                                                                      \
			check::failures()++;                                                  \
			std::printf("FAIL %s:%d: %s == %s\n", __FILE__, __LINE__, #a, #b);    \
		}                                                                             \
	} while (0)

#define CHECK_STR(a, b)                                                                       \
	do {                                                                                  \
		std::string va_ = (a), vb_ = (b);                                             \
		if (va_ == vb_) {                                                             \
			check::passes()++;                                                    \
		} else {                                                                      \
			check::failures()++;                                                  \
			std::printf("FAIL %s:%d: '%s' != '%s'\n", __FILE__, __LINE__,         \
				    va_.c_str(), vb_.c_str());                                \
		}                                                                             \
	} while (0)
