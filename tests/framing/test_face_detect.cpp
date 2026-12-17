/* Automatic framing - golden tests for src/framing/face-detect
 *
 * SPDX-License-Identifier: GPLv2
 *
 * Built only with -DENABLE_TESTS=ON; run with ctest. Plain checks, no test
 * framework, no OBS, no Qt.
 *
 *   ptz-framing-detect-tests <path/to/yunet.bin> <path/to/tests/framing/golden> [--bench]
 *
 * For every case in golden/manifest.txt (written by gen_golden.py):
 *  1. reads <case>.ppm (already at network size) as RGBA8 and as BGRA8,
 *  2. preprocess() + runNetwork(): the 12 raw tensors must match
 *     <case>.out.bin within |a-b| <= raw_abs + raw_rel*|b|,
 *  3. decode(raw, w, h, 0.6): same faces, same order, boxes and landmarks
 *     within box_px pixels, scores within `score`,
 *  4. detect(img, 0.6, w) (no rescale): the same faces as fractions.
 * --bench: times detect() on a 1280x720 frame (scaled to 320x180 -> 320x192)
 * and fails if the median is over 40 ms (only meaningful in a -O2 build).
 */
#include "framing/face-detect.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace ptzframe;

static int failures = 0;
static int checks = 0;
static std::string context;
static double worst_abs = 0.0; /* largest raw |a-b| over every golden tensor */
static double worst_rel = 0.0; /* largest |a-b| / max(|b|, 1e-2) */

#define CHECK(cond)                                                                               \
	do {                                                                                      \
		checks++;                                                                         \
		if (!(cond)) {                                                                    \
			std::fprintf(stderr, "%s:%d: [%s] CHECK failed: %s\n", __FILE__, __LINE__, \
				     context.c_str(), #cond);                                     \
			failures++;                                                               \
		}                                                                                 \
	} while (0)

#define CHECK_NEAR(a, b, tol)                                                                               \
	do {                                                                                                \
		checks++;                                                                                   \
		double a_ = (a), b_ = (b);                                                                  \
		if (!(std::fabs(a_ - b_) <= (tol))) {                                                       \
			std::fprintf(stderr, "%s:%d: [%s] %s = %.9g, expected %.9g\n", __FILE__, __LINE__, \
				     context.c_str(), #a, a_, b_);                                          \
			failures++;                                                                         \
		}                                                                                           \
	} while (0)

struct GoldenFace {
	float v[15]; /* x y w h score l0x l0y .. l4x l4y, pixels */
};

struct GoldenCase {
	std::string name;
	int width = 0, height = 0, pad_w = 0, pad_h = 0;
	std::vector<size_t> counts;
	std::vector<GoldenFace> faces;
};

struct Golden {
	double raw_abs = 2e-3, raw_rel = 2e-3, box_px = 0.5, score_tol = 2e-3;
	std::vector<GoldenCase> cases;
};

static bool read_manifest(const std::string &dir, Golden &g)
{
	std::ifstream in(dir + "/manifest.txt");
	if (!in)
		return false;
	std::string line;
	while (std::getline(in, line)) {
		std::istringstream ss(line);
		std::string tag;
		ss >> tag;
		if (tag == "tol") {
			ss >> g.raw_abs >> g.raw_rel >> g.box_px >> g.score_tol;
		} else if (tag == "case") {
			GoldenCase c;
			size_t n = 0;
			ss >> c.name >> c.width >> c.height >> c.pad_w >> c.pad_h >> n;
			g.cases.push_back(c);
		} else if (tag == "counts" && !g.cases.empty()) {
			size_t v;
			while (ss >> v)
				g.cases.back().counts.push_back(v);
		} else if (tag == "face" && !g.cases.empty()) {
			GoldenFace f{};
			for (float &x : f.v)
				ss >> x;
			g.cases.back().faces.push_back(f);
		}
	}
	return !g.cases.empty();
}

/* Binary P6, maxval 255 -> 4 bytes per pixel in the requested order */
static bool read_ppm(const std::string &path, std::vector<uint8_t> &px, int &w, int &h, ptzcolor::PixelFormat fmt)
{
	std::ifstream in(path, std::ios::binary);
	if (!in)
		return false;
	std::string magic;
	int maxval = 0;
	in >> magic >> w >> h >> maxval;
	in.get();
	if (magic != "P6" || maxval != 255 || w <= 0 || h <= 0)
		return false;
	std::vector<uint8_t> rgb((size_t)w * (size_t)h * 3);
	in.read(reinterpret_cast<char *>(rgb.data()), (std::streamsize)rgb.size());
	if (!in)
		return false;
	px.assign((size_t)w * (size_t)h * 4, 255);
	for (size_t i = 0; i < (size_t)w * (size_t)h; i++) {
		const uint8_t r = rgb[i * 3], g = rgb[i * 3 + 1], b = rgb[i * 3 + 2];
		if (fmt == ptzcolor::PixelFormat::RGBA8) {
			px[i * 4] = r;
			px[i * 4 + 1] = g;
			px[i * 4 + 2] = b;
		} else {
			px[i * 4] = b;
			px[i * 4 + 1] = g;
			px[i * 4 + 2] = r;
		}
	}
	return true;
}

static bool read_floats(const std::string &path, std::vector<float> &out)
{
	std::ifstream in(path, std::ios::binary | std::ios::ate);
	if (!in)
		return false;
	std::streamsize n = in.tellg();
	in.seekg(0);
	out.resize((size_t)n / 4);
	in.read(reinterpret_cast<char *>(out.data()), n);
	return (bool)in; /* little-endian host assumed (all supported targets) */
}

/* decode() and detect() both return fractions of the unpadded picture;
 * the golden values are pixels */
static void check_faces(const std::vector<Face> &got, const GoldenCase &c, const Golden &g)
{
	CHECK(got.size() == c.faces.size());
	const size_t n = std::min(got.size(), c.faces.size());
	const double W = c.width, H = c.height;
	for (size_t i = 0; i < n; i++) {
		const Face &f = got[i];
		const float *e = c.faces[i].v;
		CHECK_NEAR(f.x * W, e[0], g.box_px);
		CHECK_NEAR(f.y * H, e[1], g.box_px);
		CHECK_NEAR(f.w * W, e[2], g.box_px);
		CHECK_NEAR(f.h * H, e[3], g.box_px);
		CHECK_NEAR(f.score, e[4], g.score_tol);
		for (size_t k = 0; k < 5; k++) {
			CHECK_NEAR(f.landmarks[k].x * W, e[5 + 2 * k], g.box_px);
			CHECK_NEAR(f.landmarks[k].y * H, e[6 + 2 * k], g.box_px);
		}
	}
}

static void run_case(const FaceDetector &det, const std::string &dir, const GoldenCase &c, const Golden &g)
{
	for (auto fmt : {ptzcolor::PixelFormat::RGBA8, ptzcolor::PixelFormat::BGRA8}) {
		context = c.name + (fmt == ptzcolor::PixelFormat::RGBA8 ? "/rgba" : "/bgra");
		std::vector<uint8_t> px;
		int w = 0, h = 0;
		CHECK(read_ppm(dir + "/" + c.name + ".ppm", px, w, h, fmt));
		if (w != c.width || h != c.height)
			return;
		ptzcolor::ImageView img;
		img.data = px.data();
		img.width = w;
		img.height = h;
		img.stride = w * 4;
		img.format = fmt;

		std::vector<float> blob;
		int pw = 0, ph = 0;
		FaceDetector::preprocess(img, blob, pw, ph);
		CHECK(pw == c.pad_w && ph == c.pad_h);
		CHECK(blob.size() == (size_t)3 * (size_t)c.pad_w * (size_t)c.pad_h);

		RawOutputs raw;
		CHECK(det.runNetwork(blob, pw, ph, raw));
		std::vector<float> expect;
		CHECK(read_floats(dir + "/" + c.name + ".out.bin", expect));
		size_t off = 0;
		for (size_t t = 0; t < 12 && t < c.counts.size(); t++) {
			const size_t n = c.counts[t];
			CHECK(raw.tensors[t].size() == n);
			if (raw.tensors[t].size() == n && off + n <= expect.size()) {
				int bad = 0;
				double worst = 0.0;
				for (size_t i = 0; i < n; i++) {
					const double a = raw.tensors[t][i], b = expect[off + i];
					const double err = std::fabs(a - b) - (g.raw_abs + g.raw_rel * std::fabs(b));
					worst_abs = std::max(worst_abs, std::fabs(a - b));
					worst_rel =
						std::max(worst_rel, std::fabs(a - b) / std::max(std::fabs(b), 1e-2));
					if (err > 0) {
						bad++;
						worst = std::max(worst, std::fabs(a - b));
					}
				}
				checks++;
				if (bad) {
					std::fprintf(stderr, "[%s] %s: %d of %zu values off (worst |a-b| %.6g)\n",
						     context.c_str(), kOutputNames[t], bad, n, worst);
					failures++;
				}
			}
			off += n;
		}

		check_faces(FaceDetector::decode(raw, w, h, 0.6f), c, g);
		check_faces(det.detect(img, 0.6f, w), c, g);
		/* An input_width wider than the picture must not upscale */
		check_faces(det.detect(img, 0.6f, w * 2), c, g);

		/* Same picture with padded rows (stride > width * 4) */
		{
			const int stride = w * 4 + 52;
			std::vector<uint8_t> padded((size_t)stride * (size_t)h, 0xAB);
			for (int y = 0; y < h; y++)
				std::memcpy(&padded[(size_t)y * (size_t)stride], &px[(size_t)y * (size_t)w * 4],
					    (size_t)w * 4);
			ptzcolor::ImageView pv = img;
			pv.data = padded.data();
			pv.stride = stride;
			context = c.name + (fmt == ptzcolor::PixelFormat::RGBA8 ? "/rgba" : "/bgra") + "/stride";
			check_faces(det.detect(pv, 0.6f, w), c, g);
		}

		/* The picture enlarged 2x and 3x by pixel repetition: the box filter
		 * down to w px gives back exactly the original pixels (2x) or the
		 * same pixels via 3x3 averages of equal values, so the same faces */
		for (int f = 2; f <= 3; f++) {
			const int bw = w * f, bh = h * f;
			std::vector<uint8_t> big((size_t)bw * (size_t)bh * 4);
			for (int y = 0; y < bh; y++)
				for (int x = 0; x < bw; x++)
					std::memcpy(&big[((size_t)y * (size_t)bw + (size_t)x) * 4],
						    &px[((size_t)(y / f) * (size_t)w + (size_t)(x / f)) * 4], 4);
			ptzcolor::ImageView bv = img;
			bv.data = big.data();
			bv.width = bw;
			bv.height = bh;
			bv.stride = bw * 4;
			context = c.name + (fmt == ptzcolor::PixelFormat::RGBA8 ? "/rgba" : "/bgra") + "/x" +
				  std::to_string(f);
			check_faces(det.detect(bv, 0.6f, w), c, g);
		}
	}
}

/* A face must still be found at the default 320 px input after a
 * non-integer downscale (box filter, fractional taps) */
static void check_rescale(const FaceDetector &det, const std::string &dir)
{
	context = "rescale";
	std::vector<uint8_t> px;
	int w = 0, h = 0;
	if (!read_ppm(dir + "/exp64_480x384.ppm", px, w, h, ptzcolor::PixelFormat::BGRA8))
		return;
	ptzcolor::ImageView img;
	img.data = px.data();
	img.width = w;
	img.height = h;
	img.stride = w * 4;
	img.format = ptzcolor::PixelFormat::BGRA8;
	const std::vector<Face> full = det.detect(img, 0.6f, w);
	const std::vector<Face> small = det.detect(img, 0.6f, 400); /* 480 -> 400: 1.2x */
	CHECK(full.size() == 7);
	CHECK(small.size() == full.size());
	/* every face found at 480 has a partner at 400 within 1.5% of the frame */
	for (const Face &a : full) {
		bool found = false;
		for (const Face &b : small)
			if (std::fabs(a.cx() - b.cx()) < 0.015f && std::fabs(a.cy() - b.cy()) < 0.015f &&
			    std::fabs(a.h - b.h) < 0.015f)
				found = true;
		CHECK(found);
	}
}

static int bench(const FaceDetector &det)
{
	context = "bench";
	const int w = 1280, h = 720;
	std::vector<uint8_t> px((size_t)w * h * 4);
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++) {
			uint8_t *p = &px[((size_t)y * (size_t)w + (size_t)x) * 4];
			p[0] = (uint8_t)(x * 255 / w);
			p[1] = (uint8_t)(y * 255 / h);
			p[2] = (uint8_t)((x + y) & 255);
			p[3] = 255;
		}
	ptzcolor::ImageView img;
	img.data = px.data();
	img.width = w;
	img.height = h;
	img.stride = w * 4;
	std::vector<double> ms;
	for (int i = 0; i < 15; i++) {
		auto t0 = std::chrono::steady_clock::now();
		volatile size_t n = det.detect(img).size();
		(void)n;
		auto t1 = std::chrono::steady_clock::now();
		ms.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
	}
	std::sort(ms.begin(), ms.end());
	std::printf("detect() 1280x720 -> 320 px: median %.1f ms, best %.1f ms\n", ms[ms.size() / 2], ms[0]);
	CHECK(ms[ms.size() / 2] < 40.0);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc < 3) {
		std::fprintf(stderr, "usage: %s yunet.bin golden_dir [--bench]\n", argv[0]);
		return 2;
	}
	FaceDetector det;
	context = "load";
	CHECK(det.load(argv[1]));
	if (!det.loaded()) {
		std::fprintf(stderr, "load failed: %s\n", det.lastError().c_str());
		return 1;
	}
	/* Bad files must be refused, not crash */
	{
		FaceDetector bad;
		CHECK(!bad.load(std::string(argv[2]) + "/manifest.txt"));
		CHECK(!bad.load(std::string(argv[2]) + "/does-not-exist.bin"));
		CHECK(bad.detect(ptzcolor::ImageView{}).empty());
	}
	Golden g;
	context = "manifest";
	CHECK(read_manifest(argv[2], g));
	for (const auto &c : g.cases)
		run_case(det, argv[2], c, g);
	check_rescale(det, argv[2]);
	std::printf("raw tensors: worst |a-b| %.3g, worst relative %.3g\n", worst_abs, worst_rel);
	for (int i = 3; i < argc; i++)
		if (std::strcmp(argv[i], "--bench") == 0)
			bench(det);
	std::printf("%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
