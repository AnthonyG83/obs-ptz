/* Automatic colour chart detection (Phase 2)
 *
 * SPDX-License-Identifier: GPLv2
 *
 * See chart-detect.hpp for the pipeline. Implementation notes:
 *  - One downscaled RGB buffer (about maxSide on the long side) plus a few
 *    buffers of the same (small) size: gradient and labels. Nothing scales
 *    with the full-resolution frame; the colour reads and the edge
 *    refinement sample the caller's full-resolution image directly.
 *  - Patches are found as "flat" connected regions (gradient below a
 *    threshold), tried at three thresholds derived from the image's noise
 *    floor. A flat region is kept when its second moments are those of a
 *    filled convex quadrilateral (area = 12 sqrt(det(cov)) holds for every
 *    affine image of a square) with moderate elongation.
 *  - Lattices grow from a seed (blobs with the most look-alike neighbours
 *    first) and two neighbours: each round refits a lattice -> image map
 *    (affine, then a homography once three rows and columns are known) and
 *    looks for a patch near every predicted neighbouring cell centre. Then
 *    off-plane blobs are pruned and the indices re-based to the card's axes.
 *  - Windows of the chart's cols x rows cells are ranked over all lattices
 *    (most patches, fewest lattice blobs just outside: a card has a plain
 *    border, a checkerboard does not). A window is only read when patches
 *    sit on at least three of its four outer lines, so it cannot hang off a
 *    partly visible card into the background.
 *  - The colour test samples like readRegion() (samplePatches over the
 *    orientations that line up with the window) but judges with
 *    colourCheck(): a "full" fit without clipped patches and with one
 *    covered gray and the two worst patches left out, plus lightness
 *    checks. readRegion()'s score depends on the camera's own exposure and
 *    white balance (it would reject a correct but warm or dark picture) and
 *    can pick a wrong orientation when patches are clipped or covered.
 *  - A shiny card passes the colour test: a "full" fit bends to a soft
 *    highlight over a few patches. So the found card's patches are also
 *    checked for unevenness (unreadablePatches): a group of touching
 *    patches that ramp is a highlight and the card is not found ("shine");
 *    single uneven patches (a finger's edge) are left out of `measured`.
 *  - Everything is bounded: lattice size, lattices, windows and colour
 *    reads per frame, so a busy frame costs about as much as a clean one.
 */
#include "chart-detect.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#ifdef CHART_DETECT_DEBUG
#include <cstdio>
#endif
#include <cstdlib>
#include <limits>
#include <map>

namespace ptzcolor {

namespace {

/* ------------------------------------------------------------ tuning */

constexpr int kMinNodes = 10;            /* patches a window needs before it is read */
constexpr double kNeighbourMin = 0.70;   /* neighbour distance, x sqrt(blob area) */
constexpr double kNeighbourMax = 2.60;   /* neighbour distance, x sqrt(blob area) */
constexpr double kGrowTolerance = 0.30;  /* prediction tolerance, x local pitch */
constexpr int kIndexBound = 12;          /* |i|,|j| limit while growing */
constexpr int kMaxLattices = 8;          /* largest lattices whose windows are read */
constexpr int kMaxWindowsPerLattice = 6; /* best-covered windows read per lattice */
/* Colour confidence from the mean error of the coloured patches after the
 * fit (see colourCheck). On the synthetic corpus correct reads stay below
 * 10 (hard bucket: heavy clipping, finger, 2800 K) and the closest false
 * grid (random colours with a neutral ramp column) is above 14; with
 * minConfidence 0.6 the cut is near 10.5 */
constexpr double kColourGood = 3.0;    /* error giving full colour confidence */
constexpr double kColourBad = 22.0;    /* error giving none */
constexpr double kMinSpread = 6.0;     /* L* standard deviation of the read patches (real reads: > 10) */
constexpr double kMinCorr = 0.6;       /* measured vs reference L* (real reads: > 0.9) */
constexpr size_t kMinUnclipped = 10;   /* patches left after clipping to judge colour */
constexpr int kMaxReads = 40;          /* colour reads per frame (time budget) */
constexpr double kCertain = 0.90;      /* confidence that ends the search early (false grids: < 0.4) */
constexpr int kMaxNodes = 64;          /* lattice growth stops here (a card has at most 48) */
constexpr double kHintOnly = 0.8;      /* confidence a read of the hint quad alone needs */
constexpr double kFallbackHalf = 0.42; /* patch half size (x pitch) when edges are unclear */

/* ------------------------------------------------------------ small maths */

struct Proj {
	/* lattice (u,v) -> working image (x,y), row-major 3x3 */
	double m[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
	Point map(double u, double v) const
	{
		double w = m[6] * u + m[7] * v + m[8];
		if (std::fabs(w) < 1e-12)
			w = 1e-12;
		return {(m[0] * u + m[1] * v + m[2]) / w, (m[3] * u + m[4] * v + m[5]) / w};
	}
};

struct LatPt {
	double u, v, x, y;
};

template<int N> bool solve(double (&a)[N][N], double (&b)[N])
{
	for (int c = 0; c < N; c++) {
		int p = c;
		for (int r = c + 1; r < N; r++)
			if (std::fabs(a[r][c]) > std::fabs(a[p][c]))
				p = r;
		if (std::fabs(a[p][c]) < 1e-12)
			return false;
		if (p != c) {
			for (int k = 0; k < N; k++)
				std::swap(a[c][k], a[p][k]);
			std::swap(b[c], b[p]);
		}
		for (int r = c + 1; r < N; r++) {
			double f = a[r][c] / a[c][c];
			if (f == 0.0)
				continue;
			for (int k = c; k < N; k++)
				a[r][k] -= f * a[c][k];
			b[r] -= f * b[c];
		}
	}
	for (int r = N - 1; r >= 0; r--) {
		double s = b[r];
		for (int k = r + 1; k < N; k++)
			s -= a[r][k] * b[k];
		b[r] = s / a[r][r];
	}
	return true;
}

struct Norm {
	double mx = 0, my = 0, s = 1;
};

Norm normOf(const LatPt *p, size_t n, bool image)
{
	Norm t;
	for (size_t k = 0; k < n; k++) {
		t.mx += image ? p[k].x : p[k].u;
		t.my += image ? p[k].y : p[k].v;
	}
	t.mx /= static_cast<double>(n);
	t.my /= static_cast<double>(n);
	double d = 0;
	for (size_t k = 0; k < n; k++) {
		double dx = (image ? p[k].x : p[k].u) - t.mx, dy = (image ? p[k].y : p[k].v) - t.my;
		d += std::sqrt(dx * dx + dy * dy);
	}
	d /= static_cast<double>(n);
	t.s = d > 1e-9 ? std::sqrt(2.0) / d : 1.0;
	return t;
}

/* Least-squares lattice -> image map. projective = false fits an affine map
 * (needs 3 non-collinear points), true a homography with h33 = 1 on
 * normalised coordinates (needs 4+; 6+ recommended) */
bool fitProj(const LatPt *p, size_t n, bool projective, Proj *out)
{
	if (n < 3 || (projective && n < 4))
		return false;
	Norm a = normOf(p, n, false), b = normOf(p, n, true);
	double hn[9] = {0, 0, 0, 0, 0, 0, 0, 0, 1};
	if (projective) {
		double A[8][8] = {}, B[8] = {};
		for (size_t k = 0; k < n; k++) {
			double u = (p[k].u - a.mx) * a.s, v = (p[k].v - a.my) * a.s;
			double x = (p[k].x - b.mx) * b.s, y = (p[k].y - b.my) * b.s;
			const double r1[8] = {u, v, 1, 0, 0, 0, -u * x, -v * x};
			const double r2[8] = {0, 0, 0, u, v, 1, -u * y, -v * y};
			for (int i = 0; i < 8; i++) {
				for (int j = 0; j < 8; j++)
					A[i][j] += r1[i] * r1[j] + r2[i] * r2[j];
				B[i] += r1[i] * x + r2[i] * y;
			}
		}
		if (!solve<8>(A, B))
			return false;
		for (int i = 0; i < 8; i++)
			hn[i] = B[i];
	} else {
		double A[3][3] = {}, Bx[3] = {}, By[3] = {};
		for (size_t k = 0; k < n; k++) {
			double u = (p[k].u - a.mx) * a.s, v = (p[k].v - a.my) * a.s;
			double x = (p[k].x - b.mx) * b.s, y = (p[k].y - b.my) * b.s;
			const double r[3] = {u, v, 1};
			for (int i = 0; i < 3; i++) {
				for (int j = 0; j < 3; j++)
					A[i][j] += r[i] * r[j];
				Bx[i] += r[i] * x;
				By[i] += r[i] * y;
			}
		}
		double A2[3][3];
		std::memcpy(A2, A, sizeof(A));
		if (!solve<3>(A, Bx) || !solve<3>(A2, By))
			return false;
		hn[0] = Bx[0];
		hn[1] = Bx[1];
		hn[2] = Bx[2];
		hn[3] = By[0];
		hn[4] = By[1];
		hn[5] = By[2];
	}
	/* H = Tb^-1 * Hn * Ta */
	const double ta[9] = {a.s, 0, -a.s * a.mx, 0, a.s, -a.s * a.my, 0, 0, 1};
	const double tbi[9] = {1 / b.s, 0, b.mx, 0, 1 / b.s, b.my, 0, 0, 1};
	double t1[9];
	for (int r = 0; r < 3; r++)
		for (int c = 0; c < 3; c++) {
			double s = 0;
			for (int k = 0; k < 3; k++)
				s += hn[r * 3 + k] * ta[k * 3 + c];
			t1[r * 3 + c] = s;
		}
	for (int r = 0; r < 3; r++)
		for (int c = 0; c < 3; c++) {
			double s = 0;
			for (int k = 0; k < 3; k++)
				s += tbi[r * 3 + k] * t1[k * 3 + c];
			out->m[r * 3 + c] = s;
		}
	for (double v : out->m)
		if (!std::isfinite(v))
			return false;
	return true;
}

double dist(const Point &a, const Point &b)
{
	return std::hypot(a.x - b.x, a.y - b.y);
}

/* pitch of the lattice around (u,v): the shorter cell side */
double pitchAt(const Proj &h, double u, double v)
{
	double pu = dist(h.map(u - 0.5, v), h.map(u + 0.5, v));
	double pv = dist(h.map(u, v - 0.5), h.map(u, v + 0.5));
	return std::min(pu, pv);
}

/* ------------------------------------------------------------ working image */

struct Work {
	int w = 0, h = 0, f = 1;
	std::vector<uint8_t> rgb; /* w*h*3 */
	std::vector<uint8_t> grad;
	std::vector<int32_t> label;
};

void downscale(const ImageView &img, int f, Work *wk)
{
	wk->f = f;
	wk->w = img.width / f;
	wk->h = img.height / f;
	if (wk->w <= 0 || wk->h <= 0) {
		wk->w = wk->h = 0;
		wk->rgb.clear();
		return;
	}
	const size_t n = static_cast<size_t>(wk->w) * static_cast<size_t>(wk->h);
	wk->rgb.assign(n * 3, 0);
	const int ri = img.format == PixelFormat::BGRA8 ? 2 : 0;
	const int bi = img.format == PixelFormat::BGRA8 ? 0 : 2;
	const uint32_t area = static_cast<uint32_t>(f * f);
	std::vector<uint32_t> acc(static_cast<size_t>(wk->w) * 3);
	for (int y = 0; y < wk->h; y++) {
		std::fill(acc.begin(), acc.end(), 0u);
		for (int dy = 0; dy < f; dy++) {
			const uint8_t *row =
				img.data + static_cast<size_t>(y * f + dy) * static_cast<size_t>(img.stride);
			for (int x = 0; x < wk->w; x++) {
				const uint8_t *px = row + static_cast<size_t>(x * f) * 4;
				uint32_t r = 0, g = 0, b = 0;
				for (int dx = 0; dx < f; dx++, px += 4) {
					r += px[ri];
					g += px[1];
					b += px[bi];
				}
				uint32_t *a = &acc[static_cast<size_t>(x) * 3];
				a[0] += r;
				a[1] += g;
				a[2] += b;
			}
		}
		uint8_t *out = &wk->rgb[static_cast<size_t>(y) * static_cast<size_t>(wk->w) * 3];
		for (size_t k = 0; k < static_cast<size_t>(wk->w) * 3; k++)
			out[k] = static_cast<uint8_t>((acc[k] + area / 2) / area);
	}
}

/* max over channels and both axes of the central difference; 255 on the
 * one-pixel border so nothing touching it counts as flat */
void gradient(Work *wk)
{
	const int w = wk->w, h = wk->h;
	wk->grad.assign(static_cast<size_t>(w) * static_cast<size_t>(h), 255);
	const size_t rs = static_cast<size_t>(w) * 3;
	for (int y = 1; y < h - 1; y++) {
		const uint8_t *c = &wk->rgb[static_cast<size_t>(y) * rs];
		uint8_t *g = &wk->grad[static_cast<size_t>(y) * static_cast<size_t>(w)];
		for (int x = 1; x < w - 1; x++) {
			const uint8_t *p = c + static_cast<size_t>(x) * 3;
			int m = 0;
			for (int k = 0; k < 3; k++) {
				int dx = std::abs(static_cast<int>(p[3 + k]) - static_cast<int>(p[k - 3]));
				int dy = std::abs(static_cast<int>(p[rs + static_cast<size_t>(k)]) -
						  static_cast<int>(*(p - rs + k)));
				m = std::max(m, std::max(dx, dy));
			}
			g[x] = static_cast<uint8_t>(std::min(m, 255));
		}
	}
}

/* Noise floor: a low percentile of the gradient (flat areas are common in
 * any frame that holds a chart) */
int noiseFloor(const Work &wk)
{
	uint32_t hist[256] = {};
	for (uint8_t g : wk.grad)
		hist[g]++;
	const size_t target = wk.grad.size() / 5;
	size_t s = 0;
	for (int v = 0; v < 256; v++) {
		s += hist[v];
		if (s >= target)
			return v;
	}
	return 255;
}

/* ------------------------------------------------------------ blobs */

struct Blob {
	double x = 0, y = 0; /* working px */
	double area = 0;
	double root = 0; /* sqrt(area) */
};

struct Acc {
	double n = 0, sx = 0, sy = 0, sxx = 0, syy = 0, sxy = 0;
	double c[3] = {0, 0, 0}, cc[3] = {0, 0, 0};
	int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
};

int32_t findRoot(std::vector<int32_t> &parent, int32_t a)
{
	while (parent[static_cast<size_t>(a)] != a) {
		parent[static_cast<size_t>(a)] = parent[static_cast<size_t>(parent[static_cast<size_t>(a)])];
		a = parent[static_cast<size_t>(a)];
	}
	return a;
}

void findBlobs(Work *wk, int threshold, double min_area, double max_area, std::vector<Blob> *out)
{
	const int w = wk->w, h = wk->h;
	const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
	wk->label.assign(n, -1);
	std::vector<int32_t> parent;
	parent.reserve(4096);
	const uint8_t thr = static_cast<uint8_t>(std::clamp(threshold, 1, 255));
	for (int y = 0; y < h; y++) {
		const uint8_t *g = &wk->grad[static_cast<size_t>(y) * static_cast<size_t>(w)];
		int32_t *l = &wk->label[static_cast<size_t>(y) * static_cast<size_t>(w)];
		const int32_t *up = y > 0 ? l - w : nullptr;
		for (int x = 0; x < w; x++) {
			if (g[x] >= thr)
				continue;
			int32_t a = x > 0 ? l[x - 1] : -1;
			int32_t b = up ? up[x] : -1;
			if (a < 0 && b < 0) {
				l[x] = static_cast<int32_t>(parent.size());
				parent.push_back(l[x]);
			} else if (a >= 0 && b >= 0) {
				int32_t ra = findRoot(parent, a), rb = findRoot(parent, b);
				if (ra != rb)
					parent[static_cast<size_t>(std::max(ra, rb))] = std::min(ra, rb);
				l[x] = std::min(ra, rb);
			} else {
				l[x] = a >= 0 ? a : b;
			}
		}
	}
	/* compact roots */
	std::vector<int32_t> idx(parent.size(), -1);
	int32_t count = 0;
	for (size_t k = 0; k < parent.size(); k++) {
		int32_t r = findRoot(parent, static_cast<int32_t>(k));
		if (idx[static_cast<size_t>(r)] < 0)
			idx[static_cast<size_t>(r)] = count++;
		idx[k] = idx[static_cast<size_t>(r)];
	}
	std::vector<Acc> acc(static_cast<size_t>(count));
	for (Acc &a : acc) {
		a.x0 = w;
		a.y0 = h;
		a.x1 = -1;
		a.y1 = -1;
	}
	for (int y = 0; y < h; y++) {
		const int32_t *l = &wk->label[static_cast<size_t>(y) * static_cast<size_t>(w)];
		const uint8_t *c = &wk->rgb[static_cast<size_t>(y) * static_cast<size_t>(w) * 3];
		for (int x = 0; x < w; x++) {
			if (l[x] < 0)
				continue;
			Acc &a = acc[static_cast<size_t>(idx[static_cast<size_t>(l[x])])];
			const double fx = x, fy = y;
			a.n += 1;
			a.sx += fx;
			a.sy += fy;
			a.sxx += fx * fx;
			a.syy += fy * fy;
			a.sxy += fx * fy;
			for (int k = 0; k < 3; k++) {
				const double v = c[static_cast<size_t>(x) * 3 + static_cast<size_t>(k)];
				a.c[k] += v;
				a.cc[k] += v * v;
			}
			a.x0 = std::min(a.x0, x);
			a.x1 = std::max(a.x1, x);
			a.y0 = std::min(a.y0, y);
			a.y1 = std::max(a.y1, y);
		}
	}
	for (const Acc &a : acc) {
		if (a.n < min_area || a.n > max_area)
			continue;
		if (a.x0 <= 1 || a.y0 <= 1 || a.x1 >= w - 2 || a.y1 >= h - 2)
			continue;
		const double mx = a.sx / a.n, my = a.sy / a.n;
		const double cxx = a.sxx / a.n - mx * mx + 1.0 / 12.0;
		const double cyy = a.syy / a.n - my * my + 1.0 / 12.0;
		const double cxy = a.sxy / a.n - mx * my;
		const double det = cxx * cyy - cxy * cxy;
		if (det <= 0)
			continue;
		/* filled convex quadrilateral: n = 12 sqrt(det) (1.047 for an ellipse) */
		const double rect = a.n / (12.0 * std::sqrt(det));
		if (rect < 0.82 || rect > 1.12)
			continue;
		const double tr = cxx + cyy;
		const double disc = std::sqrt(std::max(0.0, (cxx - cyy) * (cxx - cyy) / 4 + cxy * cxy));
		const double l1 = tr / 2 + disc, l2 = tr / 2 - disc;
		if (l2 <= 0 || l1 / l2 > 2.2 * 2.2)
			continue;
		/* a patch is one colour: reject slow ramps that stay "flat" */
		double sd = 0;
		for (int k = 0; k < 3; k++)
			sd = std::max(sd, a.cc[k] / a.n - (a.c[k] / a.n) * (a.c[k] / a.n));
		const double rootn = std::sqrt(a.n);
		if (std::sqrt(std::max(0.0, sd)) > 6.0 + threshold * 0.9)
			continue;
		Blob b;
		b.x = mx;
		b.y = my;
		b.area = a.n;
		b.root = rootn;
		out->push_back(b);
	}
}

/* Blobs from several thresholds describe the same patch: keep the largest
 * (least eroded) of each group. Kept blobs go into a coarse bucket grid so
 * a busy frame (a few thousand blobs) stays linear */
void dedupe(std::vector<Blob> *blobs, int w, int h)
{
	std::sort(blobs->begin(), blobs->end(), [](const Blob &a, const Blob &b) { return a.area > b.area; });
	std::vector<Blob> keep;
	keep.reserve(blobs->size());
	constexpr int kCell = 16;
	const int nx = std::max(1, (w + kCell - 1) / kCell), ny = std::max(1, (h + kCell - 1) / kCell);
	std::vector<std::vector<int>> cells(static_cast<size_t>(nx) * static_cast<size_t>(ny));
	auto cellOf = [&](double x, double y) {
		const int cx = std::clamp(static_cast<int>(x) / kCell, 0, nx - 1);
		const int cy = std::clamp(static_cast<int>(y) / kCell, 0, ny - 1);
		return static_cast<size_t>(cy) * static_cast<size_t>(nx) + static_cast<size_t>(cx);
	};
	for (const Blob &b : *blobs) {
		/* the first kept blob is the largest, so this radius covers all */
		const double r = keep.empty() ? 0.0 : 0.35 * keep.front().root;
		const int x0 = std::max(0, static_cast<int>((b.x - r) / kCell));
		const int x1 = std::min(nx - 1, static_cast<int>((b.x + r) / kCell));
		const int y0 = std::max(0, static_cast<int>((b.y - r) / kCell));
		const int y1 = std::min(ny - 1, static_cast<int>((b.y + r) / kCell));
		bool dup = false;
		for (int cy = y0; cy <= y1 && !dup; cy++)
			for (int cx = x0; cx <= x1 && !dup; cx++)
				for (int k :
				     cells[static_cast<size_t>(cy) * static_cast<size_t>(nx) + static_cast<size_t>(cx)]) {
					const Blob &q = keep[static_cast<size_t>(k)];
					if (std::fabs(q.x - b.x) < 0.35 * q.root &&
					    std::fabs(q.y - b.y) < 0.35 * q.root) {
						dup = true;
						break;
					}
				}
		if (dup)
			continue;
		cells[cellOf(b.x, b.y)].push_back(static_cast<int>(keep.size()));
		keep.push_back(b);
	}
	blobs->swap(keep);
}

/* Uniform bucket grid for neighbour queries */
struct BlobGrid {
	int cw = 16, nx = 1, ny = 1;
	std::vector<std::vector<int>> cells;
	void build(const std::vector<Blob> &blobs, int w, int h)
	{
		nx = std::max(1, (w + cw - 1) / cw);
		ny = std::max(1, (h + cw - 1) / cw);
		cells.assign(static_cast<size_t>(nx) * static_cast<size_t>(ny), {});
		for (size_t k = 0; k < blobs.size(); k++) {
			int cx = std::clamp(static_cast<int>(blobs[k].x) / cw, 0, nx - 1);
			int cy = std::clamp(static_cast<int>(blobs[k].y) / cw, 0, ny - 1);
			cells[static_cast<size_t>(cy) * static_cast<size_t>(nx) + static_cast<size_t>(cx)].push_back(
				static_cast<int>(k));
		}
	}
	template<typename F> void query(double x, double y, double r, F &&fn) const
	{
		int x0 = std::max(0, static_cast<int>((x - r) / cw)),
		    x1 = std::min(nx - 1, static_cast<int>((x + r) / cw));
		int y0 = std::max(0, static_cast<int>((y - r) / cw)),
		    y1 = std::min(ny - 1, static_cast<int>((y + r) / cw));
		for (int cy = y0; cy <= y1; cy++)
			for (int cx = x0; cx <= x1; cx++)
				for (int k :
				     cells[static_cast<size_t>(cy) * static_cast<size_t>(nx) + static_cast<size_t>(cx)])
					fn(k);
	}
};

/* ------------------------------------------------------------ lattice */

struct Node {
	int i, j, b;
};

struct Lattice {
	std::vector<Node> nodes;
	int ni = 0, nj = 0;  /* index ranges after normalising to 0.. */
	double nearHint = 0; /* distance of its centre to the hint (working px) */
};

constexpr int kSide = 2 * kIndexBound + 1;

class Grower {
public:
	Grower(const std::vector<Blob> &blobs, const BlobGrid &grid, int w, int h)
		: blobs_(blobs),
		  grid_(grid),
		  w_(w),
		  h_(h),
		  stamp_(blobs.size(), 0)
	{
	}

	/* nodes of the lattice spanned by seed + (1,0)=a + (0,1)=b */
	std::vector<Node> grow(int seed, int a, int b)
	{
		stampId_++;
		occ_.fill(-1);
		std::vector<Node> nodes;
		auto add = [&](int i, int j, int k) {
			nodes.push_back({i, j, k});
			occ_[static_cast<size_t>((j + kIndexBound) * kSide + (i + kIndexBound))] = k;
			stamp_[static_cast<size_t>(k)] = stampId_;
		};
		add(0, 0, seed);
		add(1, 0, a);
		add(0, 1, b);
		Proj model;
		std::vector<LatPt> pts;
		static const int dirs[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
		for (int round = 0; round < 24; round++) {
			if (!fit(nodes, &pts, &model))
				break;
			size_t before = nodes.size();
			/* no card has more cells: stop growing a wall of tiles */
			if (before >= static_cast<size_t>(kMaxNodes))
				break;
			for (size_t n = 0; n < before; n++) {
				for (const auto &d : dirs) {
					int i = nodes[n].i + d[0], j = nodes[n].j + d[1];
					if (std::abs(i) > kIndexBound || std::abs(j) > kIndexBound)
						continue;
					if (occ_[static_cast<size_t>((j + kIndexBound) * kSide + (i + kIndexBound))] >=
					    0)
						continue;
					Point p = model.map(i, j);
					if (!std::isfinite(p.x) || !std::isfinite(p.y) || p.x < 0 || p.y < 0 ||
					    p.x >= w_ || p.y >= h_)
						continue;
					double pitch = pitchAt(model, i, j);
					if (!(pitch > 2.0))
						continue;
					/* tighter once a homography describes the card */
					double tol = std::max(1.5, (nodes.size() >= 8 ? 0.22 : kGrowTolerance) * pitch);
					const Blob &ref = blobs_[static_cast<size_t>(nodes[n].b)];
					int best = -1;
					double bd = tol;
					grid_.query(p.x, p.y, tol, [&](int k) {
						if (stamp_[static_cast<size_t>(k)] == stampId_)
							return;
						const Blob &c = blobs_[static_cast<size_t>(k)];
						double r = c.area / ref.area;
						if (r < 0.45 || r > 2.2)
							return;
						double dd = std::hypot(c.x - p.x, c.y - p.y);
						if (dd < bd) {
							bd = dd;
							best = k;
						}
					});
					if (best >= 0)
						add(i, j, best);
				}
			}
			if (nodes.size() == before)
				break;
		}
		prune(&nodes, &pts, &model);
		reduceBasis(&nodes);
		return nodes;
	}

	/* The seed's two neighbours may be one axis step and one diagonal step:
	 * both span the same lattice, but the card is then a slanted band of
	 * indices. In its own axes a card is a filled rectangle, so re-index
	 * with the small unimodular transform that gives the smallest index
	 * bounding box. (Reducing by image lengths fails: under strong
	 * perspective and roll a diagonal can be the shortest step.) */
	static void reduceBasis(std::vector<Node> *nodes)
	{
		if (nodes->size() < 3)
			return;
		auto boxArea = [&](int a, int b, int c, int d) {
			int i0 = 1 << 20, i1 = -(1 << 20), j0 = i0, j1 = i1;
			for (const Node &n : *nodes) {
				const int i = a * n.i + b * n.j, j = c * n.i + d * n.j;
				i0 = std::min(i0, i);
				i1 = std::max(i1, i);
				j0 = std::min(j0, j);
				j1 = std::max(j1, j);
			}
			return static_cast<long>(i1 - i0 + 1) * static_cast<long>(j1 - j0 + 1);
		};
		long best = boxArea(1, 0, 0, 1);
		int bm[4] = {1, 0, 0, 1};
		for (int a = -2; a <= 2; a++)
			for (int b = -2; b <= 2; b++)
				for (int c = -2; c <= 2; c++)
					for (int d = -2; d <= 2; d++) {
						const int det = a * d - b * c;
						if (det != 1 && det != -1)
							continue;
						const long area = boxArea(a, b, c, d);
						if (area < best) {
							best = area;
							bm[0] = a;
							bm[1] = b;
							bm[2] = c;
							bm[3] = d;
						}
					}
		for (Node &n : *nodes) {
			const int i = bm[0] * n.i + bm[1] * n.j, j = bm[2] * n.i + bm[3] * n.j;
			n.i = i;
			n.j = j;
		}
	}

	/* A planar card fits one homography almost exactly; blobs of another
	 * surface caught on the way (a tiled wall, a checkerboard of the same
	 * pitch) do not. Drop them, a few at a time */
	void prune(std::vector<Node> *nodes, std::vector<LatPt> *pts, Proj *model) const
	{
		for (int it = 0; it < 4 && nodes->size() >= static_cast<size_t>(kMinNodes); it++) {
			if (!fit(*nodes, pts, model))
				return;
			std::vector<double> res(nodes->size());
			for (size_t k = 0; k < nodes->size(); k++) {
				const LatPt &p = (*pts)[k];
				res[k] = dist(model->map(p.u, p.v), Point{p.x, p.y}) /
					 std::max(1.0, pitchAt(*model, p.u, p.v));
			}
			std::vector<double> sorted = res;
			std::nth_element(sorted.begin(),
					 sorted.begin() + static_cast<std::ptrdiff_t>(sorted.size() / 2), sorted.end());
			const double lim = std::max(0.08, 3.0 * sorted[sorted.size() / 2]);
			std::vector<Node> kept;
			for (size_t k = 0; k < nodes->size(); k++)
				if (res[k] <= lim)
					kept.push_back((*nodes)[k]);
			if (kept.size() == nodes->size())
				return;
			nodes->swap(kept);
		}
	}

	bool fit(const std::vector<Node> &nodes, std::vector<LatPt> *pts, Proj *model) const
	{
		pts->clear();
		int i0 = 1 << 20, i1 = -(1 << 20), j0 = i0, j1 = i1;
		for (const Node &n : nodes) {
			const Blob &b = blobs_[static_cast<size_t>(n.b)];
			pts->push_back({static_cast<double>(n.i), static_cast<double>(n.j), b.x, b.y});
			i0 = std::min(i0, n.i);
			i1 = std::max(i1, n.i);
			j0 = std::min(j0, n.j);
			j1 = std::max(j1, n.j);
		}
		bool proj = pts->size() >= 6 && i1 - i0 >= 2 && j1 - j0 >= 2;
		if (proj && fitProj(pts->data(), pts->size(), true, model))
			return true;
		return fitProj(pts->data(), pts->size(), false, model);
	}

private:
	const std::vector<Blob> &blobs_;
	const BlobGrid &grid_;
	int w_, h_;
	std::vector<int> stamp_;
	int stampId_ = 0;
	std::array<int, kSide * kSide> occ_{};
};

std::vector<Lattice> findLattices(const std::vector<Blob> &blobs, const BlobGrid &grid, int w, int h, const Point *hint)
{
	std::vector<Lattice> out;
	std::vector<int> order(blobs.size());
	for (size_t k = 0; k < order.size(); k++)
		order[k] = static_cast<int>(k);
	/* Seed from the blobs with the most look-alike neighbours first (a
	 * patch inside the card has up to four): a lone background blob next
	 * to the card would otherwise grow a skewed lattice into it first */
	std::vector<int> alike(blobs.size(), 0);
	for (size_t k = 0; k < blobs.size(); k++) {
		const Blob &S = blobs[k];
		grid.query(S.x, S.y, 2.2 * S.root, [&](int q) {
			const Blob &c = blobs[static_cast<size_t>(q)];
			const double r = c.area / S.area, d = std::hypot(c.x - S.x, c.y - S.y);
			if (static_cast<size_t>(q) != k && r > 0.7 && r < 1.43 && d > 0.8 * S.root && d < 2.2 * S.root)
				alike[k]++;
		});
	}
	std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
		const int ca = std::min(alike[static_cast<size_t>(a)], 4),
			  cb = std::min(alike[static_cast<size_t>(b)], 4);
		if (hint) {
			/* near the hint first, in rings of a few patches */
			const Blob &A = blobs[static_cast<size_t>(a)], &B = blobs[static_cast<size_t>(b)];
			const int ra = static_cast<int>(std::hypot(A.x - hint->x, A.y - hint->y) / (4 * A.root));
			const int rb = static_cast<int>(std::hypot(B.x - hint->x, B.y - hint->y) / (4 * B.root));
			if (ra != rb)
				return ra < rb;
		}
		return ca > cb;
	});
	std::vector<char> used(blobs.size(), 0);
	std::vector<int> owner(blobs.size(), -1); /* lattice that last took the blob */
	Grower grower(blobs, grid, w, h);
	struct Nb {
		int k;
		double d, dx, dy;
	};
	std::vector<Nb> nb;
	for (int s : order) {
		if (used[static_cast<size_t>(s)])
			continue;
		const Blob &S = blobs[static_cast<size_t>(s)];
		nb.clear();
		const double rmin = kNeighbourMin * S.root, rmax = kNeighbourMax * S.root;
		grid.query(S.x, S.y, rmax, [&](int k) {
			if (k == s)
				return;
			const Blob &c = blobs[static_cast<size_t>(k)];
			double r = c.area / S.area;
			if (r < 0.4 || r > 2.5)
				return;
			double dx = c.x - S.x, dy = c.y - S.y, d = std::hypot(dx, dy);
			if (d < rmin || d > rmax)
				return;
			nb.push_back({k, d, dx, dy});
		});
		if (nb.size() < 2)
			continue;
		std::sort(nb.begin(), nb.end(), [](const Nb &a, const Nb &b) { return a.d < b.d; });
		if (nb.size() > 8)
			nb.resize(8);
		std::vector<Node> best;
		for (size_t ia = 0; ia < std::min<size_t>(3, nb.size()); ia++) {
			const Nb &A = nb[ia];
			int bk = -1;
			for (size_t ib = 0; ib < nb.size(); ib++) {
				if (ib == ia)
					continue;
				const Nb &B = nb[ib];
				const double ra = blobs[static_cast<size_t>(A.k)].area / S.area,
					     rb = blobs[static_cast<size_t>(B.k)].area / S.area;
				if (ra < 0.55 || ra > 1.8 || rb < 0.55 || rb > 1.8)
					continue;
				double c = (A.dx * B.dx + A.dy * B.dy) / (A.d * B.d);
				double lr = B.d / A.d;
				/* perspective and roll can open the card's axes well
				 * past 90 degrees; a diagonal picked here is undone by
				 * reduceBasis() */
				if (std::fabs(c) > 0.8 || lr < 0.5 || lr > 2.0)
					continue;
				bk = static_cast<int>(ib);
				break;
			}
			if (bk < 0)
				continue;
			std::vector<Node> nodes = grower.grow(s, A.k, nb[static_cast<size_t>(bk)].k);
			if (nodes.size() > best.size())
				best.swap(nodes);
			if (best.size() >= 20)
				break;
		}
		if (static_cast<int>(best.size()) < kMinNodes)
			continue;
		/* mostly the blobs of a lattice already found, and no bigger: the
		 * same lattice seen from another seed */
		{
			std::vector<int> overlap(out.size(), 0);
			for (const Node &n : best)
				if (owner[static_cast<size_t>(n.b)] >= 0)
					overlap[static_cast<size_t>(owner[static_cast<size_t>(n.b)])]++;
			bool dup = false;
			for (size_t o = 0; o < out.size() && !dup; o++)
				dup = static_cast<size_t>(overlap[o]) * 2 > best.size() &&
				      best.size() <= out[o].nodes.size();
			if (dup)
				continue;
			for (const Node &n : best)
				owner[static_cast<size_t>(n.b)] = static_cast<int>(out.size());
		}
		Lattice L;
		int i0 = 1 << 20, j0 = 1 << 20, i1 = -(1 << 20), j1 = -(1 << 20);
		for (const Node &n : best) {
			used[static_cast<size_t>(n.b)] = 1;
			i0 = std::min(i0, n.i);
			j0 = std::min(j0, n.j);
			i1 = std::max(i1, n.i);
			j1 = std::max(j1, n.j);
		}
		for (Node &n : best) {
			n.i -= i0;
			n.j -= j0;
		}
		L.nodes = std::move(best);
		L.ni = i1 - i0 + 1;
		L.nj = j1 - j0 + 1;
		if (hint) {
			double cx = 0, cy = 0;
			for (const Node &n : L.nodes) {
				cx += blobs[static_cast<size_t>(n.b)].x;
				cy += blobs[static_cast<size_t>(n.b)].y;
			}
			cx /= static_cast<double>(L.nodes.size());
			cy /= static_cast<double>(L.nodes.size());
			L.nearHint = std::hypot(cx - hint->x, cy - hint->y);
		}
		out.push_back(std::move(L));
	}
	/* chart-sized lattices first: a checkerboard or tiled wall grows huge
	 * lattices that would otherwise take every slot */
	auto compact = [](const Lattice &l) {
		return l.ni <= 9 && l.nj <= 9;
	};
	std::stable_sort(out.begin(), out.end(), [&](const Lattice &a, const Lattice &b) {
		if (compact(a) != compact(b))
			return compact(a);
		return a.nodes.size() > b.nodes.size();
	});
	if (out.size() > static_cast<size_t>(kMaxLattices))
		out.resize(static_cast<size_t>(kMaxLattices));
	return out;
}

/* ------------------------------------------------------------ colour test */

struct ColourCheck {
	double err = 1e9; /* mean dE after a "full" fit, clipped and worst patches left out */
	int inversions = 0;
	double errColour = 1e9; /* the same over the non-gray patches */
	double corr = 0;        /* correlation of measured and reference L* over the same patches */
	double spread = 0;      /* standard deviation of the measured L* */
};

/* How well can a calibration model turn these patches into the chart's
 * reference colours? Unlike readRegion's score this must not depend on how
 * good the camera's own settings are:
 *  - "full" fit (tone included), so exposure alone costs nothing;
 *  - clipped patches carry no colour, leave them out;
 *  - a gray whose colour disagrees with the other grays is left out;
 *  - fit, drop the two worst patches (a finger, a reflection), refit.
 * On the synthetic corpus correct reads give errColour < 10 and every
 * false grid > 14 (random, shuffled, random with a neutral ramp) */
ColourCheck colourCheck(const Measured &all)
{
	ColourCheck c;
	Measured m;
	for (const auto &kv : all)
		if (std::max({kv.second[0], kv.second[1], kv.second[2]}) < 0.985)
			m.insert(kv);
	if (m.size() < kMinUnclipped)
		return c; /* too much of the card is clipped to judge */
	/* The grays build the fit's tone curves, so one covered gray bends
	 * every other patch. Under any light all grays share one colour: drop
	 * a gray whose colour disagrees with the others (dark grays are noisy,
	 * so their tolerance is wider) */
	{
		std::vector<std::pair<std::string, std::array<double, 3>>> g; /* id, log r/g, log b/g, green */
		for (const auto &kv : m) {
			if (!patchIsGray(kv.first))
				continue;
			Vec3 l = decode(kv.second);
			const double e = 0.002;
			g.push_back({kv.first,
				     {std::log((l[0] + e) / (l[1] + e)), std::log((l[2] + e) / (l[1] + e)), l[1]}});
		}
		if (g.size() >= 3) {
			std::vector<double> lr, lb;
			for (const auto &x : g) {
				lr.push_back(x.second[0]);
				lb.push_back(x.second[1]);
			}
			std::nth_element(lr.begin(), lr.begin() + static_cast<std::ptrdiff_t>(lr.size() / 2), lr.end());
			std::nth_element(lb.begin(), lb.begin() + static_cast<std::ptrdiff_t>(lb.size() / 2), lb.end());
			const double mr = lr[lr.size() / 2], mb = lb[lb.size() / 2];
			for (const auto &x : g) {
				const double tol = 0.2 + 0.01 / std::max(x.second[2], 1e-3);
				if (std::fabs(x.second[0] - mr) > tol || std::fabs(x.second[1] - mb) > tol)
					m.erase(x.first);
			}
		}
		int grays = 0;
		for (const auto &kv : m)
			grays += patchIsGray(kv.first) ? 1 : 0;
		if (grays < 3 || m.size() < kMinUnclipped)
			return c; /* a real card keeps most of its grays */
	}
	if (m.size() >= 16) {
		Model model = fit(m, FitMode::Full);
		Evaluation ev = evaluate(m, model);
		std::vector<std::pair<double, std::string>> worst;
		for (const EvalRow &r : ev.rows)
			worst.emplace_back(r.deAfter, r.id);
		std::sort(worst.rbegin(), worst.rend());
		for (size_t k = 0; k < 2 && k < worst.size(); k++)
			m.erase(worst[k].second);
	}
	Model model = fit(m, FitMode::Full);
	Evaluation ev = evaluate(m, model);
	double s = 0;
	for (const EvalRow &r : ev.rows)
		s += r.deAfter;
	c.err = ev.rows.empty() ? 1e9 : s / static_cast<double>(ev.rows.size());
	/* the grays fit by construction (they build the curves), so judge the
	 * coloured patches on their own too */
	{
		double sc = 0;
		int nc = 0;
		for (const EvalRow &r : ev.rows)
			if (!patchIsGray(r.id)) {
				sc += r.deAfter;
				nc++;
			}
		c.errColour = nc ? sc / nc : 1e9;
	}
	/* Whatever the exposure and light, lighter patches of the card read
	 * lighter. A fit can hide a picture with no detail (a two-colour
	 * pattern, a blank wall) behind a moderate error; this cannot */
	{
		double sx = 0, sy = 0, sxx = 0, syy = 0, sxy = 0, n = 0;
		for (const auto &kv : m) {
			const PatchRef *ref = findPatch(kv.first);
			if (!ref)
				continue;
			const double x = linearToLab(decode(kv.second))[0], y = ref->L;
			sx += x;
			sy += y;
			sxx += x * x;
			syy += y * y;
			sxy += x * y;
			n += 1;
		}
		const double vx = sxx - sx * sx / n, vy = syy - sy * sy / n;
		c.corr = n > 2 && vx > 1e-9 && vy > 1e-9 ? (sxy - sx * sy / n) / std::sqrt(vx * vy) : 0.0;
		c.spread = n > 1 ? std::sqrt(std::max(0.0, vx) / n) : 0.0;
	}
	std::vector<std::pair<double, double>> pairs;
	for (const auto &kv : m) {
		if (!patchIsGray(kv.first))
			continue;
		if (const PatchRef *ref = findPatch(kv.first))
			pairs.emplace_back(ref->L, luminance(decode(kv.second)));
	}
	std::sort(pairs.begin(), pairs.end());
	for (size_t i = 1; i < pairs.size(); i++)
		if (pairs[i].second < pairs[i - 1].second - 0.005)
			c.inversions++;
	return c;
}

/* ------------------------------------------------------------ shine and cover */

/* How even one patch is, over the middle half of it (wider than the spots
 * samplePatches() reads, for more pixels and a longer baseline), on a
 * kEvenN x kEvenN grid of nearest pixels, worst colour channel, in 8-bit
 * code values:
 *  - ramp: a plane fitted to the values, its rise across the grid, and
 *    that rise against the noise left around the plane. A real patch is
 *    flat; the edge of a highlight runs across it as a smooth ramp, which
 *    a plane fit sees far below the noise level of single pixels;
 *  - iqr: interquartile range, for a sharp edge (a finger) */
struct Evenness {
	int col = 0, row = 0; /* grid cell */
	double ramp = 0;
	double rampT = 0;
	double iqr = 0;
};

constexpr int kEvenN = 15;
constexpr double kEvenFrom = 0.25, kEvenSpan = 0.5; /* of the cell */

std::map<std::string, Evenness> patchEvenness(const ImageView &img, const Quad &quad, const ChartDef &chart)
{
	constexpr int n = kEvenN, n2 = kEvenN * kEvenN, h = kEvenN / 2;
	/* sum of (i - h)^2 over the grid */
	constexpr double sii = static_cast<double>(n) * h * (h + 1) * (2 * h + 1) / 3.0;
	std::map<std::string, Evenness> out;
	const Homography H = homography(quad);
	const int ncol = chart.columns(), rows = chart.rows;
	const int ri = img.format == PixelFormat::BGRA8 ? 2 : 0;
	const int bi = img.format == PixelFormat::BGRA8 ? 0 : 2;
	std::array<std::array<double, n2>, 3> v{};
	std::array<double, n2> sorted{};
	for (int ci = 0; ci < ncol; ci++)
		for (int r = 0; r < rows; r++) {
			bool inside = true;
			for (int i = 0; i < n && inside; i++)
				for (int j = 0; j < n; j++) {
					const Point p = H.map((ci + kEvenFrom + kEvenSpan * i / (n - 1)) / ncol,
							      (r + kEvenFrom + kEvenSpan * j / (n - 1)) / rows);
					const double xr = std::round(p.x), yr = std::round(p.y);
					if (!(xr >= 0 && yr >= 0 && xr < img.width && yr < img.height)) {
						inside = false;
						break;
					}
					const uint8_t *px = img.data +
							    static_cast<size_t>(yr) * static_cast<size_t>(img.stride) +
							    static_cast<size_t>(xr) * 4;
					const size_t k = static_cast<size_t>(i * n + j);
					v[0][k] = px[ri];
					v[1][k] = px[1];
					v[2][k] = px[bi];
				}
			if (!inside)
				continue;
			Evenness e;
			e.col = ci;
			e.row = r;
			for (const auto &ch : v) {
				/* a channel clipped over most of the patch is flat there
				 * and says nothing about the light */
				if (std::count_if(ch.begin(), ch.end(), [](double c) { return c >= 254; }) > n2 / 2)
					continue;
				double mean = 0, sx = 0, sy = 0;
				for (int k = 0; k < n2; k++) {
					const double c = ch[static_cast<size_t>(k)];
					mean += c;
					sx += (k / n - h) * c;
					sy += (k % n - h) * c;
				}
				mean /= n2;
				sx /= sii;
				sy /= sii;
				double se = 0;
				for (int k = 0; k < n2; k++) {
					const double d =
						ch[static_cast<size_t>(k)] - mean - sx * (k / n - h) - sy * (k % n - h);
					se += d * d;
				}
				const double noise = std::max(0.5, std::sqrt(se / (n2 - 3)));
				const double slope = std::hypot(sx, sy);
				if ((n - 1) * slope > e.ramp) {
					e.ramp = (n - 1) * slope;
					e.rampT = slope * std::sqrt(sii) / noise; /* slope / its standard error */
				}
				sorted = ch;
				std::sort(sorted.begin(), sorted.end());
				e.iqr = std::max(e.iqr, sorted[n2 * 3 / 4] - sorted[n2 / 4]);
			}
			out[std::string(1, chart.cols[static_cast<size_t>(ci)]) + std::to_string(r + 1)] = e;
		}
	return out;
}

/* Patches that cannot be trusted, and whether the card is too shiny to
 * read at all:
 *  - ramped: the patch rises across the sample grid much more than the
 *    card's typical patch (its lower quartile, so a highlight over most of
 *    the card does not raise the bar) and clearly above its noise;
 *  - spread: its spread is far above the card's median (a sharp edge).
 * A highlight about one patch wide ramps a group of four to ten
 * neighbouring patches (and spoils the flat ones under its middle); a
 * finger over a corner touches one or two; noise, compression blocks and
 * banding ramp scattered patches. So a group of three or more ramped
 * patches touching each other (diagonals count) is a highlight. Only
 * channels below clipping are judged (a highlight often clips one) */
struct Unreadable {
	std::vector<std::string> ids;
	bool shine = false;
};

/* Tuned on synthetic highlights (peak 0.15..0.6 of white, 0.5..1.5 patch
 * pitch wide, noise up to 8 code values) against the corpus plus heavy
 * compression, motion blur, interlacing, tiny cards and LED banding */
constexpr double kRampMin = 6.0;   /* code values across the grid */
constexpr double kRampRel = 4.0;   /* x the card's typical ramp */
constexpr double kRampT = 8.0;     /* x the ramp's standard error */
constexpr double kRampSure = 12.0; /* this big counts whatever the rest of the card does */
constexpr double kIqrRel = 3.0;    /* x the card's median spread ... */
constexpr double kIqrAdd = 8.0;    /* ... plus this many code values */
constexpr size_t kShineGroup = 3;  /* touching ramped patches that make a highlight */

Unreadable unreadablePatches(const Measured &all, const std::map<std::string, Evenness> &even)
{
	Unreadable u;
	std::vector<double> ramps, iqrs;
	for (const auto &kv : all) {
		auto it = even.find(kv.first);
		if (it == even.end())
			continue;
		ramps.push_back(it->second.ramp);
		iqrs.push_back(it->second.iqr);
	}
	if (ramps.empty())
		return u;
	auto quantile = [](std::vector<double> &x, size_t k) {
		std::nth_element(x.begin(), x.begin() + static_cast<std::ptrdiff_t>(k), x.end());
		return x[k];
	};
	const double rampMax = std::max(kRampMin, kRampRel * quantile(ramps, ramps.size() / 4));
	const double iqrMax = kIqrRel * quantile(iqrs, iqrs.size() / 2) + kIqrAdd;
	std::vector<std::pair<int, int>> ramped; /* grid cells */
	for (const auto &kv : all) {
		auto it = even.find(kv.first);
		if (it == even.end())
			continue;
		const Evenness &e = it->second;
		const bool ramp = (e.ramp >= rampMax || e.ramp >= kRampSure) && e.rampT >= kRampT;
		if (ramp)
			ramped.emplace_back(e.col, e.row);
		if (ramp || e.iqr > iqrMax)
			u.ids.push_back(kv.first);
	}
	/* largest group of touching ramped patches */
	std::vector<int> group(ramped.size(), -1);
	for (size_t s0 = 0; s0 < ramped.size() && !u.shine; s0++) {
		if (group[s0] >= 0)
			continue;
		group[s0] = static_cast<int>(s0);
		std::vector<size_t> todo{s0};
		size_t members = 0;
		while (!todo.empty()) {
			const size_t a = todo.back();
			todo.pop_back();
			members++;
			for (size_t b = 0; b < ramped.size(); b++)
				if (group[b] < 0 && std::abs(ramped[a].first - ramped[b].first) <= 1 &&
				    std::abs(ramped[a].second - ramped[b].second) <= 1) {
					group[b] = static_cast<int>(s0);
					todo.push_back(b);
				}
		}
		u.shine = members >= kShineGroup;
	}
	return u;
}

/* Leaves the unreadable patches out of a found card's reading; false (the
 * card is not usable) when a highlight spoils it */
bool dropUnreadable(const ImageView &img, const ChartDef &chart, DetectResult *res)
{
	const Unreadable u = unreadablePatches(res->measured, patchEvenness(img, res->quad, chart));
#ifdef CHART_DETECT_DEBUG
	std::fprintf(stderr, "DBG uneven %zu:", u.ids.size());
	for (const std::string &id : u.ids)
		std::fprintf(stderr, " %s", id.c_str());
	std::fprintf(stderr, "\n");
#endif
	for (const std::string &id : u.ids)
		res->measured.erase(id);
	return !u.shine;
}

/* readRegion()'s score (calibrate.py read_region) for one orientation */
double regionScore(const Measured &m)
{
	std::vector<std::pair<double, double>> pairs;
	double spread = 0;
	int ngray = 0;
	for (const auto &kv : m) {
		if (!patchIsGray(kv.first))
			continue;
		const PatchRef *ref = findPatch(kv.first);
		if (!ref)
			continue;
		pairs.emplace_back(ref->L, luminance(decode(kv.second)));
		spread += std::max({kv.second[0], kv.second[1], kv.second[2]}) -
			  std::min({kv.second[0], kv.second[1], kv.second[2]});
		ngray++;
	}
	std::sort(pairs.begin(), pairs.end());
	int bad = 0;
	for (size_t i = 1; i < pairs.size(); i++)
		if (pairs[i].second < pairs[i - 1].second - 0.005)
			bad++;
	Evaluation ev = evaluate(m, fit(m, FitMode::Colour));
	double err = 0;
	for (const EvalRow &r : ev.rows)
		err += r.deAfter;
	err /= static_cast<double>(std::max<size_t>(1, m.size()));
	return err + 25 * bad + 30 * spread / std::max(1, ngray);
}

/* readRegion() with the orientation chosen by colourCheck() instead of the
 * score: with clipped or covered patches the score can prefer a wrong
 * orientation (seen on the corpus at +1.5 stops), colourCheck() does not */
struct CardRead {
	bool ok = false;
	Quad quad{};
	int order = -1;
	Measured measured;
	ColourCheck cc;
};

double ranking(const ColourCheck &c)
{
	return c.err + 4.0 * c.inversions;
}

/* colsAlongFirst: the chart's columns run along the quad's first edge
 * (TL->TR). Only the 4 orders that keep that (2 rotations, 2 mirror
 * images for cameras set to flip) can line the cells up; the other 4 of
 * orders() read across the cells */
CardRead readCard(const ImageView &img, const Quad &quad, const ChartDef &chart, bool colsAlongFirst)
{
	static const int kAlong[4] = {0, 4, 3, 7};
	static const int kAcross[4] = {2, 6, 1, 5};
	CardRead best;
	const size_t need = static_cast<size_t>(chart.columns()) * static_cast<size_t>(chart.rows);
	const std::array<Quad, 8> all = orders(quad);
	for (int n = 0; n < 4; n++) {
		const int k = colsAlongFirst ? kAlong[n] : kAcross[n];
		SampleResult s = samplePatches(img, all[static_cast<size_t>(k)], chart);
		if (s.patches.size() < need)
			return best; /* partly outside: every order samples the same spots */
		ColourCheck cc = colourCheck(s.patches);
		if (!best.ok || ranking(cc) < ranking(best.cc)) {
			best.ok = true;
			best.quad = all[static_cast<size_t>(k)];
			best.order = k;
			best.measured = std::move(s.patches);
			best.cc = cc;
		}
	}
	return best;
}

/* ------------------------------------------------------------ full-res sampling */

struct FullSampler {
	const ImageView &img;
	int ri, bi;
	explicit FullSampler(const ImageView &i)
		: img(i),
		  ri(i.format == PixelFormat::BGRA8 ? 2 : 0),
		  bi(i.format == PixelFormat::BGRA8 ? 0 : 2)
	{
	}
	bool at(double x, double y, double out[3]) const
	{
		if (!(x >= 0 && y >= 0 && x <= img.width - 1 && y <= img.height - 1))
			return false;
		int x0 = std::min(static_cast<int>(x), img.width - 2 < 0 ? 0 : img.width - 2);
		int y0 = std::min(static_cast<int>(y), img.height - 2 < 0 ? 0 : img.height - 2);
		int x1 = std::min(x0 + 1, img.width - 1), y1 = std::min(y0 + 1, img.height - 1);
		double fx = x - x0, fy = y - y0;
		const uint8_t *p00 = img.data + static_cast<size_t>(y0) * static_cast<size_t>(img.stride) +
				     static_cast<size_t>(x0) * 4;
		const uint8_t *p01 = img.data + static_cast<size_t>(y0) * static_cast<size_t>(img.stride) +
				     static_cast<size_t>(x1) * 4;
		const uint8_t *p10 = img.data + static_cast<size_t>(y1) * static_cast<size_t>(img.stride) +
				     static_cast<size_t>(x0) * 4;
		const uint8_t *p11 = img.data + static_cast<size_t>(y1) * static_cast<size_t>(img.stride) +
				     static_cast<size_t>(x1) * 4;
		const int ch[3] = {ri, 1, bi};
		for (int k = 0; k < 3; k++) {
			const int c = ch[k];
			double top = p00[c] + (p01[c] - p00[c]) * fx;
			double bot = p10[c] + (p11[c] - p10[c]) * fx;
			out[k] = top + (bot - top) * fy;
		}
		return true;
	}
};

/* Patch half size in lattice units, from the outer edges of the outer
 * patches (the card border beyond them is wide, unlike the inner gaps) */
double patchHalfSize(const FullSampler &fs, const Proj &full, int i0, int j0, int W, int H)
{
	std::vector<double> ts;
	constexpr int kSteps = 30;
	constexpr double kMaxT = 0.75;
	auto probe = [&](double ci, double cj, double du, double dv) {
		for (double o : {-0.2, 0.0, 0.2}) {
			double prof[kSteps + 1][3];
			bool ok = true;
			for (int s = 0; s <= kSteps && ok; s++) {
				double t = kMaxT * s / kSteps;
				double u = ci + du * t + dv * o, v = cj + dv * t + du * o;
				Point p = full.map(u, v);
				ok = fs.at(p.x, p.y, prof[s]);
			}
			if (!ok)
				continue;
			double in[3] = {0, 0, 0}, outc[3] = {0, 0, 0};
			int nin = 0, nout = 0;
			for (int s = 0; s <= kSteps; s++) {
				double t = kMaxT * s / kSteps;
				if (t <= 0.15 + 1e-9) {
					for (int k = 0; k < 3; k++)
						in[k] += prof[s][k];
					nin++;
				} else if (t >= 0.62 - 1e-9) {
					for (int k = 0; k < 3; k++)
						outc[k] += prof[s][k];
					nout++;
				}
			}
			double d[3], c2 = 0;
			for (int k = 0; k < 3; k++) {
				in[k] /= nin;
				outc[k] /= nout;
				d[k] = outc[k] - in[k];
				c2 += d[k] * d[k];
			}
			if (c2 < 20.0 * 20.0)
				continue;
			double prev = 0, prevT = 0;
			for (int s = 0; s <= kSteps; s++) {
				double t = kMaxT * s / kSteps;
				double f = ((prof[s][0] - in[0]) * d[0] + (prof[s][1] - in[1]) * d[1] +
					    (prof[s][2] - in[2]) * d[2]) /
					   c2;
				if (t > 0.15 && f >= 0.5) {
					double tc = prevT + (0.5 - prev) / std::max(1e-9, f - prev) * (t - prevT);
					if (tc > 0.25 && tc < 0.56)
						ts.push_back(tc);
					break;
				}
				prev = f;
				prevT = t;
			}
		}
	};
	for (int a = 0; a < W; a++) {
		probe(i0 + a, j0, 0, -1);
		probe(i0 + a, j0 + H - 1, 0, 1);
	}
	for (int b = 0; b < H; b++) {
		probe(i0, j0 + b, -1, 0);
		probe(i0 + W - 1, j0 + b, 1, 0);
	}
	if (ts.size() < 6)
		return kFallbackHalf;
	std::nth_element(ts.begin(), ts.begin() + static_cast<std::ptrdiff_t>(ts.size() / 2), ts.end());
	return ts[ts.size() / 2];
}

Proj toFull(const Proj &w, int f)
{
	/* x_full = (x_w + 0.5) * f - 0.5 */
	Proj o = w;
	const double s = f, t = 0.5 * f - 0.5;
	for (int c = 0; c < 3; c++) {
		o.m[c] = s * w.m[c] + t * w.m[6 + c];
		o.m[3 + c] = s * w.m[3 + c] + t * w.m[6 + c];
	}
	return o;
}

Quad windowQuad(const Proj &full, int i0, int j0, int W, int H, double half)
{
	return Quad{full.map(i0 - half, j0 - half), full.map(i0 + W - 1 + half, j0 - half),
		    full.map(i0 + W - 1 + half, j0 + H - 1 + half), full.map(i0 - half, j0 + H - 1 + half)};
}

/* nc cells along the quad's first edge, nr along the second */
bool spotsInside(const ImageView &img, const Quad &q, int nc, int nr)
{
	/* the same spots samplePatches() reads (the middle 36% of each cell) */
	Homography h = homography(q);
	for (int c = 0; c < nc; c++)
		for (int r = 0; r < nr; r++)
			for (double a : {0.32, 0.68})
				for (double b : {0.32, 0.68}) {
					Point p = h.map((c + a) / nc, (r + b) / nr);
					if (!(p.x >= -0.5 && p.y >= -0.5 && p.x < img.width - 0.5 &&
					      p.y < img.height - 0.5))
						return false;
				}
	return true;
}

double clamp01(double v)
{
	return std::clamp(v, 0.0, 1.0);
}

double quadArea(const Quad &q)
{
	double a = 0;
	for (int k = 0; k < 4; k++) {
		const Point &p = q[static_cast<size_t>(k)], &n = q[static_cast<size_t>((k + 1) % 4)];
		a += p.x * n.y - n.x * p.y;
	}
	return std::fabs(a) / 2;
}

struct Candidate {
	bool valid = false;
	double confidence = 0;
	double rms = 0;
	int nodes = 0;
	const ChartDef *chart = nullptr;
	Proj full;
	int i0 = 0, j0 = 0, W = 0, H = 0;
	CardRead rr;
	double nearHint = 0;
};

double confidenceOf(const ColourCheck &cc, int nodes, int cells, double rms)
{
	/* no detail (a two-colour pattern half clipped) or lightness that does
	 * not follow the card's: not a card, whatever the fit says */
	if (cc.spread < kMinSpread || cc.corr < kMinCorr)
		return 0.0;
	double colour = clamp01((kColourBad - cc.errColour) / (kColourBad - kColourGood));
	double inv = cc.inversions == 0 ? 1.0 : cc.inversions == 1 ? 0.8 : 0.4;
	double cover = clamp01(static_cast<double>(nodes) / std::max(1, cells));
	double fitq = clamp01(1.0 - rms / 0.25);
	return colour * inv * (0.6 + 0.4 * cover) * (0.7 + 0.3 * fitq);
}

/* The stored quad of this shot, read as it is: finds the card when the
 * shot frames it the same way but its grid was not recognised (the stored
 * quad may be the operator's own corners). No grid backs it, so it must
 * read better than a found grid needs to */
bool readHint(const ImageView &img, const DetectOptions &opt, const std::vector<const ChartDef *> &list,
	      DetectResult *res)
{
	if (!opt.hint)
		return false;
	const Quad &hq = *opt.hint;
	for (const Point &p : hq)
		if (!std::isfinite(p.x) || !std::isfinite(p.y))
			return false;
	bool found = false;
	for (const ChartDef *chart : list) {
		if (!spotsInside(img, hq, chart->columns(), chart->rows))
			continue;
		CardRead rr = readCard(img, hq, *chart, true);
		if (!rr.ok)
			continue;
		const int cells = chart->columns() * chart->rows;
		const double conf = confidenceOf(rr.cc, cells * 3 / 4, cells, 0.0);
		if (conf < std::max(opt.minConfidence, kHintOnly) || (found && conf <= res->confidence))
			continue;
		DetectResult r;
		r.found = true;
		r.chartId = chart->id;
		r.quad = rr.quad;
		r.order = rr.order;
		r.score = regionScore(rr.measured);
		r.measured = rr.measured;
		r.confidence = conf;
		if (!dropUnreadable(img, *chart, &r))
			continue; /* too shiny: the search's own answer stands */
		found = true;
		*res = std::move(r);
	}
	return found;
}

} // namespace

/* ------------------------------------------------------------ detectChart */

DetectResult detectChart(const ImageView &img, const DetectOptions &opt)
{
	DetectResult res;
	if (!img.valid()) {
		res.reason = "invalid_image";
		return res;
	}
	std::vector<const ChartDef *> list;
	if (opt.chartIds.empty()) {
		for (const ChartDef &c : charts())
			list.push_back(&c);
	} else {
		for (const std::string &id : opt.chartIds)
			if (const ChartDef *c = findChart(id))
				list.push_back(c);
	}
	if (list.empty()) {
		res.reason = "invalid_image";
		return res;
	}

	const int maxSide = std::clamp(opt.maxSide, 160, 4096);
	const int longSide = std::max(img.width, img.height);
	const int f = std::max(1, static_cast<int>(std::lround(static_cast<double>(longSide) / maxSide)));
	/* checked before downscale(): a frame narrower than f would leave it
	 * nothing to write rows into */
	if (img.width / f < 32 || img.height / f < 32) {
		if (!readHint(img, opt, list, &res))
			res.reason = "too_small";
		return res;
	}
	Work wk;
	downscale(img, f, &wk);
	gradient(&wk);

	/* 1-2: flat square-ish blobs at three thresholds above the noise floor */
	const int noise = noiseFloor(wk);
	const int t0 = std::max(6, static_cast<int>(std::lround(noise * 2.5 + 2)));
	const double frameArea = static_cast<double>(wk.w) * wk.h;
	const double minArea = 12.0, maxArea = frameArea / 16.0;
	std::vector<Blob> blobs;
	for (double k : {1.0, 1.7, 2.8})
		findBlobs(&wk, static_cast<int>(std::lround(t0 * k)), minArea, maxArea, &blobs);
	dedupe(&blobs, wk.w, wk.h);
	if (blobs.size() < static_cast<size_t>(kMinNodes)) {
		if (!readHint(img, opt, list, &res))
			res.reason = "no_candidates";
		return res;
	}

	/* 3: lattices */
	BlobGrid grid;
	grid.cw = 16;
	grid.build(blobs, wk.w, wk.h);
	Point hintW{};
	const Point *hintPtr = nullptr;
	if (opt.hint) {
		for (const Point &p : *opt.hint) {
			hintW.x += ((p.x + 0.5) / f - 0.5) / 4;
			hintW.y += ((p.y + 0.5) / f - 0.5) / 4;
		}
		if (std::isfinite(hintW.x) && std::isfinite(hintW.y))
			hintPtr = &hintW;
	}
	std::vector<Lattice> lattices = findLattices(blobs, grid, wk.w, wk.h, hintPtr);
	if (lattices.empty()) {
		if (!readHint(img, opt, list, &res))
			res.reason = "no_lattice";
		return res;
	}

	/* chart shapes to try (both charts are 4 x 6 today, but stay general) */
	std::vector<std::pair<int, int>> dims;
	for (const ChartDef *c : list) {
		for (auto d : {std::make_pair(c->columns(), c->rows), std::make_pair(c->rows, c->columns())})
			if (std::find(dims.begin(), dims.end(), d) == dims.end())
				dims.push_back(d);
	}

	FullSampler fs(img);
	Candidate best;
	int outsideNodes = 0, colourNodes = 0, reads = 0;
	bool tooSmall = false;
	std::vector<LatPt> pts;
	/* every window of every lattice, best first: most patches, and fewest
	 * lattice blobs just outside it (a card has a plain border; a
	 * checkerboard or tiled wall does not) */
	struct Win {
		int lat, i0, j0, W, H, count;
		double key;
	};
	std::vector<Win> wins;
	for (size_t li = 0; li < lattices.size(); li++) {
		const Lattice &L = lattices[li];
		std::vector<Win> mine;
		for (auto d : dims) {
			const int W = d.first, H = d.second;
			for (int i0 = std::min(0, L.ni - W); i0 <= std::max(0, L.ni - W); i0++)
				for (int j0 = std::min(0, L.nj - H); j0 <= std::max(0, L.nj - H); j0++) {
					int cnt = 0, ring = 0;
					for (const Node &n : L.nodes) {
						const bool inI = n.i >= i0 && n.i < i0 + W,
							   inJ = n.j >= j0 && n.j < j0 + H;
						if (inI && inJ)
							cnt++;
						else if ((inI && (n.j == j0 - 1 || n.j == j0 + H)) ||
							 (inJ && (n.i == i0 - 1 || n.i == i0 + W)))
							ring++;
					}
					if (cnt < kMinNodes)
						continue;
					double key = cnt - 2.0 * ring;
					if (hintPtr)
						key -= 8.0 * L.nearHint / wk.w;
					mine.push_back({static_cast<int>(li), i0, j0, W, H, cnt, key});
				}
		}
		std::stable_sort(mine.begin(), mine.end(), [](const Win &x, const Win &y) { return x.key > y.key; });
		if (mine.size() > static_cast<size_t>(kMaxWindowsPerLattice))
			mine.resize(static_cast<size_t>(kMaxWindowsPerLattice));
		wins.insert(wins.end(), mine.begin(), mine.end());
	}
	std::stable_sort(wins.begin(), wins.end(), [](const Win &x, const Win &y) { return x.key > y.key; });
	for (const Win &wn : wins) {
		const Lattice &L = lattices[static_cast<size_t>(wn.lat)];
		/* with a hint, a confident match near it ends the search */
		if (hintPtr && best.valid && best.confidence >= 0.9 && best.nearHint < 0.5 * wk.w)
			break;
		if (reads >= kMaxReads || (best.valid && best.confidence >= kCertain))
			break;
		pts.clear();
		bool top = false, bottom = false, left = false, right = false;
		for (const Node &n : L.nodes) {
			if (n.i < wn.i0 || n.i >= wn.i0 + wn.W || n.j < wn.j0 || n.j >= wn.j0 + wn.H)
				continue;
			const Blob &b = blobs[static_cast<size_t>(n.b)];
			pts.push_back({static_cast<double>(n.i), static_cast<double>(n.j), b.x, b.y});
			left |= n.i == wn.i0;
			right |= n.i == wn.i0 + wn.W - 1;
			top |= n.j == wn.j0;
			bottom |= n.j == wn.j0 + wn.H - 1;
		}
		Proj hw;
		if (!fitProj(pts.data(), pts.size(), true, &hw))
			continue;
		/* drop the worst outliers once (a stray blob caught by the growth) */
		{
			double pitch = pitchAt(hw, wn.i0 + (wn.W - 1) / 2.0, wn.j0 + (wn.H - 1) / 2.0);
			std::vector<LatPt> kept;
			for (const LatPt &p : pts)
				if (dist(hw.map(p.u, p.v), Point{p.x, p.y}) <= 0.25 * pitch)
					kept.push_back(p);
			if (kept.size() != pts.size() && kept.size() >= static_cast<size_t>(kMinNodes)) {
				pts.swap(kept);
				if (!fitProj(pts.data(), pts.size(), true, &hw))
					continue;
			}
		}
		const double pitch = pitchAt(hw, wn.i0 + (wn.W - 1) / 2.0, wn.j0 + (wn.H - 1) / 2.0);
		if (!(pitch > 1.0))
			continue;
		double se = 0;
		for (const LatPt &p : pts) {
			double d = dist(hw.map(p.u, p.v), Point{p.x, p.y});
			se += d * d;
		}
		const double rms = std::sqrt(se / static_cast<double>(pts.size())) / pitch;
		if (rms > 0.25)
			continue;
		const Proj hf = toFull(hw, f);
		const Quad rough = windowQuad(hf, wn.i0, wn.j0, wn.W, wn.H, 0.5);
		if (!spotsInside(img, rough, wn.W, wn.H)) {
			outsideNodes = std::max(outsideNodes, static_cast<int>(pts.size()));
			continue;
		}
		/* patches on the window's outer lines keep it from hanging off a
		 * partly visible card into the background. One line may be
		 * missing entirely (a row of dark patches on a dark card, a
		 * finger): the colour test rejects a window shifted by a row */
		if (static_cast<int>(top) + bottom + left + right < 3)
			continue;
		if (pitch * f < 6.0) {
			tooSmall = true;
			continue;
		}
		for (const ChartDef *chart : list) {
			if (!((chart->columns() == wn.W && chart->rows == wn.H) ||
			      (chart->columns() == wn.H && chart->rows == wn.W)))
				continue;
			/* the chart's columns along the window's first edge, or
			 * along its second */
			if (reads >= kMaxReads)
				break;
			reads++;
			CardRead rr = readCard(img, rough, *chart, chart->columns() == wn.W);
			if (!rr.ok)
				continue;
			colourNodes = std::max(colourNodes, static_cast<int>(pts.size()));
			const ColourCheck &cc = rr.cc;
			double conf = confidenceOf(cc, static_cast<int>(pts.size()), wn.W * wn.H, rms);
			bool better =
				!best.valid || conf > best.confidence + 1e-9 ||
				(hintPtr && std::fabs(conf - best.confidence) <= 1e-9 && L.nearHint < best.nearHint);
			if (better) {
				best.valid = true;
				best.confidence = conf;
				best.rms = rms;
				best.nodes = static_cast<int>(pts.size());
				best.chart = chart;
				best.full = hf;
				best.i0 = wn.i0;
				best.j0 = wn.j0;
				best.W = wn.W;
				best.H = wn.H;
				best.rr = rr;
				best.nearHint = L.nearHint;
			}
		}
	}

	auto failReason = [&]() -> const char * {
		if (outsideNodes >= kMinNodes && outsideNodes >= colourNodes)
			return "partly_outside";
		if (tooSmall)
			return "too_small";
		if (colourNodes > 0)
			return "colour_mismatch";
		return outsideNodes > 0 ? "partly_outside" : "no_lattice";
	};

	if (opt.hint && (!best.valid || best.confidence < opt.minConfidence) && readHint(img, opt, list, &res))
		return res;

	if (!best.valid) {
		res.reason = failReason();
		return res;
	}

	/* 4: refine the outer corners: the real patch edge, not the cell edge */
	const double half = patchHalfSize(fs, best.full, best.i0, best.j0, best.W, best.H);
	const Quad refined = windowQuad(best.full, best.i0, best.j0, best.W, best.H, half);
	CardRead rr = readCard(img, refined, *best.chart, best.chart->columns() == best.W);
	if (!rr.ok)
		rr = best.rr; /* refined spots left the frame: keep the cell-edge quad */
	const ColourCheck &cc = rr.cc;
	double conf = confidenceOf(cc, best.nodes, best.W * best.H, best.rms);
#ifdef CHART_DETECT_DEBUG
	std::fprintf(
		stderr,
		"DBG chart=%s errc=%.2f err=%.2f inv=%d corr=%.3f spread=%.1f nodes=%d rms=%.3f half=%.3f conf=%.3f\n",
		best.chart->id.c_str(), cc.errColour, cc.err, cc.inversions, cc.corr, cc.spread, best.nodes, best.rms,
		half, conf);
#endif
	res.chartId = best.chart->id;
	res.quad = rr.quad;
	res.order = rr.order;
	res.score = regionScore(rr.measured);
	res.measured = rr.measured;
	res.confidence = conf;
	res.found = conf >= opt.minConfidence;
	if (!res.found) {
		/* a bigger grid running out of the frame says more than a weak read */
		res.reason = outsideNodes >= std::max(kMinNodes, best.nodes) ? "partly_outside" : "colour_mismatch";
	} else if (quadArea(rr.quad) < 0.0005 * static_cast<double>(img.width) * img.height) {
		res.found = false;
		res.reason = "too_small";
	} else if (!dropUnreadable(img, *best.chart, &res)) {
		res.found = false;
		res.reason = "shine";
	}
	return res;
}

/* ------------------------------------------------------------ QuadTracker */

QuadTracker::QuadTracker(int needed, double tolerance) : needed_(std::max(1, needed)), tolerance_(tolerance) {}

static double quadDiagonal(const Quad &q)
{
	return 0.5 * (dist(q[0], q[2]) + dist(q[1], q[3]));
}

/* largest corner distance, over the 8 ways the corners can be matched
 * (readRegion may pick another orientation of the same card) */
static double quadDistance(const Quad &a, const Quad &b)
{
	double best = std::numeric_limits<double>::infinity();
	for (const Quad &o : orders(b)) {
		double m = 0;
		for (size_t k = 0; k < 4; k++)
			m = std::max(m, dist(a[k], o[k]));
		best = std::min(best, m);
	}
	return best;
}

void QuadTracker::push(const DetectResult &r)
{
	if (!r.found) {
		streak_ = 0;
		misses_++;
		return;
	}
	misses_ = 0;
	bool same = has_ && r.chartId == last_.chartId &&
		    quadDistance(r.quad, last_.quad) <= tolerance_ * std::max(1.0, quadDiagonal(last_.quad));
	streak_ = same ? streak_ + 1 : 1;
	last_ = r;
	has_ = true;
}

bool QuadTracker::steady() const
{
	return has_ && streak_ >= needed_;
}

bool QuadTracker::hasQuad() const
{
	return has_;
}

const DetectResult &QuadTracker::last() const
{
	return last_;
}

int QuadTracker::misses() const
{
	return misses_;
}

void QuadTracker::reset()
{
	streak_ = 0;
	misses_ = 0;
	has_ = false;
	last_ = DetectResult();
}

} // namespace ptzcolor
