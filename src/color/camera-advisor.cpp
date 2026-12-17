/* Camera colour calibration - camera-settings suggestions (Phase 3)
 *
 * SPDX-License-Identifier: GPLv2
 *
 * PURE C++17 (see camera-advisor.hpp for the contract every caller relies
 * on). Safety rules the code below keeps, whatever the camera reports:
 *  - every ControlChange goes through finish_card(), which drops any change
 *    naming a non-advisor key or a value the control does not declare;
 *  - exposure moves at most maxStopsPerStep (+ stopTolerance for the code
 *    grid) and only in the direction that helps; gain without dB metadata
 *    moves one code; colour gains +-maxGainCodes; saturation
 *    +-maxSaturationCodes;
 *  - a card is applicable only if every control it changes is present,
 *    adjustable and active now (a card that depends on a mode switch shown
 *    before it is instruction-only until the list is rebuilt);
 *  - a change is only made from a value the control itself declares: a
 *    camera that reports a mode or code missing from its table could never
 *    be put back (Undo / Undo all send declared values only), so such a
 *    control gets no change at all.
 */
#include "camera-advisor.hpp"

#include <algorithm>
#include <cmath>
#include <locale>
#include <sstream>
#include <utility>

namespace ptzcolor {

const std::vector<std::string> &advisorKeys()
{
	static const std::vector<std::string> keys = {kKeyExposureMode, kKeyIris,     kKeyShutter,
						      kKeyGain,         kKeyWbMode,   kKeyColourTemp,
						      kKeyRedGain,      kKeyBlueGain, kKeySaturation};
	return keys;
}

bool isAdvisorKey(const std::string &key)
{
	const auto &keys = advisorKeys();
	return std::find(keys.begin(), keys.end(), key) != keys.end();
}

/* ------------------------------------------------------------ ControlState */

bool ControlState::allows(int to) const
{
	if (isChoice())
		return option(to) != nullptr;
	if (to < min || to > max)
		return false;
	int s = step > 0 ? step : 1;
	return (to - min) % s == 0;
}

const ControlOption *ControlState::option(int v) const
{
	for (const auto &o : options)
		if (o.value == v)
			return &o;
	return nullptr;
}

std::optional<double> ControlState::number(int v) const
{
	if (isChoice()) {
		auto o = option(v);
		return o ? o->number : std::nullopt;
	}
	auto it = rangeNumbers.find(v);
	if (it == rangeNumbers.end())
		return std::nullopt;
	return it->second;
}

std::string ControlState::role(int v) const
{
	auto o = option(v);
	return o ? o->role : std::string();
}

std::optional<int> ControlState::valueForRole(const std::string &r) const
{
	for (const auto &o : options)
		if (o.role == r)
			return o.value;
	return std::nullopt;
}

static const char *unit_suffix(ControlUnit u)
{
	switch (u) {
	case ControlUnit::Kelvin:
		return " K";
	case ControlUnit::Decibel:
		return " dB";
	case ControlUnit::Percent:
		return "%";
	case ControlUnit::Hertz:
		return " Hz";
	default:
		return "";
	}
}

std::string ControlState::labelFor(int v) const
{
	if (auto o = option(v); o && !o->label.empty())
		return o->label;
	if (auto n = number(v)) {
		switch (unit) {
		case ControlUnit::FNumber:
			return "F" + formatNumber(*n, 1);
		case ControlUnit::ShutterSeconds:
			if (*n > 0 && *n < 1)
				return "1/" + formatNumber(std::round(1.0 / *n), 0);
			return formatNumber(*n, 2) + " s";
		default:
			return formatNumber(*n, std::fabs(*n - std::round(*n)) < 1e-9 ? 0 : 1) + unit_suffix(unit);
		}
	}
	return std::to_string(v);
}

std::vector<int> ControlState::values() const
{
	std::vector<int> out;
	if (isChoice()) {
		for (const auto &o : options)
			out.push_back(o.value);
		std::sort(out.begin(), out.end());
		return out;
	}
	int s = step > 0 ? step : 1;
	for (int v = min; v <= max; v += s)
		out.push_back(v);
	return out;
}

/* ------------------------------------------------------------ CameraState */

const ControlState *CameraState::find(const std::string &key) const
{
	auto it = controls.find(key);
	return it == controls.end() ? nullptr : &it->second;
}

bool CameraState::canChange(const std::string &key) const
{
	auto c = find(key);
	return canApply && c && c->active && c->adjustable && c->value.has_value();
}

/* ------------------------------------------------------------ helpers */

double stopsForIris(double from_f, double to_f)
{
	if (from_f <= 0 || to_f <= 0)
		return 0.0;
	return 2.0 * std::log2(from_f / to_f);
}

double stopsForShutter(double from_s, double to_s)
{
	if (from_s <= 0 || to_s <= 0)
		return 0.0;
	return std::log2(to_s / from_s);
}

double stopsForGain(double from_db, double to_db)
{
	return (to_db - from_db) / 6.02;
}

bool shutterFlickerSafe(double seconds, int mains_hz)
{
	if (mains_hz <= 0 || seconds <= 0)
		return false;
	double periods = seconds * 2.0 * mains_hz;
	double whole = std::round(periods);
	return whole >= 1.0 && std::fabs(periods - whole) <= 0.02 * whole;
}

double kelvinAfterShift(double kelvin, double mired_shift)
{
	return 1e6 / (1e6 / kelvin + mired_shift);
}

std::optional<int> snapKelvin(const ControlState &c, double kelvin)
{
	std::optional<int> best;
	double best_d = 0.0;
	for (int v : c.values()) {
		auto n = c.number(v);
		if (!n)
			continue;
		double d = std::fabs(*n - kelvin);
		if (!best || d < best_d) {
			best = v;
			best_d = d;
		}
	}
	return best;
}

std::string formatNumber(double v, int decimals)
{
	std::ostringstream s;
	s.imbue(std::locale::classic());
	s.setf(std::ios::fixed);
	s.precision(std::max(0, decimals));
	s << v;
	return s.str();
}

/* ------------------------------------------------------------ advisor */

namespace {

constexpr double kEps = 1e-9;

const char *issue_name(Issue i)
{
	switch (i) {
	case Issue::WhiteClipped:
		return "WhiteClipped";
	case Issue::TooDark:
		return "TooDark";
	case Issue::TooBright:
		return "TooBright";
	case Issue::TooWarm:
		return "TooWarm";
	case Issue::TooCool:
		return "TooCool";
	case Issue::TintGreen:
		return "TintGreen";
	case Issue::TintMagenta:
		return "TintMagenta";
	case Issue::ColoursMuted:
		return "ColoursMuted";
	case Issue::ColoursStrong:
		return "ColoursStrong";
	case Issue::BlacksLifted:
		return "BlacksLifted";
	case Issue::BlacksCrushed:
		return "BlacksCrushed";
	}
	return "TooDark";
}

std::string suggest_key(Issue i, const char *suffix)
{
	std::string k = std::string("PTZ.Colour.Suggest.") + issue_name(i);
	if (suffix && *suffix)
		k += std::string(".") + suffix;
	return k;
}

std::string advice_key(const char *name)
{
	return std::string("PTZ.Colour.Advice.") + name;
}

std::string do_key(Issue i)
{
	return std::string("PTZ.Colour.Suggest.Do.") + issue_name(i);
}

/* Neumaier summation (Python 3.12 sum()), like color-math.cpp */
struct NeumaierSum {
	double sum = 0.0;
	double comp = 0.0;
	void add(double x)
	{
		double t = sum + x;
		if (std::fabs(sum) >= std::fabs(x))
			comp += (sum - t) + x;
		else
			comp += (x - t) + sum;
		sum = t;
	}
	double value() const { return sum + comp; }
};

/* Python round(): half to even (the default floating-point rounding mode) */
long round_half_even(double v)
{
	double r = std::nearbyint(v);
	if (std::fabs(r - v) == 0.5)
		r = 2.0 * std::round(v / 2.0);
	return static_cast<long>(r);
}

/* Present with a confirmed value, and active now (or treated as active
 * because a mode-switch card shown before it will make it so) */
const ControlState *usable(const CameraState &cam, const char *key, bool assume_active = false)
{
	const ControlState *c = cam.find(key);
	if (!c || !c->value.has_value())
		return nullptr;
	if (!c->active && !assume_active)
		return nullptr;
	return c;
}

ControlChange make_change(const ControlState &c, int to)
{
	ControlChange ch;
	ch.key = c.key;
	ch.from = c.value.value_or(to);
	ch.to = to;
	ch.fromLabel = c.labelFor(ch.from);
	ch.toLabel = c.labelFor(to);
	return ch;
}

/* Drops illegal changes and decides `applicable` (see the file comment) */
void finish_card(Suggestion &s, const CameraState &cam)
{
	std::vector<ControlChange> legal;
	for (const auto &ch : s.changes) {
		const ControlState *c = cam.find(ch.key);
		if (!c || !isAdvisorKey(ch.key) || !c->allows(ch.to) || !c->allows(ch.from) || ch.from == ch.to)
			continue;
		legal.push_back(ch);
	}
	s.changes = std::move(legal);
	bool ok = cam.canApply && (!s.changes.empty() || s.onePushFirst);
	for (const auto &ch : s.changes) {
		const ControlState *c = cam.find(ch.key);
		if (!c || !c->adjustable || !c->active || !c->value.has_value())
			ok = false;
	}
	if (s.kind == SuggestionKind::BlackLevelInfo || s.kind == SuggestionKind::ExposureInstruction ||
	    s.kind == SuggestionKind::WhiteBalanceInstruction) {
		s.changes.clear();
		s.onePushFirst = false;
		ok = false;
	}
	s.applicable = ok;
}

/* Index of `v` in c.values(), or -1 */
int index_of(const std::vector<int> &vals, int v)
{
	for (size_t i = 0; i < vals.size(); i++)
		if (vals[i] == v)
			return static_cast<int>(i);
	return -1;
}

/* The value whose number is the nearest on the requested side of the
 * current value's number (lower: below, else above) */
std::optional<int> neighbour_by_number(const ControlState &c, bool lower)
{
	if (!c.value)
		return std::nullopt;
	auto cur = c.number(*c.value);
	if (!cur)
		return std::nullopt;
	std::optional<int> best;
	double best_n = 0.0;
	for (int v : c.values()) {
		auto n = c.number(v);
		if (!n || v == *c.value)
			continue;
		if (lower ? !(*n < *cur - kEps) : !(*n > *cur + kEps))
			continue;
		if (!best || (lower ? *n > best_n : *n < best_n)) {
			best = v;
			best_n = *n;
		}
	}
	return best;
}

/* ------------------------------------------------ exposure */

struct ExposurePick {
	const ControlState *control = nullptr;
	int to = 0;
	double stops = 0.0;
};

template<typename StopsFn, typename Filter>
std::optional<ExposurePick> pick_by_number(const ControlState &c, double needed, double cap, StopsFn stops_fn,
					   Filter filter)
{
	if (!c.value)
		return std::nullopt;
	auto from = c.number(*c.value);
	if (!from)
		return std::nullopt;
	std::optional<ExposurePick> best;
	for (int v : c.values()) {
		if (v == *c.value)
			continue;
		auto n = c.number(v);
		if (!n)
			continue;
		double s = stops_fn(*from, *n);
		if (s * needed <= 0.0)
			continue; /* wrong way, or no change */
		if (std::fabs(s) > cap + kEps)
			continue; /* more than about one stop */
		if (std::fabs(s - needed) >= std::fabs(needed))
			continue; /* would not bring it closer */
		if (!filter(*n))
			continue;
		bool better = !best || std::fabs(s - needed) < std::fabs(best->stops - needed) - kEps ||
			      (std::fabs(std::fabs(s - needed) - std::fabs(best->stops - needed)) <= kEps &&
			       std::fabs(s) < std::fabs(best->stops));
		if (better)
			best = ExposurePick{&c, v, s};
	}
	return best;
}

std::optional<ExposurePick> pick_iris(const ControlState *c, double needed, double cap)
{
	if (!c || c->unit != ControlUnit::FNumber)
		return std::nullopt;
	return pick_by_number(*c, needed, cap, stopsForIris, [](double) { return true; });
}

std::optional<ExposurePick> pick_shutter(const ControlState *c, double needed, double cap, const CameraState &cam)
{
	if (!c || c->unit != ControlUnit::ShutterSeconds || cam.mainsHz <= 0)
		return std::nullopt;
	std::optional<double> fps = cam.fps;
	int mains = cam.mainsHz;
	return pick_by_number(*c, needed, cap, stopsForShutter, [fps, mains](double seconds) {
		if (!shutterFlickerSafe(seconds, mains))
			return false;
		if (fps && *fps > 0.0 && seconds > (1.0 / *fps) * (1.0 + 1e-6))
			return false; /* longer than one frame */
		return true;
	});
}

std::optional<ExposurePick> pick_gain(const ControlState *c, double needed, double cap)
{
	if (!c)
		return std::nullopt;
	if (c->unit == ControlUnit::Decibel && c->number(*c->value))
		return pick_by_number(*c, needed, cap, stopsForGain, [](double) { return true; });
	/* No dB metadata: one code in the needed direction (higher code =
	 * more gain on every camera we know) */
	std::vector<int> vals = c->values();
	int i = index_of(vals, *c->value);
	if (i < 0)
		return std::nullopt;
	int j = needed > 0 ? i + 1 : i - 1;
	if (j < 0 || j >= static_cast<int>(vals.size()))
		return std::nullopt;
	return ExposurePick{c, vals[static_cast<size_t>(j)], 0.0};
}

void add_exposure_cards(std::vector<Suggestion> &out, const Facts &f, const CameraState &cam, const AdvisorOptions &opt)
{
	const AdvisorThresholds &th = opt.th;
	double stops = f.exposureStops.value_or(0.0);
	Issue issue;
	if (f.clippedWhite)
		issue = Issue::WhiteClipped;
	else if (f.exposureStops && stops < -th.exposureStops)
		issue = Issue::TooDark;
	else if (f.exposureStops && stops > th.exposureStops)
		issue = Issue::TooBright;
	else
		return;
	if (opt.skipped.count("exposure"))
		return;

	const char *exposure_keys[] = {kKeyIris, kKeyShutter, kKeyGain};
	bool any_active = false;
	for (const char *k : exposure_keys)
		if (usable(cam, k))
			any_active = true;

	/* Camera in Auto: offer the switch to manual first */
	bool assume_active = false;
	const ControlState *ae = usable(cam, kKeyExposureMode);
	if (!any_active && ae && !opt.skipped.count("mode_exposure")) {
		auto manual = ae->valueForRole(kRoleManual);
		if (manual && *manual != *ae->value) {
			Suggestion m;
			m.kind = SuggestionKind::ManualExposureMode;
			m.issue = issue;
			m.id = "mode_exposure";
			m.textKey = "PTZ.Colour.Suggest.ManualExposure";
			m.instructionKey = "PTZ.Colour.Suggest.Do.ManualExposure";
			m.changes.push_back(make_change(*ae, *manual));
			finish_card(m, cam);
			if (!m.changes.empty()) {
				out.push_back(m);
				assume_active = true;
			}
		}
	}

	double needed = f.clippedWhite ? -std::max(th.clippedStops, std::max(0.0, stops)) : -stops;
	needed = std::clamp(needed, -th.maxStopsPerStep, th.maxStopsPerStep);
	double cap = th.maxStopsPerStep + th.stopTolerance;

	Suggestion s;
	s.issue = issue;
	s.id = "exposure";
	s.instructionKey = do_key(issue);
	/* Iris, then shutter, then gain. When the camera can take Apply, a
	 * control found not adjustable is passed over like one at its limit, so
	 * a control the camera does accept gets the card; only when none can be
	 * changed does the card become steps to do by hand */
	std::optional<ExposurePick> pick;
	SuggestionKind kind = SuggestionKind::ExposureIris;
	const char *suffix = "Iris";
	for (int pass = cam.canApply ? 0 : 1; pass < 2 && !pick; pass++) {
		auto control = [&](const char *key) -> const ControlState * {
			const ControlState *c = usable(cam, key, assume_active);
			if (pass == 0 && c && !c->adjustable)
				return nullptr;
			return c;
		};
		pick = pick_iris(control(kKeyIris), needed, cap);
		kind = SuggestionKind::ExposureIris;
		suffix = "Iris";
		if (!pick) {
			pick = pick_shutter(control(kKeyShutter), needed, cap, cam);
			kind = SuggestionKind::ExposureShutter;
			suffix = "Shutter";
		}
		if (!pick) {
			pick = pick_gain(control(kKeyGain), needed, cap);
			kind = SuggestionKind::ExposureGain;
			suffix = "Gain";
		}
	}
	if (pick) {
		ControlChange ch = make_change(*pick->control, pick->to);
		s.kind = kind;
		s.textKey = suggest_key(issue, suffix);
		s.textArgs = {ch.fromLabel, ch.toLabel};
		s.changes.push_back(ch);
		s.expected = pick->stops;
		finish_card(s, cam);
	}
	if (!pick || s.changes.empty()) {
		s = Suggestion();
		s.kind = SuggestionKind::ExposureInstruction;
		s.issue = issue;
		s.id = "exposure";
		s.textKey = advice_key(issue_name(issue));
		s.instructionKey = do_key(issue);
		s.expected = needed;
		finish_card(s, cam);
	}
	out.push_back(s);
}

/* ------------------------------------------------ white balance */

Issue mired_issue(double mired)
{
	return mired > 0 ? Issue::TooWarm : Issue::TooCool;
}

Issue tint_issue(double tint)
{
	return tint > 0 ? Issue::TintGreen : Issue::TintMagenta;
}

/* One colour gain code after scaling, kept within +-max_codes and the
 * control's declared values */
int scaled_gain(const ControlState &c, double factor, int max_codes)
{
	int cur = *c.value;
	double want = static_cast<double>(cur) * factor;
	long target = std::lround(want);
	long lo = static_cast<long>(cur) - max_codes;
	long hi = static_cast<long>(cur) + max_codes;
	target = std::clamp(target, lo, hi);
	if (c.isChoice()) {
		/* nearest declared value within the window */
		std::optional<int> best;
		for (int v : c.values()) {
			if (v < lo || v > hi)
				continue;
			if (!best || std::labs(v - target) < std::labs(*best - target))
				best = v;
		}
		return best.value_or(cur);
	}
	int st = c.step > 0 ? c.step : 1;
	target = std::clamp(target, static_cast<long>(c.min), static_cast<long>(c.max));
	long k = std::lround(static_cast<double>(target - c.min) / st);
	long v = c.min + k * st;
	if (v > c.max)
		v -= st;
	if (v < c.min)
		v += st;
	if (v < lo || v > hi || v < c.min || v > c.max)
		return cur;
	return static_cast<int>(v);
}

/* rgain/bgain card in manual white balance. nullopt if the gains can't be
 * computed or nothing would change */
std::optional<Suggestion> gains_card(Issue issue, const std::string &id, const std::optional<Vec3> &gm,
				     const CameraState &cam, const AdvisorThresholds &th)
{
	const ControlState *r = usable(cam, kKeyRedGain);
	const ControlState *b = usable(cam, kKeyBlueGain);
	if (!r || !b || !gm)
		return std::nullopt;
	const Vec3 &g = *gm;
	if (!(g[0] > 0.0) || !(g[1] > 0.0) || !(g[2] > 0.0) || !std::isfinite(g[0]) || !std::isfinite(g[1]) ||
	    !std::isfinite(g[2]))
		return std::nullopt;
	int r_to = scaled_gain(*r, std::pow(g[1] / g[0], th.gainExponent), th.maxGainCodes);
	int b_to = scaled_gain(*b, std::pow(g[1] / g[2], th.gainExponent), th.maxGainCodes);
	if (r_to == *r->value && b_to == *b->value)
		return std::nullopt;
	Suggestion s;
	s.kind = SuggestionKind::WhiteBalanceGains;
	s.issue = issue;
	s.id = id;
	s.textKey = suggest_key(issue, "Gains");
	ControlChange rc = make_change(*r, r_to);
	ControlChange bc = make_change(*b, b_to);
	s.textArgs = {rc.fromLabel, rc.toLabel, bc.fromLabel, bc.toLabel};
	s.instructionKey = do_key(issue);
	if (r_to != *r->value)
		s.changes.push_back(rc);
	if (b_to != *b->value)
		s.changes.push_back(bc);
	finish_card(s, cam);
	if (s.changes.empty())
		return std::nullopt;
	return s;
}

/* "Let the camera measure white, then fine-tune": wb_mode -> manual after
 * a one-push. nullopt if the camera has no manual white balance or gains */
std::optional<Suggestion> one_push_card(Issue issue, const std::string &id, const CameraState &cam)
{
	const ControlState *wb = usable(cam, kKeyWbMode);
	if (!wb || !cam.find(kKeyRedGain) || !cam.find(kKeyBlueGain))
		return std::nullopt;
	/* A white balance mode missing from the table could not be put back */
	if (!wb->allows(*wb->value))
		return std::nullopt;
	auto manual = wb->valueForRole(kRoleManual);
	if (!manual)
		return std::nullopt;
	Suggestion s;
	s.kind = SuggestionKind::WhiteBalanceGains;
	s.issue = issue;
	s.id = id;
	s.onePushFirst = true;
	s.textKey = suggest_key(issue, "OnePush");
	s.instructionKey = do_key(issue);
	if (*manual != *wb->value)
		s.changes.push_back(make_change(*wb, *manual));
	finish_card(s, cam);
	return s;
}

Suggestion wb_instruction(Issue issue, const std::string &id, const CameraState &cam)
{
	Suggestion s;
	s.kind = SuggestionKind::WhiteBalanceInstruction;
	s.issue = issue;
	s.id = id;
	switch (issue) {
	case Issue::TooWarm:
		s.textKey = advice_key("TooWarmNoValue");
		break;
	case Issue::TooCool:
		s.textKey = advice_key("TooCoolNoValue");
		break;
	default:
		s.textKey = advice_key(issue_name(issue));
		break;
	}
	s.instructionKey = do_key(issue);
	finish_card(s, cam);
	return s;
}

/* Kelvin card from color_temp; nullopt at the end of the range */
std::optional<Suggestion> kelvin_card(Issue issue, double mired, const ControlState &ct, const CameraState &cam)
{
	auto cur_k = ct.number(*ct.value);
	if (!cur_k || !(*cur_k > 0.0))
		return std::nullopt;
	double den = 1e6 / *cur_k + mired;
	if (!(den > 0.0))
		return std::nullopt;
	double want = kelvinAfterShift(*cur_k, mired);
	std::optional<int> to = snapKelvin(ct, want);
	if (!to || *to == *ct.value)
		to = neighbour_by_number(ct, mired > 0); /* too warm: a lower Kelvin */
	if (!to)
		return std::nullopt;
	/* never move the wrong way (a sparse or odd table) */
	auto to_k = ct.number(*to);
	if (!to_k || (mired > 0 ? !(*to_k < *cur_k) : !(*to_k > *cur_k)))
		return std::nullopt;
	Suggestion s;
	s.kind = SuggestionKind::WhiteBalanceKelvin;
	s.issue = issue;
	s.id = "white_balance";
	ControlChange ch = make_change(ct, *to);
	s.textKey = suggest_key(issue, "Kelvin");
	s.textArgs = {ch.fromLabel, ch.toLabel};
	s.instructionKey = do_key(issue);
	s.changes.push_back(ch);
	s.expected = 1e6 / *to_k - 1e6 / *cur_k; /* mired moved (+ = warmer setting) */
	finish_card(s, cam);
	if (s.changes.empty())
		return std::nullopt;
	return s;
}

/* Returns true when the card made covers the tint as well */
bool add_white_balance_cards(std::vector<Suggestion> &out, const Facts &f, const std::optional<Vec3> &gm,
			     const CameraState &cam, const AdvisorOptions &opt)
{
	const AdvisorThresholds &th = opt.th;
	if (!f.miredShift || std::fabs(*f.miredShift) < th.mired)
		return false;
	if (opt.skipped.count("white_balance"))
		return false;
	double mired = *f.miredShift;
	Issue issue = mired_issue(mired);

	const ControlState *wb = usable(cam, kKeyWbMode);
	std::string role = wb ? wb->role(*wb->value) : std::string();

	/* Manual white balance: the gains card covers warm/cool and tint */
	if (role == kRoleManual) {
		if (auto s = gains_card(issue, "white_balance", gm, cam, th)) {
			out.push_back(*s);
			return true;
		}
		out.push_back(wb_instruction(issue, "white_balance", cam));
		return false;
	}

	/* Colour temperature: Kelvin, after a switch to that mode if needed */
	const ControlState *ct = cam.find(kKeyColourTemp);
	bool has_ct_mode =
		ct && ct->value &&
		((ct->active && (!wb || role == kRoleColourTemp)) || (wb && wb->valueForRole(kRoleColourTemp)));
	if (has_ct_mode) {
		if (!ct->active) {
			if (opt.skipped.count("mode_colour")) {
				out.push_back(wb_instruction(issue, "white_balance", cam));
				return false;
			}
			int target = *wb->valueForRole(kRoleColourTemp);
			Suggestion m;
			m.kind = SuggestionKind::ManualColourMode;
			m.issue = issue;
			m.id = "mode_colour";
			std::string label = wb->labelFor(target);
			m.textKey = "PTZ.Colour.Suggest.ManualColour";
			m.textArgs = {label};
			m.instructionKey = "PTZ.Colour.Suggest.Do.ManualColour";
			m.instructionArgs = {label};
			m.changes.push_back(make_change(*wb, target));
			finish_card(m, cam);
			if (m.changes.empty()) {
				out.push_back(wb_instruction(issue, "white_balance", cam));
				return false;
			}
			out.push_back(m);
		}
		if (auto s = kelvin_card(issue, mired, *ct, cam)) {
			out.push_back(*s);
			return false;
		}
		/* end of the Kelvin range: fine-tune in manual instead */
	}

	/* No colour-temperature mode (or at its limit): one-push, then manual gains */
	if (auto s = one_push_card(issue, "white_balance", cam)) {
		out.push_back(*s);
		return true;
	}
	out.push_back(wb_instruction(issue, "white_balance", cam));
	return false;
}

void add_tint_card(std::vector<Suggestion> &out, const Facts &f, const std::optional<Vec3> &gm, const CameraState &cam,
		   const AdvisorOptions &opt)
{
	if (!f.tintPercent || std::fabs(*f.tintPercent) < opt.th.tint || opt.skipped.count("tint"))
		return;
	Issue issue = tint_issue(*f.tintPercent);
	const ControlState *wb = usable(cam, kKeyWbMode);
	std::string role = wb ? wb->role(*wb->value) : std::string();
	if (role == kRoleManual) {
		if (auto s = gains_card(issue, "tint", gm, cam, opt.th)) {
			out.push_back(*s);
			return;
		}
	} else if (auto s = one_push_card(issue, "tint", cam)) {
		out.push_back(*s);
		return;
	}
	out.push_back(wb_instruction(issue, "tint", cam));
}

/* ------------------------------------------------ saturation, black */

void add_saturation_card(std::vector<Suggestion> &out, const Facts &f, const CameraState &cam,
			 const AdvisorOptions &opt)
{
	const AdvisorThresholds &th = opt.th;
	if (!f.saturationRatio || opt.skipped.count("saturation"))
		return;
	double ratio = *f.saturationRatio;
	if (!(ratio > 0.0) || (ratio >= th.saturationLow && ratio <= th.saturationHigh))
		return;
	Issue issue = ratio < th.saturationLow ? Issue::ColoursMuted : Issue::ColoursStrong;
	Suggestion s;
	s.kind = SuggestionKind::Saturation;
	s.issue = issue;
	s.id = "saturation";
	s.instructionKey = do_key(issue);

	const ControlState *c = usable(cam, kKeySaturation);
	if (!c) {
		s.textKey = advice_key(issue_name(issue));
		finish_card(s, cam);
		out.push_back(s);
		return;
	}
	long step = round_half_even((1.0 / ratio - 1.0) * 10.0);
	int max_codes = std::max(1, th.maxSaturationCodes);
	step = std::clamp(step, static_cast<long>(-max_codes), static_cast<long>(max_codes));
	if (step == 0)
		step = issue == Issue::ColoursMuted ? 1 : -1;
	std::vector<int> vals = c->values();
	int i = index_of(vals, *c->value);
	if (i < 0)
		return;
	long j = std::clamp(static_cast<long>(i) + step, 0L, static_cast<long>(vals.size()) - 1);
	if (j == i)
		return; /* at the limit: nothing the camera can do */
	ControlChange ch = make_change(*c, vals[static_cast<size_t>(j)]);
	s.textKey = suggest_key(issue, "Saturation");
	s.textArgs = {ch.fromLabel, ch.toLabel};
	s.changes.push_back(ch);
	s.expected = static_cast<double>(j - i);
	finish_card(s, cam);
	out.push_back(s);
}

void add_black_card(std::vector<Suggestion> &out, const Advice &advice, const CameraState &cam,
		    const AdvisorOptions &opt)
{
	if (opt.skipped.count("black"))
		return;
	for (const auto &item : advice.items) {
		if (item.kind != AdviceKind::BlacksLifted && item.kind != AdviceKind::BlacksCrushed)
			continue;
		Suggestion s;
		s.kind = SuggestionKind::BlackLevelInfo;
		s.issue = item.kind == AdviceKind::BlacksLifted ? Issue::BlacksLifted : Issue::BlacksCrushed;
		s.id = "black";
		s.textKey = suggest_key(s.issue, nullptr);
		s.instructionKey = do_key(s.issue);
		finish_card(s, cam);
		out.push_back(s);
		return;
	}
}

} // namespace

std::optional<Vec3> grayBalance(const Measured &measured)
{
	std::vector<std::pair<Vec3, Vec3>> grays; /* reference linear, measured linear */
	for (const auto &kv : measured) {
		if (!patchIsGray(kv.first))
			continue;
		const PatchRef *p = findPatch(kv.first);
		if (!p)
			continue;
		grays.emplace_back(labToLinear(p->L, p->a, p->b), decode(kv.second));
	}
	if (grays.empty())
		return std::nullopt;
	std::vector<Vec3> ratios;
	for (const auto &g : grays) {
		const Vec3 &t = g.first;
		const Vec3 &m = g.second;
		double lt = luminance(t);
		if (0.03 < lt && lt < 0.6 && std::min({m[0], m[1], m[2]}) > 0.002) {
			Vec3 r;
			for (size_t c = 0; c < 3; c++)
				r[c] = m[c] / std::max(t[c], 1e-6);
			ratios.push_back(r);
		}
	}
	if (ratios.empty()) {
		for (const auto &g : grays) {
			Vec3 r;
			for (size_t c = 0; c < 3; c++)
				r[c] = g.second[c] / std::max(g.first[c], 1e-6);
			ratios.push_back(r);
		}
	}
	Vec3 gm;
	for (size_t c = 0; c < 3; c++) {
		NeumaierSum s;
		for (const Vec3 &r : ratios)
			s.add(std::log(std::max(r[c], 1e-6)));
		gm[c] = std::exp(s.value() / static_cast<double>(ratios.size()));
	}
	return gm;
}

std::vector<Suggestion> suggestCameraChanges(const Advice &advice, const std::optional<Vec3> &gray_balance,
					     const CameraState &camera, const AdvisorOptions &options)
{
	std::vector<Suggestion> out;
	const Facts &f = advice.facts;
	add_exposure_cards(out, f, camera, options);
	bool tint_covered = add_white_balance_cards(out, f, gray_balance, camera, options);
	if (!tint_covered)
		add_tint_card(out, f, gray_balance, camera, options);
	add_saturation_card(out, f, camera, options);
	add_black_card(out, advice, camera, options);
	return out;
}

bool cameraSettled(const Facts &f, const AdvisorThresholds &th)
{
	if (f.clippedWhite)
		return false;
	if (f.exposureStops && std::fabs(*f.exposureStops) > th.exposureStops)
		return false;
	if (f.miredShift && std::fabs(*f.miredShift) >= th.mired)
		return false;
	if (f.tintPercent && std::fabs(*f.tintPercent) >= th.tint)
		return false;
	if (f.saturationRatio && (*f.saturationRatio < th.saturationLow || *f.saturationRatio > th.saturationHigh))
		return false;
	return true;
}

namespace {

std::optional<double> exposure_metric(const Facts &f)
{
	if (!f.exposureStops)
		return std::nullopt;
	double s = *f.exposureStops;
	return f.clippedWhite ? 1.0 + std::max(0.0, s) : std::fabs(s);
}

/* in_range: the after-facts are within the card's thresholds */
Outcome judge(double before, double after, bool in_range, double step)
{
	if (in_range)
		return Outcome::Better;
	if (after <= before - step + kEps)
		return Outcome::Better;
	if (after > before + step + kEps)
		return Outcome::Worse;
	return Outcome::NoChange;
}

} // namespace

OutcomeDetail judgeOutcome(const Suggestion &s, const Facts &before, const Facts &after, const AdvisorThresholds &th)
{
	OutcomeDetail d;
	bool is_mode = false;
	bool exposure_kind = false;
	switch (s.kind) {
	case SuggestionKind::ManualExposureMode:
		is_mode = true;
		[[fallthrough]];
	case SuggestionKind::ExposureIris:
	case SuggestionKind::ExposureShutter:
	case SuggestionKind::ExposureGain: {
		exposure_kind = true;
		auto b = exposure_metric(before), a = exposure_metric(after);
		if (!b || !a)
			return d;
		d.before = *b;
		d.after = *a;
		bool in_range = !after.clippedWhite && std::fabs(*after.exposureStops) <= th.exposureStops;
		d.outcome = judge(*b, *a, in_range, 0.1);
		break;
	}
	case SuggestionKind::ManualColourMode:
		is_mode = true;
		[[fallthrough]];
	case SuggestionKind::WhiteBalanceKelvin: {
		if (!before.miredShift || !after.miredShift)
			return d;
		d.before = std::fabs(*before.miredShift);
		d.after = std::fabs(*after.miredShift);
		d.outcome = judge(d.before, d.after, d.after < th.mired, 2.0);
		break;
	}
	case SuggestionKind::WhiteBalanceGains: {
		if (!before.miredShift || !after.miredShift || !before.tintPercent || !after.tintPercent)
			return d;
		auto metric = [&th](const Facts &f) {
			return std::fabs(*f.miredShift) / th.mired + std::fabs(*f.tintPercent) / th.tint;
		};
		d.before = metric(before);
		d.after = metric(after);
		bool in_range = std::fabs(*after.miredShift) < th.mired && std::fabs(*after.tintPercent) < th.tint;
		d.outcome = judge(d.before, d.after, in_range, 0.15);
		break;
	}
	case SuggestionKind::Saturation: {
		if (!before.saturationRatio || !after.saturationRatio)
			return d;
		d.before = std::fabs(*before.saturationRatio - 1.0);
		d.after = std::fabs(*after.saturationRatio - 1.0);
		bool in_range = *after.saturationRatio >= th.saturationLow &&
				*after.saturationRatio <= th.saturationHigh;
		d.outcome = judge(d.before, d.after, in_range, 0.02);
		break;
	}
	case SuggestionKind::ExposureInstruction:
	case SuggestionKind::WhiteBalanceInstruction:
	case SuggestionKind::BlackLevelInfo:
		return d;
	}
	/* Collateral damage: a colour change that upset the brightness */
	if (!exposure_kind && before.exposureStops && after.exposureStops &&
	    std::fabs(*after.exposureStops) > std::fabs(*before.exposureStops) + 0.5 + kEps)
		d.outcome = Outcome::Worse;
	if (is_mode && d.outcome == Outcome::NoChange)
		d.outcome = Outcome::Better;
	return d;
}

} // namespace ptzcolor
