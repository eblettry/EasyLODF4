#pragma once
// The window's settings (EasyLODF4.ini next to the program), and the build options they stand for.
// Shared by the window and by the background updates the F4SE plugin starts (--update), so both
// build with the same options and an update builds on the window's last build.
#include "ToolOptions.h"

#include <filesystem>
#include <map>
#include <string>

namespace lodlite::fo4 {

struct SavedSettings {
	std::map<std::string, int> values;  // checkbox, slider and list positions, by name
	std::string modFolder;              // UTF-8: the installed mod's folder to update (empty: none)
};

SavedSettings loadSavedSettings(const std::filesystem::path& ini);
void saveSavedSettings(const std::filesystem::path& ini, const SavedSettings& s);

// The options of a normal build (test 0) or a test build with these settings, output next to the
// program, or into the mod folder when one is set (normal builds only).
ToolOptions buildOptions(const SavedSettings& s, ToolOptions base, const std::filesystem::path& exeDir);

}
