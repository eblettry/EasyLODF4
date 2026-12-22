#pragma once
// Grass billboards for object LOD, made on the CPU (no GPU needed): the textures the grass models
// use are decoded, a patch of grass tufts is drawn from the side into one card image per kind of
// grass, the cards are packed into an atlas and written as DDS for the game.
#include "Nif.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace lodlite::fo4 {

struct Image {
	int w = 0, h = 0;
	std::vector<uint8_t> rgba;  // row major, 4 bytes a pixel
};

// The top mip of a DDS (BC1-5, BC7, 8-bit RGBA / BGRA); nullopt for anything else. maxSize > 0:
// the largest stored mip no wider or taller than that (the smallest one when none is).
std::optional<Image> decodeDds(std::span<const uint8_t> bytes, int maxSize = 0);

// One shape of a grass model, with its decoded diffuse texture.
struct TuftShape {
	const nif::Mesh* mesh = nullptr;
	const Image* texture = nullptr;
	bool alphaTest = false;
	uint8_t threshold = 128;
};

struct GrassCardStyle {
	float patchWidth = 256;  // world units the card spans (the spacing of the cards)
	float patchDepth = 128;  // depth of the patch drawn into it
	float fullness = 1;      // tufts drawn into the patch, times the area-filling count
	float heightScale = 1;   // tufts drawn this much taller
	int width = 256, height = 64;  // pixels of the card in the atlas
	int supersample = 4;
	// Seen from above instead of from the side: a square patchWidth x patchWidth of tufts (the
	// carpet laid on the ground under dense grass). width and height should then be equal.
	bool topView = false;
};

struct GrassCard {
	Image image;                   // width x height, alpha = coverage
	float width = 0, height = 0;   // world units of the card: from the ground up to the highest blade
	int tufts = 0;
};

// A side view of a patch of tufts of one grass model; nullopt when nothing is visible.
// heightRange: the GRAS height variation (0.3: +-30 %); density: the GRAS density (more tufts).
std::optional<GrassCard> renderGrassCard(const std::vector<TuftShape>& model, float heightRange, int density, uint32_t seed,
	const GrassCardStyle& style = {});

struct GrassAtlas {
	Image image;
	std::vector<std::array<float, 4>> uv;  // per card: u0, v0, u1, v1 (inset half a texel)
};

GrassAtlas packGrassAtlas(const std::vector<const Image*>& cards);

// DXT5 (BC3) DDS with a full mip chain. coverageRef > 0: each mip's alpha is rescaled so the share
// of pixels at or above it stays that of the top level (alpha-tested grass does not thin out with
// distance).
std::vector<uint8_t> writeDdsBc3(const Image& top, float coverageRef = 0, unsigned threads = 1);

// A flat tangent-space normal map (the cards are lit by their vertex normals, which point up).
std::vector<uint8_t> flatNormalDds();

}
