// SPDX-License-Identifier: GPL-3.0-or-later
// Fallout 4 save games (.fos): only what LOD needs, the current record flags (disabled,
// deleted) of placed references the game has changed. A save lists every changed form
// ("change forms"); a reference whose flags changed (enabled or disabled by a quest, scrapped
// in a workshop) carries its new flags after a small position block.
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace lodlite::fo4 {

struct SaveGame {
	uint32_t saveNumber = 0;
	std::string player, location;
	std::vector<std::string> fullPlugins, lightPlugins;  // the save's load order
	// Runtime FormID in the save's load order -> the reference's current record flags.
	std::unordered_map<uint32_t, uint32_t> refFlags;
	// Objects made in game (workshop builds, also dropped items): FormIDs in the save's load order.
	struct Created {
		uint32_t id = 0, cell = 0, base = 0;  // cell: the worldspace for objects outside
		float pos[3]{}, rot[3]{};              // game units, radians
		uint32_t flags = 0;                    // record flags, when the save holds them
	};
	std::vector<Created> created;
	size_t changeForms = 0;
	size_t unreadable = 0;  // reference change forms whose flags could not be read
};

// nullopt (and *error) when the file is not a Fallout 4 save this reader understands.
std::optional<SaveGame> readSave(const std::filesystem::path& path, std::string* error = nullptr);

// The newest .fos in a folder (Documents\My Games\Fallout4\Saves); empty when none.
std::filesystem::path newestSave(const std::filesystem::path& folder);

}  // namespace lodlite::fo4
