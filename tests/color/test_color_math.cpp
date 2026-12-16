/* Camera colour calibration - tests for src/color/color-math
 *
 * SPDX-License-Identifier: GPLv2
 *
 * Built only with -DENABLE_TESTS=ON; run with ctest. Plain checks, no test
 * framework. The golden data (the .json files in tests/color/golden) is generated from
 * the Python reference (obs-color's calibrate.py, with the two porting
 * fixes) by tests/color/gen_golden.py; argv[1] is that directory. Values
 * must match to within 1e-4.
 *
 * Stand-alone build:
 *   clang++ -std=c++17 -O1 -Isrc tests/color/test_color_math.cpp \
 *     src/color/color-math.cpp -o ctest && ./ctest tests/color/golden
 */
#include "color/color-math.hpp"

#include <clocale>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using namespace ptzcolor;

static int failures = 0;
static int checks = 0;
static std::string context;

#define CHECK(cond)                                                                                     \
	do {                                                                                            \
		checks++;                                                                               \
		if (!(cond)) {                                                                          \
			std::fprintf(stderr, "%s:%d: [%s] CHECK failed: %s\n", __FILE__, __LINE__,       \
				     context.c_str(), #cond);                                           \
			failures++;                                                                     \
		}                                                                                       \
	} while (0)

static const double kTol = 1e-4;

static bool near_(double a, double b, double tol = kTol)
{
	return std::fabs(a - b) <= tol;
}

#define CHECK_NEAR(a, b, tol)                                                                                  \
	do {                                                                                                   \
		checks++;                                                                                      \
		double a_ = (a), b_ = (b);                                                                     \
		if (!near_(a_, b_, tol)) {                                                                     \
			std::fprintf(stderr, "%s:%d: [%s] %s = %.9g, expected %.9g\n", __FILE__, __LINE__,    \
				     context.c_str(), #a, a_, b_);                                             \
			failures++;                                                                            \
		}                                                                                              \
	} while (0)

/* ------------------------------------------------------------ minimal JSON reader */

struct J {
	enum Type { Null, Bool, Num, Str, Arr, Obj } type = Null;
	bool b = false;
	double num = 0.0;
	std::string str;
	std::vector<J> arr;
	std::vector<std::pair<std::string, J>> obj;

	const J &operator[](const std::string &k) const
	{
		static const J null;
		for (const auto &kv : obj)
			if (kv.first == k)
				return kv.second;
		return null;
	}
	const J &operator[](size_t i) const { return arr.at(i); }
	bool has(const std::string &k) const
	{
		for (const auto &kv : obj)
			if (kv.first == k)
				return true;
		return false;
	}
	bool isNull() const { return type == Null; }
	size_t size() const { return type == Arr ? arr.size() : obj.size(); }
	double d() const { return num; }
};

struct JReader {
	const std::string &s;
	size_t i = 0;
	void ws()
	{
		while (i < s.size() && std::strchr(" \t\r\n", s[i]))
			i++;
	}
	J value()
	{
		ws();
		J v;
		char c = s.at(i);
		if (c == '{') {
			v.type = J::Obj;
			i++;
			ws();
			if (s[i] == '}') {
				i++;
				return v;
			}
			for (;;) {
				ws();
				std::string k = string();
				ws();
				i++; /* ':' */
				J x = value();
				v.obj.emplace_back(k, std::move(x));
				ws();
				if (s[i++] == '}')
					return v;
			}
		}
		if (c == '[') {
			v.type = J::Arr;
			i++;
			ws();
			if (s[i] == ']') {
				i++;
				return v;
			}
			for (;;) {
				v.arr.push_back(value());
				ws();
				if (s[i++] == ']')
					return v;
			}
		}
		if (c == '"') {
			v.type = J::Str;
			v.str = string();
			return v;
		}
		if (s.compare(i, 4, "true") == 0) {
			i += 4;
			v.type = J::Bool;
			v.b = true;
			return v;
		}
		if (s.compare(i, 5, "false") == 0) {
			i += 5;
			v.type = J::Bool;
			return v;
		}
		if (s.compare(i, 4, "null") == 0) {
			i += 4;
			return v;
		}
		if (s.compare(i, 8, "Infinity") == 0 || s.compare(i, 3, "NaN") == 0)
			std::abort();
		size_t st = i;
		while (i < s.size() && std::strchr("+-0123456789.eE", s[i]))
			i++;
		v.type = J::Num;
		std::istringstream is(s.substr(st, i - st));
		is.imbue(std::locale::classic());
		is >> v.num;
		return v;
	}
	std::string string()
	{
		std::string o;
		i++;
		while (s[i] != '"') {
			if (s[i] == '\\') {
				i++;
				char e = s[i++];
				if (e == 'u') {
					o.push_back('?');
					i += 4;
				} else if (e == 'n') {
					o.push_back('\n');
				} else {
					o.push_back(e);
				}
				continue;
			}
			o.push_back(s[i++]);
		}
		i++;
		return o;
	}
};

static std::string g_dir = "tests/color/golden";

static J load(const std::string &name)
{
	std::string path = g_dir + "/" + name + ".json";
	std::ifstream f(path, std::ios::binary);
	if (!f) {
		std::fprintf(stderr, "cannot open %s\n", path.c_str());
		std::exit(2);
	}
	std::stringstream ss;
	ss << f.rdbuf();
	std::string text = ss.str();
	JReader r{text};
	return r.value();
}

static Vec3 v3(const J &j)
{
	return {j[0].d(), j[1].d(), j[2].d()};
}

static Measured measured(const J &j)
{
	Measured m;
	for (const auto &kv : j.obj)
		m[kv.first] = v3(kv.second);
	return m;
}

static Quad quad(const J &j)
{
	Quad q{};
	for (int k = 0; k < 4; k++)
		q[k] = {j[k][0].d(), j[k][1].d()};
	return q;
}

/* Re-serialise a parsed JSON value (for Model::fromJson on golden models) */
static std::string dump(const J &j)
{
	std::ostringstream os;
	os.imbue(std::locale::classic());
	os.precision(17);
	switch (j.type) {
	case J::Null:
		return "null";
	case J::Bool:
		return j.b ? "true" : "false";
	case J::Num:
		os << j.num;
		return os.str();
	case J::Str:
		return "\"" + j.str + "\"";
	case J::Arr: {
		std::string s = "[";
		for (size_t i = 0; i < j.arr.size(); i++)
			s += (i ? "," : "") + dump(j.arr[i]);
		return s + "]";
	}
	case J::Obj: {
		std::string s = "{";
		for (size_t i = 0; i < j.obj.size(); i++)
			s += (i ? "," : "") + ("\"" + j.obj[i].first + "\":") + dump(j.obj[i].second);
		return s + "}";
	}
	}
	return "null";
}

static std::vector<uint8_t> base64(const std::string &s)
{
	auto val = [](char c) -> int {
		if (c >= 'A' && c <= 'Z')
			return c - 'A';
		if (c >= 'a' && c <= 'z')
			return c - 'a' + 26;
		if (c >= '0' && c <= '9')
			return c - '0' + 52;
		if (c == '+')
			return 62;
		if (c == '/')
			return 63;
		return -1;
	};
	std::vector<uint8_t> out;
	int buf = 0, bits = 0;
	for (char c : s) {
		int v = val(c);
		if (v < 0)
			continue;
		buf = (buf << 6) | v;
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			out.push_back((uint8_t)((buf >> bits) & 0xFF));
		}
	}
	return out;
}

static void check_vec(const Vec3 &a, const J &b, double tol = kTol)
{
	for (int c = 0; c < 3; c++)
		CHECK_NEAR(a[c], b[c].d(), tol);
}

static const char *advice_name(AdviceKind k)
{
	switch (k) {
	case AdviceKind::NoGrays:
		return "NoGrays";
	case AdviceKind::WhiteClipped:
		return "WhiteClipped";
	case AdviceKind::TooDark:
		return "TooDark";
	case AdviceKind::TooBright:
		return "TooBright";
	case AdviceKind::TooWarm:
		return "TooWarm";
	case AdviceKind::TooCool:
		return "TooCool";
	case AdviceKind::TintGreen:
		return "TintGreen";
	case AdviceKind::TintMagenta:
		return "TintMagenta";
	case AdviceKind::BlacksLifted:
		return "BlacksLifted";
	case AdviceKind::BlacksCrushed:
		return "BlacksCrushed";
	case AdviceKind::ColoursMuted:
		return "ColoursMuted";
	case AdviceKind::ColoursStrong:
		return "ColoursStrong";
	case AdviceKind::AlreadyClose:
		return "AlreadyClose";
	}
	return "?";
}

static const char *reason_name(ShotReasonKind k)
{
	switch (k) {
	case ShotReasonKind::ColoursOff:
		return "ColoursOff";
	case ShotReasonKind::Brighter:
		return "Brighter";
	case ShotReasonKind::Darker:
		return "Darker";
	case ShotReasonKind::Warmer:
		return "Warmer";
	case ShotReasonKind::Cooler:
		return "Cooler";
	case ShotReasonKind::MoreGreen:
		return "MoreGreen";
	case ShotReasonKind::MoreMagenta:
		return "MoreMagenta";
	case ShotReasonKind::NoPatches:
		return "NoPatches";
	}
	return "?";
}

static void check_opt(const std::optional<double> &v, const J &obj, const char *key, double tol = kTol)
{
	const J &j = obj[key];
	if (j.isNull()) {
		CHECK(!v.has_value());
	} else {
		CHECK(v.has_value());
		if (v)
			CHECK_NEAR(*v, j.d(), tol);
	}
}

static void check_patch(const std::optional<std::array<int, 3>> &v, const J &obj, const char *key)
{
	const J &j = obj[key];
	if (j.isNull()) {
		CHECK(!v.has_value());
	} else {
		CHECK(v.has_value());
		if (v)
			for (int c = 0; c < 3; c++)
				CHECK((*v)[c] == (int)j[c].d());
	}
}

static void check_facts(const Facts &f, const J &g)
{
	check_opt(f.exposureStops, g, "exposure_stops");
	check_opt(f.miredShift, g, "mired_shift");
	check_opt(f.tintPercent, g, "tint_percent");
	check_opt(f.saturationRatio, g, "saturation_ratio");
	check_patch(f.whitePatch, g, "white_patch");
	check_patch(f.blackPatch, g, "black_patch");
}

static Facts facts_from(const J &g)
{
	Facts f;
	if (!g["exposure_stops"].isNull())
		f.exposureStops = g["exposure_stops"].d();
	if (!g["mired_shift"].isNull())
		f.miredShift = g["mired_shift"].d();
	if (!g["tint_percent"].isNull())
		f.tintPercent = g["tint_percent"].d();
	if (!g["saturation_ratio"].isNull())
		f.saturationRatio = g["saturation_ratio"].d();
	if (!g["white_patch"].isNull())
		f.whitePatch = std::array<int, 3>{(int)g["white_patch"][0].d(), (int)g["white_patch"][1].d(),
						  (int)g["white_patch"][2].d()};
	return f;
}

/* ------------------------------------------------------------ tests */

static void test_reference_tables()
{
	context = "tables";
	CHECK(charts().size() == 2);
	const ChartDef *s24 = findChart("spyder24");
	CHECK(s24 != nullptr);
	if (s24) {
		CHECK(s24->columns() == 4);
		CHECK(s24->rows == 6);
		CHECK(s24->patches.size() == 24);
		CHECK(std::string(s24->patches.front().id) == "E1");
		CHECK(std::string(s24->patches.back().id) == "H6");
	}
	CHECK(findPatch("B3") != nullptr);
	CHECK(!patchIsGray("B3"));
	CHECK(patchIsGray("E4"));
	CHECK(patchIsGray("C6"));
	CHECK(patchIsSkin("H5"));
	CHECK(accuracyFromDeltaE(1.5) == Accuracy::Excellent);
	CHECK(accuracyFromDeltaE(3.0) == Accuracy::Good);
	CHECK(accuracyFromDeltaE(4.0) == Accuracy::NeedsWork);
}

static void test_basics()
{
	J g = load("basics");
	context = "decode/encode";
	for (const J &p : g["decode"].arr)
		CHECK_NEAR(decode(p[0].d()), p[1].d(), 1e-12);
	for (const J &p : g["encode"].arr)
		CHECK_NEAR(encode(p[0].d()), p[1].d(), 1e-12);
	context = "lab_to_linear";
	for (const J &p : g["lab_to_linear"].arr)
		check_vec(labToLinear(v3(p[0])), p[1], 1e-10);
	context = "linear_to_lab";
	for (const J &p : g["linear_to_lab"].arr)
		check_vec(linearToLab(v3(p[0])), p[1], 1e-9);
	context = "lab round trip";
	for (const J &p : g["lab_to_linear"].arr) {
		Vec3 lab = v3(p[0]);
		Vec3 back = linearToLab(labToLinear(lab));
		for (int c = 0; c < 3; c++)
			CHECK_NEAR(back[c], lab[c], 1e-6);
	}
	context = "deltaE2000";
	for (const J &p : g["delta_e"].arr)
		CHECK_NEAR(deltaE2000(v3(p[0]), v3(p[1])), p[2].d(), 1e-9);
	/* Sharma et al. published values for the first pairs */
	CHECK_NEAR(deltaE2000({50, 2.6772, -79.7751}, {50, 0, -82.7485}), 2.0425, 1e-4);
	CHECK_NEAR(deltaE2000({50, 2.49, -0.001}, {50, -2.49, 0.0009}), 7.1792, 1e-4);
	CHECK_NEAR(deltaE2000({2.0776, 0.0795, -1.1350}, {0.9033, -0.0636, -0.5514}), 0.9082, 1e-4);
	context = "hex";
	for (const J &p : g["hex"].arr)
		CHECK(hexColour(v3(p[0])) == p[1].str);
	context = "neutral_cast";
	for (const J &p : g["neutral_cast"].arr) {
		NeutralCast nc = neutralCast(v3(p[0]));
		CHECK_NEAR(nc.miredShift, p[1][0].d(), 1e-8);
		CHECK_NEAR(nc.tintPercent, p[1][1].d(), 1e-8);
	}
	context = "cct";
	for (const J &p : g["cct"].arr)
		CHECK_NEAR(cctFromXy(p[0].d(), p[1].d()), p[2].d(), 1e-8);
	context = "homography";
	for (const J &h : g["homography"].arr) {
		Homography H = homography(quad(h["quad"]));
		for (const J &m : h["map"].arr) {
			Point p = H.map(m[0].d(), m[1].d());
			CHECK_NEAR(p.x, m[2][0].d(), 1e-9);
			CHECK_NEAR(p.y, m[2][1].d(), 1e-9);
		}
	}
	context = "orders";
	{
		auto all = orders(quad(g["orders"]["quad"]));
		for (int k = 0; k < 8; k++)
			for (int c = 0; c < 4; c++) {
				CHECK(all[k][c].x == g["orders"]["orders"][k][c][0].d());
				CHECK(all[k][c].y == g["orders"]["orders"][k][c][1].d());
			}
	}
	context = "curves";
	for (const J &c : g["curves"].arr) {
		std::vector<std::pair<double, double>> pts;
		for (const J &p : c["points"].arr)
			pts.emplace_back(p[0].d(), p[1].d());
		Curve cv = Curve::fromPoints(pts);
		auto kept = cv.points();
		CHECK(kept.size() == c["kept"].size());
		for (size_t i = 0; i < kept.size() && i < c["kept"].size(); i++) {
			CHECK_NEAR(kept[i].first, c["kept"][i][0].d(), 1e-12);
			CHECK_NEAR(kept[i].second, c["kept"][i][1].d(), 1e-12);
		}
		for (const J &e : c["eval"].arr)
			CHECK_NEAR(cv(e[0].d()), e[1].d(), 1e-12);
	}
	CHECK(Curve{}(0.37) == 0.37);
}

static void check_model(const Model &m, const J &g)
{
	CHECK(std::string(fitModeName(m.mode)) == g["mode"].str);
	for (int c = 0; c < 3; c++) {
		auto pts = m.curves[c].points();
		const J &gc = g["curves"][c];
		CHECK(pts.size() == gc.size());
		for (size_t i = 0; i < pts.size() && i < gc.size(); i++) {
			CHECK_NEAR(pts[i].first, gc[i][0].d(), 1e-9);
			CHECK_NEAR(pts[i].second, gc[i][1].d(), 1e-9);
		}
	}
	for (int r = 0; r < 3; r++)
		check_vec(m.matrix[r], g["matrix"][r], 1e-9);
}

static void check_fit(const Measured &meas, const J &f, const Measured *target)
{
	FitMode mode = fitModeFromName(f["mode"].str);
	Model m = fit(meas, mode, target);
	check_model(m, f["model"]);

	/* the golden model loaded from calibrate.py's JSON behaves the same */
	Model loaded;
	CHECK(Model::fromJson(dump(f["model"]), &loaded));
	for (const J &a : f["apply"].arr) {
		check_vec(ptzcolor::apply(m, v3(a["in"])), a["out"], 1e-9);
		check_vec(ptzcolor::apply(loaded, v3(a["in"])), a["out"], 1e-9);
	}

	Evaluation ev = evaluate(meas, m);
	const J &rows = f["rows"];
	CHECK(ev.rows.size() == rows.size());
	for (size_t i = 0; i < ev.rows.size() && i < rows.size(); i++) {
		const EvalRow &r = ev.rows[i];
		CHECK(r.id == rows[i]["id"].str);
		CHECK_NEAR(r.deBefore, rows[i]["de_before"].d(), kTol);
		CHECK_NEAR(r.deAfter, rows[i]["de_after"].d(), kTol);
		CHECK(hexColour(r.measured) == rows[i]["measured"].str);
		CHECK(hexColour(r.target) == rows[i]["target"].str);
		CHECK(hexColour(r.corrected) == rows[i]["corrected"].str);
	}
	CHECK_NEAR(ev.deBeforeMean, f["de_before"].d(), kTol);
	CHECK_NEAR(ev.deAfterMean, f["de_after"].d(), kTol);
	CHECK_NEAR(ev.deAfterMax, f["de_after_max"].d(), kTol);

	/* JSON round trip keeps the model exactly */
	Model back;
	CHECK(Model::fromJson(m.toJson(), &back));
	check_model(back, f["model"]);
}

static void check_advice(const Measured &meas, const J &a)
{
	std::optional<double> k, fps;
	if (!a["current_k"].isNull())
		k = a["current_k"].d();
	if (!a["fps"].isNull())
		fps = a["fps"].d();
	Advice adv = cameraAdvice(meas, k, fps);
	check_facts(adv.facts, a["facts"]);
	CHECK(adv.flickerHint == a["flicker"].b);
	const J &items = a["items"];
	CHECK(adv.items.size() == items.size());
	for (size_t i = 0; i < adv.items.size() && i < items.size(); i++) {
		const AdviceItem &it = adv.items[i];
		CHECK(std::string(advice_name(it.kind)) == items[i]["kind"].str);
		if (items[i].has("suggested_k")) {
			CHECK(it.suggestedKelvin.has_value());
			CHECK(it.fromKelvin.has_value());
			if (it.suggestedKelvin)
				CHECK_NEAR(*it.suggestedKelvin, items[i]["suggested_k"].d(), 1e-9);
			if (it.fromKelvin)
				CHECK_NEAR(*it.fromKelvin, items[i]["from_k"].d(), 0.5);
			/* The 5600 K stand-in is never marked as the camera's value */
			if (!k)
				CHECK(!it.kelvinKnown);
		}
	}
	/* Facts survive JSON */
	Facts back;
	CHECK(Facts::fromJson(adv.facts.toJson(), &back));
	check_facts(back, a["facts"]);
	CHECK(back.clippedWhite == adv.facts.clippedWhite);
}

static void test_models()
{
	J g = load("models");
	for (const J &c : g["cases"].arr) {
		context = "model " + c["name"].str;
		Measured meas = measured(c["measured"]);
		Measured target;
		const Measured *tp = nullptr;
		if (c.has("target")) {
			target = measured(c["target"]);
			tp = &target;
		}
		for (const J &f : c["fits"].arr)
			check_fit(meas, f, tp);
		for (const J &a : c["advice"].arr)
			check_advice(meas, a);
		if (c.has("compare_self")) {
			Model m = fit(meas, FitMode::Full);
			Comparison cmp = compare(m, meas);
			check_opt(cmp.de, c["compare_self"], "de");
			check_opt(cmp.exposureStops, c["compare_self"], "exposure_stops");
			check_opt(cmp.miredShift, c["compare_self"], "mired_shift");
			check_opt(cmp.tintPercent, c["compare_self"], "tint_percent");
		}
		if (c.has("is_close"))
			CHECK(isClose(cameraAdvice(meas).facts) == c["is_close"].b);
		/* Measured JSON round trip */
		Measured back;
		CHECK(measuredFromJson(measuredToJson(meas), &back));
		CHECK(back == meas);
	}
	/* B3 is not gray any more: it does not build a curve point */
	context = "B3 not gray";
	{
		Measured m;
		m["B3"] = {0.8, 0.8, 0.9};
		Model model = fit(m, FitMode::Full);
		for (int c = 0; c < 3; c++)
			CHECK(model.curves[c].points().size() == 2); /* only (0,0) and (1,1) */
		CHECK(cameraAdvice(m).items.front().kind == AdviceKind::NoGrays);
	}
}

static std::vector<std::vector<double>> parse_cube(const std::string &text, int *size, std::string *title)
{
	std::istringstream is(text);
	is.imbue(std::locale::classic());
	std::string line;
	std::vector<std::vector<double>> rows;
	*size = 0;
	while (std::getline(is, line)) {
		if (line.rfind("TITLE ", 0) == 0) {
			*title = line.substr(6);
			continue;
		}
		if (line.rfind("LUT_3D_SIZE ", 0) == 0) {
			*size = std::atoi(line.c_str() + 12);
			continue;
		}
		if (line.empty())
			continue;
		CHECK(line.find(',') == std::string::npos);
		std::istringstream ls(line);
		ls.imbue(std::locale::classic());
		std::vector<double> v(3);
		ls >> v[0] >> v[1] >> v[2];
		CHECK(!ls.fail());
		rows.push_back(v);
	}
	return rows;
}

static void test_lut()
{
	J g = load("lut");
	context = "cube";
	Model m;
	CHECK(Model::fromJson(dump(g["model"]), &m));
	int size = (int)g["size"].d();
	int got_size = 0;
	std::string title;
	auto rows = parse_cube(cubeText(m, "Golden test", size), &got_size, &title);
	CHECK(got_size == size);
	CHECK(title == "\"Golden test\"");
	CHECK(rows.size() == g["cube"].size());
	for (size_t i = 0; i < rows.size() && i < g["cube"].size(); i++)
		for (int c = 0; c < 3; c++)
			CHECK_NEAR(rows[i][c], g["cube"][i][c].d(), 1.5e-6);

	/* bakeLut is the same grid, same order */
	std::vector<float> lut = bakeLut(m, size);
	CHECK(lut.size() == (size_t)size * size * size * 3);
	for (size_t i = 0; i < rows.size() && 3 * i + 2 < lut.size(); i++)
		for (int c = 0; c < 3; c++)
			CHECK_NEAR(lut[3 * i + c], rows[i][c], 2e-6);

	context = "identity LUT";
	Model id;
	CHECK(id.isIdentity());
	auto irows = parse_cube(cubeText(id, "Golden test", 3), &got_size, &title);
	CHECK(irows.size() == g["identity_cube"].size());
	for (size_t i = 0; i < irows.size() && i < g["identity_cube"].size(); i++)
		for (int c = 0; c < 3; c++)
			CHECK_NEAR(irows[i][c], g["identity_cube"][i][c].d(), 1.5e-6);

	/* identity model -> identity LUT, red fastest, then green, then blue */
	const int n = 17;
	std::vector<float> il = bakeLut(id, n);
	CHECK(il.size() == (size_t)n * n * n * 3);
	bool ok = il.size() == (size_t)n * n * n * 3;
	for (int b = 0; ok && b < n; b++)
		for (int gg = 0; ok && gg < n; gg++)
			for (int r = 0; ok && r < n; r++) {
				size_t o = 3 * ((size_t)r + n * ((size_t)gg + n * (size_t)b));
				ok = near_(il[o], r / (double)(n - 1), 1e-6) &&
				     near_(il[o + 1], gg / (double)(n - 1), 1e-6) &&
				     near_(il[o + 2], b / (double)(n - 1), 1e-6);
			}
	CHECK(ok);
	CHECK(il[3] > 0.0f && il[4] == 0.0f && il[5] == 0.0f); /* second entry: red moved */

	/* writeCube round trip: parseable, N^3 rows, numbers match bakeLut */
	context = "cube round trip";
	const int n33 = 33;
	std::string text = cubeText(m);
	auto r33 = parse_cube(text, &got_size, &title);
	CHECK(got_size == n33);
	CHECK(r33.size() == (size_t)n33 * n33 * n33);
	CHECK(title == "\"Camera colour calibration\"");
	std::vector<float> l33 = bakeLut(m);
	for (size_t i = 0; i < r33.size(); i += 97)
		for (int c = 0; c < 3; c++)
			CHECK_NEAR(r33[i][c], l33[3 * i + c], 1e-6);
	CHECK(text.back() == '\n');

	/* titles: 60 characters max, no quotes */
	std::string long_title(80, 'x');
	auto r = parse_cube(cubeText(id, long_title + "\"q", 2), &got_size, &title);
	CHECK(title == "\"" + std::string(60, 'x') + "\"");
	CHECK(r.size() == 8);
	parse_cube(cubeText(id, "a\"b", 2), &got_size, &title);
	CHECK(title == "\"a'b\"");

	/* amount blends in encoded space */
	context = "apply amount";
	Vec3 in = {0.3, 0.5, 0.7};
	Vec3 full = ptzcolor::apply(m, in);
	Vec3 half = ptzcolor::apply(m, in, 0.5);
	Vec3 none = ptzcolor::apply(m, in, 0.0);
	for (int c = 0; c < 3; c++) {
		CHECK_NEAR(half[c], in[c] + 0.5 * (full[c] - in[c]), 1e-12);
		CHECK_NEAR(none[c], in[c], 1e-12);
	}
	CHECK(!m.isIdentity());
}

static void test_shots()
{
	J g = load("shots");
	Model main_model;
	CHECK(Model::fromJson(dump(g["main_model"]), &main_model));
	Measured main_meas = measured(g["main_measured"]);
	for (const J &s : g["shots"].arr) {
		context = "shot " + s["name"].str;
		ShotVerdict v = shotVerdict(main_model, main_meas, measured(s["measured"]));
		const J &gv = s["verdict"];
		const std::string &needs = gv["needs"].str;
		CHECK((needs == "no" && v.needs == ShotNeeds::No) || (needs == "yes" && v.needs == ShotNeeds::Yes) ||
		      (needs == "unsure" && v.needs == ShotNeeds::Unsure));
		if (needs == "unsure") {
			CHECK(v.reasons.size() == 1 && v.reasons[0].kind == ShotReasonKind::NoPatches);
			continue;
		}
		CHECK_NEAR(v.de, gv["de"].d(), kTol);
		CHECK_NEAR(v.mainDe, gv["main_de"].d(), kTol);
		CHECK_NEAR(v.stops, gv["stops"].d(), kTol);
		CHECK_NEAR(v.mired, gv["mired"].d(), kTol);
		CHECK_NEAR(v.tint, gv["tint"].d(), kTol);
		const J &rk = gv["reason_kinds"];
		CHECK(v.reasons.size() == rk.size());
		for (size_t i = 0; i < v.reasons.size() && i < rk.size(); i++) {
			CHECK(std::string(reason_name(v.reasons[i].kind)) == rk[i][0].str);
			CHECK_NEAR(v.reasons[i].value, rk[i][1].d(), kTol);
		}
	}
}

static void test_is_close()
{
	J g = load("is_close");
	context = "is_close";
	for (const J &c : g["cases"].arr)
		CHECK(isClose(facts_from(c[0])) == c[1].b);
}

static void check_image(const J &c, PixelFormat fmt, int pad)
{
	const int w = (int)c["width"].d(), h = (int)c["height"].d();
	std::vector<uint8_t> rgb = base64(c["rgb_b64"].str);
	CHECK(rgb.size() == (size_t)w * h * 3);
	if (rgb.size() != (size_t)w * h * 3)
		return;
	const int stride = w * 4 + pad;
	std::vector<uint8_t> px((size_t)stride * h, 0xEE);
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++) {
			const uint8_t *s = &rgb[3 * ((size_t)y * w + x)];
			uint8_t *d = &px[(size_t)y * stride + 4 * (size_t)x];
			if (fmt == PixelFormat::RGBA8) {
				d[0] = s[0];
				d[1] = s[1];
				d[2] = s[2];
			} else {
				d[0] = s[2];
				d[1] = s[1];
				d[2] = s[0];
			}
			d[3] = 0x7F; /* alpha is ignored */
		}
	ImageView img;
	img.data = px.data();
	img.width = w;
	img.height = h;
	img.stride = stride;
	img.format = fmt;
	CHECK(img.valid());
	const ChartDef *chart = findChart(c["chart"].str);
	CHECK(chart != nullptr);
	if (!chart)
		return;

	SampleResult s = samplePatches(img, quad(c["quad"]), *chart);
	Measured gs = measured(c["sample"]);
	CHECK(s.patches.size() == gs.size());
	for (const auto &kv : gs) {
		auto it = s.patches.find(kv.first);
		CHECK(it != s.patches.end());
		if (it != s.patches.end())
			for (int k = 0; k < 3; k++)
				CHECK_NEAR(it->second[k], kv.second[k], 1e-12);
	}
	for (const auto &kv : c["spots"].obj) {
		CHECK(s.spots.count(kv.first) == 1);
		CHECK_NEAR(s.spots[kv.first].x, kv.second[0].d(), 1e-9);
		CHECK_NEAR(s.spots[kv.first].y, kv.second[1].d(), 1e-9);
	}

	for (const J &r : c["reads"].arr) {
		ReadResult rr = readRegion(img, quad(r["input"]), *chart);
		CHECK(rr.ok == r["ok"].b);
		if (!r["ok"].b)
			continue;
		CHECK(rr.order == (int)r["order"].d());
		CHECK_NEAR(rr.score, r["score"].d(), kTol);
		Quad gq = quad(r["quad"]);
		for (int k = 0; k < 4; k++) {
			CHECK(rr.quad[k].x == gq[k].x);
			CHECK(rr.quad[k].y == gq[k].y);
		}
		CHECK(rr.measured == measured(r["measured"]));
		CHECK(rr.spots.size() == r["spots"].size());
	}
}

static void test_images()
{
	J g = load("images");
	for (const J &c : g["cases"].arr) {
		context = "image " + c["name"].str + " RGBA";
		check_image(c, PixelFormat::RGBA8, 0);
		context = "image " + c["name"].str + " BGRA+pad";
		check_image(c, PixelFormat::BGRA8, 12);
	}
	context = "image invalid";
	ImageView none;
	CHECK(!readRegion(none, Quad{}, defaultChart()).ok);
	CHECK(samplePatches(none, Quad{}, defaultChart()).patches.empty());
}

static void test_json()
{
	context = "json";
	Quad q = {Point{1.5, 2.25}, Point{100, 2}, Point{99.125, 80}, Point{0.1, 79}};
	Quad qb{};
	CHECK(quadFromJson(quadToJson(q), &qb));
	for (int k = 0; k < 4; k++)
		CHECK(qb[k].x == q[k].x && qb[k].y == q[k].y);
	CHECK(quadFromJson("[[0,0],[1,0],[1,1],[0,1]]", &qb));
	CHECK(qb[2].x == 1 && qb[2].y == 1);
	CHECK(!quadFromJson("[[0,0],[1,0],[1,1]]", &qb));
	CHECK(!quadFromJson("nonsense", &qb));
	CHECK(qb[2].x == 1); /* untouched on failure */

	Model m;
	CHECK(Model::fromJson("{\"mode\":\"color\",\"curves\":[[[0,0],[0.5,0.4],[1,1]],[[0,0],[1,1]],[[0,0],[1,1]]],"
			      "\"matrix\":[[1.1,-0.1,0],[0,1,0],[0,0.2,0.8]]}",
			      &m));
	CHECK(m.mode == FitMode::Colour);
	CHECK(m.curves[0].points().size() == 3);
	CHECK(m.matrix[2][1] == 0.2);
	Model untouched = m;
	CHECK(!Model::fromJson("{\"mode\":\"full\",\"curves\":[[],[]],\"matrix\":[[1,0,0],[0,1,0],[0,0,1]]}", &m));
	CHECK(!Model::fromJson("", &m));
	CHECK(!Model::fromJson("{\"curves\":[[],[],[]],\"matrix\":[[1,0,0],[0,1,0]]}", &m));
	CHECK(m.matrix[2][1] == untouched.matrix[2][1]);
	Model id;
	Model idb;
	CHECK(Model::fromJson(id.toJson(), &idb));
	CHECK(idb.isIdentity());

	Measured meas = {{"E1", {0.1, 0.2, 0.30000000000000004}}, {"H6", {1, 0, 1e-9}}};
	Measured mb;
	CHECK(measuredFromJson(measuredToJson(meas), &mb));
	CHECK(mb == meas);
	CHECK(!measuredFromJson("{\"E1\":[1,2]}", &mb));

	Facts f;
	f.exposureStops = -0.5;
	f.whitePatch = std::array<int, 3>{250, 251, 252};
	f.clippedWhite = true;
	Facts fb;
	CHECK(Facts::fromJson(f.toJson(), &fb));
	CHECK(fb.exposureStops && *fb.exposureStops == -0.5);
	CHECK(!fb.miredShift);
	CHECK(fb.whitePatch && (*fb.whitePatch)[2] == 252);
	CHECK(!fb.blackPatch);
	CHECK(fb.clippedWhite);
	/* calibrate.py facts without our clipped_white key */
	CHECK(Facts::fromJson("{\"exposure_stops\":0.1,\"white_patch\":[255,250,240],\"black_patch\":null}", &fb));
	CHECK(fb.clippedWhite);
	CHECK(!fb.blackPatch);
	/* 251 is below cameraAdvice's clip threshold (encoded >= 0.985), 252 is not */
	CHECK(Facts::fromJson("{\"white_patch\":[251,240,230]}", &fb));
	CHECK(!fb.clippedWhite);
	CHECK(Facts::fromJson("{\"white_patch\":[252,240,230]}", &fb));
	CHECK(fb.clippedWhite);
}

static void test_locale()
{
	/* Numbers must not follow the C locale (OBS/Qt may set a ',' locale) */
	const char *names[] = {"de_DE.UTF-8", "de_DE.utf8", "fr_FR.UTF-8", "de_DE", "German_Germany.1252"};
	const char *set = nullptr;
	for (const char *n : names)
		if ((set = std::setlocale(LC_ALL, n)) != nullptr)
			break;
	context = std::string("locale ") + (set ? set : "(none available)");
	Model m;
	m.matrix[0] = {1.25, -0.25, 0.0};
	std::string js = m.toJson();
	CHECK(js.find("1.25") != std::string::npos);
	Model back;
	CHECK(Model::fromJson(js, &back));
	CHECK(back.matrix[0][0] == 1.25);
	std::string cube = cubeText(m, "t", 2);
	CHECK(cube.find("0,0") == std::string::npos);
	CHECK(cube.find("0.000000 0.000000 0.000000\n") != std::string::npos);
	Evaluation ev = evaluate({{"E3", {0.4, 0.41, 0.42}}}, m);
	CHECK(ev.rows.size() == 1 && ev.rows[0].deBefore > 0.0);
	CHECK(std::fabs(ev.rows[0].deBefore * 100 - std::round(ev.rows[0].deBefore * 100)) < 1e-6);
	std::setlocale(LC_ALL, "C");
}

int main(int argc, char **argv)
{
	if (argc > 1)
		g_dir = argv[1];
	test_reference_tables();
	test_basics();
	test_models();
	test_lut();
	test_shots();
	test_is_close();
	test_images();
	test_json();
	test_locale();
	if (failures)
		std::fprintf(stderr, "%d of %d check(s) failed\n", failures, checks);
	else
		std::printf("all %d checks passed\n", checks);
	return failures ? 1 : 0;
}
