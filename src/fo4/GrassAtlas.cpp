#include "GrassAtlas.h"
#include "util/Parallel.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>

#define BCDEC_STATIC
#define BCDEC_IMPLEMENTATION
#include "../../third_party/bcdec/bcdec.h"

namespace lodlite::fo4 {

namespace {

uint32_t rd32(std::span<const uint8_t> b, size_t at)
{
	uint32_t v;
	std::memcpy(&v, b.data() + at, 4);
	return v;
}

constexpr uint32_t fourcc(const char (&s)[5]) { return uint32_t(s[0]) | uint32_t(s[1]) << 8 | uint32_t(s[2]) << 16 | uint32_t(s[3]) << 24; }

// Deterministic random numbers from a seed (xorshift).
struct Rng {
	uint32_t s;
	explicit Rng(uint32_t seed) : s(seed * 2654435761u + 0x9E3779B9u) { if (!s) s = 1; }
	uint32_t next()
	{
		s ^= s << 13;
		s ^= s >> 17;
		s ^= s << 5;
		return s;
	}
	float unit() { return (next() >> 8) * (1.0f / 16777216.0f); }  // [0, 1)
};

std::array<uint8_t, 4> sample(const Image& t, float u, float v)
{
	u -= std::floor(u);
	v -= std::floor(v);
	const int x = std::min(t.w - 1, static_cast<int>(u * t.w)), y = std::min(t.h - 1, static_cast<int>(v * t.h));
	const uint8_t* p = &t.rgba[(static_cast<size_t>(y) * t.w + x) * 4];
	return {p[0], p[1], p[2], p[3]};
}

}

std::optional<Image> decodeDds(std::span<const uint8_t> b, int maxSize)
{
	if (b.size() < 128 || rd32(b, 0) != fourcc("DDS "))
		return std::nullopt;
	uint32_t h = rd32(b, 12), w = rd32(b, 16);
	const uint32_t mips = std::max(1u, rd32(b, 28)), pfFlags = rd32(b, 80), cc = rd32(b, 84), bits = rd32(b, 88);
	if (!w || !h || w > 16384 || h > 16384)
		return std::nullopt;
	size_t at = 128;
	enum class F { None, BC1, BC2, BC3, BC4, BC5, BC7, RGBA, BGRA, BGRX } f = F::None;
	if (pfFlags & 4) {  // fourcc
		if (cc == fourcc("DX10")) {
			if (b.size() < 148)
				return std::nullopt;
			at = 148;
			switch (rd32(b, 128)) {
			case 70: case 71: case 72: f = F::BC1; break;
			case 73: case 74: case 75: f = F::BC2; break;
			case 76: case 77: case 78: f = F::BC3; break;
			case 79: case 80: f = F::BC4; break;
			case 82: case 83: f = F::BC5; break;
			case 97: case 98: case 99: f = F::BC7; break;
			case 27: case 28: case 29: f = F::RGBA; break;
			case 87: case 90: case 91: f = F::BGRA; break;
			case 88: case 92: case 93: f = F::BGRX; break;
			default: return std::nullopt;
			}
		} else if (cc == fourcc("DXT1"))
			f = F::BC1;
		else if (cc == fourcc("DXT2") || cc == fourcc("DXT3"))
			f = F::BC2;
		else if (cc == fourcc("DXT4") || cc == fourcc("DXT5"))
			f = F::BC3;
		else if (cc == fourcc("ATI1") || cc == fourcc("BC4U"))
			f = F::BC4;
		else if (cc == fourcc("ATI2") || cc == fourcc("BC5U"))
			f = F::BC5;
		else
			return std::nullopt;
	} else if ((pfFlags & 0x40) && bits == 32) {
		const uint32_t rmask = rd32(b, 92);
		f = rmask == 0x000000FF ? F::RGBA : (pfFlags & 1) ? F::BGRA : F::BGRX;
	} else
		return std::nullopt;

	// Skip to the mip asked for.
	const size_t block = (f == F::BC1 || f == F::BC4) ? 8 : 16;
	const bool compressed = !(f == F::RGBA || f == F::BGRA || f == F::BGRX);
	for (uint32_t m = 1; m < mips && maxSize > 0 && std::max(w, h) > static_cast<uint32_t>(maxSize); ++m) {
		at += compressed ? size_t((w + 3) / 4) * ((h + 3) / 4) * block : size_t(w) * h * 4;
		w = std::max(1u, w / 2);
		h = std::max(1u, h / 2);
	}
	if (at >= b.size())
		return std::nullopt;

	Image img;
	img.w = static_cast<int>(w);
	img.h = static_cast<int>(h);
	img.rgba.assign(size_t(w) * h * 4, 255);
	if (f == F::RGBA || f == F::BGRA || f == F::BGRX) {
		if (b.size() < at + size_t(w) * h * 4)
			return std::nullopt;
		for (size_t i = 0; i < size_t(w) * h; ++i) {
			const uint8_t* s = b.data() + at + i * 4;
			uint8_t* d = &img.rgba[i * 4];
			if (f == F::RGBA)
				std::memcpy(d, s, 4);
			else {
				d[0] = s[2], d[1] = s[1], d[2] = s[0], d[3] = f == F::BGRA ? s[3] : 255;
			}
		}
		return img;
	}
	const uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4;
	if (b.size() < at + size_t(bw) * bh * block)
		return std::nullopt;
	uint8_t px[4 * 4 * 4];
	for (uint32_t by = 0; by < bh; ++by)
		for (uint32_t bx = 0; bx < bw; ++bx) {
			const uint8_t* src = b.data() + at + (size_t(by) * bw + bx) * block;
			switch (f) {
			case F::BC1: bcdec_bc1(src, px, 16); break;
			case F::BC2: bcdec_bc2(src, px, 16); break;
			case F::BC3: bcdec_bc3(src, px, 16); break;
			case F::BC7: bcdec_bc7(src, px, 16); break;
			case F::BC4: {
				uint8_t r[16];
				bcdec_bc4(src, r, 4);
				for (int i = 0; i < 16; ++i)
					px[i * 4] = px[i * 4 + 1] = px[i * 4 + 2] = r[i], px[i * 4 + 3] = 255;
				break;
			}
			case F::BC5: {
				uint8_t rg[32];
				bcdec_bc5(src, rg, 8);
				for (int i = 0; i < 16; ++i)
					px[i * 4] = rg[i * 2], px[i * 4 + 1] = rg[i * 2 + 1], px[i * 4 + 2] = 255, px[i * 4 + 3] = 255;
				break;
			}
			default: return std::nullopt;
			}
			for (int y = 0; y < 4; ++y)
				for (int x = 0; x < 4; ++x) {
					const uint32_t ix = bx * 4 + x, iy = by * 4 + y;
					if (ix < w && iy < h)
						std::memcpy(&img.rgba[(size_t(iy) * w + ix) * 4], &px[(y * 4 + x) * 4], 4);
				}
		}
	return img;
}

std::optional<GrassCard> renderGrassCard(const std::vector<TuftShape>& model, float heightRange, int density, uint32_t seed, const GrassCardStyle& st)
{
	// The tuft's footprint and height, from its vertices above the ground.
	float minX = std::numeric_limits<float>::max(), maxX = -minX, minY = minX, maxY = -minX, top = 0;
	for (const auto& s : model)
		for (const auto& p : s.mesh->positions) {
			minX = std::min(minX, p[0]), maxX = std::max(maxX, p[0]);
			minY = std::min(minY, p[1]), maxY = std::max(maxY, p[1]);
			top = std::max(top, p[2]);
		}
	if (top <= 1 || maxX < minX)
		return std::nullopt;
	const float tuftWidth = std::max({maxX - minX, maxY - minY, 8.0f});

	// Tufts spread over the patch: as many as cover its area once (more for dense grass), times
	// the fullness asked for.
	const float fill = std::clamp(std::sqrt(std::max(density, 1) / 20.0f), 0.5f, 1.6f);
	const float depthSpan = st.topView ? st.patchWidth : st.patchDepth;
	const float cover = st.patchWidth * depthSpan / (tuftWidth * tuftWidth);
	const int tufts = std::clamp(static_cast<int>(std::lround(cover * fill * st.fullness)), 2, st.topView ? 600 : 160);
	struct Tuft {
		float x, y, cosA, sinA, scale;
	};
	Rng rng(seed);
	std::vector<Tuft> placed;
	const float half = st.patchWidth * 0.5f, usable = std::max(st.patchWidth - tuftWidth * 0.6f, 1.0f);
	float cardTop = 0;
	for (int i = 0; i < tufts; ++i) {
		const float a = rng.unit() * 6.2831853f;
		const float scale = (1.0f + (rng.unit() * 2 - 1) * std::clamp(heightRange, 0.0f, 0.8f));
		// stratified across the width, so the patch reads as a continuous strip
		const float x = st.topView ? (rng.unit() - 0.5f) * st.patchWidth : -usable * 0.5f + usable * (i + rng.unit()) / tufts;
		placed.push_back({x, (rng.unit() - 0.5f) * depthSpan, std::cos(a), std::sin(a), scale});
		cardTop = std::max(cardTop, top * scale * st.heightScale);
	}

	const int W = st.width * st.supersample, H = st.height * st.supersample;
	std::vector<float> depth(size_t(W) * H, std::numeric_limits<float>::max());
	std::vector<std::array<uint8_t, 3>> color(size_t(W) * H);
	auto toPx = [&](float x, float y, float z) {
		return st.topView ? std::array<float, 2>{(x + half) / st.patchWidth * W, (half - y) / st.patchWidth * H}
						  : std::array<float, 2>{(x + half) / st.patchWidth * W, (cardTop - z) / cardTop * H};
	};

	for (const Tuft& t : placed)
		for (const auto& s : model) {
			const nif::Mesh& m = *s.mesh;
			if (m.uvs.size() != m.positions.size())
				continue;
			// vertices: rotated about z, scaled, moved; seen from -y (x right, z up, y depth)
			std::vector<std::array<float, 3>> v(m.positions.size());  // px, py, depth
			std::vector<float> shade(m.positions.size());
			for (size_t i = 0; i < m.positions.size(); ++i) {
				const auto& p = m.positions[i];
				const float x = t.x + t.scale * (p[0] * t.cosA - p[1] * t.sinA), y = t.y + t.scale * (p[0] * t.sinA + p[1] * t.cosA),
							z = t.scale * p[2] * st.heightScale;
				const auto q = toPx(x, y, z);
				v[i] = {q[0], q[1], st.topView ? -z : y};  // nearer: higher (from above), or in front
				// darker towards the ground, as the grass shades itself
				// (from above, only a little: the game shades the carpet again)
				shade[i] = st.topView ? 0.9f + 0.1f * std::clamp(z / cardTop, 0.0f, 1.0f) : 0.62f + 0.38f * std::clamp(z / cardTop, 0.0f, 1.0f);
			}
			for (const auto& tri : m.triangles) {
				const auto &a = v[tri[0]], &b = v[tri[1]], &c = v[tri[2]];
				const float area = (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]);
				if (std::abs(area) < 1e-6f)
					continue;
				const int x0 = std::max(0, static_cast<int>(std::floor(std::min({a[0], b[0], c[0]})))),
						  x1 = std::min(W - 1, static_cast<int>(std::ceil(std::max({a[0], b[0], c[0]})))),
						  y0 = std::max(0, static_cast<int>(std::floor(std::min({a[1], b[1], c[1]})))),
						  y1 = std::min(H - 1, static_cast<int>(std::ceil(std::max({a[1], b[1], c[1]}))));
				const auto &ua = m.uvs[tri[0]], &ub = m.uvs[tri[1]], &uc = m.uvs[tri[2]];
				for (int py = y0; py <= y1; ++py)
					for (int px = x0; px <= x1; ++px) {
						const float cx = px + 0.5f, cy = py + 0.5f;
						const float w0 = ((b[0] - cx) * (c[1] - cy) - (b[1] - cy) * (c[0] - cx)) / area;
						const float w1 = ((c[0] - cx) * (a[1] - cy) - (c[1] - cy) * (a[0] - cx)) / area;
						const float w2 = 1 - w0 - w1;
						if (w0 < 0 || w1 < 0 || w2 < 0)
							continue;
						const float d = w0 * a[2] + w1 * b[2] + w2 * c[2];
						const size_t at = size_t(py) * W + px;
						if (d >= depth[at])
							continue;
						const auto tex = sample(*s.texture, w0 * ua[0] + w1 * ub[0] + w2 * uc[0], w0 * ua[1] + w1 * ub[1] + w2 * uc[1]);
						if (s.alphaTest && tex[3] < s.threshold)
							continue;
						const float k = w0 * shade[tri[0]] + w1 * shade[tri[1]] + w2 * shade[tri[2]];
						depth[at] = d;
						color[at] = {static_cast<uint8_t>(tex[0] * k), static_cast<uint8_t>(tex[1] * k), static_cast<uint8_t>(tex[2] * k)};
					}
			}
		}

	// Down to the card size: colour averaged over the covered samples, alpha the coverage (doubled,
	// so thin blades that cover a quarter of a pixel or more survive the game's alpha test).
	GrassCard card;
	card.width = st.patchWidth;
	card.height = st.topView ? st.patchWidth : cardTop;
	card.tufts = tufts;
	card.image.w = st.width;
	card.image.h = st.height;
	card.image.rgba.assign(size_t(st.width) * st.height * 4, 0);
	const int ss = st.supersample;
	double sum[3]{};
	size_t covered = 0;
	for (int y = 0; y < st.height; ++y)
		for (int x = 0; x < st.width; ++x) {
			int n = 0;
			float c[3]{};
			for (int sy = 0; sy < ss; ++sy)
				for (int sx = 0; sx < ss; ++sx) {
					const size_t at = size_t(y * ss + sy) * W + (x * ss + sx);
					if (depth[at] == std::numeric_limits<float>::max())
						continue;
					++n;
					for (int k = 0; k < 3; ++k)
						c[k] += color[at][k];
				}
			uint8_t* d = &card.image.rgba[(size_t(y) * st.width + x) * 4];
			if (!n)
				continue;
			for (int k = 0; k < 3; ++k) {
				d[k] = static_cast<uint8_t>(c[k] / n + 0.5f);
				sum[k] += d[k];
			}
			d[3] = static_cast<uint8_t>(std::min(255, (st.topView ? 3 : 2) * 255 * n / (ss * ss)));
			++covered;
		}
	if (covered < 8)
		return std::nullopt;
	if (st.topView) {
		// A carpet patch: solid out to most of its radius (the ground under the grass, in the grass's
		// own colour, a little shaded), then ragged where blades reach further, and clear beyond.
		std::vector<std::array<uint8_t, 3>> blades;  // the grass's own pixels, to fill the ground with
		for (size_t i = 0; i < size_t(st.width) * st.height; ++i)
			if (card.image.rgba[i * 4 + 3] >= 128)
				blades.push_back({card.image.rgba[i * 4], card.image.rgba[i * 4 + 1], card.image.rgba[i * 4 + 2]});
		Rng fillRng(seed ^ 0x9e3779b9u);
		for (int y = 0; y < st.height; ++y)
			for (int x = 0; x < st.width; ++x) {
				uint8_t* d = &card.image.rgba[(size_t(y) * st.width + x) * 4];
				const float dx = (x + 0.5f) / st.width * 2 - 1, dy = (y + 0.5f) / st.height * 2 - 1, r = std::sqrt(dx * dx + dy * dy);
				if (r >= 1) {
					d[3] = 0;
				} else if (d[3] < 128 && r < 0.8f) {
					const auto& b = blades.empty() ? std::array<uint8_t, 3>{static_cast<uint8_t>(sum[0] / covered), static_cast<uint8_t>(sum[1] / covered),
														   static_cast<uint8_t>(sum[2] / covered)}
												   : blades[std::min(blades.size() - 1, static_cast<size_t>(fillRng.unit() * blades.size()))];
					for (int k = 0; k < 3; ++k)
						d[k] = static_cast<uint8_t>(b[k] * 0.92f);
					d[3] = 255;
				}
			}
		return card;
	}
	// Uncovered pixels take the patch's average colour, so mips and filtering do not darken the edges.
	for (size_t i = 0; i < size_t(st.width) * st.height; ++i)
		if (card.image.rgba[i * 4 + 3] == 0)
			for (int k = 0; k < 3; ++k)
				card.image.rgba[i * 4 + k] = static_cast<uint8_t>(sum[k] / covered);
	return card;
}

GrassAtlas packGrassAtlas(const std::vector<const Image*>& cards)
{
	GrassAtlas a;
	if (cards.empty())
		return a;
	const int cw = cards[0]->w, ch = cards[0]->h;
	const int cols = std::max(1, 2048 / cw);
	const int rows = static_cast<int>((cards.size() + cols - 1) / cols);
	int h = 4;
	while (h < rows * ch)
		h *= 2;
	a.image.w = cols * cw;
	a.image.h = h;
	a.image.rgba.assign(size_t(a.image.w) * a.image.h * 4, 0);
	for (size_t i = 0; i < cards.size(); ++i) {
		const int x0 = static_cast<int>(i % cols) * cw, y0 = static_cast<int>(i / cols) * ch;
		for (int y = 0; y < ch; ++y)
			std::memcpy(&a.image.rgba[(size_t(y0 + y) * a.image.w + x0) * 4], &cards[i]->rgba[size_t(y) * cw * 4], size_t(cw) * 4);
		a.uv.push_back({(x0 + 0.5f) / a.image.w, (y0 + 0.5f) / a.image.h, (x0 + cw - 0.5f) / a.image.w, (y0 + ch - 0.5f) / a.image.h});
	}
	return a;
}

namespace {

uint16_t to565(const float c[3])
{
	auto q = [](float v, int bits) { return static_cast<uint16_t>(std::clamp(std::lround(v / 255.0f * ((1 << bits) - 1)), 0L, (1L << bits) - 1)); };
	return static_cast<uint16_t>(q(c[0], 5) << 11 | q(c[1], 6) << 5 | q(c[2], 5));
}

void from565(uint16_t v, float c[3])
{
	c[0] = ((v >> 11) & 31) * 255.0f / 31, c[1] = ((v >> 5) & 63) * 255.0f / 63, c[2] = (v & 31) * 255.0f / 31;
}

// One 4x4 block to BC3: alpha in 8-step mode between its extremes; colour on the line between the
// extremes of its principal channel range.
void encodeBlock(const uint8_t px[16][4], uint8_t out[16])
{
	uint8_t amin = 255, amax = 0;
	for (int i = 0; i < 16; ++i)
		amin = std::min(amin, px[i][3]), amax = std::max(amax, px[i][3]);
	out[0] = amax, out[1] = amin;
	uint64_t abits = 0;
	for (int i = 0; i < 16; ++i) {
		int idx = 0;
		if (amax > amin) {
			const int step = static_cast<int>(std::lround((px[i][3] - amin) * 7.0f / (amax - amin)));  // 0 = amin .. 7 = amax
			idx = step == 7 ? 0 : step == 0 ? 1 : 8 - step;  // a0 = max, a1 = min, a2..a7 from max to min
		}
		abits |= uint64_t(idx) << (3 * i);
	}
	for (int k = 0; k < 6; ++k)
		out[2 + k] = static_cast<uint8_t>(abits >> (8 * k));

	float lo[3] = {255, 255, 255}, hi[3] = {0, 0, 0};
	for (int i = 0; i < 16; ++i)
		for (int k = 0; k < 3; ++k)
			lo[k] = std::min(lo[k], float(px[i][k])), hi[k] = std::max(hi[k], float(px[i][k]));
	uint16_t c0 = to565(hi), c1 = to565(lo);
	if (c0 < c1)
		std::swap(c0, c1);
	float p[4][3];
	from565(c0, p[0]);
	from565(c1, p[1]);
	for (int k = 0; k < 3; ++k)
		p[2][k] = (2 * p[0][k] + p[1][k]) / 3, p[3][k] = (p[0][k] + 2 * p[1][k]) / 3;
	uint32_t cbits = 0;
	for (int i = 0; i < 16; ++i) {
		int best = 0;
		float bestD = std::numeric_limits<float>::max();
		for (int j = 0; j < (c0 == c1 ? 1 : 4); ++j) {
			float d = 0;
			for (int k = 0; k < 3; ++k)
				d += (px[i][k] - p[j][k]) * (px[i][k] - p[j][k]);
			if (d < bestD)
				bestD = d, best = j;
		}
		cbits |= uint32_t(best) << (2 * i);
	}
	std::memcpy(out + 8, &c0, 2);
	std::memcpy(out + 10, &c1, 2);
	std::memcpy(out + 12, &cbits, 4);
}

Image halve(const Image& s)
{
	Image d;
	d.w = std::max(1, s.w / 2);
	d.h = std::max(1, s.h / 2);
	d.rgba.resize(size_t(d.w) * d.h * 4);
	for (int y = 0; y < d.h; ++y)
		for (int x = 0; x < d.w; ++x) {
			int c[4]{};
			for (int sy = 0; sy < 2; ++sy)
				for (int sx = 0; sx < 2; ++sx) {
					const int ix = std::min(s.w - 1, x * 2 + sx), iy = std::min(s.h - 1, y * 2 + sy);
					for (int k = 0; k < 4; ++k)
						c[k] += s.rgba[(size_t(iy) * s.w + ix) * 4 + k];
				}
			for (int k = 0; k < 4; ++k)
				d.rgba[(size_t(y) * d.w + x) * 4 + k] = static_cast<uint8_t>((c[k] + 2) / 4);
		}
	return d;
}

double coverage(const Image& img, float ref, float scale)
{
	size_t n = 0;
	for (size_t i = 0; i < size_t(img.w) * img.h; ++i)
		n += img.rgba[i * 4 + 3] * scale >= ref;
	return double(n) / (size_t(img.w) * img.h);
}

void appendBc3(const Image& img, std::vector<uint8_t>& out, unsigned threads)
{
	const int bw = (img.w + 3) / 4, bh = (img.h + 3) / 4;
	const size_t start = out.size();
	out.resize(start + size_t(bw) * bh * 16);
	parallelFor(size_t(bh), bh >= 64 ? threads : 1, [&](size_t by) {
		uint8_t px[16][4];
		for (int bx = 0; bx < bw; ++bx) {
			for (int i = 0; i < 16; ++i) {
				const int x = std::min(img.w - 1, bx * 4 + i % 4), y = std::min(img.h - 1, static_cast<int>(by) * 4 + i / 4);
				std::memcpy(px[i], &img.rgba[(size_t(y) * img.w + x) * 4], 4);
			}
			encodeBlock(px, &out[start + (by * bw + bx) * 16]);
		}
	});
}

}

std::vector<uint8_t> writeDdsBc3(const Image& top, float coverageRef, unsigned threads)
{
	std::vector<Image> mips{top};
	while (mips.back().w > 1 || mips.back().h > 1)
		mips.push_back(halve(mips.back()));
	if (coverageRef > 0) {
		const double want = coverage(top, coverageRef, 1);
		for (size_t m = 1; m < mips.size(); ++m) {
			float lo = 0.25f, hi = 8.0f;
			for (int it = 0; it < 20; ++it) {
				const float mid = (lo + hi) / 2;
				(coverage(mips[m], coverageRef, mid) < want ? lo : hi) = mid;
			}
			for (size_t i = 0; i < size_t(mips[m].w) * mips[m].h; ++i)
				mips[m].rgba[i * 4 + 3] = static_cast<uint8_t>(std::min(255.0f, mips[m].rgba[i * 4 + 3] * hi));
		}
	}
	std::vector<uint8_t> out(128, 0);
	auto put = [&](size_t at, uint32_t v) { std::memcpy(out.data() + at, &v, 4); };
	put(0, fourcc("DDS "));
	put(4, 124);
	put(8, 0x1 | 0x2 | 0x4 | 0x1000 | 0x20000 | 0x80000);  // caps, height, width, pixelformat, mipmapcount, linearsize
	put(12, static_cast<uint32_t>(top.h));
	put(16, static_cast<uint32_t>(top.w));
	put(20, static_cast<uint32_t>(((top.w + 3) / 4) * ((top.h + 3) / 4) * 16));
	put(28, static_cast<uint32_t>(mips.size()));
	put(76, 32);
	put(80, 4);  // fourcc
	put(84, fourcc("DXT5"));
	put(108, 0x1000 | 0x8 | 0x400000);  // texture, complex, mipmap
	for (const auto& m : mips)
		appendBc3(m, out, threads);
	return out;
}

std::vector<uint8_t> flatNormalDds()
{
	Image n;
	n.w = n.h = 16;
	n.rgba.resize(16 * 16 * 4);
	for (size_t i = 0; i < 16 * 16; ++i)
		n.rgba[i * 4] = 128, n.rgba[i * 4 + 1] = 128, n.rgba[i * 4 + 2] = 255, n.rgba[i * 4 + 3] = 255;
	return writeDdsBc3(n);
}

}
