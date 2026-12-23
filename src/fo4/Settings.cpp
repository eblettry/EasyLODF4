#include "Settings.h"

#include <algorithm>
#include <array>
#include <fstream>

namespace lodlite::fo4 {

namespace {
constexpr std::array<float, 5> kSpacing = {512, 384, 256, 192, 128};
constexpr std::array<float, 6> kFullness = {0.5f, 1, 1.5f, 2, 3, 4};
constexpr std::array<float, 7> kHeight = {0.75f, 1, 1.25f, 1.5f, 1.75f, 2, 2.5f};
constexpr std::array<uint32_t, 4> kAtlasTile = {0, 256, 512, 1024};

std::filesystem::path u8(const std::string& s) { return std::filesystem::path(std::u8string(s.begin(), s.end())); }
}

SavedSettings loadSavedSettings(const std::filesystem::path& ini)
{
	SavedSettings s;
	s.values = {{"terrain", 1}, {"objects", 1}, {"generated", 1}, {"save", 1}, {"settlements", 1}, {"grass", 1}, {"debris", 0}, {"carpet", 1}, {"atlas", 2}, {"detail", 1},
		{"density", 2}, {"thickness", 1}, {"height", 1}, {"test", 0}, {"plugin", 0}};
	std::ifstream f(ini);
	std::string line;
	while (std::getline(f, line)) {
		if (!line.empty() && line.back() == '\r')
			line.pop_back();
		const auto eq = line.find('=');
		if (eq == std::string::npos)
			continue;
		if (line.substr(0, eq) == "modfolder") {
			s.modFolder = line.substr(eq + 1);
			continue;
		}
		try {
			s.values[line.substr(0, eq)] = std::stoi(line.substr(eq + 1));
		} catch (...) {
		}
	}
	return s;
}

void saveSavedSettings(const std::filesystem::path& ini, const SavedSettings& s)
{
	std::ofstream f(ini);
	for (const auto& [k, v] : s.values)
		f << k << '=' << v << '\n';
	f << "modfolder=" << s.modFolder << '\n';
}

ToolOptions buildOptions(const SavedSettings& s, ToolOptions o, const std::filesystem::path& exeDir)
{
	auto v = [&](const char* k) {
		auto it = s.values.find(k);
		return it == s.values.end() ? 0 : it->second;
	};
	o.noTerrain = !v("terrain");
	o.noObjects = !v("objects");
	o.noGenerated = !v("generated");
	o.noSave = !v("save");
	o.noSettlements = !v("settlements");
	o.noGrass = !v("grass");
	o.grassDebris = v("debris") != 0;
	o.noCarpet = !v("carpet");
	o.lodDetail = std::clamp(v("detail"), 0, 3);
	o.atlasTile = kAtlasTile[std::clamp(v("atlas"), 0, static_cast<int>(kAtlasTile.size()) - 1)];
	o.grassSpacing = kSpacing[std::clamp(v("density"), 0, 4)];
	o.grassFullness = kFullness[std::clamp(v("thickness"), 0, 5)];
	o.grassHeight = kHeight[std::clamp(v("height"), 0, 6)];
	const int test = v("test");
	o.canary = test == 1;
	o.canaryGenerated = test == 2;
	o.canaryBuilt = test == 3;
	o.canaryGrass = test == 4;
	const char* name = o.canary ? "EasyLODF4 Canary" : o.canaryGenerated ? "EasyLODF4 Canary Generated" : o.canaryBuilt ? "EasyLODF4 Canary Settlements"
		: o.canaryGrass ? "EasyLODF4 Canary Grass" : "EasyLODF4 Output";
	o.out = exeDir / name;
	o.zip = exeDir / (std::string(name) + ".zip");
	if (!s.modFolder.empty() && test == 0) {
		o.out = u8(s.modFolder);  // update the installed mod in place: no zip to install again
		o.noZip = true;
		o.installPlugin = v("plugin") != 0;
	}
	return o;
}

}
