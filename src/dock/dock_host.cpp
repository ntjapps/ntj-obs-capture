#include "dock_host.hpp"

#include "panel_path.hpp"
#include "panel_text.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/platform.h>

#include <string>

namespace ntj {
namespace dock {

namespace {
ntj_panel_detach_fn g_detach = nullptr; // set while the dock exists
std::string g_id;
Spec g_spec;

// The panel can be older or newer than the plugin: it gets what it has room for.
int32_t read_state(void *ctx, ntj_panel_state *out)
{
	ntj_panel_state state = {};
	return g_spec.read(ctx, &state) == 1 ? hand_over(state, out) : 0;
}
} // namespace

bool add(const Spec &spec)
{
	if (g_detach)
		return true;
	const char *binary = obs_get_module_binary_path(obs_current_module());
	const PanelPath where = panel_path(binary ? binary : "");
	if (where.files.empty())
		return false;
	const char *name = where.module.c_str();
	std::string path;
	for (const std::string &file : where.files) {
		if (path.empty() && os_file_exists(file.c_str()))
			path = file;
	}
	if (path.empty()) {
		blog(LOG_INFO, "[%s] side panel not installed", name);
		return false;
	}
	void *dll = os_dlopen(path.c_str()); // never closed: Qt can still hold pointers into it
	ntj_panel_abi_fn abi = nullptr;
	ntj_panel_create_fn create = nullptr;
	ntj_panel_detach_fn detach = nullptr;
	if (dll) {
		abi = (ntj_panel_abi_fn)os_dlsym(dll, "ntj_panel_abi");
		create = (ntj_panel_create_fn)os_dlsym(dll, "ntj_panel_create");
		detach = (ntj_panel_detach_fn)os_dlsym(dll, "ntj_panel_detach");
	}
	void *widget = nullptr;
	if (abi && create && detach && abi() == NTJ_PANEL_ABI) {
		ntj_panel_host host = {};
		host.abi = NTJ_PANEL_ABI;
		host.size = sizeof(host);
		host.ctx = spec.ctx;
		g_spec = spec;
		host.read = read_state;
		host.start = spec.start;
		host.stop = spec.stop;
		host.open_settings = spec.open_settings;
		widget = create(&host);
	}
	if (!widget) {
		blog(LOG_WARNING, "[%s] side panel not loaded, use the Tools menu", name);
		return false;
	}
	if (!obs_frontend_add_dock_by_id(spec.id, spec.title, widget)) {
		detach(); // nobody owns the widget: this deletes it
		blog(LOG_WARNING, "[%s] side panel not loaded, use the Tools menu", name);
		return false;
	}
	g_detach = detach;
	g_id = spec.id;
	blog(LOG_INFO, "[%s] side panel added to the Docks menu", name);
	return true;
}

void remove()
{
	if (!g_detach)
		return;
	g_detach(); // no call into the plugin from here on
	g_detach = nullptr;
	obs_frontend_remove_dock(g_id.c_str());
}

bool added()
{
	return g_detach != nullptr;
}

} // namespace dock
} // namespace ntj
