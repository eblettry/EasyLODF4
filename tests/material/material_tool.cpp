// material_tool <file.bgsm|.bgem>...: parses each material and prints the fields LOD uses.
// Exit code 1 when any file fails to parse.
#include "material/Material.h"
#include "util/Files.h"

#include <cstdio>

using namespace lodlite;

int main(int argc, char** argv)
{
	size_t ok = 0, failed = 0;
	const bool quiet = argc > 1 && std::string_view(argv[1]) == "-q";
	for (int i = quiet ? 2 : 1; i < argc; ++i) {
		auto bytes = readBytes(argv[i]);
		std::string err;
		auto m = bytes ? material::parse(*bytes, &err) : std::nullopt;
		if (!m) {
			++failed;
			std::printf("FAILED %s: %s\n", argv[i], bytes ? err.c_str() : "cannot read");
			continue;
		}
		++ok;
		if (quiet)
			continue;
		const bool lit = m->kind == material::Material::Kind::Lighting;
		std::printf("%s\n  %s v%u  tile %c%c  uv offset %g,%g scale %g,%g  alpha %g\n", argv[i], lit ? "BGSM" : "BGEM", m->version,
			m->tileU ? 'U' : '-', m->tileV ? 'V' : '-', m->uOffset, m->vOffset, m->uScale, m->vScale, m->alpha);
		std::printf("  blend %s (%u,%u)  alpha test %s (ref %u)  two-sided %s  decal %s\n", m->alphaBlend ? "on" : "off", m->srcBlend, m->dstBlend,
			m->alphaTest ? "on" : "off", m->alphaTestRef, m->twoSided ? "yes" : "no", m->decal ? "yes" : "no");
		auto tex = [](const char* slot, const std::string& s) {
			if (!s.empty())
				std::printf("  %-11s %s\n", slot, material::textureDataPath(s).c_str());
		};
		tex("diffuse", m->diffuse), tex("normal", m->normal), tex("smoothSpec", m->smoothSpec), tex("greyscale", m->greyscale);
		tex("envmap", m->envmap), tex("glow", m->glow), tex("innerLayer", m->innerLayer), tex("wrinkles", m->wrinkles);
		tex("displacemnt", m->displacement), tex("envmapMask", m->envmapMask);
		if (lit)
			std::printf("  specular %s x%g smoothness %g  emit %s (%g,%g,%g) x%g  glowmap %s  tree %s%s%s\n", m->specularEnabled ? "on" : "off",
				m->specularMult, m->smoothness, m->emitEnabled ? "on" : "off", m->emitColor[0], m->emitColor[1], m->emitColor[2], m->emitMult,
				m->glowmap ? "yes" : "no", m->tree ? "yes" : "no", m->rootMaterial.empty() ? "" : "  root ", m->rootMaterial.c_str());
		else
			std::printf("  base color (%g,%g,%g) x%g  falloff %s  lighting %s  soft %s\n", m->baseColor[0], m->baseColor[1], m->baseColor[2],
				m->baseColorScale, m->falloffEnabled ? "on" : "off", m->effectLighting ? "on" : "off", m->softEnabled ? "on" : "off");
	}
	std::printf("%zu parsed, %zu failed\n", ok, failed);
	return failed ? 1 : 0;
}
