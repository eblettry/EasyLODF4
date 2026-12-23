#pragma once
// Files a background update made while the game runs, held back until the game cannot be reading
// LOD: the F4SE plugin copies them into the installed mod when the game starts and just before a
// save loads (the game reads LOD files while it loads an area; a file rewritten under it crashes
// it). Shared, header-only, by EasyLODF4.exe (which writes the holding folder, and applies it
// before a build from the window) and by the plugin (which applies it).
//
// The holding folder: <mod folder>.easylodf4-pending, next to the mod's folder (not inside it, so
// the mod manager does not deploy it). It holds the new files under their Data paths and
// "ready.txt": one line per file, "W <path>" (copy it in) or "D <path>" (remove it), written last.
// Copies overwrite the mod's files in place, so a mod manager's hardlinks to them stay intact.
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <system_error>
#include <vector>

namespace easylodf4::pending {

inline std::filesystem::path folderFor(const std::filesystem::path& mod)
{
	std::filesystem::path m = mod;
	if (!m.has_filename())
		m = m.parent_path();
	return m.parent_path() / (m.filename().native() + std::filesystem::path(".easylodf4-pending").native());
}

inline std::filesystem::path pathOf(const std::filesystem::path& root, const std::string& rel)
{
	std::string r = rel;
	for (char& c : r)
		if (c == '\\')
			c = '/';
	return root / std::filesystem::path(std::u8string(r.begin(), r.end()));
}

// The ready list: path -> 'W' or 'D' (the last word on each path wins).
inline std::map<std::string, char> readList(const std::filesystem::path& folder)
{
	std::map<std::string, char> ops;
	std::ifstream f(folder / "ready.txt");
	std::string line;
	while (std::getline(f, line)) {
		if (!line.empty() && line.back() == '\r')
			line.pop_back();
		if (line.size() > 2 && (line[0] == 'W' || line[0] == 'D') && line[1] == ' ')
			ops[line.substr(2)] = line[0];
	}
	return ops;
}

inline bool writeList(const std::filesystem::path& folder, const std::map<std::string, char>& ops)
{
	const auto tmp = folder / "ready.tmp";
	{
		std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
		for (const auto& [p, op] : ops)
			f << op << ' ' << p << '\n';
		if (!f)
			return false;
	}
	std::error_code ec;
	std::filesystem::rename(tmp, folder / "ready.txt", ec);
	return !ec;
}

inline bool copyInPlace(const std::filesystem::path& from, const std::filesystem::path& to)
{
	std::ifstream in(from, std::ios::binary);
	if (!in)
		return false;
	std::error_code ec;
	std::filesystem::create_directories(to.parent_path(), ec);
	std::ofstream out(to, std::ios::binary | std::ios::trunc);  // the same file: hardlinks stay
	if (!out)
		return false;
	out << in.rdbuf();
	out.flush();
	return static_cast<bool>(out);
}

struct Applied {
	size_t copied = 0, removed = 0, failed = 0;
	size_t added = 0;  // of the copied, new to the mod: a mod manager deploys them (Vortex: Deploy)
	bool any() const { return copied || removed || failed; }
};

// Copies the held files into the mod. Files that cannot be written now (in use) stay held.
inline Applied apply(const std::filesystem::path& mod)
{
	Applied r;
	const auto folder = folderFor(mod);
	std::error_code ec;
	if (!std::filesystem::exists(folder / "ready.txt", ec))
		return r;
	auto ops = readList(folder);
	std::map<std::string, char> left;
	for (const auto& [rel, op] : ops) {
		if (op == 'W') {
			const bool existed = std::filesystem::exists(pathOf(mod, rel), ec);
			if (copyInPlace(pathOf(folder, rel), pathOf(mod, rel))) {
				r.added += !existed;
				std::filesystem::remove(pathOf(folder, rel), ec);
				++r.copied;
			} else {
				left[rel] = op;
				++r.failed;
			}
		} else {
			const auto target = pathOf(mod, rel);
			if (!std::filesystem::exists(target, ec) || std::filesystem::remove(target, ec))
				++r.removed;
			else {
				left[rel] = op;
				++r.failed;
			}
		}
	}
	if (left.empty())
		std::filesystem::remove_all(folder, ec);
	else
		writeList(folder, left);
	return r;
}

}
