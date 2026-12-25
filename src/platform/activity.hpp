#pragma once
// macOS lets the timers of a program run late and together, to save energy. OBS paces its pictures with such a timer, so
// pictures come late or are lost. As long as an Activity lives, macOS is asked for exact timers for the whole program, which is
// what Apple names it for: recording and sending of sound and pictures. libobs asks only against the "App Nap" of hidden programs.
// Make one only while something records or sends. Windows and Linux need nothing here: libobs asks Windows itself, and
// Linux keeps timers exact.

namespace ntj {
namespace platform {

class Activity {
public:
#ifdef __APPLE__
	explicit Activity(const char *reason); // activity_mac.mm
	~Activity();
#else
	explicit Activity(const char *) {}
	~Activity() {}
#endif
	Activity(const Activity &) = delete;
	Activity &operator=(const Activity &) = delete;

private:
#ifdef __APPLE__
	const void *token_ = nullptr;
#endif
};

} // namespace platform
} // namespace ntj
