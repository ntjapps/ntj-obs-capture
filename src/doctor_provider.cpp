// Reads OBS and the plugin's settings for the NTJ Doctor's section (src/doctor_section.cpp builds it). Called by the
// doctor only while its window is open or refreshed, on OBS's user interface thread; nothing runs otherwise.
#include <cstring>
#include <string>

#include <obs.h>

#include "doctor/estimate.hpp"
#include "doctor/sysinfo.hpp"
#include "doctor_section.hpp"
#include "frame_tap.hpp"
#include "multiview.hpp"
#include "session.hpp"
#include "settings.hpp"
#include "version.hpp"

namespace ntjc {

namespace {

bool encoder_known(const std::string &id)
{
	const char *cur = nullptr;
	for (size_t i = 0; obs_enum_encoder_types(i, &cur); i++)
		if (id == cur)
			return true;
	return false;
}

} // namespace

std::string doctor_section_json()
{
	const Config cfg = settings::current_config();
	DoctorInput in;
	in.plugin_version = NTJ_PLUGIN_VERSION;
	in.limit = cfg.limit;
	in.wanted_fps = cfg.fps;
	in.not_found = cfg.missing.size();
	in.foreign = cfg.foreign;
	in.cpu_logical = ntj::doctor::cpu_cores();
	in.cpu_physical = ntj::doctor::cpu_physical_cores();
	in.disk_path = settings::recording_folder();

	obs_video_info ovi = {};
	if (obs_get_video_info(&ovi)) {
		in.main_fps_num = ovi.fps_num;
		in.main_fps_den = ovi.fps_den;
	}

	const Codec codec = codec_from(cfg.codec);
	const Quality quality = quality_from(cfg.quality);
	const bool software = cfg.encoder == "software";
	in.direct_encoder = encoder_chain(codec, quality, software, true, encoder_known).specs.front();
	in.canvas_encoder = encoder_chain(codec, quality, software, false, encoder_known).specs.front();

	const Health now = session::health();
	in.recording = now.active;
	in.recording_seconds = now.seconds;
	auto add_file = [&](DoctorFile &f) {
		for (const FileHealth &h : now.files) {
			if (h.name != f.name || h.multiview != f.multiview)
				continue;
			f.recording = h.recording;
			f.bytes = h.bytes;
			f.lost = h.lost;
			f.slots = h.slots;
			f.losing = h.losing;
			f.ever_lost = h.ever_lost;
		}
		in.files.push_back(f);
	};
	for (const ItemDef &d : cfg.items) {
		obs_source_t *src = obs_get_source_by_uuid(d.uuid.c_str());
		if (!src)
			continue;
		DoctorFile f;
		f.name = obs_source_get_name(src);
		f.canvas = obs_source_is_scene(src) || obs_source_is_group(src) || !FrameTap::can_tap(src);
		// A camera file has the raw picture, so its size counts before the filters (a crop is not in the file). A drawn source
		// or scene is recorded with its filters.
		f.src_w = f.canvas ? obs_source_get_width(src) : obs_source_get_base_width(src);
		f.src_h = f.canvas ? obs_source_get_height(src) : obs_source_get_base_height(src);
		f.sound = d.sound && !f.canvas;
		obs_source_release(src);
		add_file(f);
	}
	if (cfg.multiview && in.files.size() < kMaxItems) {
		DoctorFile f;
		f.name = multiview::kName;
		f.canvas = f.multiview = true;
		f.src_w = ovi.base_width;
		f.src_h = ovi.base_height;
		add_file(f);
	}
	return ntj::doctor::section_to_json(build_doctor_section(in));
}

} // namespace ntjc
