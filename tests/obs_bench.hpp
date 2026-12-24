// OBS without its window for the headless tests: start, test cameras, a normal stream, and measuring.
// The same file is in ntj-obs-vertical and ntj-obs-capture; change both.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <obs.h>

namespace bench {

// Starts libobs on the X display of the test (software OpenGL) and loads obs-x264, obs-ffmpeg and
// obs-outputs. Returns "" or the reason why it failed.
std::string start_obs(uint32_t width = 1920, uint32_t height = 1080, uint32_t fps = 60);
// Loads the plugin under test. Returns "" or a reason.
std::string load_plugin(const char *path, const char *data_path);
void stop_obs();

// An async source like a camera that sends pictures from its own thread. The picture moves, carries small
// text-like detail and a frame number that can be read back from the pixels. It costs very little.
struct Camera {
	uint32_t width = 1920, height = 1080, fps = 30;
	video_format format = VIDEO_FORMAT_NV12;
	uint32_t seed = 0; // another picture for every camera
};
obs_source_t *create_camera(const char *name, const Camera &camera); // release with obs_source_release
void pause_camera(obs_source_t *camera, bool paused);                // as if the cable were pulled

// OBS's own stream: x264 and AAC to an output that throws the packets away.
class MainStream {
public:
	static std::unique_ptr<MainStream> start(const char *x264_preset, int bitrate_kbps, std::string &error);
	virtual ~MainStream() = default; // stops it
	virtual obs_encoder_t *video_encoder() = 0;
	virtual obs_encoder_t *audio_encoder() = 0;
	virtual uint64_t packets() const = 0;
};

// Receives one RTMP stream on this machine with ffmpeg and writes it to a file.
class Receiver {
public:
	static std::unique_ptr<Receiver> start(int port, const std::string &file, std::string &error);
	virtual ~Receiver() = default;
	virtual std::string url() const = 0; // rtmp://127.0.0.1:port/live
	virtual void stop() = 0;             // ends ffmpeg and waits until the file is complete
};

struct Usage {
	double cpu = 0;           // processor seconds of this process per second; 1 = one full core
	uint32_t lagged = 0;      // frames that the renderer was late for
	uint32_t skipped = 0;     // frames that the main encoder skipped
	uint32_t total = 0;       // frames of the main output
	double render_ms = 0;     // average time of a frame in the renderer
	uint64_t rss_mb = 0;      // memory of the process at the end
};
Usage measure(double seconds);

// CPU time of every thread of this process, so that drawing can be told from the work of a plugin.
// Threads of libobs are named with os_set_thread_name; Linux keeps 15 characters. In this process:
//   "libobs: graphic"  the renderer: draws scene and sources, converts the canvas to NV12 (all of Mesa's
//                      software drawing happens here or in its workers)
//   "llvmpipe-N"       Mesa's software OpenGL workers (start_obs sets LP_NUM_THREADS=1 when it is unset)
//   "video-io: video"  main video output: hands the raw frames to the encoders and raw video callbacks
//   "audio-io: audio"  mixer of the audio
//   "obs gpu encode "  texture encoders only (none with x264)
//   "rtmp-stream: se"  send thread of OBS's own RTMP output
//   the process name   x264's threads and the encoder thread have no name of their own: Linux gives them the
//                      name of the thread that opened the encoder, here the process (the test program)
//   "ntj-bench-cam"    the threads of the test cameras
// Threads of a plugin carry the name that the plugin gives them (or the process name when it gives none).
// Drawing = cpu_of("libobs: graphic") + cpu_of("llvmpipe"); that part belongs to the machine, not to a plugin.
struct ThreadCpu {
	std::string name;
	int tid = 0;
	double cpu = 0; // processor seconds per second of the window; 1 = one full core
};
// Waits `seconds`, then returns the threads sorted by cost, most expensive first. A thread that started
// during the window counts from its start; a thread that ended during it is not in the list.
std::vector<ThreadCpu> measure_threads(double seconds);
// Sum of the cost of all threads whose name contains name_part.
double cpu_of(const std::vector<ThreadCpu> &threads, const std::string &name_part);
std::string cpu_name(); // for the table in the README

} // namespace bench
