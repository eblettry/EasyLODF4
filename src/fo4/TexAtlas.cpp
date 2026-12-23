#include "TexAtlas.h"
#include "util/Parallel.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <optional>

namespace lodlite::fo4 {

namespace {

constexpr uint32_t kMinTile = 32;

uint32_t gutterOf(uint32_t side) { return std::max(2u, side / 32); }

// The size of a DDS from its header (no decoding).
std::optional<std::array<uint32_t, 2>> ddsSize(std::span<const uint8_t> b)
{
	if (b.size() < 128 || std::memcmp(b.data(), "DDS ", 4) != 0)
		return std::nullopt;
	uint32_t h, w;
	std::memcpy(&h, b.data() + 12, 4);
	std::memcpy(&w, b.data() + 16, 4);
	if (!w || !h)
		return std::nullopt;
	return std::array<uint32_t, 2>{w, h};
}

// Bilinear sample, wrapping (the texture repeats).
std::array<float, 4> sampleWrap(const Image& t, float u, float v)
{
	const float x = u * t.w - 0.5f, y = v * t.h - 0.5f;
	const int x0 = static_cast<int>(std::floor(x)), y0 = static_cast<int>(std::floor(y));
	const float fx = x - x0, fy = y - y0;
	auto at = [&](int ix, int iy) {
		ix = ((ix % t.w) + t.w) % t.w;
		iy = ((iy % t.h) + t.h) % t.h;
		return &t.rgba[(size_t(iy) * t.w + ix) * 4];
	};
	const uint8_t *a = at(x0, y0), *b = at(x0 + 1, y0), *c = at(x0, y0 + 1), *d = at(x0 + 1, y0 + 1);
	std::array<float, 4> r;
	for (int k = 0; k < 4; ++k)
		r[k] = (a[k] * (1 - fx) + b[k] * fx) * (1 - fy) + (c[k] * (1 - fx) + d[k] * fx) * fy;
	return r;
}

}  // namespace

std::optional<Image> readDiffuse(const vfs::AssetSource& assets, const std::string& diffuse, const std::string& palette, float paletteScale,
	int maxSize)
{
	auto bytes = assets.read(diffuse);
	auto img = bytes ? decodeDds(*bytes, maxSize) : std::nullopt;
	if (!img || !img->w || !img->h || palette.empty())
		return img;
	auto pb = assets.read(palette);
	auto pal = pb ? decodeDds(*pb, 512) : std::nullopt;
	if (!pal || !pal->w || !pal->h)
		return img;
	// one palette row, sampled at the material's scale (clamped, as the game does)
	const int row = std::clamp(static_cast<int>(std::clamp(paletteScale, 0.0f, 1.0f) * pal->h), 0, pal->h - 1);
	std::array<std::array<uint8_t, 3>, 256> lut;
	for (int g = 0; g < 256; ++g) {
		const int x = std::clamp(static_cast<int>((g + 0.5f) / 256.0f * pal->w), 0, pal->w - 1);
		const uint8_t* c = &pal->rgba[(size_t(row) * pal->w + x) * 4];
		lut[g] = {c[0], c[1], c[2]};
	}
	for (size_t i = 0; i < img->rgba.size(); i += 4) {
		const auto& c = lut[img->rgba[i + 1]];
		img->rgba[i] = c[0], img->rgba[i + 1] = c[1], img->rgba[i + 2] = c[2];
	}
	return img;
}

namespace {

// Morton (Z-order) cell index -> x, y: slots of falling power-of-two sizes laid in this order pack
// without gaps, and a page that is half used is its top half.
std::array<uint32_t, 2> demorton(uint64_t i)
{
	uint32_t x = 0, y = 0;
	for (int bit = 0; bit < 32; ++bit) {
		x |= static_cast<uint32_t>((i >> (2 * bit)) & 1) << bit;
		y |= static_cast<uint32_t>((i >> (2 * bit + 1)) & 1) << bit;
	}
	return {x, y};
}

struct Placement {
	const TexKey* key;
	uint32_t side, x, y, page;
};

}

std::optional<std::array<float, 2>> uvShiftIntoRepeat(const std::vector<std::array<float, 2>>& uvs)
{
	if (uvs.empty())
		return std::nullopt;
	float lo[2] = {uvs[0][0], uvs[0][1]}, hi[2] = {lo[0], lo[1]};
	for (const auto& uv : uvs)
		for (int k = 0; k < 2; ++k) {
			if (!std::isfinite(uv[k]))
				return std::nullopt;
			lo[k] = std::min(lo[k], uv[k]);
			hi[k] = std::max(hi[k], uv[k]);
		}
	constexpr float kSlack = 0.01f;
	std::array<float, 2> shift{};
	for (int k = 0; k < 2; ++k) {
		if (hi[k] - lo[k] > 1 + kSlack)
			return std::nullopt;
		shift[k] = std::floor(lo[k] + kSlack);
		if (hi[k] - shift[k] > 1 + kSlack)
			return std::nullopt;
	}
	return shift;
}

TexAtlas::TexAtlas(const vfs::AssetSource& assets, uint32_t maxTile, std::string folder, unsigned threads, uint32_t pageSize)
	: assets_(assets), maxTile_(std::bit_floor(std::clamp(maxTile, kMinTile, pageSize))), pageSize_(pageSize), folder_(std::move(folder)),
	  threads_(threads)
{
}

const TexSlot* TexAtlas::find(const TexKey& key) const
{
	auto it = slots_.find(key);
	return it == slots_.end() ? nullptr : &it->second;
}

std::array<float, 2> TexAtlas::map(const TexSlot& s, std::array<float, 2> uv)
{
	const float u = std::clamp(uv[0], 0.0f, 1.0f), v = std::clamp(uv[1], 0.0f, 1.0f);
	return {s.rect[0] + (s.rect[2] - s.rect[0]) * u, s.rect[1] + (s.rect[3] - s.rect[1]) * v};
}

std::string TexAtlas::diffusePath(uint32_t page) const { return folder_ + "easylodf4_objects" + std::to_string(page) + ".dds"; }
std::string TexAtlas::normalPath(uint32_t page) const { return folder_ + "easylodf4_objects" + std::to_string(page) + "_n.dds"; }
std::string TexAtlas::specularPath(uint32_t page) const { return folder_ + "easylodf4_objects" + std::to_string(page) + "_s.dds"; }

void TexAtlas::build(const std::set<TexKey>& keys, std::map<std::string, std::vector<uint8_t>>& out, const AtlasLayout* previous)
{
	// What each key's files are now: a slot of the last build is kept only for the same files.
	auto stampOf = [&](const TexKey& k) {
		uint64_t h = 1469598103934665603ull;
		for (const std::string* p : {&k.diffuse, &k.normal, &k.specular, &k.palette})
			h = (h ^ (p->empty() ? 0 : assets_.stamp(*p))) * 1099511628211ull;
		return h;
	};
	layout_ = {};
	layout_.tile = maxTile_;
	uint32_t base = 0;  // pages kept from the previous layout
	std::vector<TexKey> list;
	if (previous && previous->tile == maxTile_ && previous->pages) {
		std::vector<std::pair<const TexKey*, uint64_t>> stamps;
		size_t kept = 0;
		for (const TexKey& k : keys) {
			const uint64_t st = stampOf(k);
			auto it = previous->slots.find(k);
			kept += it != previous->slots.end() && it->second.second == st;
			stamps.push_back({&k, st});
		}
		if (kept && kept * 2 >= previous->slots.size()) {
			base = previous->pages;
			for (const auto& [k, st] : stamps) {
				auto it = previous->slots.find(*k);
				if (it != previous->slots.end() && it->second.second == st) {
					slots_[*k] = it->second.first;
					layout_.slots[*k] = it->second;
				} else
					list.push_back(*k);
			}
		}
	}
	if (!base)
		list.assign(keys.begin(), keys.end());
	stats_.keptPages = base;
	// Slot sizes: the source's (largest side, as a power of two) up to maxTile.
	std::vector<uint32_t> side(list.size(), 0);
	parallelFor(list.size(), threads_, [&](size_t i) {
		auto bytes = assets_.read(list[i].diffuse);
		const auto size = bytes ? ddsSize(*bytes) : std::nullopt;
		if (size)
			side[i] = std::clamp(std::bit_floor(std::max((*size)[0], (*size)[1])), kMinTile, maxTile_);
	});

	// Packing: alpha-tested textures and the others on separate pages; within each, largest first,
	// in Z-order, a new page when one is full.
	std::vector<Placement> placed;
	uint32_t pages = 0;  // new pages (numbered from base)
	std::vector<bool> pageAlpha;
	std::vector<uint64_t> pageUsed;
	for (bool alpha : {false, true}) {
		std::vector<size_t> order;
		for (size_t i = 0; i < list.size(); ++i)
			if (side[i] && list[i].alpha == alpha)
				order.push_back(i);
			else if (!side[i] && list[i].alpha == alpha) {
				++stats_.unreadable;
				stats_.unreadablePaths.push_back(list[i].diffuse);
			}
		std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return side[a] > side[b]; });
		uint64_t used = 0;
		bool open = false;
		const uint64_t area = uint64_t(pageSize_) * pageSize_;
		for (size_t i : order) {
			const uint64_t a = uint64_t(side[i]) * side[i];
			if (!open || used + a > area) {
				if (open)
					pageUsed.push_back(used);
				pageAlpha.push_back(alpha);
				++pages;
				used = 0;
				open = true;
			}
			const auto xy = demorton(used / a);
			placed.push_back({&list[i], side[i], xy[0] * side[i], xy[1] * side[i], base + pages - 1});
			used += a;
		}
		if (open)
			pageUsed.push_back(used);
	}

	// Each page shrinks to the part it uses (Z-order fills the top half, then the top-left quarter...).
	std::vector<std::array<uint32_t, 2>> dims(pages, {pageSize_, pageSize_});
	for (uint32_t p = 0; p < pages; ++p) {
		auto& d = dims[p];
		for (bool h = true; d[0] > kMinTile && d[1] > kMinTile && pageUsed[p] <= uint64_t(d[0]) * d[1] / 2; h = !h)
			(h ? d[1] : d[0]) /= 2;
	}
	for (const auto& pl : placed) {
		const uint32_t g = gutterOf(pl.side);
		const auto& d = dims[pl.page - base];
		TexSlot s;
		s.page = pl.page;
		s.rect = {float(pl.x + g) / d[0], float(pl.y + g) / d[1], float(pl.x + pl.side - g) / d[0], float(pl.y + pl.side - g) / d[1]};
		slots_[*pl.key] = s;
		layout_.slots[*pl.key] = {s, stampOf(*pl.key)};
	}

	// Painting, one page at a time (three maps of up to 64 MB each), slots in parallel.
	for (uint32_t p = base; p < base + pages; ++p) {
		const auto d = dims[p - base];
		Image maps[3];
		const uint8_t fill[3][4] = {{128, 128, 128, 255}, {128, 128, 255, 255}, {0, 0, 0, 255}};
		for (int m = 0; m < 3; ++m) {
			maps[m].w = static_cast<int>(d[0]);
			maps[m].h = static_cast<int>(d[1]);
			maps[m].rgba.resize(size_t(d[0]) * d[1] * 4);
			for (size_t i = 0; i < size_t(d[0]) * d[1]; ++i)
				std::memcpy(&maps[m].rgba[i * 4], fill[m], 4);
		}
		std::vector<const Placement*> here;
		for (const auto& pl : placed)
			if (pl.page == p)
				here.push_back(&pl);
		parallelFor(here.size(), threads_, [&](size_t i) {
			const Placement& pl = *here[i];
			const uint32_t g = gutterOf(pl.side), inner = pl.side - 2 * g;
			const std::string paths[3] = {pl.key->diffuse, pl.key->normal, pl.key->specular};
			for (int m = 0; m < 3; ++m) {
				if (paths[m].empty())
					continue;
				std::optional<Image> img;
				if (m == 0)
					img = readDiffuse(assets_, paths[m], pl.key->palette, pl.key->paletteScale, static_cast<int>(std::bit_ceil(inner)));
				else if (auto bytes = assets_.read(paths[m]))
					img = decodeDds(*bytes, static_cast<int>(std::bit_ceil(inner)));
				if (!img || !img->w || !img->h)
					continue;
				for (uint32_t y = 0; y < pl.side; ++y)
					for (uint32_t x = 0; x < pl.side; ++x) {
						// gutter pixels sample past the edges, which wrap: the opposite edge
						const float u = (float(x) - g + 0.5f) / inner, v = (float(y) - g + 0.5f) / inner;
						auto c = sampleWrap(*img, u, v);
						uint8_t* o = &maps[m].rgba[(size_t(pl.y + y) * d[0] + pl.x + x) * 4];
						if (m == 1) {
							// normals: z rebuilt from x and y (two-channel BC5 sources have none)
							const float nx = c[0] / 127.5f - 1, ny = c[1] / 127.5f - 1;
							c[2] = (std::sqrt(std::max(0.0f, 1 - nx * nx - ny * ny)) + 1) * 127.5f;
							c[3] = 255;
						}
						if (m == 0 && !pl.key->alpha)
							c[3] = 255;
						for (int k = 0; k < 4; ++k)
							o[k] = static_cast<uint8_t>(std::clamp(c[k] + 0.5f, 0.0f, 255.0f));
					}
			}
		});
		const auto put = [&](const std::string& path, std::vector<uint8_t> bytes) {
			stats_.bytes += bytes.size();
			out[path] = std::move(bytes);
		};
		put(diffusePath(p), writeDdsBc3(maps[0], pageAlpha[p - base] ? 128.0f : 0.0f, threads_));
		put(normalPath(p), writeDdsBc3(maps[1], 0, threads_));
		put(specularPath(p), writeDdsBc3(maps[2], 0, threads_));
	}
	stats_.textures = slots_.size();
	stats_.pages = base + pages;
	layout_.pages = base + pages;
}

}
