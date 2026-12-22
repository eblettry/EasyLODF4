#include "ObjectLod.h"

#include "AutoLod.h"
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
	bool alphaTest = false, twoSided = false;
	uint8_t threshold = 128;
	float backlightPower = 0;  // leaves lit from behind (tree LOD materials)
	bool blended = false, decal = false;  // only to leave such surfaces out of generated models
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
	Models(const vfs::AssetSource& assets, ObjectLodStats& stats, std::mutex& statsMutex, const lod::AutoLodConfig& autoLod)
		: assets_(assets), stats_(stats), statsMutex_(statsMutex), autoLod_(autoLod) {}

	// nullptr: missing or unreadable.
	const std::vector<Part>* get(const std::string& lodPath)
	{
		// MNAM paths are relative to meshes\; generated ones (lod::autoLodPath) start with it.
		std::string key = vfs::normalizePath(lodPath);
		if (!key.starts_with("meshes\\lodlite\\auto\\"))
			key = vfs::normalizePath("meshes\\" + lodPath);
		{
			std::lock_guard lock(mutex_);
			if (auto it = cache_.find(key); it != cache_.end())
				return it->second.get();
		}
		auto parts = load(key);
		std::lock_guard lock(mutex_);
		auto [it, added] = cache_.try_emplace(key);
		if (added) {  // another thread may have built the same model meanwhile: count it once
			if (parts)
				it->second = std::make_unique<std::vector<Part>>(std::move(*parts));
			if (key.starts_with("meshes\\lodlite\\auto\\") && it->second) {
				std::lock_guard statsLock(statsMutex_);
				++(it->second->empty() ? stats_.generatedEmpty : stats_.generatedModels);
			}
		}
		return it->second.get();
	}

private:
	std::optional<std::vector<Part>> load(const std::string& path)
	{
		const auto generated = lod::parseAutoLodPath(path);
		auto bytes = assets_.read(generated ? generated->second : path);
		if (!bytes)
			return std::nullopt;
		auto meshes = nif::readMeshes(*bytes);
		if (!meshes)
			return std::nullopt;
		if (generated) {
			// A LOD model made from the full model: only its opaque surfaces (the material file
			// decides: no blending, cut-outs, decals), simplified to the level's error and budget.
			std::erase_if(*meshes, [&](const nif::Mesh& m) {
				if (m.material.shader != nif::Material::Shader::Lighting)
					return true;
				const Look l = look(m.material);
				return l.diffuse.empty() || l.alphaTest || l.blended || l.decal;
			});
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
		l.blended = m.hasAlpha && (m.alphaFlags & 1) && !l.alphaTest;
		l.decal = m.flags1 & (0x04000000 | 0x08000000);  // SLSF1 decal, dynamic decal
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
		l.blended = mat->alphaBlend;
		l.decal = mat->decal;
		return l;
	}

	const vfs::AssetSource& assets_;
	ObjectLodStats& stats_;
	std::mutex& statsMutex_;
	const lod::AutoLodConfig& autoLod_;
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
	const std::array<std::string, 4>* lod;  // the base's LOD models, or generated ones (empty: none at that level)
	bool built = false;                     // built by the player in a settlement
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
	// Generated LOD models for large statics no mod gives one: per base, the levels its placement is
	// big enough for (the editor's bounds x scale), named so Models builds them from the full model.
	const lod::AutoLodConfig& autoLod = options.autoLod;
	std::map<std::pair<const world::BaseObject*, unsigned>, std::array<std::string, 4>> generatedSets;
	auto lodModels = [&](const world::BaseObject& base, float scale, const world::Placement& ref) -> const std::array<std::string, 4>* {
		if (base.hasLodModel())
			return &base.lod;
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
		const float dx = static_cast<float>(base.bounds[3] - base.bounds[0]), dy = static_cast<float>(base.bounds[4] - base.bounds[1]),
					dz = static_cast<float>(base.bounds[5] - base.bounds[2]);
		const float size = std::sqrt(dx * dx + dy * dy + dz * dz) * scale;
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
			if (const auto* lod = lodModels(bit->second, ref->scale, *ref))
				instances.push_back({ref->pos, rot, ref->scale, &bit->second, lod, ref->built});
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
				const auto* lod = lodModels(pit->second, ref->scale * pl.scale, *ref);
				if (!lod)
					continue;
				const auto off = apply(rot, pl.pos);
				instances.push_back({{ref->pos[0] + ref->scale * off[0], ref->pos[1] + ref->scale * off[1], ref->pos[2] + ref->scale * off[2]},
					mul(rot, refRotation(pl.rot)), ref->scale * pl.scale, &pit->second, lod, ref->built});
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
	Models models(assets, stats, statsMutex, autoLod);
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
			const bool generated = p.model->starts_with("meshes\\lodlite\\auto\\");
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
				auto& list = byLook[look];
				if (list.empty() || !nif::shapeHasRoom(list.back(), m.positions.size(), m.triangles.size())) {
					nif::LodShape s;
					s.name = part.look.alphaTest ? "obj-at" : "obj";
					s.diffuse = options.diffuseOverride.empty() ? look.diffuse : options.diffuseOverride;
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
