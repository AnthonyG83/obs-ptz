/* Camera colour calibration - tests for src/color/camera-advisor
 *
 * SPDX-License-Identifier: GPLv2
 *
 * Built only with -DENABLE_TESTS=ON; run with ctest. Plain checks, no test
 * framework, no OBS, no Qt.
 *
 * Stand-alone build:
 *   clang++ -std=c++17 -O1 -Isrc tests/color/test_camera_advisor.cpp \
 *     src/color/camera-advisor.cpp src/color/color-math.cpp -o atest && ./atest
 *
 * g2Camera() mirrors the metadata ptz-visca-picture.cpp declares for the
 * PTZOptics G2/V60 tables (the Phase 3 contract): keep the two in step.
 */
#include "color/camera-advisor.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>
#include <vector>

using namespace ptzcolor;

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

/* ------------------------------------------------------------ fixtures */

static ControlOption opt(int value, const std::string &label, std::optional<double> number = std::nullopt,
			 const std::string &role = std::string())
{
	ControlOption o;
	o.value = value;
	o.label = label;
	o.number = number;
	o.role = role;
	return o;
}

/* A PTZOptics G2-like camera in manual exposure and colour-temperature
 * white balance: iris F4, shutter 1/60, gain 0, 5600 K, saturation 100%,
 * 50 Hz mains. Codes and numbers as ptz-visca-picture.cpp declares them */
static CameraState g2Camera()
{
	CameraState cam;
	cam.canApply = true;
	cam.fps = 30.0;
	cam.mainsHz = 50;

	ControlState ae;
	ae.key = kKeyExposureMode;
	ae.label = "Exposure mode";
	ae.options = {opt(0x00, "Auto", std::nullopt, kRoleAuto), opt(0x03, "Manual", std::nullopt, kRoleManual),
		      opt(0x0a, "Shutter priority", std::nullopt, kRoleShutterPriority),
		      opt(0x0b, "Iris priority", std::nullopt, kRoleIrisPriority),
		      opt(0x0d, "Bright", std::nullopt, kRoleBright)};
	ae.value = 0x03;
	cam.controls[ae.key] = ae;

	ControlState shutter;
	shutter.key = kKeyShutter;
	shutter.label = "Shutter";
	shutter.unit = ControlUnit::ShutterSeconds;
	const int den[] = {30, 60, 90, 100, 125, 180, 250, 350, 500, 725, 1000, 1500, 2000, 3000, 4000, 6000, 10000};
	for (int i = 0; i < 17; i++)
		shutter.options.push_back(opt(i + 1, "1/" + std::to_string(den[i]), 1.0 / den[i]));
	shutter.value = 2; /* 1/60 */
	cam.controls[shutter.key] = shutter;

	ControlState iris;
	iris.key = kKeyIris;
	iris.label = "Iris";
	iris.unit = ControlUnit::FNumber;
	iris.options.push_back(opt(0, "Closed"));
	const double f[] = {11, 9.6, 8, 6.8, 5.6, 4.8, 4, 3.4, 2.8, 2.4, 2, 1.8};
	for (int i = 0; i < 12; i++)
		iris.options.push_back(opt(i + 1, "F" + formatNumber(f[i], f[i] == std::floor(f[i]) ? 0 : 1), f[i]));
	iris.value = 7; /* F4 */
	cam.controls[iris.key] = iris;

	ControlState gain;
	gain.key = kKeyGain;
	gain.label = "Gain";
	gain.min = 0;
	gain.max = 7;
	gain.value = 0; /* no dB metadata: the G2 table is unverified */
	cam.controls[gain.key] = gain;

	ControlState flicker;
	flicker.key = kKeyFlicker;
	flicker.label = "Anti-flicker";
	flicker.unit = ControlUnit::Hertz;
	flicker.options = {opt(0, "Off"), opt(1, "50 Hz", 50.0), opt(2, "60 Hz", 60.0)};
	flicker.value = 1;
	cam.controls[flicker.key] = flicker;

	ControlState wb;
	wb.key = kKeyWbMode;
	wb.label = "White balance";
	wb.options = {opt(0x00, "Auto", std::nullopt, kRoleAuto),
		      opt(0x01, "Indoor", std::nullopt, kRoleIndoor),
		      opt(0x02, "Outdoor", std::nullopt, kRoleOutdoor),
		      opt(0x03, "One push", std::nullopt, kRoleOnePush),
		      opt(0x05, "Manual", std::nullopt, kRoleManual),
		      opt(0x20, "Colour temperature", std::nullopt, kRoleColourTemp)};
	wb.value = 0x20;
	cam.controls[wb.key] = wb;

	ControlState rgain;
	rgain.key = kKeyRedGain;
	rgain.label = "Red gain";
	rgain.min = 0;
	rgain.max = 255;
	rgain.value = 128;
	rgain.active = false; /* only in manual white balance */
	cam.controls[rgain.key] = rgain;
	ControlState bgain = rgain;
	bgain.key = kKeyBlueGain;
	bgain.label = "Blue gain";
	cam.controls[bgain.key] = bgain;

	ControlState ct;
	ct.key = kKeyColourTemp;
	ct.label = "Colour temperature";
	ct.unit = ControlUnit::Kelvin;
	for (int i = 0; i <= 0x37; i++)
		ct.options.push_back(opt(i, std::to_string(2500 + i * 100) + " K", 2500.0 + i * 100));
	ct.value = 31; /* 5600 K */
	cam.controls[ct.key] = ct;

	ControlState sat;
	sat.key = kKeySaturation;
	sat.label = "Saturation";
	sat.unit = ControlUnit::Percent;
	for (int i = 0; i <= 14; i++)
		sat.options.push_back(opt(i, std::to_string(60 + i * 10) + "%", 60.0 + i * 10));
	sat.value = 4; /* 100% */
	cam.controls[sat.key] = sat;
	return cam;
}

static Advice adviceWith(std::optional<double> stops, std::optional<double> mired, std::optional<double> tint,
			 std::optional<double> sat, bool clipped = false)
{
	Advice a;
	a.facts.exposureStops = stops;
	a.facts.miredShift = mired;
	a.facts.tintPercent = tint;
	a.facts.saturationRatio = sat;
	a.facts.clippedWhite = clipped;
	return a;
}

/* Every change names an advisor key and a declared value */
static void checkChangesLegal(const std::vector<Suggestion> &list, const CameraState &cam)
{
	for (const auto &s : list) {
		for (const auto &ch : s.changes) {
			CHECK(isAdvisorKey(ch.key));
			auto c = cam.find(ch.key);
			CHECK(c != nullptr);
			if (c)
				CHECK(c->allows(ch.to));
		}
		CHECK(!s.textKey.empty());
		CHECK(!s.instructionKey.empty());
		if (s.kind == SuggestionKind::BlackLevelInfo)
			CHECK(s.changes.empty() && !s.applicable);
	}
}

/* ------------------------------------------------------------ helpers (complete in the contract) */

static void test_helpers()
{
	context = "helpers";
	CHECK_NEAR(stopsForIris(4.0, 2.8), 1.03, 0.01);
	CHECK_NEAR(stopsForIris(2.8, 4.0), -1.03, 0.01);
	CHECK_NEAR(stopsForShutter(1.0 / 60, 1.0 / 30), 1.0, 1e-9);
	CHECK_NEAR(stopsForGain(0, 6.02), 1.0, 1e-9);
	CHECK(shutterFlickerSafe(1.0 / 50, 50));
	CHECK(shutterFlickerSafe(1.0 / 100, 50));
	CHECK(!shutterFlickerSafe(1.0 / 60, 50));
	CHECK(shutterFlickerSafe(1.0 / 60, 60));
	CHECK(shutterFlickerSafe(1.0 / 120, 60));
	CHECK(!shutterFlickerSafe(1.0 / 100, 60));
	CHECK(!shutterFlickerSafe(1.0 / 60, 0));
	CHECK_NEAR(kelvinAfterShift(5600, 13.0), 5220.0, 1.0);
	CHECK(formatNumber(2.75, 1) == "2.8" || formatNumber(2.75, 1) == "2.7");
	CHECK(formatNumber(5200, 0) == "5200");

	CameraState cam = g2Camera();
	auto ct = cam.find(kKeyColourTemp);
	CHECK(ct && snapKelvin(*ct, 5220.0) == 27); /* 5200 K */
	CHECK(ct && ct->labelFor(27) == "5200 K");
	auto iris = cam.find(kKeyIris);
	CHECK(iris && iris->allows(9) && !iris->allows(13));
	CHECK(iris && iris->number(0) == std::nullopt);
	auto gain = cam.find(kKeyGain);
	CHECK(gain && gain->allows(7) && !gain->allows(8) && !gain->allows(-1));
	auto wb = cam.find(kKeyWbMode);
	CHECK(wb && wb->valueForRole(kRoleManual) == 0x05);
	CHECK(wb && wb->role(0x20) == kRoleColourTemp);
	CHECK(cam.canChange(kKeyIris));
	CHECK(!cam.canChange(kKeyRedGain)); /* inactive */
	CHECK(isAdvisorKey("iris") && !isAdvisorKey("flicker") && !isAdvisorKey("zoom"));
}

/* ------------------------------------------------------------ advisor */

static const Suggestion *byId(const std::vector<Suggestion> &list, const std::string &id)
{
	for (const auto &s : list)
		if (s.id == id)
			return &s;
	return nullptr;
}

static bool hasChange(const Suggestion &s, const std::string &key, int from, int to)
{
	for (const auto &ch : s.changes)
		if (ch.key == key && ch.from == from && ch.to == to)
			return true;
	return false;
}

static void setValue(CameraState &cam, const char *key, int v)
{
	cam.controls[key].value = v;
}

/* Exposure cards are tested with the colour facts in range */
static std::vector<Suggestion> exposureFor(const CameraState &cam, double stops, bool clipped = false)
{
	auto list = suggestCameraChanges(adviceWith(stops, 0.0, 0.0, 1.0, clipped), std::nullopt, cam);
	checkChangesLegal(list, cam);
	return list;
}

static void test_keys()
{
	context = "keys";
	CHECK(advisorKeys().size() == 9);
	for (const auto &k : advisorKeys())
		CHECK(k != kKeyFlicker && k != "zoom" && k != "focus" && k != "pan" && k != "tilt");
}

static void test_ranking()
{
	context = "ranking";
	CameraState cam = g2Camera();
	/* too dark 1.2 stops, orange 13 mired, green 4 %, muted 0.8 */
	Advice adv = adviceWith(-1.2, 13.0, 4.0, 0.8);
	adv.items.push_back(AdviceItem{AdviceKind::BlacksLifted, 0.0, std::nullopt, std::nullopt});
	auto list = suggestCameraChanges(adv, std::nullopt, cam);
	checkChangesLegal(list, cam);
	CHECK(list.size() == 5);
	if (list.size() == 5) {
		/* [0] open the lens F4 -> F2.8, capped at about one stop */
		CHECK(list[0].kind == SuggestionKind::ExposureIris && list[0].id == "exposure");
		CHECK(list[0].issue == Issue::TooDark);
		CHECK(hasChange(list[0], kKeyIris, 7, 9) && list[0].changes.size() == 1);
		CHECK(list[0].applicable && !list[0].instructionOnly());
		CHECK(list[0].textKey == "PTZ.Colour.Suggest.TooDark.Iris");
		CHECK(list[0].textArgs == std::vector<std::string>({"F4", "F2.8"}));
		CHECK(list[0].instructionKey == "PTZ.Colour.Suggest.Do.TooDark");
		CHECK_NEAR(list[0].expected, 1.03, 0.01);
		/* [1] 5600 K -> 5200 K */
		CHECK(list[1].kind == SuggestionKind::WhiteBalanceKelvin && list[1].id == "white_balance");
		CHECK(list[1].issue == Issue::TooWarm);
		CHECK(hasChange(list[1], kKeyColourTemp, 31, 27) && list[1].applicable);
		CHECK(list[1].textKey == "PTZ.Colour.Suggest.TooWarm.Kelvin");
		CHECK(list[1].textArgs == std::vector<std::string>({"5600 K", "5200 K"}));
		/* [2] tint: one-push, then manual gains */
		CHECK(list[2].kind == SuggestionKind::WhiteBalanceGains && list[2].id == "tint");
		CHECK(list[2].onePushFirst && list[2].applicable);
		CHECK(list[2].changes.size() == 1 && hasChange(list[2], kKeyWbMode, 0x20, 0x05));
		CHECK(list[2].textKey == "PTZ.Colour.Suggest.TintGreen.OnePush" && list[2].textArgs.empty());
		CHECK(list[2].instructionKey == "PTZ.Colour.Suggest.Do.TintGreen");
		/* [3] saturation +2 codes (round half to even of 2.5) */
		CHECK(list[3].kind == SuggestionKind::Saturation && hasChange(list[3], kKeySaturation, 4, 6));
		CHECK(list[3].textArgs == std::vector<std::string>({"100%", "120%"}));
		CHECK(list[3].textKey == "PTZ.Colour.Suggest.ColoursMuted.Saturation");
		/* [4] black level: information only */
		CHECK(list[4].kind == SuggestionKind::BlackLevelInfo && list[4].id == "black");
		CHECK(list[4].textKey == "PTZ.Colour.Suggest.BlacksLifted" && !list[4].applicable);
		CHECK(list[4].instructionKey == "PTZ.Colour.Suggest.Do.BlacksLifted");
	}

	/* Clipped white wins (even with the exposure average in range) */
	list = suggestCameraChanges(adviceWith(0.1, 20.0, 0.0, 1.0, true), std::nullopt, cam);
	checkChangesLegal(list, cam);
	CHECK(list.size() == 2);
	if (list.size() == 2) {
		CHECK(list[0].issue == Issue::WhiteClipped && list[0].kind == SuggestionKind::ExposureIris);
		CHECK(hasChange(list[0], kKeyIris, 7, 6)); /* F4 -> F4.8, at least half a stop down */
		CHECK(list[0].textKey == "PTZ.Colour.Suggest.WhiteClipped.Iris");
		CHECK(list[0].expected < -0.5 + 0.17 && list[0].expected > -1.0);
		CHECK(list[1].kind == SuggestionKind::WhiteBalanceKelvin);
	}

	/* Only the lower ranks: saturation comes first */
	list = suggestCameraChanges(adviceWith(0.2, 3.0, 1.0, 1.3), std::nullopt, cam);
	CHECK(list.size() == 1 && list[0].kind == SuggestionKind::Saturation && list[0].issue == Issue::ColoursStrong);
	/* Tint ranks before saturation */
	list = suggestCameraChanges(adviceWith(0.0, 0.0, -5.0, 0.7), std::nullopt, cam);
	CHECK(list.size() == 2 && list[0].id == "tint" && list[0].issue == Issue::TintMagenta &&
	      list[1].id == "saturation");

	/* Nothing to do */
	CHECK(suggestCameraChanges(adviceWith(0.33, 7.9, 2.9, 0.85), std::nullopt, cam).empty());
	CHECK(suggestCameraChanges(adviceWith(std::nullopt, std::nullopt, std::nullopt, std::nullopt), std::nullopt,
				   cam)
		      .empty());

	/* Skipped ids are left out */
	AdvisorOptions opt;
	opt.skipped = {"exposure", "white_balance"};
	list = suggestCameraChanges(adviceWith(-1.2, 13.0, 4.0, 0.8), std::nullopt, cam, opt);
	CHECK(!list.empty() && list[0].id == "tint");
	CHECK(!byId(list, "exposure") && !byId(list, "white_balance"));
	opt.skipped = {"exposure", "white_balance", "tint", "saturation"};
	CHECK(suggestCameraChanges(adviceWith(-1.2, 13.0, 4.0, 0.8), std::nullopt, cam, opt).empty());
	/* ids are stable across re-measures */
	auto a = suggestCameraChanges(adviceWith(-1.2, 13.0, 4.0, 0.8), std::nullopt, cam);
	auto b = suggestCameraChanges(adviceWith(-0.6, 9.0, 3.5, 0.84), std::nullopt, cam);
	CHECK(a.size() == b.size());
	for (size_t i = 0; i < a.size() && i < b.size(); i++)
		CHECK(a[i].id == b[i].id);
}

static void test_settled()
{
	context = "settled";
	CHECK(cameraSettled(adviceWith(0.33, 7.9, 2.9, 0.85).facts));
	CHECK(cameraSettled(adviceWith(-0.33, -7.9, -2.9, 1.15).facts));
	CHECK(cameraSettled(adviceWith(std::nullopt, std::nullopt, std::nullopt, std::nullopt).facts));
	CHECK(!cameraSettled(adviceWith(0.0, 0.0, 0.0, 1.0, true).facts));
	CHECK(!cameraSettled(adviceWith(0.34, 0.0, 0.0, 1.0).facts));
	CHECK(!cameraSettled(adviceWith(0.0, -8.0, 0.0, 1.0).facts));
	CHECK(!cameraSettled(adviceWith(0.0, 0.0, 3.0, 1.0).facts));
	CHECK(!cameraSettled(adviceWith(0.0, 0.0, 0.0, 0.84).facts));
	CHECK(!cameraSettled(adviceWith(0.0, 0.0, 0.0, 1.16).facts));
	/* black level does not count */
	Advice adv = adviceWith(0.0, 0.0, 0.0, 1.0);
	adv.items.push_back(AdviceItem{AdviceKind::BlacksCrushed, 0.0, std::nullopt, std::nullopt});
	CHECK(cameraSettled(adv.facts));
}

static void test_exposure_iris()
{
	context = "exposure iris";
	CameraState cam = g2Camera();
	/* half a stop dark: F4 -> F3.4 (0.47 stop) */
	auto list = exposureFor(cam, -0.5);
	CHECK(list.size() == 1 && list[0].kind == SuggestionKind::ExposureIris && hasChange(list[0], kKeyIris, 7, 8));
	/* just too bright: F4 -> F4.8 */
	list = exposureFor(cam, 0.34);
	CHECK(list.size() == 1 && list[0].issue == Issue::TooBright && hasChange(list[0], kKeyIris, 7, 6));
	CHECK(list.size() == 1 && list[0].textKey == "PTZ.Colour.Suggest.TooBright.Iris");
	/* in range: nothing */
	CHECK(exposureFor(cam, 0.3).empty());
	CHECK(exposureFor(cam, -0.33).empty());
	/* 3 stops dark: still only about one stop per Apply */
	list = exposureFor(cam, -3.0);
	CHECK(list.size() == 1 && hasChange(list[0], kKeyIris, 7, 9));
	CHECK(list.size() == 1 && std::fabs(list[0].expected) <= 1.0 + 0.17);
	/* 3 stops bright from F4: F5.6 (0.97 stop), not further */
	list = exposureFor(cam, 3.0);
	CHECK(list.size() == 1 && hasChange(list[0], kKeyIris, 7, 5));
	/* a coarse iris table whose only step up is 1.5 stops: over the cap,
	 * so the iris is "at its limit" and gain is used */
	CameraState coarse = g2Camera();
	coarse.mainsHz = 0;
	coarse.controls[kKeyIris].options = {opt(0, "Closed"), opt(1, "F4", 4.0), opt(2, "F2.4", 2.4)};
	setValue(coarse, kKeyIris, 1);
	list = exposureFor(coarse, -1.0);
	CHECK(list.size() == 1 && list[0].kind == SuggestionKind::ExposureGain);
	/* ...but 1.47 stops is within the cap plus code-grid tolerance of a
	 * looser cap */
	AdvisorOptions loose;
	loose.th.maxStopsPerStep = 1.5;
	list = suggestCameraChanges(adviceWith(-2.0, 0.0, 0.0, 1.0), std::nullopt, coarse, loose);
	CHECK(list.size() == 1 && hasChange(list[0], kKeyIris, 1, 2));
	/* iris value unknown: not suggested (falls through to gain here) */
	cam.controls[kKeyIris].value.reset();
	list = exposureFor(cam, -1.0);
	CHECK(list.size() == 1 && list[0].kind != SuggestionKind::ExposureIris);
	/* never "Closed" (code 0, no f-number) */
	cam = g2Camera();
	setValue(cam, kKeyIris, 1); /* F11 */
	cam.mainsHz = 0;
	list = exposureFor(cam, 2.0);
	CHECK(list.size() == 1 && list[0].kind == SuggestionKind::ExposureInstruction);
	CHECK(list.size() == 1 && list[0].textKey == "PTZ.Colour.Advice.TooBright" && list[0].changes.empty() &&
	      list[0].instructionOnly() && list[0].instructionKey == "PTZ.Colour.Suggest.Do.TooBright");
}

static void test_exposure_fallbacks()
{
	context = "exposure fallbacks";
	CameraState cam = g2Camera();
	/* iris fully open, 50 Hz: 1/30 is not flicker-safe -> gain one code */
	setValue(cam, kKeyIris, 12);
	auto list = exposureFor(cam, -1.0);
	CHECK(list.size() == 1 && list[0].kind == SuggestionKind::ExposureGain && hasChange(list[0], kKeyGain, 0, 1));
	CHECK(list.size() == 1 && list[0].textKey == "PTZ.Colour.Suggest.TooDark.Gain" &&
	      list[0].textArgs == std::vector<std::string>({"0", "1"}) && list[0].applicable);

	/* 60 Hz at 30 fps: 1/60 -> 1/30 is safe and one frame long */
	cam.mainsHz = 60;
	cam.fps = 30.0;
	list = exposureFor(cam, -1.0);
	CHECK(list.size() == 1 && list[0].kind == SuggestionKind::ExposureShutter &&
	      hasChange(list[0], kKeyShutter, 2, 1));
	CHECK(list.size() == 1 && list[0].textKey == "PTZ.Colour.Suggest.TooDark.Shutter" &&
	      list[0].textArgs == std::vector<std::string>({"1/60", "1/30"}));
	CHECK(list.size() == 1 && std::fabs(list[0].expected - 1.0) < 1e-6);
	/* 60 Hz at 60 fps: 1/30 is longer than a frame -> gain */
	cam.fps = 60.0;
	list = exposureFor(cam, -1.0);
	CHECK(list.size() == 1 && list[0].kind == SuggestionKind::ExposureGain);
	/* mains unknown: shutter never suggested */
	cam.fps = 30.0;
	cam.mainsHz = 0;
	list = exposureFor(cam, -1.0);
	CHECK(list.size() == 1 && list[0].kind == SuggestionKind::ExposureGain);
	/* gain at its top too: instruction only */
	setValue(cam, kKeyGain, 7);
	list = exposureFor(cam, -1.0);
	CHECK(list.size() == 1 && list[0].kind == SuggestionKind::ExposureInstruction && !list[0].applicable);
	CHECK(list.size() == 1 && list[0].textKey == "PTZ.Colour.Advice.TooDark");

	/* gain with dB metadata: picks by stops (6 dB = 1 stop) */
	cam = g2Camera();
	setValue(cam, kKeyIris, 12);
	cam.mainsHz = 0;
	auto &gain = cam.controls[kKeyGain];
	gain.unit = ControlUnit::Decibel;
	for (int i = 0; i <= 7; i++)
		gain.rangeNumbers[i] = 3.0 * i;
	list = exposureFor(cam, -1.0);
	CHECK(list.size() == 1 && hasChange(list[0], kKeyGain, 0, 2));
	CHECK(list.size() == 1 && list[0].textArgs == std::vector<std::string>({"0 dB", "6 dB"}));
	CHECK(list.size() == 1 && std::fabs(list[0].expected - 6.0 / 6.02) < 1e-6);
	/* and down when too bright, iris closed as far as it goes */
	setValue(cam, kKeyIris, 1);
	setValue(cam, kKeyGain, 5);
	list = exposureFor(cam, 0.5);
	CHECK(list.size() == 1 && hasChange(list[0], kKeyGain, 5, 4)); /* -3 dB ~ -0.5 stop */

	/* too bright with the iris at F11: faster shutter, flicker-safe */
	cam = g2Camera();
	setValue(cam, kKeyIris, 1);
	list = exposureFor(cam, 1.0);
	CHECK(list.size() == 1 && list[0].kind == SuggestionKind::ExposureShutter &&
	      hasChange(list[0], kKeyShutter, 2, 4)); /* 1/60 -> 1/100 at 50 Hz */
	CHECK(list.size() == 1 && list[0].textKey == "PTZ.Colour.Suggest.TooBright.Shutter");
	/* 60 Hz: no faster safe shutter in the table (1/120 missing) -> gain, at 0 -> instruction */
	cam.mainsHz = 60;
	list = exposureFor(cam, 1.0);
	CHECK(list.size() == 1 && list[0].kind == SuggestionKind::ExposureInstruction);
	setValue(cam, kKeyGain, 3);
	list = exposureFor(cam, 1.0);
	CHECK(list.size() == 1 && hasChange(list[0], kKeyGain, 3, 2));
	CHECK(list.size() == 1 && list[0].textKey == "PTZ.Colour.Suggest.TooBright.Gain");
	/* clipped white: iris at F11 -> shutter */
	cam.mainsHz = 50;
	list = exposureFor(cam, 0.0, true);
	CHECK(list.size() == 1 && list[0].kind == SuggestionKind::ExposureShutter &&
	      list[0].textKey == "PTZ.Colour.Suggest.WhiteClipped.Shutter");
}

/* Flicker-safe slower shutter from 1/125 with the iris fully open, for
 * every mains / frame-rate combination */
static void test_flicker_matrix()
{
	struct Case {
		int mains;
		double fps;
		int expect_code; /* 0 = no shutter card */
	};
	/* 50 Hz: only 1/100 is flicker-safe in the G2 table (1/50 is missing).
	 * 60 Hz: 1/60 (1.06 stop, and no longer than a frame even at 60 fps);
	 * 1/30 is two stops, over the cap */
	const Case cases[] = {{50, 25.0, 4}, {50, 30.0, 4}, {50, 50.0, 4}, {50, 60.0, 4},
			      {60, 25.0, 2}, {60, 30.0, 2}, {60, 50.0, 2}, {60, 60.0, 2}};
	for (const auto &c : cases) {
		context = "flicker " + std::to_string(c.mains) + " Hz " + formatNumber(c.fps, 0) + " fps";
		CameraState cam = g2Camera();
		cam.mainsHz = c.mains;
		cam.fps = c.fps;
		setValue(cam, kKeyIris, 12);
		setValue(cam, kKeyShutter, 5); /* 1/125 */
		auto list = exposureFor(cam, -1.0);
		CHECK(list.size() == 1);
		if (list.size() != 1)
			continue;
		if (c.expect_code) {
			CHECK(list[0].kind == SuggestionKind::ExposureShutter);
			CHECK(hasChange(list[0], kKeyShutter, 5, c.expect_code));
		} else {
			CHECK(list[0].kind == SuggestionKind::ExposureGain);
		}
		for (const auto &ch : list[0].changes) {
			if (ch.key != kKeyShutter)
				continue;
			auto secs = cam.find(kKeyShutter)->number(ch.to);
			CHECK(secs && shutterFlickerSafe(*secs, c.mains));
			CHECK(secs && *secs <= 1.0 / c.fps + 1e-9);
		}
	}
	/* faster shutter when too bright, iris closed down: 1/30 -> 1/60 at 60 Hz */
	context = "flicker faster";
	CameraState cam = g2Camera();
	cam.mainsHz = 60;
	setValue(cam, kKeyIris, 1);
	setValue(cam, kKeyShutter, 1);
	auto list = exposureFor(cam, 1.0);
	CHECK(list.size() == 1 && hasChange(list[0], kKeyShutter, 1, 2));
}

static void test_exposure_modes()
{
	context = "exposure modes";
	CameraState cam = g2Camera();
	cam.controls[kKeyExposureMode].value = 0x00; /* Auto */
	cam.controls[kKeyIris].active = false;
	cam.controls[kKeyShutter].active = false;
	cam.controls[kKeyGain].active = false;
	auto list = exposureFor(cam, -1.0);
	CHECK(list.size() == 2);
	if (list.size() == 2) {
		CHECK(list[0].kind == SuggestionKind::ManualExposureMode && list[0].id == "mode_exposure");
		CHECK(hasChange(list[0], kKeyExposureMode, 0x00, 0x03) && list[0].applicable);
		CHECK(list[0].textKey == "PTZ.Colour.Suggest.ManualExposure" && list[0].textArgs.empty());
		CHECK(list[0].instructionKey == "PTZ.Colour.Suggest.Do.ManualExposure");
		CHECK(list[0].issue == Issue::TooDark);
		/* the card after it depends on the switch: shown, but not applicable yet */
		CHECK(list[1].kind == SuggestionKind::ExposureIris && hasChange(list[1], kKeyIris, 7, 9));
		CHECK(!list[1].applicable);
	}
	/* mode card skipped: plain instruction */
	AdvisorOptions opt;
	opt.skipped = {"mode_exposure"};
	list = suggestCameraChanges(adviceWith(-1.0, 0.0, 0.0, 1.0), std::nullopt, cam, opt);
	CHECK(list.size() == 1 && list[0].kind == SuggestionKind::ExposureInstruction);
	/* in range: no mode card even in Auto */
	CHECK(exposureFor(cam, 0.1).empty());
	/* no manual role: no mode card */
	cam.controls[kKeyExposureMode].options.erase(cam.controls[kKeyExposureMode].options.begin() + 1);
	list = exposureFor(cam, -1.0);
	CHECK(list.size() == 1 && list[0].kind == SuggestionKind::ExposureInstruction);

	/* shutter priority: shutter active only. No mode card; no safe slower
	 * shutter at 50 Hz -> instruction */
	cam = g2Camera();
	cam.controls[kKeyExposureMode].value = 0x0a;
	cam.controls[kKeyIris].active = false;
	cam.controls[kKeyGain].active = false;
	list = exposureFor(cam, -1.0);
	CHECK(list.size() == 1 && list[0].kind == SuggestionKind::ExposureInstruction);
	/* iris priority: the iris works */
	cam = g2Camera();
	cam.controls[kKeyExposureMode].value = 0x0b;
	cam.controls[kKeyShutter].active = false;
	cam.controls[kKeyGain].active = false;
	list = exposureFor(cam, -1.0);
	CHECK(list.size() == 1 && list[0].kind == SuggestionKind::ExposureIris && list[0].applicable);
}

static void test_white_balance_kelvin()
{
	context = "kelvin";
	CameraState cam = g2Camera();
	/* too blue: 5600 K -> 6000 K */
	auto list = suggestCameraChanges(adviceWith(0.0, -12.0, 0.0, 1.0), std::nullopt, cam);
	checkChangesLegal(list, cam);
	CHECK(list.size() == 1 && list[0].kind == SuggestionKind::WhiteBalanceKelvin &&
	      list[0].issue == Issue::TooCool);
	CHECK(list.size() == 1 && hasChange(list[0], kKeyColourTemp, 31, 35) &&
	      list[0].textKey == "PTZ.Colour.Suggest.TooCool.Kelvin" &&
	      list[0].textArgs == std::vector<std::string>({"5600 K", "6000 K"}));
	CHECK(list.size() == 1 && list[0].instructionKey == "PTZ.Colour.Suggest.Do.TooCool");
	/* just at the threshold: 8 mired -> 5360 K -> 5400 K */
	list = suggestCameraChanges(adviceWith(0.0, 8.0, 0.0, 1.0), std::nullopt, cam);
	CHECK(list.size() == 1 && hasChange(list[0], kKeyColourTemp, 31, 29));
	/* snapping: ties go to the lower code */
	auto ct = cam.find(kKeyColourTemp);
	CHECK(ct && snapKelvin(*ct, 5250.0) == 27);
	CHECK(ct && snapKelvin(*ct, 100.0) == 0 && snapKelvin(*ct, 20000.0) == 0x37);

	/* a coarse table where the snapped value is the current one: one code */
	CameraState coarse = g2Camera();
	auto &cc = coarse.controls[kKeyColourTemp];
	cc.options.clear();
	for (int i = 0; i <= 10; i++)
		cc.options.push_back(opt(i, std::to_string(3000 + 500 * i) + " K", 3000.0 + 500 * i));
	cc.value = 5; /* 5500 K; +8 mired -> 5265 K, nearest is still 5500 K */
	list = suggestCameraChanges(adviceWith(0.0, 8.0, 0.0, 1.0), std::nullopt, coarse);
	checkChangesLegal(list, coarse);
	CHECK(list.size() == 1 && hasChange(list[0], kKeyColourTemp, 5, 4));
	list = suggestCameraChanges(adviceWith(0.0, -8.0, 0.0, 1.0), std::nullopt, coarse);
	CHECK(list.size() == 1 && hasChange(list[0], kKeyColourTemp, 5, 6));

	/* at the bottom of the range and still orange: fine-tune in manual instead */
	setValue(cam, kKeyColourTemp, 0); /* 2500 K */
	list = suggestCameraChanges(adviceWith(0.0, 8.0, 4.0, 1.0), std::nullopt, cam);
	checkChangesLegal(list, cam);
	CHECK(list.size() == 1 && list[0].kind == SuggestionKind::WhiteBalanceGains && list[0].onePushFirst &&
	      list[0].id == "white_balance"); /* covers the tint too */
}

static void test_white_balance_modes()
{
	context = "wb modes";
	/* Auto white balance: switch to colour temperature first */
	CameraState cam = g2Camera();
	setValue(cam, kKeyWbMode, 0x00);
	cam.controls[kKeyColourTemp].active = false;
	auto list = suggestCameraChanges(adviceWith(0.0, 12.0, 0.0, 1.0), std::nullopt, cam);
	checkChangesLegal(list, cam);
	CHECK(list.size() == 2);
	if (list.size() == 2) {
		CHECK(list[0].kind == SuggestionKind::ManualColourMode && list[0].id == "mode_colour");
		CHECK(hasChange(list[0], kKeyWbMode, 0x00, 0x20) && list[0].applicable);
		CHECK(list[0].textKey == "PTZ.Colour.Suggest.ManualColour");
		CHECK(list[0].textArgs == std::vector<std::string>({"Colour temperature"}));
		CHECK(list[0].instructionKey == "PTZ.Colour.Suggest.Do.ManualColour");
		CHECK(list[0].instructionArgs == std::vector<std::string>({"Colour temperature"}));
		CHECK(list[1].kind == SuggestionKind::WhiteBalanceKelvin && !list[1].applicable);
	}
	/* mode card before the colour card, after the exposure card */
	list = suggestCameraChanges(adviceWith(-1.0, 12.0, 0.0, 1.0), std::nullopt, cam);
	CHECK(list.size() == 3 && list[0].id == "exposure" && list[1].id == "mode_colour" &&
	      list[2].id == "white_balance");
	/* skipped: instruction without a value */
	AdvisorOptions o;
	o.skipped = {"mode_colour"};
	list = suggestCameraChanges(adviceWith(0.0, 12.0, 0.0, 1.0), std::nullopt, cam, o);
	CHECK(list.size() == 1 && list[0].kind == SuggestionKind::WhiteBalanceInstruction &&
	      list[0].textKey == "PTZ.Colour.Advice.TooWarmNoValue" && list[0].changes.empty() &&
	      list[0].instructionKey == "PTZ.Colour.Suggest.Do.TooWarm");
	list = suggestCameraChanges(adviceWith(0.0, -12.0, 0.0, 1.0), std::nullopt, cam, o);
	CHECK(list.size() == 1 && list[0].textKey == "PTZ.Colour.Advice.TooCoolNoValue");
	/* Indoor preset: also switched */
	setValue(cam, kKeyWbMode, 0x01);
	list = suggestCameraChanges(adviceWith(0.0, 12.0, 0.0, 1.0), std::nullopt, cam);
	CHECK(!list.empty() && list[0].kind == SuggestionKind::ManualColourMode &&
	      hasChange(list[0], kKeyWbMode, 0x01, 0x20));

	/* No colour-temperature mode: one-push then manual gains, covering tint */
	cam = g2Camera();
	cam.controls.erase(kKeyColourTemp);
	auto &wb = cam.controls[kKeyWbMode];
	wb.options.pop_back(); /* drop the colour temperature option */
	wb.value = 0x00;
	list = suggestCameraChanges(adviceWith(0.0, 12.0, 4.0, 1.0), std::nullopt, cam);
	checkChangesLegal(list, cam);
	CHECK(list.size() == 1 && list[0].kind == SuggestionKind::WhiteBalanceGains && list[0].onePushFirst);
	CHECK(list.size() == 1 && list[0].id == "white_balance" && hasChange(list[0], kKeyWbMode, 0x00, 0x05) &&
	      list[0].textKey == "PTZ.Colour.Suggest.TooWarm.OnePush" && list[0].applicable);
	/* not even manual white balance: instruction cards */
	wb.options = {opt(0x00, "Auto", std::nullopt, kRoleAuto)};
	list = suggestCameraChanges(adviceWith(0.0, 12.0, 4.0, 1.0), std::nullopt, cam);
	CHECK(list.size() == 2 && list[0].kind == SuggestionKind::WhiteBalanceInstruction &&
	      list[1].kind == SuggestionKind::WhiteBalanceInstruction);
	CHECK(list.size() == 2 && list[1].textKey == "PTZ.Colour.Advice.TintGreen" &&
	      list[1].instructionKey == "PTZ.Colour.Suggest.Do.TintGreen");
	list = suggestCameraChanges(adviceWith(0.0, 0.0, -4.0, 1.0), std::nullopt, cam);
	CHECK(list.size() == 1 && list[0].textKey == "PTZ.Colour.Advice.TintMagenta");
}

static CameraState manualWbCamera()
{
	CameraState cam = g2Camera();
	cam.controls[kKeyWbMode].value = 0x05;
	cam.controls[kKeyRedGain].active = true;
	cam.controls[kKeyBlueGain].active = true;
	cam.controls[kKeyColourTemp].active = false;
	return cam;
}

static void test_white_balance_gains()
{
	context = "gains";
	CameraState cam = manualWbCamera();
	Vec3 gm = {1.3, 1.0, 0.8};
	auto list = suggestCameraChanges(adviceWith(0.0, 25.0, 4.0, 1.0), gm, cam);
	checkChangesLegal(list, cam);
	int r_to = (int)std::lround(128 * std::pow(1.0 / 1.3, 0.7)); /* 107 */
	int b_to = (int)std::lround(128 * std::pow(1.0 / 0.8, 0.7)); /* 150 */
	CHECK(r_to == 107 && b_to == 150);
	/* one card covers warm and green */
	CHECK(list.size() == 1);
	if (list.size() == 1) {
		CHECK(list[0].kind == SuggestionKind::WhiteBalanceGains && !list[0].onePushFirst);
		CHECK(list[0].id == "white_balance" && list[0].issue == Issue::TooWarm);
		CHECK(hasChange(list[0], kKeyRedGain, 128, r_to) && hasChange(list[0], kKeyBlueGain, 128, b_to));
		CHECK(list[0].changes.size() == 2 && list[0].changes[0].key == kKeyRedGain);
		CHECK(list[0].textKey == "PTZ.Colour.Suggest.TooWarm.Gains");
		CHECK(list[0].textArgs == std::vector<std::string>({"128", "107", "128", "150"}));
		CHECK(list[0].applicable);
	}
	/* clamp: at most 24 codes per Apply */
	list = suggestCameraChanges(adviceWith(0.0, 60.0, 0.0, 1.0), Vec3{2.0, 1.0, 0.5}, cam);
	CHECK(list.size() == 1 && hasChange(list[0], kKeyRedGain, 128, 104) &&
	      hasChange(list[0], kKeyBlueGain, 128, 152));
	/* clamp: the control's range; an unchanged gain is not sent */
	setValue(cam, kKeyRedGain, 250);
	list = suggestCameraChanges(adviceWith(0.0, -20.0, 0.0, 1.0), Vec3{0.5, 1.0, 1.0}, cam);
	checkChangesLegal(list, cam);
	CHECK(list.size() == 1 && list[0].changes.size() == 1 && hasChange(list[0], kKeyRedGain, 250, 255));
	CHECK(list.size() == 1 && list[0].issue == Issue::TooCool);
	/* tint only: a gains card with the tint id */
	cam = manualWbCamera();
	list = suggestCameraChanges(adviceWith(0.0, 2.0, 5.0, 1.0), Vec3{0.95, 1.0, 0.95}, cam);
	CHECK(list.size() == 1 && list[0].id == "tint" && list[0].kind == SuggestionKind::WhiteBalanceGains &&
	      list[0].textKey == "PTZ.Colour.Suggest.TintGreen.Gains");
	/* no gray balance: instruction */
	list = suggestCameraChanges(adviceWith(0.0, 25.0, 0.0, 1.0), std::nullopt, cam);
	CHECK(list.size() == 1 && list[0].kind == SuggestionKind::WhiteBalanceInstruction);
	/* nothing would change (balance already neutral): instruction */
	list = suggestCameraChanges(adviceWith(0.0, 9.0, 0.0, 1.0), Vec3{1.0, 1.0, 1.0}, cam);
	CHECK(list.size() == 1 && list[0].kind == SuggestionKind::WhiteBalanceInstruction);
	/* gains not adjustable: card stays, instruction-only */
	cam.controls[kKeyBlueGain].adjustable = false;
	list = suggestCameraChanges(adviceWith(0.0, 25.0, 0.0, 1.0), gm, cam);
	CHECK(list.size() == 1 && list[0].kind == SuggestionKind::WhiteBalanceGains && !list[0].applicable &&
	      !list[0].changes.empty());
	/* tint magenta in colour-temperature mode -> one-push card */
	cam = g2Camera();
	list = suggestCameraChanges(adviceWith(0.0, 0.0, -4.0, 1.0), std::nullopt, cam);
	CHECK(list.size() == 1 && list[0].onePushFirst && list[0].id == "tint" &&
	      list[0].textKey == "PTZ.Colour.Suggest.TintMagenta.OnePush");
	/* one-push from one-push mode: only the switch to manual */
	setValue(cam, kKeyWbMode, 0x03);
	list = suggestCameraChanges(adviceWith(0.0, 0.0, -4.0, 1.0), std::nullopt, cam);
	CHECK(list.size() == 1 && list[0].onePushFirst && hasChange(list[0], kKeyWbMode, 0x03, 0x05));
}

static void test_saturation()
{
	context = "saturation";
	CameraState cam = g2Camera();
	struct Case {
		double ratio;
		int from;
		int to; /* -1: no card */
	};
	const Case cases[] = {
		{0.8, 4, 6},   /* round(2.5) = 2 (half to even, like calibrate.py) */
		{0.84, 4, 6},  /* 1.9 -> 2 */
		{0.5, 4, 7},   /* 10 -> capped at +3 */
		{1.2, 4, 2},   /* -1.67 -> -2 */
		{1.16, 4, 3},  /* -1.38 -> -1 */
		{2.0, 4, 1},   /* -5 -> -3 */
		{0.9, 4, -1},  /* in range */
		{1.15, 4, -1}, /* in range */
		{0.5, 14, -1}, /* at the top already */
		{1.5, 0, -1},  /* at the bottom already */
		{0.5, 13, 14}, /* +3 limited by the table */
	};
	for (const auto &c : cases) {
		context = "saturation " + formatNumber(c.ratio, 2) + " from " + std::to_string(c.from);
		setValue(cam, kKeySaturation, c.from);
		auto list = suggestCameraChanges(adviceWith(0.0, 0.0, 0.0, c.ratio), std::nullopt, cam);
		checkChangesLegal(list, cam);
		if (c.to < 0) {
			CHECK(list.empty());
			continue;
		}
		CHECK(list.size() == 1 && list[0].kind == SuggestionKind::Saturation && list[0].applicable &&
		      hasChange(list[0], kKeySaturation, c.from, c.to));
		CHECK(list.size() == 1 &&
		      list[0].textKey == (c.ratio < 1 ? "PTZ.Colour.Suggest.ColoursMuted.Saturation"
						      : "PTZ.Colour.Suggest.ColoursStrong.Saturation"));
		CHECK(list.size() == 1 &&
		      list[0].instructionKey == (c.ratio < 1 ? "PTZ.Colour.Suggest.Do.ColoursMuted"
							     : "PTZ.Colour.Suggest.Do.ColoursStrong"));
	}
	/* at least one code */
	context = "saturation min step";
	cam = g2Camera();
	AdvisorOptions o;
	o.th.saturationLow = 0.97;
	auto list = suggestCameraChanges(adviceWith(0.0, 0.0, 0.0, 0.96), std::nullopt, cam, o);
	CHECK(list.size() == 1 && hasChange(list[0], kKeySaturation, 4, 5));
	/* no saturation control: instruction-only card */
	cam.controls.erase(kKeySaturation);
	list = suggestCameraChanges(adviceWith(0.0, 0.0, 0.0, 0.7), std::nullopt, cam);
	CHECK(list.size() == 1 && list[0].kind == SuggestionKind::Saturation && list[0].changes.empty() &&
	      !list[0].applicable && list[0].textKey == "PTZ.Colour.Advice.ColoursMuted");
}

static void test_black_level()
{
	context = "black";
	CameraState cam = g2Camera();
	Advice adv = adviceWith(0.0, 0.0, 0.0, 1.0);
	adv.items.push_back(AdviceItem{AdviceKind::BlacksCrushed, 0.0, std::nullopt, std::nullopt});
	auto list = suggestCameraChanges(adv, std::nullopt, cam);
	checkChangesLegal(list, cam);
	CHECK(list.size() == 1 && list[0].kind == SuggestionKind::BlackLevelInfo &&
	      list[0].issue == Issue::BlacksCrushed && list[0].textKey == "PTZ.Colour.Suggest.BlacksCrushed" &&
	      list[0].instructionKey == "PTZ.Colour.Suggest.Do.BlacksCrushed" && list[0].instructionOnly());
	AdvisorOptions o;
	o.skipped = {"black"};
	CHECK(suggestCameraChanges(adv, std::nullopt, cam, o).empty());
}

static void test_usb_camera()
{
	context = "usb";
	CameraState cam; /* no controls, canApply false */
	Advice adv = adviceWith(-1.0, 12.0, 4.0, 0.7);
	auto list = suggestCameraChanges(adv, std::nullopt, cam);
	checkChangesLegal(list, cam);
	CHECK(list.size() == 4);
	for (const auto &s : list) {
		CHECK(s.instructionOnly());
		CHECK(s.changes.empty());
	}
	if (list.size() == 4) {
		CHECK(list[0].kind == SuggestionKind::ExposureInstruction &&
		      list[0].textKey == "PTZ.Colour.Advice.TooDark");
		CHECK(list[1].kind == SuggestionKind::WhiteBalanceInstruction && list[1].id == "white_balance");
		CHECK(list[2].kind == SuggestionKind::WhiteBalanceInstruction && list[2].id == "tint");
		CHECK(list[3].kind == SuggestionKind::Saturation &&
		      list[3].textKey == "PTZ.Colour.Advice.ColoursMuted");
	}
	/* a driver that reports controls but can't set them: the same cards,
	 * with the values to set by hand, never Apply */
	cam = g2Camera();
	cam.canApply = false;
	list = suggestCameraChanges(adv, std::nullopt, cam);
	checkChangesLegal(list, cam);
	CHECK(list.size() == 4);
	for (const auto &s : list)
		CHECK(!s.applicable);
	CHECK(!list.empty() && list[0].kind == SuggestionKind::ExposureIris && hasChange(list[0], kKeyIris, 7, 9));
}

static void test_not_adjustable()
{
	context = "not adjustable";
	CameraState cam = g2Camera();
	cam.controls[kKeyIris].adjustable = false;
	auto list = suggestCameraChanges(adviceWith(-1.0, 0.0, 0.0, 1.0), std::nullopt, cam);
	checkChangesLegal(list, cam);
	/* passed over like an iris at its limit: gain the camera does take
	 * (1/30 is not flicker-safe at 50 Hz, so no shutter) */
	CHECK(list.size() == 1 && list[0].kind == SuggestionKind::ExposureGain && hasChange(list[0], kKeyGain, 0, 1) &&
	      list[0].applicable);
	/* nothing adjustable: the iris card comes back as an instruction */
	cam.controls[kKeyShutter].adjustable = false;
	cam.controls[kKeyGain].adjustable = false;
	list = suggestCameraChanges(adviceWith(-1.0, 0.0, 0.0, 1.0), std::nullopt, cam);
	checkChangesLegal(list, cam);
	CHECK(list.size() == 1 && list[0].kind == SuggestionKind::ExposureIris && hasChange(list[0], kKeyIris, 7, 9) &&
	      !list[0].applicable && list[0].instructionOnly());
	/* a camera that can't take Apply at all keeps the iris instruction */
	cam = g2Camera();
	cam.canApply = false;
	cam.controls[kKeyIris].adjustable = false;
	list = suggestCameraChanges(adviceWith(-1.0, 0.0, 0.0, 1.0), std::nullopt, cam);
	CHECK(list.size() == 1 && list[0].kind == SuggestionKind::ExposureIris && !list[0].applicable);
	cam = g2Camera();
	cam.controls[kKeyColourTemp].adjustable = false;
	list = suggestCameraChanges(adviceWith(0.0, 12.0, 0.0, 1.0), std::nullopt, cam);
	CHECK(list.size() == 1 && list[0].kind == SuggestionKind::WhiteBalanceKelvin && !list[0].applicable);
	cam = g2Camera();
	cam.controls[kKeyWbMode].adjustable = false;
	list = suggestCameraChanges(adviceWith(0.0, 0.0, 4.0, 1.0), std::nullopt, cam);
	CHECK(list.size() == 1 && list[0].onePushFirst && !list[0].applicable);
	cam = g2Camera();
	cam.controls[kKeyExposureMode].value = 0x00;
	cam.controls[kKeyExposureMode].adjustable = false;
	cam.controls[kKeyIris].active = false;
	cam.controls[kKeyShutter].active = false;
	cam.controls[kKeyGain].active = false;
	list = suggestCameraChanges(adviceWith(-1.0, 0.0, 0.0, 1.0), std::nullopt, cam);
	CHECK(!list.empty() && list[0].kind == SuggestionKind::ManualExposureMode && !list[0].applicable);
}

/* A camera reporting a mode or code its table does not declare: no change
 * is offered from it (it could never be put back) */
static void test_undeclared_current()
{
	context = "undeclared current value";
	CameraState cam = g2Camera();
	cam.controls[kKeyWbMode].value = 0x04; /* e.g. ATW on another brand */
	cam.controls[kKeyColourTemp].active = false;
	auto list = suggestCameraChanges(adviceWith(0.0, 12.0, 0.0, 1.0), Vec3{1.2, 1.0, 0.8}, cam);
	checkChangesLegal(list, cam);
	for (const auto &s : list) {
		CHECK(!s.applicable);
		CHECK(!s.onePushFirst || !s.applicable);
		for (const auto &ch : s.changes)
			CHECK(ch.key != kKeyWbMode);
	}
	cam = g2Camera();
	cam.controls[kKeyExposureMode].value = 0x0e; /* not in the table */
	cam.controls[kKeyIris].active = false;
	cam.controls[kKeyShutter].active = false;
	cam.controls[kKeyGain].active = false;
	list = suggestCameraChanges(adviceWith(-1.0, 0.0, 0.0, 1.0), std::nullopt, cam);
	checkChangesLegal(list, cam);
	CHECK(!list.empty());
	for (const auto &s : list) {
		CHECK(s.kind != SuggestionKind::ManualExposureMode);
		CHECK(!s.applicable);
	}
	/* an iris code outside the table */
	cam = g2Camera();
	cam.controls[kKeyIris].value = 0x40;
	list = suggestCameraChanges(adviceWith(-1.0, 0.0, 0.0, 1.0), std::nullopt, cam);
	checkChangesLegal(list, cam);
	for (const auto &s : list)
		for (const auto &ch : s.changes)
			CHECK(ch.key != kKeyIris);
}

/* Every combination of a few facts and camera states stays within the
 * rules: legal values, about one stop, +-24 gain codes, +-3 saturation codes */
static void test_legality_sweep()
{
	context = "sweep";
	const double stops[] = {-3.0, -1.2, -0.5, 0.0, 0.4, 1.0, 2.5};
	const double mireds[] = {-40.0, -9.0, 0.0, 8.0, 30.0};
	const double tints[] = {-6.0, 0.0, 3.0};
	const double sats[] = {0.5, 0.86, 1.3};
	const Vec3 gms[] = {{1.3, 1.0, 0.7}, {0.6, 1.0, 1.4}, {3.0, 1.0, 0.2}};
	int cards = 0;
	for (int variant = 0; variant < 6; variant++) {
		CameraState cam = variant == 1 || variant == 4 ? manualWbCamera() : g2Camera();
		if (variant == 2) {
			setValue(cam, kKeyIris, 12);
			setValue(cam, kKeyGain, 7);
			cam.mainsHz = 60;
		}
		if (variant == 3) {
			setValue(cam, kKeyIris, 1);
			setValue(cam, kKeyShutter, 17);
			setValue(cam, kKeyColourTemp, 0x37);
		}
		if (variant == 4) {
			setValue(cam, kKeyRedGain, 3);
			setValue(cam, kKeyBlueGain, 254);
		}
		if (variant == 5) {
			cam.controls[kKeyExposureMode].value = 0;
			cam.controls[kKeyIris].active = false;
			cam.controls[kKeyShutter].active = false;
			cam.controls[kKeyGain].active = false;
			cam.controls[kKeyWbMode].value = 0;
			cam.controls[kKeyColourTemp].active = false;
		}
		for (double st : stops)
			for (double mi : mireds)
				for (double ti : tints)
					for (double sa : sats)
						for (int clip = 0; clip < 2; clip++)
							for (const Vec3 &gm : gms) {
								auto list = suggestCameraChanges(
									adviceWith(st, mi, ti, sa, clip != 0), gm, cam);
								checkChangesLegal(list, cam);
								std::set<std::string> ids;
								for (const auto &s : list) {
									cards++;
									CHECK(ids.insert(s.id).second);
									if (s.applicable)
										CHECK(cam.canApply);
									for (const auto &ch : s.changes) {
										const ControlState *c =
											cam.find(ch.key);
										CHECK(c && c->value &&
										      *c->value == ch.from);
										CHECK(ch.from != ch.to);
										CHECK(ch.key != kKeyFlicker);
										if (!c || !c->value)
											continue;
										if (ch.key == kKeyIris) {
											auto a = c->number(ch.from),
											     b = c->number(ch.to);
											CHECK(a && b);
											if (a && b)
												CHECK(std::fabs(stopsForIris(
													      *a,
													      *b)) <=
												      1.17 + 1e-9);
										}
										if (ch.key == kKeyShutter) {
											auto a = c->number(ch.from),
											     b = c->number(ch.to);
											CHECK(a && b &&
											      shutterFlickerSafe(
												      *b, cam.mainsHz));
											if (a && b)
												CHECK(std::fabs(stopsForShutter(
													      *a,
													      *b)) <=
												      1.17 + 1e-9);
										}
										if (ch.key == kKeyGain)
											CHECK(std::abs(ch.to -
												       ch.from) == 1);
										if (ch.key == kKeyRedGain ||
										    ch.key == kKeyBlueGain)
											CHECK(std::abs(ch.to -
												       ch.from) <= 24);
										if (ch.key == kKeySaturation)
											CHECK(std::abs(ch.to -
												       ch.from) <= 3);
									}
								}
							}
	}
	CHECK(cards > 1000);
}

static void test_gray_balance()
{
	context = "gray balance";
	CHECK(!grayBalance(Measured()).has_value());
	Measured none;
	none["A1"] = {0.5, 0.4, 0.3};
	CHECK(!grayBalance(none).has_value());

	/* a camera that renders the chart 1.2x red, 0.8x blue in linear light */
	const Vec3 k = {1.2, 1.0, 0.8};
	Measured m;
	for (const auto &p : defaultChart().patches) {
		Vec3 lin = labToLinear(p.L, p.a, p.b);
		Vec3 cam;
		for (size_t c = 0; c < 3; c++)
			cam[c] = lin[c] * k[c];
		m[p.id] = encode(cam);
	}
	auto gm = grayBalance(m);
	CHECK(gm.has_value());
	if (gm) {
		CHECK_NEAR((*gm)[0], 1.2, 1e-6);
		CHECK_NEAR((*gm)[1], 1.0, 1e-6);
		CHECK_NEAR((*gm)[2], 0.8, 1e-6);
		/* the same balance camera_advice uses for exposure */
		Advice adv = cameraAdvice(m);
		CHECK(adv.facts.exposureStops.has_value());
		if (adv.facts.exposureStops)
			CHECK_NEAR(std::log2(luminance(*gm)), *adv.facts.exposureStops, 0.006);
		/* and the gains it suggests pull red down and blue up */
		CameraState cam = manualWbCamera();
		auto list = suggestCameraChanges(adv, gm, cam);
		const Suggestion *wb = byId(list, "white_balance");
		CHECK(wb && wb->kind == SuggestionKind::WhiteBalanceGains);
		if (wb)
			for (const auto &ch : wb->changes) {
				if (ch.key == kKeyRedGain)
					CHECK(ch.to < ch.from);
				if (ch.key == kKeyBlueGain)
					CHECK(ch.to > ch.from);
			}
	}
}

static void test_outcome()
{
	context = "outcome";
	auto facts = [](std::optional<double> st, std::optional<double> mi, std::optional<double> ti,
			std::optional<double> sa, bool clipped = false) {
		return adviceWith(st, mi, ti, sa, clipped).facts;
	};
	Suggestion s;
	s.kind = SuggestionKind::ExposureIris;
	auto d = judgeOutcome(s, facts(-1.0, 0, 0, 1), facts(-0.1, 0, 0, 1));
	CHECK(d.outcome == Outcome::Better);
	CHECK_NEAR(d.before, 1.0, 1e-9);
	CHECK_NEAR(d.after, 0.1, 1e-9);
	CHECK(judgeOutcome(s, facts(-1.0, 0, 0, 1), facts(-0.9, 0, 0, 1)).outcome == Outcome::Better); /* exactly 0.1 */
	CHECK(judgeOutcome(s, facts(-1.0, 0, 0, 1), facts(-0.95, 0, 0, 1)).outcome == Outcome::NoChange);
	CHECK(judgeOutcome(s, facts(-1.0, 0, 0, 1), facts(-1.1, 0, 0, 1)).outcome == Outcome::NoChange);
	CHECK(judgeOutcome(s, facts(-1.0, 0, 0, 1), facts(-1.2, 0, 0, 1)).outcome == Outcome::Worse);
	CHECK(judgeOutcome(s, facts(-1.0, 0, 0, 1), facts(1.2, 0, 0, 1)).outcome == Outcome::Worse); /* overshoot */
	/* clipped white: in range after, or less clipped */
	s.kind = SuggestionKind::ExposureShutter;
	CHECK(judgeOutcome(s, facts(0.2, 0, 0, 1, true), facts(0.1, 0, 0, 1)).outcome == Outcome::Better);
	CHECK(judgeOutcome(s, facts(0.5, 0, 0, 1, true), facts(0.2, 0, 0, 1, true)).outcome == Outcome::Better);
	CHECK(judgeOutcome(s, facts(0.2, 0, 0, 1, true), facts(0.2, 0, 0, 1, true)).outcome == Outcome::NoChange);
	CHECK(judgeOutcome(s, facts(0.0, 0, 0, 1), facts(0.1, 0, 0, 1, true)).outcome == Outcome::Worse);
	s.kind = SuggestionKind::ExposureGain;
	CHECK(judgeOutcome(s, facts(std::nullopt, 0, 0, 1), facts(0.0, 0, 0, 1)).outcome == Outcome::NoChange);

	/* mode switches are never "no change" */
	s.kind = SuggestionKind::ManualExposureMode;
	CHECK(judgeOutcome(s, facts(-1.0, 0, 0, 1), facts(-0.98, 0, 0, 1)).outcome == Outcome::Better);
	CHECK(judgeOutcome(s, facts(-1.0, 0, 0, 1), facts(-1.5, 0, 0, 1)).outcome == Outcome::Worse);
	s.kind = SuggestionKind::ManualColourMode;
	CHECK(judgeOutcome(s, facts(0, 12, 0, 1), facts(0, 12.5, 0, 1)).outcome == Outcome::Better);
	CHECK(judgeOutcome(s, facts(0, 12, 0, 1), facts(0, 20, 0, 1)).outcome == Outcome::Worse);

	s.kind = SuggestionKind::WhiteBalanceKelvin;
	CHECK(judgeOutcome(s, facts(0, 13, 0, 1), facts(0, 5, 0, 1)).outcome == Outcome::Better);
	CHECK(judgeOutcome(s, facts(0, 13, 0, 1), facts(0, -7.9, 0, 1)).outcome == Outcome::Better);
	CHECK(judgeOutcome(s, facts(0, 20, 0, 1), facts(0, 18, 0, 1)).outcome == Outcome::Better);
	CHECK(judgeOutcome(s, facts(0, 13, 0, 1), facts(0, 12, 0, 1)).outcome == Outcome::NoChange);
	CHECK(judgeOutcome(s, facts(0, 13, 0, 1), facts(0, -16, 0, 1)).outcome == Outcome::Worse);
	CHECK(judgeOutcome(s, facts(0, 13, 0, 1), facts(0, std::nullopt, 0, 1)).outcome == Outcome::NoChange);
	/* collateral: colour fixed but the picture got a lot darker */
	CHECK(judgeOutcome(s, facts(0.0, 13, 0, 1), facts(-0.6, 5, 0, 1)).outcome == Outcome::Worse);
	CHECK(judgeOutcome(s, facts(0.0, 13, 0, 1), facts(-0.4, 5, 0, 1)).outcome == Outcome::Better);

	s.kind = SuggestionKind::WhiteBalanceGains;
	d = judgeOutcome(s, facts(0, 25, 4, 1), facts(0, 10, 2, 1));
	CHECK(d.outcome == Outcome::Better);
	CHECK_NEAR(d.before, 25.0 / 8 + 4.0 / 3, 1e-9);
	CHECK(judgeOutcome(s, facts(0, 9, 4, 1), facts(0, 7, 2, 1)).outcome == Outcome::Better);
	CHECK(judgeOutcome(s, facts(0, 9, 4, 1), facts(0, 9, 4.2, 1)).outcome == Outcome::NoChange);
	CHECK(judgeOutcome(s, facts(0, 9, 4, 1), facts(0, 9, 6, 1)).outcome == Outcome::Worse);
	CHECK(judgeOutcome(s, facts(0, 9, std::nullopt, 1), facts(0, 2, 1, 1)).outcome == Outcome::NoChange);

	s.kind = SuggestionKind::Saturation;
	CHECK(judgeOutcome(s, facts(0, 0, 0, 0.8), facts(0, 0, 0, 0.9)).outcome == Outcome::Better);
	CHECK(judgeOutcome(s, facts(0, 0, 0, 0.7), facts(0, 0, 0, 0.72)).outcome == Outcome::Better);
	CHECK(judgeOutcome(s, facts(0, 0, 0, 0.7), facts(0, 0, 0, 0.71)).outcome == Outcome::NoChange);
	CHECK(judgeOutcome(s, facts(0, 0, 0, 0.8), facts(0, 0, 0, 0.77)).outcome == Outcome::Worse);
	CHECK(judgeOutcome(s, facts(0, 0, 0, 0.8), facts(0, 0, 0, 1.3)).outcome == Outcome::Worse);

	/* cards that change nothing */
	for (auto k : {SuggestionKind::BlackLevelInfo, SuggestionKind::ExposureInstruction,
		       SuggestionKind::WhiteBalanceInstruction}) {
		s.kind = k;
		CHECK(judgeOutcome(s, facts(-1.0, 20, 5, 0.5), facts(0, 0, 0, 1)).outcome == Outcome::NoChange);
	}
}

int main()
{
	test_helpers();
	test_keys();
	test_ranking();
	test_settled();
	test_exposure_iris();
	test_exposure_fallbacks();
	test_flicker_matrix();
	test_exposure_modes();
	test_white_balance_kelvin();
	test_white_balance_modes();
	test_white_balance_gains();
	test_saturation();
	test_black_level();
	test_usb_camera();
	test_not_adjustable();
	test_undeclared_current();
	test_legality_sweep();
	test_gray_balance();
	test_outcome();
	if (failures)
		std::fprintf(stderr, "%d of %d check(s) failed\n", failures, checks);
	else
		std::printf("all %d checks passed\n", checks);
	return failures ? 1 : 0;
}
