#include "vfs/GameData.h"
#include "esp/Plugin.h"
#include "util/Files.h"
#include "util/Hash.h"
#include "util/Text.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <unordered_set>

#ifdef _WIN32
#include <windows.h>
#include <shlobj.h>
#endif

namespace fs = std::filesystem;

namespace lodlite::vfs {

namespace {
	// The game's own masters, in the order it loads them (each only when it is in Data).
	constexpr const char* kImplicit[] = {"Fallout4.esm", "DLCRobot.esm", "DLCworkshop01.esm", "DLCCoast.esm",
		"DLCworkshop02.esm", "DLCworkshop03.esm", "DLCNukaWorld.esm", "DLCUltraHighResolution.esm"};

	// [Archive] keys the game reads, in the order it loads their archives.
	constexpr const char* kArchiveKeys[] = {"sResourceIndexFileList", "sResourceStartUpArchiveList", "sResourceArchiveList", "sResourceArchiveList2"};

	std::vector<std::string> readLines(const fs::path& p)
	{
		std::ifstream in(p, std::ios::binary);
		std::vector<std::string> lines;
		std::string line;
		while (std::getline(in, line)) {
			if (!line.empty() && line.back() == '\r')
				line.pop_back();
			if (lines.empty() && line.starts_with("\xEF\xBB\xBF"))
				line.erase(0, 3);
			lines.push_back(line);
		}
		return lines;
	}

	std::string trim(std::string_view s)
	{
		while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
			s.remove_prefix(1);
		while (!s.empty() && (s.back() == ' ' || s.back() == '\t'))
			s.remove_suffix(1);
		return std::string(s);
	}

	// [Archive] key=value of one ini, keys lower-cased; nothing when the file is missing.
	std::unordered_map<std::string, std::string> archiveSection(const fs::path& ini)
	{
		std::unordered_map<std::string, std::string> out;
		bool inArchive = false;
		for (auto& raw : readLines(ini)) {
			const std::string line = trim(raw);
			if (line.starts_with('[')) {
				inArchive = lower(line) == "[archive]";
				continue;
			}
			const auto eq = line.find('=');
			if (inArchive && eq != std::string::npos && !line.starts_with(';'))
				out[lower(trim(std::string_view(line).substr(0, eq)))] = trim(std::string_view(line).substr(eq + 1));
		}
		return out;
	}

	std::vector<std::string> splitList(const std::string& v)
	{
		std::vector<std::string> out;
		size_t start = 0;
		while (start <= v.size()) {
			size_t end = v.find(',', start);
			if (end == std::string::npos)
				end = v.size();
			if (auto item = trim(std::string_view(v).substr(start, end - start)); !item.empty())
				out.push_back(std::move(item));
			start = end + 1;
		}
		return out;
	}

	bool isMasterFile(const std::string& name, const fs::path& path)
	{
		const std::string l = lower(name);
		if (l.ends_with(".esm") || l.ends_with(".esl"))
			return true;
		auto p = esp::Plugin::open(path, name, true);
		return p && p->isMasterFlagged();
	}

	uint64_t fileTime(const fs::directory_entry& e)
	{
		std::error_code ec;
		return static_cast<uint64_t>(e.last_write_time(ec).time_since_epoch().count());
	}

#ifdef _WIN32
	fs::path knownFolder(REFKNOWNFOLDERID id)
	{
		PWSTR p = nullptr;
		fs::path out;
		if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p)))
			out = p;
		CoTaskMemFree(p);
		return out;
	}

	std::optional<fs::path> registryPath(HKEY root, const wchar_t* key, const wchar_t* value)
	{
		wchar_t buf[1024];
		DWORD size = sizeof buf;
		if (RegGetValueW(root, key, value, RRF_RT_REG_SZ, nullptr, buf, &size) != ERROR_SUCCESS)
			return std::nullopt;
		return fs::path(buf);
	}
#endif
}

std::optional<fs::path> GameData::findGameDir()
{
	std::vector<fs::path> candidates;
#ifdef _WIN32
	if (auto p = registryPath(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Bethesda Softworks\\Fallout4", L"Installed Path"))
		candidates.push_back(*p);
	if (auto p = registryPath(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Bethesda Softworks\\Fallout4", L"Installed Path"))
		candidates.push_back(*p);
	if (auto steam = registryPath(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath"))
		candidates.push_back(*steam / "steamapps" / "common" / "Fallout 4");
	candidates.push_back("C:\\Program Files (x86)\\Steam\\steamapps\\common\\Fallout 4");
#endif
	for (const auto& c : candidates) {
		std::error_code ec;
		if (fs::exists(c / "Data" / "Fallout4.esm", ec))
			return c;
	}
	return std::nullopt;
}

fs::path GameData::defaultPluginsTxt()
{
#ifdef _WIN32
	if (auto base = knownFolder(FOLDERID_LocalAppData); !base.empty())
		return base / "Fallout4" / "plugins.txt";
#endif
	return {};
}

fs::path GameData::defaultIniDir()
{
#ifdef _WIN32
	if (auto docs = knownFolder(FOLDERID_Documents); !docs.empty())
		return docs / "My Games" / "Fallout4";
#endif
	return {};
}

GameData GameData::open(const Paths& paths, std::vector<std::string>* problems)
{
	GameData g;
	g.dataDir_ = paths.gameDir / "Data";
	auto problem = [&](std::string s) {
		if (problems)
			problems->push_back(std::move(s));
	};

	// Loose files: one walk of Data (top-level names double as the plugin and archive index).
	std::unordered_map<std::string, fs::path> topLevel;  // lower-case file name
	std::error_code ec;
	for (auto it = fs::recursive_directory_iterator(g.dataDir_, fs::directory_options::skip_permission_denied, ec);
		 !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
		if (!it->is_regular_file(ec))
			continue;
		const std::string rel = pathU8(it->path().lexically_relative(g.dataDir_));
		if (it.depth() == 0)
			topLevel[lower(rel)] = it->path();
		g.loose_[normalizePath(rel)] = {it->path(), static_cast<uint64_t>(it->file_size(ec)), fileTime(*it)};
	}
	if (ec)
		problem("cannot read all of " + pathU8(g.dataDir_) + ": " + ec.message());
	auto inData = [&](const std::string& name) -> std::optional<fs::path> {
		auto it = topLevel.find(lower(name));
		return it == topLevel.end() ? std::nullopt : std::optional(it->second);
	};

	// Plugins.
	std::vector<std::string> order;
	std::unordered_set<std::string> seen;
	auto add = [&](const std::string& name) {
		if (seen.insert(lower(name)).second)
			order.push_back(name);
	};
	for (auto name : kImplicit)
		if (inData(name))
			add(name);
	for (auto& line : readLines(paths.gameDir / "Fallout4.ccc"))  // Creation Club plugins present on disk
		if (auto name = trim(line); !name.empty() && inData(name))
			add(name);
	if (!paths.pluginsTxt.empty()) {
		if (!fs::exists(paths.pluginsTxt, ec))
			problem("plugins.txt not found: " + pathU8(paths.pluginsTxt) + " (only the game's own plugins are used)");
		for (auto& raw : readLines(paths.pluginsTxt)) {
			const std::string line = trim(raw);
			if (line.starts_with('*') && line.size() > 1)
				add(line.substr(1));
		}
	}
	std::vector<std::pair<std::string, fs::path>> masters, others;
	for (auto& name : order) {
		auto p = inData(name);
		if (!p) {
			problem("plugin " + name + " is active in plugins.txt but not in Data");
			continue;
		}
		(isMasterFile(name, *p) ? masters : others).emplace_back(name, *p);
	}
	g.plugins_ = std::move(masters);
	g.plugins_.insert(g.plugins_.end(), others.begin(), others.end());

	// Archives: the ini lists (the user's Fallout4.ini, Fallout4Custom.ini over it; the game's
	// Fallout4_Default.ini where neither sets a key), then each plugin's own.
	auto ini = archiveSection(paths.gameDir / "Fallout4_Default.ini");
	if (!paths.iniDir.empty())
		for (const char* file : {"Fallout4.ini", "Fallout4Custom.ini"})
			for (auto& [k, v] : archiveSection(paths.iniDir / file))
				ini[k] = v;
	std::vector<std::string> archiveOrder;
	std::unordered_set<std::string> archiveSeen;
	auto addArchive = [&](const std::string& name) {
		if (archiveSeen.insert(lower(name)).second)
			archiveOrder.push_back(name);
	};
	for (const char* key : kArchiveKeys)
		if (auto it = ini.find(lower(key)); it != ini.end())
			for (auto& name : splitList(it->second))
				addArchive(name);
	if (archiveOrder.empty()) {  // no ini found: the base game's archives by name
		std::vector<std::string> base;
		for (auto& [l, p] : topLevel)
			if (l.starts_with("fallout4 - ") && l.ends_with(".ba2"))
				base.push_back(pathU8(p.filename()));
		std::sort(base.begin(), base.end());
		for (auto& b : base)
			addArchive(b);
	}
	for (auto& [name, path] : g.plugins_) {
		const std::string stem = name.substr(0, name.find_last_of('.'));
		addArchive(stem + " - Main.ba2");
		addArchive(stem + " - Textures.ba2");
	}
	for (auto& name : archiveOrder) {
		auto p = inData(name);
		if (!p)
			continue;  // a plugin without archives, an ini entry for a file not installed
		if (auto a = Ba2::open(*p)) {
			const uint32_t index = static_cast<uint32_t>(g.archives_.size());
			a->forEachName([&](const std::string& n) { g.archived_[n] = index; });
			g.archives_.push_back(std::move(*a));
			std::error_code ec;
			const uint64_t size = std::filesystem::file_size(*p, ec);
			const auto time = std::filesystem::last_write_time(*p, ec);
			g.archiveStamps_.push_back(Fnv().add(size).add(static_cast<uint64_t>(time.time_since_epoch().count())).h);
		} else
			problem("archive " + name + " cannot be read (not a Fallout 4 BA2?)");
	}
	return g;
}

std::vector<std::string> GameData::archiveNames() const
{
	std::vector<std::string> out;
	for (auto& a : archives_)
		out.push_back(a.name());
	return out;
}

std::optional<std::vector<uint8_t>> GameData::read(std::string_view dataPath) const
{
	const std::string n = normalizePath(dataPath);
	if (auto it = loose_.find(n); it != loose_.end())
		return readBytes(it->second.path);
	if (auto it = archived_.find(n); it != archived_.end())
		return archives_[it->second].read(n);
	return std::nullopt;
}

std::string GameData::origin(std::string_view dataPath) const
{
	const std::string n = normalizePath(dataPath);
	if (loose_.contains(n))
		return "Data";
	if (auto it = archived_.find(n); it != archived_.end())
		return archives_[it->second].name();
	return {};
}

void GameData::listFiles(std::string_view folder, const std::function<void(const std::string&)>& fn) const
{
	std::string prefix = normalizePath(folder);
	if (!prefix.empty() && !prefix.ends_with('\\'))
		prefix += '\\';
	std::unordered_set<std::string> done;
	for (auto& [n, l] : loose_)
		if (n.starts_with(prefix) && done.insert(n).second)
			fn(n);
	for (auto& [n, a] : archived_)
		if (n.starts_with(prefix) && done.insert(n).second)
			fn(n);
}

uint64_t GameData::stamp(std::string_view dataPath) const
{
	const std::string n = normalizePath(dataPath);
	if (auto it = loose_.find(n); it != loose_.end())
		return Fnv().str("loose").add(it->second.size).add(it->second.time).h | 1;
	if (auto it = archived_.find(n); it != archived_.end())
		return Fnv().str(archives_[it->second].name()).add(archiveStamps_[it->second]).str(n).h | 1;
	return 0;
}

uint64_t GameData::fingerprint(const std::vector<std::string>& folders, const std::vector<std::string>& except) const
{
	std::vector<std::string> names;
	for (auto& f : folders)
		listFiles(f, [&](const std::string& n) {
			if (std::none_of(except.begin(), except.end(), [&](const std::string& e) { return n.starts_with(normalizePath(e)); }))
				names.push_back(n);
		});
	std::sort(names.begin(), names.end());
	Fnv h;
	for (auto& n : names)
		h.str(n).add(stamp(n));
	return h.h;
}

}
