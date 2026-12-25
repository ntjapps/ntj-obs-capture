#include "collect.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/config-file.h>
#include <util/platform.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <thread>

#include "encoders.hpp"
#include "measure_store.hpp"
#include "section.hpp"
#include "text.hpp"

namespace ntj::doctor {

namespace {

int64_t steady_ms()
{
	return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string str(const char *s)
{
	return s ? s : "";
}

struct AdapterSearch {
	uint32_t wanted = 0;
	bool found = false;
	std::string name;
};

bool adapter_cb(void *param, const char *name, uint32_t id)
{
	auto *s = static_cast<AdapterSearch *>(param);
	if (id == s->wanted) {
		s->found = true;
		s->name = str(name);
		return false;
	}
	return true;
}

void collect_graphics(PcInfo &pc)
{
	obs_video_info ovi = {};
	if (!obs_get_video_info(&ovi))
		return;
	AdapterSearch search;
	search.wanted = ovi.adapter;
	obs_enter_graphics();
	gs_enum_adapters(adapter_cb, &search);
	obs_leave_graphics();
	if (search.found) {
		pc.gpu_name = search.name;
		pc.software_render = is_software_renderer(search.name);
	} else {
#ifdef _WIN32
		// OBS leaves Microsoft's basic renderer out of its list but can still end up drawing with it.
		pc.gpu_name = "Microsoft Basic Render Driver";
		pc.software_render = true;
#endif
	}
}

std::string preset_of(obs_data_t *settings)
{
	for (const char *key : {"preset", "preset2", "target_usage"}) {
		const char *v = obs_data_get_string(settings, key);
		if (v && *v)
			return v;
	}
	return std::string();
}

// In Advanced output mode OBS keeps the settings of the stream encoder in streamEncoder.json in the profile folder,
// not in the profile's config. Only the preset and the bitrate are taken from it; the file has no stream key.
void read_advanced_stream_encoder(ObsInfo &o)
{
	char *dir = obs_frontend_get_current_profile_path();
	if (!dir)
		return;
	std::string file = std::string(dir) + "/streamEncoder.json";
	bfree(dir);
	char *text = os_quick_read_utf8_file(file.c_str());
	if (!text)
		return;
	std::string body = text;
	bfree(text);
	StreamEncoderFile parsed;
	if (!read_stream_encoder_file(body, parsed))
		return;
	o.stream_preset = parsed.preset;
	o.stream_bitrate_kbps = parsed.bitrate_kbps;
}

void collect_stream_encoder(ObsInfo &o)
{
	if (config_t *cfg = obs_frontend_get_profile_config())
		o.advanced_output = str(config_get_string(cfg, "Output", "Mode")) == "Advanced";
	if (o.streaming) {
		obs_output_t *out = obs_frontend_get_streaming_output();
		if (out) {
			if (obs_encoder_t *enc = obs_output_get_video_encoder(out)) {
				o.stream_width = static_cast<int>(obs_encoder_get_width(enc));
				o.stream_height = static_cast<int>(obs_encoder_get_height(enc));
				o.stream_encoder = stream_encoder_title(str(obs_encoder_get_id(enc)));
				o.stream_kind = stream_encoder_kind(str(obs_encoder_get_id(enc)));
				if (obs_data_t *s = obs_encoder_get_settings(enc)) {
					o.stream_preset = preset_of(s);
					o.stream_bitrate_kbps = static_cast<int>(obs_data_get_int(s, "bitrate"));
					obs_data_release(s);
				}
			}
			o.net_total_frames = obs_output_get_total_frames(out);
			o.net_dropped_frames = obs_output_get_frames_dropped(out);
			obs_output_release(out);
			if (!o.stream_encoder.empty())
				return;
		}
	}
	config_t *cfg = obs_frontend_get_profile_config();
	if (!cfg)
		return;
	if (o.advanced_output) {
		std::string id = str(config_get_string(cfg, "AdvOut", "Encoder"));
		if (!id.empty()) {
			o.stream_encoder = stream_encoder_title(id);
			o.stream_kind = stream_encoder_kind(id);
		}
		read_advanced_stream_encoder(o);
		// OBS can scale its own stream down in Advanced mode.
		rescale_size(static_cast<int>(config_get_int(cfg, "AdvOut", "RescaleFilter")),
			     str(config_get_string(cfg, "AdvOut", "RescaleRes")), o.stream_width, o.stream_height);
		return;
	}
	std::string id = str(config_get_string(cfg, "SimpleOutput", "StreamEncoder"));
	if (id.empty())
		return;
	o.stream_encoder = stream_encoder_title(id);
	o.stream_kind = stream_encoder_kind(id);
	o.stream_bitrate_kbps = static_cast<int>(config_get_uint(cfg, "SimpleOutput", "VBitrate"));
	if (id == "x264_lowcpu")
		o.stream_preset = "ultrafast";
	else if (o.stream_encoder == "x264")
		o.stream_preset = str(config_get_string(cfg, "SimpleOutput", "Preset"));
	else if (o.stream_encoder == "NVIDIA NVENC")
		o.stream_preset = str(config_get_string(cfg, "SimpleOutput", "NVENCPreset2"));
}

ObsInfo collect_obs()
{
	ObsInfo o;
	o.version = str(obs_get_version_string());
	obs_video_info ovi = {};
	if (obs_get_video_info(&ovi)) {
		o.base_width = static_cast<int>(ovi.base_width);
		o.base_height = static_cast<int>(ovi.base_height);
		o.out_width = static_cast<int>(ovi.output_width);
		o.out_height = static_cast<int>(ovi.output_height);
		o.fps = ovi.fps_den ? static_cast<double>(ovi.fps_num) / ovi.fps_den : 0;
		o.total_frames = obs_get_total_frames();
		o.lagged_frames = obs_get_lagged_frames();
		if (video_t *v = obs_get_video())
			o.skipped_frames = video_output_get_skipped_frames(v);
		o.render_ms = static_cast<double>(obs_get_average_frame_time_ns()) / 1e6;
	}
	o.streaming = obs_frontend_streaming_active();
	o.recording = obs_frontend_recording_active();
	collect_stream_encoder(o);
	return o;
}

std::vector<EncoderInfo> collect_encoders()
{
	std::vector<EncoderInfo> out;
	for (Encoder e : {Encoder::X264, Encoder::QuickSync, Encoder::Nvenc, Encoder::Amf}) {
		EncoderInfo info;
		info.encoder = e;
		info.obs_id = obs_encoder_id(e);
		const char *id;
		for (size_t i = 0; obs_enum_encoder_types(i, &id); i++) {
			if (info.obs_id == id) {
				info.registered = true;
				break;
			}
		}
		out.push_back(info);
	}
	return out;
}

Ways collect_ways()
{
	Ways w;
	w.ndi = obs_get_source_output_flags("ntj_ndi_source") != 0 || obs_get_source_output_flags("ndi_source") != 0;
	w.media = obs_get_source_output_flags("ffmpeg_source") != 0;
	w.browser = obs_get_source_output_flags("browser_source") != 0;
	return w;
}

void first_module(void *param, obs_module_t *module)
{
	auto *out = static_cast<obs_module_t **>(param);
	if (!*out)
		*out = module;
}

// OBS's folder for the settings of plugins, which follows its portable mode. OBS tells it only as the folder of a
// module (that folder plus the module's name), so any loaded module will do. "" when OBS has none.
std::string module_config_root()
{
	obs_module_t *module = nullptr;
	obs_enum_modules(first_module, &module);
	if (!module)
		return std::string();
	char *own = obs_module_get_config_path(module, "");
	if (!own)
		return std::string();
	std::string path = own;
	bfree(own);
	while (!path.empty() && (path.back() == '/' || path.back() == '\\'))
		path.pop_back();
	size_t cut = path.find_last_of("/\\");
	return cut == std::string::npos ? std::string() : path.substr(0, cut);
}

} // namespace

std::string config_folder()
{
	std::string path = module_config_root();
	if (path.empty()) {
		char *base = os_get_config_path_ptr("obs-studio/plugin_config");
		if (!base)
			return std::string();
		path = base;
		bfree(base);
	}
	path += "/ntj-doctor";
	os_mkdirs(path.c_str());
	// A portable OBS gives a path from its program folder; the drive, for the free space, needs the whole path.
	if (char *full = os_get_abs_path_ptr(path.c_str())) {
		path = full;
		bfree(full);
	}
	return path;
}

std::string measurements_file()
{
	std::string f = config_folder();
	return f.empty() ? f : f + "/measurements.json";
}

std::string default_report_file()
{
	std::string f = config_folder();
	return f.empty() ? f : f + "/ntj-doctor-report.txt";
}

double CpuUseSampler::use_percent()
{
	// A reading from long ago says what the processor did on average since then, not what it does now.
	if (!last_.ok || cpu_sample_too_old(steady_ms() - last_ms_)) {
		last_ = read_cpu_sample();
		last_ms_ = steady_ms();
	}
	int64_t wait = 250 - (steady_ms() - last_ms_);
	if (wait > 0)
		std::this_thread::sleep_for(std::chrono::milliseconds(wait));
	CpuSample now_sample = read_cpu_sample();
	double use = cpu_use_between(last_, now_sample);
	last_ = now_sample;
	last_ms_ = steady_ms();
	return use;
}

int offered_version(const std::string &plugin)
{
	proc_handler_t *ph = obs_get_proc_handler();
	if (!ph)
		return 0;
	calldata_t cd = {};
	long long version = 0;
	bool called = proc_handler_call(ph, ("ntj_doctor_offer_" + plugin).c_str(), &cd);
	if (called)
		calldata_get_int(&cd, "version", &version);
	calldata_free(&cd);
	return called && version > 0 && version < 1000000 ? static_cast<int>(version) : 0;
}

std::vector<SectionEntry> collect_sections()
{
	std::vector<SectionEntry> out;
	proc_handler_t *ph = obs_get_proc_handler();
	if (!ph)
		return out;
	for (const std::string &name : known_plugins()) {
		calldata_t cd = {};
		bool called = proc_handler_call(ph, ("ntj_doctor_section_" + name).c_str(), &cd);
		if (!called) {
			calldata_free(&cd);
			continue;
		}
		const char *json = nullptr;
		calldata_get_string(&cd, "json", &json);
		std::string text = json ? json : "";
		calldata_free(&cd);

		SectionEntry e;
		e.plugin = name;
		ParseResult r = parse_section(text, name);
		e.ok = r.ok;
		e.error = redact(r.error);
		if (r.ok)
			e.section = std::move(r.section);
		for (const std::string &p : r.problems)
			blog(LOG_INFO, "[ntj-doctor] section of %s: %s", name.c_str(), redact(p).c_str());
		if (!r.ok)
			blog(LOG_WARNING, "[ntj-doctor] section of %s refused: %s", name.c_str(), e.error.c_str());
		out.push_back(std::move(e));
	}
	return out;
}

Model collect_model(CpuUseSampler &sampler)
{
	Model m;
	m.pc.cpu_name = cpu_name();
	m.pc.cores = cpu_cores();
	m.pc.physical_cores = cpu_physical_cores();
	memory_mb(m.pc.mem_total_mb, m.pc.mem_free_mb);
	collect_graphics(m.pc);
	m.pc.cpu_use_percent = sampler.use_percent();
	m.obs = collect_obs();
	m.ways = collect_ways();
	m.encoders = collect_encoders();
	m.sections = collect_sections();

	std::vector<Measured> sets = load_measurements();
	if (const Measured *found = find_set(sets, m.pc.cpu_name, m.obs.version))
		m.measured = *found;
	else {
		m.measured.cpu_name = m.pc.cpu_name;
		m.measured.obs_version = m.obs.version;
	}

	// Free space of the drives that the plugins write to, and of the drive of OBS's settings.
	std::string config = config_folder();
	m.config_drive = drive_of(config);
	auto add_drive = [&m](const std::string &path) {
		std::string drive = drive_of(path);
		if (drive.empty())
			return;
		for (const DiskInfo &d : m.disks) {
			if (d.drive == drive)
				return;
		}
		DiskInfo d;
		d.drive = drive;
		d.free_kb = disk_free_kb(path);
		m.disks.push_back(d);
	};
	for (const SectionEntry &e : m.sections) {
		if (e.ok)
			add_drive(e.section.disk_path);
	}
	add_drive(config);
	return m;
}

std::vector<Measured> load_measurements()
{
	std::vector<Measured> sets;
	std::string file = measurements_file();
	if (file.empty())
		return sets;
	char *text = os_quick_read_utf8_file(file.c_str());
	if (!text)
		return sets;
	std::string body = text;
	bfree(text);
	store_from_json(body, sets);
	return sets;
}

bool save_measurements(const std::vector<Measured> &sets)
{
	std::string file = measurements_file();
	if (file.empty())
		return false;
	std::string body = store_to_json(sets);
	return write_text_file(file, body);
}

// OBS's own safe write logs the whole path when it fails, and that path holds the name of the user. So the
// file is written under a temporary name here, and replaced; nothing is logged and nothing is left behind.
bool write_text_file(const std::string &path, const std::string &text)
{
	if (path.empty())
		return false;
	std::string temp = path + "." + std::to_string(os_gettime_ns() / 1000) + ".ntjtmp";
	if (!os_quick_write_utf8_file(temp.c_str(), text.c_str(), text.size(), false)) {
		os_unlink(temp.c_str());
		return false;
	}
	if (os_safe_replace(path.c_str(), temp.c_str(), nullptr) != 0) {
		os_unlink(temp.c_str());
		return false;
	}
	return true;
}

} // namespace ntj::doctor
