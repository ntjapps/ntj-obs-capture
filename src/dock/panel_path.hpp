// Where the side panel of a plugin can be. No libobs, no Qt.
#pragma once

#include <string>
#include <vector>

namespace ntj {
namespace dock {

struct PanelPath {
	std::string module;             // the plugin's name, without folder and ending
	std::vector<std::string> files; // in the order to try; empty when `plugin` names no file
};

// `plugin`: the file of the plugin, as OBS gives it.
//   Windows          <folder>/<module>.dll                          -> <folder>/<module>-panel.dll
//   Linux, own user  .../<module>/bin/64bit/<module>.so             -> the same folder
//   macOS            <module>.plugin/Contents/MacOS/<module>        -> the same folder (the files have no ending)
//   Linux, package   /usr/lib/<system>/obs-plugins/<module>.so      -> .../obs-plugins/<module>/<module>-panel.so, because OBS
//                                                                      takes every .so in obs-plugins itself for a plugin
inline PanelPath panel_path(const std::string &plugin)
{
	PanelPath p;
	const size_t slash = plugin.find_last_of("/\\");
	const std::string folder = slash == std::string::npos ? "" : plugin.substr(0, slash + 1);
	const std::string file = plugin.substr(folder.size());
	const size_t dot = file.find_last_of('.');
	p.module = file.substr(0, dot);
	if (p.module.empty())
		return p;
	const std::string panel = p.module + "-panel" + (dot == std::string::npos ? "" : file.substr(dot));
	p.files = {folder + panel, folder + p.module + "/" + panel};
	return p;
}

} // namespace dock
} // namespace ntj
