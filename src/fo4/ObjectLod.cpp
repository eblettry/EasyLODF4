#include "ObjectLod.h"

#include "esp/Format.h"
#include "material/Material.h"
#include "Nif.h"
#include "util/Parallel.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <tuple>
#include <unordered_map>

namespace lodlite::fo4 {

namespace {

constexpr float kCell = 4096.0f;
constexpr int kLevels[] = {4, 8, 16, 32};
// The game's object LOD tiles: SLSF1 0x80400001 (specular, ..., ZBuffer test), SLSF2 0x5
// (ZBuffer write, LOD objects); two-sided materials add SLSF2 0x10 (xLODGen's tree shapes do).
constexpr uint32_t kFlags1 = 0x80400001;
constexpr uint32_t kFlags2 = 0x5;
constexpr uint32_t kTwoSided = 0x10;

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

// What a LOD shape draws with: the textures and alpha settings the game uses for it.
struct Look {
	std::string diffuse, normal, specular;
	bool alphaTest = false, twoSided = false;
	uint8_t threshold = 128;
	float backlightPower = 0;  // leaves lit from behind (tree LOD materials)
	auto tie() const { return std::tie(diffuse, normal, specular, alphaTest, twoSided, threshold, backlightPower); }
	bool operator<(const Look& o) const { return tie() < o.tie(); }
};

struct Part {
	Look look;
	nif::Mesh mesh;
};

// Parsed LOD models, shared between threads.
class Models {
public:
	Models(const vfs::AssetSource& assets, ObjectLodStats& stats, std::mutex& statsMutex) : assets_(assets), stats_(stats), statsMutex_(statsMutex) {}

	// nullptr: missing or unreadable.
	const std::vector<Part>* get(const std::string& lodPath)
	{
		const std::string key = vfs::normalizePath("meshes\\" + lodPath);
		{
			std::lock_guard lock(mutex_);
			if (auto it = cache_.find(key); it != cache_.end())
				return it->second.get();
		}
		auto parts = load(key);
		std::lock_guard lock(mutex_);
		auto& slot = cache_[key];
		if (!slot && parts)
			slot = std::make_unique<std::vector<Part>>(std::move(*parts));
		return slot.get();
	}

private:
	std::optional<std::vector<Part>> load(const std::string& path)
	{
		auto bytes = assets_.read(path);
		if (!bytes)
			return std::nullopt;
		auto meshes = nif::readMeshes(*bytes);
		if (!meshes)
			return std::nullopt;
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
			if (!assets_.stamp(p.look.diffuse)) {
				std::lock_guard lock(statsMutex_);
				++stats_.missingTextures[p.look.diffuse];
				continue;
			}
			p.mesh = std::move(m);
			parts.push_back(std::move(p));
		}
		return parts;
	}

	Look look(const nif::Material& m)
	{
		Look l;
		l.diffuse = vfs::normalizePath(m.textures[0]);
		l.normal = vfs::normalizePath(m.textures[1]);
		l.specular = vfs::normalizePath(m.textures[7]);
		l.alphaTest = m.hasAlpha && (m.alphaFlags & 0x200);
		l.threshold = m.alphaThreshold;
		l.twoSided = m.flags2 & 0x10;
		if (m.materialFile.empty())
			return l;
		// The game draws what the material file says.
		// Stored relative to Data\Materials, or as a path that runs through it (some of the game's own
		// LOD models keep the absolute build path: c:\projects\fallout4\build\pc\data\materials\...).
		std::string stored = vfs::normalizePath(m.materialFile);
		if (const size_t at = ("\\" + stored).find("\\materials\\"); at != std::string::npos)
			stored = stored.substr(at);
		const std::string file = stored.starts_with("materials\\") ? stored : "materials\\" + stored;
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
		l.normal = material::textureDataPath(mat->normal);
		l.specular = material::textureDataPath(mat->smoothSpec);
		l.alphaTest = mat->alphaTest;
		l.threshold = mat->alphaTestRef;
		l.twoSided = mat->twoSided;
		l.backlightPower = mat->backLightPower;
		return l;
	}

	const vfs::AssetSource& assets_;
	ObjectLodStats& stats_;
	std::mutex& statsMutex_;
	std::mutex mutex_;
	std::unordered_map<std::string, std::unique_ptr<std::vector<Part>>> cache_;
	std::unordered_map<std::string, material::Material> materials_;
};

// One placed LOD-bearing static: a reference, or a part of a static collection a reference places.
struct Instance {
	std::array<float, 3> pos;
	Mat3 rot;
	float scale;
	const world::BaseObject* base;
};

struct Placed {
	const Instance* instance;
	const std::string* model;  // LOD model path (MNAM, relative to meshes\)
	uint8_t segment;
};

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
	std::vector<Instance> instances;
	for (auto& [id, ref] : refs) {
		// What the game's own LOD and xLODGen show: every reference not deleted or disabled by its
		// own flag. Enable parents are not followed, so quest-enabled structures such as the Prydwen
		// are drawn (a static LOD tile cannot follow the save's state either way).
		if (options.includeSwitchable ? (ref->flags & (esp::RecFlag::Deleted | esp::RecFlag::InitiallyDisabled)) != 0 : !ref->alwaysPresent())
			continue;
		const Mat3 rot = refRotation(ref->rot);
		if (auto bit = model.bases.find(ref->base); bit != model.bases.end()) {
			if (bit->second.hasLodModel())
				instances.push_back({ref->pos, rot, ref->scale, &bit->second});
			continue;
		}
		auto cit = model.collections.find(ref->base);
		if (cit == model.collections.end())
			continue;
		for (const auto& part : cit->second.parts) {
			auto pit = model.bases.find(part.base);
			if (pit == model.bases.end() || !pit->second.hasLodModel())
				continue;
			for (const auto& pl : part.placements) {
				const auto off = apply(rot, pl.pos);
				instances.push_back({{ref->pos[0] + ref->scale * off[0], ref->pos[1] + ref->scale * off[1], ref->pos[2] + ref->scale * off[2]},
					mul(rot, refRotation(pl.rot)), ref->scale * pl.scale, &pit->second});
			}
		}
	}
	std::map<TileKey, std::vector<Placed>> tiles;
	for (const Instance& in : instances) {
		const std::array<int, 2> cell{static_cast<int>(std::floor(in.pos[0] / kCell)), static_cast<int>(std::floor(in.pos[1] / kCell))};
		if (!tree.covers(cell))
			continue;
		bool placed = false;
		for (int level : kLevels) {
			if (!tree.hasLevel(level))
				continue;
			const std::string& lodModel = in.base->lod[levelIndex(level)];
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
	Models models(assets, stats, statsMutex);
	std::vector<std::pair<TileKey, std::vector<Placed>*>> work;
	for (auto& [k, v] : tiles)
		work.push_back({k, &v});
	const std::string folder = "meshes\\terrain\\" + lower(worldEditorId) + "\\objects\\";

	parallelFor(work.size(), options.threads, [&](size_t w) {
		const TileKey key = work[w].first;
		const std::array<float, 3> corner{key.x * kCell, key.y * kCell, 0.0f};
		// One shape per look and alpha mode, split when it outgrows the 16-bit counts.
		std::map<Look, std::vector<nif::LodShape>> byLook;
		for (const Placed& p : *work[w].second) {
			const auto* parts = models.get(*p.model);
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
				auto& list = byLook[part.look];
				if (list.empty() || !nif::shapeHasRoom(list.back(), m.positions.size(), m.triangles.size())) {
					nif::LodShape s;
					s.name = part.look.alphaTest ? "obj-at" : "obj";
					s.diffuse = options.diffuseOverride.empty() ? part.look.diffuse : options.diffuseOverride;
					s.normal = part.look.normal;
					s.specular = part.look.specular;
					s.alphaTest = part.look.alphaTest;
					s.alphaThreshold = part.look.threshold;
					s.flags1 = kFlags1;
					s.flags2 = kFlags2 | (part.look.twoSided ? kTwoSided : 0);
					s.clampMode = 3;  // its own texture, which may tile
					s.backlightPower = part.look.backlightPower;
					list.push_back(std::move(s));
				}
				nif::LodShape& s = list.back();
				const uint32_t base = static_cast<uint32_t>(s.positions.size());
				for (size_t i = 0; i < m.positions.size(); ++i) {
					const auto r = apply(rot, m.positions[i]);
					s.positions.push_back({pos[0] + scale * r[0], pos[1] + scale * r[1], pos[2] + scale * r[2]});
					s.normals.push_back(apply(rot, m.normals[i]));
					s.uvs.push_back(m.uvs[i]);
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
		if (shapes.empty())
			return;
		auto bytes = nif::writeObjectLod(shapes, corner, static_cast<float>(key.level), key.level == 4 ? 16 : 1, true);
		const std::string path = folder + std::format("{}.{}.{}.{}.bto", lower(worldEditorId), key.level, key.x, key.y);
		std::lock_guard lock(outMutex);
		out[path] = std::move(bytes);
		stats.tiles++;
		stats.shapes += shapes.size();
		stats.triangles += triangles;
	});
	return out;
}

}
