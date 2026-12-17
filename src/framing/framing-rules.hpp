/* Automatic framing - framing standards and the correction maths
 *
 * SPDX-License-Identifier: GPLv2
 *
 * Pure C++17: no OBS, no Qt (built into the stand-alone rules test).
 *
 * Conventions (binding for every caller):
 *  - All positions/sizes are FRACTIONS of the frame (x right, y down, 0..1),
 *    the same as ptzframe::Face.
 *  - Correction::dx/dy say where the SUBJECT must move in the picture:
 *    dx > 0 = the subject should end up further right (so the camera pans
 *    LEFT), dy > 0 = further down (camera tilts UP). The sign of the camera
 *    move is the UnitsModel's business (it is learned, so mirrored/flipped
 *    pictures work).
 *  - zoomRatio = desired / current subject size (> 1 zoom in, < 1 zoom out,
 *    1 = leave the zoom alone).
 *  - computeCorrection() returns the FULL remaining error (after the
 *    deadband and per-step checks); planStep() turns it into one partial,
 *    capped camera move. Nothing here moves a camera.
 *  - "Raw" positions are the driver's units, as PTZDevice::currentPosition()
 *    reports them ("pan_pos", "tilt_pos", "zoom_pos"; VISCA: signed 16-bit
 *    pan/tilt counts, zoom 0..0x4000-ish).
 *  - Nothing here produces operator text: Outcome is turned into plain
 *    sentences from data/locale ("PTZ.Framing.*") by the controller/UI.
 */
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "framing/face-detect.hpp"

namespace ptzframe {

/* A shot's saved framing standard ("This framing is right"). Stored per
 * preset as JSON in the preset property "framing_json" (see
 * framing-controller.hpp for the JSON spelling). */
struct FramingRef {
	/* Main subject's face box centre and height, frame fractions */
	double cx = 0.5;
	double cy = 0.35;
	double h = 0.2;
	/* How many faces were in the shot when it was saved (>= 1) */
	int subjects = 1;
	/* subjects > 1: box around all faces (frame fractions); the group is
	 * framed by its centre and width instead of the main subject */
	double group_cx = 0.5;
	double group_cy = 0.35;
	double group_w = 0.0;
	/* Frame aspect when saved (width / height), informational */
	double aspect = 16.0 / 9.0;
};

struct RulesParams {
	/* ---- detection quality (anything below: do nothing) ---- */
	double min_score = 0.75;    /* main subject's detector score */
	double min_face_h = 0.02;   /* face height, fraction of frame height */
	double similar_size = 0.8;  /* faces >= this x the main face's height count as "similar" */
	double match_radius = 0.15; /* with a reference: a face this close (fraction) to the
					 reference centre is the subject even if others are similar */
	/* ---- when to act ---- */
	double deadband = 0.03;      /* |dx|, |dy| below this = lined up (fraction of frame) */
	double zoom_deadband = 0.08; /* |zoomRatio - 1| below this = size is right */
	/* ---- general rules (only when no reference and the user enabled them) ---- */
	double eye_line = 1.0 / 3.0; /* eyes on the upper third */
	double head_extra = 0.25;    /* top of head = face top - head_extra * face h */
	double min_headroom = 0.02;  /* gap above the top of the head, fraction of frame */
	double edge_margin = 0.02;   /* no face closer than this to the left/right/bottom edge */
	/* ---- limits (planStep) ---- */
	double step_gain = 0.6;        /* each step moves this part of the remaining error */
	double max_pan_frac = 0.10;    /* total pan correction per shot, fraction of the field of view */
	double max_tilt_frac = 0.10;   /* total tilt correction per shot */
	double max_zoom_change = 0.15; /* total |size change| per shot: ratio within [1/1.15, 1.15] */
	int max_iterations = 5;        /* closed-loop steps per shot */
};

enum class Outcome {
	Move,          /* act == true: correction needed */
	LinedUp,       /* within the deadband: nothing to do */
	NoFace,        /* no face at all */
	FaceTooSmall,  /* main face < min_face_h */
	LowConfidence, /* main face score < min_score */
	Ambiguous,     /* several similar faces and the reference has one (or none matches) */
	NoStandard,    /* no reference and general rules are off (caller passes nullptr only
			   when general rules are on, so computeCorrection never returns this;
			   the controller uses it) */
};
const char *outcomeName(Outcome o); /* "move", "lined_up", ... for logs */

/* Makes a reference from the faces seen now ("This framing is right").
 * Main subject = the largest face; subjects = faces whose height is >=
 * similar_size x the largest (all of them go into the group box). nullopt
 * when there is no usable face (none, main face < min_face_h or score <
 * min_score) */
std::optional<FramingRef> makeReference(const std::vector<Face> &faces, double aspect, const RulesParams &params);

struct Correction {
	double dx = 0.0; /* see conventions */
	double dy = 0.0;
	double zoomRatio = 1.0;
	bool act = false; /* true only for Outcome::Move */
	Outcome outcome = Outcome::NoFace;
	std::string reason; /* short English for the log, e.g. "subject 6% left of standard" */
	/* The face the correction is about (frame fractions); empty when none.
	 * For a group: a box around the group's faces (score and landmarks of
	 * the main face) */
	std::optional<Face> subject;
};

/* faces: detector output (score-sorted). ref: the shot's standard, or
 * nullptr = general rules (headroom, horizontal centring, edges). Subject
 * selection:
 *  - with ref->subjects == 1: the face nearest the reference centre if it
 *    is within match_radius, else the largest; Ambiguous when another face
 *    is "similar" (height >= similar_size x) and none is within
 *    match_radius;
 *  - with ref->subjects > 1, or general rules with several faces: the group
 *    = every face whose height is >= similar_size x the largest face's
 *    (and >= min_face_h), framed by its bounding box (centre; zoom from the
 *    group width against ref->group_w). Ambiguous when the number of group
 *    faces differs from ref->subjects by more than one;
 *  - general rules, one face: centre horizontally, eyes on eye_line, top of
 *    head at least min_headroom from the top, no zoom unless the head or
 *    the face is cut by an edge (then zoom out just enough). */
Correction computeCorrection(const std::vector<Face> &faces, const FramingRef *ref, const RulesParams &params);

/* ---------------------------------------------- camera units and steps */

/* Raw camera position (driver units). has_zoom false: zoom unknown */
struct RawPosition {
	int pan = 0;
	int tilt = 0;
	int zoom = 0;
	bool has_zoom = false;
};

/* Learned conversion from frame fractions to raw pan/tilt units, per zoom
 * level, and from size ratio to raw zoom units. One per camera, persisted
 * by the controller (device setting "framing_units_json"). */
struct UnitsSample {
	/* 0 on an axis = not known on that axis (e.g. a pan-only probe) */
	int zoom = 0;               /* raw zoom position the sample was taken at */
	double pan_per_frac = 0.0;  /* raw pan change moving the subject +1.0 frame width (signed) */
	double tilt_per_frac = 0.0; /* raw tilt change moving the subject +1.0 frame height (signed) */
};

/* Sanity bounds for a learned |units per frame fraction| (pan or tilt).
 * VISCA cameras: roughly 40 (long tele) .. 2000 (wide) */
constexpr double kMinUnitsPerFrac = 4.0;
constexpr double kMaxUnitsPerFrac = 200000.0;
/* Sanity bounds for |zoom_per_log| (raw zoom units per ln(size ratio)) */
constexpr double kMinZoomPerLog = 50.0;
constexpr double kMaxZoomPerLog = 1000000.0;
/* A rough starting value for VISCA zoom (0..0x4000 over ~20x optical);
 * the controller may use it until learnZoomPerLog() has measured one */
constexpr double kDefaultViscaZoomPerLog = 5000.0;
class UnitsModel {
public:
	/* Adds or replaces (same zoom within zoom_merge units) a sample.
	 * Per axis: a zero axis in `s` keeps what was known. A known axis
	 * whose SIGN differs from the stored samples (the picture was flipped
	 * or mirrored since) wins: that axis is dropped from every older
	 * sample. Non-finite or out-of-bounds values are ignored */
	void add(const UnitsSample &s, int zoom_merge = 256);
	/* Units at `zoom`: interpolated between the nearest samples in
	 * log(units) vs zoom; extrapolated from one sample only within
	 * max_extrapolate raw zoom units. nullopt = unknown here (the
	 * controller then does a calibrated probe move first) */
	std::optional<UnitsSample> at(int zoom, int max_extrapolate = 1024) const;
	/* Outlier check for a new measurement: false when the model already
	 * predicts this zoom and a known axis differs by more than max_factor
	 * in size (same sign). True when nothing is predicted. A sign change
	 * is NOT judged here (see add() and LoopNext::WrongWay) */
	bool consistent(const UnitsSample &s, double max_factor = 2.5) const;
	const std::vector<UnitsSample> &samples() const { return m_samples; }
	void clear() { m_samples.clear(); }
	/* Raw zoom units per ln(size ratio) (signed); 0 = not learned yet */
	double zoom_per_log = 0.0;

private:
	std::vector<UnitsSample> m_samples; /* sorted by zoom */
};

/* Learns one sample from a probe: the camera moved by (dpan, dtilt) raw
 * units at `zoom`, and the subject moved by (dfx, dfy) frame fractions.
 * nullopt when the subject barely moved (< 0.01) on an axis that moved.
 * An axis that did not move is left 0 (unknown). Also nullopt when: no
 * axis moved; the shift is implausibly large (> 0.5 frame: another face
 * was matched); the units fall outside kMin/kMaxUnitsPerFrac; or, for a
 * single-axis probe, the subject moved more on the other axis than
 * max(0.02, half the moved axis's shift) (the subject itself moved) */
std::optional<UnitsSample> learnFromProbe(int zoom, int dpan, int dtilt, double dfx, double dfy);

/* zoom_per_log from a zoom move of dzoom raw units that changed the
 * subject's size by size_ratio (after / before). nullopt when the change
 * is too small to measure (|ln ratio| < 0.03), dzoom == 0, or the result
 * is outside kMin/kMaxZoomPerLog */
std::optional<double> learnZoomPerLog(int dzoom, double size_ratio);

/* One closed-loop step: moves step_gain of the correction, limited so the
 * total change since `shot_start` (the position when this shot's framing
 * began) stays within max_pan_frac / max_tilt_frac (converted with units)
 * and max_zoom_change. clamped is set when a cap cut the step. Returns
 * nullopt when nothing is left to move after the caps */
struct PlannedStep {
	RawPosition target;
	bool move_pantilt = false;
	bool move_zoom = false;
	bool clamped = false;
};
std::optional<PlannedStep> planStep(const Correction &c, const RawPosition &current, const RawPosition &shot_start,
				    const UnitsSample &units, double zoom_per_log, const RulesParams &params);
/* planStep details:
 *  - an axis whose units are 0 (unknown) is not moved; zoom moves only
 *    when zoom_per_log != 0 and both positions have has_zoom;
 *  - the zoom step is step_gain of ln(zoomRatio); when the zoom moves and
 *    c.subject is set, pan/tilt also compensate for the subject's shift
 *    caused by zooming about the frame centre;
 *  - a step never moves further away from shot_start than the cap; if the
 *    position is already past a cap, only moves back towards it pass;
 *  - a step that rounds to 0 raw units while the full error is >= 1 unit
 *    moves 1 unit (so tele shots still converge). */

/* ------------------------------------------------- closed-loop helpers */

/* Size of the remaining error, for progress checks: hypot(dx, dy) +
 * 0.5 * |ln zoomRatio| */
double correctionError(const Correction &c);

/* Two position readings that count as "settled" (the camera stopped) */
bool positionSettled(const RawPosition &a, const RawPosition &b, int tolerance = 0);

/* What the controller should do after each detection in a shot */
enum class LoopNext {
	Step,           /* plan and make one more move */
	LinedUp,        /* done: within the deadband */
	LeftAsIs,       /* not a Move outcome (no face, unclear...): stop, leave it */
	IterationsUsed, /* max_iterations moves made and still not lined up */
	NotImproving,   /* two steps in a row that did not shrink the error */
	WrongWay,       /* the last move made the error grow on a moved axis with
			   the same sign: the learned units have the wrong sign
			   (picture flipped/mirrored since): forget units, stop */
};
const char *loopNextName(LoopNext n); /* "step", "lined_up", ... for logs */

/* Per-shot loop bookkeeping (the controller keeps one per running shot) */
struct LoopState {
	RawPosition shot_start;
	int steps = 0;            /* moves made in this shot (loopMoved calls) */
	double last_error = -1.0; /* correctionError before the last move; < 0 = none */
	int not_improving = 0;    /* consecutive moves that did not shrink the error enough */
	bool moved = false;       /* a move was recorded and not judged yet */
	Correction before;        /* the correction the last move was planned from */
	RawPosition from;         /* position before the last move */
	RawPosition target;       /* where the last move was sent */
};
/* Starts a shot: resets everything, shot_start = start */
void loopBegin(LoopState &st, const RawPosition &start);
/* Call with every new correction (first detection, and after each move
 * has settled). Judges the last move (progress / wrong way), then decides.
 * Order: non-Move outcomes first (LinedUp / LeftAsIs), then WrongWay,
 * NotImproving, IterationsUsed, else Step */
LoopNext loopNext(LoopState &st, const Correction &c, const RulesParams &params);
/* Call right after sending a planned move */
void loopMoved(LoopState &st, const Correction &before, const RawPosition &from, const RawPosition &target);
/* Units measured by the last move: compares st.before.subject with
 * after.subject and st.from with `settled` (the position read after the
 * move settled). Compensates for a zoom change (subject shift about the
 * centre, units at the new zoom). Per axis like learnFromProbe (an axis
 * that moved < 2 raw units or shifted the subject < 0.01 stays 0);
 * nullopt when no axis gives a measurement. The caller should check
 * UnitsModel::consistent() before add() */
std::optional<UnitsSample> loopLearnUnits(const LoopState &st, const Correction &after, const RawPosition &settled);
/* zoom_per_log measured by the last move (subject size ratio), or nullopt */
std::optional<double> loopLearnZoom(const LoopState &st, const Correction &after, const RawPosition &settled);

} // namespace ptzframe
