// Takes the pictures of a camera in RAM, before OBS uploads them, and gives them to an own video_t.
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include <obs.h>

namespace ntjc {

struct TapConfig {
	uint32_t limit = 720; // short side of the file (see fit_size); 0 = the size of the camera
	uint32_t fps_num = 30, fps_den = 1;
	bool prefer_i420 = false; // x264 reads the file: I420 for the formats where that is cheaper to make than NV12
};

struct TapStats {
	uint64_t received = 0; // pictures from the camera
	uint64_t written = 0;  // new pictures given to the encoder
	uint64_t repeated = 0; // pictures repeated to keep the frame rate
	uint64_t dropped = 0;  // pictures the encoder had no room for, or that were replaced
	uint64_t replaced = 0; // pictures of the camera that the worker was too slow for: replaced before they reached the video_t
	uint64_t used = 0;     // pictures of the camera that the file needed (of a 60 fps camera into a file of 30 every second one)
	uint64_t lost = 0;     // of `used`, the ones that are not in the file: replaced, no room at the encoder, or thrown away by OBS
	                       // while its video thread was late (HandoverLoss), or not converted. A repeat of the last picture that
	                       // finds no room is not one of them: the file shows the same picture anyway
	uint64_t unconverted = 0; // of `lost`, the ones that OBS's scaler could not convert: the file repeats the picture before
	uint64_t last_ns = 0;  // os_gettime_ns() of the last picture from the camera
};

class FrameTap {
public:
	// Registers the hidden filter; once, in obs_module_load.
	static void register_filter();
	// True for an async video source, and for a source whose active child is one.
	static bool can_tap(obs_source_t *source);

	// Attaches the hidden filter. OBS writes it into the scene collection if it saves during a recording; it removes itself at the next load.
	static std::unique_ptr<FrameTap> create(obs_source_t *source, const TapConfig &config, std::string &error);
	// Removes the filter and closes the video_t. The encoder must have stopped before.
	virtual ~FrameTap() = default;

	// nullptr until the first picture has arrived, because the size and format come from the camera.
	// Later changes of the camera's size or format are scaled into the same video_t.
	virtual video_t *video() = 0;
	// Takes only every second new picture and repeats the others, which costs the encoder almost nothing.
	virtual void set_half_rate(bool on) = 0;
	// Takes the filter off the source and lets go of it (the "showing" reference too), and the tap does not put it back. The
	// worker and the video_t go on, repeating the last picture. For a file that does not finish: its encoder still reads from
	// the video_t, but nothing may hold the source any more.
	virtual void release_source() = 0;
	virtual TapStats stats() const = 0;
};

} // namespace ntjc
