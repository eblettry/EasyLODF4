#pragma once
// Fallout 4 object LOD: the .bto tiles of one worldspace, built from the load order's references
// whose base object names LOD models (STAT MNAM, one per level 4 / 8 / 16 / 32). Each tile merges
// the LOD models of its references, placed as the game places them, into shapes the way the
// game's own tiles (and xLODGen's) are laid out: "obj" for opaque parts, "obj-at" for alpha-tested
// ones, one segment per cell at level 4. This first version keeps each model's own textures (taken
// from its material file, as the game does) instead of packing them into an atlas: the game draws
// such tiles too, at the cost of more draw calls.
#include "AutoLod.h"
#include "LodSettings.h"
#include "vfs/AssetSource.h"
#include "world/Model.h"
#include "world/Terrain.h"
#include "world/TerrainLayers.h"

#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace lodlite::fo4 {

class BuildCache;

struct ObjectLodStats {
	size_t refs = 0;            // statics placed in at least one tile: references, and parts of static collections
	size_t tiles = 0;           // tiles written
	size_t shapes = 0, triangles = 0;
	std::map<std::string, size_t> missingModels;     // LOD model path -> placements that name it
	std::map<std::string, size_t> missingMaterials;  // material file -> shapes using it
	size_t generatedPlacements = 0;           // placed statics drawn with a generated LOD model
	size_t builtPlacements = 0;               // objects built in settlements drawn with one
	size_t grassCarpet = 0;                   // carpet patches laid
	size_t upgradedPlacements = 0;
	size_t paletteBaked = 0;
	size_t swappedPlacements = 0, swapCombinations = 0;
	size_t swapRebuiltPlacements = 0;  // recoloured objects whose own LOD models the swap misses: made from their full models  // placed with material swaps (recoloured), distinct swap sets                  // grayscale-to-palette textures baked to their colours (outside the sheet)            // objects with their own LOD models drawn with generated ones nearby
	size_t atlasTextures = 0, atlasPages = 0, atlasUnreadable = 0;  // the texture sheet
	size_t atlasKeptPages = 0, keptTiles = 0;  // kept from the last build
	uint64_t atlasBytes = 0;
	size_t grassCards = 0, grassKinds = 0;    // grass billboards placed, kinds of grass drawn
	size_t grassDebrisKinds = 0;              // kinds left out as debris (GrassLodOptions::debris)
	std::map<std::string, size_t> grassUnusable;  // grass model -> spots left out (missing, or nothing to draw)
	size_t generatedModels = 0, generatedEmpty = 0;  // generated models built; full models with nothing left to draw
	std::set<std::string> emptyModels;               // those full models
	std::map<std::string, size_t> missingTextures;   // diffuse texture no mod or archive has -> LOD model shapes left out for it
};

// Generated LOD model settings for Fallout 4: bigger objects only (bounds diagonal x scale: about
// 15 m at level 4 up to 120 m at 32) and smaller triangle budgets than Skyrim's.
inline lod::AutoLodConfig fo4AutoLodDefaults()
{
	lod::AutoLodConfig c;
	c.minSize = {1024, 2048, 4096, 8192};
	c.maxError = {16, 40, 112, 224};
	c.budgets = {{
		{1000, {400, 200, 120, 80}},
		{3000, {800, 400, 200, 120}},
		{8000, {1600, 800, 400, 200}},
	}};
	// Keep the texture mapping (seams, UV stretch) when simplifying.
	c.keepUvs = true;
	c.uvWeight = 2.0f;
	c.normalWeight = 0.4f;
	return c;
}

// The window's "large object detail": 0 normal, 1 high, 2 ultra, 3 maximum. More triangles and
// less error for generated models; ultra and maximum also replace the game's own LOD models of
// large objects at the nearest levels.
struct LodDetail {
	float triangles, error;
	int upgradeLevels;
	float upgradeMinSize;
};
inline LodDetail lodDetail(int step)
{
	constexpr LodDetail kSteps[] = {{1, 1, 0, 0}, {2, 0.7f, 0, 0}, {3.5f, 0.55f, 1, 1024}, {6, 0.4f, 2, 512}};
	return kSteps[step < 0 ? 0 : step > 3 ? 3 : step];
}
inline void applyLodDetail(lod::AutoLodConfig& c, int step)
{
	const LodDetail d = lodDetail(step);
	for (auto& b : c.budgets)
		for (auto& t : b.triangles)
			t = static_cast<uint32_t>(t * d.triangles);
	for (auto& e : c.maxError)
		e *= d.error;
}

// Grass billboards in the level-4 tiles: where the landscape textures grow grass (LTEX GNAM, GRAS
// slope, water and density rules), crossed cards showing a patch of that grass from the side.
struct GrassLodOptions {
	bool enabled = true;
	float spacing = 256;      // units between cards (each card spans this much): the density
	float fullness = 1;       // how thickly each card's patch is drawn (tufts, times the area-filling count)
	float heightScale = 1;    // grass drawn this much taller than its models
	bool debris = false;      // also the "grass" kinds that are rubble, rocks or planks (mostly solid models)
	float minWeight = 0.15f;  // share of grass-growing textures under a spot below which none is placed
	bool carpet = true;        // flat grass seen from above laid on the ground where grass is thick
	float carpetSpacing = 256; // units between carpet patches
	std::string diffuseOverride;  // non-empty: the cards draw this texture (canary test builds)
	// The worldspace's terrain and texture layers (grass needs both; none: no grass).
	const world::Terrain* terrain = nullptr;
	const world::TerrainLayers* layers = nullptr;
};

struct ObjectLodOptions {
	std::string diffuseOverride;  // non-empty: every shape draws this texture (canary test builds)
	std::string generatedDiffuseOverride;  // non-empty: shapes of generated LOD models draw this texture
	std::string builtDiffuseOverride;      // non-empty: what the player built draws this texture
	unsigned threads = 0;
	// true: every reference not deleted or disabled by its own flag, enable parents not followed,
	// as the game's own LOD and xLODGen do (the Prydwen and other quest-enabled structures are
	// drawn). false: only references present whatever quests do (lodlite's Skyrim rule).
	bool includeSwitchable = true;
	// The model's enable states are a save's (world::applyCurrentFlags): draw what is there in
	// that game, quest-switched or not; overrides includeSwitchable.
	bool currentState = false;
	// Objects the player built (world::Placement::built), drawn with generated LOD models from
	// this size (bounds diagonal x scale) per level: wall and floor pieces at levels 4 and 8.
	bool settlements = true;
	std::array<float, 4> builtMinSize = {256, 256, 2048, 8192};
	// LOD models made from the full models of large statics no mod gives one (lod/AutoLod). The
	// Fallout 4 defaults are stricter than lodlite's Skyrim ones: its worldspace is densely built.
	lod::AutoLodConfig autoLod = fo4AutoLodDefaults();
	// Objects with their own LOD models at least this big (bounds diagonal x scale) get generated
	// models instead at the first upgradeLevels levels (0: never).
	int upgradeLevels = 0;
	float upgradeMinSize = 4096;
	GrassLodOptions grass;
	// The texture sheet: largest slot a texture gets (0: no sheet, every texture its own).
	uint32_t atlasTile = 512;
	// What the last build made: tiles whose inputs did not change are kept (not built, not in the
	// result), and so are texture sheet pages and baked textures. nullptr: build everything.
	BuildCache* cache = nullptr;
};

// Tiles of the worldspace, by Data path (meshes\terrain\<world>\objects\<world>.L.x.y.bto).
// worldId: the WRLD's runtime FormID in model.worlds.
std::map<std::string, std::vector<uint8_t>> buildObjectLod(const world::WorldModel& model, uint32_t worldId, const std::string& worldEditorId,
	const lod::LodSettings& tree, const vfs::AssetSource& assets, const ObjectLodOptions& options, ObjectLodStats& stats);

}
