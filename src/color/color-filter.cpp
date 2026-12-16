/* Camera colour calibration - the "Camera colour" video filter
 *
 * SPDX-License-Identifier: GPLv2
 *
 * See color-filter.hpp for the behaviour. Implementation notes:
 *
 * - Only libobs gs_* calls are used, so the same code runs on D3D11
 *   (Windows) and OpenGL/Metal (macOS).
 * - The parent is rendered unfiltered into an 8-bit RGBA texrender exactly
 *   the way obs_source_process_filter_begin_with_color_space() does it. The
 *   texrender texture then serves both the capture (staged, optionally
 *   downscaled) and the final draw, so a capture never changes what is drawn.
 * - The LUT is baked into half floats under a mutex, on the UI thread by
 *   ptz_color_filter_set_model (the update callback, which libobs runs
 *   deferred on the video thread, then finds nothing to do; it only bakes
 *   for changes that arrive through settings alone); video_render uploads it into a GS_RGBA16F volume texture
 *   (the format OBS's own color grade filter uses for .cube files, which
 *   every D3D11 feature level can filter).
 * - Captures: requests live in a CaptureHub shared between the filter, the
 *   graphics thread and per-request timeout timers on the UI thread. Each
 *   request is removed from the hub under its mutex before its callback is
 *   posted, so every callback runs exactly once, also when the filter is
 *   destroyed first.
 */
#include "color-filter.hpp"

#include <obs-module.h>
#include <graphics/vec4.h>
#include <util/platform.h>

#include <QCoreApplication>
#include <QMetaObject>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>

#include "ptz.h"

namespace {

constexpr int LUT_SIZE = 33;
constexpr int CAPTURE_TIMEOUT_MS = 2000;
/* Video frames between staging a capture and mapping it. Mapping waits for
 * the GPU copy (D3D11 Map blocks), and a busy GPU runs a frame or two
 * behind; waiting keeps the map from stalling the render loop */
constexpr uint64_t STAGE_MAP_DELAY_FRAMES = 3;

const char *const S_MODEL_JSON = "model_json";
const char *const S_AMOUNT = "amount";
const char *const S_EXPORT_PATH = "lut_export_path";

/* Runs `cb(frame)` on the UI thread, later (never inline) */
void post_to_ui(PtzColorCaptureCallback cb, std::shared_ptr<CapturedFrame> frame)
{
	if (!cb)
		return;
	QCoreApplication *app = QCoreApplication::instance();
	if (!app) {
		/* No Qt application (not expected in the OBS frontend): keep
		 * the "exactly once" promise at least */
		cb(std::move(frame));
		return;
	}
	QMetaObject::invokeMethod(
		app, [cb = std::move(cb), frame = std::move(frame)]() { cb(frame); }, Qt::QueuedConnection);
}

/* Pending capture requests. Shared (shared_ptr) by the filter, its render
 * code and the UI-thread timeout timers, so it outlives the filter */
class CaptureHub {
public:
	/* Returns 0 if the filter is already gone */
	uint64_t add(PtzColorCaptureCallback cb)
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (!alive_)
			return 0;
		uint64_t id = next_id_++;
		requests_[id] = Request{std::move(cb), false};
		return id;
	}

	PtzColorCaptureCallback take(uint64_t id)
	{
		std::lock_guard<std::mutex> lock(mutex_);
		auto it = requests_.find(id);
		if (it == requests_.end())
			return {};
		PtzColorCaptureCallback cb = std::move(it->second.cb);
		requests_.erase(it);
		return cb;
	}

	bool hasUnstaged()
	{
		std::lock_guard<std::mutex> lock(mutex_);
		for (const auto &r : requests_)
			if (!r.second.staged)
				return true;
		return false;
	}

	bool hasAny()
	{
		std::lock_guard<std::mutex> lock(mutex_);
		return !requests_.empty();
	}

	/* Marks every waiting request as satisfied by the frame just staged */
	void markStaged()
	{
		std::lock_guard<std::mutex> lock(mutex_);
		for (auto &r : requests_)
			r.second.staged = true;
	}

	/* The staged frame could not be read: let those requests wait for the
	 * next frame */
	void unstage()
	{
		std::lock_guard<std::mutex> lock(mutex_);
		for (auto &r : requests_)
			r.second.staged = false;
	}

	std::vector<PtzColorCaptureCallback> takeStaged()
	{
		std::vector<PtzColorCaptureCallback> out;
		std::lock_guard<std::mutex> lock(mutex_);
		for (auto it = requests_.begin(); it != requests_.end();) {
			if (it->second.staged) {
				out.push_back(std::move(it->second.cb));
				it = requests_.erase(it);
			} else {
				++it;
			}
		}
		return out;
	}

	std::vector<PtzColorCaptureCallback> takeAll(bool shutdown = false)
	{
		std::vector<PtzColorCaptureCallback> out;
		std::lock_guard<std::mutex> lock(mutex_);
		if (shutdown)
			alive_ = false;
		for (auto &r : requests_)
			out.push_back(std::move(r.second.cb));
		requests_.clear();
		return out;
	}

private:
	struct Request {
		PtzColorCaptureCallback cb;
		bool staged = false;
	};
	std::mutex mutex_;
	uint64_t next_id_ = 1;
	std::map<uint64_t, Request> requests_;
	bool alive_ = true;
};

void fail_all(const std::vector<PtzColorCaptureCallback> &callbacks)
{
	for (const auto &cb : callbacks)
		post_to_ui(cb, nullptr);
}

/* IEEE 754 binary32 -> binary16, round to nearest even */
uint16_t float_to_half(float value)
{
	uint32_t x;
	std::memcpy(&x, &value, sizeof(x));
	const uint32_t sign = (x >> 16) & 0x8000u;
	const uint32_t raw_exp = (x >> 23) & 0xffu;
	uint32_t mant = x & 0x7fffffu;

	if (raw_exp == 0xffu) /* inf / nan */
		return (uint16_t)(sign | 0x7c00u | (mant ? 0x200u : 0u));

	const int exp = (int)raw_exp - 127 + 15;
	if (exp >= 31)
		return (uint16_t)(sign | 0x7c00u);
	if (exp <= 0) {
		if (exp < -10)
			return (uint16_t)sign;
		mant |= 0x800000u;
		const uint32_t shift = (uint32_t)(14 - exp);
		uint32_t h = mant >> shift;
		const uint32_t rem = mant & ((1u << shift) - 1u);
		const uint32_t halfway = 1u << (shift - 1u);
		if (rem > halfway || (rem == halfway && (h & 1u)))
			h++;
		return (uint16_t)(sign | h);
	}
	uint32_t h = sign | ((uint32_t)exp << 10) | (mant >> 13);
	const uint32_t rem = mant & 0x1fffu;
	if (rem > 0x1000u || (rem == 0x1000u && (h & 1u)))
		h++; /* a carry into the exponent is still correct */
	return (uint16_t)h;
}

double clamp_amount(double amount)
{
	if (!std::isfinite(amount))
		return 1.0;
	return std::clamp(amount, 0.0, 1.0);
}

/* model_json -> RGBA half-float volume (LUT_SIZE^3), or empty for identity */
std::vector<uint16_t> bake_half_lut(const std::string &json, const char *name)
{
	if (json.empty())
		return {};

	ptzcolor::Model model;
	if (!ptzcolor::Model::fromJson(json, &model)) {
		blog(LOG_WARNING,
		     "Camera colour '%s': the saved correction could not be read, showing the picture unchanged",
		     name ? name : "");
		return {};
	}
	if (model.isIdentity())
		return {};

	const std::vector<float> rgb = ptzcolor::bakeLut(model, LUT_SIZE);
	const size_t texels = (size_t)LUT_SIZE * LUT_SIZE * LUT_SIZE;
	if (rgb.size() != texels * 3) {
		blog(LOG_WARNING, "Camera colour '%s': correction table has %zu values (expected %zu), not applied",
		     name ? name : "", rgb.size(), texels * 3);
		return {};
	}

	std::vector<uint16_t> rgba(texels * 4);
	const uint16_t one = float_to_half(1.0f);
	for (size_t i = 0; i < texels; i++) {
		for (size_t c = 0; c < 3; c++) {
			float v = rgb[i * 3 + c];
			if (!std::isfinite(v))
				v = 0.0f;
			rgba[i * 4 + c] = float_to_half(std::clamp(v, 0.0f, 1.0f));
		}
		rgba[i * 4 + 3] = one;
	}
	return rgba;
}

struct ColorFilter {
	obs_source_t *context = nullptr;
	std::shared_ptr<CaptureHub> hub = std::make_shared<CaptureHub>();

	/* Shared between the UI thread (update) and video_render */
	std::mutex mutex;
	bool baked = false;
	std::string model_json;    /* the JSON the LUT below was baked from */
	std::vector<uint16_t> lut; /* pending upload; empty = identity */
	bool lut_dirty = false;
	float amount = 1.0f;

	/* Graphics thread only (and create/destroy inside obs_enter_graphics) */
	gs_effect_t *effect = nullptr;
	gs_eparam_t *p_image = nullptr;
	gs_eparam_t *p_clut = nullptr;
	gs_eparam_t *p_amount = nullptr;
	gs_eparam_t *p_scale = nullptr;
	gs_eparam_t *p_offset = nullptr;
	gs_texture_t *lut_tex = nullptr;
	gs_texrender_t *texrender = nullptr;
	gs_texrender_t *small_texrender = nullptr;
	gs_stagesurf_t *stage = nullptr;
	uint32_t stage_w = 0;
	uint32_t stage_h = 0;
	bool staged = false;
	uint64_t staged_frame = 0; /* frame_count when staged */
	uint64_t staged_ns = 0;
	/* Distinct video frames this filter has been rendered in */
	uint64_t frame_count = 0;
	uint64_t last_frame_time = 0;
	/* f->texrender already holds this frame's parent picture (every view
	 * of the camera - program, preview, multiview, projectors - draws the
	 * filter, but the parent is rendered once per frame, as libobs does
	 * for its own filters) */
	uint64_t rendered_frame_time = 0;
	bool rendered = false;
	uint32_t rendered_cx = 0;
	uint32_t rendered_cy = 0;
};

bool is_color_filter(obs_source_t *source)
{
	if (!source)
		return false;
	const char *id = obs_source_get_unversioned_id(source);
	return id && std::strcmp(id, PTZ_COLOR_FILTER_ID) == 0;
}

ColorFilter *filter_data(obs_source_t *source)
{
	return is_color_filter(source) ? static_cast<ColorFilter *>(obs_obj_get_data(source)) : nullptr;
}

/* ---- source callbacks ---- */

const char *cf_get_name(void *)
{
	return obs_module_text("PTZ.Colour.Filter.Name");
}

void cf_get_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, S_MODEL_JSON, "");
	obs_data_set_default_double(settings, S_AMOUNT, 1.0);
	obs_data_set_default_string(settings, S_EXPORT_PATH, "");
}

void cf_update(void *data, obs_data_t *settings)
{
	auto *f = static_cast<ColorFilter *>(data);
	const char *json_c = obs_data_get_string(settings, S_MODEL_JSON);
	const std::string json = json_c ? json_c : "";
	const float amount = (float)clamp_amount(obs_data_get_double(settings, S_AMOUNT));

	bool rebake;
	{
		std::lock_guard<std::mutex> lock(f->mutex);
		f->amount = amount;
		rebake = !f->baked || json != f->model_json;
	}
	if (!rebake)
		return;

	std::vector<uint16_t> lut = bake_half_lut(json, obs_source_get_name(f->context));

	std::lock_guard<std::mutex> lock(f->mutex);
	f->model_json = json;
	f->lut = std::move(lut);
	f->lut_dirty = true;
	f->baked = true;
}

void *cf_create(obs_data_t *settings, obs_source_t *source)
{
	auto *f = new ColorFilter;
	f->context = source;

	char *path = obs_module_file("effects/ptz-color-lut.effect");
	obs_enter_graphics();
	if (path)
		f->effect = gs_effect_create_from_file(path, nullptr);
	if (f->effect) {
		f->p_image = gs_effect_get_param_by_name(f->effect, "image");
		f->p_clut = gs_effect_get_param_by_name(f->effect, "clut_3d");
		f->p_amount = gs_effect_get_param_by_name(f->effect, "clut_amount");
		f->p_scale = gs_effect_get_param_by_name(f->effect, "clut_scale");
		f->p_offset = gs_effect_get_param_by_name(f->effect, "clut_offset");
	}
	obs_leave_graphics();
	if (!f->effect)
		blog(LOG_WARNING, "Camera colour: could not load %s, the picture will pass through unchanged",
		     path ? path : "effects/ptz-color-lut.effect");
	bfree(path);

	cf_update(f, settings);
	return f;
}

void cf_destroy(void *data)
{
	auto *f = static_cast<ColorFilter *>(data);
	fail_all(f->hub->takeAll(true));

	obs_enter_graphics();
	gs_texrender_destroy(f->texrender);
	gs_texrender_destroy(f->small_texrender);
	gs_stagesurface_destroy(f->stage);
	gs_voltexture_destroy(f->lut_tex);
	gs_effect_destroy(f->effect);
	obs_leave_graphics();

	delete f;
}

/* Reads the frame staged STAGE_MAP_DELAY_FRAMES frames ago (by then the GPU
 * copy is done, so mapping does not stall) and hands it to the waiting
 * requests */
void cf_collect_staged(ColorFilter *f)
{
	if (!f->staged || f->frame_count - f->staged_frame < STAGE_MAP_DELAY_FRAMES)
		return;
	f->staged = false;

	uint8_t *ptr = nullptr;
	uint32_t linesize = 0;
	if (!f->stage || !gs_stagesurface_map(f->stage, &ptr, &linesize)) {
		f->hub->unstage();
		return;
	}

	auto frame = std::make_shared<CapturedFrame>();
	frame->width = (int)f->stage_w;
	frame->height = (int)f->stage_h;
	frame->stride = (int)f->stage_w * 4;
	frame->format = ptzcolor::PixelFormat::RGBA8;
	frame->timestamp_ns = f->staged_ns;
	frame->data.resize((size_t)frame->stride * f->stage_h);
	const size_t row = (std::min)((size_t)frame->stride, (size_t)linesize);
	for (uint32_t y = 0; y < f->stage_h; y++)
		std::memcpy(frame->data.data() + (size_t)y * frame->stride, ptr + (size_t)y * linesize, row);
	gs_stagesurface_unmap(f->stage);

	for (auto &cb : f->hub->takeStaged())
		post_to_ui(std::move(cb), frame);
}

/* Uploads a newly baked LUT */
float cf_sync_lut(ColorFilter *f)
{
	std::vector<uint16_t> pending;
	bool upload = false;
	float amount;
	{
		std::lock_guard<std::mutex> lock(f->mutex);
		if (f->lut_dirty) {
			pending.swap(f->lut);
			f->lut_dirty = false;
			upload = true;
		}
		amount = f->amount;
	}
	if (upload) {
		gs_voltexture_destroy(f->lut_tex);
		f->lut_tex = nullptr;
		if (!pending.empty()) {
			const uint8_t *levels[1] = {reinterpret_cast<const uint8_t *>(pending.data())};
			f->lut_tex = gs_voltexture_create(LUT_SIZE, LUT_SIZE, LUT_SIZE, GS_RGBA16F, 1, levels, 0);
			if (!f->lut_tex)
				blog(LOG_WARNING, "Camera colour: could not create the correction texture");
		}
	}
	return amount;
}

/* The parent, unfiltered, into f->texrender (as libobs's
 * obs_source_process_filter_begin_with_color_space does) */
gs_texture_t *cf_render_parent(ColorFilter *f, obs_source_t *target, obs_source_t *parent, uint32_t cx, uint32_t cy)
{
	if (!f->texrender)
		f->texrender = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
	if (!f->texrender)
		return nullptr;
	/* Another view already rendered the parent this frame: reuse it */
	const uint64_t now = obs_get_video_frame_time();
	if (f->rendered && f->rendered_frame_time == now && f->rendered_cx == cx && f->rendered_cy == cy) {
		if (gs_texture_t *tex = gs_texrender_get_texture(f->texrender))
			return tex;
	}
	f->rendered = false;
	gs_texrender_reset(f->texrender);
	if (!gs_texrender_begin_with_color_space(f->texrender, cx, cy, GS_CS_SRGB))
		return nullptr;

	const uint32_t parent_flags = obs_source_get_output_flags(parent);
	const bool custom_draw = (parent_flags & OBS_SOURCE_CUSTOM_DRAW) != 0;
	const bool async = (parent_flags & OBS_SOURCE_ASYNC) != 0;

	struct vec4 clear_color;
	vec4_zero(&clear_color);
	gs_clear(GS_CLEAR_COLOR, &clear_color, 0.0f, 0);
	gs_ortho(0.0f, (float)cx, 0.0f, (float)cy, -100.0f, 100.0f);

	gs_blend_state_push();
	gs_blend_function_separate(GS_BLEND_SRCALPHA, GS_BLEND_INVSRCALPHA, GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
	if (target == parent && !custom_draw && !async)
		obs_source_default_render(target);
	else
		obs_source_video_render(target);
	gs_blend_state_pop();

	gs_texrender_end(f->texrender);
	f->rendered = true;
	f->rendered_frame_time = now;
	f->rendered_cx = cx;
	f->rendered_cy = cy;
	return gs_texrender_get_texture(f->texrender);
}

/* Copies `tex` (downscaled to at most PTZ_COLOR_CAPTURE_MAX_WIDTH) into the
 * staging surface; it is read on a later frame by cf_collect_staged */
void cf_stage(ColorFilter *f, gs_texture_t *tex, uint32_t cx, uint32_t cy)
{
	gs_texture_t *src = tex;
	uint32_t w = cx;
	uint32_t h = cy;

	if (cx > (uint32_t)PTZ_COLOR_CAPTURE_MAX_WIDTH) {
		w = (uint32_t)PTZ_COLOR_CAPTURE_MAX_WIDTH;
		h = (std::max<uint32_t>)(1, (uint32_t)std::lround((double)cy * w / cx));
		if (!f->small_texrender)
			f->small_texrender = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
		if (!f->small_texrender)
			return;
		gs_texrender_reset(f->small_texrender);
		if (!gs_texrender_begin_with_color_space(f->small_texrender, w, h, GS_CS_SRGB))
			return;

		struct vec4 clear_color;
		vec4_zero(&clear_color);
		gs_clear(GS_CLEAR_COLOR, &clear_color, 0.0f, 0);
		gs_ortho(0.0f, (float)w, 0.0f, (float)h, -100.0f, 100.0f);

		/* Raw (encoded) values in and out: no sRGB conversion, no blending */
		gs_effect_t *effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
		const bool previous_srgb = gs_framebuffer_srgb_enabled();
		gs_enable_framebuffer_srgb(false);
		gs_blend_state_push();
		gs_enable_blending(false);
		gs_effect_set_texture(gs_effect_get_param_by_name(effect, "image"), tex);
		while (gs_effect_loop(effect, "Draw"))
			gs_draw_sprite(tex, 0, w, h);
		gs_blend_state_pop();
		gs_enable_framebuffer_srgb(previous_srgb);

		gs_texrender_end(f->small_texrender);
		src = gs_texrender_get_texture(f->small_texrender);
		if (!src)
			return;
	}

	if (!f->stage || f->stage_w != w || f->stage_h != h) {
		gs_stagesurface_destroy(f->stage);
		f->stage = gs_stagesurface_create(w, h, GS_RGBA);
		f->stage_w = f->stage ? w : 0;
		f->stage_h = f->stage ? h : 0;
	}
	if (!f->stage)
		return;

	gs_stage_texture(f->stage, src);
	f->staged = true;
	f->staged_frame = f->frame_count;
	f->staged_ns = os_gettime_ns();
	f->hub->markStaged();
}

/* Draws the pre-correction texture, through the LUT when `use_lut` */
void cf_draw(ColorFilter *f, gs_texture_t *tex, bool use_lut, float amount)
{
	gs_effect_t *effect = use_lut ? f->effect : obs_get_base_effect(OBS_EFFECT_DEFAULT);
	gs_eparam_t *image = use_lut ? f->p_image : gs_effect_get_param_by_name(effect, "image");

	const bool previous_srgb = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(true);
	gs_effect_set_texture_srgb(image, tex);

	if (use_lut) {
		struct vec3 scale;
		struct vec3 offset;
		const float s = (float)(LUT_SIZE - 1) / (float)LUT_SIZE;
		const float o = 0.5f / (float)LUT_SIZE;
		vec3_set(&scale, s, s, s);
		vec3_set(&offset, o, o, o);
		gs_effect_set_texture(f->p_clut, f->lut_tex);
		gs_effect_set_float(f->p_amount, amount);
		gs_effect_set_vec3(f->p_scale, &scale);
		gs_effect_set_vec3(f->p_offset, &offset);
	}

	gs_blend_state_push();
	gs_blend_function(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
	while (gs_effect_loop(effect, "Draw"))
		gs_draw_sprite(tex, 0, 0, 0);
	gs_blend_state_pop();

	gs_enable_framebuffer_srgb(previous_srgb);
}

const enum gs_color_space potential_spaces[] = {
	GS_CS_SRGB,
	GS_CS_SRGB_16F,
	GS_CS_709_EXTENDED,
};

void cf_video_render(void *data, gs_effect_t *)
{
	auto *f = static_cast<ColorFilter *>(data);

	const uint64_t frame_time = obs_get_video_frame_time();
	if (frame_time != f->last_frame_time) {
		f->last_frame_time = frame_time;
		f->frame_count++;
	}
	cf_collect_staged(f);

	obs_source_t *target = obs_filter_get_target(f->context);
	obs_source_t *parent = obs_filter_get_parent(f->context);
	if (!target || !parent)
		return;

	const float amount = cf_sync_lut(f);

	/* SDR only: anything else passes through and refuses captures */
	const enum gs_color_space space =
		obs_source_get_color_space(target, OBS_COUNTOF(potential_spaces), potential_spaces);
	if (space != GS_CS_SRGB) {
		if (f->hub->hasAny())
			fail_all(f->hub->takeAll());
		obs_source_skip_video_filter(f->context);
		return;
	}

	const bool use_lut = f->effect && f->lut_tex && amount > 0.0f;
	const bool want_capture = !f->staged && f->hub->hasUnstaged();
	const uint32_t cx = obs_source_get_base_width(target);
	const uint32_t cy = obs_source_get_base_height(target);
	if ((!use_lut && !want_capture) || !cx || !cy) {
		obs_source_skip_video_filter(f->context);
		return;
	}

	gs_texture_t *tex = cf_render_parent(f, target, parent, cx, cy);
	if (!tex) {
		obs_source_skip_video_filter(f->context);
		return;
	}
	if (want_capture)
		cf_stage(f, tex, cx, cy);
	cf_draw(f, tex, use_lut, amount);
}

enum gs_color_space cf_get_color_space(void *data, size_t count, const enum gs_color_space *preferred_spaces)
{
	auto *f = static_cast<ColorFilter *>(data);
	obs_source_t *target = obs_filter_get_target(f->context);
	if (!target)
		return count && preferred_spaces ? preferred_spaces[0] : GS_CS_SRGB;
	return obs_source_get_color_space(target, count, preferred_spaces);
}

/* ---- filter list helpers ---- */

void collect_filters(obs_source_t *camera, std::vector<obs_source_t *> *out)
{
	/* In application order: the first one is drawn straight from the
	 * source and sits at the top of the Filters list */
	obs_source_enum_filters(
		camera,
		[](obs_source_t *, obs_source_t *child, void *param) {
			obs_source_t *ref = obs_source_get_ref(child);
			if (ref)
				static_cast<std::vector<obs_source_t *> *>(param)->push_back(ref);
		},
		out);
}

void release_all(std::vector<obs_source_t *> &sources)
{
	for (obs_source_t *s : sources)
		obs_source_release(s);
	sources.clear();
}

} // namespace

extern "C" void ptz_load_color(void)
{
	ptz_color_filter_register();
}

void ptz_color_filter_register()
{
	struct obs_source_info info = {};
	info.id = PTZ_COLOR_FILTER_ID;
	info.type = OBS_SOURCE_TYPE_FILTER;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_SRGB;
	info.get_name = cf_get_name;
	info.create = cf_create;
	info.destroy = cf_destroy;
	info.update = cf_update;
	info.get_defaults = cf_get_defaults;
	info.video_render = cf_video_render;
	info.video_get_color_space = cf_get_color_space;
	obs_register_source(&info);
}

obs_source_t *ptz_color_filter_find(obs_source_t *camera)
{
	if (!camera)
		return nullptr;
	std::vector<obs_source_t *> filters;
	collect_filters(camera, &filters);
	obs_source_t *found = nullptr;
	for (obs_source_t *f : filters) {
		if (is_color_filter(f)) {
			found = obs_source_get_ref(f);
			break;
		}
	}
	release_all(filters);
	return found;
}

bool ptz_color_filter_is_first(obs_source_t *camera)
{
	if (!camera)
		return false;
	std::vector<obs_source_t *> filters;
	collect_filters(camera, &filters);
	const bool first = !filters.empty() && is_color_filter(filters.front());
	release_all(filters);
	return first;
}

obs_source_t *ptz_color_filter_ensure_first(obs_source_t *camera)
{
	if (!camera)
		return nullptr;

	obs_source_t *filter = ptz_color_filter_find(camera);
	if (!filter) {
		const std::string base = obs_module_text("PTZ.Colour.Filter.Name");
		std::string name = base;
		for (int n = 2; n < 100; n++) {
			obs_source_t *existing = obs_source_get_filter_by_name(camera, name.c_str());
			if (!existing)
				break;
			obs_source_release(existing);
			name = base + " " + std::to_string(n);
		}
		filter = obs_source_create(PTZ_COLOR_FILTER_ID, name.c_str(), nullptr, nullptr);
		if (!filter) {
			blog(LOG_WARNING, "Camera colour: could not add the filter to '%s'",
			     obs_source_get_name(camera));
			return nullptr;
		}
		obs_source_filter_add(camera, filter);
	}
	if (!ptz_color_filter_is_first(camera))
		obs_source_filter_set_order(camera, filter, OBS_ORDER_MOVE_TOP);
	return filter;
}

void ptz_color_filter_set_model(obs_source_t *filter, const std::string &model_json)
{
	if (!is_color_filter(filter))
		return;
	std::string json = model_json;
	if (!json.empty()) {
		ptzcolor::Model check;
		if (!ptzcolor::Model::fromJson(json, &check)) {
			blog(LOG_WARNING, "Camera colour '%s': ignoring a correction that could not be read",
			     obs_source_get_name(filter));
			json.clear();
		}
	}
	/* Bake here, on the UI thread: libobs runs a video filter's update
	 * deferred on the video thread, where a 33^3 bake could cost a frame
	 * while live. cf_update then sees the same JSON and skips the bake */
	if (ColorFilter *f = filter_data(filter)) {
		bool rebake;
		{
			std::lock_guard<std::mutex> lock(f->mutex);
			rebake = !f->baked || json != f->model_json;
		}
		if (rebake) {
			std::vector<uint16_t> lut = bake_half_lut(json, obs_source_get_name(filter));
			std::lock_guard<std::mutex> lock(f->mutex);
			f->model_json = json;
			f->lut = std::move(lut);
			f->lut_dirty = true;
			f->baked = true;
		}
	}
	obs_data_t *settings = obs_data_create();
	obs_data_set_string(settings, S_MODEL_JSON, json.c_str());
	obs_source_update(filter, settings);
	obs_data_release(settings);
}

std::string ptz_color_filter_get_model(obs_source_t *filter)
{
	if (!is_color_filter(filter))
		return {};
	obs_data_t *settings = obs_source_get_settings(filter);
	const char *json = obs_data_get_string(settings, S_MODEL_JSON);
	std::string out = json ? json : "";
	obs_data_release(settings);
	return out;
}

void ptz_color_filter_set_amount(obs_source_t *filter, double amount)
{
	if (!is_color_filter(filter))
		return;
	obs_data_t *settings = obs_data_create();
	obs_data_set_double(settings, S_AMOUNT, clamp_amount(amount));
	obs_source_update(filter, settings);
	obs_data_release(settings);
}

void ptz_color_filter_set_export_path(obs_source_t *filter, const std::string &path)
{
	if (!is_color_filter(filter))
		return;
	obs_data_t *settings = obs_data_create();
	obs_data_set_string(settings, S_EXPORT_PATH, path.c_str());
	obs_source_update(filter, settings);
	obs_data_release(settings);
}

void ptz_color_filter_request_capture(obs_source_t *filter, PtzColorCaptureCallback on_ui_thread)
{
	if (!on_ui_thread)
		return;
	ColorFilter *f = filter_data(filter);
	/* libobs never renders a disabled filter: fail now instead of after
	 * the timeout */
	if (!f || !obs_source_enabled(filter)) {
		post_to_ui(std::move(on_ui_thread), nullptr);
		return;
	}

	std::shared_ptr<CaptureHub> hub = f->hub;
	const uint64_t id = hub->add(on_ui_thread);
	if (!id) {
		post_to_ui(std::move(on_ui_thread), nullptr);
		return;
	}

	/* Timeout on the UI thread; harmless if the frame arrived first */
	QCoreApplication *app = QCoreApplication::instance();
	if (app) {
		QTimer::singleShot(CAPTURE_TIMEOUT_MS, app, [hub, id]() {
			if (PtzColorCaptureCallback cb = hub->take(id))
				cb(nullptr);
		});
	}
}
