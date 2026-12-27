#include "multiview_layout.hpp"

namespace ntjc {

namespace {

// `count` places in rows of `columns`, from the corner x, y.
void add_scenes(MultiviewGrid &g, size_t count, size_t columns, float x, float y, float w, float h)
{
	for (size_t i = 0; i < count; i++)
		g.scenes.push_back({x + (float)(i % columns) * w, y + (float)(i / columns) * h, w, h});
}

} // namespace

MultiviewGrid multiview_grid(int kind, float w, float h)
{
	MultiviewGrid g;
	const float w2 = w / 2, h2 = h / 2, w4 = w / 4, h4 = h / 4;
	// Scenes only: 9, 16, 25. OBS's layout with 4 scenes (6) is not used: a recorded multiview has at least kMinScenes places.
	if (kind >= 7 && kind <= 9) {
		const size_t n = (size_t)kind - 4;
		add_scenes(g, n * n, n, 0, 0, w / (float)n, h / (float)n);
		return g;
	}
	g.main = true;
	switch (kind) {
	case 1: // 8 scenes at the top, preview and program below
		g.preview = {0, h2, w2, h2};
		g.program = {w2, h2, w2, h2};
		add_scenes(g, 8, 4, 0, 0, w4, h4);
		break;
	case 2: // program above preview at the left, 8 scenes at the right
		g.program = {0, 0, w2, h2};
		g.preview = {0, h2, w2, h2};
		add_scenes(g, 8, 2, w2, 0, w4, h4);
		break;
	case 3: // the same, the other way round
		g.program = {w2, 0, w2, h2};
		g.preview = {w2, h2, w2, h2};
		add_scenes(g, 8, 2, 0, 0, w4, h4);
		break;
	case 4: // preview and program in the middle of the top third, 24 scenes below
		g.preview = {w / 6, 0, w / 3, h / 3};
		g.program = {w2, 0, w / 3, h / 3};
		add_scenes(g, 24, 6, 0, h / 3, w / 6, h / 6);
		break;
	case 5: // 18 scenes below
		g.preview = {0, 0, w2, h2};
		g.program = {w2, 0, w2, h2};
		add_scenes(g, 18, 6, 0, h2, w / 6, h / 6);
		break;
	default: // 8 scenes below
		g.preview = {0, 0, w2, h2};
		g.program = {w2, 0, w2, h2};
		add_scenes(g, 8, 4, 0, h2, w4, h4);
		break;
	}
	return g;
}

Rect inside_frame(const Rect &p, float frame)
{
	return {p.x + frame, p.y + frame, p.w - 2 * frame, p.h - 2 * frame};
}

} // namespace ntjc
