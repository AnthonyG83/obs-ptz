/* Automatic framing - YuNet face detector, plain C++17
 *
 * SPDX-License-Identifier: GPLv2
 *
 * A port of the YuNet face detector (OpenCV Zoo face_detection_yunet_2023mar,
 * MIT licence, see data/models/NOTICE.md). No ONNX Runtime, no OpenCV, no OBS
 * and no Qt: this file is also built into the stand-alone test program
 * (ENABLE_TESTS). Graph, pre-processing and decoding are described op by op
 * in tests/framing/yunet_graph.md; golden data in tests/framing/golden/.
 *
 * Weights: data/models/yunet.bin (format version 1, written by
 * tools/convert_yunet.py; layout in that script's docstring). The plugin
 * loads it with obs_module_file("models/yunet.bin").
 *
 * Conventions (binding for every caller):
 *  - Face coordinates are FRACTIONS of the picture given to detect():
 *    x, y = top-left corner, w, h = size, x right / y down, 0..1. They are
 *    not clamped (a face cut by the edge may give x < 0 or x + w > 1).
 *  - Landmarks (fractions too), in YuNet order: 0 right eye, 1 left eye,
 *    2 nose tip, 3 right mouth corner, 4 left mouth corner ("right" = the
 *    subject's right, i.e. landmark 0 is on the image left).
 *  - Results are sorted by score, highest first, after NMS (IoU 0.3).
 *
 * Threads: load() once (any thread) before any detect(). detect(),
 * runNetwork() and the static helpers are const/re-entrant: any number of
 * threads may call them at the same time on one loaded detector (scratch
 * buffers are per call). The plugin runs detect() on a worker thread, never
 * on the UI or graphics thread.
 *
 * Speed target: < 40 ms for a 320 px wide frame on an Apple-silicon Mac at
 * -O2, portable code (no intrinsics; loops written so the compiler can
 * auto-vectorise them).
 */
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "color/color-math.hpp"

namespace ptzframe {

struct Landmark {
	float x = 0.0f;
	float y = 0.0f;
};

struct Face {
	float x = 0.0f; /* frame fractions, see conventions */
	float y = 0.0f;
	float w = 0.0f;
	float h = 0.0f;
	float score = 0.0f; /* 0..1: sqrt(cls * obj) */
	std::array<Landmark, 5> landmarks{};

	float cx() const { return x + w * 0.5f; }
	float cy() const { return y + h * 0.5f; }
	/* Mid-point of the two eyes (landmarks 0 and 1) */
	float eyeY() const { return (landmarks[0].y + landmarks[1].y) * 0.5f; }
};

/* The twelve raw network outputs for one input, in graph-output order
 * (kOutputNames). Tensor k holds (pad_w/s)*(pad_h/s) cells x channels,
 * cell-major (idx = r*cols + c), channel last: cls/obj 1 channel (after
 * sigmoid), bbox 4, kps 10 */
struct RawOutputs {
	int pad_w = 0;
	int pad_h = 0;
	std::array<std::vector<float>, 12> tensors;
};
/* "cls_8","cls_16","cls_32","obj_8","obj_16","obj_32",
 * "bbox_8","bbox_16","bbox_32","kps_8","kps_16","kps_32" */
extern const char *const kOutputNames[12];
constexpr int kStrides[3] = {8, 16, 32};

class FaceDetector {
public:
	/* Network input width detect() scales frames to (height keeps the
	 * aspect ratio, then both are padded up to a multiple of 32) */
	static constexpr int kDefaultInputWidth = 320;

	/* Reads yunet.bin. False (and logs nothing: no OBS here; see
	 * lastError()) on a missing file, bad magic/version, CRC mismatch, or
	 * tensors that don't match the expected architecture. Calling it again
	 * replaces the weights; not thread-safe against concurrent detect() */
	bool load(const std::string &path);
	bool loaded() const { return m_loaded; }
	const std::string &lastError() const { return m_error; }

	/* Faces in img (RGBA8 or BGRA8, any size), score >= min_score.
	 * img is box-filtered down to input_width px wide (never scaled up
	 * past its own width), converted to B,G,R planes 0..255, padded with
	 * zeros right/bottom to multiples of 32, run, decoded and NMS'd.
	 * Empty when not loaded or img is invalid */
	std::vector<Face> detect(const ptzcolor::ImageView &img, float min_score = 0.6f,
				 int input_width = kDefaultInputWidth) const;

	/* ---- lower level, used by detect() and by the golden tests ---- */

	/* Picture already at network size: w x h pixels (RGBA8/BGRA8) ->
	 * planar B,G,R float 0..255 of pad_w x pad_h (pad_* = ceil(x/32)*32),
	 * zero padded right/bottom. blob is resized to 3*pad_w*pad_h */
	static void preprocess(const ptzcolor::ImageView &img, std::vector<float> &blob, int &pad_w, int &pad_h);

	/* Runs the network on a preprocess()ed blob. False if not loaded or
	 * pad_w/pad_h are not positive multiples of 32 */
	bool runNetwork(const std::vector<float> &blob, int pad_w, int pad_h, RawOutputs &out) const;

	/* OpenCV FaceDetectorYN::postProcess (see yunet_graph.md, "Decoding"):
	 * boxes in pixels of the network input, then divided by (width,
	 * height) = the UNPADDED network-input size to give fractions */
	static std::vector<Face> decode(const RawOutputs &raw, int width, int height, float min_score,
					float nms_threshold = 0.3f, int top_k = 5000);

private:
	struct Conv {
		int out_ch = 0, in_ch = 0, k = 1, stride = 1, pad = 0;
		bool depthwise = false, relu = false;
		std::vector<float> w; /* OIHW */
		std::vector<float> b;
	};
	std::vector<Conv> m_convs; /* c00..c52, graph order */
	bool m_loaded = false;
	std::string m_error;
};

} // namespace ptzframe
