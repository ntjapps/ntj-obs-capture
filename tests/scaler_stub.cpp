// Stands in front of libobs's video_scaler_create, so that a test can let it fail: no camera picture that reaches it fails by
// itself. The program is searched before libobs, also for the plugin that it loads.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>

#include <atomic>

#include <media-io/video-scaler.h>

std::atomic<bool> g_scaler_fails{false};
std::atomic<int> g_scaler_failed{0}; // how often it was asked meanwhile

extern "C" int video_scaler_create(video_scaler_t **scaler, const struct video_scale_info *dst, const struct video_scale_info *src,
				   enum video_scale_type type)
{
	using Fn = int (*)(video_scaler_t **, const struct video_scale_info *, const struct video_scale_info *, enum video_scale_type);
	static const Fn real = (Fn)dlsym(RTLD_NEXT, "video_scaler_create");
	if (g_scaler_fails) {
		g_scaler_failed++;
		return VIDEO_SCALER_FAILED;
	}
	return real ? real(scaler, dst, src, type) : VIDEO_SCALER_FAILED;
}
