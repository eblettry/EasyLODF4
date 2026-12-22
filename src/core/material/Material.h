#pragma once
// Fallout 4 material files: .bgsm (lighting shader) and .bgem (effect shader), versions 1 and 2.
// Fallout 4 meshes name one of these instead of holding textures in the shader property, so the
// textures and alpha/two-sided state of a shape come from here. Read-only; every field of the
// file is parsed (a file must end exactly where its last field does), the ones LOD needs are kept.
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>

namespace lodlite::material {

struct Material {
	enum class Kind : uint8_t { Lighting, Effect };  // BGSM, BGEM
	Kind kind = Kind::Lighting;
	uint32_t version = 0;

	// Common header.
	bool tileU = true, tileV = true;
	float uOffset = 0, vOffset = 0, uScale = 1, vScale = 1;
	float alpha = 1;
	bool alphaBlend = false;
	uint32_t srcBlend = 0, dstBlend = 0;  // NiAlphaProperty blend functions (6: src alpha, 7: inv src alpha)
	bool alphaTest = false;
	uint8_t alphaTestRef = 0;
	bool zWrite = true, zTest = true, decal = false, twoSided = false, nonOccluder = false, refraction = false;
	bool environmentMapping = false;
	bool grayscaleToPalette = false;

	// Texture paths as stored (relative to Data\Textures, any slashes and case; empty: unset).
	// Lighting: diffuse, normal, smoothSpec (specular in red, smoothness in green), greyscale
	// (palette), envmap, glow, innerLayer, wrinkles, displacement.
	// Effect: diffuse (base), greyscale, envmap, normal, envmapMask.
	std::string diffuse, normal, smoothSpec, greyscale, envmap, glow, innerLayer, wrinkles, displacement, envmapMask;

	// Lighting only.
	std::string rootMaterial;  // template this material was made from (informational)
	bool rimLighting = false, subsurfaceLighting = false, backLighting = false;
	float rimPower = 2, backLightPower = 0, subsurfaceRolloff = 0.3f;  // tree LOD leaves light up from behind with backLightPower
	bool specularEnabled = false;
	std::array<float, 3> specularColor{1, 1, 1};
	float specularMult = 1, smoothness = 1;
	bool emitEnabled = false;
	std::array<float, 3> emitColor{0, 0, 0};
	float emitMult = 1;
	bool modelSpaceNormals = false, glowmap = false, tree = false, castShadows = true, receiveShadows = true;
	float grayscaleToPaletteScale = 1;

	// Effect only.
	std::array<float, 3> baseColor{1, 1, 1};
	float baseColorScale = 1;
	bool falloffEnabled = false, softEnabled = false, effectLighting = false;
	float falloffStartAngle = 1, falloffStopAngle = 1, falloffStartOpacity = 1, falloffStopOpacity = 1;
};

// The material in these bytes; nullopt (with the reason in *error) when it is not a version 1 or
// 2 BGSM/BGEM or does not end where its fields do.
std::optional<Material> parse(std::span<const uint8_t> bytes, std::string* error = nullptr);

// A texture path of a material as a Data-relative path the asset index uses: lower case,
// backslashes, under "textures\" (the engine prepends it when missing). Empty stays empty.
std::string textureDataPath(std::string_view stored);

}
