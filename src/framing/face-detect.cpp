/* Automatic framing - YuNet face detector, plain C++17
 *
 * SPDX-License-Identifier: GPLv2
 *
 * See face-detect.hpp for the binding behaviour, tests/framing/yunet_graph.md
 * for the network and tools/convert_yunet.py for the yunet.bin format.
 *
 * Implementation notes:
 *  - Feature maps are planar float32 (C x H x W), batch 1.
 *  - Pointwise (1x1) convolutions are a small blocked GEMM: 8 output
 *    channels x 256 pixels of accumulators, the inner loop is a plain
 *    multiply-add over contiguous pixels so the compiler vectorises it.
 *  - 3x3 convolutions (depthwise, the 1-channel heads and the dense stem
 *    c00) copy each input plane into a zero-bordered scratch plane, then
 *    add nine shifted rows; again contiguous inner loops.
 *  - No intrinsics, no threads; every buffer is local to the call, so
 *    detect()/runNetwork() are re-entrant on one loaded detector.
 */
#include "framing/face-detect.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <utility>

namespace ptzframe {

const char *const kOutputNames[12] = {"cls_8",  "cls_16",  "cls_32",  "obj_8", "obj_16", "obj_32",
				      "bbox_8", "bbox_16", "bbox_32", "kps_8", "kps_16", "kps_32"};

namespace {

/* ------------------------------------------------------------ file format */

constexpr char kMagic[8] = {'P', 'T', 'Z', 'Y', 'U', 'N', 'E', 'T'};
constexpr uint32_t kVersion = 1;
constexpr uint32_t kConvCount = 53;
constexpr uint32_t kTensorCount = kConvCount * 2;
constexpr size_t kHeaderBytes = 64;
constexpr size_t kEntryBytes = 80;

uint32_t rd_u32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

uint32_t crc32(const uint8_t *data, size_t n)
{
	static uint32_t table[256];
	static bool init = [] {
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t c = i;
			for (int k = 0; k < 8; k++)
				c = (c & 1u) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
			table[i] = c;
		}
		return true;
	}();
	(void)init;
	uint32_t c = 0xFFFFFFFFu;
	for (size_t i = 0; i < n; i++)
		c = table[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
	return c ^ 0xFFFFFFFFu;
}

/* The architecture the port implements (yunet_graph.md, conv layer table) */
struct ExpectedConv {
	int out_ch, in_ch, k, stride, pad;
	bool depthwise, relu;
};

std::vector<ExpectedConv> expected_arch()
{
	std::vector<ExpectedConv> a;
	a.push_back({16, 3, 3, 2, 1, false, true}); /* c00 */
	const int blocks[14][2] = {{16, 16}, {16, 16}, {16, 32}, {32, 32}, {32, 64}, {64, 64}, {64, 64},
				   {64, 64}, {64, 64}, {64, 64}, {64, 64}, {64, 64}, {64, 64}, {64, 64}};
	for (const auto &b : blocks) {
		a.push_back({b[1], b[0], 1, 1, 0, false, false});
		a.push_back({b[1], 1, 3, 1, 1, true, true});
	}
	const int head_ch[4] = {1, 4, 1, 10}; /* cls, bbox, obj, kps */
	for (int c : head_ch)
		for (int level = 0; level < 3; level++) {
			a.push_back({c, 64, 1, 1, 0, false, false});
			a.push_back({c, 1, 3, 1, 1, c > 1, false});
		}
	return a;
}

/* ------------------------------------------------------------ tensors */

struct Map {
	int c = 0, h = 0, w = 0;
	std::vector<float> d;

	Map() = default;
	Map(int c_, int h_, int w_) : c(c_), h(h_), w(w_), d((size_t)c_ * (size_t)h_ * (size_t)w_) {}
	size_t plane() const { return (size_t)h * (size_t)w; }
	float *ch(int i) { return d.data() + (size_t)i * plane(); }
	const float *ch(int i) const { return d.data() + (size_t)i * plane(); }
};

struct Layer {
	const float *w = nullptr; /* OIHW */
	const float *b = nullptr;
	int out_ch = 0, in_ch = 0, k = 1, stride = 1, pad = 0;
	bool depthwise = false, relu = false;
};

inline void relu_inplace(float *p, size_t n)
{
	for (size_t i = 0; i < n; i++)
		p[i] = p[i] > 0.0f ? p[i] : 0.0f;
}

/* 1x1, stride 1, no padding: out[o][p] = b[o] + sum_i w[o][i] * in[i][p] */
Map conv1x1(const Map &in, const Layer &L)
{
	constexpr int OB = 8;
	constexpr size_t PB = 256;
	Map out(L.out_ch, in.h, in.w);
	const size_t N = in.plane();
	const int C = in.c;
	float acc[OB][PB];
	for (size_t p0 = 0; p0 < N; p0 += PB) {
		const size_t pn = std::min(PB, N - p0);
		for (int o0 = 0; o0 < L.out_ch; o0 += OB) {
			const int on = std::min(OB, L.out_ch - o0);
			for (int j = 0; j < on; j++) {
				const float bj = L.b[o0 + j];
				for (size_t p = 0; p < pn; p++)
					acc[j][p] = bj;
			}
			if (on == OB) {
				for (int i = 0; i < C; i++) {
					const float *x = in.ch(i) + p0;
					const float *wr = L.w + (size_t)o0 * (size_t)C + (size_t)i;
					const float w0 = wr[0], w1 = wr[(size_t)C], w2 = wr[(size_t)C * 2],
						    w3 = wr[(size_t)C * 3], w4 = wr[(size_t)C * 4],
						    w5 = wr[(size_t)C * 5], w6 = wr[(size_t)C * 6],
						    w7 = wr[(size_t)C * 7];
					for (size_t p = 0; p < pn; p++) {
						const float v = x[p];
						acc[0][p] += w0 * v;
						acc[1][p] += w1 * v;
						acc[2][p] += w2 * v;
						acc[3][p] += w3 * v;
						acc[4][p] += w4 * v;
						acc[5][p] += w5 * v;
						acc[6][p] += w6 * v;
						acc[7][p] += w7 * v;
					}
				}
			} else {
				for (int i = 0; i < C; i++) {
					const float *x = in.ch(i) + p0;
					for (int j = 0; j < on; j++) {
						const float wj = L.w[(size_t)(o0 + j) * (size_t)C + (size_t)i];
						float *a = acc[j];
						for (size_t p = 0; p < pn; p++)
							a[p] += wj * x[p];
					}
				}
			}
			for (int j = 0; j < on; j++) {
				float *dst = out.ch(o0 + j) + p0;
				std::memcpy(dst, acc[j], pn * sizeof(float));
				if (L.relu)
					relu_inplace(dst, pn);
			}
		}
	}
	return out;
}

/* Copies a plane into a zero-bordered scratch plane of (h+2p) x (w+2p) */
void pad_plane(const float *src, int h, int w, int p, std::vector<float> &dst)
{
	const size_t pw = (size_t)(w + 2 * p);
	dst.assign(pw * (size_t)(h + 2 * p), 0.0f);
	for (int y = 0; y < h; y++)
		std::memcpy(dst.data() + (size_t)(y + p) * pw + (size_t)p, src + (size_t)y * (size_t)w,
			    (size_t)w * sizeof(float));
}

/* Accumulates one k x k kernel over one padded input plane into dst
 * (oh x ow), stride s */
void accumulate_kxk(const std::vector<float> &padded, int pw, const float *k9, int k, int s, float *dst, int oh, int ow)
{
	for (int y = 0; y < oh; y++) {
		float *o = dst + (size_t)y * (size_t)ow;
		for (int ky = 0; ky < k; ky++) {
			const float *row = padded.data() + (size_t)(y * s + ky) * (size_t)pw;
			for (int kx = 0; kx < k; kx++) {
				const float wv = k9[ky * k + kx];
				const float *r = row + kx;
				if (s == 1) {
					for (int x = 0; x < ow; x++)
						o[x] += wv * r[x];
				} else {
					for (int x = 0; x < ow; x++)
						o[x] += wv * r[(size_t)x * (size_t)s];
				}
			}
		}
	}
}

/* k x k convolution, dense (groups = 1) or depthwise (groups = channels) */
Map conv_kxk(const Map &in, const Layer &L)
{
	const int oh = (in.h + 2 * L.pad - L.k) / L.stride + 1;
	const int ow = (in.w + 2 * L.pad - L.k) / L.stride + 1;
	Map out(L.out_ch, oh, ow);
	const size_t op = out.plane();
	const size_t kk = (size_t)L.k * (size_t)L.k;
	for (int o = 0; o < L.out_ch; o++) {
		float *dst = out.ch(o);
		std::fill(dst, dst + op, L.b[o]);
	}
	std::vector<float> padded;
	const int pw = in.w + 2 * L.pad;
	if (L.depthwise) {
		for (int c = 0; c < L.out_ch; c++) {
			pad_plane(in.ch(c), in.h, in.w, L.pad, padded);
			accumulate_kxk(padded, pw, L.w + (size_t)c * kk, L.k, L.stride, out.ch(c), oh, ow);
		}
	} else {
		for (int i = 0; i < L.in_ch; i++) {
			pad_plane(in.ch(i), in.h, in.w, L.pad, padded);
			for (int o = 0; o < L.out_ch; o++)
				accumulate_kxk(padded, pw, L.w + ((size_t)o * (size_t)L.in_ch + (size_t)i) * kk, L.k,
					       L.stride, out.ch(o), oh, ow);
		}
	}
	if (L.relu)
		relu_inplace(out.d.data(), out.d.size());
	return out;
}

Map run_conv(const Map &in, const Layer &L)
{
	if (L.k == 1 && L.stride == 1 && L.pad == 0 && !L.depthwise)
		return conv1x1(in, L);
	return conv_kxk(in, L);
}

/* MaxPool 2x2, stride 2, floor */
Map maxpool2(const Map &in)
{
	const int oh = in.h / 2, ow = in.w / 2;
	Map out(in.c, oh, ow);
	for (int c = 0; c < in.c; c++) {
		const float *s = in.ch(c);
		float *d = out.ch(c);
		for (int y = 0; y < oh; y++) {
			const float *r0 = s + (size_t)(2 * y) * (size_t)in.w;
			const float *r1 = r0 + in.w;
			float *o = d + (size_t)y * (size_t)ow;
			for (int x = 0; x < ow; x++) {
				const float a = std::max(r0[2 * x], r0[2 * x + 1]);
				const float b = std::max(r1[2 * x], r1[2 * x + 1]);
				o[x] = std::max(a, b);
			}
		}
	}
	return out;
}

/* skip += nearest-upsample-x2(low) (asymmetric, floor) */
void add_upsampled(Map &skip, const Map &low)
{
	for (int c = 0; c < skip.c; c++) {
		float *d = skip.ch(c);
		const float *s = low.ch(c);
		for (int y = 0; y < skip.h; y++) {
			const int sy = std::min(y / 2, low.h - 1);
			const float *r = s + (size_t)sy * (size_t)low.w;
			float *o = d + (size_t)y * (size_t)skip.w;
			for (int x = 0; x < skip.w; x++)
				o[x] += r[std::min(x / 2, low.w - 1)];
		}
	}
}

/* NCHW -> [cells x C], optional sigmoid */
std::vector<float> to_cells(const Map &m, bool sigmoid)
{
	const size_t n = m.plane();
	std::vector<float> out(n * (size_t)m.c);
	for (int c = 0; c < m.c; c++) {
		const float *s = m.ch(c);
		for (size_t i = 0; i < n; i++) {
			float v = s[i];
			if (sigmoid)
				v = 1.0f / (1.0f + std::exp(-v));
			out[i * (size_t)m.c + (size_t)c] = v;
		}
	}
	return out;
}

/* ------------------------------------------------------------ resampling */

/* Area (box) resampling weights: dst sample i covers source [i*s, (i+1)*s) */
struct Taps {
	std::vector<int> first;    /* per dst sample: first source index */
	std::vector<int> count;    /* number of taps */
	std::vector<size_t> start; /* offset into weight */
	std::vector<float> weight;
};

Taps area_taps(int src, int dst)
{
	Taps t;
	t.first.resize((size_t)dst);
	t.count.resize((size_t)dst);
	t.start.resize((size_t)dst);
	const double s = (double)src / (double)dst;
	for (int i = 0; i < dst; i++) {
		const double a = i * s, b = std::min((double)src, (i + 1) * s);
		const int j0 = std::min(src - 1, (int)std::floor(a));
		const int j1 = std::max(j0 + 1, std::min(src, (int)std::ceil(b - 1e-9)));
		t.first[(size_t)i] = j0;
		t.count[(size_t)i] = j1 - j0;
		t.start[(size_t)i] = t.weight.size();
		double sum = 0.0;
		std::vector<double> ws;
		for (int j = j0; j < j1; j++) {
			const double ov = std::min(b, (double)(j + 1)) - std::max(a, (double)j);
			ws.push_back(std::max(0.0, ov));
			sum += ws.back();
		}
		for (double w : ws)
			t.weight.push_back((float)(sum > 0.0 ? w / sum : 1.0 / (double)ws.size()));
	}
	return t;
}

int pad32(int v)
{
	return v > 0 ? (v + 31) / 32 * 32 : 0;
}

/* Byte offsets of B, G, R within a pixel */
void bgr_offsets(ptzcolor::PixelFormat f, int &ob, int &og, int &orr)
{
	og = 1;
	if (f == ptzcolor::PixelFormat::BGRA8) {
		ob = 0;
		orr = 2;
	} else {
		ob = 2;
		orr = 0;
	}
}

/* Downscales img to dw x dh with area averaging straight into the B,G,R
 * planes of a zero-padded pw x ph blob */
void resample_to_blob(const ptzcolor::ImageView &img, int dw, int dh, std::vector<float> &blob, int pw, int ph)
{
	blob.assign((size_t)3 * (size_t)pw * (size_t)ph, 0.0f);
	int ob, og, orr;
	bgr_offsets(img.format, ob, og, orr);
	const Taps tx = area_taps(img.width, dw);
	const Taps ty = area_taps(img.height, dh);
	/* horizontal pass: per source row -> dw x 3 floats */
	std::vector<float> hrow((size_t)dw * 3);
	std::vector<float> acc((size_t)dw * 3);
	const size_t plane = (size_t)pw * (size_t)ph;
	for (int y = 0; y < dh; y++) {
		std::fill(acc.begin(), acc.end(), 0.0f);
		for (int k = 0; k < ty.count[(size_t)y]; k++) {
			const int sy = ty.first[(size_t)y] + k;
			const float wy = ty.weight[ty.start[(size_t)y] + (size_t)k];
			const uint8_t *row = img.data + (size_t)sy * (size_t)img.stride;
			for (int x = 0; x < dw; x++) {
				float b = 0, g = 0, r = 0;
				const size_t w0 = tx.start[(size_t)x];
				const int sx0 = tx.first[(size_t)x];
				for (int j = 0; j < tx.count[(size_t)x]; j++) {
					const uint8_t *px = row + (size_t)(sx0 + j) * 4;
					const float wx = tx.weight[w0 + (size_t)j];
					b += wx * (float)px[ob];
					g += wx * (float)px[og];
					r += wx * (float)px[orr];
				}
				hrow[(size_t)x * 3] = b;
				hrow[(size_t)x * 3 + 1] = g;
				hrow[(size_t)x * 3 + 2] = r;
			}
			for (size_t i = 0; i < acc.size(); i++)
				acc[i] += wy * hrow[i];
		}
		float *pb = blob.data() + (size_t)y * (size_t)pw;
		float *pg = pb + plane;
		float *pr = pg + plane;
		for (int x = 0; x < dw; x++) {
			pb[x] = acc[(size_t)x * 3];
			pg[x] = acc[(size_t)x * 3 + 1];
			pr[x] = acc[(size_t)x * 3 + 2];
		}
	}
}

float iou(const Face &a, const Face &b)
{
	const float ix = std::max(0.0f, std::min(a.x + a.w, b.x + b.w) - std::max(a.x, b.x));
	const float iy = std::max(0.0f, std::min(a.y + a.h, b.y + b.h) - std::max(a.y, b.y));
	const float inter = ix * iy;
	const float uni = a.w * a.h + b.w * b.h - inter;
	return uni > 0.0f ? inter / uni : 0.0f;
}

} // namespace

/* ------------------------------------------------------------ load */

bool FaceDetector::load(const std::string &path)
{
	m_convs.clear();
	m_loaded = false;
	m_error.clear();
	auto fail = [this](const std::string &why) {
		m_convs.clear();
		m_loaded = false;
		m_error = why;
		return false;
	};

	std::ifstream f(path, std::ios::binary);
	if (!f)
		return fail("cannot open " + path);
	std::vector<uint8_t> file((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
	if (file.size() < kHeaderBytes)
		return fail("file too small: " + path);
	if (std::memcmp(file.data(), kMagic, sizeof(kMagic)) != 0)
		return fail("not a yunet.bin file (bad magic): " + path);
	const uint8_t *h = file.data();
	const uint32_t version = rd_u32(h + 8), count = rd_u32(h + 12), table_off = rd_u32(h + 16);
	const uint32_t data_off = rd_u32(h + 20), data_bytes = rd_u32(h + 24), crc = rd_u32(h + 28);
	if (version != kVersion)
		return fail("unsupported yunet.bin version " + std::to_string(version));
	if (count != kTensorCount)
		return fail("unexpected tensor count " + std::to_string(count));
	if ((size_t)table_off + (size_t)count * kEntryBytes > file.size() ||
	    (size_t)data_off + (size_t)data_bytes != file.size())
		return fail("truncated or inconsistent yunet.bin");
	if (crc32(file.data() + data_off, data_bytes) != crc)
		return fail("yunet.bin data CRC mismatch (corrupt file)");

	const std::vector<ExpectedConv> arch = expected_arch();
	std::vector<Conv> convs(kConvCount);
	for (uint32_t t = 0; t < count; t++) {
		const uint8_t *e = file.data() + table_off + (size_t)t * kEntryBytes;
		char name[49] = {};
		std::memcpy(name, e, 48);
		const uint32_t ndim = rd_u32(e + 48);
		uint32_t dims[4];
		for (int k = 0; k < 4; k++)
			dims[k] = rd_u32(e + 52 + 4 * k);
		const uint32_t off = rd_u32(e + 68), n = rd_u32(e + 72), flags = rd_u32(e + 76);

		const uint32_t ci = t / 2;
		const bool is_w = (t % 2) == 0;
		char want[16];
		std::snprintf(want, sizeof(want), "c%02u.%c", (unsigned)ci, is_w ? 'w' : 'b');
		if (std::strcmp(name, want) != 0)
			return fail(std::string("unexpected tensor '") + name + "', wanted '" + want + "'");
		if ((size_t)off < data_off || (size_t)off + (size_t)n * 4 > file.size())
			return fail(std::string("tensor out of range: ") + name);

		const ExpectedConv &x = arch[ci];
		Conv &c = convs[ci];
		std::vector<float> v(n);
		if (n)
			std::memcpy(v.data(), file.data() + off, (size_t)n * 4); /* little-endian host */
		if (is_w) {
			const bool ok = ndim == 4 && dims[0] == (uint32_t)x.out_ch && dims[1] == (uint32_t)x.in_ch &&
					dims[2] == (uint32_t)x.k && dims[3] == (uint32_t)x.k &&
					n == dims[0] * dims[1] * dims[2] * dims[3];
			const bool relu = (flags & 1u) != 0;
			const int stride = (int)((flags >> 8) & 0xFFu), pad = (int)((flags >> 16) & 0xFFu);
			const bool dw = ((flags >> 24) & 0xFFu) != 0;
			if (!ok || relu != x.relu || stride != x.stride || pad != x.pad || dw != x.depthwise)
				return fail(std::string("tensor does not match the YuNet architecture: ") + name);
			c.out_ch = x.out_ch;
			c.in_ch = x.in_ch;
			c.k = x.k;
			c.stride = x.stride;
			c.pad = x.pad;
			c.relu = x.relu;
			/* The 1-channel 3x3 heads (group 1, in = out = 1) are the
			 * same thing as a depthwise conv */
			c.depthwise = x.depthwise || (x.k == 3 && x.in_ch == 1 && x.out_ch == 1);
			c.w = std::move(v);
		} else {
			if (ndim != 1 || dims[0] != (uint32_t)x.out_ch || n != dims[0])
				return fail(std::string("bias does not match the YuNet architecture: ") + name);
			c.b = std::move(v);
		}
	}
	for (const Conv &c : convs)
		for (const auto *vec : {&c.w, &c.b})
			for (float v : *vec)
				if (!std::isfinite(v))
					return fail("yunet.bin holds non-finite weights");
	m_convs = std::move(convs);
	m_loaded = true;
	return true;
}

/* ------------------------------------------------------------ preprocess */

void FaceDetector::preprocess(const ptzcolor::ImageView &img, std::vector<float> &blob, int &pad_w, int &pad_h)
{
	if (!img.valid()) {
		pad_w = pad_h = 0;
		blob.clear();
		return;
	}
	pad_w = pad32(img.width);
	pad_h = pad32(img.height);
	blob.assign((size_t)3 * (size_t)pad_w * (size_t)pad_h, 0.0f);
	int ob, og, orr;
	bgr_offsets(img.format, ob, og, orr);
	const size_t plane = (size_t)pad_w * (size_t)pad_h;
	for (int y = 0; y < img.height; y++) {
		const uint8_t *row = img.data + (size_t)y * (size_t)img.stride;
		float *pb = blob.data() + (size_t)y * (size_t)pad_w;
		float *pg = pb + plane;
		float *pr = pg + plane;
		for (int x = 0; x < img.width; x++) {
			const uint8_t *px = row + (size_t)x * 4;
			pb[x] = (float)px[ob];
			pg[x] = (float)px[og];
			pr[x] = (float)px[orr];
		}
	}
}

/* ------------------------------------------------------------ network */

bool FaceDetector::runNetwork(const std::vector<float> &blob, int pad_w, int pad_h, RawOutputs &out) const
{
	if (!m_loaded || m_convs.size() != kConvCount)
		return false;
	if (pad_w <= 0 || pad_h <= 0 || pad_w % 32 || pad_h % 32 ||
	    blob.size() != (size_t)3 * (size_t)pad_w * (size_t)pad_h)
		return false;

	std::vector<Layer> L(m_convs.size());
	for (size_t i = 0; i < m_convs.size(); i++) {
		const Conv &c = m_convs[i];
		L[i] = Layer{c.w.data(), c.b.data(), c.out_ch, c.in_ch, c.k, c.stride, c.pad, c.depthwise, c.relu};
	}
	auto block = [&](const Map &in, size_t first) {
		return run_conv(run_conv(in, L[first]), L[first + 1]);
	};

	Map x(3, pad_h, pad_w);
	x.d = blob;

	/* Backbone */
	Map t = run_conv(x, L[0]); /* 16 x /2 */
	t = block(t, 1);           /* c01,c02 */
	t = maxpool2(t);           /* /4 */
	t = block(t, 3);           /* c03,c04 */
	t = block(t, 5);           /* 32 */
	t = block(t, 7);           /* 32 */
	t = block(t, 9);           /* 64 */
	t = maxpool2(t);           /* /8 */
	t = block(t, 11);          /* c11,c12 */
	Map p3 = block(t, 13);     /* c13,c14: P3 */
	t = maxpool2(p3);          /* /16 */
	t = block(t, 15);          /* c15,c16 */
	Map p4 = block(t, 17);     /* c17,c18: P4 */
	t = maxpool2(p4);          /* /32 */
	t = block(t, 19);          /* c19,c20 */
	Map p5 = block(t, 21);     /* c21,c22: P5 */

	/* Neck */
	Map n5 = block(p5, 23); /* stride 32 */
	add_upsampled(p4, n5);
	Map n4 = block(p4, 25); /* stride 16 */
	add_upsampled(p3, n4);
	Map n3 = block(p3, 27); /* stride 8 */

	/* Heads: cls c29+2l, bbox c35+2l, obj c41+2l, kps c47+2l */
	const Map *feat[3] = {&n3, &n4, &n5};
	out.pad_w = pad_w;
	out.pad_h = pad_h;
	for (int l = 0; l < 3; l++) {
		const Map &fm = *feat[l];
		const size_t li = (size_t)l;
		out.tensors[li] = to_cells(block(fm, 29 + 2 * li), true);      /* cls */
		out.tensors[6 + li] = to_cells(block(fm, 35 + 2 * li), false); /* bbox */
		out.tensors[3 + li] = to_cells(block(fm, 41 + 2 * li), true);  /* obj */
		out.tensors[9 + li] = to_cells(block(fm, 47 + 2 * li), false); /* kps */
	}
	return true;
}

/* ------------------------------------------------------------ decode */

std::vector<Face> FaceDetector::decode(const RawOutputs &raw, int width, int height, float min_score,
				       float nms_threshold, int top_k)
{
	std::vector<Face> cands;
	if (width <= 0 || height <= 0 || raw.pad_w <= 0 || raw.pad_h <= 0)
		return cands;
	const double fw = width, fh = height;
	for (int l = 0; l < 3; l++) {
		const int s = kStrides[l];
		const int cols = raw.pad_w / s, rows = raw.pad_h / s;
		const size_t cells = (size_t)cols * (size_t)rows;
		const size_t li = (size_t)l;
		const std::vector<float> &cls = raw.tensors[li], &obj = raw.tensors[3 + li];
		const std::vector<float> &bb = raw.tensors[6 + li], &kp = raw.tensors[9 + li];
		if (cls.size() < cells || obj.size() < cells || bb.size() < cells * 4 || kp.size() < cells * 10)
			return {};
		for (int r = 0; r < rows; r++)
			for (int c = 0; c < cols; c++) {
				const size_t i = (size_t)r * (size_t)cols + (size_t)c;
				const double sc = std::sqrt(std::clamp((double)cls[i], 0.0, 1.0) *
							    std::clamp((double)obj[i], 0.0, 1.0));
				if (sc < (double)min_score)
					continue;
				const double cx = (c + (double)bb[i * 4]) * s;
				const double cy = (r + (double)bb[i * 4 + 1]) * s;
				const double w = std::exp((double)bb[i * 4 + 2]) * s;
				const double h = std::exp((double)bb[i * 4 + 3]) * s;
				Face f; /* pixels until NMS is done */
				f.x = (float)(cx - w / 2);
				f.y = (float)(cy - h / 2);
				f.w = (float)w;
				f.h = (float)h;
				f.score = (float)sc;
				for (size_t n = 0; n < 5; n++) {
					f.landmarks[n].x = (float)(((double)kp[i * 10 + 2 * n] + c) * s);
					f.landmarks[n].y = (float)(((double)kp[i * 10 + 2 * n + 1] + r) * s);
				}
				cands.push_back(f);
			}
	}
	std::stable_sort(cands.begin(), cands.end(), [](const Face &a, const Face &b) { return a.score > b.score; });
	if (top_k >= 0 && cands.size() > (size_t)top_k)
		cands.resize((size_t)top_k);

	std::vector<Face> kept;
	for (const Face &f : cands) {
		bool keep = true;
		for (const Face &k : kept)
			if (iou(f, k) > nms_threshold) {
				keep = false;
				break;
			}
		if (keep)
			kept.push_back(f);
	}
	/* pixels of the unpadded network input -> fractions */
	for (Face &f : kept) {
		f.x = (float)((double)f.x / fw);
		f.y = (float)((double)f.y / fh);
		f.w = (float)((double)f.w / fw);
		f.h = (float)((double)f.h / fh);
		for (Landmark &lm : f.landmarks) {
			lm.x = (float)((double)lm.x / fw);
			lm.y = (float)((double)lm.y / fh);
		}
	}
	return kept;
}

/* ------------------------------------------------------------ detect */

std::vector<Face> FaceDetector::detect(const ptzcolor::ImageView &img, float min_score, int input_width) const
{
	if (!m_loaded || !img.valid())
		return {};
	if (input_width <= 0)
		input_width = kDefaultInputWidth;
	input_width = std::min(input_width, 4096);

	int dw = img.width, dh = img.height, pw = 0, ph = 0;
	if (input_width < img.width) {
		dw = input_width;
		dh = std::max(1, (int)std::lround((double)img.height * (double)dw / (double)img.width));
	}
	if (dh > 4096) /* absurdly tall picture: refuse rather than allocate */
		return {};
	std::vector<float> blob;
	if (dw == img.width) {
		preprocess(img, blob, pw, ph);
	} else {
		pw = pad32(dw);
		ph = pad32(dh);
		resample_to_blob(img, dw, dh, blob, pw, ph);
	}
	RawOutputs raw;
	if (!runNetwork(blob, pw, ph, raw))
		return {};
	return decode(raw, dw, dh, min_score);
}

} // namespace ptzframe
