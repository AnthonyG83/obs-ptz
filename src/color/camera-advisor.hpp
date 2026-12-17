/* Camera colour calibration - camera-settings suggestions (Phase 3)
 *
 * SPDX-License-Identifier: GPLv2
 *
 * Turns cameraAdvice() facts into ranked, one-at-a-time suggestion cards
 * ("Too dark - open the lens one step: F4 -> F2.8 [Apply] [Skip]"), and
 * judges after a re-measure whether a change made the picture better.
 *
 * PURE C++17: no OBS or Qt code may be included here (like color-math.hpp,
 * this file is built into the stand-alone test program, ENABLE_TESTS).
 * The Qt side converts a PTZDevice into a CameraState
 * (ColorSession::cameraState) and turns the text keys into sentences
 * (ColorSession::suggestionText / suggestionInstruction).
 *
 * Conventions (binding for every caller):
 *  - Control keys are the PTZPictureControl keys (kKey* below). Values are
 *    the camera's RAW codes, exactly as PTZDevice::setPictureValue takes them.
 *  - Only the keys in advisorKeys() are ever put in a ControlChange. Focus,
 *    zoom, pan/tilt and presets are never touched.
 *  - A ControlChange's `to` is always a value the control declares: one of
 *    its option values, or min..max for a range control. Never outside.
 *  - Exposure steps are capped at about one stop per suggestion
 *    (AdvisorThresholds::maxStopsPerStep); the colour gains at +-24 codes;
 *    saturation at +-3 codes.
 *  - Mode values are found by ROLE (kRole* below), never by VISCA code, so a
 *    camera whose tables differ still works when its metadata is filled in.
 *  - Text: `textKey` / `instructionKey` are complete locale keys
 *    ("PTZ.Colour.Suggest.*", data/locale/en-GB.ini); `textArgs` fill %1,
 *    %2, ... in order. Args are camera terms ("F4", "5600 K", "1/60",
 *    "+6 dB", "100%") or locale-independent numbers ('.' decimal point).
 *    Nothing here produces operator-facing English.
 *  - Ranking (design doc "Camera-settings assist design", 2-3):
 *      1 clipped white   2 exposure |stops| > 0.33   3 white balance
 *      |mired| >= 8   4 tint |%| >= 3   5 saturation outside 0.85..1.15
 *      6 black level (information only, never Apply)
 *    A mode-switch card (camera in Auto) goes immediately before the first
 *    card that needs it. The UI shows suggestions[0] only.
 */
#pragma once

#include <array>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>
#include "color-math.hpp"

namespace ptzcolor {

/* ------------------------------------------------------------ control keys */

/* PTZPictureControl keys the advisor reads and may change */
inline constexpr const char *kKeyExposureMode = "ae_mode";
inline constexpr const char *kKeyIris = "iris";
inline constexpr const char *kKeyShutter = "shutter";
inline constexpr const char *kKeyGain = "gain";
inline constexpr const char *kKeyWbMode = "wb_mode";
inline constexpr const char *kKeyColourTemp = "color_temp";
inline constexpr const char *kKeyRedGain = "rgain";
inline constexpr const char *kKeyBlueGain = "bgain";
inline constexpr const char *kKeySaturation = "saturation";
/* Read only (mains frequency for flicker-safe shutters) */
inline constexpr const char *kKeyFlicker = "flicker";

/* The keys a ControlChange may name (the 9 above, without kKeyFlicker) */
const std::vector<std::string> &advisorKeys();
bool isAdvisorKey(const std::string &key);

/* Roles of mode options (PTZPictureControl::roles, same spelling) */
inline constexpr const char *kRoleAuto = "auto";
inline constexpr const char *kRoleManual = "manual";
inline constexpr const char *kRoleShutterPriority = "shutter_priority";
inline constexpr const char *kRoleIrisPriority = "iris_priority";
inline constexpr const char *kRoleBright = "bright";
inline constexpr const char *kRoleColourTemp = "colortemp"; /* wb_mode: Kelvin */
inline constexpr const char *kRoleOnePush = "onepush";      /* wb_mode: one-push */
inline constexpr const char *kRoleIndoor = "indoor";
inline constexpr const char *kRoleOutdoor = "outdoor";

/* ------------------------------------------------------------ camera state */

/* Unit of a control's numeric metadata (mirrors PTZPictureUnit) */
enum class ControlUnit {
	None,
	Kelvin,         /* color_temp: 2500..8000 */
	FNumber,        /* iris: 1.8 .. 11; "closed" has no number */
	ShutterSeconds, /* shutter: 1/30 -> 0.0333.. */
	Decibel,        /* gain */
	Percent,        /* saturation: 60..200 */
	Hertz           /* flicker: 50 / 60 (0 = off has no number) */
};

struct ControlOption {
	int value = 0;
	std::string label;            /* as shown in the picture dialog, e.g. "F2.8" */
	std::optional<double> number; /* in the control's unit, when known */
	std::string role;             /* kRole* for mode options, else "" */
};

/* One picture control as the advisor sees it */
struct ControlState {
	std::string key;
	std::string label; /* the control's own name, e.g. "Iris" (for instructions) */
	/* The camera's CONFIRMED value (an inquiry reply or a completed set);
	 * never a pending one. nullopt: not known */
	std::optional<int> value;
	/* Range control (options empty): min..max, step */
	int min = 0;
	int max = 0;
	int step = 1;
	/* Choice control: the allowed values in the camera's menu order */
	std::vector<ControlOption> options;
	/* Range controls: code -> number (e.g. gain code -> dB). Choice
	 * controls carry their numbers in options[].number */
	std::map<int, double> rangeNumbers;
	ControlUnit unit = ControlUnit::None;
	/* Applies under the camera's current modes (ptz_picture_control_active) */
	bool active = true;
	/* The camera accepts setting it: false when the driver reports it
	 * unsupported, the camera can't report it back (Apply can't be
	 * verified), or Apply failed on it earlier this calibration */
	bool adjustable = true;

	bool isChoice() const { return !options.empty(); }
	/* to is a declared value (an option value, or min..max) */
	bool allows(int to) const;
	const ControlOption *option(int value) const; /* nullptr if not an option */
	std::optional<double> number(int value) const;
	std::string role(int value) const; /* "" if none */
	std::optional<int> valueForRole(const std::string &role) const;
	/* Label for a value: the option label, else number + unit
	 * ("6 dB"), else the raw code as decimal */
	std::string labelFor(int value) const;
	/* The allowed values in ascending code order (options' values, or
	 * min..max by step) */
	std::vector<int> values() const;
};

struct CameraState {
	std::map<std::string, ControlState> controls; /* by key; absent = the camera has no such control */
	/* The driver can set picture values and confirm them (VISCA). False for
	 * USB and other drivers: every card is instruction-only */
	bool canApply = false;
	std::optional<double> fps; /* output frame rate, for slow-shutter limits */
	/* Mains frequency for flicker-safe shutters: 50, 60, or 0 = unknown (then
	 * shutter is never suggested). The caller takes it from the "flicker"
	 * control's number when that is on, else 0 */
	int mainsHz = 0;

	const ControlState *find(const std::string &key) const; /* nullptr if absent */
	/* present, active, adjustable, canApply and value known */
	bool canChange(const std::string &key) const;
};

/* ------------------------------------------------------------ suggestions */

enum class SuggestionKind {
	ManualExposureMode, /* switch ae_mode to its kRoleManual option */
	ManualColourMode,   /* switch wb_mode to its kRoleColourTemp option */
	ExposureIris,
	ExposureShutter,
	ExposureGain,
	ExposureInstruction, /* exposure issue, no control to change: instruction only */
	WhiteBalanceKelvin,  /* color_temp */
	WhiteBalanceGains,   /* rgain/bgain (optionally wb_mode -> manual first) */
	WhiteBalanceInstruction,
	Saturation,
	BlackLevelInfo /* information only, never has changes */
};

/* The problem a card fixes (one per card) */
enum class Issue {
	WhiteClipped,
	TooDark,
	TooBright,
	TooWarm,
	TooCool,
	TintGreen,
	TintMagenta,
	ColoursMuted,
	ColoursStrong,
	BlacksLifted,
	BlacksCrushed
};

struct ControlChange {
	std::string key; /* one of advisorKeys() */
	int from = 0;    /* confirmed value when the card was made */
	int to = 0;      /* always allowed by the control */
	std::string fromLabel;
	std::string toLabel;
};

struct Suggestion {
	SuggestionKind kind = SuggestionKind::BlackLevelInfo;
	Issue issue = Issue::TooDark;
	/* Stable across re-measures, for Skip: "mode_exposure", "mode_colour",
	 * "exposure", "white_balance", "tint", "saturation", "black". A skipped
	 * id is left out of later lists (AdvisorOptions::skipped) */
	std::string id;
	/* Card sentence: locale key + %1.. args (see the key list in
	 * data/locale/en-GB.ini, "PTZ.Colour.Suggest.*") */
	std::string textKey;
	std::vector<std::string> textArgs;
	/* What to do by hand: generic sentence ("PTZ.Colour.Suggest.Do.*",
	 * no args except ManualColourMode: %1 = target mode label). When the
	 * card is instruction-only and changes is not empty, the UI adds one
	 * "PTZ.Colour.Suggest.Do.Change" line per change:
	 * %1 = control label, %2 = fromLabel, %3 = toLabel */
	std::string instructionKey;
	std::vector<std::string> instructionArgs;
	/* In the order they must be sent (a mode before its values). Empty for
	 * BlackLevelInfo / *Instruction kinds, and for a WhiteBalanceGains card
	 * with onePushFirst that has no wb_mode change (gains come later) */
	std::vector<ControlChange> changes;
	/* Apply is offered: camera.canApply, every changed control adjustable,
	 * and changes not empty (or onePushFirst). Otherwise the card shows
	 * instructions and "Done, check again" instead of Apply.
	 * Also false while a changed control is inactive: the card after a
	 * ManualExposureMode / ManualColourMode card is computed as if the
	 * switch were done, and becomes applicable when the list is rebuilt
	 * after that switch. A Saturation card without a saturation control
	 * uses "PTZ.Colour.Advice.Colours*" as its text and has no changes */
	bool applicable = false;
	/* WhiteBalanceGains only: before the gains, set wb_mode to its
	 * kRoleOnePush option (when it has one), trigger one-push white
	 * balance (PTZDevice::triggerWhiteBalanceOnePush), wait for it, read
	 * rgain/bgain, then switch wb_mode to kRoleManual keeping those gains.
	 * The next re-measure then suggests the fine trim */
	bool onePushFirst = false;
	/* Expected effect in the issue's unit (stops for exposure, + = brighter;
	 * mired for Kelvin; codes for saturation). Informational/tests */
	double expected = 0.0;

	bool instructionOnly() const { return !applicable; }
};

struct AdvisorThresholds {
	double exposureStops = 0.33; /* |stops| > this is an issue */
	double mired = 8.0;          /* |mired| >= this */
	double tint = 3.0;           /* |tint %| >= this */
	double saturationLow = 0.85; /* ratio < this */
	double saturationHigh = 1.15;
	double maxStopsPerStep = 1.0; /* exposure cap per Apply */
	double stopTolerance = 0.17;  /* a step may exceed the cap by this (code grid) */
	double clippedStops = 0.5;    /* clipped white: bring down at least this */
	double gainExponent = 0.7;    /* rgain *= (G/R)^0.7 */
	int maxGainCodes = 24;        /* rgain/bgain change per Apply */
	int maxSaturationCodes = 3;   /* saturation change per Apply */
};

struct AdvisorOptions {
	AdvisorThresholds th;
	std::set<std::string> skipped; /* Suggestion::id values to leave out */
};

/* The camera's per-channel response to the gray patches, linear camera /
 * reference, geometric mean over the usable grays: exactly the `gm` of
 * calibrate.py camera_advice() (patches from ChartDef grays via
 * patchIsGray). nullopt when no gray patch was read. Feeds the gains maths:
 * rgain' = rgain * (gm[1]/gm[0])^0.7, bgain' = bgain * (gm[1]/gm[2])^0.7 */
std::optional<Vec3> grayBalance(const Measured &measured);

/* The ranked cards for this measurement. Empty when nothing is out of
 * range (or everything was skipped). advice.facts drives the ranking;
 * advice.items supply suggestedKelvin wording only. gray_balance is
 * grayBalance(measured) (needed for WhiteBalanceGains; without it no gains
 * card is made, an instruction card is). Never returns a change outside a
 * control's declared values, never names a non-advisor key. */
std::vector<Suggestion> suggestCameraChanges(const Advice &advice, const std::optional<Vec3> &gray_balance,
					     const CameraState &camera,
					     const AdvisorOptions &options = AdvisorOptions());

/* No issue left among ranks 1-5 (black level does not count) */
bool cameraSettled(const Facts &facts, const AdvisorThresholds &th = AdvisorThresholds());

/* ------------------------------------------------------------ after Apply */

enum class Outcome {
	Better,   /* "Better ✓" */
	NoChange, /* within measuring noise, or a needed fact is missing */
	Worse     /* offer Undo */
};

struct OutcomeDetail {
	Outcome outcome = Outcome::NoChange;
	double before = 0.0; /* the card's metric before / after (see below) */
	double after = 0.0;
};

/* Was the change of suggestion s an improvement? before = facts the card
 * was made from, after = facts of the re-measure.
 * Metric per kind:
 *   exposure kinds / ManualExposureMode:
 *     e = clippedWhite ? 1 + max(0, stops) : |stops|
 *     Better if after in range (|stops| <= 0.33 && !clipped) or e drops by >= 0.1;
 *     Worse if e grows by > 0.1
 *   WhiteBalanceKelvin / ManualColourMode: |mired|; Better if < 8 or drops by >= 2;
 *     Worse if grows by > 2
 *   WhiteBalanceGains: |mired|/8 + |tint|/3; Better if both in range or drops
 *     by >= 0.15; Worse if grows by > 0.15
 *   Saturation: |ratio - 1|; Better if in range or drops by >= 0.02;
 *     Worse if grows by > 0.02
 *   info / instruction kinds: NoChange (they change nothing)
 * Mode switches are never NoChange: Better unless Worse.
 * Collateral: for any non-exposure kind, |stops| growing by > 0.5 is Worse.
 * A missing metric (nullopt fact) gives NoChange. */
OutcomeDetail judgeOutcome(const Suggestion &s, const Facts &before, const Facts &after,
			   const AdvisorThresholds &th = AdvisorThresholds());

/* ------------------------------------------------------------ helpers (tested) */

/* Brightness change in stops going from f-number `from` to `to`:
 * 2*log2(from/to) (opening up = positive) */
double stopsForIris(double from_f, double to_f);
/* log2(to/from): a longer shutter is brighter */
double stopsForShutter(double from_s, double to_s);
/* (to - from) / 6.02 */
double stopsForGain(double from_db, double to_db);
/* Exposure time is a whole number of light flicker periods (1 / (2 *
 * mains_hz)) within 2 %. mains_hz 0 -> false */
bool shutterFlickerSafe(double seconds, int mains_hz);
/* calibrate.py: 1e6 / (1e6 / k + mired_shift) */
double kelvinAfterShift(double kelvin, double mired_shift);
/* The option value whose Kelvin number is nearest (ties: the lower code) */
std::optional<int> snapKelvin(const ControlState &c, double kelvin);
/* Locale-independent "%.*f" with trailing zeros kept as asked */
std::string formatNumber(double v, int decimals);

} // namespace ptzcolor
