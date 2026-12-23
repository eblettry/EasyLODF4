#pragma once
// The object LOD texture sheet (atlas) of one worldspace, as the game's own and DynDOLOD's: the
// textures of LOD shapes that map their texture once (UVs within one repeat) packed into a few
// pages, so a tile draws one shape per page instead of one per texture, and distant objects do
// not load full-size textures. Each texture gets a square, power-of-two slot no larger than
// maxTile (smaller sources keep their size), with a gutter of its own opposite edges so filtering
// at the seams matches a repeating texture. Diffuse, normal and specular pages share the layout.
// Pages of alpha-tested textures are separate (their mips keep the coverage); the others are
// opaque. Pages are BC3, up to pageSize square, and shrink to what they use.
#include "GrassAtlas.h"
#include "vfs/AssetSource.h"

#include <array>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace lodlite::fo4 {

struct TexKey {
	std::string diffuse, normal, specular;  // lower-case textures\ paths; normal/specular empty: flat, none
	bool alpha = false;                     // alpha-tested
	// Grayscale-to-palette materials (the game's bricks...): the diffuse holds palette positions
	// in green, and the colour is the palette texture's at (green, paletteScale).
	std::string palette;
	float paletteScale = 0;
	auto operator<=>(const TexKey&) const = default;
};

// A diffuse texture as the game colours it: decoded (up to maxSize), through its palette if any.
std::optional<Image> readDiffuse(const vfs::AssetSource& assets, const std::string& diffuse, const std::string& palette, float paletteScale,
	int maxSize);

struct TexSlot {
	uint32_t page = 0;
	std::array<float, 4> rect{};  // u0, v0, u1, v1 of the texture (without the gutter) in its page
};

// Where each texture went in a worldspace's sheet, with a digest of its files' stamps: a rebuild
// keeps these slots and pages and adds what is new on new pages.
struct AtlasLayout {
	uint32_t tile = 0, pages = 0;
	std::map<TexKey, std::pair<TexSlot, uint64_t>> slots;
};

struct TexAtlasStats {
	size_t textures = 0, pages = 0, unreadable = 0;
	size_t keptPages = 0;  // pages of the previous layout kept as they are (not painted again)
	std::vector<std::string> unreadablePaths;
	uint64_t bytes = 0;  // of the pages written
};

class TexAtlas {
public:
	// folder: the Data path the pages go in (textures\terrain\<world>\objects\).
	TexAtlas(const vfs::AssetSource& assets, uint32_t maxTile, std::string folder, unsigned threads, uint32_t pageSize = 4096);

	// Places and paints every key whose diffuse texture can be read; the pages go into 'out'.
	// previous: the last build's layout; its slots whose files did not change are kept, with
	// their pages (not painted again, not in 'out'), and the other keys go on new pages after them
	// (unless most of it is no longer used: then everything is placed again).
	void build(const std::set<TexKey>& keys, std::map<std::string, std::vector<uint8_t>>& out, const AtlasLayout* previous = nullptr);
	const AtlasLayout& layout() const { return layout_; }

	const TexSlot* find(const TexKey& key) const;
	// A UV of the source, within one repeat, in its slot.
	static std::array<float, 2> map(const TexSlot& s, std::array<float, 2> uv);
	std::string diffusePath(uint32_t page) const;
	std::string normalPath(uint32_t page) const;
	std::string specularPath(uint32_t page) const;

	const TexAtlasStats& stats() const { return stats_; }

private:
	const vfs::AssetSource& assets_;
	uint32_t maxTile_, pageSize_;
	std::string folder_;
	unsigned threads_;
	std::map<TexKey, TexSlot> slots_;
	AtlasLayout layout_;
	TexAtlasStats stats_;
};

// The whole-repeat shift that puts UVs within [0, 1] (to subtract), or nullopt when they span
// more than one repeat.
std::optional<std::array<float, 2>> uvShiftIntoRepeat(const std::vector<std::array<float, 2>>& uvs);

}
