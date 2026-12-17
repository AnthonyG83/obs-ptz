/* Automatic framing - tests for src/framing/framing-rules
 *
 * SPDX-License-Identifier: GPLv2
 *
 * Built only with -DENABLE_TESTS=ON; run with ctest. Plain checks, no test
 * framework, no OBS, no Qt. These pin the conventions in
 * framing-rules.hpp (signs, deadband, ambiguity, caps); the rules
 * implementer adds more.
 */
#include "framing/framing-rules.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace ptzframe;

static int failures = 0;
static int checks = 0;
static std::string context;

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

/* A face box centred at (cx, cy) with height h (frame fractions) in a 16:9
 * frame: width = h * 9/16 * 0.8 (faces are a bit taller than wide), eyes at
 * 40% of the box height */
static Face face(double cx, double cy, double h, double score = 0.95)
{
	Face f;
	f.h = (float)h;
	f.w = (float)(h * 9.0 / 16.0 * 0.8);
	f.x = (float)(cx - f.w / 2);
	f.y = (float)(cy - h / 2);
	f.score = (float)score;
	const float ey = f.y + 0.4f * f.h;
	f.landmarks[0] = {f.x + 0.3f * f.w, ey};
	f.landmarks[1] = {f.x + 0.7f * f.w, ey};
	f.landmarks[2] = {f.x + 0.5f * f.w, f.y + 0.6f * f.h};
	f.landmarks[3] = {f.x + 0.35f * f.w, f.y + 0.8f * f.h};
	f.landmarks[4] = {f.x + 0.65f * f.w, f.y + 0.8f * f.h};
	return f;
}

static void test_reference()
{
	RulesParams p;
	context = "reference";
	auto ref = makeReference({face(0.5, 0.35, 0.2)}, 16.0 / 9.0, p);
	CHECK(ref.has_value());
	if (ref) {
		CHECK_NEAR(ref->cx, 0.5, 1e-6);
		CHECK_NEAR(ref->cy, 0.35, 1e-6);
		CHECK_NEAR(ref->h, 0.2, 1e-6);
		CHECK(ref->subjects == 1);
	}
	CHECK(!makeReference({}, 16.0 / 9.0, p).has_value());
	CHECK(!makeReference({face(0.5, 0.35, 0.01)}, 16.0 / 9.0, p).has_value());
	CHECK(!makeReference({face(0.5, 0.35, 0.2, 0.3)}, 16.0 / 9.0, p).has_value());
	/* Two similar faces: a group of 2 */
	auto grp = makeReference({face(0.4, 0.35, 0.2), face(0.6, 0.35, 0.19)}, 16.0 / 9.0, p);
	CHECK(grp && grp->subjects == 2);
	if (grp)
		CHECK_NEAR(grp->group_cx, 0.5, 0.01);
}

static void test_correction_with_reference()
{
	RulesParams p;
	FramingRef ref;
	ref.cx = 0.5;
	ref.cy = 0.35;
	ref.h = 0.2;
	ref.subjects = 1;

	context = "lined up";
	Correction c = computeCorrection({face(0.5, 0.35, 0.2)}, &ref, p);
	CHECK(c.outcome == Outcome::LinedUp);
	CHECK(!c.act);

	context = "inside deadband";
	c = computeCorrection({face(0.48, 0.36, 0.2)}, &ref, p);
	CHECK(c.outcome == Outcome::LinedUp);

	context = "subject left of standard";
	c = computeCorrection({face(0.44, 0.35, 0.2)}, &ref, p);
	CHECK(c.outcome == Outcome::Move);
	CHECK(c.act);
	CHECK_NEAR(c.dx, 0.06, 1e-6); /* the subject must move right */
	CHECK_NEAR(c.dy, 0.0, 1e-6);
	CHECK(c.subject.has_value());

	context = "subject too high";
	c = computeCorrection({face(0.5, 0.25, 0.2)}, &ref, p);
	CHECK(c.outcome == Outcome::Move);
	CHECK_NEAR(c.dy, 0.10, 1e-6); /* the subject must move down */

	context = "subject too small";
	c = computeCorrection({face(0.5, 0.35, 0.16)}, &ref, p);
	CHECK(c.outcome == Outcome::Move);
	CHECK_NEAR(c.zoomRatio, 0.2 / 0.16, 1e-6);

	context = "no face";
	c = computeCorrection({}, &ref, p);
	CHECK(c.outcome == Outcome::NoFace);
	CHECK(!c.act);

	context = "tiny face";
	c = computeCorrection({face(0.5, 0.35, 0.015)}, &ref, p);
	CHECK(c.outcome == Outcome::FaceTooSmall);
	CHECK(!c.act);

	context = "low confidence";
	c = computeCorrection({face(0.44, 0.35, 0.2, 0.5)}, &ref, p);
	CHECK(c.outcome == Outcome::LowConfidence);
	CHECK(!c.act);

	context = "two similar faces, none near the standard";
	c = computeCorrection({face(0.2, 0.35, 0.2), face(0.8, 0.35, 0.2)}, &ref, p);
	CHECK(c.outcome == Outcome::Ambiguous);
	CHECK(!c.act);

	context = "two similar faces, one at the standard";
	c = computeCorrection({face(0.2, 0.35, 0.2), face(0.46, 0.35, 0.2)}, &ref, p);
	CHECK(c.outcome == Outcome::Move);
	CHECK_NEAR(c.dx, 0.04, 1e-6);

	context = "small background face is ignored";
	c = computeCorrection({face(0.44, 0.35, 0.2), face(0.9, 0.5, 0.05)}, &ref, p);
	CHECK(c.outcome == Outcome::Move);
	CHECK_NEAR(c.dx, 0.06, 1e-6);
}

static void test_general_rules()
{
	RulesParams p;
	context = "general: off-centre";
	Correction c = computeCorrection({face(0.3, 0.4, 0.2)}, nullptr, p);
	CHECK(c.outcome == Outcome::Move);
	CHECK_NEAR(c.dx, 0.2, 0.005);

	context = "general: eyes on the upper third";
	/* eyes at y + 0.4h = cy - 0.1h; want 1/3 */
	const double h = 0.2, cy = 1.0 / 3.0 + 0.1 * h;
	c = computeCorrection({face(0.5, cy, h)}, nullptr, p);
	CHECK(c.outcome == Outcome::LinedUp);

	context = "general: no face";
	c = computeCorrection({}, nullptr, p);
	CHECK(c.outcome == Outcome::NoFace);
}

static void test_units_and_steps()
{
	RulesParams p;
	context = "probe";
	auto s = learnFromProbe(1000, 50, 0, -0.05, 0.0);
	CHECK(s.has_value());
	if (s) {
		CHECK(s->zoom == 1000);
		CHECK_NEAR(s->pan_per_frac, -1000.0, 1e-6);
	}
	CHECK(!learnFromProbe(1000, 50, 0, 0.002, 0.0).has_value());

	context = "units model";
	UnitsModel m;
	CHECK(!m.at(0).has_value());
	m.add({0, 1000.0, 600.0});
	auto u = m.at(0);
	CHECK(u.has_value());
	if (u)
		CHECK_NEAR(u->pan_per_frac, 1000.0, 1e-6);
	CHECK(!m.at(8000).has_value()); /* too far from the only sample */

	context = "step";
	Correction c;
	c.dx = 0.06;
	c.dy = 0.0;
	c.zoomRatio = 1.0;
	c.act = true;
	c.outcome = Outcome::Move;
	RawPosition start{100, 50, 0, true};
	UnitsSample units{0, 1000.0, 600.0};
	auto st = planStep(c, start, start, units, 0.0, p);
	CHECK(st.has_value());
	if (st) {
		CHECK(st->move_pantilt);
		CHECK(!st->move_zoom);
		CHECK(st->target.pan == 100 + 36); /* 0.6 x 0.06 x 1000 */
		CHECK(st->target.tilt == 50);
		CHECK(!st->clamped);
	}

	context = "step capped";
	RawPosition cur{190, 50, 0, true}; /* already +90 of the +100 allowed */
	st = planStep(c, cur, start, units, 0.0, p);
	CHECK(st.has_value());
	if (st) {
		CHECK(st->target.pan == 200);
		CHECK(st->clamped);
	}
	RawPosition at_cap{200, 50, 0, true};
	CHECK(!planStep(c, at_cap, start, units, 0.0, p).has_value());
}

/* ------------------------------------------------------------------ more */

static FramingRef singleRef(double cx = 0.5, double cy = 0.35, double h = 0.2)
{
	FramingRef r;
	r.cx = cx;
	r.cy = cy;
	r.h = h;
	r.subjects = 1;
	r.group_cx = cx;
	r.group_cy = cy;
	r.group_w = h * 9.0 / 16.0 * 0.8;
	return r;
}

static void test_deadband_edges()
{
	RulesParams p;
	const FramingRef ref = singleRef();
	context = "deadband: just inside";
	Correction c = computeCorrection({face(0.5 - 0.028, 0.35 + 0.028, 0.2)}, &ref, p);
	CHECK(c.outcome == Outcome::LinedUp);
	CHECK(c.dx == 0.0 && c.dy == 0.0 && c.zoomRatio == 1.0);

	context = "deadband: just outside";
	c = computeCorrection({face(0.5 - 0.032, 0.35, 0.2)}, &ref, p);
	CHECK(c.outcome == Outcome::Move);
	CHECK_NEAR(c.dx, 0.032, 1e-6);
	CHECK(c.dy == 0.0); /* the axis inside the deadband is left alone */

	context = "zoom deadband: inside";
	c = computeCorrection({face(0.5, 0.35, 0.2 / 1.07)}, &ref, p);
	CHECK(c.outcome == Outcome::LinedUp);
	CHECK(c.zoomRatio == 1.0);

	context = "zoom deadband: outside, too big";
	c = computeCorrection({face(0.5, 0.35, 0.2 * 1.12)}, &ref, p);
	CHECK(c.outcome == Outcome::Move);
	CHECK(c.zoomRatio < 1.0);
	CHECK_NEAR(c.zoomRatio, 1.0 / 1.12, 1e-5);
	CHECK(!c.reason.empty());

	context = "custom deadband";
	RulesParams wide = p;
	wide.deadband = 0.1;
	c = computeCorrection({face(0.42, 0.35, 0.2)}, &ref, wide);
	CHECK(c.outcome == Outcome::LinedUp);
}

static void test_edge_and_tiny_faces()
{
	RulesParams p;
	const FramingRef ref = singleRef();

	context = "face cut by the left edge: no zoom in";
	/* the detector box is partly outside (x < 0) and looks small */
	Face cut = face(0.03, 0.35, 0.15);
	CHECK(cut.x < 0.0f);
	Correction c = computeCorrection({cut}, &ref, p);
	CHECK(c.outcome == Outcome::Move);
	CHECK(c.dx > 0.4); /* move it well right */
	CHECK(c.zoomRatio == 1.0);

	context = "face cut by the right edge, too big: zoom out allowed";
	Face big = face(0.98, 0.35, 0.3);
	c = computeCorrection({big}, &ref, p);
	CHECK(c.outcome == Outcome::Move);
	CHECK(c.dx < 0.0);
	CHECK(c.zoomRatio < 1.0);

	context = "only tiny faces";
	c = computeCorrection({face(0.3, 0.3, 0.015), face(0.6, 0.3, 0.012)}, &ref, p);
	CHECK(c.outcome == Outcome::FaceTooSmall);
	CHECK(!c.act);
	c = computeCorrection({face(0.3, 0.3, 0.015)}, nullptr, p);
	CHECK(c.outcome == Outcome::FaceTooSmall);

	context = "tiny face next to the subject is ignored";
	c = computeCorrection({face(0.45, 0.35, 0.2), face(0.47, 0.30, 0.015)}, &ref, p);
	CHECK(c.outcome == Outcome::Move);
	CHECK_NEAR(c.dx, 0.05, 1e-6);

	context = "non-finite / empty boxes are ignored";
	Face bad = face(0.5, 0.35, 0.2);
	bad.x = std::nanf("");
	Face zero;
	c = computeCorrection({bad, zero}, &ref, p);
	CHECK(c.outcome == Outcome::NoFace);
	c = computeCorrection({bad, face(0.44, 0.35, 0.2)}, &ref, p);
	CHECK(c.outcome == Outcome::Move);
	CHECK_NEAR(c.dx, 0.06, 1e-6);

	context = "different-size face at the standard spot is not the subject";
	/* a much smaller face sits on the standard; the real (similar-size)
	 * subject is off to the side: it is the only candidate -> used */
	c = computeCorrection({face(0.4, 0.35, 0.2), face(0.5, 0.35, 0.06)}, &ref, p);
	CHECK(c.outcome == Outcome::Move);
	CHECK_NEAR(c.dx, 0.1, 1e-6);
}

static void test_multiple_faces()
{
	RulesParams p;
	const FramingRef ref = singleRef();

	context = "two faces equally near the standard";
	Correction c = computeCorrection({face(0.44, 0.35, 0.2), face(0.56, 0.35, 0.2)}, &ref, p);
	CHECK(c.outcome == Outcome::Ambiguous);
	CHECK(!c.act);

	context = "one clearly nearer the standard";
	c = computeCorrection({face(0.465, 0.35, 0.2), face(0.62, 0.35, 0.2)}, &ref, p);
	CHECK(c.outcome == Outcome::Move);
	CHECK_NEAR(c.dx, 0.035, 1e-6);

	context = "low-confidence subject near the standard";
	c = computeCorrection({face(0.45, 0.35, 0.2, 0.6)}, &ref, p);
	CHECK(c.outcome == Outcome::LowConfidence);

	context = "general rules: a pair is centred as a group";
	c = computeCorrection({face(0.2, 0.4, 0.2), face(0.4, 0.4, 0.2)}, nullptr, p);
	CHECK(c.outcome == Outcome::Move);
	CHECK_NEAR(c.dx, 0.2, 0.005); /* group centre 0.3 -> 0.5 */
	CHECK(c.subject.has_value());
	if (c.subject)
		CHECK(c.subject->w > 0.25f); /* the group box */

	context = "general rules: centred group is lined up horizontally";
	const double h = 0.2, cy = 1.0 / 3.0 + 0.1 * h;
	c = computeCorrection({face(0.4, cy, h), face(0.6, cy, h)}, nullptr, p);
	CHECK(c.outcome == Outcome::LinedUp);
}

static void test_group_reference()
{
	RulesParams p;
	auto ref = makeReference({face(0.4, 0.35, 0.2), face(0.6, 0.35, 0.2)}, 16.0 / 9.0, p);
	CHECK(ref.has_value());
	if (!ref)
		return;
	context = "group: lined up";
	Correction c = computeCorrection({face(0.4, 0.35, 0.2), face(0.6, 0.35, 0.2)}, &*ref, p);
	CHECK(c.outcome == Outcome::LinedUp);

	context = "group: shifted left";
	c = computeCorrection({face(0.34, 0.35, 0.2), face(0.54, 0.35, 0.2)}, &*ref, p);
	CHECK(c.outcome == Outcome::Move);
	CHECK_NEAR(c.dx, 0.06, 1e-5);
	CHECK(c.zoomRatio == 1.0);

	context = "group: spread wider (zoomed in too far)";
	c = computeCorrection({face(0.35, 0.35, 0.22), face(0.65, 0.35, 0.22)}, &*ref, p);
	CHECK(c.outcome == Outcome::Move);
	CHECK(c.zoomRatio < 1.0);
	CHECK(c.dx == 0.0);

	context = "group: one extra person: centre only, no zoom";
	c = computeCorrection({face(0.3, 0.35, 0.2), face(0.5, 0.35, 0.2), face(0.7, 0.35, 0.2)}, &*ref, p);
	CHECK(c.outcome == Outcome::LinedUp || (c.outcome == Outcome::Move && c.zoomRatio == 1.0));

	context = "group: only one face left";
	c = computeCorrection({face(0.4, 0.35, 0.2)}, &*ref, p);
	CHECK(c.outcome == Outcome::Ambiguous);
	CHECK(!c.act);

	context = "group: far more people than saved";
	c = computeCorrection({face(0.1, 0.35, 0.2), face(0.3, 0.35, 0.2), face(0.5, 0.35, 0.2), face(0.7, 0.35, 0.2),
			       face(0.9, 0.35, 0.2)},
			      &*ref, p);
	CHECK(c.outcome == Outcome::Ambiguous);
}

static void test_general_headroom_and_edges()
{
	RulesParams p;
	context = "general: head cut at the top";
	Face top = face(0.5, 0.08, 0.2); /* box top at -0.02 */
	Correction c = computeCorrection({top}, nullptr, p);
	CHECK(c.outcome == Outcome::Move);
	CHECK(c.dy > 0.0); /* the subject must move down */
	CHECK(c.zoomRatio == 1.0);

	context = "general: headroom wins over the eye line for a big face";
	/* h = 0.5: eyes on 1/3 would put the head top above the frame */
	c = computeCorrection({face(0.5, 0.45, 0.5)}, nullptr, p);
	CHECK(c.subject.has_value());
	{
		const double new_top = 0.45 + c.dy - 0.5 / 2 - p.head_extra * 0.5;
		CHECK(new_top >= p.min_headroom - 1e-6);
	}

	context = "general: subject too big to fit: zoom out";
	c = computeCorrection({face(0.5, 0.5, 0.9)}, nullptr, p);
	CHECK(c.outcome == Outcome::Move);
	CHECK(c.zoomRatio < 1.0);

	context = "general: never zooms in";
	c = computeCorrection({face(0.5, 0.4, 0.05)}, nullptr, p);
	CHECK(c.zoomRatio <= 1.0);

	context = "general: subject too low moves up";
	c = computeCorrection({face(0.5, 0.7, 0.2)}, nullptr, p);
	CHECK(c.outcome == Outcome::Move);
	CHECK(c.dy < 0.0);

	context = "general: low confidence";
	c = computeCorrection({face(0.3, 0.4, 0.2, 0.5)}, nullptr, p);
	CHECK(c.outcome == Outcome::LowConfidence);
}

static void test_flipped_picture()
{
	/* computeCorrection works in picture space: a mirrored picture just
	 * mirrors the error. The camera sign lives in the learned units */
	RulesParams p;
	FramingRef ref = singleRef(0.6, 0.35, 0.2);
	FramingRef mref = singleRef(0.4, 0.65, 0.2); /* same standard, mirrored + flipped */
	context = "flip: mirrored error";
	Correction a = computeCorrection({face(0.52, 0.30, 0.2)}, &ref, p);
	Correction b = computeCorrection({face(0.48, 0.70, 0.2)}, &mref, p);
	CHECK(a.outcome == Outcome::Move && b.outcome == Outcome::Move);
	CHECK_NEAR(a.dx, -b.dx, 1e-6);
	CHECK_NEAR(a.dy, -b.dy, 1e-6);

	context = "flip: probe learns a negative sign";
	auto s = learnFromProbe(0, 40, 24, -0.04, -0.04);
	CHECK(s.has_value());
	if (s) {
		CHECK(s->pan_per_frac < 0.0);
		CHECK(s->tilt_per_frac < 0.0);
	}

	context = "flip: the newest sign replaces the old ones";
	UnitsModel m;
	m.add({0, 1000.0, 600.0});
	m.add({2000, 500.0, 300.0});
	m.add({0, -1000.0, 0.0}); /* pan only, flipped */
	auto u = m.at(0);
	CHECK(u.has_value());
	if (u) {
		CHECK(u->pan_per_frac < 0.0);
		CHECK(u->tilt_per_frac > 0.0); /* tilt untouched */
	}
	auto u2 = m.at(2000);
	CHECK(u2.has_value());
	if (u2)
		CHECK(u2->pan_per_frac <= 0.0); /* the old positive pan is gone */
}

static void test_units_learning()
{
	context = "probe: outliers";
	CHECK(!learnFromProbe(0, 0, 0, 0.05, 0.05).has_value());  /* nothing moved */
	CHECK(!learnFromProbe(0, 40, 0, 0.6, 0.0).has_value());   /* another face matched */
	CHECK(!learnFromProbe(0, 40, 0, 0.04, 0.05).has_value()); /* the subject moved itself */
	CHECK(!learnFromProbe(0, 1, 0, 0.4, 0.0).has_value());    /* < kMinUnitsPerFrac */
	CHECK(!learnFromProbe(0, 40, 0, std::nan(""), 0.0).has_value());
	CHECK(!learnFromProbe(0, 0, 30, 0.0, 0.005).has_value()); /* too small to measure */
	auto t = learnFromProbe(500, 0, 30, 0.001, 0.05);
	CHECK(t.has_value());
	if (t) {
		CHECK(t->pan_per_frac == 0.0);
		CHECK_NEAR(t->tilt_per_frac, 600.0, 1e-6);
	}

	context = "zoom per log";
	auto z = learnZoomPerLog(500, std::exp(0.1));
	CHECK(z.has_value());
	if (z)
		CHECK_NEAR(*z, 5000.0, 1e-6);
	CHECK(!learnZoomPerLog(500, 1.01).has_value());
	CHECK(!learnZoomPerLog(0, 1.5).has_value());
	CHECK(!learnZoomPerLog(500, -1.0).has_value());

	context = "units model: interpolation in log space";
	UnitsModel m;
	m.add({0, 1000.0, 600.0});
	m.add({1000, 250.0, 150.0});
	auto u = m.at(500);
	CHECK(u.has_value());
	if (u) {
		CHECK_NEAR(u->pan_per_frac, 500.0, 1e-6);
		CHECK_NEAR(u->tilt_per_frac, 300.0, 1e-6);
	}
	context = "units model: merge nearby samples";
	m.add({100, 900.0, 0.0});
	CHECK(m.samples().size() == 2);
	context = "units model: rejects junk";
	m.add({3000, std::nan(""), 1.0});
	m.add({3000, 1e9, 0.0});
	CHECK(m.samples().size() == 2);
	context = "units model: extrapolation with zoom_per_log";
	UnitsModel e;
	e.zoom_per_log = 1000.0;
	e.add({0, 1000.0, 600.0});
	auto ue = e.at(500);
	CHECK(ue.has_value());
	if (ue)
		CHECK_NEAR(ue->pan_per_frac, 1000.0 * std::exp(-0.5), 1e-3);
	context = "units model: consistency";
	CHECK(m.consistent({0, 1200.0, 500.0}));
	CHECK(!m.consistent({0, 5000.0, 600.0}));
	CHECK(m.consistent({0, -1000.0, 0.0})); /* sign change is not judged here */
	CHECK(UnitsModel().consistent({0, 1.0e4, 0.0}));
}

static void test_caps()
{
	RulesParams p;
	UnitsSample units{0, -1000.0, 600.0};
	RawPosition start{0, 0, 2000, true};
	Correction c;
	c.act = true;
	c.outcome = Outcome::Move;

	context = "cap: negative units, large error";
	c.dx = 0.4; /* far more than the 10% allowed */
	c.dy = -0.4;
	RawPosition cur = start;
	for (int i = 0; i < 20; i++) {
		auto st = planStep(c, cur, start, units, 0.0, p);
		if (!st)
			break;
		cur = st->target;
		CHECK(std::abs(cur.pan - start.pan) <= 100);
		CHECK(std::abs(cur.tilt - start.tilt) <= 60);
	}
	CHECK(cur.pan == -100);
	CHECK(cur.tilt == -60);
	CHECK(!planStep(c, cur, start, units, 0.0, p).has_value());

	context = "cap: past the cap, moving back is allowed";
	RawPosition past{-150, 0, 2000, true};
	c.dx = -0.05; /* subject must go left: with negative units pan increases */
	c.dy = 0.0;
	auto back = planStep(c, past, start, units, 0.0, p);
	CHECK(back.has_value());
	if (back)
		CHECK(back->target.pan > past.pan);
	c.dx = 0.05;
	CHECK(!planStep(c, past, start, units, 0.0, p).has_value());

	context = "cap: zoom";
	c.dx = 0.0;
	c.zoomRatio = 2.0;
	cur = start;
	for (int i = 0; i < 20; i++) {
		auto st = planStep(c, cur, start, units, 5000.0, p);
		if (!st)
			break;
		cur = st->target;
	}
	CHECK(std::exp((double)(cur.zoom - start.zoom) / 5000.0) <= 1.15 + 1e-3);
	CHECK(cur.zoom > start.zoom);

	context = "zoom: no zoom without zoom_per_log or has_zoom";
	c.zoomRatio = 1.3;
	CHECK(!planStep(c, start, start, units, 0.0, p).has_value());
	RawPosition nz{0, 0, 0, false};
	CHECK(!planStep(c, nz, nz, units, 5000.0, p).has_value());

	context = "unknown axis is not moved";
	c.zoomRatio = 1.0;
	c.dx = 0.05;
	c.dy = 0.05;
	auto st = planStep(c, start, start, UnitsSample{0, 0.0, 600.0}, 0.0, p);
	CHECK(st.has_value());
	if (st) {
		CHECK(st->target.pan == start.pan);
		CHECK(st->target.tilt != start.tilt);
	}

	context = "tele: at least one unit";
	c.dx = 0.04;
	c.dy = 0.0;
	st = planStep(c, start, start, UnitsSample{0, 30.0, 0.0}, 0.0, p);
	CHECK(st.has_value());
	if (st)
		CHECK(st->target.pan == 1);

	context = "not a move";
	Correction lined;
	lined.outcome = Outcome::LinedUp;
	CHECK(!planStep(lined, start, start, units, 0.0, p).has_value());
}

/* ------------------------------------------------- convergence simulation */

/* A pretend camera. The subject's picture position follows
 *   cx = 0.5 + (pan - subj_pan) / Upan(zoom),  Upan(z) = upan0 * exp(-z / zpl)
 * (zoom acts about the frame centre), size h = h0 * exp(z / zpl). Moves are
 * exact; detections jitter by a small deterministic amount. */
struct SimCamera {
	double upan0 = 1000.0, utilt0 = 600.0, zpl = 4000.0;
	double subj_pan = 0.0, subj_tilt = 0.0, h0 = 0.2;
	RawPosition pos{0, 0, 0, true};
	unsigned seed = 1;
	double jitter = 0.002;

	double noise()
	{
		seed = seed * 1103515245u + 12345u;
		return ((double)((seed >> 8) & 0xffff) / 65535.0 - 0.5) * 2.0 * jitter;
	}
	double upan() const { return upan0 * std::exp(-pos.zoom / zpl); }
	double utilt() const { return utilt0 * std::exp(-pos.zoom / zpl); }
	std::vector<Face> detect()
	{
		const double cx = 0.5 + (pos.pan - subj_pan) / upan() + noise();
		const double cy = 0.5 + (pos.tilt - subj_tilt) / utilt() + noise();
		const double h = h0 * std::exp(pos.zoom / zpl) * (1.0 + noise());
		return {face(cx, cy, h)};
	}
};

struct SimResult {
	LoopNext end = LoopNext::Step;
	int steps = 0;
	bool overCap = false;
	bool oscillated = false;
	Correction last;
};

/* What the controller does for one shot, minus the timers */
static SimResult runShot(SimCamera &cam, UnitsModel &model, const FramingRef *ref, const RulesParams &p)
{
	SimResult r;
	LoopState st;
	loopBegin(st, cam.pos);
	const RawPosition start = cam.pos;
	double cap_pan = 0.0, cap_tilt = 0.0;
	double prev_dx = 0.0, prev_dy = 0.0;
	for (int guard = 0; guard < 20; guard++) {
		Correction c = computeCorrection(cam.detect(), ref, p);
		if (st.moved) {
			if (auto u = loopLearnUnits(st, c, cam.pos)) {
				if (model.consistent(*u))
					model.add(*u);
			}
			if (auto z = loopLearnZoom(st, c, cam.pos))
				model.zoom_per_log = *z;
		}
		/* oscillation: a non-deadbanded error that changed sign */
		if ((prev_dx != 0.0 && c.dx != 0.0 && (prev_dx > 0) != (c.dx > 0)) ||
		    (prev_dy != 0.0 && c.dy != 0.0 && (prev_dy > 0) != (c.dy > 0)))
			r.oscillated = true;
		prev_dx = c.dx;
		prev_dy = c.dy;
		r.last = c;
		LoopNext next = loopNext(st, c, p);
		if (next != LoopNext::Step) {
			r.end = next;
			break;
		}
		auto units = model.at(cam.pos.zoom);
		if (!units) {
			/* calibrated probe: a small move in the direction of the error
			 * with a guess, counted against the caps like any move */
			const RawPosition before = cam.pos;
			const Correction pc = c;
			const int dpan = c.dx >= 0 ? 40 : -40;
			const int dtilt = c.dy >= 0 ? 24 : -24;
			cam.pos.pan += dpan;
			cam.pos.tilt += dtilt;
			Correction after = computeCorrection(cam.detect(), ref, p);
			if (!pc.subject || !after.subject)
				break;
			auto s = learnFromProbe(cam.pos.zoom, dpan, dtilt, after.subject->cx() - pc.subject->cx(),
						after.subject->cy() - pc.subject->cy());
			if (!s)
				break;
			model.add(*s);
			(void)before;
			/* the probe is a measurement, not a correction: it may
			 * overshoot when the true units are small */
			prev_dx = prev_dy = 0.0;
			continue;
		}
		const double zpl = model.zoom_per_log != 0.0 ? model.zoom_per_log : kDefaultViscaZoomPerLog;
		auto plan = planStep(c, cam.pos, start, *units, zpl, p);
		if (!plan) {
			r.end = LoopNext::IterationsUsed;
			break;
		}
		cap_pan = std::max(cap_pan, p.max_pan_frac * std::fabs(units->pan_per_frac) + 1.0);
		cap_tilt = std::max(cap_tilt, p.max_tilt_frac * std::fabs(units->tilt_per_frac) + 1.0);
		loopMoved(st, c, cam.pos, plan->target);
		cam.pos = plan->target;
		r.steps++;
		if (std::abs(cam.pos.pan - start.pan) > cap_pan || std::abs(cam.pos.tilt - start.tilt) > cap_tilt ||
		    std::exp(std::fabs((double)(cam.pos.zoom - start.zoom)) / zpl) > 1.0 + p.max_zoom_change + 1e-3)
			r.overCap = true;
	}
	return r;
}

static void test_convergence()
{
	RulesParams p;
	const FramingRef ref = singleRef();
	int converged = 0, total = 0;
	/* true units differ from any guess; both signs (mirrored/flipped
	 * cameras); several start errors inside the caps */
	const double signs[4][2] = {{1, 1}, {-1, 1}, {1, -1}, {-1, -1}};
	const double offs[5][2] = {{0.06, 0.0}, {-0.08, 0.05}, {0.04, -0.07}, {0.09, 0.09}, {-0.05, -0.04}};
	const double scales[3] = {0.4, 1.0, 2.5};
	for (const auto &sg : signs) {
		for (const auto &of : offs) {
			for (double sc : scales) {
				SimCamera cam;
				cam.upan0 = 1000.0 * sc * sg[0];
				cam.utilt0 = 600.0 * sc * sg[1];
				cam.seed = (unsigned)(total * 7919 + 3);
				/* subject offset so that it shows at 0.5 + of (fraction) */
				cam.subj_pan = -of[0] * cam.upan0;
				cam.subj_tilt = (0.15 - of[1]) * cam.utilt0; /* standard cy = 0.35 */
				UnitsModel model;                            /* nothing learned: probe first */
				char buf[128];
				std::snprintf(buf, sizeof(buf), "converge sign %+g/%+g off %+.2f/%+.2f scale %.1f",
					      sg[0], sg[1], of[0], of[1], sc);
				context = buf;
				SimResult r = runShot(cam, model, &ref, p);
				total++;
				CHECK(r.end == LoopNext::LinedUp);
				CHECK(r.steps <= p.max_iterations);
				CHECK(!r.overCap);
				CHECK(!r.oscillated);
				if (r.end == LoopNext::LinedUp)
					converged++;

				/* a second shot with the learned units: no probe, few steps */
				cam.pos = {0, 0, 0, true};
				SimResult r2 = runShot(cam, model, &ref, p);
				CHECK(r2.end == LoopNext::LinedUp);
				CHECK(r2.steps <= 3);
				CHECK(!r2.overCap);
				CHECK(!r2.oscillated);
			}
		}
	}
	context = "convergence summary";
	CHECK(converged == total);

	context = "converge: wrong learned units (2x off) still converge";
	{
		SimCamera cam;
		cam.subj_pan = -0.08 * cam.upan0;
		cam.subj_tilt = (0.15 - 0.06) * cam.utilt0;
		UnitsModel model;
		model.add({0, 2000.0, 1200.0});
		SimResult r = runShot(cam, model, &ref, p);
		CHECK(r.end == LoopNext::LinedUp);
		CHECK(r.steps <= p.max_iterations);
		CHECK(!r.overCap);
		CHECK(!r.oscillated);
	}

	context = "converge: zoom and position together";
	{
		SimCamera cam;
		cam.h0 = 0.2 / 1.12; /* subject 12% too small */
		cam.subj_pan = -0.06 * cam.upan0;
		cam.subj_tilt = 0.15 * cam.utilt0;
		UnitsModel model;
		model.add({0, 1000.0, 600.0});
		model.zoom_per_log = kDefaultViscaZoomPerLog; /* true is 4000 */
		SimResult r = runShot(cam, model, &ref, p);
		CHECK(r.end == LoopNext::LinedUp);
		CHECK(r.steps <= p.max_iterations);
		CHECK(!r.overCap);
		CHECK(!r.oscillated);
		CHECK(cam.pos.zoom > 0);
	}

	context = "error beyond the caps: stops at the cap, never past it";
	{
		SimCamera cam;
		cam.subj_pan = -0.3 * cam.upan0; /* 30% off, cap is 10% */
		cam.subj_tilt = 0.15 * cam.utilt0;
		UnitsModel model;
		model.add({0, 1000.0, 600.0});
		SimResult r = runShot(cam, model, &ref, p);
		CHECK(r.end != LoopNext::LinedUp);
		CHECK(!r.overCap);
		CHECK(std::abs(cam.pos.pan) <= 101);
	}

	context = "wrong sign learned (picture flipped since): WrongWay";
	{
		SimCamera cam;
		cam.upan0 = -1000.0; /* the camera is mirrored now */
		cam.subj_pan = -0.08 * cam.upan0;
		cam.subj_tilt = 0.15 * cam.utilt0;
		UnitsModel model;
		model.add({0, 1000.0, 600.0}); /* learned before the flip */
		SimResult r = runShot(cam, model, &ref, p);
		CHECK(r.end == LoopNext::WrongWay);
		CHECK(r.steps == 1);
		CHECK(!r.overCap);
		/* the controller forgets the units; the next shot probes again */
		model.clear();
		cam.pos = {0, 0, 0, true};
		SimResult r2 = runShot(cam, model, &ref, p);
		CHECK(r2.end == LoopNext::LinedUp);
		CHECK(!r2.oscillated);
	}

	context = "no face during the shot: left as it is";
	{
		LoopState st;
		loopBegin(st, {0, 0, 0, true});
		Correction none = computeCorrection({}, &ref, p);
		CHECK(loopNext(st, none, p) == LoopNext::LeftAsIs);
	}
}

static void test_loop_helpers()
{
	RulesParams p;
	context = "loop: iteration cap";
	LoopState st;
	loopBegin(st, {0, 0, 0, true});
	Correction c;
	c.act = true;
	c.outcome = Outcome::Move;
	c.dx = 0.2;
	double dx = 0.2;
	for (int i = 0; i < p.max_iterations; i++) {
		c.dx = dx;
		CHECK(loopNext(st, c, p) == LoopNext::Step);
		loopMoved(st, c, {i * 10, 0, 0, true}, {i * 10 + 10, 0, 0, true});
		dx *= 0.5; /* improving */
	}
	c.dx = dx;
	CHECK(loopNext(st, c, p) == LoopNext::IterationsUsed);

	context = "loop: not improving";
	loopBegin(st, {0, 0, 0, true});
	c.dx = 0.1;
	c.subject.reset();
	CHECK(loopNext(st, c, p) == LoopNext::Step);
	loopMoved(st, c, {0, 0, 0, true}, {10, 0, 0, true});
	c.dx = 0.098;
	CHECK(loopNext(st, c, p) == LoopNext::Step);
	loopMoved(st, c, {10, 0, 0, true}, {20, 0, 0, true});
	c.dx = 0.097;
	CHECK(loopNext(st, c, p) == LoopNext::NotImproving);

	context = "loop: lined up";
	Correction ok;
	ok.outcome = Outcome::LinedUp;
	CHECK(loopNext(st, ok, p) == LoopNext::LinedUp);

	context = "settled";
	CHECK(positionSettled({1, 2, 3, true}, {1, 2, 3, true}));
	CHECK(!positionSettled({1, 2, 3, true}, {1, 2, 5, true}));
	CHECK(positionSettled({1, 2, 3, true}, {1, 2, 5, true}, 2));
	CHECK(positionSettled({1, 2, 0, false}, {1, 2, 9, false}));
	CHECK(!positionSettled({1, 2, 0, false}, {1, 2, 0, true}));

	context = "names";
	CHECK(std::string(loopNextName(LoopNext::WrongWay)) == "wrong_way");
	CHECK(std::string(outcomeName(Outcome::Ambiguous)) == "ambiguous");
	CHECK_NEAR(correctionError(c), 0.097, 1e-9);
}

int main()
{
	test_reference();
	test_correction_with_reference();
	test_general_rules();
	test_units_and_steps();
	test_deadband_edges();
	test_edge_and_tiny_faces();
	test_multiple_faces();
	test_group_reference();
	test_general_headroom_and_edges();
	test_flipped_picture();
	test_units_learning();
	test_caps();
	test_convergence();
	test_loop_helpers();
	std::printf("%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
