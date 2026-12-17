/* Automatic framing - framing standards and the correction maths
 *
 * SPDX-License-Identifier: GPLv2
 *
 * Pure C++17 (no OBS, no Qt). See framing-rules.hpp for the binding
 * conventions: fractions of the frame, dx/dy = where the SUBJECT must move,
 * zoomRatio = desired / current size, signed learned units.
 */
#include "framing/framing-rules.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>

namespace ptzframe {

namespace {

bool finiteFace(const Face &f)
{
	return std::isfinite(f.x) && std::isfinite(f.y) && std::isfinite(f.w) && std::isfinite(f.h) &&
	       std::isfinite(f.score) && f.w > 0.0f && f.h > 0.0f;
}

bool cutByEdge(const Face &f)
{
	return f.x < 0.0f || f.y < 0.0f || f.x + f.w > 1.0f || f.y + f.h > 1.0f;
}

/* Eye line of a face: the landmarks when they look valid, else the usual
 * place (40% down the box) */
double eyeLine(const Face &f)
{
	const double e = f.eyeY();
	const bool have = !(f.landmarks[0].x == 0.0f && f.landmarks[0].y == 0.0f && f.landmarks[1].x == 0.0f &&
			    f.landmarks[1].y == 0.0f);
	if (have && std::isfinite(e) && e >= f.y && e <= f.y + f.h)
		return e;
	return f.y + 0.4 * f.h;
}

double sizeSimilarity(const Face &a, const Face &b)
{
	const double lo = std::min(a.h, b.h), hi = std::max(a.h, b.h);
	return hi > 0.0 ? lo / hi : 0.0;
}

const Face *largestFace(const std::vector<Face> &faces)
{
	const Face *best = nullptr;
	for (const Face &f : faces) {
		if (!finiteFace(f))
			continue;
		if (!best || f.h > best->h || (f.h == best->h && f.score > best->score))
			best = &f;
	}
	return best;
}

/* Faces that count as subjects next to `main`: similar size, not tiny */
std::vector<const Face *> similarFaces(const std::vector<Face> &faces, const Face &main, const RulesParams &p)
{
	std::vector<const Face *> out;
	for (const Face &f : faces) {
		if (!finiteFace(f))
			continue;
		if (f.h >= p.min_face_h && f.h >= p.similar_size * main.h)
			out.push_back(&f);
	}
	return out;
}

/* A Face that is the box around `members` (score/landmarks of main) */
Face groupBox(const std::vector<const Face *> &members, const Face &main)
{
	double x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
	for (const Face *f : members) {
		x0 = std::min(x0, (double)f->x);
		y0 = std::min(y0, (double)f->y);
		x1 = std::max(x1, (double)(f->x + f->w));
		y1 = std::max(y1, (double)(f->y + f->h));
	}
	Face g = main;
	g.x = (float)x0;
	g.y = (float)y0;
	g.w = (float)(x1 - x0);
	g.h = (float)(y1 - y0);
	return g;
}

double pct(double v)
{
	return std::fabs(v) * 100.0;
}

/* Deadband, outcome and the log reason */
void finish(Correction &c, const char *what, const char *against, const RulesParams &p)
{
	if (!std::isfinite(c.dx))
		c.dx = 0.0;
	if (!std::isfinite(c.dy))
		c.dy = 0.0;
	if (!std::isfinite(c.zoomRatio) || c.zoomRatio <= 0.0)
		c.zoomRatio = 1.0;
	if (std::fabs(c.dx) < p.deadband)
		c.dx = 0.0;
	if (std::fabs(c.dy) < p.deadband)
		c.dy = 0.0;
	if (std::fabs(c.zoomRatio - 1.0) < p.zoom_deadband)
		c.zoomRatio = 1.0;
	c.act = c.dx != 0.0 || c.dy != 0.0 || c.zoomRatio != 1.0;
	c.outcome = c.act ? Outcome::Move : Outcome::LinedUp;

	if (!c.act) {
		char buf[96];
		std::snprintf(buf, sizeof(buf), "%s lined up with %s", what, against);
		c.reason = buf;
		return;
	}
	std::string r = what;
	bool first = true;
	char buf[96];
	auto part = [&](const char *text) {
		r += first ? " " : ", ";
		r += text;
		first = false;
	};
	if (c.dx != 0.0) {
		/* the subject must move right = it is LEFT of where it should be */
		std::snprintf(buf, sizeof(buf), "%.0f%% %s", pct(c.dx), c.dx > 0 ? "left" : "right");
		part(buf);
	}
	if (c.dy != 0.0) {
		std::snprintf(buf, sizeof(buf), "%.0f%% too %s", pct(c.dy), c.dy > 0 ? "high" : "low");
		part(buf);
	}
	if (c.zoomRatio != 1.0) {
		std::snprintf(buf, sizeof(buf), "%.0f%% too %s", pct(c.zoomRatio - 1.0),
			      c.zoomRatio > 1.0 ? "small" : "big");
		part(buf);
	}
	r += " (";
	r += against;
	r += ")";
	c.reason = r;
}

Correction refuse(Outcome o, const char *reason, const Face *subject)
{
	Correction c;
	c.outcome = o;
	c.act = false;
	c.reason = reason;
	if (subject)
		c.subject = *subject;
	return c;
}

/* Target centre-y (post-zoom frame) for a box with eye offset `eye_off`
 * (eye line - box centre), box top `top_off` (head top - centre, < 0) and
 * bottom `bot_off` (> 0), all already scaled by the zoom step */
double verticalTarget(double eye_off, double top_off, double bot_off, const RulesParams &p)
{
	double want = p.eye_line - eye_off;
	const double lo = p.min_headroom - top_off;      /* head top at min_headroom or lower */
	const double hi = 1.0 - p.edge_margin - bot_off; /* chin above the bottom margin */
	if (want < lo)
		want = lo;
	if (want > hi)
		want = hi;
	/* lo > hi only if the zoom-out could not make it fit: keep the head */
	if (lo > hi)
		want = lo;
	return want;
}

/* General rules for a box (one face or a group). top = highest head top,
 * eye = eye line, both absolute fractions in the current frame */
Correction generalFor(const Face &box, double eye, double head_top, const char *what, const RulesParams &p)
{
	Correction c;
	c.subject = box;
	const double cx = box.cx(), cy = box.cy();
	const double bottom = box.y + box.h;

	/* zoom out only, and only when it cannot fit with the margins */
	double r = 1.0;
	const double vert = bottom - head_top;
	const double vert_room = 1.0 - p.min_headroom - p.edge_margin;
	if (vert > vert_room && vert > 0.0)
		r = std::min(r, vert_room / vert);
	const double horiz_room = 1.0 - 2.0 * p.edge_margin;
	if (box.w > horiz_room && box.w > 0.0)
		r = std::min(r, horiz_room / (double)box.w);

	const double ty = verticalTarget((eye - cy) * r, (head_top - cy) * r, (bottom - cy) * r, p);
	c.dx = 0.5 - cx;
	c.dy = ty - cy;
	c.zoomRatio = r;
	finish(c, what, "general rules", p);
	return c;
}

} // namespace

const char *outcomeName(Outcome o)
{
	switch (o) {
	case Outcome::Move:
		return "move";
	case Outcome::LinedUp:
		return "lined_up";
	case Outcome::NoFace:
		return "no_face";
	case Outcome::FaceTooSmall:
		return "face_too_small";
	case Outcome::LowConfidence:
		return "low_confidence";
	case Outcome::Ambiguous:
		return "ambiguous";
	case Outcome::NoStandard:
		return "no_standard";
	}
	return "unknown";
}

std::optional<FramingRef> makeReference(const std::vector<Face> &faces, double aspect, const RulesParams &params)
{
	const Face *main = largestFace(faces);
	if (!main || main->h < params.min_face_h || main->score < params.min_score)
		return std::nullopt;
	const std::vector<const Face *> members = similarFaces(faces, *main, params);
	const Face g = groupBox(members, *main);

	FramingRef ref;
	ref.cx = main->cx();
	ref.cy = main->cy();
	ref.h = main->h;
	ref.subjects = std::max(1, (int)members.size());
	ref.group_cx = g.cx();
	ref.group_cy = g.cy();
	ref.group_w = g.w;
	ref.aspect = (std::isfinite(aspect) && aspect > 0.0) ? aspect : 16.0 / 9.0;
	return ref;
}

Correction computeCorrection(const std::vector<Face> &faces, const FramingRef *ref, const RulesParams &params)
{
	const RulesParams &p = params;
	const Face *largest = largestFace(faces);
	if (!largest)
		return refuse(Outcome::NoFace, "no face", nullptr);
	if (largest->h < p.min_face_h)
		return refuse(Outcome::FaceTooSmall, "face too small", largest);

	const std::vector<const Face *> similar = similarFaces(faces, *largest, p);

	/* ---------------------------------------- reference, one subject */
	if (ref && ref->subjects <= 1) {
		const Face *near = nullptr, *second = nullptr;
		double d1 = std::numeric_limits<double>::infinity(), d2 = d1;
		for (const Face &f : faces) {
			if (!finiteFace(f) || f.h < p.min_face_h)
				continue;
			/* a face of a very different size is not the subject */
			if (ref->h > 0.0 && (f.h < ref->h * 0.5 || f.h > ref->h * 2.0))
				continue;
			const double d = std::hypot(f.cx() - ref->cx, f.cy() - ref->cy);
			if (d > p.match_radius)
				continue;
			if (d < d1) {
				second = near;
				d2 = d1;
				near = &f;
				d1 = d;
			} else if (d < d2) {
				second = &f;
				d2 = d;
			}
		}
		const Face *subject = nullptr;
		if (near) {
			if (second && sizeSimilarity(*near, *second) >= p.similar_size &&
			    d2 <= std::max(1.5 * d1, d1 + 0.03))
				return refuse(Outcome::Ambiguous, "two faces equally near the standard", near);
			subject = near;
		} else {
			if (similar.size() > 1)
				return refuse(Outcome::Ambiguous, "several similar faces, none at the standard",
					      largest);
			subject = largest;
		}
		if (subject->score < p.min_score)
			return refuse(Outcome::LowConfidence, "face not clear enough", subject);

		Correction c;
		c.subject = *subject;
		c.dx = ref->cx - subject->cx();
		c.dy = ref->cy - subject->cy();
		c.zoomRatio = ref->h > 0.0 ? ref->h / subject->h : 1.0;
		/* a face cut by the edge looks smaller than it is: never zoom in on it */
		if (cutByEdge(*subject) && c.zoomRatio > 1.0)
			c.zoomRatio = 1.0;
		finish(c, "subject", "standard", p);
		return c;
	}

	/* ------------------------------------------- reference, a group */
	if (ref) {
		if (largest->score < p.min_score)
			return refuse(Outcome::LowConfidence, "face not clear enough", largest);
		const int n = (int)similar.size();
		if (n < 2 || std::abs(n - ref->subjects) > 1)
			return refuse(Outcome::Ambiguous, "the group does not match the standard", largest);
		const Face g = groupBox(similar, *largest);
		Correction c;
		c.subject = g;
		c.dx = ref->group_cx - g.cx();
		c.dy = ref->group_cy - g.cy();
		c.zoomRatio = 1.0;
		if (n == ref->subjects && ref->group_w > 0.0 && g.w > 0.0f)
			c.zoomRatio = ref->group_w / g.w;
		if (cutByEdge(g) && c.zoomRatio > 1.0)
			c.zoomRatio = 1.0;
		finish(c, "group", "standard", p);
		return c;
	}

	/* -------------------------------------------------- general rules */
	if (largest->score < p.min_score)
		return refuse(Outcome::LowConfidence, "face not clear enough", largest);
	if (similar.size() <= 1) {
		const Face &f = *largest;
		return generalFor(f, eyeLine(f), f.y - p.head_extra * f.h, "subject", p);
	}
	const Face g = groupBox(similar, *largest);
	double eye_sum = 0.0, top = 1e9;
	for (const Face *f : similar) {
		eye_sum += eyeLine(*f);
		top = std::min(top, (double)f->y - p.head_extra * f->h);
	}
	return generalFor(g, eye_sum / (double)similar.size(), top, "group", p);
}

/* ------------------------------------------------------------- units */

namespace {

bool validUnits(double v)
{
	return std::isfinite(v) && (v == 0.0 || (std::fabs(v) >= kMinUnitsPerFrac && std::fabs(v) <= kMaxUnitsPerFrac));
}

double sgn(double v)
{
	return v < 0.0 ? -1.0 : 1.0;
}

/* One axis of the model at `zoom`; 0 = unknown */
double axisAt(const std::vector<UnitsSample> &samples, double UnitsSample::*m, int zoom, int max_extrapolate,
	      double zoom_per_log)
{
	std::vector<const UnitsSample *> pts;
	for (const UnitsSample &s : samples)
		if (s.*m != 0.0)
			pts.push_back(&s);
	if (pts.empty())
		return 0.0;
	const double sign = sgn(pts.front()->*m);
	for (size_t i = 0; i < pts.size(); i++) {
		if (pts[i]->zoom == zoom)
			return pts[i]->*m;
		if (i + 1 < pts.size() && pts[i]->zoom < zoom && zoom < pts[i + 1]->zoom) {
			const double t = (double)(zoom - pts[i]->zoom) / (double)(pts[i + 1]->zoom - pts[i]->zoom);
			const double l0 = std::log(std::fabs(pts[i]->*m));
			const double l1 = std::log(std::fabs(pts[i + 1]->*m));
			return sign * std::exp(l0 + t * (l1 - l0));
		}
	}
	/* outside the sampled range: extrapolate from the nearest end */
	const bool below = zoom < pts.front()->zoom;
	const UnitsSample *e = below ? pts.front() : pts.back();
	const double dist = (double)(zoom - e->zoom);
	if (std::fabs(dist) > (double)max_extrapolate)
		return 0.0;
	double lv = std::log(std::fabs(e->*m));
	if (zoom_per_log != 0.0 && std::isfinite(zoom_per_log)) {
		/* size grows as exp(zoom / zoom_per_log): units shrink */
		lv -= dist / zoom_per_log;
	} else if (pts.size() >= 2) {
		const UnitsSample *o = below ? pts[1] : pts[pts.size() - 2];
		if (o->zoom != e->zoom)
			lv += dist * (std::log(std::fabs(e->*m)) - std::log(std::fabs(o->*m))) /
			      (double)(e->zoom - o->zoom);
	}
	const double v = std::exp(lv);
	if (!std::isfinite(v))
		return 0.0;
	return sign * std::clamp(v, kMinUnitsPerFrac, kMaxUnitsPerFrac);
}

} // namespace

void UnitsModel::add(const UnitsSample &s, int zoom_merge)
{
	if (!validUnits(s.pan_per_frac) || !validUnits(s.tilt_per_frac))
		return;
	if (s.pan_per_frac == 0.0 && s.tilt_per_frac == 0.0)
		return;

	/* the newest sign wins: older samples on that axis are stale */
	for (UnitsSample &e : m_samples) {
		if (s.pan_per_frac != 0.0 && e.pan_per_frac != 0.0 && sgn(e.pan_per_frac) != sgn(s.pan_per_frac))
			e.pan_per_frac = 0.0;
		if (s.tilt_per_frac != 0.0 && e.tilt_per_frac != 0.0 && sgn(e.tilt_per_frac) != sgn(s.tilt_per_frac))
			e.tilt_per_frac = 0.0;
	}
	m_samples.erase(
		std::remove_if(m_samples.begin(), m_samples.end(),
			       [](const UnitsSample &e) { return e.pan_per_frac == 0.0 && e.tilt_per_frac == 0.0; }),
		m_samples.end());

	UnitsSample *merge = nullptr;
	int best = std::max(0, zoom_merge) + 1;
	for (UnitsSample &e : m_samples) {
		const int d = std::abs(e.zoom - s.zoom);
		if (d <= zoom_merge && d < best) {
			best = d;
			merge = &e;
		}
	}
	if (merge) {
		merge->zoom = s.zoom;
		if (s.pan_per_frac != 0.0)
			merge->pan_per_frac = s.pan_per_frac;
		if (s.tilt_per_frac != 0.0)
			merge->tilt_per_frac = s.tilt_per_frac;
	} else {
		m_samples.push_back(s);
	}
	std::sort(m_samples.begin(), m_samples.end(),
		  [](const UnitsSample &a, const UnitsSample &b) { return a.zoom < b.zoom; });
}

std::optional<UnitsSample> UnitsModel::at(int zoom, int max_extrapolate) const
{
	UnitsSample u;
	u.zoom = zoom;
	u.pan_per_frac = axisAt(m_samples, &UnitsSample::pan_per_frac, zoom, max_extrapolate, zoom_per_log);
	u.tilt_per_frac = axisAt(m_samples, &UnitsSample::tilt_per_frac, zoom, max_extrapolate, zoom_per_log);
	if (u.pan_per_frac == 0.0 && u.tilt_per_frac == 0.0)
		return std::nullopt;
	return u;
}

bool UnitsModel::consistent(const UnitsSample &s, double max_factor) const
{
	const auto pred = at(s.zoom);
	if (!pred)
		return true;
	const double f = std::max(1.0, max_factor);
	auto ok = [f](double a, double b) {
		if (a == 0.0 || b == 0.0 || sgn(a) != sgn(b))
			return true;
		const double r = std::fabs(a) / std::fabs(b);
		return r <= f && r >= 1.0 / f;
	};
	return ok(s.pan_per_frac, pred->pan_per_frac) && ok(s.tilt_per_frac, pred->tilt_per_frac);
}

std::optional<UnitsSample> learnFromProbe(int zoom, int dpan, int dtilt, double dfx, double dfy)
{
	if (dpan == 0 && dtilt == 0)
		return std::nullopt;
	if (!std::isfinite(dfx) || !std::isfinite(dfy))
		return std::nullopt;
	if (std::fabs(dfx) > 0.5 || std::fabs(dfy) > 0.5)
		return std::nullopt;
	constexpr double kMinShift = 0.01;
	UnitsSample s;
	s.zoom = zoom;
	if (dpan != 0) {
		if (std::fabs(dfx) < kMinShift)
			return std::nullopt;
		s.pan_per_frac = (double)dpan / dfx;
		if (!validUnits(s.pan_per_frac))
			return std::nullopt;
	}
	if (dtilt != 0) {
		if (std::fabs(dfy) < kMinShift)
			return std::nullopt;
		s.tilt_per_frac = (double)dtilt / dfy;
		if (!validUnits(s.tilt_per_frac))
			return std::nullopt;
	}
	/* single-axis probe: the other axis must have stayed (nearly) still */
	if (dtilt == 0 && std::fabs(dfy) > std::max(0.02, 0.5 * std::fabs(dfx)))
		return std::nullopt;
	if (dpan == 0 && std::fabs(dfx) > std::max(0.02, 0.5 * std::fabs(dfy)))
		return std::nullopt;
	return s;
}

std::optional<double> learnZoomPerLog(int dzoom, double size_ratio)
{
	if (dzoom == 0 || !std::isfinite(size_ratio) || size_ratio <= 0.0)
		return std::nullopt;
	const double lr = std::log(size_ratio);
	if (std::fabs(lr) < 0.03)
		return std::nullopt;
	const double z = (double)dzoom / lr;
	if (!std::isfinite(z) || std::fabs(z) < kMinZoomPerLog || std::fabs(z) > kMaxZoomPerLog)
		return std::nullopt;
	return z;
}

/* ------------------------------------------------------------- steps */

namespace {

/* desired raw delta d; `used` raw already moved since the shot started;
 * cap = most raw units allowed away from the start; full = the whole
 * error in raw units (for the 1-unit minimum). Never ends further than
 * floor(cap) from the start, except moving back towards it */
int limitRaw(double d, int used, double cap, double full, bool &clamped)
{
	if (!std::isfinite(d) || !std::isfinite(cap))
		return 0;
	long long di = std::llround(d);
	if (di == 0 && d != 0.0 && std::fabs(full) >= 1.0)
		di = d > 0.0 ? 1 : -1;
	if (di == 0)
		return 0;
	const long long capi = (long long)std::floor(std::max(0.0, cap) + 1e-9);
	const long long hi = capi - used, lo = -capi - used;
	long long r = di;
	if (di > 0)
		r = std::min(di, std::max(0LL, hi));
	else
		r = std::max(di, std::min(0LL, lo));
	if (r != di)
		clamped = true;
	return (int)r;
}

} // namespace

std::optional<PlannedStep> planStep(const Correction &c, const RawPosition &current, const RawPosition &shot_start,
				    const UnitsSample &units, double zoom_per_log, const RulesParams &params)
{
	if (!c.act || c.outcome != Outcome::Move)
		return std::nullopt;
	const double g = std::clamp(params.step_gain, 0.05, 1.0);
	PlannedStep st;
	st.target = current;

	/* zoom first: pan/tilt compensate for what it does to the subject */
	double r_step = 1.0;
	if (c.zoomRatio != 1.0 && std::isfinite(c.zoomRatio) && c.zoomRatio > 0.0 && zoom_per_log != 0.0 &&
	    std::isfinite(zoom_per_log) && current.has_zoom && shot_start.has_zoom) {
		const double full_log = std::log(c.zoomRatio);
		const double cap = std::log(1.0 + std::max(0.0, params.max_zoom_change)) * std::fabs(zoom_per_log);
		int dz = limitRaw(g * full_log * zoom_per_log, current.zoom - shot_start.zoom, cap,
				  full_log * zoom_per_log, st.clamped);
		if (current.zoom + dz < 0) {
			dz = -current.zoom;
			st.clamped = true;
		}
		if (dz != 0) {
			st.target.zoom = current.zoom + dz;
			st.move_zoom = true;
			r_step = std::exp((double)dz / zoom_per_log);
		}
	}

	auto axis = [&](double err, double per_frac, double centre, int cur, int start, double max_frac) {
		if (per_frac == 0.0 || !std::isfinite(per_frac))
			return 0;
		double want = g * err;
		if (st.move_zoom && c.subject)
			want = (centre + g * err - 0.5) / r_step - (centre - 0.5);
		if (want == 0.0)
			return 0;
		return limitRaw(want * per_frac, cur - start, max_frac * std::fabs(per_frac), err * per_frac,
				st.clamped);
	};
	const double scx = c.subject ? (double)c.subject->cx() : 0.5;
	const double scy = c.subject ? (double)c.subject->cy() : 0.5;
	const int dp = axis(c.dx, units.pan_per_frac, scx, current.pan, shot_start.pan, params.max_pan_frac);
	const int dt = axis(c.dy, units.tilt_per_frac, scy, current.tilt, shot_start.tilt, params.max_tilt_frac);
	st.target.pan = current.pan + dp;
	st.target.tilt = current.tilt + dt;
	st.move_pantilt = dp != 0 || dt != 0;
	if (!st.move_pantilt && !st.move_zoom)
		return std::nullopt;
	return st;
}

/* ------------------------------------------------ closed-loop helpers */

double correctionError(const Correction &c)
{
	const double zr = (std::isfinite(c.zoomRatio) && c.zoomRatio > 0.0) ? c.zoomRatio : 1.0;
	return std::hypot(c.dx, c.dy) + 0.5 * std::fabs(std::log(zr));
}

bool positionSettled(const RawPosition &a, const RawPosition &b, int tolerance)
{
	if (std::abs(a.pan - b.pan) > tolerance || std::abs(a.tilt - b.tilt) > tolerance)
		return false;
	if (a.has_zoom != b.has_zoom)
		return false;
	return !a.has_zoom || std::abs(a.zoom - b.zoom) <= tolerance;
}

const char *loopNextName(LoopNext n)
{
	switch (n) {
	case LoopNext::Step:
		return "step";
	case LoopNext::LinedUp:
		return "lined_up";
	case LoopNext::LeftAsIs:
		return "left_as_is";
	case LoopNext::IterationsUsed:
		return "iterations_used";
	case LoopNext::NotImproving:
		return "not_improving";
	case LoopNext::WrongWay:
		return "wrong_way";
	}
	return "unknown";
}

void loopBegin(LoopState &st, const RawPosition &start)
{
	st = LoopState();
	st.shot_start = start;
}

void loopMoved(LoopState &st, const Correction &before, const RawPosition &from, const RawPosition &target)
{
	st.before = before;
	st.from = from;
	st.target = target;
	st.moved = true;
	st.steps++;
	st.last_error = correctionError(before);
}

namespace {

/* Did the last move push the subject the wrong way on an axis it moved? */
bool wentWrongWay(const LoopState &st, const Correction &after)
{
	const bool zoomed = st.from.has_zoom && st.target.has_zoom && st.from.zoom != st.target.zoom;
	const bool pan_moved = st.target.pan != st.from.pan;
	const bool tilt_moved = st.target.tilt != st.from.tilt;
	constexpr double kWrongShift = 0.015;
	if (st.before.subject && after.subject) {
		const Face &b = *st.before.subject, &a = *after.subject;
		double r = 1.0;
		if (zoomed && b.h > 0.0f && std::isfinite(a.h / b.h))
			r = (double)a.h / (double)b.h;
		/* shift caused by the pan/tilt alone (zoom acts about the centre) */
		const double sx = a.cx() - (0.5 + (b.cx() - 0.5) * r);
		const double sy = a.cy() - (0.5 + (b.cy() - 0.5) * r);
		if (pan_moved && st.before.dx != 0.0 && sx * st.before.dx < 0.0 && std::fabs(sx) >= kWrongShift)
			return true;
		if (tilt_moved && st.before.dy != 0.0 && sy * st.before.dy < 0.0 && std::fabs(sy) >= kWrongShift)
			return true;
		return false;
	}
	/* no subjects: judge by the error itself */
	auto grew = [](double b, double a) {
		return b != 0.0 && a != 0.0 && (a > 0.0) == (b > 0.0) && std::fabs(a) > std::fabs(b) * 1.3 + 0.01;
	};
	return (pan_moved && grew(st.before.dx, after.dx)) || (tilt_moved && grew(st.before.dy, after.dy));
}

} // namespace

LoopNext loopNext(LoopState &st, const Correction &c, const RulesParams &params)
{
	if (c.outcome == Outcome::LinedUp) {
		st.moved = false;
		return LoopNext::LinedUp;
	}
	if (c.outcome != Outcome::Move || !c.act) {
		st.moved = false;
		return LoopNext::LeftAsIs;
	}
	if (st.moved) {
		st.moved = false;
		if (wentWrongWay(st, c))
			return LoopNext::WrongWay;
		const double err = correctionError(c);
		if (st.last_error >= 0.0 && err > st.last_error * 0.85)
			st.not_improving++;
		else
			st.not_improving = 0;
		if (st.not_improving >= 2)
			return LoopNext::NotImproving;
	}
	if (st.steps >= std::max(1, params.max_iterations))
		return LoopNext::IterationsUsed;
	return LoopNext::Step;
}

std::optional<UnitsSample> loopLearnUnits(const LoopState &st, const Correction &after, const RawPosition &settled)
{
	if (!st.before.subject || !after.subject)
		return std::nullopt;
	const Face &b = *st.before.subject, &a = *after.subject;
	const bool zoomed = st.from.has_zoom && settled.has_zoom && settled.zoom != st.from.zoom;
	double r = 1.0;
	if (zoomed) {
		if (!(b.h > 0.0f))
			return std::nullopt;
		r = (double)a.h / (double)b.h;
		if (!std::isfinite(r) || r <= 0.0)
			return std::nullopt;
	}
	const double dfx = a.cx() - (0.5 + (b.cx() - 0.5) * r);
	const double dfy = a.cy() - (0.5 + (b.cy() - 0.5) * r);
	const int dpan = settled.pan - st.from.pan;
	const int dtilt = settled.tilt - st.from.tilt;

	UnitsSample s;
	s.zoom = settled.has_zoom ? settled.zoom : st.from.zoom;
	auto learn = [](int d, double df) {
		if (std::abs(d) < 2 || !std::isfinite(df) || std::fabs(df) < 0.01 || std::fabs(df) > 0.5)
			return 0.0;
		const double v = (double)d / df;
		return validUnits(v) ? v : 0.0;
	};
	s.pan_per_frac = learn(dpan, dfx);
	s.tilt_per_frac = learn(dtilt, dfy);
	if (s.pan_per_frac == 0.0 && s.tilt_per_frac == 0.0)
		return std::nullopt;
	return s;
}

std::optional<double> loopLearnZoom(const LoopState &st, const Correction &after, const RawPosition &settled)
{
	if (!st.before.subject || !after.subject || !st.from.has_zoom || !settled.has_zoom)
		return std::nullopt;
	const Face &b = *st.before.subject, &a = *after.subject;
	if (!(b.h > 0.0f))
		return std::nullopt;
	return learnZoomPerLog(settled.zoom - st.from.zoom, (double)a.h / (double)b.h);
}

} // namespace ptzframe
