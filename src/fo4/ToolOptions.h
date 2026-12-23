#pragma once
// What lodlite_fo4 builds: set from the command line or from its window (fo4/Gui).
#include <filesystem>
#include <string>
#include <vector>

namespace lodlite::fo4 {

struct ToolOptions {
	std::filesystem::path game, plugins, iniDir, out, zip, extractList, save;
	std::filesystem::path cacheDir;  // what the last builds made (default: "EasyLODF4 Cache" next to the program)
	bool full = false;               // build everything, ignoring what the last build made
	bool installPlugin = false;      // also put the F4SE plugin (background updates) into the output (a mod folder)
	bool background = false;         // low CPU and disk priority (a background update while the game runs)
	bool noSave = false, noSettlements = false, noGrass = false, grassDebris = false, noCarpet = false;
	float grassSpacing = 256, grassFullness = 1, grassHeight = 1;
	uint32_t atlasTile = 512;
	int lodDetail = 1;  // large object detail: 0 normal, 1 high, 2 ultra, 3 maximum  // the object texture sheet's largest slot (0: no sheet)
	std::vector<std::string> worlds;  // lower-case editor IDs; empty: all
	unsigned threads = 0;
	bool noZip = false, pause = false, canary = false, canaryGenerated = false, canaryBuilt = false, canaryGrass = false, noTerrain = false, noObjects = false, noGenerated = false;
};

}
