/* Automatic colour chart detection (Phase 2).
 *
 * Pure C++17, no Qt/OBS includes, no platform APIs. Safe to call from any
 * worker thread; functions keep no global state. QuadTracker is not
 * thread-safe and belongs to one owner (the UI thread).
 *
 * Pipeline (doc/hall-camera-colour-plan.md, "Chart detection decision"):
 *  1. downscale to about DetectOptions::maxSide on the long side
 *  2. find flat, square-ish blobs (low local variance, area/aspect limits)
 *  3. fit groups of candidates to the chart's cols x rows lattice with RANSAC
 *     on a lattice homography that predicts the other cell centres
 *  4. refine the outer corners from the outer cells
 *  5. score with readRegion()'s 8-orientation colour test, which also rejects
 *     false grids
 *  6. reject a card a highlight spoils, and leave single uneven patches
 *     out of the reading
 * The returned quad is in FULL-resolution image pixels, ordered TL,TR,BR,BL
 * of the chart as readRegion() expects (already re-ordered to the best
 * orientation), and is the outer border of the patch area, the same corners
 * an operator drags in the manual Corners page.
 */
#pragma once

#include "color-math.hpp"

#include <string>
#include <vector>

namespace ptzcolor {

struct DetectOptions {
	int maxSide = 640; /* working resolution, long side */
	/* last good quad (full-res px): search near it first. If no grid is
	 * recognised it is also read as it is, and accepted only on a clearly
	 * better colour match than a recognised grid needs */
	const Quad *hint = nullptr;
	std::vector<std::string> chartIds; /* charts to try; empty = all charts() */
	double minConfidence = 0.6;        /* below this, found = false */
};

struct DetectResult {
	bool found = false;
	Quad quad{};         /* full-res px, TL,TR,BR,BL, best orientation */
	std::string chartId; /* ChartDef::id that matched */
	int order = -1;      /* readRegion order index */
	double score = 0.0;  /* readRegion score (lower is better) */
	/* Patches read with `quad` in exactly this orientation (samplePatches),
	 * encoded. The orientation is chosen with a check that ignores clipped
	 * and covered patches, so on a badly exposed picture it can differ from
	 * the one readRegion(img, quad) would pick on its own: callers should
	 * use these, not readRegion. Patches that are uneven inside (the edge
	 * of a highlight, a finger) are left out, so this can hold fewer than
	 * the chart's patches; samplePatches(img, quad, chart) would put them
	 * back. Meaningful only when found. */
	Measured measured;
	double confidence = 0.0; /* 0..1, combines lattice fit and colour score */
	/* Machine reason when not found: "no_candidates", "no_lattice",
	 * "colour_mismatch", "partly_outside", "too_small", "invalid_image",
	 * "shine" (the card was seen, but a highlight spoils a group of its
	 * patches; quad and chartId are set) */
	std::string reason;
};

DetectResult detectChart(const ImageView &img, const DetectOptions &opt = {});

/* Decides when the chart is "held steady": the last N detections agree
 * within a small fraction of the chart's size. */
class QuadTracker {
public:
	explicit QuadTracker(int needed = 2, double tolerance = 0.02 /* of chart diagonal */);
	void push(const DetectResult &r); /* a not-found result breaks the streak */
	bool steady() const;
	bool hasQuad() const;
	const DetectResult &last() const; /* last FOUND result */
	int misses() const;               /* consecutive not-found pushes */
	void reset();

private:
	int needed_;
	double tolerance_;
	int streak_ = 0;
	int misses_ = 0;
	bool has_ = false;
	DetectResult last_;
};

} // namespace ptzcolor
