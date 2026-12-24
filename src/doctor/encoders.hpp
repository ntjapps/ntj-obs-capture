// How the doctor names and sets the OBS encoders that take pictures from memory. No libobs calls in here.
#pragma once

#include <string>
#include <utility>
#include <vector>

#include "model.hpp"
#include "section.hpp"

namespace ntj::doctor {

// The id that OBS knows the encoder by: the version that takes frames from memory.
const char *obs_encoder_id(Encoder e);
// What a person calls it.
const char *encoder_title(Encoder e);
// The cheap preset that a trial uses when no workload asks for one.
const char *trial_preset(Encoder e);
bool is_hardware(Encoder e);
// False for NVENC: obs_nvenc_h264_soft asks OBS for the mix of its video (obs_encoder_video_tex_active), and a
// video_t of our own has none, so OBS would crash. It is registered, but cannot be tried from here.
bool can_measure(Encoder e);
// "obs_x264" and so on back to the encoder, or None.
Encoder encoder_from_obs_id(const std::string &id);

// What a person calls the encoder that OBS or a profile names by id: "obs_x264", "x264_lowcpu", "jim_nvenc",
// "obs_qsv11", "h264_texture_amf", "amd" and so on. An id that is not known is returned as it is.
std::string stream_encoder_title(const std::string &id);

// The same as one of the four, None for an id that is not known.
Encoder stream_encoder_kind(const std::string &id);

// The settings of an encoder that change what a picture costs. A measurement is only used for the same setup.
struct EncodeSetup {
	std::string rate_control = "cbr"; // cbr, crf, cqp or icq
	int quality = 0;                  // the value for crf, cqp or icq; 0: the encoder's default. Always 0 for cbr.
	int bframes = -1;                 // -1: the encoder's default
	std::string profile;              // lower case; empty: the encoder's default
	int threads = 0;                  // 0: the encoder decides
	int bitrate_kbps = 6000;          // only for cbr, else 0
};

// Cleans up what a plugin or a measurement says: an unknown or empty rate control is cbr; a cbr has no quality and
// a bitrate (6000 when none is given); the others have no bitrate.
EncodeSetup make_setup(const std::string &rate_control, int quality, int bframes, const std::string &profile, int threads,
		       int bitrate_kbps);
EncodeSetup setup_of(const Workload &w);
EncodeSetup setup_of(const Measurement &m);
bool operator==(const EncodeSetup &a, const EncodeSetup &b);
// A few words for a label, "" for the plain default: "constant quality 20".
std::string setup_text(const EncodeSetup &s);

struct EncoderSettings {
	std::vector<std::pair<std::string, std::string>> strings;
	std::vector<std::pair<std::string, long long>> ints;
};

// Settings for the OBS encoder: the rate control and its value, B-frames and profile when given, a key frame every
// 2 seconds, the preset under the name that the encoder uses (x264 "preset", Quick Sync "target_usage", NVENC
// "preset", AMF "preset"), and the thread count for x264. x264 takes crf or cqp. OBS has no constant quantizer
// for x264 of its own, so cqp stays on CRF (the quality as crf) and x264opts gets "qp=<quality>" after the threads,
// which is what NTJ Capture sets ("threads=1 qp=21"). The hardware encoders take the quality as cqp (Quick Sync: icq).
EncoderSettings encoder_settings(Encoder e, const std::string &preset, const EncodeSetup &setup);

// What OBS keeps in streamEncoder.json of a profile (Advanced output): only the preset (or Quick Sync's target
// usage) and the bitrate are read, nothing else of the file is kept. False when the text is not a JSON object.
struct StreamEncoderFile {
	std::string preset; // empty when the file does not say
	int bitrate_kbps = 0;
};
bool read_stream_encoder_file(const std::string &text, StreamEncoderFile &out);

// The size that OBS's Advanced output scales its own stream to: `filter` is AdvOut/RescaleFilter (0 is "off", as
// OBS_SCALE_DISABLE) and `res` is AdvOut/RescaleRes ("1280x720"). False, and `w` and `h` untouched, when the filter
// is off or the text is not a size of 16 to 16384 pixels each way.
bool rescale_size(int filter, const std::string &res, int &w, int &h);

} // namespace ntj::doctor
