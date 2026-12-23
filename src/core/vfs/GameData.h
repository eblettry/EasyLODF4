#pragma once
// A Fallout 4 installation read the way the game reads it, with no mod manager in between: what
// Vortex (or a manual install) deploys into Data is what the game sees. Plugins: the game's own
// masters, the Creation Club plugins of Fallout4.ccc present in Data, then the active entries of
// plugins.txt (lines starting with '*', in file order), master-flagged ones first as the game
// loads them. Files: loose files in Data over the BA2 archives; archives from the game ini's
// [Archive] lists first, then each plugin's "<name> - Main.ba2" and "<name> - Textures.ba2" in
// plugin order, a later archive overriding an earlier one.
#include "vfs/AssetSource.h"
#include "vfs/Ba2.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lodlite::vfs {

class GameData final : public AssetSource {
public:
	struct Paths {
		std::filesystem::path gameDir;     // holds Fallout4.exe and Data
		std::filesystem::path pluginsTxt;  // empty: only the game's own masters and Creation Club plugins
		std::filesystem::path iniDir;      // Fallout4.ini / Fallout4Custom.ini; empty: Fallout4_Default.ini of the game
	};

	// Windows defaults, nullopt / empty where they cannot be found: the game folder from the
	// registry (Bethesda's key, then Steam's default library), %LOCALAPPDATA%\Fallout4\plugins.txt
	// and Documents\My Games\Fallout4.
	static std::optional<std::filesystem::path> findGameDir();
	static std::filesystem::path defaultPluginsTxt();
	static std::filesystem::path defaultIniDir();

	// problems: plugins listed but not in Data, archives that cannot be read, a missing plugins.txt.
	static GameData open(const Paths& paths, std::vector<std::string>* problems = nullptr);

	const std::filesystem::path& dataDir() const { return dataDir_; }
	// Active plugins in load order: (file name, path).
	const std::vector<std::pair<std::string, std::filesystem::path>>& plugins() const { return plugins_; }
	// Archive file names in load order.
	std::vector<std::string> archiveNames() const;
	size_t looseFileCount() const { return loose_.size(); }

	// AssetSource
	std::optional<std::vector<uint8_t>> read(std::string_view dataPath) const override;
	std::string origin(std::string_view dataPath) const override;
	void listFiles(std::string_view folder, const std::function<void(const std::string&)>& fn) const override;
	uint64_t stamp(std::string_view dataPath) const override;
	uint64_t fingerprint(const std::vector<std::string>& folders, const std::vector<std::string>& except) const override;

private:
	struct Loose {
		std::filesystem::path path;
		uint64_t size = 0, time = 0;
	};
	std::filesystem::path dataDir_;
	std::vector<std::pair<std::string, std::filesystem::path>> plugins_;
	std::vector<Ba2> archives_;                           // load order
	std::vector<uint64_t> archiveStamps_;                 // each archive's size and time (a mod update changes them)
	std::unordered_map<std::string, Loose> loose_;        // normalized Data path
	std::unordered_map<std::string, uint32_t> archived_;  // normalized Data path -> winning archive
};

}
