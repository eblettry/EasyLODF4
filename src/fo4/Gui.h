#pragma once
// lodlite_fo4's window (Windows only): what to build, grass settings, a test build choice, and the
// log of the build as it runs. Settings are kept in lodlite_fo4.ini next to the program.
#include "ToolOptions.h"

#include <filesystem>
#include <functional>
#include <string>

namespace lodlite::fo4 {

// build runs one build on a worker thread and reports each line through its second argument.
int runGui(const ToolOptions& defaults, const std::filesystem::path& exeDir,
	const std::function<int(const ToolOptions&, const std::function<void(const std::string&)>&)>& build);

}
