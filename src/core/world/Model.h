#pragma once
// The resolved world: what every LOD consumer reads. Built from the load order;
// later plugins override earlier ones, exactly as the game resolves them.
#include "esp/FormKeys.h"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace lodlite::world {

enum class BaseKind : uint8_t { Static, MovableStatic, Tree, Activator, Furniture, Door, Container, Flora, Light };

// Record signature of a kind.
inline const char* baseKindName(BaseKind k)
{
	static constexpr const char* names[] = {"STAT", "MSTT", "TREE", "ACTI", "FURN", "DOOR", "CONT", "FLOR", "LIGH"};
	static_assert(std::size(names) == static_cast<size_t>(BaseKind::Light) + 1);
	return names[static_cast<size_t>(k)];
}

// MODS entry: a texture set that replaces the textures of one shape (by its 3D name) of the model.
struct AlternateTexture {
	std::string shape;
	int32_t index = 0;        // 3D index: which shape of the model it means when several share the name
	uint32_t textureSet = 0;  // TXST (0: none, or its plugin is not loaded)
};

// TXST: TX00 diffuse, TX01 normal, TX02 environment mask / subsurface, TX03 glow, TX04 height,
// TX05 environment, TX06 multilayer, TX07 backlight / specular. Empty: the slot is not set.
struct TextureSet {
	std::string editorId;
	std::array<std::string, 8> textures;
};

struct BaseObject {
	BaseKind kind{};
	uint32_t flags = 0;
	uint16_t plugin = 0;  // load-order entry of the winning record
	std::string editorId;
	std::string model;
	// MODL of the versions this record overrode, newest first, distinct. Generators (AutoBlend's
	// *_blend, PGPatcher/PGLite dups) give the same shape a new file name; LOD models are named
	// after the original, so the LOD lookup falls back to these names.
	std::vector<std::string> earlierModels;
	std::array<std::string, 4> lod;  // STAT MNAM: LOD models for levels 4, 8, 16, 32
	std::array<int16_t, 6> bounds{};  // OBND: x1 y1 z1 x2 y2 z2, model units (as the editor measured the model)
	// STAT DNAM: directional material (MATO) the engine projects onto upward faces (snow, ash, moss).
	uint32_t material = 0;
	// MODL's MODS: texture sets the game puts on some of the model's shapes.
	std::vector<AlternateTexture> alternates;
	// Fallout 4: MODS, the material swap (MSWP) the model is drawn with, and MODC, the row of the
	// grayscale palettes its palette materials use (-1: their own).
	uint32_t materialSwap = 0;
	float colorIndex = -1;

	bool hasLodModel() const
	{
		for (auto& m : lod)
			if (!m.empty())
				return true;
		return false;
	}
};

struct Placement {
	uint32_t base = 0;
	std::array<float, 3> pos{};
	std::array<float, 3> rot{};  // radians
	float scale = 1.0f;
	uint32_t flags = 0;
	uint32_t enableParent = 0;
	uint8_t enableParentFlags = 0;  // bit 0: opposite of parent
	uint32_t materialSwap = 0;      // Fallout 4 XMSP: material swap (MSWP) for this reference
	// Disabled when the game starts: own flag, or through the enable-parent chain (a parent that
	// starts disabled disables its children; "opposite" children the other way round). Set by build().
	bool startsDisabled = false;
	// Its enable state follows another reference (quest markers like CWWhiterunExtDisableOnly) or
	// is directly targeted by a quest alias / script property, so it can change in game; the player
	// as parent is the exception (always enabled).
	bool switchable = false;
	// True when a QUST forced-reference alias (ALFR) or script property (VMAD) references this ref.
	bool questControlled = false;
	// Topmost enable-parent controller in the chain (0 if none or player) and whether the net
	// parity along the chain is inverted relative to that controller.
	uint32_t rootEnableParent = 0;
	bool rootEnableOpposite = false;
	// Placed by the player in workshop mode (read from a save, not from any plugin).
	bool built = false;

	// In every game, whatever quests have done: what static LOD can show.
	bool alwaysPresent() const;
	// Persistent + IsFullLOD (0x10400, "Neverfade"): Skyrim's engine always keeps the full 3D
	// model loaded and drawn across its own worldspace, so zero-plugin LOD must omit it to avoid
	// overlapping duplicate geometry.
	bool isFullLod() const;
	uint16_t plugin = 0;            // load-order entry of the winning record

	std::array<int, 2> cell() const;  // exterior cell grid from position
};

struct Worldspace {
	std::string editorId;
	uint32_t parent = 0;
	uint16_t parentFlags = 0;
	uint32_t landRecords = 0;
	std::unordered_set<uint32_t> listedLargeRefs;  // WRLD RNAM, union over every plugin (what their authors marked large; lod/MidRing)
	std::unordered_set<uint32_t> largeRefs;  // the engine's large refs: RNAM union over master-flagged plugins, minus refs a non-master plugin overrides
	std::unordered_map<uint32_t, Placement> refs;
	std::unordered_map<uint64_t, uint32_t> cellLocations;  // (x<<32 | y) -> LCTN FormID (CELL XLCN, for BOS [Forms|Location])
};

// SCOL: a static collection. A reference to it places every part at each of its placements
// (relative to the reference); the game's LOD generators expand them into their parts. Kept apart
// from bases: only consumers that know about collections (Fallout 4 object LOD) read them.
struct CollectionPart {
	uint32_t base = 0;  // STAT (0: its plugin is not loaded)
	struct Placement {
		std::array<float, 3> pos{}, rot{};  // radians
		float scale = 1.0f;
	};
	std::vector<Placement> placements;
};
struct StaticCollection {
	std::string editorId;
	std::vector<CollectionPart> parts;
	uint32_t materialSwap = 0;  // Fallout 4 MODS: material swap for all its parts
};

// Fallout 4 MSWP: material files replaced by others (paths relative to Data\Materials, as stored),
// each optionally with the grayscale palette row its replacement uses (-1: its own).
struct MaterialSwap {
	struct Substitution {
		std::string from, to;
		float colorIndex = -1;
	};
	std::vector<Substitution> substitutions;
};

// LCTN: location hierarchy (EDID + parent LCTN PNAM), used for BOS location filters.
struct Location {
	std::string editorId;
	uint32_t parent = 0;
};

// WRLD PNAM: what a child worldspace takes from its parent.
inline constexpr uint16_t kParentUseLand = 0x01;
inline constexpr uint16_t kParentUseLod = 0x02;

// MATO: a directional material.
struct MaterialObject {
	std::string editorId;
	std::string model;  // MODL, relative to the meshes folder
	bool singlePass = false;  // DATA +0x2C: single-pass shader (MODL unused)
	bool snowFlag = false;    // DATA +0x30 bit 0 (SSE 52-byte DATA): Snow directional material
};

// GRAS: one kind of grass the engine scatters over landscape textures that list it (LTEX GNAM).
struct Grass {
	std::string editorId;
	std::string model;               // MODL, relative to the meshes folder
	uint8_t density = 0;             // DATA: 0..100
	uint8_t minSlope = 0, maxSlope = 90;  // degrees
	uint16_t unitsFromWater = 0;
	uint32_t waterType = 0;          // how unitsFromWater applies: 0 above at least, 1 above at most,
	                                 // 2 below at least, 3 below at most, 4 either at least, 5 either at most,
	                                 // 6 either at most above, 7 ignored
	float positionRange = 0, heightRange = 0, colorRange = 0;
	uint8_t flags = 0;               // 1 vertex lighting, 2 uniform scaling, 4 fit to slope
};

struct WorldModel {
	std::unordered_map<uint32_t, BaseObject> bases;
	std::unordered_map<uint32_t, MaterialObject> materials;
	std::unordered_map<uint32_t, TextureSet> textureSets;
	std::unordered_map<uint32_t, uint32_t> landTextures;  // LTEX -> its TXST (TNAM; 0: none)
	std::unordered_map<uint32_t, std::vector<uint32_t>> landGrass;  // LTEX -> the GRAS it grows (GNAM)
	std::unordered_map<uint32_t, Grass> grasses;
	std::unordered_map<uint32_t, Location> locations;
	std::unordered_map<uint32_t, StaticCollection> collections;
	std::unordered_map<uint32_t, MaterialSwap> materialSwaps;
	std::unordered_map<uint32_t, Worldspace> worlds;
	// The IDs above are runtime FormIDs (they follow the load order); these keys do not, for
	// manifests and input hashes.
	esp::FormKeys formKeys;

	const Worldspace* findWorld(std::string_view editorId, uint32_t* idOut = nullptr) const;
	// Worldspaces with this parent (cities like WhiterunWorld). Those that use the parent's LOD
	// are shown through it, so their objects belong in the parent's LOD.
	std::vector<std::pair<uint32_t, const Worldspace*>> children(uint32_t parentId) const;
};

}
