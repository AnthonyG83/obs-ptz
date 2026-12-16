/* Camera colour calibration - tests for src/color/chart-detect
 *
 * SPDX-License-Identifier: GPLv2
 *
 * No real camera frames exist yet, so the corpus is synthetic and generated
 * here, deterministically (own PRNG and normal table: no std:: random
 * distributions, whose output differs between standard libraries):
 *  - the chart is drawn from its reference colours (labToLinear) with the
 *    physical card's layout: patches on a cols x rows grid, dark gaps
 *    between them and a dark card border around (sometimes a light logo
 *    strip), projected with a pinhole camera (tilt, any in-plane rotation,
 *    focal length) and anti-aliased;
 *  - then the camera: lighting gradient and vignetting, blur, white balance
 *    error (Planckian 2800..8000 K against a D65-balanced camera),
 *    exposure error, sRGB encode, noise, 8-bit, RGBA or BGRA with padding;
 *  - busy backgrounds: random rectangles, textures, colourful squares,
 *    checkerboards, a bookshelf, and mixtures;
 *  - negatives: no chart, a card with random colours, a card with random
 *    colours plus a neutral ramp column, a shuffled real chart, a 6 x 8 grid;
 *  - highlights: a soft white spot on the card (peak 0.15..0.6 of white,
 *    0.5..1.5 patch pitch wide); the card must then not be found, or be
 *    found with every patch it reads within 0.03 of the same picture
 *    without the highlight.
 *
 * Usage: test_chart_detect [--quick] [--dump DIR]
 *   --quick  fewer frames (used by ctest)
 *   --dump   write a few frames as .ppm for eyeballing
 *
 * Stand-alone build:
 *   clang++ -std=c++17 -O2 -Isrc tests/color/test_chart_detect.cpp \
 *     src/color/chart-detect.cpp src/color/color-math.cpp -o dtest && ./dtest
 */
#include "color/chart-detect.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace ptzcolor;

static int failures = 0;
static int checks = 0;

#define CHECK(cond)                                                                           \
	do {                                                                                  \
		checks++;                                                                     \
		if (!(cond)) {                                                                \
			std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
			failures++;                                                           \
		}                                                                             \
	} while (0)

static const double kPi = 3.14159265358979323846;

/* ------------------------------------------------------------ PRNG */

struct Rng {
	uint64_t s;
	explicit Rng(uint64_t seed) : s(seed) {}
	uint64_t next()
	{
		uint64_t z = (s += 0x9E3779B97F4A7C15ull);
		z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
		z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
		return z ^ (z >> 31);
	}
	double uni() { return static_cast<double>(next() >> 11) * (1.0 / 9007199254740992.0); }
	double uni(double a, double b) { return a + (b - a) * uni(); }
	int irange(int a, int b) { return a + static_cast<int>(uni() * (b - a + 1)) % (b - a + 1); }
	double normal()
	{
		double u1 = std::max(1e-12, uni()), u2 = uni();
		return std::sqrt(-2.0 * std::log(u1)) * std::cos(2 * kPi * u2);
	}
};

/* ------------------------------------------------------------ frame buffers */

struct Lin {
	int w = 0, h = 0;
	std::vector<float> p; /* linear rgb */
	void init(int W, int H)
	{
		w = W;
		h = H;
		p.assign(static_cast<size_t>(W) * H * 3, 0.0f);
	}
	float *at(int x, int y) { return &p[(static_cast<size_t>(y) * w + x) * 3]; }
};

struct Frame {
	int w = 0, h = 0, stride = 0;
	PixelFormat fmt = PixelFormat::RGBA8;
	std::vector<uint8_t> data;
	ImageView view() const
	{
		ImageView v;
		v.data = data.data();
		v.width = w;
		v.height = h;
		v.stride = stride;
		v.format = fmt;
		return v;
	}
};

struct Col {
	float r, g, b;
};

static Col randCol(Rng &r, double lo = 0.01, double hi = 0.85)
{
	return {static_cast<float>(r.uni(lo, hi)), static_cast<float>(r.uni(lo, hi)),
		static_cast<float>(r.uni(lo, hi))};
}

static Col saturatedCol(Rng &r)
{
	/* vivid, chart-like colours */
	double h = r.uni(0, 6), s = r.uni(0.5, 1.0), v = r.uni(0.15, 0.9);
	double c = v * s, x = c * (1 - std::fabs(std::fmod(h, 2.0) - 1)), m = v - c;
	double rr = 0, gg = 0, bb = 0;
	int hi = static_cast<int>(h);
	switch (hi) {
	case 0:
		rr = c;
		gg = x;
		break;
	case 1:
		rr = x;
		gg = c;
		break;
	case 2:
		gg = c;
		bb = x;
		break;
	case 3:
		gg = x;
		bb = c;
		break;
	case 4:
		rr = x;
		bb = c;
		break;
	default:
		rr = c;
		bb = x;
		break;
	}
	return {static_cast<float>(decode(rr + m)), static_cast<float>(decode(gg + m)),
		static_cast<float>(decode(bb + m))};
}

static void fillRect(Lin &L, double x0, double y0, double x1, double y1, Col c)
{
	int a = std::max(0, static_cast<int>(std::floor(x0))), b = std::min(L.w, static_cast<int>(std::ceil(x1)));
	int d = std::max(0, static_cast<int>(std::floor(y0))), e = std::min(L.h, static_cast<int>(std::ceil(y1)));
	for (int y = d; y < e; y++)
		for (int x = a; x < b; x++) {
			float *p = L.at(x, y);
			p[0] = c.r;
			p[1] = c.g;
			p[2] = c.b;
		}
}

/* convex polygon, no anti-aliasing (blur and the detector's downscale hide it) */
static void fillPoly(Lin &L, const std::vector<Point> &poly, Col c)
{
	double x0 = 1e9, x1 = -1e9, y0 = 1e9, y1 = -1e9;
	for (const Point &p : poly) {
		x0 = std::min(x0, p.x);
		x1 = std::max(x1, p.x);
		y0 = std::min(y0, p.y);
		y1 = std::max(y1, p.y);
	}
	double area = 0;
	for (size_t k = 0; k < poly.size(); k++) {
		const Point &p = poly[k], &n = poly[(k + 1) % poly.size()];
		area += p.x * n.y - n.x * p.y;
	}
	double sg = area >= 0 ? 1 : -1;
	for (int y = std::max(0, static_cast<int>(y0)); y < std::min(L.h, static_cast<int>(y1) + 1); y++)
		for (int x = std::max(0, static_cast<int>(x0)); x < std::min(L.w, static_cast<int>(x1) + 1); x++) {
			bool in = true;
			for (size_t k = 0; k < poly.size() && in; k++) {
				const Point &p = poly[k], &n = poly[(k + 1) % poly.size()];
				double cr = (n.x - p.x) * (y + 0.5 - p.y) - (n.y - p.y) * (x + 0.5 - p.x);
				in = cr * sg >= 0;
			}
			if (in) {
				float *q = L.at(x, y);
				q[0] = c.r;
				q[1] = c.g;
				q[2] = c.b;
			}
		}
}

static std::vector<Point> rotRect(double cx, double cy, double w, double h, double ang)
{
	double c = std::cos(ang), s = std::sin(ang);
	std::vector<Point> out;
	for (auto d : {std::make_pair(-1, -1), std::make_pair(1, -1), std::make_pair(1, 1), std::make_pair(-1, 1)}) {
		double x = d.first * w / 2, y = d.second * h / 2;
		out.push_back({cx + c * x - s * y, cy + s * x + c * y});
	}
	return out;
}

/* ------------------------------------------------------------ backgrounds */

enum Bg { BgPlain, BgRects, BgTexture, BgSquares, BgChecker, BgShelf, BgMixed, BgCount };
static const char *bgName(int b)
{
	static const char *n[] = {"plain", "rects", "texture", "squares", "checker", "shelf", "mixed"};
	return n[b];
}

static void bgPlain(Lin &L, Rng &r)
{
	Col a = randCol(r, 0.05, 0.6), b = randCol(r, 0.05, 0.6);
	double ang = r.uni(0, 2 * kPi), c = std::cos(ang), s = std::sin(ang);
	for (int y = 0; y < L.h; y++)
		for (int x = 0; x < L.w; x++) {
			double t = 0.5 + 0.5 * ((x - L.w / 2.0) * c + (y - L.h / 2.0) * s) / L.w;
			float *p = L.at(x, y);
			p[0] = static_cast<float>(a.r + (b.r - a.r) * t);
			p[1] = static_cast<float>(a.g + (b.g - a.g) * t);
			p[2] = static_cast<float>(a.b + (b.b - a.b) * t);
		}
}

static void bgTexture(Lin &L, Rng &r)
{
	/* value noise, 3 octaves, colourised between two colours */
	Col a = randCol(r, 0.02, 0.7), b = randCol(r, 0.02, 0.7);
	const int G = 64;
	std::vector<float> lat[3];
	for (auto &l : lat) {
		l.resize(G * G);
		for (float &v : l)
			v = static_cast<float>(r.uni());
	}
	double cell[3] = {r.uni(60, 200), r.uni(15, 50), r.uni(4, 12)};
	for (int y = 0; y < L.h; y++)
		for (int x = 0; x < L.w; x++) {
			double t = 0, wsum = 0;
			for (int o = 0; o < 3; o++) {
				double fx = x / cell[o], fy = y / cell[o];
				int ix = static_cast<int>(fx), iy = static_cast<int>(fy);
				double ax = fx - ix, ay = fy - iy;
				ax = ax * ax * (3 - 2 * ax);
				ay = ay * ay * (3 - 2 * ay);
				const std::vector<float> &l = lat[o];
				auto v = [&](int i, int j) {
					return l[((j % G) * G) + (i % G)];
				};
				double top = v(ix, iy) + (v(ix + 1, iy) - v(ix, iy)) * ax;
				double bot = v(ix, iy + 1) + (v(ix + 1, iy + 1) - v(ix, iy + 1)) * ax;
				double wgt = 1.0 / (1 << o);
				t += (top + (bot - top) * ay) * wgt;
				wsum += wgt;
			}
			t /= wsum;
			float *p = L.at(x, y);
			p[0] = static_cast<float>(a.r + (b.r - a.r) * t);
			p[1] = static_cast<float>(a.g + (b.g - a.g) * t);
			p[2] = static_cast<float>(a.b + (b.b - a.b) * t);
		}
}

static void bgRects(Lin &L, Rng &r, int n)
{
	for (int k = 0; k < n; k++) {
		double w = r.uni(10, 400), h = r.uni(10, 400);
		double cx = r.uni(0, L.w), cy = r.uni(0, L.h);
		Col c = r.uni() < 0.5 ? randCol(r) : saturatedCol(r);
		if (r.uni() < 0.6)
			fillRect(L, cx - w / 2, cy - h / 2, cx + w / 2, cy + h / 2, c);
		else
			fillPoly(L, rotRect(cx, cy, w, h, r.uni(0, kPi)), c);
	}
}

static void bgSquares(Lin &L, Rng &r, double size)
{
	/* colourful squares of chart-patch size, scattered, some in small rows */
	int n = r.irange(25, 90);
	for (int k = 0; k < n; k++) {
		double s = size * r.uni(0.6, 1.4);
		double cx = r.uni(0, L.w), cy = r.uni(0, L.h), ang = r.uni(0, kPi);
		int run = r.uni() < 0.3 ? r.irange(2, 4) : 1;
		for (int q = 0; q < run; q++) {
			double ox = q * s * 1.2 * std::cos(ang), oy = q * s * 1.2 * std::sin(ang);
			fillPoly(L, rotRect(cx + ox, cy + oy, s, s, ang), saturatedCol(r));
		}
	}
}

static void bgChecker(Lin &L, Rng &r)
{
	double cell = r.uni(18, 90), ang = r.uni(0, kPi / 2);
	double c = std::cos(ang), s = std::sin(ang);
	Col a = randCol(r, 0.0, 0.1), b = randCol(r, 0.4, 0.9);
	if (r.uni() < 0.3) {
		a = saturatedCol(r);
		b = saturatedCol(r);
	}
	double x0 = r.uni(0, L.w * 0.5), y0 = r.uni(0, L.h * 0.5);
	double x1 = x0 + r.uni(L.w * 0.3, L.w * 0.7), y1 = y0 + r.uni(L.h * 0.3, L.h * 0.7);
	for (int y = static_cast<int>(y0); y < std::min(L.h, static_cast<int>(y1)); y++)
		for (int x = static_cast<int>(x0); x < std::min(L.w, static_cast<int>(x1)); x++) {
			double u = (x * c + y * s) / cell, v = (-x * s + y * c) / cell;
			bool odd = ((static_cast<long>(std::floor(u)) + static_cast<long>(std::floor(v))) & 1) != 0;
			Col k = odd ? a : b;
			float *p = L.at(x, y);
			p[0] = k.r;
			p[1] = k.g;
			p[2] = k.b;
		}
}

static void bgShelf(Lin &L, Rng &r)
{
	Col wood = {static_cast<float>(r.uni(0.08, 0.3)), static_cast<float>(r.uni(0.04, 0.15)),
		    static_cast<float>(r.uni(0.01, 0.08))};
	fillRect(L, 0, 0, L.w, L.h, wood);
	double shelfH = r.uni(160, 300);
	for (double top = r.uni(0, 40); top < L.h; top += shelfH) {
		double board = r.uni(12, 30);
		double x = r.uni(0, 30);
		while (x < L.w) {
			double bw = r.uni(14, 70), bh = r.uni(0.6, 0.95) * (shelfH - board);
			Col c = r.uni() < 0.6 ? saturatedCol(r) : randCol(r);
			fillRect(L, x, top + shelfH - board - bh, x + bw, top + shelfH - board, c);
			/* a label on the spine */
			if (r.uni() < 0.5)
				fillRect(L, x + bw * 0.2, top + shelfH - board - bh * 0.7, x + bw * 0.8,
					 top + shelfH - board - bh * 0.55, randCol(r, 0.5, 0.9));
			x += bw + r.uni(0, 4);
		}
		Col bc = {wood.r * 1.4f, wood.g * 1.4f, wood.b * 1.4f};
		fillRect(L, 0, top + shelfH - board, L.w, top + shelfH, bc);
	}
}

static void drawBackground(Lin &L, Rng &r, int bg, double patchPx)
{
	switch (bg) {
	case BgPlain:
		bgPlain(L, r);
		break;
	case BgRects:
		bgPlain(L, r);
		bgRects(L, r, r.irange(30, 150));
		break;
	case BgTexture:
		bgTexture(L, r);
		break;
	case BgSquares:
		bgPlain(L, r);
		bgSquares(L, r, patchPx);
		break;
	case BgChecker:
		bgTexture(L, r);
		bgChecker(L, r);
		break;
	case BgShelf:
		bgShelf(L, r);
		break;
	default:
		bgTexture(L, r);
		bgRects(L, r, r.irange(10, 40));
		bgSquares(L, r, patchPx);
		if (r.uni() < 0.5)
			bgChecker(L, r);
		break;
	}
}

/* ------------------------------------------------------------ the card */

struct M3 {
	double m[9];
	Point map(double x, double y) const
	{
		double w = m[6] * x + m[7] * y + m[8];
		return {(m[0] * x + m[1] * y + m[2]) / w, (m[3] * x + m[4] * y + m[5]) / w};
	}
};

static M3 inv3(const M3 &a)
{
	const double *m = a.m;
	double d = m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) +
		   m[2] * (m[3] * m[7] - m[4] * m[6]);
	M3 o;
	o.m[0] = (m[4] * m[8] - m[5] * m[7]) / d;
	o.m[1] = (m[2] * m[7] - m[1] * m[8]) / d;
	o.m[2] = (m[1] * m[5] - m[2] * m[4]) / d;
	o.m[3] = (m[5] * m[6] - m[3] * m[8]) / d;
	o.m[4] = (m[0] * m[8] - m[2] * m[6]) / d;
	o.m[5] = (m[2] * m[3] - m[0] * m[5]) / d;
	o.m[6] = (m[3] * m[7] - m[4] * m[6]) / d;
	o.m[7] = (m[1] * m[6] - m[0] * m[7]) / d;
	o.m[8] = (m[0] * m[4] - m[1] * m[3]) / d;
	return o;
}

/* card coords (cell units, patch area [0,cols]x[0,rows]) -> image, through
 * the 4 projected patch-area corners */
static M3 cardToImage(const Quad &q, double cols, double rows)
{
	Homography h = homography(q);
	M3 o = {{h.a / cols, h.b / rows, h.c, h.d / cols, h.e / rows, h.f, h.g / cols, h.h / rows, 1}};
	return o;
}

struct Card {
	int cols = 4, rows = 6;
	std::vector<Col> patch; /* column-major like ChartDef::patches */
	double gap = 0.15;      /* fraction of the pitch */
	double border = 0.5;    /* card border beyond the patch area, in pitches */
	double extraBottom = 0; /* logo strip */
	int hingeAt = 0;        /* SpyderCHECKR 48 open: a hinge before this column (0 = none) */
	double hinge = 0;       /* its extra width, in pitches */
	Col frame{0.02f, 0.02f, 0.02f}, logo{0.6f, 0.6f, 0.6f};
	double width() const { return cols + hinge; }
	double cellX(int ci) const { return ci + (hingeAt > 0 && ci >= hingeAt ? hinge : 0.0); }
};

static Col cardColour(const Card &c, double X, double Y, bool *on)
{
	*on = X >= -c.border && Y >= -c.border && X <= c.width() + c.border && Y <= c.rows + c.border + c.extraBottom;
	if (!*on)
		return {};
	if (c.hingeAt > 0 && X >= c.hingeAt) {
		if (X < c.hingeAt + c.hinge)
			return c.frame;
		X -= c.hinge;
	}
	if (X > 0 && Y > 0 && X < c.cols && Y < c.rows) {
		int ci = static_cast<int>(X), ri = static_cast<int>(Y);
		double fx = X - ci, fy = Y - ri, g = c.gap / 2;
		if (fx >= g && fx <= 1 - g && fy >= g && fy <= 1 - g)
			return c.patch[static_cast<size_t>(ci * c.rows + ri)];
		return c.frame;
	}
	if (c.extraBottom > 0 && Y > c.rows + c.border * 0.5 && Y < c.rows + c.border + c.extraBottom * 0.7 &&
	    X > c.cols * 0.3 && X < c.cols * 0.7)
		return c.logo;
	return c.frame;
}

static void drawCard(Lin &L, const Card &c, const M3 &toImg)
{
	M3 toCard = inv3(toImg);
	double x0 = 1e9, x1 = -1e9, y0 = 1e9, y1 = -1e9;
	for (double X : {-c.border, c.width() + c.border})
		for (double Y : {-c.border, c.rows + c.border + c.extraBottom}) {
			Point p = toImg.map(X, Y);
			x0 = std::min(x0, p.x);
			x1 = std::max(x1, p.x);
			y0 = std::min(y0, p.y);
			y1 = std::max(y1, p.y);
		}
	const double sub[2] = {0.25, 0.75};
	for (int y = std::max(0, static_cast<int>(y0) - 1); y < std::min(L.h, static_cast<int>(y1) + 2); y++)
		for (int x = std::max(0, static_cast<int>(x0) - 1); x < std::min(L.w, static_cast<int>(x1) + 2); x++) {
			float acc[3] = {0, 0, 0};
			int n = 0;
			for (double sy : sub)
				for (double sx : sub) {
					Point q = toCard.map(x + sx, y + sy);
					bool on = false;
					Col k = cardColour(c, q.x, q.y, &on);
					if (on) {
						acc[0] += k.r;
						acc[1] += k.g;
						acc[2] += k.b;
						n++;
					}
				}
			if (!n)
				continue;
			float *p = L.at(x, y);
			for (int k = 0; k < 3; k++)
				p[k] = p[k] * (4 - n) / 4.0f + acc[k] / 4.0f;
		}
}

static Card realCard(const ChartDef &chart)
{
	Card c;
	c.cols = chart.columns();
	c.rows = chart.rows;
	for (const PatchRef &p : chart.patches) {
		Vec3 l = labToLinear(p.L, p.a, p.b);
		c.patch.push_back({static_cast<float>(std::max(0.0, l[0])), static_cast<float>(std::max(0.0, l[1])),
				   static_cast<float>(std::max(0.0, l[2]))});
	}
	return c;
}

static void randomCardLook(Card &c, Rng &r)
{
	c.gap = r.uni(0.10, 0.22);
	c.border = r.uni(0.25, 0.8);
	c.extraBottom = r.uni() < 0.4 ? r.uni(0.4, 1.2) : 0.0;
	double v = r.uni() < 0.9 ? r.uni(0.005, 0.05) : r.uni(0.12, 0.22); /* dark, sometimes mid gray */
	c.frame = {static_cast<float>(v), static_cast<float>(v * r.uni(0.95, 1.05)),
		   static_cast<float>(v * r.uni(0.95, 1.1))};
	c.logo = randCol(r, 0.4, 0.9);
}

/* ------------------------------------------------------------ pose */

struct Pose {
	Quad patchQuad; /* projected patch-area corners (cell lattice, [0,cols]x[0,rows]) */
	M3 toImg;
};

/* Projects the card with a pinhole camera, then scales/places it in the
 * frame so the patch area covers `area` of the frame. mode 0: card fully
 * inside; 1: card partly outside (at least one whole cell outside) */
static bool makePose(Rng &r, int W, int H, const Card &c, double area, double tiltMax, double roll, int mode, Pose *out)
{
	double tx = r.uni(-1, 1) * tiltMax * kPi / 180, ty = r.uni(-1, 1) * tiltMax * kPi / 180;
	/* keep the combined tilt within tiltMax */
	double tt = std::hypot(tx, ty), tm = tiltMax * kPi / 180;
	if (tt > tm && tt > 0) {
		tx *= tm / tt;
		ty *= tm / tt;
	}
	double focal = r.uni(0.8, 2.5); /* x frame width */
	double cr = std::cos(roll), sr = std::sin(roll);
	double cx = std::cos(tx), sx = std::sin(tx), cy = std::cos(ty), sy = std::sin(ty);
	auto project = [&](double X, double Y) {
		/* centre the patch area, roll in plane, tilt about x then y, then pinhole */
		double x = X - c.width() / 2.0, y = Y - c.rows / 2.0, z = 0;
		double x1 = cr * x - sr * y, y1 = sr * x + cr * y;
		double y2 = cx * y1 - sx * z, z2 = sx * y1 + cx * z;
		double x3 = cy * x1 + sy * z2, z3 = -sy * x1 + cy * z2;
		double D = 12.0, F = focal * 12.0;
		return Point{F * x3 / (D + z3), F * y2 / (D + z3)};
	};
	Quad q = {project(0, 0), project(c.width(), 0), project(c.width(), c.rows), project(0, c.rows)};
	double a0 = 0;
	for (int k = 0; k < 4; k++)
		a0 += q[k].x * q[(k + 1) % 4].y - q[(k + 1) % 4].x * q[k].y;
	a0 = std::fabs(a0) / 2;
	double scale = std::sqrt(area * W * H / a0);
	for (int tries = 0; tries < 200; tries++) {
		Quad s;
		for (int k = 0; k < 4; k++)
			s[k] = {q[k].x * scale, q[k].y * scale};
		M3 m0 = cardToImage(s, c.width(), c.rows);
		/* card bounding box (with border) */
		double x0 = 1e9, x1 = -1e9, y0 = 1e9, y1 = -1e9;
		for (double X : {-c.border, c.width() + c.border})
			for (double Y : {-c.border, c.rows + c.border + c.extraBottom}) {
				Point p = m0.map(X, Y);
				x0 = std::min(x0, p.x);
				x1 = std::max(x1, p.x);
				y0 = std::min(y0, p.y);
				y1 = std::max(y1, p.y);
			}
		double ox, oy;
		if (mode == 0) {
			if (x1 - x0 > W - 8 || y1 - y0 > H - 8) {
				scale *= 0.97;
				continue;
			}
			ox = r.uni(4 - x0, W - 4 - x1);
			oy = r.uni(4 - y0, H - 4 - y1);
		} else {
			ox = r.uni(-x1 + 0.3 * (x1 - x0), W - x0 - 0.3 * (x1 - x0));
			oy = r.uni(-y1 + 0.3 * (y1 - y0), H - y0 - 0.3 * (y1 - y0));
		}
		for (int k = 0; k < 4; k++)
			s[k] = {s[k].x + ox, s[k].y + oy};
		M3 m = cardToImage(s, c.width(), c.rows);
		if (mode == 1) {
			int cellsOut = 0, centresIn = 0;
			for (int ci = 0; ci < c.cols; ci++)
				for (int ri = 0; ri < c.rows; ri++) {
					int out4 = 0;
					for (int a = 0; a < 2; a++)
						for (int b = 0; b < 2; b++) {
							Point p = m.map(c.cellX(ci) + a, ri + b);
							out4 += p.x < 0 || p.y < 0 || p.x >= W || p.y >= H;
						}
					cellsOut += out4 == 4;
					Point pc = m.map(c.cellX(ci) + 0.5, ri + 0.5);
					centresIn += pc.x >= 0 && pc.y >= 0 && pc.x < W && pc.y < H;
				}
			if (cellsOut < 1 || centresIn < 8)
				continue;
		}
		out->patchQuad = s;
		out->toImg = m;
		return true;
	}
	return false;
}

/* ------------------------------------------------------------ camera */

static Vec3 kelvinRgb(double T)
{
	double t = T, x, y;
	if (t < 4000)
		x = -0.2661239e9 / (t * t * t) - 0.2343589e6 / (t * t) + 0.8776956e3 / t + 0.179910;
	else
		x = -3.0258469e9 / (t * t * t) + 2.1070379e6 / (t * t) + 0.2226347e3 / t + 0.240390;
	if (t < 2222)
		y = -1.1063814 * x * x * x - 1.34811020 * x * x + 2.18555832 * x - 0.20219683;
	else if (t < 4000)
		y = -0.9549476 * x * x * x - 1.37418593 * x * x + 2.09137015 * x - 0.16748867;
	else
		y = 3.0817580 * x * x * x - 5.87338670 * x * x + 3.75112997 * x - 0.37001483;
	double X = x / y, Y = 1, Z = (1 - x - y) / y;
	Vec3 rgb = {3.2406 * X - 1.5372 * Y - 0.4986 * Z, -0.9689 * X + 1.8758 * Y + 0.0415 * Z,
		    0.0557 * X - 0.2040 * Y + 1.0570 * Z};
	return {rgb[0] / rgb[1], 1.0, rgb[2] / rgb[1]};
}

struct Camera {
	double noise = 1;     /* sigma, 8-bit levels */
	double blur = 0;      /* sigma, px */
	double stops = 0;     /* exposure error */
	double kelvin = 6500; /* light colour vs a D65-balanced camera */
	double vignette = 0;  /* 0..1 corner darkening */
	double gradient = 0;  /* 0..1 lighting ramp across the frame */
	double gradAng = 0;
};

static void boxBlur(Lin &L, double sigma)
{
	if (sigma < 0.3)
		return;
	/* three box passes ~ gaussian */
	int rad = std::max(1, static_cast<int>(std::lround((std::sqrt(4.0 * sigma * sigma + 1) - 1) / 2)));
	std::vector<float> line(static_cast<size_t>(std::max(L.w, L.h)) * 3);
	for (int pass = 0; pass < 3; pass++) {
		for (int axis = 0; axis < 2; axis++) {
			int n = axis == 0 ? L.w : L.h, m = axis == 0 ? L.h : L.w;
			for (int o = 0; o < m; o++) {
				for (int k = 0; k < n; k++) {
					float *p = axis == 0 ? L.at(k, o) : L.at(o, k);
					for (int c = 0; c < 3; c++)
						line[static_cast<size_t>(k) * 3 + c] = p[c];
				}
				for (int c = 0; c < 3; c++) {
					double s = 0;
					for (int k = -rad; k <= rad; k++)
						s += line[static_cast<size_t>(std::clamp(k, 0, n - 1)) * 3 + c];
					for (int k = 0; k < n; k++) {
						float *p = axis == 0 ? L.at(k, o) : L.at(o, k);
						p[c] = static_cast<float>(s / (2 * rad + 1));
						s += line[static_cast<size_t>(std::clamp(k + rad + 1, 0, n - 1)) * 3 +
							  c] -
						     line[static_cast<size_t>(std::clamp(k - rad, 0, n - 1)) * 3 + c];
					}
				}
			}
		}
	}
}

static const std::vector<uint8_t> &encodeLut()
{
	static std::vector<uint8_t> lut = [] {
		std::vector<uint8_t> v(65536);
		for (size_t i = 0; i < v.size(); i++)
			v[i] = static_cast<uint8_t>(std::lround(encode(i / 65535.0) * 255.0));
		return v;
	}();
	return lut;
}

static const std::vector<float> &normalTable()
{
	static std::vector<float> t = [] {
		Rng r(0xC0FFEE);
		std::vector<float> v(1 << 16);
		for (float &x : v)
			x = static_cast<float>(r.normal());
		return v;
	}();
	return t;
}

static void shoot(Lin &L, const Camera &cam, Rng &r, PixelFormat fmt, int pad, Frame *f)
{
	boxBlur(L, cam.blur);
	Vec3 wb = kelvinRgb(cam.kelvin), ref = kelvinRgb(6504);
	double g[3] = {wb[0] / ref[0], 1.0, wb[2] / ref[2]};
	double norm = std::max({g[0], g[1], g[2]});
	double e = std::pow(2.0, cam.stops);
	for (double &v : g)
		v = v / norm * e;
	const std::vector<uint8_t> &lut = encodeLut();
	const std::vector<float> &nt = normalTable();
	f->w = L.w;
	f->h = L.h;
	f->fmt = fmt;
	f->stride = L.w * 4 + pad;
	f->data.assign(static_cast<size_t>(f->stride) * L.h, 0);
	double gc = std::cos(cam.gradAng), gs = std::sin(cam.gradAng);
	uint32_t ni = static_cast<uint32_t>(r.next());
	const int ri = fmt == PixelFormat::BGRA8 ? 2 : 0, bi = fmt == PixelFormat::BGRA8 ? 0 : 2;
	for (int y = 0; y < L.h; y++)
		for (int x = 0; x < L.w; x++) {
			double nx = (x - L.w / 2.0) / (L.w / 2.0), ny = (y - L.h / 2.0) / (L.w / 2.0);
			double light = (1 - cam.vignette * (nx * nx + ny * ny) / 1.3) *
				       (1 - cam.gradient * 0.5 * (1 + nx * gc + ny * gs));
			float *p = L.at(x, y);
			uint8_t *o = &f->data[static_cast<size_t>(y) * f->stride + static_cast<size_t>(x) * 4];
			const int ch[3] = {ri, 1, bi};
			for (int c = 0; c < 3; c++) {
				double v = std::clamp(p[c] * g[c] * light, 0.0, 1.0);
				double enc = lut[static_cast<size_t>(v * 65535.0 + 0.5)];
				ni = ni * 1664525u + 1013904223u;
				enc += cam.noise * nt[ni >> 16];
				o[ch[c]] = static_cast<uint8_t>(std::clamp(std::lround(enc), 0L, 255L));
			}
			o[3] = 255;
		}
}

static void writePpm(const Frame &f, const std::string &path)
{
	FILE *fp = std::fopen(path.c_str(), "wb");
	if (!fp)
		return;
	std::fprintf(fp, "P6\n%d %d\n255\n", f.w, f.h);
	const int ri = f.fmt == PixelFormat::BGRA8 ? 2 : 0, bi = f.fmt == PixelFormat::BGRA8 ? 0 : 2;
	for (int y = 0; y < f.h; y++)
		for (int x = 0; x < f.w; x++) {
			const uint8_t *p = &f.data[static_cast<size_t>(y) * f.stride + static_cast<size_t>(x) * 4];
			uint8_t c[3] = {p[ri], p[1], p[bi]};
			std::fwrite(c, 1, 3, fp);
		}
	std::fclose(fp);
}

/* ------------------------------------------------------------ scenarios */

struct Bucket {
	const char *name;
	double areaMin, areaMax, tiltMax;
	double noiseMin, noiseMax, blurMax, stopsMax, kMin, kMax, vignMax, gradMax;
	bool anyRoll, busy;
	double occlude;
};

static const Bucket kClean = {"clean", 0.08, 0.35, 12, 0.5, 2, 0.6, 0.25, 5200, 7200, 0.10, 0.10, false, false, 0};
static const Bucket kModerate = {"moderate", 0.05, 0.55, 25, 1, 4, 1.2, 0.8, 3800, 7000, 0.25, 0.25, true, true, 0};
static const Bucket kHard = {"hard", 0.04, 0.70, 35, 2, 8, 2.5, 1.5, 2800, 8000, 0.45, 0.40, true, true, 0.5};

/* Glare: a Positive scene (same seed, same picture) plus a soft white
 * highlight on the card */
enum Kind { Positive, PartlyOutside, NegNone, NegRandomCard, NegRampCard, NegShuffled, NegBigGrid, Open48, Glare };

struct Scene {
	Frame frame;
	bool hasTruth = false;
	std::string chartId;
	Quad truth{};         /* operator corners: outer corners of the corner patches */
	std::string chartId2; /* Open48: the other page is right too */
	Quad truth2{};
	double area = 0;
	int bg = 0;
	bool occluded = false;
	Camera cam;
};

static Camera randomCamera(Rng &r, const Bucket &b)
{
	Camera c;
	c.noise = r.uni(b.noiseMin, b.noiseMax);
	c.blur = r.uni(0, b.blurMax);
	c.stops = r.uni(-b.stopsMax, b.stopsMax);
	/* the hard bucket leans on the extremes */
	if (b.stopsMax >= 1.0 && r.uni() < 0.4)
		c.stops = (r.uni() < 0.5 ? -1 : 1) * r.uni(b.stopsMax * 0.8, b.stopsMax);
	c.kelvin = std::exp(r.uni(std::log(b.kMin), std::log(b.kMax)));
	c.vignette = r.uni(0, b.vignMax);
	c.gradient = r.uni(0, b.gradMax);
	c.gradAng = r.uni(0, 2 * kPi);
	return c;
}

static void drawFinger(Lin &L, Rng &r, const Pose &pose, const Card &card)
{
	/* a finger over one corner patch, coming from outside the card */
	int corner = r.irange(0, 3);
	double ci = (corner == 1 || corner == 2) ? card.cols - 0.5 : 0.5;
	double rj = (corner >= 2) ? card.rows - 0.5 : 0.5;
	Point tip = pose.toImg.map(ci + r.uni(-0.15, 0.15), rj + r.uni(-0.15, 0.15));
	Point centre = pose.toImg.map(card.cols / 2.0, card.rows / 2.0);
	double pitch = std::hypot(pose.toImg.map(ci + 1, rj).x - pose.toImg.map(ci, rj).x,
				  pose.toImg.map(ci + 1, rj).y - pose.toImg.map(ci, rj).y);
	double dx = tip.x - centre.x, dy = tip.y - centre.y, d = std::hypot(dx, dy);
	double ang = std::atan2(dy, dx) + r.uni(-0.6, 0.6);
	dx = std::cos(ang);
	dy = std::sin(ang);
	(void)d;
	double rad = pitch * r.uni(0.35, 0.55), len = pitch * 4;
	Col skin = {static_cast<float>(r.uni(0.35, 0.6)), static_cast<float>(r.uni(0.2, 0.32)),
		    static_cast<float>(r.uni(0.12, 0.22))};
	int x0 = std::max(0, static_cast<int>(std::min(tip.x, tip.x + dx * len) - rad - 2));
	int x1 = std::min(L.w - 1, static_cast<int>(std::max(tip.x, tip.x + dx * len) + rad + 2));
	int y0 = std::max(0, static_cast<int>(std::min(tip.y, tip.y + dy * len) - rad - 2));
	int y1 = std::min(L.h - 1, static_cast<int>(std::max(tip.y, tip.y + dy * len) + rad + 2));
	for (int y = y0; y <= y1; y++)
		for (int x = x0; x <= x1; x++) {
			double px = x + 0.5 - tip.x, py = y + 0.5 - tip.y;
			double t = std::clamp(px * dx + py * dy, 0.0, len);
			double ex = px - t * dx, ey = py - t * dy, e2 = std::sqrt(ex * ex + ey * ey);
			if (e2 > rad)
				continue;
			double shade = 0.75 + 0.25 * std::sqrt(std::max(0.0, 1 - (e2 / rad) * (e2 / rad)));
			float *p = L.at(x, y);
			p[0] = static_cast<float>(skin.r * shade);
			p[1] = static_cast<float>(skin.g * shade);
			p[2] = static_cast<float>(skin.b * shade);
		}
}

/* A specular highlight: a soft white spot added to the light reaching the
 * camera, peak 0.15..0.6 of white, 0.5..1.5 patch pitch wide, somewhere
 * over the patches. Its own random stream, so the rest of the scene is
 * exactly the Positive scene of the same seed */
static void drawGlare(Lin &L, uint64_t seed, const Pose &pose, const Card &card)
{
	Rng r(seed ^ 0x9e3779b97f4a7c15ull);
	const double peak = r.uni(0.15, 0.6), size = r.uni(0.5, 1.5);
	const double u = r.uni(0.5, card.cols - 0.5), v = r.uni(0.5, card.rows - 0.5);
	const Point c = pose.toImg.map(u, v);
	const Point cu = pose.toImg.map(u + 1, v), cv = pose.toImg.map(u, v + 1);
	const double pitch = 0.5 * (std::hypot(cu.x - c.x, cu.y - c.y) + std::hypot(cv.x - c.x, cv.y - c.y));
	const double rad = size * pitch;
	const int x0 = std::max(0, static_cast<int>(c.x - 3 * rad)),
		  x1 = std::min(L.w - 1, static_cast<int>(c.x + 3 * rad));
	const int y0 = std::max(0, static_cast<int>(c.y - 3 * rad)),
		  y1 = std::min(L.h - 1, static_cast<int>(c.y + 3 * rad));
	for (int y = y0; y <= y1; y++)
		for (int x = x0; x <= x1; x++) {
			const double d2 =
				((x + 0.5 - c.x) * (x + 0.5 - c.x) + (y + 0.5 - c.y) * (y + 0.5 - c.y)) / (rad * rad);
			const float add = static_cast<float>(peak * std::exp(-d2));
			float *p = L.at(x, y);
			for (int k = 0; k < 3; k++)
				p[k] += add;
		}
}

static Lin g_lin; /* reused: 1920x1080 floats */

static bool makeScene(uint64_t seed, Kind kind, const Bucket &b, const ChartDef &chart, Scene *sc)
{
	Rng r(seed);
	int W = 1920, H = 1080;
	if (r.uni() < 0.15) {
		W = 1280;
		H = 720;
	}
	PixelFormat fmt = r.uni() < 0.5 ? PixelFormat::BGRA8 : PixelFormat::RGBA8;
	int pad = r.uni() < 0.5 ? 4 * r.irange(1, 16) : 0;
	g_lin.init(W, H);

	Card card = realCard(chart);
	randomCardLook(card, r);
	if (kind == NegRandomCard || kind == NegRampCard || kind == NegBigGrid) {
		if (kind == NegBigGrid) {
			card.cols = r.uni() < 0.5 ? 6 : 8;
			card.rows = card.cols == 6 ? 8 : 6;
		}
		card.patch.clear();
		for (int k = 0; k < card.cols * card.rows; k++)
			card.patch.push_back(r.uni() < 0.5 ? saturatedCol(r) : randCol(r, 0.01, 0.9));
		if (kind == NegRampCard) {
			/* first column: a neutral ramp light to dark, like the real card */
			for (int k = 0; k < card.rows; k++) {
				float v = static_cast<float>(decode(0.95 - 0.8 * k / (card.rows - 1)));
				card.patch[static_cast<size_t>(k)] = {v, v, v};
			}
		}
	} else if (kind == Open48) {
		/* the SpyderCHECKR 48 opened flat: ABCD | hinge | EFGH */
		Card right = realCard(*findChart("spyder24"));
		card = realCard(*findChart("spyder48_left"));
		randomCardLook(card, r);
		card.patch.insert(card.patch.end(), right.patch.begin(), right.patch.end());
		card.cols = 8;
		card.hingeAt = 4;
		card.hinge = r.uni(0.5, 2.0);
	} else if (kind == NegShuffled) {
		for (size_t k = card.patch.size() - 1; k > 0; k--)
			std::swap(card.patch[k], card.patch[static_cast<size_t>(r.irange(0, static_cast<int>(k)))]);
	}

	double area = std::exp(r.uni(std::log(b.areaMin), std::log(b.areaMax)));
	double roll = b.anyRoll ? r.uni(0, 2 * kPi) : r.irange(0, 3) * kPi / 2 + r.uni(-0.14, 0.14);
	Pose pose;
	bool drawChart = kind != NegNone;
	if (drawChart && !makePose(r, W, H, card, area, b.tiltMax, roll, kind == PartlyOutside ? 1 : 0, &pose))
		return false;
	double patchPx = drawChart ? std::sqrt(area * W * H / (card.cols * card.rows)) : r.uni(20, 120);
	sc->bg = b.busy ? r.irange(0, BgCount - 1) : r.irange(0, 2);
	drawBackground(g_lin, r, sc->bg, patchPx);
	sc->occluded = false;
	if (drawChart) {
		drawCard(g_lin, card, pose.toImg);
		if ((kind == Positive || kind == Glare) && r.uni() < b.occlude) {
			drawFinger(g_lin, r, pose, card);
			sc->occluded = true;
		}
		if (kind == Glare)
			drawGlare(g_lin, seed, pose, card);
	}
	Camera cam = randomCamera(r, b);
	sc->cam = cam;
	shoot(g_lin, cam, r, fmt, pad, &sc->frame);

	sc->hasTruth = kind == Positive || kind == Open48 || kind == Glare;
	sc->chartId = kind == Open48 ? "spyder48_left" : chart.id;
	sc->chartId2.clear();
	if (drawChart) {
		double g = card.gap / 2;
		const double c0 = 0, c1 = kind == Open48 ? 4 : card.cols;
		sc->truth = {pose.toImg.map(c0 + g, g), pose.toImg.map(c1 - g, g),
			     pose.toImg.map(c1 - g, card.rows - g), pose.toImg.map(c0 + g, card.rows - g)};
		if (kind == Open48) {
			const double d0 = card.cellX(4), d1 = card.cellX(7) + 1;
			sc->chartId2 = "spyder24";
			sc->truth2 = {pose.toImg.map(d0 + g, g), pose.toImg.map(d1 - g, g),
				      pose.toImg.map(d1 - g, card.rows - g), pose.toImg.map(d0 + g, card.rows - g)};
		}
		double a = 0;
		for (int k = 0; k < 4; k++)
			a += pose.patchQuad[k].x * pose.patchQuad[(k + 1) % 4].y -
			     pose.patchQuad[(k + 1) % 4].x * pose.patchQuad[k].y;
		sc->area = std::fabs(a) / 2 / (static_cast<double>(W) * H);
	}
	return true;
}

/* ------------------------------------------------------------ metrics */

static double diag(const Quad &q)
{
	return 0.5 * (std::hypot(q[0].x - q[2].x, q[0].y - q[2].y) + std::hypot(q[1].x - q[3].x, q[1].y - q[3].y));
}

struct Stats {
	int n = 0, found = 0, correct = 0, wrong = 0;
	double errSum = 0, errMax = 0, patchSum = 0, patchMax = 0;
	int patchBad = 0;
	std::vector<double> times;
	std::vector<std::string> reasons;
	double areaMin = 1, areaMax = 0; /* chart area / frame area, positives */
	std::vector<double> confTrue;    /* confidence of reads on the right quad */
	std::vector<double> confFalse;   /* confidence of reads on anything else */
};

static double percentile(std::vector<double> v, double p)
{
	if (v.empty())
		return 0;
	std::sort(v.begin(), v.end());
	return v[std::min(v.size() - 1, static_cast<size_t>(p * (v.size() - 1) + 0.5))];
}

static std::vector<double> g_allTimes1080;
static std::string g_dump;
static int g_dumped = 0;

static void runScene(Scene &sc, Stats &st, const char *label, uint64_t seed)
{
	ImageView v = sc.frame.view();
	auto t0 = std::chrono::steady_clock::now();
	/* run without the threshold so the confidence of every read is seen,
	 * then apply the default threshold here */
	DetectOptions opt;
	opt.minConfidence = 0.0;
#ifdef CHART_DETECT_DEBUG
	std::fprintf(stderr, "SCENE %s %llu stops=%.2f K=%.0f noise=%.1f blur=%.1f area=%.3f occl=%d bg=%s\n", label,
		     static_cast<unsigned long long>(seed), sc.cam.stops, sc.cam.kelvin, sc.cam.noise, sc.cam.blur,
		     sc.area, sc.occluded ? 1 : 0, bgName(sc.bg));
#endif
	DetectResult r = detectChart(v, opt);
	auto t1 = std::chrono::steady_clock::now();
	const bool read = r.found;
	r.found = read && r.confidence >= DetectOptions().minConfidence;
	if (!r.found && read)
		r.reason = "colour_mismatch";
	double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
	st.times.push_back(ms);
	if (sc.frame.w == 1920)
		g_allTimes1080.push_back(ms);
	st.n++;
	if (sc.hasTruth) {
		st.areaMin = std::min(st.areaMin, sc.area);
		st.areaMax = std::max(st.areaMax, sc.area);
	}
	bool bad = false;
	if (read && sc.hasTruth && !sc.chartId2.empty() && r.chartId == sc.chartId2) {
		sc.truth = sc.truth2;
		sc.chartId = sc.chartId2;
	}
	if (read) {
		bool right = false;
		if (sc.hasTruth && r.chartId == sc.chartId) {
			double d = diag(sc.truth), m = 0;
			for (int k = 0; k < 4; k++)
				m = std::max(m,
					     std::hypot(r.quad[k].x - sc.truth[k].x, r.quad[k].y - sc.truth[k].y) / d);
			right = m <= 0.05;
		}
		(right ? st.confTrue : st.confFalse).push_back(r.confidence);
	}
	if (r.found)
		st.found++;
	if (sc.hasTruth && !sc.chartId2.empty() && r.chartId == sc.chartId2) {
		sc.truth = sc.truth2;
		sc.chartId = sc.chartId2;
	}
	if (sc.hasTruth) {
		if (r.found) {
			double d = diag(sc.truth), m = 0, s = 0;
			for (int k = 0; k < 4; k++) {
				double e = std::hypot(r.quad[k].x - sc.truth[k].x, r.quad[k].y - sc.truth[k].y) / d;
				m = std::max(m, e);
				s += e / 4;
			}
			if (r.chartId != sc.chartId || m > 0.05) {
				st.wrong++;
				bad = true;
				std::printf("  WRONG %s seed=%llu chart=%s/%s cornerErr=%.3f conf=%.2f\n", label,
					    static_cast<unsigned long long>(seed), r.chartId.c_str(),
					    sc.chartId.c_str(), m, r.confidence);
			} else {
				st.correct++;
				st.errSum += s;
				st.errMax = std::max(st.errMax, m);
				const ChartDef *chart = findChart(sc.chartId);
				ReadResult a = readRegion(v, r.quad, *chart), b = readRegion(v, sc.truth, *chart);
				double pm = 0, ps = 0;
				int pn = 0;
				for (const auto &kv : b.measured) {
					auto it = a.measured.find(kv.first);
					if (it == a.measured.end()) {
						pm = 1;
						continue;
					}
					for (int c = 0; c < 3; c++) {
						double d2 = std::fabs(it->second[c] - kv.second[c]);
						pm = std::max(pm, d2);
						ps += d2;
						pn++;
					}
				}
				/* the occluding finger covers part of a patch: either
				 * quad reads a different mix there */
				if (!sc.occluded) {
					st.patchMax = std::max(st.patchMax, pm);
					st.patchSum += pn ? ps / pn : 0;
					if (pm > 0.03)
						st.patchBad++;
				}
			}
		} else {
			st.reasons.push_back(r.reason);
			bad = true;
		}
	} else if (!r.found) {
		st.reasons.push_back(r.reason);
	} else {
		st.wrong++;
		bad = true;
		std::printf("  FALSE POSITIVE %s seed=%llu chart=%s conf=%.2f err-bg=%s\n", label,
			    static_cast<unsigned long long>(seed), r.chartId.c_str(), r.confidence, bgName(sc.bg));
	}
	if (!g_dump.empty() && (g_dumped < 12 || (bad && g_dumped < 60))) {
		char name[256];
		std::snprintf(name, sizeof(name), "%s/%s_%llu%s.ppm", g_dump.c_str(), label,
			      static_cast<unsigned long long>(seed), bad ? "_FAIL" : "");
		writePpm(sc.frame, name);
		g_dumped++;
	}
}

static std::string table;

static void report(const char *name, const Stats &st, bool positive)
{
	char line[512];
	if (positive) {
		std::snprintf(line, sizeof(line),
			      "%-16s n=%4d detected=%5.1f%% wrong=%d cornerErr mean=%.2f%% max=%.2f%% "
			      "patchDiff mean=%.4f max=%.4f (>0.03: %d) time mean=%.1fms p95=%.1fms\n",
			      name, st.n, 100.0 * st.correct / std::max(1, st.n), st.wrong,
			      100.0 * st.errSum / std::max(1, st.correct), 100.0 * st.errMax,
			      st.patchSum / std::max(1, st.correct), st.patchMax, st.patchBad,
			      percentile(st.times, 0.5), percentile(st.times, 0.95));
	} else {
		std::snprintf(line, sizeof(line), "%-16s n=%4d found=%d (must be 0) time mean=%.1fms\n", name, st.n,
			      st.found, percentile(st.times, 0.5));
	}
	std::printf("%s", line);
	table += line;
	if (positive)
		std::printf("    chart area %.1f%%..%.1f%% of the frame\n", 100 * st.areaMin, 100 * st.areaMax);
	if (!st.confTrue.empty())
		std::printf("    confidence on the chart: min %.3f p5 %.3f p50 %.3f\n", percentile(st.confTrue, 0),
			    percentile(st.confTrue, 0.05), percentile(st.confTrue, 0.5));
	if (!st.confFalse.empty())
		std::printf("    confidence elsewhere: max %.3f p95 %.3f (n=%zu)\n", percentile(st.confFalse, 1.0),
			    percentile(st.confFalse, 0.95), st.confFalse.size());
	if (!st.reasons.empty()) {
		std::vector<std::pair<std::string, int>> cnt;
		for (const std::string &s : st.reasons) {
			auto it = std::find_if(cnt.begin(), cnt.end(), [&](auto &p) { return p.first == s; });
			if (it == cnt.end())
				cnt.push_back({s, 1});
			else
				it->second++;
		}
		std::printf(positive ? "    misses:" : "    reasons:");
		for (auto &p : cnt)
			std::printf(" %s=%d", p.first.c_str(), p.second);
		std::printf("\n");
	}
}

static Stats runBucket(const Bucket &b, Kind kind, int n, uint64_t base, const char *label)
{
	Stats st;
	const std::vector<ChartDef> &all = charts();
	for (int k = 0; k < n; k++) {
		uint64_t seed = base + static_cast<uint64_t>(k) * 7919u;
		Scene sc;
		const ChartDef &chart = all[static_cast<size_t>(k) % all.size()];
		if (!makeScene(seed, kind, b, chart, &sc))
			continue;
		runScene(sc, st, label, seed);
	}
	return st;
}

/* Highlights: the card must either not be found, or be found with every
 * patch it hands back (DetectResult::measured) within kGlareTol of the
 * same picture without the highlight, read with the same corners */
struct GlareStats {
	int n = 0, found = 0, spoiled = 0;
	double worst = 0;
	std::vector<std::string> reasons;
};

constexpr double kGlareTol = 0.03;

static GlareStats runGlare(int n, uint64_t base)
{
	GlareStats st;
	const std::vector<ChartDef> &all = charts();
	for (int k = 0; k < n; k++) {
		const uint64_t seed = base + static_cast<uint64_t>(k) * 7919u;
		const ChartDef &chart = all[static_cast<size_t>(k) % all.size()];
		Scene clean, shiny;
		if (!makeScene(seed, Positive, kModerate, chart, &clean) ||
		    !makeScene(seed, Glare, kModerate, chart, &shiny))
			continue;
		st.n++;
		const DetectResult r = detectChart(shiny.frame.view());
		if (!r.found) {
			st.reasons.push_back(r.reason);
			continue;
		}
		st.found++;
		const ChartDef *c = findChart(r.chartId);
		const SampleResult ref = samplePatches(clean.frame.view(), r.quad, *c);
		double worst = 0;
		for (const auto &kv : r.measured) {
			auto it = ref.patches.find(kv.first);
			if (it == ref.patches.end()) {
				worst = 1;
				continue;
			}
			for (int ch = 0; ch < 3; ch++)
				worst = std::max(worst, std::fabs(kv.second[static_cast<size_t>(ch)] -
								  it->second[static_cast<size_t>(ch)]));
		}
		st.worst = std::max(st.worst, worst);
		if (worst > kGlareTol) {
			st.spoiled++;
			std::printf("  GLARE seed=%llu found with a patch off by %.3f (conf %.2f, %zu patches kept)\n",
				    static_cast<unsigned long long>(seed), worst, r.confidence, r.measured.size());
		}
	}
	return st;
}

/* ------------------------------------------------------------ unit tests */

static void testTracker()
{
	DetectResult a;
	a.found = true;
	a.chartId = "spyder24";
	a.quad = Quad{Point{100, 100}, Point{300, 100}, Point{300, 400}, Point{100, 400}};
	DetectResult miss;
	miss.reason = "no_lattice";

	QuadTracker t(2, 0.02);
	CHECK(!t.hasQuad());
	CHECK(!t.steady());
	CHECK(t.misses() == 0);
	t.push(a);
	CHECK(t.hasQuad());
	CHECK(!t.steady());
	DetectResult b = a;
	b.quad[0].x += 3; /* 3 px of a 360 px diagonal: under 2% */
	t.push(b);
	CHECK(t.steady());
	CHECK(t.last().quad[0].x == 103);
	/* same card read in another orientation still counts as the same */
	DetectResult c = b;
	c.quad = orders(b.quad)[4];
	t.push(c);
	CHECK(t.steady());
	/* a big move restarts the streak */
	DetectResult d = a;
	for (Point &p : d.quad)
		p.x += 40;
	t.push(d);
	CHECK(!t.steady());
	CHECK(t.hasQuad());
	t.push(d);
	CHECK(t.steady());
	/* a miss breaks the streak but keeps the last quad */
	t.push(miss);
	CHECK(!t.steady());
	CHECK(t.misses() == 1);
	CHECK(t.hasQuad());
	CHECK(t.last().quad[0].x == d.quad[0].x);
	t.push(miss);
	CHECK(t.misses() == 2);
	t.push(d);
	CHECK(t.misses() == 0);
	CHECK(!t.steady());
	t.push(d);
	CHECK(t.steady());
	/* another chart page at the same place is not the same detection */
	DetectResult e = d;
	e.chartId = "spyder48_left";
	t.push(e);
	CHECK(!t.steady());
	t.reset();
	CHECK(!t.hasQuad());
	CHECK(!t.steady());
	CHECK(t.misses() == 0);

	QuadTracker one(1);
	one.push(a);
	CHECK(one.steady());
	QuadTracker three(3);
	three.push(a);
	three.push(a);
	CHECK(!three.steady());
	three.push(a);
	CHECK(three.steady());
}

static void testInputs()
{
	ImageView none;
	DetectResult r = detectChart(none);
	CHECK(!r.found);
	CHECK(r.reason == "invalid_image");
	std::vector<uint8_t> tiny(16 * 16 * 4, 128);
	ImageView t;
	t.data = tiny.data();
	t.width = 16;
	t.height = 16;
	t.stride = 64;
	r = detectChart(t);
	CHECK(!r.found);
	CHECK(!r.reason.empty());
	/* narrower than the downscale factor (1 x 4000: factor 6, so no
	 * working columns at all), and the transpose */
	std::vector<uint8_t> thin(4000 * 4, 128);
	ImageView th;
	th.data = thin.data();
	th.width = 1;
	th.height = 4000;
	th.stride = 4;
	r = detectChart(th);
	CHECK(!r.found && r.reason == "too_small");
	th.width = 4000;
	th.height = 1;
	th.stride = 4000 * 4;
	r = detectChart(th);
	CHECK(!r.found && r.reason == "too_small");
	/* a flat gray frame */
	std::vector<uint8_t> gray(640 * 360 * 4, 120);
	ImageView g;
	g.data = gray.data();
	g.width = 640;
	g.height = 360;
	g.stride = 640 * 4;
	r = detectChart(g);
	CHECK(!r.found);
	CHECK(r.reason == "no_candidates");
	DetectOptions o;
	o.chartIds = {"nonsense"};
	r = detectChart(g, o);
	CHECK(!r.found);
}

/* one clean frame: chartIds, hint, formats and determinism */
static void testOptions()
{
	Scene sc;
	CHECK(makeScene(424242, Positive, kClean, defaultChart(), &sc));
	ImageView v = sc.frame.view();
	DetectResult a = detectChart(v);
	CHECK(a.found);
	CHECK(a.chartId == "spyder24");
	CHECK(a.confidence >= 0.6 && a.confidence <= 1.0);
	DetectResult b = detectChart(v);
	CHECK(b.found && b.quad[0].x == a.quad[0].x && b.quad[2].y == a.quad[2].y);
	DetectOptions only48;
	only48.chartIds = {"spyder48_left"};
	DetectResult c = detectChart(v, only48);
	CHECK(!c.found);
	DetectOptions hinted;
	hinted.hint = &a.quad;
	hinted.chartIds = {"spyder24"};
	DetectResult d = detectChart(v, hinted);
	CHECK(d.found);
	CHECK(std::fabs(d.quad[0].x - a.quad[0].x) < 1e-6);
	/* the same picture as BGRA with padding gives the same answer */
	Frame f2;
	f2.w = sc.frame.w;
	f2.h = sc.frame.h;
	f2.stride = f2.w * 4 + 36;
	f2.fmt = sc.frame.fmt == PixelFormat::RGBA8 ? PixelFormat::BGRA8 : PixelFormat::RGBA8;
	f2.data.assign(static_cast<size_t>(f2.stride) * f2.h, 0);
	for (int y = 0; y < f2.h; y++)
		for (int x = 0; x < f2.w; x++) {
			const uint8_t *s = &sc.frame.data[static_cast<size_t>(y) * sc.frame.stride + x * 4];
			uint8_t *o = &f2.data[static_cast<size_t>(y) * f2.stride + x * 4];
			o[0] = s[2];
			o[1] = s[1];
			o[2] = s[0];
			o[3] = s[3];
		}
	DetectResult e = detectChart(f2.view());
	CHECK(e.found && std::fabs(e.quad[0].x - a.quad[0].x) < 1e-6);
	/* an odd-sized window into the frame (offset data, parent stride):
	 * the same card, corners shifted by the crop origin */
	{
		double x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
		for (const Point &p : a.quad) {
			x0 = std::min(x0, p.x);
			y0 = std::min(y0, p.y);
			x1 = std::max(x1, p.x);
			y1 = std::max(y1, p.y);
		}
		const int cx = std::max(0, static_cast<int>(x0) - 157), cy = std::max(0, static_cast<int>(y0) - 93);
		const int cw = std::min(sc.frame.w - cx, static_cast<int>(x1 - x0) + 2 * 157 + 1);
		const int ch = std::min(sc.frame.h - cy, static_cast<int>(y1 - y0) + 2 * 93 + 1);
		ImageView crop = v;
		crop.data = v.data + static_cast<size_t>(cy) * v.stride + static_cast<size_t>(cx) * 4;
		crop.width = cw;
		crop.height = ch;
		DetectResult cr = detectChart(crop);
		CHECK(cr.found);
		double err = 0;
		for (int k = 0; k < 4; k++)
			err = std::max(err,
				       std::hypot(cr.quad[k].x + cx - a.quad[k].x, cr.quad[k].y + cy - a.quad[k].y));
		CHECK(err < 3.0); /* a different downscale grid, so not bit-identical */
	}
	/* the hint alone: at a working size too small to see the grid the
	 * search fails, but the stored quad of the shot still reads; over a
	 * frame without the card it must not */
	{
		int exercised = 0;
		for (uint64_t seed = 900000; seed < 900000 + 40 && exercised < 3; seed++) {
			Scene s2;
			if (!makeScene(seed, Positive, kClean, defaultChart(), &s2))
				continue;
			DetectOptions tiny;
			tiny.maxSide = 160;
			if (detectChart(s2.frame.view(), tiny).found)
				continue;
			exercised++;
			tiny.hint = &s2.truth;
			DetectResult h = detectChart(s2.frame.view(), tiny);
			CHECK(h.found && h.chartId == "spyder24");
			CHECK(h.found && std::hypot(h.quad[0].x - s2.truth[0].x, h.quad[0].y - s2.truth[0].y) < 1e-6);
			Scene empty;
			CHECK(makeScene(seed, NegNone, kClean, defaultChart(), &empty));
			CHECK(!detectChart(empty.frame.view(), tiny).found);
		}
		CHECK(exercised > 0);
	}
	/* corners are ordered for readRegion: reading the found quad picks order 0 */
	ReadResult rr = readRegion(v, a.quad, defaultChart());
	CHECK(rr.ok && rr.order == 0);
}

/* --scene BUCKET SEED CHART [KIND]: one scene (default positive), with
 * per-patch detail */
static int explainScene(const char *bucket, unsigned long long seed, const char *chartId, Kind kind)
{
	const Bucket &b = !std::strcmp(bucket, "clean") ? kClean : !std::strcmp(bucket, "hard") ? kHard : kModerate;
	const ChartDef *chart = findChart(chartId);
	if (!chart)
		return 2;
	Scene sc;
	if (!makeScene(seed, kind, b, *chart, &sc))
		return 2;
	ImageView v = sc.frame.view();
	DetectOptions o;
	o.minConfidence = 0;
	DetectResult r = detectChart(v, o);
	std::printf("found=%d reason=%s chart=%s conf=%.3f order=%d\n", r.found, r.reason.c_str(), r.chartId.c_str(),
		    r.confidence, r.order);
	for (int k = 0; k < 4; k++)
		std::printf("  corner %d: found (%.1f, %.1f) truth (%.1f, %.1f)\n", k, r.quad[k].x, r.quad[k].y,
			    sc.truth[k].x, sc.truth[k].y);
	ReadResult t = readRegion(v, sc.truth, *chart);
	Model m = fit(t.measured, FitMode::Full);
	Evaluation ev = evaluate(t.measured, m);
	std::printf("truth quad: readRegion order %d score %.2f, full-fit mean %.2f\n", t.order, t.score,
		    ev.deAfterMean);
	for (const EvalRow &row : ev.rows)
		std::printf("  %s %-22s meas %.3f %.3f %.3f  dE %.2f\n", row.id.c_str(), row.name.c_str(),
			    row.measured[0], row.measured[1], row.measured[2], row.deAfter);
	if (!g_dump.empty())
		writePpm(sc.frame, g_dump + "/scene.ppm");
	return 0;
}

int main(int argc, char **argv)
{
	bool quick = false;
	for (int k = 1; k + 1 < argc; k++)
		if (!std::strcmp(argv[k], "--dump"))
			g_dump = argv[k + 1];
	for (int k = 1; k < argc; k++) {
		if (!std::strcmp(argv[k], "--scene") && k + 3 < argc)
			return explainScene(argv[k + 1], std::strtoull(argv[k + 2], nullptr, 10), argv[k + 3],
					    k + 4 < argc ? static_cast<Kind>(std::atoi(argv[k + 4])) : Positive);
		if (!std::strcmp(argv[k], "--quick"))
			quick = true;
		else if (!std::strcmp(argv[k], "--dump") && k + 1 < argc)
			g_dump = argv[++k];
	}
	testTracker();
	testInputs();
	testOptions();

	const int scale = quick ? 1 : 4;
	Stats clean = runBucket(kClean, Positive, 40 * scale, 1000, "clean");
	Stats moderate = runBucket(kModerate, Positive, 50 * scale, 2000000, "moderate");
	Stats hard = runBucket(kHard, Positive, 60 * scale, 3000000, "hard");
	Stats outside = runBucket(kModerate, PartlyOutside, 15 * scale, 4000000, "partly_outside");
	Stats open48 = runBucket(kModerate, Open48, 15 * scale, 10000000, "spyder48_open");
	Stats negNone = runBucket(kHard, NegNone, 20 * scale, 5000000, "neg_none");
	Stats negRand = runBucket(kModerate, NegRandomCard, 15 * scale, 6000000, "neg_random_card");
	Stats negRamp = runBucket(kModerate, NegRampCard, 15 * scale, 7000000, "neg_ramp_card");
	Stats negShuf = runBucket(kModerate, NegShuffled, 15 * scale, 8000000, "neg_shuffled");
	Stats negBig = runBucket(kModerate, NegBigGrid, 10 * scale, 9000000, "neg_6x8_grid");
	GlareStats glare = runGlare(30 * scale, 11000000);

	std::printf("\n");
	report("clean", clean, true);
	report("moderate", moderate, true);
	report("hard", hard, true);
	report("spyder48_open", open48, true);
	report("partly_outside", outside, false);
	report("neg_none", negNone, false);
	report("neg_random_card", negRand, false);
	report("neg_ramp_card", negRamp, false);
	report("neg_shuffled", negShuf, false);
	report("neg_6x8_grid", negBig, false);
	{
		char line[256];
		std::snprintf(line, sizeof(line),
			      "%-16s n=%4d found=%d, of those with a patch off by more than %.2f: %d (must be 0), "
			      "worst %.3f\n",
			      "glare", glare.n, glare.found, kGlareTol, glare.spoiled, glare.worst);
		std::printf("%s", line);
		table += line;
		std::vector<std::pair<std::string, int>> cnt;
		for (const std::string &s : glare.reasons) {
			auto it = std::find_if(cnt.begin(), cnt.end(), [&](auto &p) { return p.first == s; });
			if (it == cnt.end())
				cnt.push_back({s, 1});
			else
				it->second++;
		}
		std::printf("    not found:");
		for (auto &p : cnt)
			std::printf(" %s=%d", p.first.c_str(), p.second);
		std::printf("\n");
	}
	std::printf(
		"1080p detect time: mean %.1f ms, p50 %.1f, p95 %.1f, max %.1f (n=%zu)\n",
		[&] {
			double s = 0;
			for (double t : g_allTimes1080)
				s += t;
			return g_allTimes1080.empty() ? 0.0 : s / g_allTimes1080.size();
		}(),
		percentile(g_allTimes1080, 0.5), percentile(g_allTimes1080, 0.95), percentile(g_allTimes1080, 1.0),
		g_allTimes1080.size());

	auto rate = [](const Stats &s) {
		return static_cast<double>(s.correct) / std::max(1, s.n);
	};
	CHECK(rate(clean) >= 0.98);
	CHECK(rate(moderate) >= 0.98);
	CHECK(rate(hard) >= 0.85);
	CHECK(clean.wrong == 0 && moderate.wrong == 0 && hard.wrong == 0 && open48.wrong == 0);
	CHECK(rate(open48) >= 0.95);
	CHECK(outside.found == 0);
	CHECK(negNone.found + negRand.found + negRamp.found + negShuf.found + negBig.found == 0);
	CHECK(clean.errSum / std::max(1, clean.correct) < 0.015);
	CHECK(moderate.errSum / std::max(1, moderate.correct) < 0.015);
	CHECK(hard.errSum / std::max(1, hard.correct) < 0.015);
	CHECK(clean.patchBad == 0);
	CHECK(glare.n > 0 && glare.spoiled == 0);

	if (failures)
		std::fprintf(stderr, "%d of %d check(s) failed\n", failures, checks);
	else
		std::printf("all %d checks passed\n", checks);
	return failures ? 1 : 0;
}
