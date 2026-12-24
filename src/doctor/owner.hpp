// Which plugin shows the menu entry. No libobs calls in here.
#pragma once

#include <string>
#include <utility>
#include <vector>

namespace ntj::doctor {

// `offers` are (plugin, doctor version) of the plugins that offered one. The highest version wins; at the same
// version the plugin that comes first in known_plugins() wins. Empty when nobody offered anything valid.
std::string choose_owner(const std::vector<std::pair<std::string, int>> &offers);

} // namespace ntj::doctor
