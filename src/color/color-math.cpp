/* Camera colour calibration - colour maths
 *
 * SPDX-License-Identifier: GPLv2
 *
 * A faithful port of obs-color's calibrate.py (plus is_close/shot_compare
 * from video-color's app.py). Expressions keep calibrate.py's evaluation
 * order, Python's rounding (round half to even, correctly rounded
 * round(x, n)) and Python's float % so that golden tests generated from the
 * Python reference match. See color-math.hpp for the deliberate differences.
 */
#include "color-math.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iomanip>
#include <locale>
#include <set>
#include <sstream>

/* Python never fuses a*b+c; keep the compiler from doing it either, so
 * pixel rounding and golden values stay bit-compatible across platforms */
#if defined(__clang__)
#pragma clang fp contract(off)
#endif

namespace ptzcolor {

/* calibrate.py REF: id, name, L*, a*, b* (Datacolor SpyderCHECKR, D50) */
static const PatchRef kRef[] = {
	{"A1", "Low Sat. Red", 61.35, 34.81, 18.38},
	{"A2", "Low Sat. Yellow", 75.5, 5.84, 50.42},
	{"A3", "Low Sat. Green", 66.32, -25.1, 23.47},
	{"A4", "Low Sat. Cyan", 60.53, -22.6, -20.4},
	{"A5", "Low Sat. Blue", 59.66, -2.03, -28.46},
	{"A6", "Low Sat. Magenta", 59.15, 30.83, -5.72},
	{"B1", "10% Red Tint", 82.68, 5.03, 3.02},
	{"B2", "10% Green Tint", 82.25, -2.42, 3.78},
	{"B3", "10% Blue Tint", 82.29, -2.2, -2.04},
	{"B4", "90% Red Tone", 24.89, 4.43, 0.78},
	{"B5", "90% Green Tone", 25.16, 3.88, 2.13},
	{"B6", "90% Blue Tone", 26.13, 2.61, -5.03},
	{"C1", "Lightest Skin", 85.42, 9.41, 14.49},
	{"C2", "Lighter Skin", 74.28, 9.05, 27.21},
	{"C3", "Moderate Skin", 64.57, 12.39, 37.24},
	{"C4", "Medium Skin", 44.49, 17.23, 26.24},
	{"C5", "Deep Skin", 25.29, 7.95, 8.87},
	{"C6", "95% Gray", 22.67, 2.11, -1.1},
	{"D1", "5% Gray", 92.72, 1.89, 2.76},
	{"D2", "10% Gray", 88.85, 1.59, 2.27},
	{"D3", "30% Gray", 73.42, 0.99, 1.89},
	{"D4", "50% Gray", 57.15, 0.57, 1.19},
	{"D5", "70% Gray", 41.57, 0.24, 1.45},
	{"D6", "90% Gray", 25.65, 1.24, 0.05},
	{"E1", "Card White", 96.04, 2.16, 2.6},
	{"E2", "20% Gray", 80.44, 1.17, 2.05},
	{"E3", "40% Gray", 65.52, 0.69, 1.86},
	{"E4", "60% Gray", 49.62, 0.58, 1.56},
	{"E5", "80% Gray", 33.55, 0.35, 1.4},
	{"E6", "Card Black", 16.91, 1.43, -0.81},
	{"F1", "Primary Cyan", 47.12, -32.5, -28.75},
	{"F2", "Primary Magenta", 50.49, 53.45, -13.55},
	{"F3", "Primary Yellow", 83.61, 3.36, 87.02},
	{"F4", "Primary Red", 41.05, 60.75, 31.17},
	{"F5", "Primary Green", 54.14, -40.8, 34.75},
	{"F6", "Primary Blue", 24.75, 13.78, -49.48},
	{"G1", "Primary Orange", 60.94, 38.21, 61.31},
	{"G2", "Blueprint", 37.8, 7.3, -43.04},
	{"G3", "Pink", 49.81, 48.5, 15.76},
	{"G4", "Violet", 28.88, 19.36, -24.48},
	{"G5", "Apple Green", 72.45, -23.6, 60.47},
	{"G6", "Sunflower", 71.65, 23.74, 72.28},
	{"H1", "Aqua", 70.19, -31.9, 1.98},
	{"H2", "Lavender", 54.38, 8.84, -25.71},
	{"H3", "Evergreen", 42.03, -15.8, 22.93},
	{"H4", "Steel Blue", 48.82, -5.11, -23.08},
	{"H5", "Classic Light Skin", 65.1, 18.14, 18.68},
	{"H6", "Classic Dark Skin", 36.13, 14.15, 15.78},
};

static std::vector<PatchRef> chart_patches(const std::string &cols, int rows)
{
	std::vector<PatchRef> out;
	for (char c : cols) {
		for (int r = 1; r <= rows; r++) {
			std::string id = std::string(1, c) + std::to_string(r);
			if (const PatchRef *p = findPatch(id))
				out.push_back(*p);
		}
	}
	return out;
}

const std::vector<ChartDef> &charts()
{
	static const std::vector<ChartDef> list = [] {
		std::vector<ChartDef> v;
		ChartDef s24;
		s24.id = "spyder24";
		s24.name = "SpyderCHECKR 24 (or the gray and bright color page of the 48)";
		s24.cols = "EFGH";
		s24.rows = 6;
		s24.patches = chart_patches(s24.cols, s24.rows);
		s24.grays = {"E1", "E2", "E3", "E4", "E5", "E6"};
		s24.skin = {"H5", "H6"};
		v.push_back(s24);

		ChartDef s48;
		s48.id = "spyder48_left";
		s48.name = "SpyderCHECKR 48, the other page (tints, skin tones, soft colors)";
		s48.cols = "ABCD";
		s48.rows = 6;
		s48.patches = chart_patches(s48.cols, s48.rows);
		/* Declared grays: column D plus C6 "95% Gray". B3 "10% Blue Tint"
		 * is not gray (calibrate.py's a/b test counted it) */
		s48.grays = {"D1", "D2", "D3", "D4", "D5", "D6", "C6"};
		s48.skin = {"C1", "C2", "C3", "C4", "C5"};
		v.push_back(s48);
		return v;
	}();
	return list;
}

const ChartDef *findChart(const std::string &id)
{
	for (const ChartDef &c : charts())
		if (c.id == id)
			return &c;
	return nullptr;
}

const ChartDef &defaultChart()
{
	return charts().front();
}

const PatchRef *findPatch(const std::string &id)
{
	for (const PatchRef &p : kRef)
		if (id == p.id)
			return &p;
	return nullptr;
}

bool patchIsGray(const std::string &id)
{
	for (const ChartDef &c : charts())
		if (std::find(c.grays.begin(), c.grays.end(), id) != c.grays.end())
			return true;
	return false;
}

bool patchIsSkin(const std::string &id)
{
	/* calibrate.py SKIN */
	static const std::set<std::string> skin = {"C1", "C2", "C3", "C4", "C5", "H5", "H6"};
	return skin.count(id) > 0;
}

/* ------------------------------------------------------------ helpers */

namespace {

constexpr double kPi = 3.14159265358979323846;
/* CPython mathmodule.c: degrees() = radToDeg * x, radians() = degToRad * x */
constexpr double kDegToRad = kPi / 180.0;
constexpr double kRadToDeg = 180.0 / kPi;

/* Python's float % (result takes the sign of the divisor) */
double py_mod(double x, double m)
{
	double r = std::fmod(x, m);
	if (r != 0.0) {
		if ((m < 0) != (r < 0))
			r += m;
	} else {
		r = std::copysign(0.0, m);
	}
	return r;
}

/* Python round(x): round half to even (FE_TONEAREST is the default mode) */
double py_round0(double x)
{
	return std::nearbyint(x);
}

/* Locale-independent "%.*f" (std::locale::classic, never the C locale) */
std::string fixed_str(double v, int digits)
{
	std::ostringstream os;
	os.imbue(std::locale::classic());
	os << std::fixed << std::setprecision(digits) << v;
	return os.str();
}

bool parse_double(const std::string &s, double *out)
{
	std::istringstream is(s);
	is.imbue(std::locale::classic());
	double v = 0.0;
	is >> v;
	if (is.fail())
		return false;
	is >> std::ws;
	if (!is.eof())
		return false;
	*out = v;
	return true;
}

/* Python round(x, n): correctly rounded decimal (via the exact decimal
 * expansion that "%.nf" prints), parsed back */
double py_round(double x, int digits)
{
	if (!std::isfinite(x))
		return x;
	double v = x;
	parse_double(fixed_str(x, digits), &v);
	return v;
}

/* Shortest decimal that parses back to the same double, '.' always.
 * Non-finite numbers are written as 0 (JSON has no NaN) */
std::string num_str(double v)
{
	if (!std::isfinite(v))
		return "0";
	std::string s;
	for (int p = 15; p <= 17; p++) {
		std::ostringstream os;
		os.imbue(std::locale::classic());
		os << std::setprecision(p) << v;
		s = os.str();
		double back = 0.0;
		if (parse_double(s, &back) && back == v)
			break;
	}
	return s;
}

/* Python's built-in sum() of floats. Since Python 3.12 it uses Neumaier's
 * compensated summation, which calibrate.py relies on wherever it calls
 * sum() (means, the geometric mean, _mm). Plain += gives different last
 * bits and so different round(x, 2) results at ties */
struct PySum {
	double f = 0.0;
	double c = 0.0;
	void add(double x)
	{
		double t = f + x;
		if (std::fabs(f) >= std::fabs(x))
			c += (f - t) + x;
		else
			c += (x - t) + f;
		f = t;
	}
	double value() const { return (c != 0.0 && std::isfinite(c)) ? f + c : f; }
};

/* calibrate.py _mm: sum(a[r][k] * b[k][c] for k in range(3)) */
double dot3(double a0, double b0, double a1, double b1, double a2, double b2)
{
	PySum s;
	s.add(a0 * b0);
	s.add(a1 * b1);
	s.add(a2 * b2);
	return s.value();
}

const Vec3 kD50 = {0.96422, 1.0, 0.82521};
const Vec3 kD65 = {0.95047, 1.0, 1.08883};
const Mat3 kBradford = {Vec3{0.8951, 0.2664, -0.1614}, Vec3{-0.7502, 1.7135, 0.0367}, Vec3{0.0389, -0.0685, 1.0296}};
const Mat3 kRgbToXyz = {Vec3{0.4124564, 0.3575761, 0.1804375}, Vec3{0.2126729, 0.7151522, 0.0721750},
			Vec3{0.0193339, 0.1191920, 0.9503041}};

Mat3 adapt(const Vec3 &src, const Vec3 &dst)
{
	Vec3 s = mul(kBradford, src), d = mul(kBradford, dst);
	Mat3 diag = {Vec3{d[0] / s[0], 0.0, 0.0}, Vec3{0.0, d[1] / s[1], 0.0}, Vec3{0.0, 0.0, d[2] / s[2]}};
	return mul(inverse(kBradford), mul(diag, kBradford));
}

struct Constants {
	Mat3 d50ToD65, d65ToD50, xyzToRgb;
	Constants() : d50ToD65(adapt(kD50, kD65)), d65ToD50(adapt(kD65, kD50)), xyzToRgb(inverse(kRgbToXyz)) {}
};

const Constants &K()
{
	static const Constants k;
	return k;
}

/* "Python truthiness" of an optional number: absent or 0 -> fallback */
double or_value(const std::optional<double> &v, double fallback)
{
	return (v && *v != 0.0) ? *v : fallback;
}

/* ------------------------------------------------------------ minimal JSON */

struct JVal {
	enum Type { Null, Bool, Num, Str, Arr, Obj } type = Null;
	bool b = false;
	double num = 0.0;
	std::string str;
	std::vector<JVal> arr;
	std::vector<std::pair<std::string, JVal>> obj;

	const JVal *get(const std::string &key) const
	{
		for (const auto &kv : obj)
			if (kv.first == key)
				return &kv.second;
		return nullptr;
	}
};

class JParser {
public:
	explicit JParser(const std::string &s) : s_(s) {}

	bool parse(JVal *out)
	{
		if (!value(out, 0))
			return false;
		ws();
		return i_ == s_.size();
	}

private:
	const std::string &s_;
	size_t i_ = 0;

	void ws()
	{
		while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\t' || s_[i_] == '\n' || s_[i_] == '\r'))
			i_++;
	}

	bool lit(const char *w)
	{
		size_t n = std::strlen(w);
		if (s_.compare(i_, n, w) != 0)
			return false;
		i_ += n;
		return true;
	}

	static void utf8(std::string *o, uint32_t cp)
	{
		if (cp < 0x80) {
			o->push_back((char)cp);
		} else if (cp < 0x800) {
			o->push_back((char)(0xC0 | (cp >> 6)));
			o->push_back((char)(0x80 | (cp & 0x3F)));
		} else if (cp < 0x10000) {
			o->push_back((char)(0xE0 | (cp >> 12)));
			o->push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
			o->push_back((char)(0x80 | (cp & 0x3F)));
		} else {
			o->push_back((char)(0xF0 | (cp >> 18)));
			o->push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
			o->push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
			o->push_back((char)(0x80 | (cp & 0x3F)));
		}
	}

	bool hex4(uint32_t *cp)
	{
		if (i_ + 4 > s_.size())
			return false;
		uint32_t v = 0;
		for (int k = 0; k < 4; k++) {
			char c = s_[i_++];
			v <<= 4;
			if (c >= '0' && c <= '9')
				v |= (uint32_t)(c - '0');
			else if (c >= 'a' && c <= 'f')
				v |= (uint32_t)(c - 'a' + 10);
			else if (c >= 'A' && c <= 'F')
				v |= (uint32_t)(c - 'A' + 10);
			else
				return false;
		}
		*cp = v;
		return true;
	}

	bool string(std::string *o)
	{
		if (i_ >= s_.size() || s_[i_] != '"')
			return false;
		i_++;
		while (i_ < s_.size()) {
			char c = s_[i_++];
			if (c == '"')
				return true;
			if ((unsigned char)c < 0x20)
				return false;
			if (c != '\\') {
				o->push_back(c);
				continue;
			}
			if (i_ >= s_.size())
				return false;
			char e = s_[i_++];
			switch (e) {
			case '"':
			case '\\':
			case '/':
				o->push_back(e);
				break;
			case 'b':
				o->push_back('\b');
				break;
			case 'f':
				o->push_back('\f');
				break;
			case 'n':
				o->push_back('\n');
				break;
			case 'r':
				o->push_back('\r');
				break;
			case 't':
				o->push_back('\t');
				break;
			case 'u': {
				uint32_t cp = 0;
				if (!hex4(&cp))
					return false;
				if (cp >= 0xD800 && cp < 0xDC00 && s_.compare(i_, 2, "\\u") == 0) {
					i_ += 2;
					uint32_t lo = 0;
					if (!hex4(&lo) || lo < 0xDC00 || lo >= 0xE000)
						return false;
					cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
				}
				utf8(o, cp);
				break;
			}
			default:
				return false;
			}
		}
		return false;
	}

	bool number(double *v)
	{
		size_t start = i_;
		while (i_ < s_.size() && (std::isdigit((unsigned char)s_[i_]) || s_[i_] == '-' || s_[i_] == '+' ||
					  s_[i_] == '.' || s_[i_] == 'e' || s_[i_] == 'E'))
			i_++;
		if (i_ == start)
			return false;
		return parse_double(s_.substr(start, i_ - start), v);
	}

	bool value(JVal *out, int depth)
	{
		if (depth > 32)
			return false;
		ws();
		if (i_ >= s_.size())
			return false;
		char c = s_[i_];
		if (c == '{') {
			out->type = JVal::Obj;
			i_++;
			ws();
			if (i_ < s_.size() && s_[i_] == '}') {
				i_++;
				return true;
			}
			for (;;) {
				ws();
				std::string key;
				if (!string(&key))
					return false;
				ws();
				if (i_ >= s_.size() || s_[i_] != ':')
					return false;
				i_++;
				JVal v;
				if (!value(&v, depth + 1))
					return false;
				out->obj.emplace_back(std::move(key), std::move(v));
				ws();
				if (i_ < s_.size() && s_[i_] == ',') {
					i_++;
					continue;
				}
				if (i_ < s_.size() && s_[i_] == '}') {
					i_++;
					return true;
				}
				return false;
			}
		}
		if (c == '[') {
			out->type = JVal::Arr;
			i_++;
			ws();
			if (i_ < s_.size() && s_[i_] == ']') {
				i_++;
				return true;
			}
			for (;;) {
				JVal v;
				if (!value(&v, depth + 1))
					return false;
				out->arr.push_back(std::move(v));
				ws();
				if (i_ < s_.size() && s_[i_] == ',') {
					i_++;
					continue;
				}
				if (i_ < s_.size() && s_[i_] == ']') {
					i_++;
					return true;
				}
				return false;
			}
		}
		if (c == '"') {
			out->type = JVal::Str;
			return string(&out->str);
		}
		if (lit("true")) {
			out->type = JVal::Bool;
			out->b = true;
			return true;
		}
		if (lit("false")) {
			out->type = JVal::Bool;
			return true;
		}
		if (lit("null")) {
			out->type = JVal::Null;
			return true;
		}
		out->type = JVal::Num;
		return number(&out->num);
	}
};

bool parse_json(const std::string &s, JVal *out)
{
	return JParser(s).parse(out);
}

bool json_num(const JVal *v, double *out)
{
	if (!v || v->type != JVal::Num || !std::isfinite(v->num))
		return false;
	*out = v->num;
	return true;
}

bool json_vec3(const JVal &v, Vec3 *out)
{
	if (v.type != JVal::Arr || v.arr.size() != 3)
		return false;
	Vec3 r{};
	for (int c = 0; c < 3; c++)
		if (!json_num(&v.arr[c], &r[c]))
			return false;
	*out = r;
	return true;
}

std::string json_escape(const std::string &s)
{
	std::string o = "\"";
	for (char c : s) {
		switch (c) {
		case '"':
			o += "\\\"";
			break;
		case '\\':
			o += "\\\\";
			break;
		case '\n':
			o += "\\n";
			break;
		case '\r':
			o += "\\r";
			break;
		case '\t':
			o += "\\t";
			break;
		default:
			if ((unsigned char)c < 0x20) {
				char buf[8];
				std::snprintf(buf, sizeof(buf), "\\u%04x", (unsigned)(unsigned char)c);
				o += buf;
			} else {
				o.push_back(c);
			}
		}
	}
	o += "\"";
	return o;
}

std::string vec3_json(const Vec3 &v)
{
	return "[" + num_str(v[0]) + "," + num_str(v[1]) + "," + num_str(v[2]) + "]";
}

} // namespace

/* ------------------------------------------------------------ colour maths */

double decode(double v)
{
	return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
}

double encode(double v)
{
	v = std::min(1.0, std::max(0.0, v));
	return v <= 0.0031308 ? 12.92 * v : 1.055 * std::pow(v, 1.0 / 2.4) - 0.055;
}

Vec3 decode(const Vec3 &v)
{
	return {decode(v[0]), decode(v[1]), decode(v[2])};
}

Vec3 encode(const Vec3 &v)
{
	return {encode(v[0]), encode(v[1]), encode(v[2])};
}

Vec3 labToLinear(double L, double a, double b)
{
	const double eps = 216.0 / 24389.0;
	const double kappa = 24389.0 / 27.0;
	double fy = (L + 16) / 116;
	double fx = fy + a / 500, fz = fy - b / 200;
	auto f = [&](double t) {
		return std::pow(t, 3.0) > eps ? std::pow(t, 3.0) : (116 * t - 16) / kappa;
	};
	double y = L > 8 ? std::pow(fy, 3.0) : L / kappa;
	Vec3 xyz = {kD50[0] * f(fx), kD50[1] * y, kD50[2] * f(fz)};
	return mul(K().xyzToRgb, mul(K().d50ToD65, xyz));
}

Vec3 labToLinear(const Vec3 &lab)
{
	return labToLinear(lab[0], lab[1], lab[2]);
}

Vec3 linearToLab(const Vec3 &rgb)
{
	const double eps = 216.0 / 24389.0;
	const double kappa = 24389.0 / 27.0;
	Vec3 xyz = mul(K().d65ToD50, mul(kRgbToXyz, rgb));
	auto f = [&](double t) {
		return t > eps ? std::pow(t, 1.0 / 3.0) : (kappa * t + 16) / 116;
	};
	double fx = f(xyz[0] / kD50[0]), fy = f(xyz[1] / kD50[1]), fz = f(xyz[2] / kD50[2]);
	return {116 * fy - 16, 500 * (fx - fy), 200 * (fy - fz)};
}

double deltaE2000(const Vec3 &l1, const Vec3 &l2)
{
	const double L1 = l1[0], a1 = l1[1], b1 = l1[2];
	const double L2 = l2[0], a2 = l2[1], b2 = l2[2];
	const double p25_7 = std::pow(25.0, 7.0);
	double c1 = std::hypot(a1, b1), c2 = std::hypot(a2, b2);
	double cb = (c1 + c2) / 2;
	double g = 0.5 * (1 - std::sqrt(std::pow(cb, 7.0) / (std::pow(cb, 7.0) + p25_7)));
	double a1p = a1 * (1 + g), a2p = a2 * (1 + g);
	double c1p = std::hypot(a1p, b1), c2p = std::hypot(a2p, b2);
	double h1p = py_mod(kRadToDeg * std::atan2(b1, a1p), 360.0);
	double h2p = py_mod(kRadToDeg * std::atan2(b2, a2p), 360.0);
	double dL = L2 - L1, dC = c2p - c1p;
	double dh;
	if (c1p * c2p == 0)
		dh = 0;
	else if (std::fabs(h2p - h1p) <= 180)
		dh = h2p - h1p;
	else
		dh = h2p - h1p - 360 * std::copysign(1.0, h2p - h1p);
	double dH = 2 * std::sqrt(c1p * c2p) * std::sin(kDegToRad * (dh / 2));
	double Lb = (L1 + L2) / 2, Cb = (c1p + c2p) / 2;
	double hb;
	if (c1p * c2p == 0)
		hb = h1p + h2p;
	else if (std::fabs(h1p - h2p) <= 180)
		hb = (h1p + h2p) / 2;
	else
		hb = h1p + h2p < 360 ? (h1p + h2p + 360) / 2 : (h1p + h2p - 360) / 2;
	double t = (1 - 0.17 * std::cos(kDegToRad * (hb - 30)) + 0.24 * std::cos(kDegToRad * (2 * hb)) +
		    0.32 * std::cos(kDegToRad * (3 * hb + 6)) - 0.20 * std::cos(kDegToRad * (4 * hb - 63)));
	double sl = 1 + 0.015 * std::pow(Lb - 50, 2.0) / std::sqrt(20 + std::pow(Lb - 50, 2.0));
	double sc = 1 + 0.045 * Cb, sh = 1 + 0.015 * Cb * t;
	double rt = -2 * std::sqrt(std::pow(Cb, 7.0) / (std::pow(Cb, 7.0) + p25_7)) *
		    std::sin(kDegToRad * (60 * std::exp(-std::pow((hb - 275) / 25, 2.0))));
	return std::sqrt(std::pow(dL / sl, 2.0) + std::pow(dC / sc, 2.0) + std::pow(dH / sh, 2.0) +
			 rt * (dC / sc) * (dH / sh));
}

double luminance(const Vec3 &rgb)
{
	return 0.2126 * rgb[0] + 0.7152 * rgb[1] + 0.0722 * rgb[2];
}

std::string hexColour(const Vec3 &enc)
{
	static const char digits[] = "0123456789abcdef";
	std::string s = "#";
	for (double c : enc) {
		int v = (int)py_round0(255 * std::min(1.0, std::max(0.0, c)));
		v = std::min(255, std::max(0, v));
		s.push_back(digits[v >> 4]);
		s.push_back(digits[v & 15]);
	}
	return s;
}

Vec3 mul(const Mat3 &m, const Vec3 &v)
{
	return {m[0][0] * v[0] + m[0][1] * v[1] + m[0][2] * v[2], m[1][0] * v[0] + m[1][1] * v[1] + m[1][2] * v[2],
		m[2][0] * v[0] + m[2][1] * v[1] + m[2][2] * v[2]};
}

Mat3 mul(const Mat3 &a, const Mat3 &b)
{
	Mat3 r{};
	for (int i = 0; i < 3; i++)
		for (int j = 0; j < 3; j++)
			r[i][j] = dot3(a[i][0], b[0][j], a[i][1], b[1][j], a[i][2], b[2][j]);
	return r;
}

Mat3 inverse(const Mat3 &m)
{
	const double a = m[0][0], b = m[0][1], c = m[0][2];
	const double d = m[1][0], e = m[1][1], f = m[1][2];
	const double g = m[2][0], h = m[2][1], i = m[2][2];
	double det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
	if (det == 0.0)
		return identity3();
	return {Vec3{(e * i - f * h) / det, (c * h - b * i) / det, (b * f - c * e) / det},
		Vec3{(f * g - d * i) / det, (a * i - c * g) / det, (c * d - a * f) / det},
		Vec3{(d * h - e * g) / det, (b * g - a * h) / det, (a * e - b * d) / det}};
}

Mat3 identity3()
{
	return {Vec3{1.0, 0.0, 0.0}, Vec3{0.0, 1.0, 0.0}, Vec3{0.0, 0.0, 1.0}};
}

/* ------------------------------------------------------------ the frame */

Point Homography::map(double u, double v) const
{
	double w = g * u + h * v + 1.0;
	return {(a * u + b * v + c) / w, (d * u + e * v + f) / w};
}

Homography homography(const Quad &q)
{
	const double x0 = q[0].x, y0 = q[0].y, x1 = q[1].x, y1 = q[1].y;
	const double x2 = q[2].x, y2 = q[2].y, x3 = q[3].x, y3 = q[3].y;
	double dx1 = x1 - x2, dx2 = x3 - x2, dy1 = y1 - y2, dy2 = y3 - y2;
	double sx = x0 - x1 + x2 - x3, sy = y0 - y1 + y2 - y3;
	Homography H;
	if (std::fabs(sx) < 1e-12 && std::fabs(sy) < 1e-12) {
		H.g = H.h = 0.0;
	} else {
		double den = dx1 * dy2 - dx2 * dy1;
		if (den == 0.0) /* degenerate quad (Python raises); keep it affine */
			H.g = H.h = 0.0;
		else {
			H.g = (sx * dy2 - dx2 * sy) / den;
			H.h = (dx1 * sy - sx * dy1) / den;
		}
	}
	H.a = x1 - x0 + H.g * x1;
	H.b = x3 - x0 + H.h * x3;
	H.c = x0;
	H.d = y1 - y0 + H.g * y1;
	H.e = y3 - y0 + H.h * y3;
	H.f = y0;
	return H;
}

SampleResult samplePatches(const ImageView &img, const Quad &quad, const ChartDef &chart)
{
	SampleResult out;
	Homography H = homography(quad);
	const int ncol = chart.columns();
	const int rows = chart.rows;
	if (ncol <= 0 || rows <= 0)
		return out;
	const bool ok = img.valid();
	const int ri = img.format == PixelFormat::BGRA8 ? 2 : 0;
	const int bi = img.format == PixelFormat::BGRA8 ? 0 : 2;
	std::vector<int> vals[3];
	for (int ci = 0; ci < ncol; ci++) {
		for (int r = 0; r < rows; r++) {
			for (auto &v : vals)
				v.clear();
			for (int i = 0; i < 7; i++) {
				for (int j = 0; j < 7; j++) {
					double u = (ci + 0.32 + 0.36 * i / 6) / ncol;
					double v = (r + 0.32 + 0.36 * j / 6) / rows;
					Point p = H.map(u, v);
					if (!ok || !std::isfinite(p.x) || !std::isfinite(p.y))
						continue;
					double xr = py_round0(p.x), yr = py_round0(p.y);
					if (xr < 0 || yr < 0 || xr >= img.width || yr >= img.height)
						continue;
					const uint8_t *px = img.data + (size_t)yr * (size_t)img.stride + (size_t)xr * 4;
					vals[0].push_back(px[ri]);
					vals[1].push_back(px[1]);
					vals[2].push_back(px[bi]);
				}
			}
			std::string pid = std::string(1, chart.cols[ci]) + std::to_string(r + 1);
			if (!vals[0].empty()) {
				Vec3 m{};
				for (int c = 0; c < 3; c++) {
					std::sort(vals[c].begin(), vals[c].end());
					m[c] = vals[c][vals[c].size() / 2] / 255.0;
				}
				out.patches[pid] = m;
			}
			out.spots[pid] = H.map((ci + 0.5) / ncol, (r + 0.5) / rows);
		}
	}
	return out;
}

std::array<Quad, 8> orders(const Quad &quad)
{
	std::array<Quad, 8> out{};
	for (int start = 0; start < 4; start++) {
		for (int s = 0; s < 2; s++) {
			int step = s == 0 ? 1 : -1;
			Quad q{};
			for (int k = 0; k < 4; k++)
				q[k] = quad[(((start + step * k) % 4) + 4) % 4];
			out[start * 2 + s] = q;
		}
	}
	return out;
}

ReadResult readRegion(const ImageView &img, const Quad &quad, const ChartDef &chart)
{
	ReadResult best;
	const size_t need = (size_t)chart.columns() * (size_t)chart.rows;
	std::array<Quad, 8> all = orders(quad);
	for (int k = 0; k < 8; k++) {
		SampleResult s = samplePatches(img, all[k], chart);
		if (s.patches.size() < need)
			continue;
		std::vector<std::pair<double, double>> pairs;
		PySum spread_sum;
		int ngray = 0;
		for (const auto &kv : s.patches) {
			if (!patchIsGray(kv.first))
				continue;
			const PatchRef *ref = findPatch(kv.first);
			if (!ref)
				continue;
			pairs.emplace_back(ref->L, luminance(decode(kv.second)));
			const Vec3 &m = kv.second;
			spread_sum.add(std::max({m[0], m[1], m[2]}) - std::min({m[0], m[1], m[2]}));
			ngray++;
		}
		/* the gray ramp must get darker as the reference gets darker */
		std::sort(pairs.begin(), pairs.end());
		int bad = 0;
		for (size_t i = 1; i < pairs.size(); i++)
			if (pairs[i].second < pairs[i - 1].second - 0.005)
				bad++;
		/* and grays should be more alike in colour than the bright patches */
		double spread = spread_sum.value() / std::max(1, ngray);
		Model model = fit(s.patches, FitMode::Colour);
		Evaluation ev = evaluate(s.patches, model);
		PySum sum;
		for (const EvalRow &r : ev.rows)
			sum.add(r.deAfter);
		double err = sum.value() / (double)s.patches.size();
		double score = err + 25 * bad + 30 * spread;
		if (!best.ok || score < best.score) {
			best.ok = true;
			best.score = score;
			best.measured = std::move(s.patches);
			best.spots = std::move(s.spots);
			best.quad = all[k];
			best.order = k;
		}
	}
	return best;
}

/* ------------------------------------------------------------ the model */

const char *fitModeName(FitMode m)
{
	return m == FitMode::Colour ? "color" : "full";
}

FitMode fitModeFromName(const std::string &s)
{
	return s == "color" ? FitMode::Colour : FitMode::Full;
}

Curve Curve::fromPoints(std::vector<std::pair<double, double>> points)
{
	std::sort(points.begin(), points.end());
	Curve c;
	double best = 0.0;
	for (const auto &p : points) {
		best = std::max(best, p.second);
		if (!c.xs.empty() && p.first - c.xs.back() < 1e-6) {
			c.ys.back() = std::max(c.ys.back(), best);
			continue;
		}
		c.xs.push_back(p.first);
		c.ys.push_back(best);
	}
	return c;
}

double Curve::operator()(double x) const
{
	if (xs.empty())
		return x;
	if (x <= xs[0])
		return xs[0] == 0 ? ys[0] : ys[0] * x / xs[0];
	/* first i >= 1 with x <= xs[i] (calibrate.py's linear scan) */
	auto it = std::lower_bound(xs.begin() + 1, xs.end(), x);
	if (it == xs.end())
		return ys.back();
	size_t i = (size_t)(it - xs.begin());
	double t = (x - xs[i - 1]) / (xs[i] - xs[i - 1]);
	return ys[i - 1] + t * (ys[i] - ys[i - 1]);
}

std::vector<std::pair<double, double>> Curve::points() const
{
	std::vector<std::pair<double, double>> out;
	for (size_t i = 0; i < xs.size() && i < ys.size(); i++)
		out.emplace_back(xs[i], ys[i]);
	return out;
}

bool Model::isIdentity() const
{
	const double eps = 1e-9;
	for (const Curve &c : curves)
		for (size_t i = 0; i < c.xs.size(); i++) {
			/* identity on 0..1 only if it is y = x there */
			if (std::fabs(c.xs[i] - c.ys[i]) > eps)
				return false;
		}
	for (const Curve &c : curves) {
		if (c.xs.empty())
			continue;
		/* points on y = x must also cover 0..1 (beyond the last point it holds) */
		if (c.xs.back() < 1.0 - eps)
			return false;
	}
	Mat3 id = identity3();
	for (int r = 0; r < 3; r++)
		for (int k = 0; k < 3; k++)
			if (std::fabs(matrix[r][k] - id[r][k]) > eps)
				return false;
	return true;
}

std::string Model::toJson() const
{
	std::string s = "{\"mode\":";
	s += json_escape(fitModeName(mode));
	s += ",\"curves\":[";
	for (int c = 0; c < 3; c++) {
		if (c)
			s += ",";
		s += "[";
		auto pts = curves[c].points();
		if (pts.empty()) /* identity, in a form calibrate.py's _pwl() accepts */
			pts = {{0.0, 0.0}, {1.0, 1.0}};
		for (size_t i = 0; i < pts.size(); i++) {
			if (i)
				s += ",";
			s += "[" + num_str(pts[i].first) + "," + num_str(pts[i].second) + "]";
		}
		s += "]";
	}
	s += "],\"matrix\":[";
	for (int r = 0; r < 3; r++) {
		if (r)
			s += ",";
		s += vec3_json(matrix[r]);
	}
	s += "]}";
	return s;
}

bool Model::fromJson(const std::string &json, Model *out)
{
	JVal root;
	if (!out || !parse_json(json, &root) || root.type != JVal::Obj)
		return false;
	Model m;
	const JVal *mode = root.get("mode");
	if (mode && mode->type == JVal::Str)
		m.mode = fitModeFromName(mode->str);
	const JVal *curves = root.get("curves");
	if (!curves || curves->type != JVal::Arr || curves->arr.size() != 3)
		return false;
	for (int c = 0; c < 3; c++) {
		const JVal &list = curves->arr[c];
		if (list.type != JVal::Arr)
			return false;
		std::vector<std::pair<double, double>> pts;
		for (const JVal &p : list.arr) {
			if (p.type != JVal::Arr || p.arr.size() != 2)
				return false;
			double x = 0, y = 0;
			if (!json_num(&p.arr[0], &x) || !json_num(&p.arr[1], &y))
				return false;
			pts.emplace_back(x, y);
		}
		/* calibrate.py model_fn() rebuilds each curve with _pwl() */
		m.curves[c] = Curve::fromPoints(std::move(pts));
	}
	const JVal *matrix = root.get("matrix");
	if (!matrix || matrix->type != JVal::Arr || matrix->arr.size() != 3)
		return false;
	for (int r = 0; r < 3; r++)
		if (!json_vec3(matrix->arr[r], &m.matrix[r]))
			return false;
	*out = std::move(m);
	return true;
}

Model fit(const Measured &measured, FitMode mode, const Measured *target)
{
	std::vector<std::string> ids;
	std::vector<Vec3> m_lin, t_lin;
	for (const auto &kv : measured) {
		const PatchRef *ref = findPatch(kv.first);
		if (!ref)
			continue;
		Vec3 t;
		if (target) {
			auto it = target->find(kv.first);
			if (it == target->end())
				continue;
			t = decode(it->second);
		} else {
			t = labToLinear(ref->L, ref->a, ref->b);
		}
		Vec3 m = decode(kv.second);
		if (mode == FitMode::Colour) {
			double ym = luminance(m), yt = luminance(t);
			if (yt > 1e-6)
				for (double &c : t)
					c = c * ym / yt;
		}
		for (double &c : t)
			c = std::max(0.0, c);
		ids.push_back(kv.first);
		m_lin.push_back(m);
		t_lin.push_back(t);
	}
	const size_t n = ids.size();

	Model model;
	model.mode = mode;
	for (int c = 0; c < 3; c++) {
		std::vector<std::pair<double, double>> pts = {{0.0, 0.0}, {1.0, 1.0}};
		for (size_t k = 0; k < n; k++)
			if (patchIsGray(ids[k]))
				pts.emplace_back(m_lin[k][c], t_lin[k][c]);
		model.curves[c] = Curve::fromPoints(std::move(pts));
	}

	/* 3x3 matrix with rows summing to 1 (grays stay gray), least squares on all patches */
	std::vector<Vec3> x(n);
	for (size_t k = 0; k < n; k++)
		for (int c = 0; c < 3; c++)
			x[k][c] = model.curves[c](m_lin[k][c]);
	for (int r = 0; r < 3; r++) {
		double s11 = 0, s12 = 0, s22 = 0, b1 = 0, b2 = 0;
		for (size_t k = 0; k < n; k++) {
			double wgt = patchIsSkin(ids[k]) ? 2.0 : 1.0;
			double p = x[k][0] - x[k][2], q = x[k][1] - x[k][2];
			double y = t_lin[k][r] - x[k][2];
			s11 += wgt * p * p;
			s12 += wgt * p * q;
			s22 += wgt * q * q;
			b1 += wgt * p * y;
			b2 += wgt * q * y;
		}
		/* a little pull toward "no change" keeps it stable with few or noisy patches */
		double lam = 0.002 * (double)n;
		double ident[3] = {r == 0 ? 1.0 : 0.0, r == 1 ? 1.0 : 0.0, r == 2 ? 1.0 : 0.0};
		s11 += lam;
		s22 += lam;
		b1 += lam * (ident[0] - ident[2] * 0);
		b2 += lam * ident[1];
		double det = s11 * s22 - s12 * s12;
		double m0, m1;
		if (std::fabs(det) < 1e-12) {
			m0 = ident[0];
			m1 = ident[1];
		} else {
			m0 = (b1 * s22 - b2 * s12) / det;
			m1 = (s11 * b2 - s12 * b1) / det;
		}
		model.matrix[r] = {m0, m1, 1 - m0 - m1};
	}
	return model;
}

Vec3 apply(const Model &model, const Vec3 &encoded)
{
	Vec3 lin;
	for (int c = 0; c < 3; c++)
		lin[c] = model.curves[c](decode(encoded[c]));
	return encode(mul(model.matrix, lin));
}

Vec3 apply(const Model &model, const Vec3 &encoded, double amount)
{
	Vec3 out = ptzcolor::apply(model, encoded);
	for (int c = 0; c < 3; c++)
		out[c] = encoded[c] + amount * (out[c] - encoded[c]);
	return out;
}

Evaluation evaluate(const Measured &measured, const Model &model)
{
	Evaluation ev;
	PySum sb, sa;
	for (const auto &kv : measured) {
		const PatchRef *ref = findPatch(kv.first);
		if (!ref)
			continue;
		EvalRow row;
		row.id = kv.first;
		row.name = ref->name;
		Vec3 lab = {ref->L, ref->a, ref->b};
		row.measured = kv.second;
		row.target = encode(labToLinear(lab));
		row.corrected = ptzcolor::apply(model, kv.second);
		row.deBefore = py_round(deltaE2000(lab, linearToLab(decode(kv.second))), 2);
		row.deAfter = py_round(deltaE2000(lab, linearToLab(decode(row.corrected))), 2);
		sb.add(row.deBefore);
		sa.add(row.deAfter);
		ev.deAfterMax = std::max(ev.deAfterMax, row.deAfter);
		ev.rows.push_back(std::move(row));
	}
	double n = ev.rows.empty() ? 1.0 : (double)ev.rows.size();
	ev.deBeforeMean = py_round(sb.value() / n, 2);
	ev.deAfterMean = py_round(sa.value() / n, 2);
	return ev;
}

Accuracy accuracyFromDeltaE(double mean_de)
{
	if (mean_de < 2.0)
		return Accuracy::Excellent;
	if (mean_de < 4.0)
		return Accuracy::Good;
	return Accuracy::NeedsWork;
}

/* ------------------------------------------------------------ LUT output */

std::vector<float> bakeLut(const Model &model, int size)
{
	std::vector<float> out;
	if (size < 2 || size > 256)
		return out;
	const double n = size - 1;
	out.resize((size_t)size * size * size * 3);
	size_t o = 0;
	for (int b = 0; b < size; b++)
		for (int g = 0; g < size; g++)
			for (int r = 0; r < size; r++) {
				Vec3 v = ptzcolor::apply(model, Vec3{r / n, g / n, b / n});
				out[o++] = (float)v[0];
				out[o++] = (float)v[1];
				out[o++] = (float)v[2];
			}
	return out;
}

std::string cubeText(const Model &model, const std::string &title, int size)
{
	if (size < 2 || size > 256)
		size = 33;
	/* TITLE: at most 60 characters (whole UTF-8 sequences), no quotes or line breaks */
	std::string t;
	int chars = 0;
	for (size_t i = 0; i < title.size() && chars < 60;) {
		unsigned char c = (unsigned char)title[i];
		size_t len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
		if (i + len > title.size())
			break;
		if (len == 1 && (c == '"' || c < 0x20))
			t.push_back(c == '"' ? '\'' : ' ');
		else
			t.append(title, i, len);
		i += len;
		chars++;
	}
	std::ostringstream os;
	os.imbue(std::locale::classic());
	os << "TITLE \"" << t << "\"\nLUT_3D_SIZE " << size << "\n\n";
	os << std::fixed << std::setprecision(6);
	const double n = size - 1;
	for (int b = 0; b < size; b++)
		for (int g = 0; g < size; g++)
			for (int r = 0; r < size; r++) { /* red changes fastest, as .cube expects */
				Vec3 v = ptzcolor::apply(model, Vec3{r / n, g / n, b / n});
				os << v[0] << ' ' << v[1] << ' ' << v[2] << '\n';
			}
	return os.str();
}

/* ------------------------------------------------------------ camera advice */

double cctFromXy(double x, double y)
{
	double n = (x - 0.3320) / (0.1858 - y);
	return 449 * std::pow(n, 3.0) + 3525 * std::pow(n, 2.0) + 6823.3 * n + 5520.33;
}

NeutralCast neutralCast(const Vec3 &rgb)
{
	PySum tsum;
	for (double c : rgb)
		tsum.add(c);
	double tot = tsum.value();
	if (tot == 0.0)
		tot = 1e-6;
	Vec3 xyz = mul(kRgbToXyz, Vec3{rgb[0] / tot, rgb[1] / tot, rgb[2] / tot});
	double s = xyz[0] + xyz[1] + xyz[2];
	double cct = s != 0.0 ? cctFromXy(xyz[0] / s, xyz[1] / s) : 6504;
	if (std::isnan(cct))
		cct = 6504;
	cct = std::min(20000.0, std::max(1500.0, cct));
	double r = std::max(rgb[0], 1e-6), g = std::max(rgb[1], 1e-6), b = std::max(rgb[2], 1e-6);
	NeutralCast nc;
	nc.miredShift = 1e6 / cct - 1e6 / 6504;
	nc.tintPercent = (g / std::sqrt(r * b) - 1) * 100;
	return nc;
}

std::string Facts::toJson() const
{
	auto opt = [](const std::optional<double> &v) {
		return v ? num_str(*v) : std::string("null");
	};
	auto patch = [](const std::optional<std::array<int, 3>> &p) {
		if (!p)
			return std::string("null");
		return "[" + std::to_string((*p)[0]) + "," + std::to_string((*p)[1]) + "," + std::to_string((*p)[2]) +
		       "]";
	};
	std::string s = "{";
	s += "\"exposure_stops\":" + opt(exposureStops);
	s += ",\"mired_shift\":" + opt(miredShift);
	s += ",\"tint_percent\":" + opt(tintPercent);
	s += ",\"saturation_ratio\":" + opt(saturationRatio);
	s += ",\"white_patch\":" + patch(whitePatch);
	s += ",\"black_patch\":" + patch(blackPatch);
	s += std::string(",\"clipped_white\":") + (clippedWhite ? "true" : "false");
	s += "}";
	return s;
}

bool Facts::fromJson(const std::string &json, Facts *out)
{
	JVal root;
	if (!out || !parse_json(json, &root) || root.type != JVal::Obj)
		return false;
	Facts f;
	auto num = [&](const char *key, std::optional<double> *dst) {
		double v = 0;
		if (json_num(root.get(key), &v))
			*dst = v;
	};
	auto patch = [&](const char *key, std::optional<std::array<int, 3>> *dst) {
		const JVal *v = root.get(key);
		Vec3 p{};
		if (v && json_vec3(*v, &p))
			*dst = std::array<int, 3>{(int)py_round0(p[0]), (int)py_round0(p[1]), (int)py_round0(p[2])};
	};
	num("exposure_stops", &f.exposureStops);
	num("mired_shift", &f.miredShift);
	num("tint_percent", &f.tintPercent);
	num("saturation_ratio", &f.saturationRatio);
	patch("white_patch", &f.whitePatch);
	patch("black_patch", &f.blackPatch);
	const JVal *clipped = root.get("clipped_white");
	if (clipped && clipped->type == JVal::Bool)
		f.clippedWhite = clipped->b;
	else if (f.whitePatch) /* older data: derive from the rounded patch, with
				 * cameraAdvice's threshold (encoded >= 0.985, so 252) */
		f.clippedWhite = std::max({(*f.whitePatch)[0], (*f.whitePatch)[1], (*f.whitePatch)[2]}) / 255.0 >=
				 0.985;
	*out = f;
	return true;
}

Advice cameraAdvice(const Measured &measured, std::optional<double> current_kelvin, std::optional<double> fps)
{
	Advice adv;
	std::vector<std::string> grays;
	for (const auto &kv : measured)
		if (patchIsGray(kv.first) && findPatch(kv.first))
			grays.push_back(kv.first);
	if (grays.empty()) {
		adv.items.push_back(AdviceItem{AdviceKind::NoGrays, 0.0, std::nullopt, std::nullopt});
		return adv;
	}
	auto ref_lin = [](const std::string &id) {
		const PatchRef *p = findPatch(id);
		return labToLinear(p->L, p->a, p->b);
	};
	std::vector<Vec3> ratios;
	for (const std::string &id : grays) {
		Vec3 t = ref_lin(id);
		Vec3 m = decode(measured.at(id));
		double lt = luminance(t);
		if (0.03 < lt && lt < 0.6 && std::min({m[0], m[1], m[2]}) > 0.002) {
			Vec3 r;
			for (int c = 0; c < 3; c++)
				r[c] = m[c] / std::max(t[c], 1e-6);
			ratios.push_back(r);
		}
	}
	if (ratios.empty()) {
		for (const std::string &id : grays) {
			Vec3 t = ref_lin(id);
			Vec3 m = measured.at(id);
			Vec3 r;
			for (int c = 0; c < 3; c++)
				r[c] = decode(m[c]) / std::max(t[c], 1e-6);
			ratios.push_back(r);
		}
	}
	Vec3 gm;
	for (int c = 0; c < 3; c++) {
		PySum s;
		for (const Vec3 &r : ratios)
			s.add(std::log(std::max(r[c], 1e-6)));
		gm[c] = std::exp(s.value() / (double)ratios.size());
	}
	double stops = std::log2(std::max(luminance(gm), 1e-6));
	Facts &facts = adv.facts;
	facts.exposureStops = py_round(stops, 2);

	const Vec3 *white = nullptr;
	const Vec3 *black = nullptr;
	for (const char *id : {"E1", "D1"}) {
		auto it = measured.find(id);
		if (it != measured.end()) {
			white = &it->second;
			break;
		}
	}
	std::string black_id;
	for (const char *id : {"E6", "C6"}) {
		auto it = measured.find(id);
		if (it != measured.end()) {
			black = &it->second;
			black_id = id;
			break;
		}
	}
	auto max3 = [](const Vec3 &v) {
		return std::max({v[0], v[1], v[2]});
	};
	auto to255 = [](const Vec3 &v) {
		return std::array<int, 3>{(int)py_round0(255 * v[0]), (int)py_round0(255 * v[1]),
					  (int)py_round0(255 * v[2])};
	};
	bool clipped = white && max3(*white) >= 0.985;
	facts.clippedWhite = clipped;
	if (white)
		facts.whitePatch = to255(*white);
	if (black)
		facts.blackPatch = to255(*black);

	if (clipped)
		adv.items.push_back({AdviceKind::WhiteClipped, 0.0, std::nullopt, std::nullopt});
	else if (stops < -0.33)
		adv.items.push_back({AdviceKind::TooDark, std::fabs(stops), std::nullopt, std::nullopt});
	else if (stops > 0.33)
		adv.items.push_back({AdviceKind::TooBright, stops, std::nullopt, std::nullopt});

	/* white balance from the gray ramp's colour */
	NeutralCast nc = neutralCast(gm);
	double shift = nc.miredShift, tint = nc.tintPercent;
	facts.miredShift = py_round(shift, 1);
	facts.tintPercent = py_round(tint, 1);
	if (std::fabs(shift) >= 8) {
		AdviceItem it;
		it.kind = shift > 0 ? AdviceKind::TooWarm : AdviceKind::TooCool;
		it.amount = std::fabs(shift);
		double k = or_value(current_kelvin, 0.0);
		double den = k != 0.0 ? 1e6 / k + shift : 0.0;
		it.kelvinKnown = true;
		if (k == 0.0 || !(den > 0.0) || !std::isfinite(den)) {
			k = 5600.0; /* calibrate.py's example when the camera's value is unknown */
			den = 1e6 / k + shift;
			it.kelvinKnown = false;
		}
		it.fromKelvin = k;
		if (den > 0.0)
			it.suggestedKelvin = py_round0(1e6 / den / 50) * 50;
		adv.items.push_back(it);
	}
	if (std::fabs(tint) >= 3)
		adv.items.push_back({tint > 0 ? AdviceKind::TintGreen : AdviceKind::TintMagenta, std::fabs(tint),
				     std::nullopt, std::nullopt});

	/* contrast and black level */
	if (black) {
		const PatchRef *bref = findPatch(black_id);
		double tb = encode(labToLinear(bref->L, bref->a, bref->b)[1]);
		if (max3(*black) > tb + 0.08 && !clipped)
			adv.items.push_back({AdviceKind::BlacksLifted, 0.0, std::nullopt, std::nullopt});
		else if (max3(*black) < 0.02)
			adv.items.push_back({AdviceKind::BlacksCrushed, 0.0, std::nullopt, std::nullopt});
	}

	/* saturation from the strong colour patches, after fixing the grays */
	Model model = fit(measured, FitMode::Colour);
	std::vector<double> ratios_c;
	for (const auto &kv : measured) {
		const PatchRef *ref = findPatch(kv.first);
		if (!ref)
			continue;
		double tc = std::hypot(ref->a, ref->b);
		if (tc < 30)
			continue;
		Vec3 lin;
		for (int c = 0; c < 3; c++)
			lin[c] = model.curves[c](decode(kv.second[c]));
		Vec3 lab = linearToLab(lin);
		ratios_c.push_back(std::hypot(lab[1], lab[2]) / tc);
	}
	if (!ratios_c.empty()) {
		std::sort(ratios_c.begin(), ratios_c.end());
		double sat = ratios_c[ratios_c.size() / 2];
		facts.saturationRatio = py_round(sat, 2);
		if (sat < 0.85)
			adv.items.push_back({AdviceKind::ColoursMuted, (1 - sat) * 100, std::nullopt, std::nullopt});
		else if (sat > 1.15)
			adv.items.push_back({AdviceKind::ColoursStrong, (sat - 1) * 100, std::nullopt, std::nullopt});
	}
	adv.flickerHint = fps && *fps != 0.0;
	if (adv.items.empty())
		adv.items.push_back({AdviceKind::AlreadyClose, 0.0, std::nullopt, std::nullopt});
	return adv;
}

Comparison compare(const Model &model, const Measured &measured)
{
	Comparison cmp;
	Measured corrected;
	PySum sum;
	for (const auto &kv : measured) {
		const PatchRef *ref = findPatch(kv.first);
		if (!ref)
			continue;
		Vec3 c = ptzcolor::apply(model, kv.second);
		corrected[kv.first] = c;
		sum.add(deltaE2000(Vec3{ref->L, ref->a, ref->b}, linearToLab(decode(c))));
	}
	if (!corrected.empty())
		cmp.de = py_round(sum.value() / (double)corrected.size(), 2);
	Facts f = cameraAdvice(corrected).facts;
	cmp.exposureStops = f.exposureStops;
	cmp.miredShift = f.miredShift;
	cmp.tintPercent = f.tintPercent;
	return cmp;
}

bool isClose(const Facts &f, const Thresholds &th)
{
	double sat = or_value(f.saturationRatio, 1.0);
	bool white_ok =
		!(f.whitePatch && std::max({(*f.whitePatch)[0], (*f.whitePatch)[1], (*f.whitePatch)[2]}) >= 251);
	return std::fabs(or_value(f.exposureStops, 0.0)) <= th.stops &&
	       std::fabs(or_value(f.miredShift, 0.0)) <= th.mired &&
	       std::fabs(or_value(f.tintPercent, 0.0)) <= th.tint && 0.85 <= sat && sat <= 1.15 && white_ok;
}

ShotVerdict shotVerdict(const Model &main_model, const Measured &main_measured, const Measured &measured,
			const Thresholds &th)
{
	ShotVerdict v;
	Comparison base = compare(main_model, main_measured);
	Comparison other = compare(main_model, measured);
	if (!other.de) {
		v.needs = ShotNeeds::Unsure;
		v.reasons.push_back({ShotReasonKind::NoPatches, 0.0});
		return v;
	}
	v.de = *other.de;
	v.mainDe = base.de.value_or(0.0);
	v.stops = py_round(or_value(other.exposureStops, 0.0) - or_value(base.exposureStops, 0.0), 2);
	v.mired = py_round(or_value(other.miredShift, 0.0) - or_value(base.miredShift, 0.0), 1);
	v.tint = py_round(or_value(other.tintPercent, 0.0) - or_value(base.tintPercent, 0.0), 1);
	if (v.de > th.de)
		v.reasons.push_back({ShotReasonKind::ColoursOff, v.de});
	if (std::fabs(v.stops) > th.stops)
		v.reasons.push_back(
			{v.stops > 0 ? ShotReasonKind::Brighter : ShotReasonKind::Darker, std::fabs(v.stops)});
	if (std::fabs(v.mired) > th.mired)
		v.reasons.push_back(
			{v.mired > 0 ? ShotReasonKind::Warmer : ShotReasonKind::Cooler, std::fabs(v.mired)});
	if (std::fabs(v.tint) > th.tint)
		v.reasons.push_back(
			{v.tint > 0 ? ShotReasonKind::MoreGreen : ShotReasonKind::MoreMagenta, std::fabs(v.tint)});
	v.needs = v.reasons.empty() ? ShotNeeds::No : ShotNeeds::Yes;
	return v;
}

/* ------------------------------------------------------------ JSON helpers */

std::string measuredToJson(const Measured &m)
{
	std::string s = "{";
	bool first = true;
	for (const auto &kv : m) {
		if (!first)
			s += ",";
		first = false;
		s += json_escape(kv.first) + ":" + vec3_json(kv.second);
	}
	s += "}";
	return s;
}

bool measuredFromJson(const std::string &json, Measured *out)
{
	JVal root;
	if (!out || !parse_json(json, &root) || root.type != JVal::Obj)
		return false;
	Measured m;
	for (const auto &kv : root.obj) {
		Vec3 v{};
		if (!json_vec3(kv.second, &v))
			return false;
		m[kv.first] = v;
	}
	*out = std::move(m);
	return true;
}

std::string quadToJson(const Quad &q)
{
	std::string s = "[";
	for (int i = 0; i < 4; i++) {
		if (i)
			s += ",";
		s += "[" + num_str(q[i].x) + "," + num_str(q[i].y) + "]";
	}
	s += "]";
	return s;
}

bool quadFromJson(const std::string &json, Quad *out)
{
	JVal root;
	if (!out || !parse_json(json, &root) || root.type != JVal::Arr || root.arr.size() != 4)
		return false;
	Quad q{};
	for (int i = 0; i < 4; i++) {
		const JVal &p = root.arr[i];
		if (p.type != JVal::Arr || p.arr.size() != 2 || !json_num(&p.arr[0], &q[i].x) ||
		    !json_num(&p.arr[1], &q[i].y))
			return false;
	}
	*out = q;
	return true;
}

} // namespace ptzcolor
