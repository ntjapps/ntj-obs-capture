#include "multiview.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <graphics/graphics.h>
#include <graphics/matrix4.h>
#include <obs-frontend-api.h>
#include <util/config-file.h>

#include "multiview_layout.hpp"

namespace ntjc {
namespace multiview {

namespace {

const char *kId = "ntj_capture_multiview";

// ARGB. Red and green are the ones of OBS's multiview.
constexpr uint32_t kLive = 0xFFD00000, kSelected = 0xFF00D000, kNoBox = 0xFF999999, kBlack = 0xFF000000,
		   kUnderName = 0xB0000000, kSafeArea = 0xFFD0D0D0;

std::thread::id g_ui_thread;

// A scene that is held as visible. One that stays in the multiview keeps its Held, so that its sources never notice a refresh.
struct Held {
	obs_source_t *src;
	explicit Held(obs_source_t *s) : src(obs_source_get_ref(s))
	{
		if (src)
			obs_source_inc_showing(src);
	}
	~Held()
	{
		if (src)
			obs_source_dec_showing(src);
		obs_source_release(src);
	}
	Held(const Held &) = delete;
	Held &operator=(const Held &) = delete;
};

// The newest version of OBS's text source; "" when its plugin is not there (obs_get_latest_input_type_id would end OBS then).
std::string text_source_id(const char *plain)
{
	std::string found;
	const char *id = nullptr, *unversioned = nullptr;
	for (size_t i = 0; obs_enum_input_types2(i, &id, &unversioned); i++)
		if (id && unversioned && !std::strcmp(unversioned, plain))
			found = id;
	const char *latest = found.empty() ? nullptr : obs_get_latest_input_type_id(plain);
	return latest ? latest : found;
}

// A name, drawn once by OBS's own text source.
struct Label {
	std::string text;
	int size;
	obs_source_t *src = nullptr; // null: no text source in this OBS, so no name is drawn
	Label(const std::string &t, int px) : text(t), size(px)
	{
#if defined(_WIN32)
		const char *id = "text_gdiplus", *face = "Arial";
#elif defined(__APPLE__)
		const char *id = "text_ft2_source", *face = "Helvetica";
#else
		const char *id = "text_ft2_source", *face = "Monospace";
#endif
		const std::string type = text_source_id(id);
		if (type.empty())
			return;
		obs_data_t *font = obs_data_create(), *d = obs_data_create();
		obs_data_set_string(font, "face", face);
		obs_data_set_int(font, "flags", OBS_FONT_BOLD);
		obs_data_set_int(font, "size", px);
		obs_data_set_obj(d, "font", font);
		obs_data_set_string(d, "text", t.c_str());
		src = obs_source_create_private(type.c_str(), "ntj-capture multiview name", d);
		obs_data_release(d);
		obs_data_release(font);
	}
	~Label() { obs_source_release(src); }
	Label(const Label &) = delete;
	Label &operator=(const Label &) = delete;
};

struct Shown {
	std::shared_ptr<Held> scene;
	std::string name;
	std::shared_ptr<Label> label; // null: OBS is set to show no names
};

// All that one picture needs. Never changed after it was made: a refresh makes a new one.
struct View {
	MultiviewGrid grid;
	std::vector<Shown> scenes;
	std::shared_ptr<Held> preview; // Studio Mode only
	std::shared_ptr<Label> preview_label, program_label;
	bool safe_areas = false;
};

struct State {
	uint32_t w = 0, h = 0;
	std::mutex mx;
	std::shared_ptr<const View> view; // under mx
	bool closed = false;              // under mx
	const obs_source_t *live = nullptr; // the scene that is on air, only ever compared; under mx
	std::atomic<uint32_t> every{1};   // the scenes are drawn for every so many frames of OBS
	// OBS's drawing thread only:
	float since_refresh = 0;
	// Studio Mode can put a private copy of a scene on air. The copy that was last seen there, and the scene it was made from.
	obs_weak_source_t *copy = nullptr, *original = nullptr;
	uint32_t frame = 0;               // since the scenes were drawn into `kept`
	bool have_kept = false;
	gs_texrender_t *kept = nullptr;   // the last picture, shown again for the frames between; freed by mv_destroy
};
using StatePtr = std::shared_ptr<State>;

std::mutex g_mx;
std::vector<StatePtr> g_states; // the ones that are recorded
std::atomic<bool> g_task_waits{false};

std::shared_ptr<const View> view_of(State &s)
{
	std::lock_guard<std::mutex> lk(s.mx);
	return s.view;
}

std::shared_ptr<Held> hold(obs_source_t *src, const View *old)
{
	if (!src)
		return nullptr;
	if (old) {
		for (const Shown &o : old->scenes)
			if (o.scene->src == src)
				return o.scene;
		if (old->preview && old->preview->src == src)
			return old->preview;
	}
	return std::make_shared<Held>(src);
}

std::shared_ptr<Label> label_for(const std::string &text, float place_h, const View *old)
{
	const int px = std::max(8, (int)(place_h / 12));
	auto same = [&](const std::shared_ptr<Label> &l) { return l && l->size == px && l->text == text; };
	if (old) {
		for (const Shown &o : old->scenes)
			if (same(o.label))
				return o.label;
		for (const auto &l : {old->preview_label, old->program_label})
			if (same(l))
				return l;
	}
	return std::make_shared<Label>(text, px);
}

// What OBS shows now. OBS's user interface thread.
std::shared_ptr<const View> look(const State &s, const View *old)
{
	int kind = 0;
	bool names = true;
	auto v = std::make_shared<View>();
	v->safe_areas = true;
	if (config_t *c = obs_frontend_get_user_config()) {
		kind = (int)config_get_int(c, "BasicWindow", "MultiviewLayout");
		names = config_get_bool(c, "BasicWindow", "MultiviewDrawNames");
		v->safe_areas = config_get_bool(c, "BasicWindow", "MultiviewDrawAreas");
	}
	v->grid = multiview_grid(kind, (float)s.w, (float)s.h);

	obs_frontend_source_list list = {};
	obs_frontend_get_scenes(&list);
	for (size_t i = 0; i < list.sources.num && v->scenes.size() < v->grid.scenes.size(); i++) {
		obs_source_t *src = list.sources.array[i];
		obs_data_t *priv = obs_source_get_private_settings(src); // "Show in Multiview" in the menu of the scene
		const bool hidden = obs_data_has_user_value(priv, "show_in_multiview") && !obs_data_get_bool(priv, "show_in_multiview");
		obs_data_release(priv);
		if (hidden)
			continue;
		Shown sh;
		sh.scene = hold(src, old);
		if (!sh.scene->src)
			continue; // it is being destroyed
		const char *name = obs_source_get_name(src);
		sh.name = name ? name : "";
		if (names)
			sh.label = label_for(sh.name, v->grid.scenes[v->scenes.size()].h, old);
		v->scenes.push_back(std::move(sh));
	}
	// By hand: the frontend's own helper for this is not in its library, only in its header, and the Windows build checks every
	// name that is used against the library.
	for (size_t i = 0; i < list.sources.num; i++)
		obs_source_release(list.sources.array[i]);
	da_free(list.sources);

	if (obs_frontend_preview_program_mode_active()) {
		obs_source_t *p = obs_frontend_get_current_preview_scene();
		for (const Shown &sh : v->scenes)
			if (sh.scene->src == p)
				v->preview = sh.scene;
		if (!v->preview)
			v->preview = hold(p, old);
		obs_source_release(p);
	}
	if (names && v->grid.main) {
		v->preview_label = label_for("Preview", v->grid.preview.h, old);
		v->program_label = label_for("Program", v->grid.program.h, old);
	}
	return v;
}

void refresh_one(State &s)
{
	std::shared_ptr<const View> old = view_of(s), fresh = look(s, old.get());
	std::lock_guard<std::mutex> lk(s.mx);
	if (!s.closed)
		s.view.swap(fresh);
	// `old` and `fresh` let go of their scenes after the lock: they were made before it
}

void ui_task(void *)
{
	g_task_waits = false;
	refresh();
}

void ask_refresh()
{
	if (!g_task_waits.exchange(true))
		obs_queue_task(OBS_TASK_UI, ui_task, nullptr, false);
}

// ---- the source

const char *mv_name(void *) { return "NTJ Capture multiview"; }

void *mv_create(obs_data_t *, obs_source_t *)
{
	auto *p = new StatePtr(std::make_shared<State>());
	obs_video_info ovi = {};
	if (obs_get_video_info(&ovi)) {
		(*p)->w = ovi.base_width;
		(*p)->h = ovi.base_height;
	}
	std::lock_guard<std::mutex> lk(g_mx);
	g_states.push_back(*p);
	return p;
}

void close_state(const StatePtr &s)
{
	{
		std::lock_guard<std::mutex> lk(g_mx);
		g_states.erase(std::remove(g_states.begin(), g_states.end(), s), g_states.end());
	}
	std::shared_ptr<const View> last; // lets go of the scenes after the lock
	std::lock_guard<std::mutex> lk(s->mx);
	s->closed = true;
	last.swap(s->view);
}

void mv_destroy(void *data)
{
	auto *p = (StatePtr *)data;
	close_state(*p);
	obs_weak_source_release((*p)->copy);
	obs_weak_source_release((*p)->original);
	if ((*p)->kept) {
		obs_enter_graphics();
		gs_texrender_destroy((*p)->kept);
		obs_leave_graphics();
	}
	delete p;
}

uint32_t mv_w(void *data) { return (*(StatePtr *)data)->w; }
uint32_t mv_h(void *data) { return (*(StatePtr *)data)->h; }

// A weak reference keeps the address of a source that is gone, and a new source can get the same one.
bool is_same(obs_weak_source_t *weak, obs_source_t *src)
{
	return weak && !obs_weak_source_expired(weak) && obs_weak_source_references_source(weak, src);
}

// The scene in the multiview that `on_air` is, or that it is a copy of; null when that scene is not shown. Under s.mx.
const obs_source_t *shown_scene(State &s, obs_source_t *on_air)
{
	const auto &scenes = s.view->scenes;
	for (const Shown &sh : scenes)
		if (sh.scene->src == on_air)
			return on_air;
	// A copy has the name that the scene had when it was made. The scene can get another name while its copy is on air, and
	// another scene the old one, so the name is asked only once.
	if (is_same(s.copy, on_air)) {
		for (const Shown &sh : scenes)
			if (is_same(s.original, sh.scene->src))
				return sh.scene->src;
		return nullptr;
	}
	const char *name = obs_source_get_name(on_air);
	for (const Shown &sh : scenes) {
		if (!name || sh.name != name)
			continue;
		obs_weak_source_release(s.copy);
		obs_weak_source_release(s.original);
		s.copy = obs_source_get_weak_source(on_air);
		s.original = obs_source_get_weak_source(sh.scene->src);
		return sh.scene->src;
	}
	return nullptr;
}

// Which scene is on air, from OBS's main channel: OBS's events tell it only when a transition has ended. OBS's drawing thread,
// before it draws.
void mv_tick(void *data, float seconds)
{
	State &s = **(StatePtr *)data;
	obs_source_t *c0 = obs_get_output_source(0);
	obs_source_t *on_air = c0 && obs_source_get_type(c0) == OBS_SOURCE_TYPE_TRANSITION ? obs_transition_get_active_source(c0)
											   : obs_source_get_ref(c0);
	obs_source_release(c0);
	{
		std::lock_guard<std::mutex> lk(s.mx);
		s.live = on_air && s.view ? shown_scene(s, on_air) : nullptr;
	}
	obs_source_release(on_air);
	// OBS has no event for a scene that got another name, for "Show in Multiview" and for its multiview settings
	s.since_refresh += seconds;
	if (s.since_refresh >= 1.0f) {
		s.since_refresh = 0;
		ask_refresh();
	}
}

void fill(const Rect &r, uint32_t argb)
{
	gs_effect_t *solid = obs_get_base_effect(OBS_EFFECT_SOLID);
	gs_effect_set_color(gs_effect_get_param_by_name(solid, "color"), argb);
	gs_matrix_push();
	gs_matrix_translate3f(r.x, r.y, 0.0f);
	gs_matrix_scale3f(r.w, r.h, 1.0f);
	while (gs_effect_loop(solid, "Solid"))
		gs_draw_sprite(nullptr, 0, 1, 1);
	gs_matrix_pop();
}

void outline(const Rect &r, float t, uint32_t argb)
{
	fill({r.x, r.y, r.w, t}, argb);
	fill({r.x, r.y + r.h - t, r.w, t}, argb);
	fill({r.x, r.y, t, r.h}, argb);
	fill({r.x + r.w - t, r.y, t, r.h}, argb);
}

// Draws something of the size of OBS's canvas into `r`, cut off at its edges (a scene can hold sources that stand out of it).
// The canvas of the file is as big as its render target, so the matrix gives the place in pixels.
template<typename Draw> void draw_in(const State &s, const Rect &r, Draw draw)
{
	matrix4 m;
	gs_matrix_get(&m);
	const int x0 = (int)(m.t.x + r.x * m.x.x + 0.5f), y0 = (int)(m.t.y + r.y * m.y.y + 0.5f);
	const int x1 = (int)(m.t.x + (r.x + r.w) * m.x.x + 0.5f), y1 = (int)(m.t.y + (r.y + r.h) * m.y.y + 0.5f);
	if (x1 <= x0 || y1 <= y0)
		return;
	gs_viewport_push();
	gs_projection_push();
	gs_matrix_push();
	gs_matrix_identity();
	gs_set_viewport(x0, y0, x1 - x0, y1 - y0);
	gs_ortho(0.0f, (float)s.w, 0.0f, (float)s.h, -100.0f, 100.0f);
	draw();
	gs_matrix_pop();
	gs_projection_pop();
	gs_viewport_pop();
}

// In the middle of the lower edge of the picture; a name that is too long is made smaller.
void draw_label(const std::shared_ptr<Label> &l, const Rect &r)
{
	const float w = l && l->src ? (float)obs_source_get_width(l->src) : 0, h = w > 0 ? (float)obs_source_get_height(l->src) : 0;
	if (w <= 0 || h <= 0)
		return;
	const float pad = h * 0.25f, sc = std::min(1.0f, (r.w - 2 * pad) / w);
	if (sc <= 0)
		return;
	const Rect box = {r.x + (r.w - w * sc) / 2 - pad, r.y + r.h - h * sc - 2 * pad, w * sc + 2 * pad, h * sc + pad};
	fill(box, kUnderName);
	gs_matrix_push();
	gs_matrix_translate3f(box.x + pad, box.y, 0.0f);
	gs_matrix_scale3f(sc, sc, 1.0f);
	obs_source_video_render(l->src);
	gs_matrix_pop();
}

void draw_safe_areas(const Rect &r, float t)
{
	auto inset = [&](float x, float y) { return Rect{r.x + r.w * x, r.y + r.h * y, r.w * (1 - 2 * x), r.h * (1 - 2 * y)}; };
	outline(inset(0.035f, 0.035f), t, kSafeArea);  // action
	outline(inset(0.05f, 0.05f), t, kSafeArea);    // titles
	outline(inset(0.1625f, 0.05f), t, kSafeArea);  // 4:3
	fill({r.x, r.y + r.h / 2, r.w * 0.1f, t}, kSafeArea);
	fill({r.x + r.w * 0.9f, r.y + r.h / 2, r.w * 0.1f, t}, kSafeArea);
	fill({r.x + r.w / 2, r.y, t, r.h * 0.1f}, kSafeArea);
}

// OBS can call a source with blending switched off, and the names lie on a bar that lets the picture through.
struct NormalBlending {
	NormalBlending()
	{
		gs_blend_state_push();
		gs_reset_blend_state();
	}
	~NormalBlending() { gs_blend_state_pop(); }
};

void draw_all(State &s)
{
	const NormalBlending blending;
	std::shared_ptr<const View> v;
	const obs_source_t *live;
	{
		std::lock_guard<std::mutex> lk(s.mx);
		v = s.view;
		live = s.live;
	}
	fill({0, 0, (float)s.w, (float)s.h}, kBlack);
	if (!v)
		return;
	const float frame = (float)std::min(s.w, s.h) / 180.0f; // 6 of 1080
	for (size_t i = 0; i < v->grid.scenes.size(); i++) {
		const Rect &place = v->grid.scenes[i], in = inside_frame(place, frame);
		const Shown *sh = i < v->scenes.size() ? &v->scenes[i] : nullptr;
		const Box box = sh ? box_of(sh->scene->src == live, v->preview && sh->scene == v->preview) : Box::None;
		fill(place, box == Box::Live ? kLive : box == Box::Selected ? kSelected : kNoBox);
		fill(in, kBlack);
		if (!sh)
			continue;
		draw_in(s, in, [&] { obs_source_video_render(sh->scene->src); });
		draw_label(sh->label, in);
	}
	if (!v->grid.main)
		return;
	const Rect pv = inside_frame(v->grid.preview, frame), pg = inside_frame(v->grid.program, frame);
	fill(v->grid.preview, kNoBox);
	fill(pv, kBlack);
	draw_in(s, pv, [&] {
		if (v->preview)
			obs_source_video_render(v->preview->src);
		else // no Studio Mode: nothing is only selected
			obs_render_main_texture();
	});
	if (v->safe_areas)
		draw_safe_areas(pv, frame / 4);
	draw_label(v->preview_label, pv);
	fill(v->grid.program, kNoBox);
	fill(pg, kBlack);
	draw_in(s, pg, [] { obs_render_main_texture(); });
	draw_label(v->program_label, pg);
}

// OBS draws a canvas for each of its frames, also when the file takes only every second one (an encoder does not say which).
// Drawing all scenes is what costs, so it is done once for each picture of the file, and the frames between show it again.
void mv_render(void *data, gs_effect_t *)
{
	State &s = **(StatePtr *)data;
	const uint32_t every = s.every;
	if (every <= 1) {
		s.have_kept = false;
		draw_all(s);
		return;
	}
	if (!s.have_kept || ++s.frame >= every) {
		matrix4 m;
		gs_matrix_get(&m);
		const uint32_t w = (uint32_t)((float)s.w * m.x.x + 0.5f), h = (uint32_t)((float)s.h * m.y.y + 0.5f);
		if (!s.kept)
			s.kept = gs_texrender_create(GS_BGRA, GS_ZS_NONE);
		gs_texrender_reset(s.kept);
		if (!w || !h || !gs_texrender_begin(s.kept, w, h)) {
			draw_all(s);
			return;
		}
		gs_ortho(0.0f, (float)w, 0.0f, (float)h, -100.0f, 100.0f);
		gs_matrix_scale3f((float)w / (float)s.w, (float)h / (float)s.h, 1.0f);
		draw_all(s);
		gs_texrender_end(s.kept);
		s.have_kept = true;
		s.frame = 0;
	}
	gs_texture_t *tex = gs_texrender_get_texture(s.kept);
	if (!tex)
		return;
	gs_effect_t *effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	gs_effect_set_texture(gs_effect_get_param_by_name(effect, "image"), tex);
	gs_blend_state_push();
	gs_enable_blending(false);
	while (gs_effect_loop(effect, "Draw"))
		gs_draw_sprite(tex, 0, s.w, s.h);
	gs_blend_state_pop();
}

} // namespace

void register_source()
{
	g_ui_thread = std::this_thread::get_id();
	obs_source_info info = {};
	info.id = kId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_DO_NOT_DUPLICATE | OBS_SOURCE_CAP_DISABLED;
	info.get_name = mv_name;
	info.create = mv_create;
	info.destroy = mv_destroy;
	info.get_width = mv_w;
	info.get_height = mv_h;
	info.video_tick = mv_tick;
	info.video_render = mv_render;
	obs_register_source(&info);
}

obs_source_t *create()
{
	obs_source_t *src = obs_source_create_private(kId, kName, nullptr);
	if (!src)
		return nullptr;
	if (!obs_source_get_width(src) || !obs_source_get_height(src)) {
		obs_source_release(src);
		return nullptr;
	}
	if (std::this_thread::get_id() == g_ui_thread)
		refresh();
	else
		ask_refresh();
	return src;
}

void refresh()
{
	std::vector<StatePtr> all;
	{
		std::lock_guard<std::mutex> lk(g_mx);
		all = g_states;
	}
	for (const StatePtr &s : all)
		refresh_one(*s);
}

void close(obs_source_t *source)
{
	if (void *data = obs_obj_get_data(source))
		close_state(*(StatePtr *)data);
}

void close_all()
{
	std::vector<StatePtr> all;
	{
		std::lock_guard<std::mutex> lk(g_mx);
		all = g_states;
	}
	for (const StatePtr &s : all)
		close_state(s);
}

void draw_every(obs_source_t *source, uint32_t frames)
{
	if (void *data = obs_obj_get_data(source))
		(*(StatePtr *)data)->every = std::max(1u, frames);
}

void each_scene(obs_source_t *source, void (*cb)(obs_source_t *, void *), void *param)
{
	void *data = obs_obj_get_data(source);
	if (!data)
		return;
	const std::shared_ptr<const View> v = view_of(**(StatePtr *)data);
	for (size_t i = 0; v && i < v->scenes.size(); i++)
		cb(v->scenes[i].scene->src, param);
}

} // namespace multiview
} // namespace ntjc
