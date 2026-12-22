#pragma once
// Fallout 4 object LOD: the .bto tiles of one worldspace, built from the load order's references
// whose base object names LOD models (STAT MNAM, one per level 4 / 8 / 16 / 32). Each tile merges
// the LOD models of its references, placed as the game places them, into shapes the way the
// game's own tiles (and xLODGen's) are laid out: "obj" for opaque parts, "obj-at" for alpha-tested
// ones, one segment per cell at level 4. This first version keeps each model's own textures (taken
// from its material file, as the game does) instead of packing them into an atlas: the game draws
// such tiles too, at the cost of more draw calls.
#include "LodSettings.h"
#include "vfs/AssetSource.h"
#include "world/Model.h"

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace lodlite::fo4 {

struct ObjectLodStats {
	size_t refs = 0;            // statics placed in at least one tile: references, and parts of static collections
	size_t tiles = 0;           // tiles written
	size_t shapes = 0, triangles = 0;
	std::map<std::string, size_t> missingModels;     // LOD model path -> placements that name it
	std::map<std::string, size_t> missingMaterials;  // material file -> shapes using it
	std::map<std::string, size_t> missingTextures;   // diffuse texture no mod or archive has -> LOD model shapes left out for it
};

struct ObjectLodOptions {
	std::string diffuseOverride;  // non-empty: every shape draws this texture (canary test builds)
	unsigned threads = 0;
	// true: every reference not deleted or disabled by its own flag, enable parents not followed,
	// as the game's own LOD and xLODGen do (the Prydwen and other quest-enabled structures are
	// drawn). false: only references present whatever quests do (lodlite's Skyrim rule).
	bool includeSwitchable = true;
};

// Tiles of the worldspace, by Data path (meshes\terrain\<world>\objects\<world>.L.x.y.bto).
// worldId: the WRLD's runtime FormID in model.worlds.
std::map<std::string, std::vector<uint8_t>> buildObjectLod(const world::WorldModel& model, uint32_t worldId, const std::string& worldEditorId,
	const lod::LodSettings& tree, const vfs::AssetSource& assets, const ObjectLodOptions& options, ObjectLodStats& stats);

}
