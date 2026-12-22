#include "material/Material.h"
#include "util/Text.h"

#include <cstring>

namespace lodlite::material {

namespace {
	// Bounds-checked little-endian cursor; the first overrun sets failed and every later read
	// returns zero, so a parse can run to the end and be rejected once.
	struct Reader {
		std::span<const uint8_t> b;
		size_t pos = 0;
		bool failed = false;

		bool take(void* out, size_t n)
		{
			if (failed || n > b.size() - pos) {
				failed = true;
				std::memset(out, 0, n);
				return false;
			}
			std::memcpy(out, b.data() + pos, n);
			pos += n;
			return true;
		}
		uint32_t u32() { uint32_t v; take(&v, 4); return v; }
		uint8_t u8() { uint8_t v; take(&v, 1); return v; }
		bool flag() { return u8() != 0; }
		float f32() { float v; take(&v, 4); return v; }
		std::array<float, 3> color() { return {f32(), f32(), f32()}; }
		// u32 length counting the terminating zero, then the bytes.
		std::string str()
		{
			const uint32_t n = u32();
			if (failed || n > b.size() - pos) {
				failed = true;
				return {};
			}
			std::string s(reinterpret_cast<const char*>(b.data() + pos), n);
			pos += n;
			if (auto z = s.find('\0'); z != std::string::npos)
				s.resize(z);
			return s;
		}
		void skip(size_t n)
		{
			if (failed || n > b.size() - pos)
				failed = true;
			else
				pos += n;
		}
	};

	void readHeader(Reader& r, Material& m)
	{
		const uint32_t tile = r.u32();
		m.tileU = tile & 2;
		m.tileV = tile & 1;
		m.uOffset = r.f32();
		m.vOffset = r.f32();
		m.uScale = r.f32();
		m.vScale = r.f32();
		m.alpha = r.f32();
		m.alphaBlend = r.flag();
		m.srcBlend = r.u32();
		m.dstBlend = r.u32();
		m.alphaTestRef = r.u8();
		m.alphaTest = r.flag();
		m.zWrite = r.flag();
		m.zTest = r.flag();
		r.skip(2);  // screen-space reflections, wetness control of them
		m.decal = r.flag();
		m.twoSided = r.flag();
		r.skip(1);  // decal no fade
		m.nonOccluder = r.flag();
		m.refraction = r.flag();
		r.skip(1 + 4);  // refraction falloff, refraction power
		m.environmentMapping = r.flag();  // version < 10 (Fallout 4)
		r.skip(4);                        // environment mapping mask scale
		m.grayscaleToPalette = r.flag();
	}

	void readLighting(Reader& r, Material& m)
	{
		m.diffuse = r.str();
		m.normal = r.str();
		m.smoothSpec = r.str();
		m.greyscale = r.str();
		m.envmap = r.str();
		m.glow = r.str();
		m.innerLayer = r.str();
		m.wrinkles = r.str();
		m.displacement = r.str();
		r.skip(1);  // enable editor alpha ref
		m.rimLighting = r.flag();
		m.rimPower = r.f32();
		m.backLightPower = r.f32();
		m.subsurfaceLighting = r.flag();
		m.subsurfaceRolloff = r.f32();
		m.specularEnabled = r.flag();
		m.specularColor = r.color();
		m.specularMult = r.f32();
		m.smoothness = r.f32();
		// fresnel power; wetness spec scale, power scale, min var, env map scale, fresnel, metalness
		r.skip(4 + 6 * 4);
		m.rootMaterial = r.str();
		r.skip(1);  // anisotropic lighting
		m.emitEnabled = r.flag();
		if (m.emitEnabled)
			m.emitColor = r.color();
		m.emitMult = r.f32();
		m.modelSpaceNormals = r.flag();
		r.skip(1);  // external emittance
		m.backLighting = r.flag();  // (version < 8)
		m.receiveShadows = r.flag();
		r.skip(1);  // hide secret
		m.castShadows = r.flag();
		r.skip(2);  // dissolve fade, assume shadowmask
		m.glowmap = r.flag();
		r.skip(2);  // environment mapping window, eye (version < 7)
		r.skip(1 + 12);  // hair tint, hair tint color
		m.tree = r.flag();
		r.skip(3);  // facegen, skin tint, tessellate
		// displacement bias, scale; tessellation PN scale, base factor, fade distance (version < 3)
		r.skip(5 * 4);
		m.grayscaleToPaletteScale = r.f32();
		if (m.version >= 1)
			r.skip(1);  // skew specular alpha
	}

	void readEffect(Reader& r, Material& m)
	{
		m.diffuse = r.str();  // base texture
		m.greyscale = r.str();
		m.envmap = r.str();
		m.normal = r.str();
		m.envmapMask = r.str();
		r.skip(1);  // blood
		m.effectLighting = r.flag();
		m.falloffEnabled = r.flag();
		r.skip(1);  // falloff color
		r.skip(1);  // grayscale to palette alpha
		m.softEnabled = r.flag();
		m.baseColor = r.color();
		m.baseColorScale = r.f32();
		m.falloffStartAngle = r.f32();
		m.falloffStopAngle = r.f32();
		m.falloffStartOpacity = r.f32();
		m.falloffStopOpacity = r.f32();
		r.skip(4 + 1 + 4);  // lighting influence, envmap min LOD, soft depth
	}
}

std::optional<Material> parse(std::span<const uint8_t> bytes, std::string* error)
{
	auto fail = [&](std::string why) -> std::optional<Material> {
		if (error)
			*error = std::move(why);
		return std::nullopt;
	};
	if (bytes.size() < 8)
		return fail("too short");
	Material m;
	if (std::memcmp(bytes.data(), "BGSM", 4) == 0)
		m.kind = Material::Kind::Lighting;
	else if (std::memcmp(bytes.data(), "BGEM", 4) == 0)
		m.kind = Material::Kind::Effect;
	else
		return fail("not a BGSM/BGEM file");
	Reader r{bytes, 4};
	m.version = r.u32();
	// Fallout 4 writes 1 and 2; later versions (Fallout 76, 20+) change the layout.
	if (m.version < 1 || m.version > 2)
		return fail("unsupported version " + std::to_string(m.version));
	readHeader(r, m);
	if (m.kind == Material::Kind::Lighting)
		readLighting(r, m);
	else
		readEffect(r, m);
	if (r.failed)
		return fail("truncated");
	if (r.pos != bytes.size())
		return fail(std::to_string(bytes.size() - r.pos) + " bytes after the last field");
	return m;
}

std::string textureDataPath(std::string_view stored)
{
	std::string p = lowerPath(stored);
	while (p.starts_with('\\'))
		p.erase(0, 1);
	if (p.starts_with("data\\"))
		p.erase(0, 5);
	if (!p.empty() && !p.starts_with("textures\\"))
		p.insert(0, "textures\\");
	return p;
}

}
