#include "owner.hpp"

#include <algorithm>

#include "section.hpp"

namespace ntj::doctor {

std::string choose_owner(const std::vector<std::pair<std::string, int>> &offers)
{
	std::string best;
	int best_version = 0;
	size_t best_rank = 0;
	const auto &order = known_plugins();
	for (const auto &o : offers) {
		auto it = std::find(order.begin(), order.end(), o.first);
		if (it == order.end() || o.second <= 0)
			continue;
		size_t rank = static_cast<size_t>(it - order.begin());
		if (best.empty() || o.second > best_version || (o.second == best_version && rank < best_rank)) {
			best = o.first;
			best_version = o.second;
			best_rank = rank;
		}
	}
	return best;
}

} // namespace ntj::doctor
