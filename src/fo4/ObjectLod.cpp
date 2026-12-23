#include "ObjectLod.h"

#include "AutoLod.h"
#include "BuildCache.h"
#include "GrassAtlas.h"
#include "TexAtlas.h"
#include "esp/Format.h"
#include "material/Material.h"
#include "Nif.h"
#include "util/Parallel.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <array>
#include <cmath>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace lodlite::fo4 {

namespace {

constexpr float kCell = 4096.0f;
constexpr int kLevels[] = {4, 8, 16, 32};
// The game's object LOD tiles: SLSF1 0x80400001 (specular, ..., ZBuffer test), SLSF2 0x5
// (ZBuffer write, LOD objects); two-sided materials add SLSF2 0x10 (xLODGen's tree shapes do).
constexpr uint32_t kFlags1 = 0x80400001;
constexpr uint32_t kFlags2 = 0x5;
constexpr uint32_t kTwoSided = 0x10;
// A carpet patch is this much wider than the spacing, so neighbours overlap with ragged edges.
constexpr float kCarpetOverlap = 2.0f;
// ... and lies this far above the exact ground, so the coarser terrain LOD does not cover it.
constexpr float kCarpetLift = 12.0f;

using Mat3 = std::array<std::array<float, 3>, 3>;

Mat3 axis(int a, float t)
{
	const float c = std::cos(t), s = std::sin(t);
	if (a == 0)
		return {{{1, 0, 0}, {0, c, -s}, {0, s, c}}};
	if (a == 1)
		return {{{c, 0, s}, {0, 1, 0}, {-s, 0, c}}};
	return {{{c, -s, 0}, {s, c, 0}, {0, 0, 1}}};
}

Mat3 mul(const Mat3& a, const Mat3& b)
{
	Mat3 r{};
	for (int i = 0; i < 3; ++i)
		for (int j = 0; j < 3; ++j)
			for (int k = 0; k < 3; ++k)
				r[i][j] += a[i][k] * b[k][j];
	return r;
}

// The game's reference rotation (lodlite's default convention, the one the Fallout 4 tiles match):
// Rx(-x) Ry(-y) Rz(-z) applied to model space.
Mat3 refRotation(const std::array<float, 3>& r) { return mul(mul(axis(0, -r[0]), axis(1, -r[1])), axis(2, -r[2])); }

std::array<float, 3> apply(const Mat3& m, const std::array<float, 3>& v)
{
	return {m[0][0] * v[0] + m[0][1] * v[1] + m[0][2] * v[2], m[1][0] * v[0] + m[1][1] * v[1] + m[1][2] * v[2],
		m[2][0] * v[0] + m[2][1] * v[1] + m[2][2] * v[2]};
}

std::string lower(std::string s)
{
	for (auto& c : s)
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return s;
}

// Statics that get a generated LOD model when they have none: lodlite's rule (statics, not
// markers), less what a simplified copy draws badly or the game never shows at a distance:
// foliage (cut-out leaves; tree LOD mods cover trees), water and its effects, roads and
// sidewalks (the terrain LOD texture has them), clouds, fog, occluders, models made to have none.
bool generatable(const world::BaseObject& base)
{
	if (!lod::autoLodCandidate(base))
		return false;
	std::string p = vfs::normalizePath(base.model);
	if (p.starts_with("meshes\\"))
		p.erase(0, 7);
	for (const char* x : {"landscape\\trees\\", "landscape\\plants\\", "landscape\\grass\\", "landscape\\water\\", "landscape\\roads\\",
			 "landscape\\sidewalks\\", "landscape\\gsdrainageflow\\", "effects\\", "water\\", "sky\\", "lod\\"})
		if (p.starts_with(x))
			return false;
	const std::string e = lower(base.editorId);
	for (const char* x : {"cloud", "occluder", "fog", "nolod", "glow"})
		if (e.find(x) != std::string::npos || p.find(x) != std::string::npos)
			return false;
	return base.bounds != std::array<int16_t, 6>{};
}

bool autoLodCandidate(const world::BaseObject& base)
{
	return base.kind == world::BaseKind::Static && generatable(base);
}

// What a LOD shape draws with: the textures and alpha settings the game uses for it.
struct Look {
	std::string diffuse, normal, specular;
	std::string palette;  // grayscale-to-palette: the palette texture (diffuse green -> colour)
	float paletteScale = 0;
	bool alphaTest = false, twoSided = false;
	uint8_t threshold = 128;
	float backlightPower = 0;  // leaves lit from behind (tree LOD materials)
	bool blended = false, decal = false;  // only to leave such surfaces out of generated models
	std::array<float, 2> uvScale{1, 1}, uvOffset{0, 0};  // the material's, applied to the UVs when loaded
	auto tie() const { return std::tie(diffuse, normal, specular, palette, paletteScale, alphaTest, twoSided, threshold, backlightPower); }
	TexKey key() const { return {diffuse, normal, specular, alphaTest, palette, paletteScale}; }
	bool operator<(const Look& o) const { return tie() < o.tie(); }
};

struct Part {
	Look look;
	nif::Mesh mesh;
	std::optional<std::array<float, 2>> atlasShift;  // UVs within one repeat: the shift into [0, 1] (can go in the atlas)
};

// The material swaps one placed object is drawn with (its base's, its collection's, its own),
// merged: material file (lower case, relative to Data\Materials) -> its replacement and palette row.
struct Swap {
	std::unordered_map<std::string, std::pair<std::string, float>> materials;
	float colorIndex = -1;  // the base's MODC: palette row of its palette materials
	// It recolours the full model's materials but none of the LOD materials (under lod\): the
	// object's own LOD models would keep its default colours.
	bool missesLod = false;
};

std::string swapKey(std::string_view stored)
{
	std::string p = vfs::normalizePath(std::string(stored));
	if (const size_t at = ("\\" + p).find("\\materials\\"); at != std::string::npos)
		p = p.substr(at + 10);
	while (p.starts_with('\\'))
		p.erase(0, 1);
	return p;
}

// The files a model is being made from (on this thread), for the build cache.
thread_local std::vector<std::string>* tDeps = nullptr;
void dependsOn(const std::string& path)
{
	if (tDeps)
		tDeps->push_back(path);
}

uint64_t swapDigest(const Swap& s)
{
	std::vector<std::pair<std::string, std::pair<std::string, float>>> m(s.materials.begin(), s.materials.end());
	std::sort(m.begin(), m.end());
	Hasher h;
	for (const auto& [from, to] : m) {
		h.str(from);
		h.str(to.first);
		h.add(to.second);
	}
	h.add(s.colorIndex);
	return h.h;
}

// Parsed LOD models, shared between threads.
class Models {
public:
	Models(const vfs::AssetSource& assets, ObjectLodStats& stats, std::mutex& statsMutex, const lod::AutoLodConfig& autoLod,
		const std::vector<Swap>& swaps, BuildCache* cache)
		: assets_(assets), stats_(stats), statsMutex_(statsMutex), autoLod_(autoLod), swaps_(swaps), cache_(cache)
	{
		for (const Swap& s : swaps_)
			swapDigests_.push_back(swapDigest(s));
	}

	// What a tile needs to know of a model (with a swap) without loading it: from this build, or
	// the last one when none of its files changed, or else loaded now.
	const ModelSummary& summary(const std::string& lodPath, uint32_t swap)
	{
		if (swap >= swaps_.size())
			swap = 0;
		const std::string key = cacheKey(lodPath) + std::format("|{:016x}", swap ? swapDigests_[swap] : 0);
		{
			std::lock_guard lock(mutex_);
			if (auto it = summaries_.find(key); it != summaries_.end())
				return *it->second;
		}
		std::optional<ModelSummary> s = cache_ ? cache_->summary(key, assets_) : std::nullopt;
		if (!s) {
			s.emplace();
			const auto* parts = get(lodPath, swap);
			s->missing = !parts;
			s->empty = parts && parts->empty();
			Hasher h;
			if (parts)
				for (const Part& p : *parts) {
					const Look& l = p.look;
					h.str(l.diffuse), h.str(l.normal), h.str(l.specular), h.str(l.palette);
					h.add(l.paletteScale), h.add(l.alphaTest), h.add(l.twoSided), h.add(l.threshold), h.add(l.backlightPower);
					h.add(p.atlasShift.has_value());
					if (p.atlasShift)
						h.add(*p.atlasShift);
					for (const auto* v : {&p.mesh.positions, &p.mesh.normals})
						h.bytes(v->data(), v->size() * sizeof((*v)[0]));
					h.bytes(p.mesh.uvs.data(), p.mesh.uvs.size() * sizeof(p.mesh.uvs[0]));
					h.bytes(p.mesh.triangles.data(), p.mesh.triangles.size() * sizeof(p.mesh.triangles[0]));
					s->textures.push_back({l.key(), p.atlasShift.has_value()});
				}
			s->digest = h.h;
			std::vector<std::string> deps;
			{
				std::lock_guard lock(mutex_);
				const std::string plain = cacheKey(lodPath);
				if (auto it = deps_.find(plain); it != deps_.end())
					deps = it->second;
				if (swap)
					if (auto it = deps_.find(plain + std::format("|{}", swap)); it != deps_.end())
						deps.insert(deps.end(), it->second.begin(), it->second.end());
			}
			std::sort(deps.begin(), deps.end());
			deps.erase(std::unique(deps.begin(), deps.end()), deps.end());
			for (auto& d : deps)
				s->deps.push_back({d, assets_.stamp(d)});
			if (cache_)
				cache_->putSummary(key, *s);
		}
		std::lock_guard lock(mutex_);
		auto [it, added] = summaries_.try_emplace(key);
		if (added)
			it->second = std::make_unique<ModelSummary>(std::move(*s));
		return *it->second;
	}

	// The model with a material swap (index into the swaps; 0: none). nullptr: missing or unreadable.
	const std::vector<Part>* get(const std::string& lodPath, uint32_t swap)
	{
		if (!swap || swap >= swaps_.size())
			return get(lodPath);
		const auto* plain = get(lodPath);
		if (!plain)
			return nullptr;
		const std::string key = cacheKey(lodPath) + "|" + std::to_string(swap);
		{
			std::lock_guard lock(mutex_);
			if (auto it = parts_.find(key); it != parts_.end())
				return it->second.get();
		}
		std::vector<Part> parts;
		std::vector<std::string> deps;
		tDeps = &deps;
		for (const Part& orig : *plain) {
			Part p;
			p.look = look(orig.mesh.material, &swaps_[swap]);
			if (p.look.diffuse.empty())
				continue;
			if (p.look.diffuse != orig.look.diffuse)
				dependsOn(p.look.diffuse);
			if (p.look.diffuse != orig.look.diffuse && !assets_.stamp(p.look.diffuse)) {
				std::lock_guard lock(statsMutex_);
				++stats_.missingTextures[p.look.diffuse];
				continue;
			}
			p.mesh = orig.mesh;
			if (p.look.uvScale != orig.look.uvScale || p.look.uvOffset != orig.look.uvOffset)
				for (auto& uv : p.mesh.uvs) {
					const float u = orig.look.uvScale[0] ? (uv[0] - orig.look.uvOffset[0]) / orig.look.uvScale[0] : uv[0];
					const float v = orig.look.uvScale[1] ? (uv[1] - orig.look.uvOffset[1]) / orig.look.uvScale[1] : uv[1];
					uv = {u * p.look.uvScale[0] + p.look.uvOffset[0], v * p.look.uvScale[1] + p.look.uvOffset[1]};
				}
			p.atlasShift = uvShiftIntoRepeat(p.mesh.uvs);
			parts.push_back(std::move(p));
		}
		tDeps = nullptr;
		std::lock_guard lock(mutex_);
		auto [it, added] = parts_.try_emplace(key);
		if (added) {
			it->second = std::make_unique<std::vector<Part>>(std::move(parts));
			deps_[key] = std::move(deps);
		}
		return it->second.get();
	}

	// nullptr: missing or unreadable.
	const std::vector<Part>* get(const std::string& lodPath)
	{
		const std::string key = cacheKey(lodPath);
		{
			std::lock_guard lock(mutex_);
			if (auto it = parts_.find(key); it != parts_.end())
				return it->second.get();
		}
		std::vector<std::string> deps;
		tDeps = &deps;
		auto parts = load(key);
		tDeps = nullptr;
		std::lock_guard lock(mutex_);
		auto [it, added] = parts_.try_emplace(key);
		if (added) {  // another thread may have built the same model meanwhile: count it once
			deps_[key] = std::move(deps);
			if (parts)
				it->second = std::make_unique<std::vector<Part>>(std::move(*parts));
			if (key.starts_with("meshes\\lodlite\\auto\\") && it->second) {
				std::lock_guard statsLock(statsMutex_);
				++(it->second->empty() ? stats_.generatedEmpty : stats_.generatedModels);
				if (it->second->empty())
					stats_.emptyModels.insert(lod::parseAutoLodPath(key)->second);
			}
		}
		return it->second.get();
	}

private:
	// MNAM paths are relative to meshes\; generated ones (lod::autoLodPath) start with it.
	static std::string cacheKey(const std::string& lodPath)
	{
		std::string key = vfs::normalizePath(lodPath);
		if (!key.starts_with("meshes\\lodlite\\auto\\"))
			key = vfs::normalizePath("meshes\\" + lodPath);
		return key;
	}

	std::optional<std::vector<Part>> load(const std::string& path)
	{
		const auto generated = lod::parseAutoLodPath(path);
		dependsOn(generated ? generated->second : path);
		auto bytes = assets_.read(generated ? generated->second : path);
		if (!bytes)
			return std::nullopt;
		auto meshes = nif::readMeshes(*bytes);
		if (!meshes)
			return std::nullopt;
		if (generated) {
			// A LOD model made from the full model: its opaque surfaces (the material file decides:
			// no blending, decals; cut-outs as below), simplified to the level's error and budget.
			// Cut-outs draw as the game's LOD cut-out shapes.
			std::vector<nif::Mesh> cutouts;
			std::erase_if(*meshes, [&](nif::Mesh& m) {
				if (m.material.shader != nif::Material::Shader::Lighting)
					return true;
				const Look l = look(m.material);
				if (l.diffuse.empty() || l.blended || l.decal)
					return true;
				if (l.alphaTest) {
					// Not foliage (grass tufts on cliffs, ivy, branches): simplified, it turns to sheets.
					const std::string what = l.diffuse + "|" + lower(m.material.materialFile);
					bool foliage = false;
					for (const char* x : {"grass", "plant", "foliage", "leaf", "leaves", "ivy", "moss", "vine", "tree", "branch", "bush", "shrub", "fern", "weed"})
						foliage = foliage || what.find(x) != std::string::npos;
					if (!foliage)
						cutouts.push_back(std::move(m));
					return true;
				}
				return false;
			});
			// Cut-outs are kept: rusted hull plates and corrugated walls with holes (the FMS
			// Northern Star, the Warwick shell buildings), truss bridges and grated towers are cut-outs.
			for (auto& m : cutouts)
				meshes->push_back(std::move(m));
			*meshes = lod::simplifyModel(*meshes, generated->first, autoLod_);
		}
		std::vector<Part> parts;
		for (auto& m : *meshes) {
			if (m.material.shader != nif::Material::Shader::Lighting || m.positions.empty() || m.normals.size() != m.positions.size() ||
				m.uvs.size() != m.positions.size())
				continue;
			Part p;
			p.look = look(m.material);
			if (p.look.diffuse.empty())
				continue;
			// A shape naming a texture nobody installed would draw as the engine's missing-texture
			// placeholder: leave it out (and say so).
			dependsOn(p.look.diffuse);
			if (!assets_.stamp(p.look.diffuse)) {
				std::lock_guard lock(statsMutex_);
				++stats_.missingTextures[p.look.diffuse];
				continue;
			}
			p.mesh = std::move(m);
			if (p.look.uvScale != std::array<float, 2>{1, 1} || p.look.uvOffset != std::array<float, 2>{0, 0})
				for (auto& uv : p.mesh.uvs)
					uv = {uv[0] * p.look.uvScale[0] + p.look.uvOffset[0], uv[1] * p.look.uvScale[1] + p.look.uvOffset[1]};
			p.atlasShift = uvShiftIntoRepeat(p.mesh.uvs);
			parts.push_back(std::move(p));
		}
		return parts;
	}

	Look look(const nif::Material& m, const Swap* swap = nullptr)
	{
		Look l;
		l.diffuse = vfs::normalizePath(m.textures[0]);
		l.normal = vfs::normalizePath(m.textures[1]);
		l.specular = vfs::normalizePath(m.textures[7]);
		l.alphaTest = m.hasAlpha && (m.alphaFlags & 0x200);
		l.threshold = m.alphaThreshold;
		l.twoSided = m.flags2 & 0x10;
		l.blended = m.hasAlpha && (m.alphaFlags & 1) && !l.alphaTest;
		l.decal = m.flags1 & (0x04000000 | 0x08000000);  // SLSF1 decal, dynamic decal
		l.uvScale = m.uvScale;
		l.uvOffset = m.uvOffset;
		if (m.materialFile.empty())
			return l;
		// The game draws what the material file says.
		// Stored relative to Data\Materials, or as a path that runs through it (some of the game's own
		// LOD models keep the absolute build path: c:\projects\fallout4\build\pc\data\materials\...).
		std::string stored = vfs::normalizePath(m.materialFile);
		if (const size_t at = ("\\" + stored).find("\\materials\\"); at != std::string::npos)
			stored = stored.substr(at);
		std::string file = stored.starts_with("materials\\") ? stored : "materials\\" + stored;
		float swapColor = -1;
		if (swap) {
			if (auto it = swap->materials.find(swapKey(file)); it != swap->materials.end()) {
				file = "materials\\" + it->second.first;
				swapColor = it->second.second;
			}
		}
		dependsOn(file);
		std::optional<material::Material> mat;
		{
			std::lock_guard lock(mutex_);
			if (auto it = materials_.find(file); it != materials_.end())
				mat = it->second;
		}
		if (!mat) {
			if (auto bytes = assets_.read(file))
				mat = material::parse(*bytes);
			std::lock_guard lock(mutex_);
			if (mat)
				materials_[file] = *mat;
		}
		if (!mat) {
			std::lock_guard lock(statsMutex_);
			++stats_.missingMaterials[file];
			return l;
		}
		l.diffuse = material::textureDataPath(mat->diffuse);
		if (mat->grayscaleToPalette && !mat->greyscale.empty()) {
			l.palette = material::textureDataPath(mat->greyscale);
			l.paletteScale = mat->grayscaleToPaletteScale;
			if (swapColor >= 0)
				l.paletteScale = swapColor;
			else if (swap && swap->colorIndex >= 0)
				l.paletteScale = swap->colorIndex;
		}
		l.normal = material::textureDataPath(mat->normal);
		l.specular = material::textureDataPath(mat->smoothSpec);
		l.alphaTest = mat->alphaTest;
		l.threshold = mat->alphaTestRef;
		l.twoSided = mat->twoSided;
		l.backlightPower = mat->backLightPower;
		l.blended = mat->alphaBlend;
		l.decal = mat->decal;
		l.uvScale = {mat->uScale, mat->vScale};
		l.uvOffset = {mat->uOffset, mat->vOffset};
		return l;
	}

	const vfs::AssetSource& assets_;
	ObjectLodStats& stats_;
	std::mutex& statsMutex_;
	const lod::AutoLodConfig& autoLod_;
	const std::vector<Swap>& swaps_;
	BuildCache* cache_;
	std::vector<uint64_t> swapDigests_;
	std::mutex mutex_;
	std::unordered_map<std::string, std::unique_ptr<std::vector<Part>>> parts_;
	std::unordered_map<std::string, std::vector<std::string>> deps_;  // model (|swap) -> files read for it
	std::unordered_map<std::string, std::unique_ptr<ModelSummary>> summaries_;
	std::unordered_map<std::string, material::Material> materials_;
};

// One placed LOD-bearing static: a reference, or a part of a static collection a reference places.
struct Instance {
	std::array<float, 3> pos;
	Mat3 rot;
	float scale;
	const world::BaseObject* base;
	const std::array<std::string, 4>* lod;  // the base's LOD models, or generated ones (empty: none at that level)
	bool built = false;                     // built by the player in a settlement
	uint32_t swap = 0;                      // its material swaps (index into the swaps; 0: none)
};

struct Placed {
	const Instance* instance;
	const std::string* model;  // LOD model path (MNAM, relative to meshes\)
	uint8_t segment;
};

// One grass billboard: where it stands, which way it faces, and which kind of grass it shows.
struct GrassSpot {
	std::array<float, 3> pos;  // on the ground
	float yaw, scale;
	std::array<float, 2> drop;  // per card (along yaw, across it): how far below pos its lower end's ground lies
	uint32_t grass;  // GRAS
	std::array<int, 2> cell;
};

uint32_t hash3(int x, int y, uint32_t salt)
{
	uint32_t h = static_cast<uint32_t>(x) * 73856093u ^ static_cast<uint32_t>(y) * 19349663u ^ salt * 83492791u;
	h ^= h >> 16;
	h *= 0x7FEB352Du;
	h ^= h >> 15;
	h *= 0x846CA68Bu;
	h ^= h >> 16;
	return h;
}
float unit(uint32_t h) { return (h >> 8) * (1.0f / 16777216.0f); }

// Whether the GRAS water rule lets it grow at this ground height (water: the cell's surface).
bool waterAllows(const world::Grass& g, float ground, std::optional<float> water)
{
	const float units = g.unitsFromWater;
	if (!water)
		return g.waterType == 0 || g.waterType == 2 || g.waterType == 4 || g.waterType == 7 || units == 0;
	const float above = ground - *water;
	switch (g.waterType) {
	case 0: return above >= units;                      // above, at least
	case 1: return above >= 0 && above <= units;        // above, at most
	case 2: return -above >= units;                     // below, at least
	case 3: return above <= 0 && -above <= units;       // below, at most
	case 4: return std::abs(above) >= units;            // either, at least
	case 5: return std::abs(above) <= units;            // either, at most
	case 6: return above <= units;                      // at most above
	default: return above >= 0;                         // ignored: not under water
	}
}

// Where the game would grow grass, thinned to one card per spacing x spacing square: the visible
// share of each landscape texture under a spot (layer opacity, top layer first), the kinds of
// grass those textures list that the spot's slope and water allow, one of them picked by weight.
std::vector<GrassSpot> placeGrass(const world::WorldModel& model, const world::Terrain& terrain, const world::TerrainLayers& layers,
	const lod::LodSettings& tree, const GrassLodOptions& o, const std::unordered_set<uint32_t>& excluded)
{
	std::vector<GrassSpot> spots;
	if (!tree.hasLevel(4) || model.grasses.empty())
		return spots;
	const float S = o.spacing;
	const int perCell = std::max(1, static_cast<int>(std::lround(kCell / S)));
	struct Candidate {
		uint32_t grass;
		float weight;
	};
	std::vector<Candidate> cands;
	std::vector<std::pair<uint32_t, float>> weights;
	for (const auto& [key, cl] : layers.cells()) {
		const std::array<int, 2> cell{static_cast<int>(static_cast<int32_t>(key >> 32)), static_cast<int>(static_cast<int32_t>(key & 0xFFFFFFFFu))};
		if (!tree.covers(cell))
			continue;
		for (int j = 0; j < perCell; ++j)
			for (int i = 0; i < perCell; ++i) {
				const int gx = cell[0] * perCell + i, gy = cell[1] * perCell + j;
				const uint32_t h0 = hash3(gx, gy, 1);
				const float lx = (i + 0.15f + 0.7f * unit(h0)) * S, ly = (j + 0.15f + 0.7f * unit(hash3(gx, gy, 2))) * S;
				const float wx = cell[0] * kCell + lx, wy = cell[1] * kCell + ly;
				const auto ground = terrain.height(wx, wy);
				if (!ground)
					continue;
				// texture shares at the spot (bilinear in the quadrant's 17 x 17 opacity grid)
				const int q = (lx >= kCell / 2) + 2 * (ly >= kCell / 2);
				const auto& quad = cl.quadrants[q];
				const float qx = std::fmod(lx, kCell / 2) / 128.0f, qy = std::fmod(ly, kCell / 2) / 128.0f;
				const int x0 = std::min(15, static_cast<int>(qx)), y0 = std::min(15, static_cast<int>(qy));
				const float fx = qx - x0, fy = qy - y0;
				weights.clear();
				float rest = 1;
				for (auto it = quad.alpha.rbegin(); it != quad.alpha.rend() && rest > 0.001f; ++it) {
					auto op = [&](int x, int y) { return it->opacity[static_cast<size_t>(y) * 17 + x] / 255.0f; };
					const float a = (op(x0, y0) * (1 - fx) + op(x0 + 1, y0) * fx) * (1 - fy) + (op(x0, y0 + 1) * (1 - fx) + op(x0 + 1, y0 + 1) * fx) * fy;
					if (a > 0)
						weights.push_back({it->texture, a * rest});
					rest *= 1 - a;
				}
				if (rest > 0.001f)
					weights.push_back({quad.base, rest});
				// slope from the heights around, water from the cell
				const float hx = terrain.height(wx + 64, wy).value_or(*ground) - terrain.height(wx - 64, wy).value_or(*ground);
				const float hy = terrain.height(wx, wy + 64).value_or(*ground) - terrain.height(wx, wy - 64).value_or(*ground);
				const float slope = std::atan(std::sqrt(hx * hx + hy * hy) / 128.0f) * 57.29578f;
				const auto water = terrain.water(wx, wy);
				cands.clear();
				float grassy = 0, total = 0;
				for (const auto& [tex, w] : weights) {
					auto lg = model.landGrass.find(tex);
					if (lg == model.landGrass.end())
						continue;
					bool any = false;
					for (uint32_t gid : lg->second) {
						auto g = model.grasses.find(gid);
						if (g == model.grasses.end() || g->second.model.empty() || excluded.contains(gid) || slope < g->second.minSlope ||
							slope > g->second.maxSlope ||
							!waterAllows(g->second, *ground, water))
							continue;
						const float cw = w * std::max<float>(g->second.density, 1);
						cands.push_back({gid, cw});
						total += cw;
						any = true;
					}
					grassy += any ? w : 0;
				}
				// where grass textures blend out, fewer cards
				if (cands.empty() || grassy < o.minWeight || unit(hash3(gx, gy, 3)) >= std::min(1.0f, grassy * 1.5f))
					continue;
				float pick = unit(hash3(gx, gy, 4)) * total;
				uint32_t chosen = cands.back().grass;
				for (const auto& c : cands)
					if ((pick -= c.weight) < 0) {
						chosen = c.grass;
						break;
					}
				// sparse grass gets fewer cards
				if (unit(hash3(gx, gy, 5)) >= std::clamp(model.grasses.at(chosen).density / 10.0f, 0.5f, 1.0f))
					continue;
				const float yaw = unit(hash3(gx, gy, 6)) * 3.14159265f;
				// each card on the lowest ground under its ends, so neither end floats on a slope
				std::array<float, 2> drop{};
				for (int c = 0; c < 2; ++c) {
					const float a = yaw + c * 1.5707963f;
					for (float side : {-0.5f, 0.5f})
						drop[c] = std::max(drop[c], *ground - terrain.height(wx + std::cos(a) * S * side, wy + std::sin(a) * S * side).value_or(*ground));
				}
				spots.push_back({{wx, wy, *ground - 6}, yaw, 0.85f + 0.3f * unit(hash3(gx, gy, 7)), drop, chosen, cell});
			}
	}
	return spots;
}

struct TileKey {
	int level, x, y;
	auto operator<=>(const TileKey&) const = default;
};

int levelIndex(int level) { return level == 4 ? 0 : level == 8 ? 1 : level == 16 ? 2 : 3; }

}

std::map<std::string, std::vector<uint8_t>> buildObjectLod(const world::WorldModel& model, uint32_t worldId, const std::string& worldEditorId,
	const lod::LodSettings& tree, const vfs::AssetSource& assets, const ObjectLodOptions& options, ObjectLodStats& stats)
{
	std::map<std::string, std::vector<uint8_t>> out;
	auto wit = model.worlds.find(worldId);
	if (wit == model.worlds.end())
		return out;
	const world::Worldspace& world = wit->second;

	// Every placement of a LOD model, by tile; refs in a stable order (FormID) so output is repeatable.
	std::vector<std::pair<uint32_t, const world::Placement*>> refs;
	refs.reserve(world.refs.size());
	for (auto& [id, ref] : world.refs)
		refs.push_back({id, &ref});
	std::sort(refs.begin(), refs.end(), [](auto& a, auto& b) { return a.first < b.first; });
	// References to statics with LOD models, and the LOD-bearing parts of static collections
	// (expanded the way the game's generator does: each part placed by the reference's transform).
	// Generated LOD models for large statics no mod gives one: per base, the levels its placement is
	// big enough for (the editor's bounds x scale), named so Models builds them from the full model.
	const lod::AutoLodConfig& autoLod = options.autoLod;
	std::map<std::pair<const world::BaseObject*, unsigned>, std::array<std::string, 4>> generatedSets;
	auto sizeOf = [](const world::BaseObject& base, float scale) {
		const float dx = static_cast<float>(base.bounds[3] - base.bounds[0]), dy = static_cast<float>(base.bounds[4] - base.bounds[1]),
					dz = static_cast<float>(base.bounds[5] - base.bounds[2]);
		return std::sqrt(dx * dx + dy * dy + dz * dz) * scale;
	};
	auto lodModels = [&](const world::BaseObject& base, float scale, const world::Placement& ref, bool swapMissesLod) -> const std::array<std::string, 4>* {
		if (base.hasLodModel() && swapMissesLod && !base.model.empty() && autoLod.enabled) {
			// Recoloured by a material swap that has nothing for its LOD materials: its LOD models
			// made from the full model (which the swap does recolour) at every level it has one.
			auto [it, added] = generatedSets.try_emplace({&base, 0x200u});
			if (added) {
				it->second = base.lod;
				std::string full = vfs::normalizePath(base.model);
				if (!full.starts_with("meshes\\"))
					full = "meshes\\" + full;
				for (int l = 0; l < 4; ++l)
					if (!base.lod[l].empty() && tree.hasLevel(4 << l))
						it->second[l] = lod::autoLodPath(full, l);
			}
			++stats.swapRebuiltPlacements;
			return &it->second;
		}
		if (base.hasLodModel()) {
			// Higher detail: the near levels of large objects made from their full models, which
			// keep far more of their shape and texture than the game's own LOD models there.
			if (!options.upgradeLevels || base.model.empty() || !autoLod.enabled || sizeOf(base, scale) < options.upgradeMinSize)
				return &base.lod;
			auto [it, added] = generatedSets.try_emplace({&base, 0x100u | options.upgradeLevels});
			if (added) {
				it->second = base.lod;
				std::string full = vfs::normalizePath(base.model);
				if (!full.starts_with("meshes\\"))
					full = "meshes\\" + full;
				for (int l = 0; l < std::min(options.upgradeLevels, 4); ++l)
					if (!base.lod[l].empty() && tree.hasLevel(4 << l))
						it->second[l] = lod::autoLodPath(full, l);
			}
			++stats.upgradedPlacements;
			return &it->second;
		}
		// Built in a settlement: walls, floors, roofs... are small pieces that only make a
		// building together, so they have their own (smaller) sizes.
		const bool built = ref.built;
		if (built ? !options.settlements || !generatable(base) : !autoLod.enabled || !autoLodCandidate(base))
			return nullptr;
		// Without a save, only objects that are always there: none a quest can switch on or off
		// (enable parents), which a LOD model would show where the game has nothing; and not Persistent + IsFullLOD,
		// which the game draws in full at any distance already.
		// With a save, what is there in that game (references are filtered before this).
		if ((!options.currentState && !ref.alwaysPresent()) || ref.isFullLod())
			return nullptr;
		const float size = sizeOf(base, scale);
		unsigned mask = 0;
		for (int l = 0; l < 4; ++l)
			if (size >= (built ? options.builtMinSize[l] : autoLod.minSize[l]) && tree.hasLevel(4 << l))
				mask |= 1u << l;
		if (!mask)
			return nullptr;
		auto [it, added] = generatedSets.try_emplace({&base, mask});
		if (added) {
			std::string full = vfs::normalizePath(base.model);
			if (!full.starts_with("meshes\\"))
				full = "meshes\\" + full;
			for (int l = 0; l < 4; ++l)
				if (mask & (1u << l))
					it->second[l] = lod::autoLodPath(full, l);  // under meshes\lodlite\auto\..., kept with its meshes\ prefix below
		}
		++(built ? stats.builtPlacements : stats.generatedPlacements);
		return &it->second;
	};
	// Material swaps (recolours: red pipes, painted smokestacks...), merged per combination in use.
	std::vector<Swap> swaps(1);
	std::map<std::tuple<uint32_t, uint32_t, uint32_t, float>, uint32_t> swapIndex;
	auto swapFor = [&](const world::BaseObject& base, uint32_t collectionSwap, uint32_t refSwap) -> uint32_t {
		if (!base.materialSwap && !collectionSwap && !refSwap && base.colorIndex < 0)
			return 0;
		const auto key = std::make_tuple(base.materialSwap, collectionSwap, refSwap, base.colorIndex);
		if (auto it = swapIndex.find(key); it != swapIndex.end())
			return it->second;
		Swap s;
		s.colorIndex = base.colorIndex;
		for (const uint32_t id : {base.materialSwap, collectionSwap, refSwap})  // later ones win
			if (auto it = model.materialSwaps.find(id); id && it != model.materialSwaps.end())
				for (const auto& sub : it->second.substitutions)
					if (!sub.from.empty() && !sub.to.empty())
						s.materials[swapKey(sub.from)] = {swapKey(sub.to), sub.colorIndex};
		s.missesLod = !s.materials.empty() && std::none_of(s.materials.begin(), s.materials.end(), [](const auto& m) { return m.first.starts_with("lod\\"); });
		const uint32_t idx = s.materials.empty() && s.colorIndex < 0 ? 0 : static_cast<uint32_t>(swaps.size());
		if (idx)
			swaps.push_back(std::move(s));
		swapIndex[key] = idx;
		return idx;
	};
	std::vector<Instance> instances;
	for (auto& [id, ref] : refs) {
		// What the game's own LOD and xLODGen show: every reference not deleted or disabled by its
		// own flag. Enable parents are not followed, so quest-enabled structures such as the Prydwen
		// are drawn (a static LOD tile cannot follow the save's state either way).
		if (options.currentState ? (ref->flags & esp::RecFlag::Deleted) != 0 || ref->startsDisabled
				: options.includeSwitchable ? (ref->flags & (esp::RecFlag::Deleted | esp::RecFlag::InitiallyDisabled)) != 0
											: !ref->alwaysPresent())
			continue;
		const Mat3 rot = refRotation(ref->rot);
		if (auto bit = model.bases.find(ref->base); bit != model.bases.end()) {
			const uint32_t swap = swapFor(bit->second, 0, ref->materialSwap);
			if (const auto* lod = lodModels(bit->second, ref->scale, *ref, swaps[swap].missesLod))
				instances.push_back({ref->pos, rot, ref->scale, &bit->second, lod, ref->built, swap});
			continue;
		}
		auto cit = model.collections.find(ref->base);
		if (cit == model.collections.end())
			continue;
		for (const auto& part : cit->second.parts) {
			auto pit = model.bases.find(part.base);
			if (pit == model.bases.end())
				continue;
			for (const auto& pl : part.placements) {
				const uint32_t swap = swapFor(pit->second, cit->second.materialSwap, ref->materialSwap);
				const auto* lod = lodModels(pit->second, ref->scale * pl.scale, *ref, swaps[swap].missesLod);
				if (!lod)
					continue;
				const auto off = apply(rot, pl.pos);
				instances.push_back({{ref->pos[0] + ref->scale * off[0], ref->pos[1] + ref->scale * off[1], ref->pos[2] + ref->scale * off[2]},
					mul(rot, refRotation(pl.rot)), ref->scale * pl.scale, &pit->second, lod, ref->built, swap});
			}
		}
	}
	for (const Instance& in : instances)
		stats.swappedPlacements += in.swap != 0;
	stats.swapCombinations = swaps.size() - 1;
	std::map<TileKey, std::vector<Placed>> tiles;
	for (const Instance& in : instances) {
		const std::array<int, 2> cell{static_cast<int>(std::floor(in.pos[0] / kCell)), static_cast<int>(std::floor(in.pos[1] / kCell))};
		if (!tree.covers(cell))
			continue;
		bool placed = false;
		for (int level : kLevels) {
			if (!tree.hasLevel(level))
				continue;
			const std::string& lodModel = (*in.lod)[levelIndex(level)];
			if (lodModel.empty())
				continue;
			const auto chunk = tree.chunkOf(cell, level);
			const uint8_t segment = level == 4 ? static_cast<uint8_t>(std::clamp(cell[0] - chunk[0], 0, 3) * 4 + std::clamp(cell[1] - chunk[1], 0, 3)) : 0;
			tiles[{level, chunk[0], chunk[1]}].push_back({&in, &lodModel, segment});
			placed = true;
		}
		stats.refs += placed;
	}

	std::mutex statsMutex, outMutex;
	Models models(assets, stats, statsMutex, autoLod, swaps, options.cache);

	// Grass billboards, in the level-4 tiles: one card image per kind of grass, rendered from its
	// model and texture, packed into the worldspace's grass atlas.
	struct GrassKind {
		std::array<float, 4> uv;
		float width, height;
	};
	std::unordered_map<uint32_t, GrassKind> grassKinds;
	std::vector<GrassSpot> grassSpots;
	std::map<TileKey, std::vector<const GrassSpot*>> grassTiles;
	std::vector<GrassSpot> carpetSpots;
	std::unordered_map<uint32_t, std::array<float, 4>> carpetKinds;  // GRAS -> its carpet uv rect
	std::map<TileKey, std::vector<const GrassSpot*>> carpetTiles;
	const std::string grassFolder = "textures\\terrain\\" + lower(worldEditorId) + "\\objects\\";
	if (options.grass.enabled && options.grass.terrain && options.grass.layers) {
		// Kinds that are rubble, rocks or planks rather than grass: mostly solid (not alpha-tested)
		// models. Left out unless asked for: as cards they read as little walls.
		std::unordered_set<uint32_t> excluded;
		if (!options.grass.debris) {
			std::vector<uint32_t> listed;
			for (const auto& [tex, list] : model.landGrass)
				listed.insert(listed.end(), list.begin(), list.end());
			std::sort(listed.begin(), listed.end());
			listed.erase(std::unique(listed.begin(), listed.end()), listed.end());
			std::vector<char> debris(listed.size(), 0);
			parallelFor(listed.size(), options.threads, [&](size_t k) {
				auto g = model.grasses.find(listed[k]);
				if (g == model.grasses.end() || g->second.model.empty())
					return;
				const auto* parts = models.get(g->second.model);
				if (!parts || parts->empty())
					return;
				size_t cut = 0, all = 0;
				for (const Part& p : *parts) {
					all += p.mesh.triangles.size();
					cut += p.look.alphaTest ? p.mesh.triangles.size() : 0;
				}
				debris[k] = cut * 2 < all;
			});
			for (size_t k = 0; k < listed.size(); ++k)
				if (debris[k]) {
					excluded.insert(listed[k]);
					++stats.grassDebrisKinds;
				}
		}
		grassSpots = placeGrass(model, *options.grass.terrain, *options.grass.layers, tree, options.grass, excluded);
		std::vector<uint32_t> used;
		for (const auto& s : grassSpots)
			used.push_back(s.grass);
		std::sort(used.begin(), used.end());
		used.erase(std::unique(used.begin(), used.end()), used.end());
		// One image per kind of grass, from its model and textures.
		auto renderKinds = [&](const std::vector<uint32_t>& kinds, const GrassCardStyle& style) {
		std::vector<std::optional<GrassCard>> cards(kinds.size());
		parallelFor(kinds.size(), options.threads, [&](size_t k) {
			const world::Grass& g = model.grasses.at(kinds[k]);
			const auto* parts = models.get(g.model);
			if (!parts || parts->empty())
				return;
			std::vector<Image> textures;
			textures.reserve(parts->size());
			std::unordered_map<std::string, size_t> byPath;
			std::vector<TuftShape> tuft;
			for (const Part& p : *parts) {
				auto [it, added] = byPath.try_emplace(p.look.diffuse, textures.size());
				if (added) {
					auto bytes = assets.read(p.look.diffuse);
					auto img = bytes ? decodeDds(*bytes, 512) : std::nullopt;
					if (!img) {
						byPath.erase(it);
						continue;
					}
					textures.push_back(std::move(*img));
				}
				tuft.push_back({&p.mesh, &textures[it->second], p.look.alphaTest, p.look.threshold});
			}
			if (!tuft.empty())
				cards[k] = renderGrassCard(tuft, g.heightRange, g.density, kinds[k], style);
		});
		return cards;
		};
		GrassCardStyle style;
		style.patchWidth = options.grass.spacing;
		style.fullness = options.grass.fullness;
		style.heightScale = options.grass.heightScale;
		const auto cards = renderKinds(used, style);
		std::vector<const Image*> images;
		std::vector<uint32_t> drawn;
		for (size_t k = 0; k < used.size(); ++k)
			if (cards[k]) {
				images.push_back(&cards[k]->image);
				drawn.push_back(used[k]);
			}
		if (!images.empty()) {
			const GrassAtlas atlas = packGrassAtlas(images);
			for (size_t k = 0, d = 0; k < used.size(); ++k)
				if (cards[k]) {
					grassKinds[used[k]] = {atlas.uv[d], cards[k]->width, cards[k]->height};
					++d;
				}
			out[grassFolder + "easylodf4_grass.dds"] = writeDdsBc3(atlas.image, 128);
			out[grassFolder + "easylodf4_grass_n.dds"] = flatNormalDds();
		}
		stats.grassKinds = grassKinds.size();
		for (const auto& s : grassSpots) {
			if (!grassKinds.contains(s.grass)) {
				++stats.grassUnusable[model.grasses.at(s.grass).model];
				continue;
			}
			const auto chunk = tree.chunkOf(s.cell, 4);
			const TileKey key{4, chunk[0], chunk[1]};
			grassTiles[key].push_back(&s);
			tiles.try_emplace(key);
			++stats.grassCards;
		}

		// The carpet: flat patches on the ground where grass grows thickly, seen from above, so dense
		// grass reads as a continuous cover and not as cards with ground between them.
		if (options.grass.carpet && !grassKinds.empty()) {
			GrassLodOptions co = options.grass;
			co.spacing = options.grass.carpetSpacing;
			co.minWeight = std::max(options.grass.minWeight, 0.35f);
			std::unordered_set<uint32_t> noCard = excluded;
			for (const auto& [id, g] : model.grasses)
				if (!grassKinds.contains(id))
					noCard.insert(id);
			carpetSpots = placeGrass(model, *options.grass.terrain, *options.grass.layers, tree, co, noCard);
			std::vector<uint32_t> carpetUsed;
			for (const auto& s : carpetSpots)
				carpetUsed.push_back(s.grass);
			std::sort(carpetUsed.begin(), carpetUsed.end());
			carpetUsed.erase(std::unique(carpetUsed.begin(), carpetUsed.end()), carpetUsed.end());
			GrassCardStyle top;
			top.topView = true;
			top.patchWidth = co.spacing * kCarpetOverlap;
			top.width = top.height = 128;
			top.fullness = options.grass.fullness;
			top.heightScale = options.grass.heightScale;
			const auto tops = renderKinds(carpetUsed, top);
			std::vector<const Image*> images;
			for (const auto& t : tops)
				if (t)
					images.push_back(&t->image);
			if (!images.empty()) {
				const GrassAtlas atlas = packGrassAtlas(images);
				for (size_t k = 0, d = 0; k < carpetUsed.size(); ++k)
					if (tops[k])
						carpetKinds[carpetUsed[k]] = atlas.uv[d++];
				out[grassFolder + "easylodf4_grass_carpet.dds"] = writeDdsBc3(atlas.image, 128);
			}
			for (const auto& s : carpetSpots) {
				if (!carpetKinds.contains(s.grass))
					continue;
				const auto chunk = tree.chunkOf(s.cell, 4);
				const TileKey key{4, chunk[0], chunk[1]};
				carpetTiles[key].push_back(&s);
				tiles.try_emplace(key);
				++stats.grassCarpet;
			}
		}
	}
	std::vector<std::pair<TileKey, std::vector<Placed>*>> work;
	for (auto& [k, v] : tiles)
		work.push_back({k, &v});
	const std::string folder = "meshes\\terrain\\" + lower(worldEditorId) + "\\objects\\";

	// What each model used by a tile is (from the last build when its files did not change).
	std::vector<std::pair<std::string, uint32_t>> usedModels;
	{
		std::set<std::pair<std::string, uint32_t>> used;
		for (const auto& [k, v] : tiles)
			for (const Placed& p : v)
				used.insert({*p.model, p.instance->swap});
		usedModels.assign(used.begin(), used.end());
	}
	parallelFor(usedModels.size(), options.threads, [&](size_t i) { models.summary(usedModels[i].first, usedModels[i].second); });

	// The texture sheet: every texture a part maps once goes in it (not in test builds, which
	// draw their own texture).
	const bool canary = !options.diffuseOverride.empty() || !options.generatedDiffuseOverride.empty() || !options.builtDiffuseOverride.empty();
	std::optional<TexAtlas> atlas;
	if (options.atlasTile && !canary) {
		std::set<TexKey> keys;
		for (const auto& [path, swap] : usedModels)
			for (const auto& [key, sheet] : models.summary(path, swap).textures)
				if (sheet)
					keys.insert(key);
		const std::optional<AtlasLayout> previous = options.cache ? options.cache->atlas(lower(worldEditorId)) : std::nullopt;
		atlas.emplace(assets, options.atlasTile, grassFolder, options.threads);
		atlas->build(keys, out, previous ? &*previous : nullptr);
		// the pages kept from the last build stay as they are; if one is gone, all are painted again
		bool keptAll = true;
		for (uint32_t p = 0; p < atlas->stats().keptPages && keptAll; ++p)
			for (const std::string& path : {atlas->diffusePath(p), atlas->normalPath(p), atlas->specularPath(p)})
				keptAll = keptAll && options.cache->keep(path);
		if (!keptAll) {
			for (uint32_t p = atlas->stats().keptPages; p < atlas->stats().pages; ++p)
				for (const std::string& path : {atlas->diffusePath(p), atlas->normalPath(p), atlas->specularPath(p)})
					out.erase(path);
			atlas.emplace(assets, options.atlasTile, grassFolder, options.threads);
			atlas->build(keys, out);
		}
		if (options.cache)
			options.cache->putAtlas(lower(worldEditorId), atlas->layout());
		stats.atlasTextures = atlas->stats().textures;
		stats.atlasPages = atlas->stats().pages;
		stats.atlasKeptPages = atlas->stats().keptPages;
		stats.atlasBytes = atlas->stats().bytes;
		stats.atlasUnreadable = atlas->stats().unreadable;
	}

	// Grayscale-to-palette textures that repeat (not in the sheet), or every one without the sheet:
	// baked once each to their colours, as the LOD shader does not look the palette up. Named
	// after what they are made from, so a rebuild keeps the ones still used.
	auto paletteKey = [](const TexKey& k) { return TexKey{k.diffuse, {}, {}, k.alpha, k.palette, k.paletteScale}; };
	auto palettePath = [&](const TexKey& k) {
		Hasher h;
		h.str(k.diffuse), h.str(k.palette), h.add(k.alpha), h.add(k.paletteScale);
		return grassFolder + std::format("easylodf4_palette_{:016x}.dds", h.h);
	};
	std::map<TexKey, std::string> paletteBaked;
	if (!canary) {
		for (const auto& [path, swap] : usedModels)
			for (const auto& [key, sheet] : models.summary(path, swap).textures)
				if (!key.palette.empty() && !(atlas && sheet && atlas->find(key)))
					paletteBaked.try_emplace(paletteKey(key), palettePath(key));
		std::vector<std::pair<const TexKey*, const std::string*>> todo;
		const int cap = static_cast<int>(std::max<uint32_t>(options.atlasTile, 1024));
		for (const auto& [k, path] : paletteBaked) {
			Hasher h;
			h.add(assets.stamp(k.diffuse)), h.add(assets.stamp(k.palette)), h.add(cap);
			if (options.cache && options.cache->unchanged(path, h.h))
				continue;
			if (options.cache)
				options.cache->setInputDigest(path, h.h);
			todo.push_back({&k, &path});
		}
		std::mutex bakedMutex;
		parallelFor(todo.size(), options.threads, [&](size_t i) {
			const TexKey& k = *todo[i].first;
			auto img = readDiffuse(assets, k.diffuse, k.palette, k.paletteScale, cap);
			if (!img)
				return;
			auto bytes = writeDdsBc3(*img, k.alpha ? 128.0f : 0.0f);
			std::lock_guard lock(bakedMutex);
			out[*todo[i].second] = std::move(bytes);
		});
		stats.paletteBaked = paletteBaked.size();
	}

	// A tile's inputs: what is placed in it and how, what each model is, where its textures went,
	// its grass. The same as the last build's: the tile is kept as it is.
	auto placedModel = [&](const Placed& p, int level) {
		const std::string* path = p.model;
		const ModelSummary* s = &models.summary(*path, p.instance->swap);
		if ((s->missing || s->empty) && path->starts_with("meshes\\lodlite\\auto\\") && p.instance->base->hasLodModel())
			if (const auto& own = p.instance->base->lod[levelIndex(level)]; !own.empty()) {
				path = &own;
				s = &models.summary(own, p.instance->swap);
			}
		return std::pair{path, s};
	};
	auto tileDigest = [&](const TileKey& key, const std::vector<Placed>& placed) {
		Hasher h;
		h.add(key.level), h.add(key.x), h.add(key.y);
		for (const Placed& p : placed) {
			const auto [path, s] = placedModel(p, key.level);
			h.str(*path);
			h.add(s->digest), h.add(s->missing), h.add(s->empty);
			h.add(p.instance->pos), h.add(p.instance->rot), h.add(p.instance->scale), h.add(p.segment), h.add(p.instance->built);
			for (const auto& [tk, sheet] : s->textures) {
				const TexSlot* slot = atlas && sheet ? atlas->find(tk) : nullptr;
				h.add(slot != nullptr);
				if (slot)
					h.add(slot->page), h.add(slot->rect);
				else if (!tk.palette.empty())
					if (auto it = paletteBaked.find(paletteKey(tk)); it != paletteBaked.end())
						h.str(it->second);
			}
		}
		if (auto gt = grassTiles.find(key); gt != grassTiles.end())
			for (const GrassSpot* spot : gt->second) {
				const GrassKind& kind = grassKinds.at(spot->grass);
				h.add(spot->pos), h.add(spot->yaw), h.add(spot->scale), h.add(spot->drop), h.add(spot->cell);
				h.add(kind.uv), h.add(kind.width), h.add(kind.height);
			}
		if (auto cp = carpetTiles.find(key); cp != carpetTiles.end())
			for (const GrassSpot* spot : cp->second) {
				h.add(spot->pos), h.add(spot->yaw), h.add(spot->cell), h.add(carpetKinds.at(spot->grass));
				for (int j = -1; j <= 1; ++j)
					for (int i = -1; i <= 1; ++i)
						h.add(options.grass.terrain->height(spot->pos[0] + i * options.grass.carpetSpacing, spot->pos[1] + j * options.grass.carpetSpacing).value_or(0.0f));
			}
		return h.h;
	};
	auto tilePath = [&](const TileKey& key) { return folder + std::format("{}.{}.{}.{}.bto", lower(worldEditorId), key.level, key.x, key.y); };
	std::vector<uint64_t> digests(work.size(), 0);
	std::atomic<size_t> keptTiles{0};
	if (options.cache)
		parallelFor(work.size(), options.threads, [&](size_t w) {
			digests[w] = tileDigest(work[w].first, *work[w].second);
			if (options.cache->unchanged(tilePath(work[w].first), digests[w])) {
				work[w].second = nullptr;  // kept
				++keptTiles;
			}
		});
	stats.keptTiles = keptTiles;

	parallelFor(work.size(), options.threads, [&](size_t w) {
		if (!work[w].second)
			return;
		const TileKey key = work[w].first;
		const std::array<float, 3> corner{key.x * kCell, key.y * kCell, 0.0f};
		// One shape per look and alpha mode, split when it outgrows the 16-bit counts.
		std::map<Look, std::vector<nif::LodShape>> byLook;
		for (const Placed& p : *work[w].second) {
			const auto* parts = models.get(*p.model, p.instance->swap);
			bool generated = p.model->starts_with("meshes\\lodlite\\auto\\");
			if ((!parts || parts->empty()) && generated && p.instance->base->hasLodModel()) {
				// a generated model in place of the object's own that came out empty: its own
				const int levelIdx = std::clamp(std::countr_zero(static_cast<unsigned>(key.level)) - 2, 0, 3);
				if (const auto& own = p.instance->base->lod[levelIdx]; !own.empty()) {
					parts = models.get(own, p.instance->swap);
					generated = false;
				}
			}
			if (!parts) {
				std::lock_guard lock(statsMutex);
				++stats.missingModels[*p.model];
				continue;
			}
			const Mat3& rot = p.instance->rot;
			const float scale = p.instance->scale;
			const auto& pos = p.instance->pos;
			for (const Part& part : *parts) {
				const auto& m = part.mesh;
				Look look = part.look;
				if (generated && !options.generatedDiffuseOverride.empty())
					look.diffuse = options.generatedDiffuseOverride;
				if (p.instance->built && !options.builtDiffuseOverride.empty())
					look.diffuse = options.builtDiffuseOverride;
				const TexSlot* slot = atlas && part.atlasShift ? atlas->find(part.look.key()) : nullptr;
				if (slot) {
					look.diffuse = atlas->diffusePath(slot->page);
					look.normal = atlas->normalPath(slot->page);
					look.specular = atlas->specularPath(slot->page);
				} else if (!part.look.palette.empty() && look.diffuse == part.look.diffuse) {
					if (auto it = paletteBaked.find({part.look.diffuse, {}, {}, part.look.alphaTest, part.look.palette, part.look.paletteScale});
						it != paletteBaked.end())
						look.diffuse = it->second;
				}
				look.palette.clear();
				look.paletteScale = 0;
				auto& list = byLook[look];
				if (list.empty() || !nif::shapeHasRoom(list.back(), m.positions.size(), m.triangles.size())) {
					nif::LodShape s;
					s.name = part.look.alphaTest ? "obj-at" : "obj";
					s.diffuse = options.diffuseOverride.empty() ? look.diffuse : options.diffuseOverride;
					s.normal = look.normal;
					s.specular = look.specular;
					s.alphaTest = part.look.alphaTest;
					s.alphaThreshold = part.look.threshold;
					s.flags1 = kFlags1;
					s.flags2 = kFlags2 | (part.look.twoSided ? kTwoSided : 0);
					s.clampMode = slot ? 0 : 3;  // a slot of the sheet, or its own texture, which may tile
					s.backlightPower = part.look.backlightPower;
					list.push_back(std::move(s));
				}
				nif::LodShape& s = list.back();
				const uint32_t base = static_cast<uint32_t>(s.positions.size());
				for (size_t i = 0; i < m.positions.size(); ++i) {
					const auto r = apply(rot, m.positions[i]);
					s.positions.push_back({pos[0] + scale * r[0], pos[1] + scale * r[1], pos[2] + scale * r[2]});
					s.normals.push_back(apply(rot, m.normals[i]));
					s.uvs.push_back(slot ? TexAtlas::map(*slot, {m.uvs[i][0] - (*part.atlasShift)[0], m.uvs[i][1] - (*part.atlasShift)[1]}) : m.uvs[i]);
				}
				for (auto& t : m.triangles) {
					s.triangles.push_back({t[0] + base, t[1] + base, t[2] + base});
					s.segments.push_back(p.segment);
				}
			}
		}
		std::vector<nif::LodShape> shapes;
		size_t triangles = 0;
		// opaque shapes first, as the game's tiles
		for (bool alpha : {false, true})
			for (auto& [look, list] : byLook)
				if (look.alphaTest == alpha)
					for (auto& s : list) {
						triangles += s.triangles.size();
						shapes.push_back(std::move(s));
					}
		// grass last: two crossed cards a spot, lit as the ground (normals up). Each card is two
		// single-sided faces back to back: a two-sided face would turn its normal down when seen
		// from behind and draw black.
		if (grassTiles.contains(key) || carpetTiles.contains(key)) {
			std::vector<nif::LodShape> grass;
			static const std::vector<const GrassSpot*> kNone;
			const auto gt = grassTiles.find(key);
			const auto& cardSpots = gt != grassTiles.end() ? gt->second : kNone;
			for (const GrassSpot* spot : cardSpots) {
				if (grass.empty() || !nif::shapeHasRoom(grass.back(), 8, 8)) {
					nif::LodShape s;
					s.name = "obj-at";
					s.diffuse = !options.diffuseOverride.empty() ? options.diffuseOverride
						: !options.grass.diffuseOverride.empty() ? options.grass.diffuseOverride
																 : grassFolder + "easylodf4_grass.dds";
					s.normal = grassFolder + "easylodf4_grass_n.dds";
					s.alphaTest = true;
					s.alphaThreshold = 128;
					s.flags1 = kFlags1;
					s.flags2 = kFlags2;
					s.clampMode = 0;  // an atlas
					grass.push_back(std::move(s));
				}
				nif::LodShape& s = grass.back();
				const GrassKind& kind = grassKinds.at(spot->grass);
				const float halfW = kind.width * 0.5f * spot->scale, h = kind.height * spot->scale;
				const uint8_t segment = static_cast<uint8_t>(std::clamp(spot->cell[0] - key.x, 0, 3) * 4 + std::clamp(spot->cell[1] - key.y, 0, 3));
				for (int c = 0; c < 2; ++c) {
					// a card whose lower end would be buried more than half its height is too steep to stand
					if (spot->drop[c] > h * 0.5f)
						continue;
					const float a = spot->yaw + c * 1.5707963f;
					const float dx = std::cos(a) * halfW, dy = std::sin(a) * halfW;
					const std::array<float, 3> p{spot->pos[0], spot->pos[1], spot->pos[2] - spot->drop[c]};
					const uint32_t b = static_cast<uint32_t>(s.positions.size());
					s.positions.push_back({p[0] - dx, p[1] - dy, p[2]});
					s.positions.push_back({p[0] + dx, p[1] + dy, p[2]});
					s.positions.push_back({p[0] + dx, p[1] + dy, p[2] + h});
					s.positions.push_back({p[0] - dx, p[1] - dy, p[2] + h});
					s.uvs.push_back({kind.uv[0], kind.uv[3]});
					s.uvs.push_back({kind.uv[2], kind.uv[3]});
					s.uvs.push_back({kind.uv[2], kind.uv[1]});
					s.uvs.push_back({kind.uv[0], kind.uv[1]});
					for (int v = 0; v < 4; ++v)
						s.normals.push_back({0, 0, 1});
					s.triangles.push_back({b, b + 1, b + 2});
					s.triangles.push_back({b, b + 2, b + 3});
					s.triangles.push_back({b, b + 2, b + 1});
					s.triangles.push_back({b, b + 3, b + 2});
					for (int t = 0; t < 4; ++t)
						s.segments.push_back(segment);
				}
			}
			// the carpet: a patch of 3 x 3 vertices following the ground, a little above it
			if (auto cp = carpetTiles.find(key); cp != carpetTiles.end())
				for (const GrassSpot* spot : cp->second) {
					if (grass.empty() || !nif::shapeHasRoom(grass.back(), 9, 8)) {
						nif::LodShape s;
						s.name = "obj-at";
						s.diffuse = !options.diffuseOverride.empty() ? options.diffuseOverride
							: !options.grass.diffuseOverride.empty() ? options.grass.diffuseOverride
																	 : grassFolder + "easylodf4_grass_carpet.dds";
						s.normal = grassFolder + "easylodf4_grass_n.dds";
						s.alphaTest = true;
						s.alphaThreshold = 128;
						s.flags1 = kFlags1;
						s.flags2 = kFlags2;
						s.clampMode = 0;
						grass.push_back(std::move(s));
					}
					nif::LodShape& s = grass.back();
					if (s.diffuse.ends_with("_grass.dds") && options.diffuseOverride.empty() && options.grass.diffuseOverride.empty()) {
						// cards and carpet use different sheets: start a carpet shape
						nif::LodShape c = s;
						c.positions.clear(), c.uvs.clear(), c.normals.clear(), c.triangles.clear(), c.segments.clear();
						c.diffuse = grassFolder + "easylodf4_grass_carpet.dds";
						grass.push_back(std::move(c));
					}
					nif::LodShape& sh = grass.back();
					const auto& uv = carpetKinds.at(spot->grass);
					const float half = options.grass.carpetSpacing * kCarpetOverlap * 0.5f;
					const float ca = std::cos(spot->yaw), sa = std::sin(spot->yaw);
					const uint8_t segment = static_cast<uint8_t>(std::clamp(spot->cell[0] - key.x, 0, 3) * 4 + std::clamp(spot->cell[1] - key.y, 0, 3));
					const uint32_t b = static_cast<uint32_t>(sh.positions.size());
					for (int j = 0; j < 3; ++j)
						for (int i = 0; i < 3; ++i) {
							const float u = (i - 1) * half, v = (j - 1) * half;
							const float wx = spot->pos[0] + u * ca - v * sa, wy = spot->pos[1] + u * sa + v * ca;
							const float z = options.grass.terrain->height(wx, wy).value_or(spot->pos[2]) + kCarpetLift;
							sh.positions.push_back({wx, wy, z});
							sh.uvs.push_back({uv[0] + (uv[2] - uv[0]) * i * 0.5f, uv[3] + (uv[1] - uv[3]) * j * 0.5f});
							sh.normals.push_back({0, 0, 1});
						}
					for (int j = 0; j < 2; ++j)
						for (int i = 0; i < 2; ++i) {
							const uint32_t a = b + j * 3 + i;
							sh.triangles.push_back({a, a + 1, a + 4});
							sh.triangles.push_back({a, a + 4, a + 3});
							sh.segments.push_back(segment);
							sh.segments.push_back(segment);
						}
				}
			for (auto& s : grass) {
				triangles += s.triangles.size();
				shapes.push_back(std::move(s));
			}
		}
		if (shapes.empty())
			return;
		auto bytes = nif::writeObjectLod(shapes, corner, static_cast<float>(key.level), key.level == 4 ? 16 : 1, true);
		const std::string path = tilePath(key);
		if (options.cache)
			options.cache->setInputDigest(path, digests[w]);
		std::lock_guard lock(outMutex);
		out[path] = std::move(bytes);
		stats.tiles++;
		stats.shapes += shapes.size();
		stats.triangles += triangles;
	});
	return out;
}

}
