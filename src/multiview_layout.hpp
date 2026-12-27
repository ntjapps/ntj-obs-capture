// Where the pictures of the recorded multiview sit. No libobs calls in here, so that it is unit tested without OBS.
#pragma once

#include <cstddef>
#include <vector>

namespace ntjc {

constexpr size_t kMinScenes = 8; // a recorded multiview has room for at least so many scenes

struct Rect {
	float x = 0, y = 0, w = 0, h = 0;
};

// The places of a multiview of the size w x h. Each place holds its frame (the red or green box) and the picture inside it.
struct MultiviewGrid {
	bool main = false; // preview and program are shown
	Rect preview, program;
	std::vector<Rect> scenes; // in the order of OBS's scene list
};

// `kind` is the number that OBS stores for its own multiview (user.ini, BasicWindow/MultiviewLayout). A number that is not known
// gives the first one, as in OBS: preview and program at the top, 8 scenes below. So does the layout
// with 4 scenes only, which has less than kMinScenes.
MultiviewGrid multiview_grid(int kind, float w, float h);

// The picture inside a place, without the frame.
Rect inside_frame(const Rect &place, float frame);

// What the box around a scene says. Live wins when a scene is live and selected.
enum class Box { None, Selected, Live };
inline Box box_of(bool live, bool selected)
{
	return live ? Box::Live : selected ? Box::Selected : Box::None;
}

} // namespace ntjc
