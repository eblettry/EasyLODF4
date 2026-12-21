// lodlite_fo4: Fallout 4 terrain LOD meshes from the game folder as it is deployed (Vortex, a manual
// install), with no mod manager in between. For every worldspace the game draws LOD for (it has
// LODSettings\<world>.lod) and that has LAND: the .btr tile of each LOD node whose terrain texture
// the game already has, written to an output folder and a .zip to install as a mod. Textures are
// not generated: the tiles use the installed terrain LOD textures, as the game's own tiles do.
#include "LodSettings.h"
#include "TerrainTile.h"
#include "esp/LoadOrder.h"
#include "util/Files.h"
#include "util/Parallel.h"
#include "util/Text.h"
#include "util/ZipWriter.h"
#include "vfs/GameData.h"
#include "world/Terrain.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <format>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>  // CommandLineToArgvW (left out by WIN32_LEAN_AND_MEAN)
#endif

namespace fs = std::filesystem;
using namespace lodlite;

namespace {

constexpr const char* kVersion = "0.1.0-fo4-terrain";
constexpr const char* kMarker = "lodlite-fo4.txt";  // marks an output folder as ours, so a rerun may clear it
constexpr const char* kCanaryTexture = "textures\\terrain\\lodlite_canary_pink.dds";

// 4x4 uncompressed BGRA8 DDS, one mip, bright pink: the --canary texture.
std::vector<uint8_t> pinkDds()
{
	std::vector<uint8_t> d(128 + 4 * 4 * 4, 0);
	auto u32 = [&](size_t at, uint32_t v) { for (int k = 0; k < 4; ++k) d[at + k] = uint8_t(v >> (8 * k)); };
	u32(0, 0x20534444);  // "DDS "
	u32(4, 124);
	u32(8, 0x1 | 0x2 | 0x4 | 0x1000 | 0x8);  // caps, height, width, pixelformat, pitch
	u32(12, 4);  // height
	u32(16, 4);  // width
	u32(20, 16);  // pitch
	u32(28, 1);  // mips
	u32(76, 32);  // pixel format size
	u32(80, 0x40 | 0x1);  // RGB | alpha pixels
	u32(88, 32);  // bits
	u32(92, 0x00FF0000);
	u32(96, 0x0000FF00);
	u32(100, 0x000000FF);
	u32(104, 0xFF000000);
	u32(108, 0x1000);  // texture
	for (size_t p = 128; p < d.size(); p += 4) {
		d[p] = 0xB4; d[p + 1] = 0x14; d[p + 2] = 0xFF; d[p + 3] = 0xFF;  // B G R A: hot pink
	}
	return d;
}

struct Options {
	fs::path game, plugins, iniDir, out, zip;
	std::vector<std::string> worlds;  // lower-case editor IDs; empty: all
	unsigned threads = 0;
	bool noZip = false, pause = false, canary = false;
};

void usage()
{
	std::printf(
		"lodlite_fo4 %s: Fallout 4 terrain LOD meshes from your installed load order.\n\n"
		"Usage: lodlite_fo4 [options]\n"
		"  --game <dir>        Fallout 4 folder (default: found through the registry / Steam)\n"
		"  --plugins <file>    plugins.txt (default: %%LOCALAPPDATA%%\\Fallout4\\plugins.txt)\n"
		"  --ini-dir <dir>     folder of Fallout4.ini (default: Documents\\My Games\\Fallout4)\n"
		"  --out <dir>         output folder (default: \"lodlite FO4 Output\" next to the program)\n"
		"  --zip <file>        output archive (default: <out>.zip); --no-zip to skip it\n"
		"  --world <EditorID>  only this worldspace (repeatable), e.g. Commonwealth\n"
		"  --threads <n>       worker threads (default: one per core)\n"
		"  --canary            test build: every generated tile is drawn bright pink, to check in game\n"
		"                      that the game uses this output (default output: \"lodlite FO4 Canary\")\n\n"
		"Install the .zip as a mod in Vortex (drag it onto the Mods page), or copy the output\n"
		"folder's contents into Fallout 4\\Data. Rerun after changing mods that edit landscape.\n",
		kVersion);
}

fs::path programDir(const char* argv0)
{
#ifdef _WIN32
	wchar_t buf[MAX_PATH * 4];
	if (DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf))); n && n < std::size(buf))
		return fs::path(buf).parent_path();
#endif
	std::error_code ec;
	auto p = fs::absolute(u8path(argv0), ec).parent_path();
	return ec ? fs::current_path() : p;
}

// Double-clicked in Explorer: the console closes with the program, so wait for Enter.
bool ownConsole()
{
#ifdef _WIN32
	DWORD ids[2];
	return GetConsoleProcessList(ids, 2) == 1;
#else
	return false;
#endif
}

// Clears an output folder we made before; refuses any other non-empty folder.
void prepareOutput(const fs::path& out)
{
	std::error_code ec;
	if (fs::exists(out, ec) && !fs::is_empty(out, ec)) {
		if (!fs::exists(out / kMarker, ec))
			throw std::runtime_error("output folder " + pathU8(out) + " is not empty and was not made by lodlite_fo4: choose another --out");
		for (const char* sub : {"meshes", "textures"}) {
			fs::remove_all(out / sub, ec);
			if (ec)
				throw std::runtime_error("cannot clear " + pathU8(out / sub) + ": " + ec.message());
		}
	}
	fs::create_directories(out, ec);
}

struct World {
	uint32_t id = 0;
	std::string editorId;
};

// Every WRLD record of the load order, by runtime FormID (the last override's editor ID).
std::vector<World> worldspaces(const esp::LoadOrder& lo)
{
	std::map<uint32_t, std::string> byId;
	for (size_t i = 0; i < lo.size(); ++i)
		lo.entry(i).plugin.walk([](esp::Sig s) { return s == esp::sig("WRLD"); },
			[&](const esp::RecordView& r, const esp::WalkContext&) {
				if (r.type != esp::sig("WRLD"))
					return;
				std::string edid;
				esp::forEachField(r.data(), [&](esp::Sig f, std::span<const uint8_t> d) {
					if (f == esp::sig("EDID"))
						edid.assign(reinterpret_cast<const char*>(d.data()), strnlen(reinterpret_cast<const char*>(d.data()), d.size()));
				});
				if (const uint32_t id = lo.globalize(i, r.formId); id && !edid.empty())
					byId[id] = edid;
			});
	std::vector<World> out;
	for (auto& [id, edid] : byId)
		out.push_back({id, edid});
	return out;
}

struct Node {
	int level, x, y;
};

// The LOD tree's nodes over cells with LAND or water, as lodlite's terrain LOD picks them.
std::vector<Node> landNodes(const world::Terrain& terrain, const lod::LodSettings& tree)
{
	std::vector<Node> nodes;
	const auto& b = terrain.cellBounds();
	if (b[0] > b[2])
		return nodes;
	for (int l = tree.minLevel; l <= tree.maxLevel; l *= 2) {
		const auto first = tree.chunkOf({b[0], b[1]}, l);
		for (int y = first[1]; y <= b[3]; y += l)
			for (int x = first[0]; x <= b[2]; x += l)
				if (tree.covers({x, y}) && (terrain.hasLand(x, y, l) || terrain.hasWater(x, y, l)))
					nodes.push_back({l, x, y});
	}
	return nodes;
}

int run(const Options& opt, FILE* log)
{
	auto say = [&](const std::string& s) {
		std::printf("%s\n", s.c_str());
		std::fprintf(log, "%s\n", s.c_str());
		std::fflush(stdout);
	};
	const auto t0 = std::chrono::steady_clock::now();
	auto seconds = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };

	vfs::GameData::Paths paths;
	if (!opt.game.empty())
		paths.gameDir = opt.game;
	else if (auto g = vfs::GameData::findGameDir())
		paths.gameDir = *g;
	else
		throw std::runtime_error("Fallout 4 not found: pass its folder with --game \"C:\\...\\Fallout 4\"");
	paths.pluginsTxt = opt.plugins.empty() ? vfs::GameData::defaultPluginsTxt() : opt.plugins;
	paths.iniDir = opt.iniDir.empty() ? vfs::GameData::defaultIniDir() : opt.iniDir;
	say("lodlite_fo4 " + std::string(kVersion));
	say("game:        " + pathU8(paths.gameDir));
	say("plugins.txt: " + (paths.pluginsTxt.empty() ? std::string("(none)") : pathU8(paths.pluginsTxt)));
	say("ini folder:  " + (paths.iniDir.empty() ? std::string("(none)") : pathU8(paths.iniDir)));

	std::vector<std::string> problems;
	const auto data = vfs::GameData::open(paths, &problems);
	for (auto& p : problems)
		say("  note: " + p);
	say(std::format("Data: {} plugins active, {} archives, {} loose files ({:.1f} s)", data.plugins().size(), data.archiveNames().size(),
		data.looseFileCount(), seconds()));
	for (auto& [name, path] : data.plugins())
		std::fprintf(log, "  plugin %s\n", name.c_str());
	for (auto& a : data.archiveNames())
		std::fprintf(log, "  archive %s\n", a.c_str());
	if (data.plugins().empty())
		throw std::runtime_error("no plugins found in " + pathU8(data.dataDir()));

	std::vector<std::string> loadProblems;
	const auto lo = esp::LoadOrder::build(data.plugins(), &loadProblems);
	for (auto& p : loadProblems)
		say("  note: " + p);

	prepareOutput(opt.out);
	std::map<std::string, std::vector<uint8_t>> files;  // Data-relative path -> bytes
	std::mutex filesMutex;
	size_t built = 0, noTexture = 0;
	for (const auto& w : worldspaces(lo)) {
		if (!opt.worlds.empty() && std::find(opt.worlds.begin(), opt.worlds.end(), lower(w.editorId)) == opt.worlds.end())
			continue;
		const auto tree = lod::readLodSettings(data, w.editorId);
		if (!tree) {
			std::fprintf(log, "%s: no %s, the game draws no LOD there: skipped\n", w.editorId.c_str(), lod::lodSettingsPath(w.editorId).c_str());
			continue;
		}
		std::fprintf(log, "%s: LOD settings from %s: south-west cell %d,%d, stride %d, levels %d-%d\n", w.editorId.c_str(),
			data.origin(lod::lodSettingsPath(w.editorId)).c_str(), tree->swX, tree->swY, tree->stride, tree->minLevel, tree->maxLevel);
		const auto terrain = world::Terrain::build(lo, w.id);
		if (!terrain.cells())
			continue;
		const auto nodes = landNodes(terrain, *tree);
		// Only nodes whose terrain texture is installed: a tile naming a missing texture would draw wrong.
		std::vector<Node> todo;
		for (const auto& n : nodes)
			if (data.stamp(lod::terrainTexturePath(w.editorId, n.level, n.x, n.y, false, true)))
				todo.push_back(n);
		size_t worldBuilt = 0;
		parallelFor(todo.size(), opt.threads, [&](size_t i) {
			const auto& n = todo[i];
			auto tile = lod::buildTerrainTile(terrain, n.level, n.x, n.y);
			if (!tile)
				return;
			auto bytes = lod::writeTerrainTile(*tile, w.editorId, n.level, n.x, n.y, true, opt.canary ? kCanaryTexture : "");
			std::lock_guard lock(filesMutex);
			files[lod::terrainTilePath(w.editorId, n.level, n.x, n.y)] = std::move(bytes);
			++worldBuilt;
		});
		built += worldBuilt;
		noTexture += nodes.size() - todo.size();
		say(std::format("{}: {} cells, {} tiles written (levels {}-{}), {} skipped without an installed terrain texture ({:.1f} s)", w.editorId,
			terrain.cells(), worldBuilt, tree->minLevel, tree->maxLevel, nodes.size() - todo.size(), seconds()));
	}
	if (!built)
		throw std::runtime_error("no terrain LOD tiles written (no worldspace with LOD settings, LAND and installed terrain textures)");
	if (opt.canary) {
		files[kCanaryTexture] = pinkDds();
		say("CANARY build: all distant terrain from this output is drawn pink. Remove it after the test.");
	}

	const std::string readme = std::format(
		"{}Terrain LOD meshes generated by lodlite_fo4 {} from {} active plugins.\n"
		"{} tiles. Textures are not included: the tiles use the installed terrain LOD textures.\n"
		"Install as a mod with priority over other terrain LOD meshes. Regenerate after changing\n"
		"mods that edit landscape.\n",
		opt.canary ? "CANARY TEST BUILD: every tile is drawn pink. Uninstall after the test.\n\n" : "", kVersion, data.plugins().size(), built);
	for (auto& [path, bytes] : files) {
		std::string rel = path;  // Data paths are backslash-separated; '/' works on every platform
		std::replace(rel.begin(), rel.end(), '\\', '/');
		const fs::path target = opt.out / u8path(rel);
		auto f = createFile(target, true);
		f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
		finishFile(f, target);
	}
	{
		auto f = createFile(opt.out / kMarker);
		f << readme;
		finishFile(f, opt.out / kMarker);
	}
	say(std::format("written: {} ({} files)", pathU8(opt.out), files.size()));
	if (!opt.noZip) {
		ZipWriter zip(opt.zip);
		for (auto& [path, bytes] : files) {
			std::string name = path;
			std::replace(name.begin(), name.end(), '\\', '/');
			zip.add(name, bytes);
		}
		zip.add("lodlite-fo4-readme.txt", std::span(reinterpret_cast<const uint8_t*>(readme.data()), readme.size()));
		zip.finish();
		say("written: " + pathU8(opt.zip) + "  <- install this in Vortex (drag it onto the Mods page)");
	}
	say(std::format("done in {:.1f} s", seconds()));
	return 0;
}

}

int main([[maybe_unused]] int argc, char** argv)
{
#ifdef _WIN32
	SetConsoleOutputCP(CP_UTF8);
	// UTF-8 arguments: argv is in the ANSI code page on Windows.
	int wargc = 0;
	std::vector<std::string> args;
	if (LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc)) {
		for (int i = 0; i < wargc; ++i)
			args.push_back(fromU8(fs::path(wargv[i]).u8string()));
		LocalFree(wargv);
	}
#else
	std::vector<std::string> args(argv, argv + argc);
#endif
	Options opt;
	opt.pause = ownConsole();
	for (size_t i = 1; i < args.size(); ++i) {
		const std::string& a = args[i];
		auto value = [&]() -> std::string {
			if (i + 1 >= args.size()) {
				std::fprintf(stderr, "%s needs a value\n", a.c_str());
				std::exit(2);
			}
			return args[++i];
		};
		if (a == "--game")
			opt.game = u8path(value());
		else if (a == "--plugins")
			opt.plugins = u8path(value());
		else if (a == "--ini-dir")
			opt.iniDir = u8path(value());
		else if (a == "--out")
			opt.out = u8path(value());
		else if (a == "--zip")
			opt.zip = u8path(value());
		else if (a == "--no-zip")
			opt.noZip = true;
		else if (a == "--canary")
			opt.canary = true;
		else if (a == "--world")
			opt.worlds.push_back(lower(value()));
		else if (a == "--threads")
			opt.threads = static_cast<unsigned>(std::stoul(value()));
		else if (a == "--help" || a == "-h" || a == "/?") {
			usage();
			return 0;
		} else {
			std::fprintf(stderr, "unknown option %s (--help lists them)\n", a.c_str());
			return 2;
		}
	}
	if (opt.out.empty())
		opt.out = programDir(argv[0]) / (opt.canary ? "lodlite FO4 Canary" : "lodlite FO4 Output");
	if (opt.zip.empty())
		opt.zip = fs::path(opt.out).concat(".zip");

	int rc = 1;
	const fs::path logPath = fs::path(opt.out).concat(".log");
	FILE* log = nullptr;
	{
		std::error_code ec;
		fs::create_directories(logPath.parent_path(), ec);
#ifdef _WIN32
		log = _wfopen(logPath.c_str(), L"w");
#else
		log = std::fopen(logPath.c_str(), "w");
#endif
	}
	if (!log)
		log = stderr;
	try {
		rc = run(opt, log);
	} catch (const std::exception& e) {
		std::fprintf(stderr, "error: %s\n", e.what());
		std::fprintf(log, "error: %s\n", e.what());
	}
	if (log != stderr) {
		std::fclose(log);
		std::printf("log: %s\n", pathU8(logPath).c_str());
	}
	if (opt.pause) {
		std::printf("\nPress Enter to close.");
		std::fflush(stdout);
		(void)std::getchar();
	}
	return rc;
}
