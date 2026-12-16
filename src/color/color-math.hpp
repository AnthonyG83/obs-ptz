/* Camera colour calibration - colour maths
 *
 * A pure C++17 port of obs-color's calibrate.py (and two helpers from
 * video-color's app.py). No OBS or Qt code may be included here: this file
 * is also built into the stand-alone test program (ENABLE_TESTS).
 *
 * SPDX-License-Identifier: GPLv2
 *
 * Conventions (binding for every caller):
 *  - "encoded" colour = sRGB/Rec.709 transfer-encoded value, 0..1 (what a
 *    pixel holds / 255). "linear" colour = linear-light sRGB primaries, D65.
 *  - Measured patches are ENCODED, exactly like calibrate.py's
 *    sample_patches() output. decode() them before linear maths.
 *  - Patch ids are the SpyderCHECKR ids: column letter A-H + row 1-6
 *    ("E1" = card white, "E6" = card black). std::map ordering of these ids
 *    is column-major chart order (E1..E6, F1..F6, ...), the same order
 *    calibrate.py builds its dicts in.
 *  - Quad corners are image pixel coordinates in the order
 *    top-left, top-right, bottom-right, bottom-left of the CHART (the chart
 *    is read with its columns across and its rows down). The homography
 *    maps the unit square (0,0),(1,0),(1,1),(0,1) onto them.
 *  - Values calibrate.py rounds (evaluate() dE to 2 dp, facts) are rounded
 *    the same way here so golden tests match to 1e-4 and is_close()/
 *    read_region() scores behave identically.
 *  - Sums that calibrate.py writes as sum() use Python 3.12+'s compensated
 *    (Neumaier) summation, so means round exactly like the reference.
 *  - Nothing here produces operator-facing text. Advice and verdicts are
 *    returned as enums + numbers; the UI turns them into plain sentences
 *    from data/locale (keys "PTZ.Colour.*").
 *
 * Deliberate differences from calibrate.py:
 *  - Gray patches come from each chart's declared gray list (ChartDef::grays)
 *    instead of the |a*|<3 && |b*|<3 test. For spyder24 the result is the
 *    same (column E); for spyder48_left it no longer counts B3 as gray.
 *  - fit() takes an optional target override (camera matching, Phase 5).
 *  - write_cube() is split: cubeText() builds the text here, and the caller
 *    writes the file (Qt QSaveFile / OBS os_ helpers handle UTF-8 paths on
 *    Windows, which plain fopen cannot).
 *  - camera_advice() returns structured items instead of English tips.
 *  - Number formatting/parsing in JSON and .cube text must be
 *    locale-independent (always '.' as decimal separator).
 */
#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace ptzcolor {

using Vec3 = std::array<double, 3>; /* r,g,b  or  L*,a*,b* */
using Mat3 = std::array<Vec3, 3>;   /* row-major: m[row][col] */

/* Patch id -> encoded rgb 0..1 (calibrate.py's `measured` dict) */
using Measured = std::map<std::string, Vec3>;

struct Point {
	double x = 0.0;
	double y = 0.0;
};

/* TL, TR, BR, BL in image pixels (see conventions above) */
using Quad = std::array<Point, 4>;

/* ------------------------------------------------------------ references */

struct PatchRef {
	const char *id;   /* "E1" */
	const char *name; /* Datacolor's English name, informational only */
	double L, a, b;   /* CIE L*a*b*, D50 */
};

/* One chart page. Patches are in chart order: column-major, index =
 * col * rows + row, so patches[0] is the top-left patch (e.g. "E1") */
struct ChartDef {
	std::string id;   /* "spyder24", "spyder48_left" (calibrate.py CHARTS keys) */
	std::string name; /* calibrate.py CHARTS[...]["name"], informational only;
			     the UI uses locale key "PTZ.Colour.Chart.<id>" */
	std::string cols; /* column letters left to right, e.g. "EFGH" */
	int rows = 6;
	std::vector<PatchRef> patches;  /* cols.size() * rows entries */
	std::vector<std::string> grays; /* declared neutral patches, light to dark */
	std::vector<std::string> skin;  /* skin-tone patches on this page (weighted x2) */
	int columns() const { return (int)cols.size(); }
};

/* All supported chart pages: spyder24 first (the default), then
 * spyder48_left. The vector lives for the whole program */
const std::vector<ChartDef> &charts();
const ChartDef *findChart(const std::string &id); /* nullptr if unknown */
const ChartDef &defaultChart();                   /* spyder24 */

/* Every reference patch (calibrate.py REF, all 48), by id. nullptr if unknown */
const PatchRef *findPatch(const std::string &id);
/* Union of all charts' declared grays / calibrate.py SKIN */
bool patchIsGray(const std::string &id);
bool patchIsSkin(const std::string &id);

/* ------------------------------------------------------------ colour maths */

double decode(double v); /* encoded -> linear (sRGB EOTF) */
double encode(double v); /* linear -> encoded, clamped to 0..1 first */
Vec3 decode(const Vec3 &v);
Vec3 encode(const Vec3 &v);

Vec3 labToLinear(double L, double a, double b); /* D50 Lab -> linear sRGB (Bradford to D65) */
Vec3 labToLinear(const Vec3 &lab);
Vec3 linearToLab(const Vec3 &rgb); /* linear sRGB -> D50 Lab */
double deltaE2000(const Vec3 &lab1, const Vec3 &lab2);
double luminance(const Vec3 &linear_rgb);   /* calibrate.py _lum: Rec.709 weights */
std::string hexColour(const Vec3 &encoded); /* "#rrggbb", clamped */

Vec3 mul(const Mat3 &m, const Vec3 &v);
Mat3 mul(const Mat3 &a, const Mat3 &b);
Mat3 inverse(const Mat3 &m);
Mat3 identity3();

/* ------------------------------------------------------------ the frame */

enum class PixelFormat { RGBA8, BGRA8 };

/* A borrowed 8-bit, 4-bytes-per-pixel image. data is not owned */
struct ImageView {
	const uint8_t *data = nullptr;
	int width = 0;
	int height = 0;
	int stride = 0; /* bytes per row, >= width * 4 */
	PixelFormat format = PixelFormat::RGBA8;
	bool valid() const { return data && width > 0 && height > 0 && stride >= width * 4; }
};

/* calibrate.py homography(): projective map of the unit square onto a quad */
struct Homography {
	double a = 1, b = 0, c = 0, d = 0, e = 1, f = 0, g = 0, h = 0;
	Point map(double u, double v) const;
};
Homography homography(const Quad &quad);

struct SampleResult {
	Measured patches;                   /* only patches whose sample spots were in the frame */
	std::map<std::string, Point> spots; /* patch centre in image pixels, every patch */
};

/* calibrate.py sample_patches(): per-channel median of a 7x7 grid over the
 * middle 36% of each patch (u,v = (col + 0.32 + 0.36*i/6)/ncol, ...),
 * nearest pixel (round), /255. Alpha is ignored */
SampleResult samplePatches(const ImageView &img, const Quad &quad, const ChartDef &chart);

/* calibrate.py _orders(): the 8 ways four corners can map to TL,TR,BR,BL.
 * Index k = start*2 + (step == 1 ? 0 : 1), start 0..3 */
std::array<Quad, 8> orders(const Quad &quad);

/* calibrate.py read_region(): tries the 8 orders, keeps the one with the
 * lowest score = mean dE_after(fit "color") + 25*gray_ramp_inversions +
 * 30*mean_gray_spread. Orders with any patch outside the frame are skipped */
struct ReadResult {
	bool ok = false;   /* false: the chart is partly outside the frame */
	Measured measured; /* encoded, best order */
	std::map<std::string, Point> spots;
	Quad quad{};        /* the input corners re-ordered to the best orientation */
	int order = -1;     /* index into orders() */
	double score = 0.0; /* lower is better; also useful as detection confidence later */
};
ReadResult readRegion(const ImageView &img, const Quad &quad, const ChartDef &chart);

/* ------------------------------------------------------------ the model */

enum class FitMode {
	Full,  /* "full": match the chart, brightness and contrast included */
	Colour /* "color": white balance and colours only, keep the camera's tone */
};
const char *fitModeName(FitMode m);            /* "full" / "color" (JSON spelling) */
FitMode fitModeFromName(const std::string &s); /* unknown -> Full */

/* calibrate.py _pwl(): monotonic piecewise-linear curve through (x, y)
 * points (sorted, ys made non-decreasing, x duplicates within 1e-6 merged).
 * Below xs[0] it scales linearly from 0 (or holds ys[0] if xs[0] == 0);
 * above xs.back() it holds ys.back() */
struct Curve {
	std::vector<double> xs;
	std::vector<double> ys;
	static Curve fromPoints(std::vector<std::pair<double, double>> points);
	double operator()(double x) const;
	std::vector<std::pair<double, double>> points() const; /* zip(xs, ys) */
};

/* What fit() returns: linear-light per-channel curves, then a 3x3 matrix
 * whose rows sum to 1. A default-constructed Model is the identity */
struct Model {
	FitMode mode = FitMode::Full;
	std::array<Curve, 3> curves; /* r,g,b; empty curve = identity */
	Mat3 matrix = identity3();

	bool isIdentity() const;
	/* Same JSON shape as calibrate.py's model dict, so models made by
	 * obs-color / video-color load unchanged:
	 * {"mode":"full","curves":[[[x,y],...],[...],[...]],"matrix":[[..],[..],[..]]} */
	std::string toJson() const;
	/* false (and *out untouched) on malformed JSON or wrong shape */
	static bool fromJson(const std::string &json, Model *out);
};

/* calibrate.py fit(). Uses patches of `measured` that have a reference.
 * Neutral patches (patchIsGray) build the curves; all patches (skin x2) the
 * ridge-regularised matrix (lambda = 0.002 * n).
 * target: optional override of the per-patch goal, ENCODED rgb by patch id
 * (e.g. the main camera's corrected patches when matching cameras). When
 * given, only patches present in both are used and the reference Lab is
 * ignored. Mode Colour still rescales the target to the measured luminance */
Model fit(const Measured &measured, FitMode mode = FitMode::Full, const Measured *target = nullptr);

/* calibrate.py model_fn(): encoded in -> encoded out.
 * Call it qualified, ptzcolor::apply(...): Vec3 is a std::array, so an
 * unqualified call also finds std::apply by argument-dependent lookup and
 * fails to compile */
Vec3 apply(const Model &model, const Vec3 &encoded);
/* Same, with a 0..1 blend toward the input in ENCODED space (the filter's
 * "amount"): out = in + amount * (apply(in) - in) */
Vec3 apply(const Model &model, const Vec3 &encoded, double amount);

/* calibrate.py evaluate() */
struct EvalRow {
	std::string id;
	std::string name;
	Vec3 measured{};       /* encoded */
	Vec3 target{};         /* encoded reference */
	Vec3 corrected{};      /* encoded, apply(model, measured) */
	double deBefore = 0.0; /* rounded to 2 dp like calibrate.py */
	double deAfter = 0.0;
};
struct Evaluation {
	std::vector<EvalRow> rows; /* patch-id order */
	double deBeforeMean = 0.0; /* mean of rounded rows, rounded to 2 dp (app.py read_chart) */
	double deAfterMean = 0.0;
	double deAfterMax = 0.0;
};
Evaluation evaluate(const Measured &measured, const Model &model);

/* Operator wording of accuracy: Excellent mean dE < 2, Good < 4, else Needs work */
enum class Accuracy { Excellent, Good, NeedsWork };
Accuracy accuracyFromDeltaE(double mean_de);

/* ------------------------------------------------------------ LUT output */

/* The model sampled on a size^3 grid of ENCODED inputs i/(size-1).
 * Returns size*size*size*3 floats (r,g,b triples, encoded 0..1), red index
 * fastest, then green, then blue:  offset = 3 * (r + size * (g + size * b)).
 * That is the .cube order and the order gs_voltexture_create() expects for
 * a width=height=depth=size volume (x = red, y = green, z = blue). The
 * filter expands to RGBA (alpha 1) for its GS_RGBA32F/GS_RGBA16F texture. */
std::vector<float> bakeLut(const Model &model, int size = 33);

/* calibrate.py write_cube() text: TITLE (60 chars max) + LUT_3D_SIZE + one
 * "%.6f %.6f %.6f" line per entry, red fastest, '\n' line ends */
std::string cubeText(const Model &model, const std::string &title = "Camera colour calibration", int size = 33);

/* ------------------------------------------------------------ camera advice */

/* calibrate.py _cct() / neutral_cast(): mired shift from D65 (+ = looks
 * warm/orange) and tint % (+ = looks green) of a linear rgb that should be gray */
double cctFromXy(double x, double y);
struct NeutralCast {
	double miredShift = 0.0;
	double tintPercent = 0.0;
};
NeutralCast neutralCast(const Vec3 &linear_rgb);

/* calibrate.py camera_advice()["facts"], rounded the same way.
 * Absent values (no gray patches, no strong colour patches, no white/black
 * patch read) are std::nullopt, mirroring Python's missing keys / None */
struct Facts {
	std::optional<double> exposureStops;          /* round 2; + = too bright */
	std::optional<double> miredShift;             /* round 1; + = too warm */
	std::optional<double> tintPercent;            /* round 1; + = too green */
	std::optional<double> saturationRatio;        /* round 2; 1 = right */
	std::optional<std::array<int, 3>> whitePatch; /* 0..255 of E1 (or D1) */
	std::optional<std::array<int, 3>> blackPatch; /* 0..255 of E6 (or C6) */

	/* camera_advice's `clipped`: encoded white max >= 0.985 (computed from
	 * the unrounded value, so it is stored rather than derived) */
	bool clippedWhite = false;
	/* JSON with calibrate.py's key names: exposure_stops, mired_shift,
	 * tint_percent, saturation_ratio, white_patch, black_patch (null/omitted
	 * when absent), plus "clipped_white" (bool, ours) */
	std::string toJson() const;
	static bool fromJson(const std::string &json, Facts *out);
};

/* One finding, in calibrate.py's tip order. `amount` is the size in the
 * natural unit (stops, mired, percent, ratio). The UI words it plainly */
enum class AdviceKind {
	NoGrays,       /* no gray patches were read */
	WhiteClipped,  /* white patch clips; bring exposure down */
	TooDark,       /* amount = stops (positive) */
	TooBright,     /* amount = stops (positive) */
	TooWarm,       /* looks orange; amount = |mired|; suggestedKelvin set */
	TooCool,       /* looks blue;   amount = |mired|; suggestedKelvin set */
	TintGreen,     /* amount = |tint %| */
	TintMagenta,   /* amount = |tint %| */
	BlacksLifted,  /* black patch reads gray */
	BlacksCrushed, /* black patch crushed to black */
	ColoursMuted,  /* amount = percent less saturated */
	ColoursStrong, /* amount = percent more saturated */
	AlreadyClose   /* nothing to change on the camera */
};
struct AdviceItem {
	AdviceKind kind = AdviceKind::AlreadyClose;
	double amount = 0.0;
	/* White balance: 1e6/(1e6/K + shift) rounded to 50 K, from currentKelvin
	 * or, when unknown, from 5600 K (calibrate.py's example). fromKelvin is
	 * the K it was computed from */
	std::optional<double> suggestedKelvin;
	std::optional<double> fromKelvin;
	/* fromKelvin is the camera's real setting (current_kelvin was given),
	 * not the 5600 K stand-in. Without it the Kelvin numbers are only a
	 * guess and must not be shown to the operator as a target */
	bool kelvinKnown = false;
};
struct Advice {
	Facts facts;
	std::vector<AdviceItem> items; /* empty never: AlreadyClose or NoGrays at least */
	bool flickerHint = false;      /* fps known: suggest a 1/60 shutter (UI wording) */
};
Advice cameraAdvice(const Measured &measured, std::optional<double> current_kelvin = std::nullopt,
		    std::optional<double> fps = std::nullopt);

/* calibrate.py compare(): how well `model` corrects `measured` */
struct Comparison {
	std::optional<double> de; /* mean dE00 after correction, round 2; nullopt if no patches */
	std::optional<double> exposureStops;
	std::optional<double> miredShift;
	std::optional<double> tintPercent;
};
Comparison compare(const Model &model, const Measured &measured);

/* video-color app.py thresholds (SHOT_* defaults) */
struct Thresholds {
	double de = 3.0;
	double stops = 0.33;
	double mired = 10.0;
	double tint = 3.0;
};

/* app.py is_close(): is the camera itself close enough that the correction
 * only fine-tunes? (missing facts count as in range, white >= 251 fails) */
bool isClose(const Facts &facts, const Thresholds &th = Thresholds());

/* app.py shot_compare(): does the main shot's model also work for this
 * shot? Reasons are structured; the UI words them */
enum class ShotNeeds { No, Yes, Unsure };
enum class ShotReasonKind {
	ColoursOff,  /* value = de with the main model */
	Brighter,    /* value = |stops| */
	Darker,      /* value = |stops| */
	Warmer,      /* value = |mired| */
	Cooler,      /* value = |mired| */
	MoreGreen,   /* value = |tint %| */
	MoreMagenta, /* value = |tint %| */
	NoPatches    /* needs == Unsure */
};
struct ShotReason {
	ShotReasonKind kind;
	double value = 0.0;
};
struct ShotVerdict {
	ShotNeeds needs = ShotNeeds::Unsure;
	std::vector<ShotReason> reasons; /* empty when needs == No ("the main model works here") */
	double de = 0.0;
	double mainDe = 0.0;
	double stops = 0.0; /* round 2, this shot minus main */
	double mired = 0.0; /* round 1 */
	double tint = 0.0;  /* round 1 */
};
ShotVerdict shotVerdict(const Model &main_model, const Measured &main_measured, const Measured &measured,
			const Thresholds &th = Thresholds());

/* Measured <-> JSON {"E1":[r,g,b],...} (encoded), for calib_json */
std::string measuredToJson(const Measured &m);
bool measuredFromJson(const std::string &json, Measured *out);

/* Quad <-> JSON [[x,y],[x,y],[x,y],[x,y]] (TL,TR,BR,BL) */
std::string quadToJson(const Quad &q);
bool quadFromJson(const std::string &json, Quad *out);

} // namespace ptzcolor
