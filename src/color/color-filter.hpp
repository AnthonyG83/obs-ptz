/* Camera colour calibration - the "Camera colour" video filter
 *
 * SPDX-License-Identifier: GPLv2
 *
 * Filter id "ptz_color_filter", display name obs_module_text(
 * "PTZ.Colour.Filter.Name") = "Camera colour". It is kept as the FIRST
 * filter on a camera's source, so it sees the camera picture before any
 * crop/scale filter and corner coordinates match the source pixels.
 *
 * video_render (graphics thread):
 *  1. Renders the parent source unfiltered (obs_source_process_filter_begin
 *     style, or the target via a gs_texrender) into a texrender: this is the
 *     pre-correction frame.
 *  2. If a capture is pending: copies that texture into a gs_stagesurface
 *     (gs_stage_texture) and maps it on the NEXT frame (never the same frame,
 *     to avoid a GPU stall on D3D11). The mapped pixels are copied into a
 *     CapturedFrame and posted to the UI thread. The captured frame is the
 *     pre-correction picture regardless of model or amount, so measuring
 *     never changes program output.
 *  3. Draws the texture through data/effects/ptz-color-lut.effect with a
 *     33^3 gs_voltexture made from ptzcolor::bakeLut() and the "amount"
 *     uniform. With no model (empty "model_json" or identity) or amount 0 it
 *     draws straight through (obs_source_skip_video_filter when possible).
 *  SDR only: for non-sRGB colour spaces (HDR, linear) it passes the picture
 *  through untouched and refuses captures (callback gets nullptr).
 *
 * Settings (obs_data on the filter, saved with the scene collection):
 *  "model_json"      string  ptzcolor::Model::toJson(); "" = identity
 *  "amount"          double  0..1, default 1.0
 *  "lut_export_path" string  informational: where the matching .cube was
 *                            last written (for export / other software)
 *
 * Threads:
 *  - Every function declared here is called on the UI (Qt main) thread.
 *  - ptz_color_filter_set_model parses model_json and bakes the LUT on the
 *    calling (UI) thread into a CPU buffer guarded by a mutex; the graphics
 *    thread (video_render) uploads it to the volume texture, so the new
 *    correction shows from the next rendered frame, not when set_model
 *    returns. The filter's update callback does NOT run on the caller's
 *    thread: this is an OBS_SOURCE_VIDEO source, so obs_source_update only
 *    stores the settings and libobs runs update deferred on the video
 *    thread at the next tick. It bakes only for model changes that arrive
 *    through settings alone (loading a scene collection, the Filters
 *    dialog), since set_model has already baked its JSON.
 *  - Capture callbacks are always invoked on the UI thread, exactly once per
 *    request: with the frame, or with nullptr when no frame arrived within
 *    about 2 s (source not rendering/showing, filter removed, unsupported
 *    colour space), or straight away when the filter is turned off. The
 *    staged copy is read STAGE_MAP_DELAY_FRAMES (3) video frames later so
 *    the read never waits for the GPU.
 */
#pragma once

#include <obs.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "color-math.hpp"

#define PTZ_COLOR_FILTER_ID "ptz_color_filter"

/* Captured frames wider than this are scaled down (aspect kept) before they
 * are copied to the CPU */
#define PTZ_COLOR_CAPTURE_MAX_WIDTH 1280

/* One pre-correction frame copied to the CPU. Pixels are 8-bit, 4 bytes per
 * pixel, in `format` order (the filter delivers RGBA8, encoded sRGB); alpha
 * is ignored. width/height are the parent source's base size, scaled down to
 * at most PTZ_COLOR_CAPTURE_MAX_WIDTH wide (keep coordinates as fractions of
 * the frame when they must match other frames) */
struct CapturedFrame {
	int width = 0;
	int height = 0;
	int stride = 0; /* bytes per row */
	ptzcolor::PixelFormat format = ptzcolor::PixelFormat::RGBA8;
	std::vector<uint8_t> data; /* stride * height bytes */
	uint64_t timestamp_ns = 0; /* os_gettime_ns() when staged */

	ptzcolor::ImageView view() const
	{
		ptzcolor::ImageView v;
		v.data = data.data();
		v.width = width;
		v.height = height;
		v.stride = stride;
		v.format = format;
		return v;
	}
};

using PtzColorCaptureCallback = std::function<void(std::shared_ptr<CapturedFrame>)>;

/* Registers the filter source type. Called once from obs_module_load */
void ptz_color_filter_register();

/* The "Camera colour" filter on `camera`, or nullptr. Caller releases */
obs_source_t *ptz_color_filter_find(obs_source_t *camera);

/* Adds the filter if missing (name obs_module_text("PTZ.Colour.Filter.Name")),
 * moves it to the top of the filter list, returns a new reference (caller
 * releases). nullptr only if camera is nullptr */
obs_source_t *ptz_color_filter_ensure_first(obs_source_t *camera);

/* True when the filter exists and is the first filter on `camera` */
bool ptz_color_filter_is_first(obs_source_t *camera);

/* Sets the correction. Empty string = identity (no correction). Invalid
 * JSON is logged and treated as identity. Saves into "model_json" */
void ptz_color_filter_set_model(obs_source_t *filter, const std::string &model_json);

/* Current "model_json" ("" when none) */
std::string ptz_color_filter_get_model(obs_source_t *filter);

/* 0..1, saved into "amount" */
void ptz_color_filter_set_amount(obs_source_t *filter, double amount);

/* Records where the .cube for the current model was written */
void ptz_color_filter_set_export_path(obs_source_t *filter, const std::string &path);

/* Asks for the next pre-correction frame. See the thread notes above.
 * Several requests may be pending; each gets its own callback */
void ptz_color_filter_request_capture(obs_source_t *filter, PtzColorCaptureCallback on_ui_thread);
